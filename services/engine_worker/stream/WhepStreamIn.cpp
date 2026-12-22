// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#include "WhepStreamIn.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iomanip>
#include <map>
#include <random>
#include <sstream>

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/stream.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <nice/agent.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <srtp2/srtp.h>

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace vision_engine {

namespace {

std::once_flag g_srtpInitOnce;
void ensureSrtpInit() {
    std::call_once(g_srtpInitOnce, []() { srtp_init(); });
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

uint32_t randomU32() {
    std::random_device rd;
    return rd();
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string normalizeFp(const std::string& fp) {
    std::string out;
    for (unsigned char c : fp) {
        if (std::isxdigit(c)) out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

std::string computeCertSha256(const X509* cert) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (!cert || X509_digest(cert, EVP_sha256(), digest, &len) != 1 || len == 0) return {};
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < len; ++i) {
        if (i > 0) oss << ':';
        oss << std::setw(2) << static_cast<unsigned int>(digest[i]);
    }
    return oss.str();
}

int verifyAlwaysOk(int, X509_STORE_CTX*) {
    // Peer authenticity is verified against SDP SHA-256 fingerprint.
    return 1;
}

struct LocalCert {
    X509* x509 = nullptr;
    EVP_PKEY* pkey = nullptr;
    std::string fingerprint;

    ~LocalCert() {
        if (x509) X509_free(x509);
        if (pkey) EVP_PKEY_free(pkey);
    }

    static std::shared_ptr<LocalCert> generate() {
        auto c = std::make_shared<LocalCert>();
        c->pkey = EVP_EC_gen("P-256");
        if (!c->pkey) return nullptr;
        c->x509 = X509_new();
        if (!c->x509) return nullptr;
        X509_set_version(c->x509, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(c->x509), static_cast<long>(randomU32() & 0x7fffffff));
        X509_gmtime_adj(X509_get_notBefore(c->x509), -3600);
        X509_gmtime_adj(X509_get_notAfter(c->x509), 365L * 86400L);
        X509_set_pubkey(c->x509, c->pkey);
        X509_NAME* name = X509_get_subject_name(c->x509);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>("visionflow-whep"),
                                   -1, -1, 0);
        X509_set_issuer_name(c->x509, name);
        if (X509_sign(c->x509, c->pkey, EVP_sha256()) <= 0) return nullptr;
        c->fingerprint = computeCertSha256(c->x509);
        return c;
    }
};

// Shared GLib main loop for libnice agents
class NiceLoop {
public:
    static NiceLoop& instance() {
        static NiceLoop s;
        return s;
    }

    GMainContext* context() {
        ensureStarted();
        return m_ctx;
    }

    void runSync(std::function<void()> fn) {
        ensureStarted();
        if (g_main_context_is_owner(m_ctx)) {
            fn();
            return;
        }
        struct Job {
            std::function<void()> fn;
            std::mutex m;
            std::condition_variable cv;
            bool done = false;
        };
        auto job = std::make_shared<Job>();
        job->fn = std::move(fn);
        auto* raw = new std::shared_ptr<Job>(job);
        GSource* source = g_idle_source_new();
        g_source_set_priority(source, G_PRIORITY_HIGH);
        g_source_set_callback(
            source,
            [](gpointer data) -> gboolean {
                auto* holder = static_cast<std::shared_ptr<Job>*>(data);
                auto j = *holder;
                delete holder;
                j->fn();
                {
                    std::lock_guard<std::mutex> lock(j->m);
                    j->done = true;
                }
                j->cv.notify_all();
                return G_SOURCE_REMOVE;
            },
            raw,
            nullptr);
        g_source_attach(source, m_ctx);
        g_source_unref(source);
        std::unique_lock<std::mutex> lock(job->m);
        job->cv.wait(lock, [&] { return job->done; });
    }

    ~NiceLoop() {
        if (m_loop) {
            g_main_loop_quit(m_loop);
        }
        if (m_thread.joinable()) {
            m_thread.join();
        }
        if (m_loop) {
            g_main_loop_unref(m_loop);
            m_loop = nullptr;
        }
        if (m_ctx) {
            g_main_context_unref(m_ctx);
            m_ctx = nullptr;
        }
    }

private:
    void ensureStarted() {
        std::lock_guard<std::mutex> lock(m_initMutex);
        if (m_started) return;
        m_ctx = g_main_context_new();
        m_loop = g_main_loop_new(m_ctx, FALSE);
        std::mutex readyMtx;
        std::condition_variable readyCv;
        bool ready = false;
        m_thread = std::thread([this, &readyMtx, &readyCv, &ready] {
            g_main_context_push_thread_default(m_ctx);
            {
                std::lock_guard<std::mutex> rl(readyMtx);
                ready = true;
            }
            readyCv.notify_one();
            g_main_loop_run(m_loop);
            g_main_context_pop_thread_default(m_ctx);
        });
        std::unique_lock<std::mutex> rl(readyMtx);
        readyCv.wait(rl, [&] { return ready; });
        m_started = true;
    }

    std::mutex m_initMutex;
    bool m_started = false;
    GMainContext* m_ctx = nullptr;
    GMainLoop* m_loop = nullptr;
    std::thread m_thread;
};

struct ParsedUrl {
    bool https = false;
    std::string host;
    std::string port;
    std::string target;
};

bool parseHttpUrl(const std::string& url, ParsedUrl& out) {
    if (url.rfind("https://", 0) == 0) {
        out.https = true;
        out.port = "443";
    } else if (url.rfind("http://", 0) == 0) {
        out.https = false;
        out.port = "80";
    } else {
        return false;
    }
    const size_t start = out.https ? 8 : 7;
    const size_t slash = url.find('/', start);
    const std::string hostPort =
        slash == std::string::npos ? url.substr(start) : url.substr(start, slash - start);
    out.target = slash == std::string::npos ? "/" : url.substr(slash);
    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos && hostPort.find(']') == std::string::npos) {
        out.host = hostPort.substr(0, colon);
        out.port = hostPort.substr(colon + 1);
    } else {
        out.host = hostPort;
    }
    return !out.host.empty();
}

std::string resolveLocation(const std::string& baseUrl, const std::string& location) {
    if (location.empty()) return {};
    if (location.rfind("http://", 0) == 0 || location.rfind("https://", 0) == 0) return location;
    ParsedUrl base;
    if (!parseHttpUrl(baseUrl, base)) return {};
    const std::string origin =
        std::string(base.https ? "https://" : "http://") + base.host + ":" + base.port;
    if (!location.empty() && location[0] == '/') return origin + location;
    return origin + "/" + location;
}

struct HttpReply {
    int status = 0;
    std::string body;
    std::string location;
    std::string error;
};

HttpReply whepHttpRequest(http::verb method,
                          const std::string& url,
                          const std::string& bearerToken,
                          const std::string& sdpOffer = "",
                          int timeoutSec = 8) {
    HttpReply rep;
    ParsedUrl u;
    if (!parseHttpUrl(url, u)) {
        rep.error = "Invalid WHEP URL: " + url;
        return rep;
    }
    try {
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        auto results = resolver.resolve(u.host, u.port);

        http::request<http::string_body> req{method, u.target, 11};
        req.set(http::field::host, u.host + ":" + u.port);
        req.set(http::field::user_agent, "VisionFlow-WHEP/1.0");
        if (!bearerToken.empty()) {
            req.set(http::field::authorization, "Bearer " + bearerToken);
        }
        if (method == http::verb::post) {
            req.set(http::field::content_type, "application/sdp");
            req.body() = sdpOffer;
            req.prepare_payload();
        }

        http::response<http::string_body> res;
        beast::flat_buffer buffer;

        if (u.https) {
            net::ssl::context sslCtx(net::ssl::context::tlsv12_client);
            sslCtx.set_default_verify_paths();
            beast::ssl_stream<beast::tcp_stream> stream(ioc, sslCtx);
            SSL_set_tlsext_host_name(stream.native_handle(), u.host.c_str());
            beast::get_lowest_layer(stream).expires_after(std::chrono::seconds(timeoutSec));
            beast::get_lowest_layer(stream).connect(results);
            stream.handshake(net::ssl::stream_base::client);
            http::write(stream, req);
            http::read(stream, buffer, res);
            boost::system::error_code ec;
            stream.shutdown(ec);
        } else {
            beast::tcp_stream stream(ioc);
            stream.expires_after(std::chrono::seconds(timeoutSec));
            stream.connect(results);
            http::write(stream, req);
            http::read(stream, buffer, res);
            boost::system::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        }

        rep.status = static_cast<int>(res.result_int());
        rep.body = res.body();
        if (auto it = res.find(http::field::location); it != res.end()) {
            rep.location = std::string(it->value());
        }
    } catch (const std::exception& e) {
        rep.error = e.what();
    }
    return rep;
}

struct ParsedAnswer {
    std::string iceUfrag;
    std::string icePwd;
    std::string fingerprint;
    std::string setup = "passive"; // remote setup: passive means we are DTLS client
    std::vector<std::string> candidates;
    std::map<int, std::string> ptToCodec; // payload type -> lower codec name
    uint32_t remoteVideoSsrc = 0;
};

ParsedAnswer parseSdpAnswer(const std::string& sdp) {
    ParsedAnswer a;
    std::istringstream iss(sdp);
    std::string line;
    bool inVideo = false;
    while (std::getline(iss, line)) {
        line = trim(line);
        if (line.rfind("m=video", 0) == 0) {
            inVideo = true;
        } else if (line.rfind("m=", 0) == 0) {
            inVideo = false;
        } else if (line.rfind("a=ice-ufrag:", 0) == 0) {
            if (a.iceUfrag.empty() || inVideo) a.iceUfrag = trim(line.substr(12));
        } else if (line.rfind("a=ice-pwd:", 0) == 0) {
            if (a.icePwd.empty() || inVideo) a.icePwd = trim(line.substr(10));
        } else if (line.rfind("a=fingerprint:", 0) == 0) {
            const std::string rest = trim(line.substr(14));
            const size_t sp = rest.find(' ');
            if (sp != std::string::npos) {
                a.fingerprint = trim(rest.substr(sp + 1));
            }
        } else if (line.rfind("a=setup:", 0) == 0) {
            a.setup = toLower(trim(line.substr(8)));
        } else if (line.rfind("a=candidate:", 0) == 0) {
            a.candidates.push_back(line.substr(2)); // "candidate:..."
        } else if (inVideo && line.rfind("a=rtpmap:", 0) == 0) {
            // a=rtpmap:96 H264/90000
            const std::string rest = trim(line.substr(9));
            const size_t sp = rest.find(' ');
            if (sp != std::string::npos) {
                const int pt = std::stoi(rest.substr(0, sp));
                const std::string enc = rest.substr(sp + 1);
                const size_t slash = enc.find('/');
                const std::string name = toLower(slash == std::string::npos ? enc : enc.substr(0, slash));
                a.ptToCodec[pt] = name;
            }
        } else if (inVideo && line.rfind("a=ssrc:", 0) == 0 && a.remoteVideoSsrc == 0) {
            const std::string rest = trim(line.substr(7));
            const size_t sp = rest.find(' ');
            const std::string numStr = sp == std::string::npos ? rest : rest.substr(0, sp);
            try {
                a.remoteVideoSsrc = static_cast<uint32_t>(std::stoul(numStr));
            } catch (...) {
            }
        }
    }
    return a;
}

std::string buildWhepOffer(const std::string& ufrag,
                           const std::string& pwd,
                           const std::string& fingerprint,
                           const std::vector<std::string>& localCandidates) {
    std::ostringstream s;
    s << "v=0\r\n"
      << "o=- 100001 2 IN IP4 127.0.0.1\r\n"
      << "s=VisionFlow-WHEP\r\n"
      << "t=0 0\r\n"
      << "a=group:BUNDLE 0\r\n"
      << "a=msid-semantic: WMS\r\n"
      << "m=video 9 UDP/TLS/RTP/SAVPF 96 102\r\n"
      << "c=IN IP4 0.0.0.0\r\n"
      << "a=rtcp:9 IN IP4 0.0.0.0\r\n"
      << "a=ice-ufrag:" << ufrag << "\r\n"
      << "a=ice-pwd:" << pwd << "\r\n"
      << "a=ice-options:trickle\r\n"
      << "a=fingerprint:sha-256 " << fingerprint << "\r\n"
      << "a=setup:actpass\r\n"
      << "a=mid:0\r\n"
      << "a=recvonly\r\n"
      << "a=rtcp-mux\r\n"
      << "a=rtcp-rsize\r\n"
      << "a=rtpmap:96 H264/90000\r\n"
      << "a=rtcp-fb:96 nack\r\n"
      << "a=rtcp-fb:96 nack pli\r\n"
      << "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
      << "a=rtpmap:102 VP8/90000\r\n"
      << "a=rtcp-fb:102 nack\r\n"
      << "a=rtcp-fb:102 nack pli\r\n";
    for (const auto& c : localCandidates) {
        s << "a=" << c << "\r\n";
    }
    return s.str();
}

bool isDtlsPacket(const uint8_t* data, size_t len) {
    return len >= 13 && data[0] >= 20 && data[0] <= 63;
}

bool isRtpOrRtcp(const uint8_t* data, size_t len) {
    return len >= 12 && data[0] >= 128 && data[0] <= 191;
}

bool isRtcp(const uint8_t* data, size_t len) {
    if (len < 8) return false;
    const uint8_t pt = data[1];
    return pt >= 192 && pt <= 223;
}

void appendStartCode(std::vector<uint8_t>& dst) {
    dst.push_back(0x00);
    dst.push_back(0x00);
    dst.push_back(0x00);
    dst.push_back(0x01);
}

// RFC 7741 VP8 RTP payload descriptor stripper + frame aggregator
struct Vp8Depacketizer {
    std::vector<uint8_t> frameBuf;

    bool push(const uint8_t* payload, size_t len, bool marker, std::vector<uint8_t>& outFrame) {
        if (!payload || len < 1) return false;
        size_t off = 1;
        const bool x = (payload[0] & 0x80) != 0;
        const bool s = (payload[0] & 0x10) != 0;
        const int partId = payload[0] & 0x0F;
        if (x) {
            if (off >= len) return false;
            const uint8_t ext = payload[off++];
            const bool i = (ext & 0x80) != 0;
            const bool l = (ext & 0x40) != 0;
            const bool t = (ext & 0x20) != 0;
            const bool k = (ext & 0x10) != 0;
            if (i) {
                if (off >= len) return false;
                if (payload[off++] & 0x80) {
                    if (off >= len) return false;
                    ++off;
                }
            }
            if (l && off < len) ++off;
            if ((t || k) && off < len) ++off;
        }
        if (off >= len) return false;
        if (s && partId == 0) {
            frameBuf.clear();
        }
        frameBuf.insert(frameBuf.end(), payload + off, payload + len);
        if (marker && !frameBuf.empty()) {
            outFrame = std::move(frameBuf);
            frameBuf.clear();
            return true;
        }
        return false;
    }
};

} // namespace

bool WhepStreamIn::H264Depacketizer::push(const uint8_t* payload,
                                          size_t len,
                                          bool marker,
                                          std::vector<uint8_t>& outAu) {
    if (!payload || len < 1) return false;
    const uint8_t nalType = payload[0] & 0x1F;

    if (nalType >= 1 && nalType <= 23) {
        // Single NAL unit
        appendStartCode(frameBuf);
        frameBuf.insert(frameBuf.end(), payload, payload + len);
    } else if (nalType == 24) {
        // STAP-A
        size_t off = 1;
        while (off + 2 <= len) {
            const uint16_t naluSize =
                static_cast<uint16_t>((payload[off] << 8) | payload[off + 1]);
            off += 2;
            if (naluSize == 0 || off + naluSize > len) break;
            appendStartCode(frameBuf);
            frameBuf.insert(frameBuf.end(), payload + off, payload + off + naluSize);
            off += naluSize;
        }
    } else if (nalType == 28 && len >= 2) {
        // FU-A fragmentation unit
        const uint8_t fuIndicator = payload[0];
        const uint8_t fuHeader = payload[1];
        const bool start = (fuHeader & 0x80) != 0;
        const bool end = (fuHeader & 0x40) != 0;
        const uint8_t origType = fuHeader & 0x1F;
        if (start) {
            fuaBuf.clear();
            appendStartCode(fuaBuf);
            fuaBuf.push_back(static_cast<uint8_t>((fuIndicator & 0xE0) | origType));
            fuaBuf.insert(fuaBuf.end(), payload + 2, payload + len);
            inFua = true;
        } else if (inFua) {
            fuaBuf.insert(fuaBuf.end(), payload + 2, payload + len);
        }
        if (end && inFua) {
            frameBuf.insert(frameBuf.end(), fuaBuf.begin(), fuaBuf.end());
            fuaBuf.clear();
            inFua = false;
        }
    }

    if (marker && !frameBuf.empty()) {
        outAu = std::move(frameBuf);
        frameBuf.clear();
        return true;
    }
    return false;
}

void WhepStreamIn::H264Depacketizer::reset() {
    frameBuf.clear();
    fuaBuf.clear();
    inFua = false;
}

struct WhepStreamIn::Impl {
    WhepStreamIn* owner = nullptr;
    StreamConfig cfg;
    std::shared_ptr<LocalCert> cert;

    NiceAgent* agent = nullptr;
    guint streamId = 0;
    std::mutex candMutex;
    std::vector<std::string> localCandidates;
    bool gatherDone = false;
    std::condition_variable gatherCv;

    std::atomic<bool> iceReady{false};
    std::atomic<bool> dtlsReady{false};
    std::atomic<bool> alive{true};
    std::string resourceUrl;

    // DTLS & SRTP
    std::mutex dtlsMutex;
    SSL_CTX* sslCtx = nullptr;
    SSL* ssl = nullptr;
    BIO* rbio = nullptr;
    BIO* wbio = nullptr;
    srtp_t srtpIn = nullptr;
    srtp_t srtpOut = nullptr;
    bool isDtlsClient = true;
    std::string remoteFingerprint;

    // Media
    ParsedAnswer answer;
    uint32_t localSsrc = randomU32();
    std::mutex decMutex;
    H264Depacketizer h264Dep;
    Vp8Depacketizer vp8Dep;
    FFmpegVideoDecoder decoder;
    std::string activeCodec;
    uint64_t frameSeq = 0;
    uint64_t framesInWin = 0;
    uint64_t bytesInWin = 0;
    std::chrono::steady_clock::time_point lastStatus = std::chrono::steady_clock::now();

    ~Impl() { cleanup(); }

    void sendRawIce(const uint8_t* data, size_t len) {
        if (!alive.load(std::memory_order_acquire) || !agent || streamId == 0) return;
        nice_agent_send(agent, streamId, 1, static_cast<guint>(len),
                        reinterpret_cast<const gchar*>(data));
    }

    void sendPli() {
        std::lock_guard<std::mutex> lock(dtlsMutex);
        if (!dtlsReady.load() || !srtpOut || answer.remoteVideoSsrc == 0) return;
        uint8_t buf[12 + SRTP_MAX_TRAILER_LEN] = {};
        buf[0] = 0x81; // V=2, P=0, FMT=1 (PLI)
        buf[1] = 206;  // PSFB
        buf[2] = 0x00;
        buf[3] = 0x02; // length = 2 (12 bytes)
        const uint32_t ss = localSsrc;
        const uint32_t ms = answer.remoteVideoSsrc;
        buf[4] = static_cast<uint8_t>((ss >> 24) & 0xFF);
        buf[5] = static_cast<uint8_t>((ss >> 16) & 0xFF);
        buf[6] = static_cast<uint8_t>((ss >> 8) & 0xFF);
        buf[7] = static_cast<uint8_t>(ss & 0xFF);
        buf[8] = static_cast<uint8_t>((ms >> 24) & 0xFF);
        buf[9] = static_cast<uint8_t>((ms >> 16) & 0xFF);
        buf[10] = static_cast<uint8_t>((ms >> 8) & 0xFF);
        buf[11] = static_cast<uint8_t>(ms & 0xFF);
        int len = 12;
        if (srtp_protect_rtcp(srtpOut, buf, &len) == srtp_err_status_ok) {
            sendRawIce(buf, static_cast<size_t>(len));
        }
    }

    void flushWbioLocked(std::vector<std::vector<uint8_t>>& out) {
        if (!wbio) return;
        while (true) {
            const int pending = BIO_pending(wbio);
            if (pending <= 0) break;
            std::vector<uint8_t> pkt(static_cast<size_t>(pending));
            const int n = BIO_read(wbio, pkt.data(), pending);
            if (n <= 0) break;
            pkt.resize(static_cast<size_t>(n));
            out.push_back(std::move(pkt));
        }
    }

    bool initSrtpFromSslLocked() {
        SRTP_PROTECTION_PROFILE* profile = SSL_get_selected_srtp_profile(ssl);
        if (!profile) return false;
        size_t keyLen = 16;
        size_t saltLen = (profile->id == SRTP_AEAD_AES_128_GCM) ? 12 : 14;
        const bool useGcm = (profile->id == SRTP_AEAD_AES_128_GCM);

        std::vector<uint8_t> mat(2 * (keyLen + saltLen), 0);
        constexpr const char kLabel[] = "EXTRACTOR-dtls_srtp";
        if (SSL_export_keying_material(ssl, mat.data(), mat.size(), kLabel,
                                       sizeof(kLabel) - 1, nullptr, 0, 0) != 1) {
            return false;
        }
        const uint8_t* cKey = mat.data();
        const uint8_t* sKey = cKey + keyLen;
        const uint8_t* cSalt = sKey + keyLen;
        const uint8_t* sSalt = cSalt + saltLen;

        std::vector<uint8_t> inKs(keyLen + saltLen);
        std::vector<uint8_t> outKs(keyLen + saltLen);
        if (isDtlsClient) {
            std::memcpy(outKs.data(), cKey, keyLen);
            std::memcpy(outKs.data() + keyLen, cSalt, saltLen);
            std::memcpy(inKs.data(), sKey, keyLen);
            std::memcpy(inKs.data() + keyLen, sSalt, saltLen);
        } else {
            std::memcpy(outKs.data(), sKey, keyLen);
            std::memcpy(outKs.data() + keyLen, sSalt, saltLen);
            std::memcpy(inKs.data(), cKey, keyLen);
            std::memcpy(inKs.data() + keyLen, cSalt, saltLen);
        }

        ensureSrtpInit();
        srtp_policy_t polIn{};
        srtp_policy_t polOut{};
        if (useGcm) {
            srtp_crypto_policy_set_aes_gcm_128_16_auth(&polIn.rtp);
            srtp_crypto_policy_set_aes_gcm_128_16_auth(&polIn.rtcp);
            srtp_crypto_policy_set_aes_gcm_128_16_auth(&polOut.rtp);
            srtp_crypto_policy_set_aes_gcm_128_16_auth(&polOut.rtcp);
        } else {
            srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&polIn.rtp);
            srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&polIn.rtcp);
            srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&polOut.rtp);
            srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&polOut.rtcp);
        }
        polIn.ssrc.type = ssrc_any_inbound;
        polIn.key = inKs.data();
        polOut.ssrc.type = ssrc_any_outbound;
        polOut.key = outKs.data();

        if (srtp_create(&srtpIn, &polIn) != srtp_err_status_ok) return false;
        if (srtp_create(&srtpOut, &polOut) != srtp_err_status_ok) {
            srtp_dealloc(srtpIn);
            srtpIn = nullptr;
            return false;
        }
        return true;
    }

    bool startDtls() {
        std::vector<std::vector<uint8_t>> out;
        {
            std::lock_guard<std::mutex> lock(dtlsMutex);
            if (ssl) return true;
            sslCtx = SSL_CTX_new(DTLS_method());
            if (!sslCtx) return false;
            SSL_CTX_set_verify(sslCtx, SSL_VERIFY_PEER, verifyAlwaysOk);
            SSL_CTX_use_certificate(sslCtx, cert->x509);
            SSL_CTX_use_PrivateKey(sslCtx, cert->pkey);
            SSL_CTX_set_tlsext_use_srtp(sslCtx, "SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80");
            SSL_CTX_set_read_ahead(sslCtx, 1);

            ssl = SSL_new(sslCtx);
            rbio = BIO_new(BIO_s_mem());
            wbio = BIO_new(BIO_s_mem());
            SSL_set_bio(ssl, rbio, wbio);
            if (isDtlsClient) {
                SSL_set_connect_state(ssl);
            } else {
                SSL_set_accept_state(ssl);
            }
            const int r = SSL_do_handshake(ssl);
            flushWbioLocked(out);
            if (r == 1) {
                if (verifyPeerLocked() && initSrtpFromSslLocked()) {
                    dtlsReady.store(true);
                }
            }
        }
        for (const auto& p : out) sendRawIce(p.data(), p.size());
        if (dtlsReady.load()) sendPli();
        return true;
    }

    bool verifyPeerLocked() const {
        if (remoteFingerprint.empty()) return true;
        X509* peer = SSL_get_peer_certificate(ssl);
        if (!peer) return false;
        const std::string got = computeCertSha256(peer);
        X509_free(peer);
        return normalizeFp(got) == normalizeFp(remoteFingerprint);
    }

    void handleIncoming(const uint8_t* data, size_t len) {
        if (!alive.load(std::memory_order_acquire) || len == 0) return;

        if (isDtlsPacket(data, len)) {
            std::vector<std::vector<uint8_t>> out;
            bool justReady = false;
            {
                std::lock_guard<std::mutex> lock(dtlsMutex);
                if (!ssl || !rbio) return;
                BIO_write(rbio, data, static_cast<int>(len));
                if (!dtlsReady.load()) {
                    const int r = SSL_do_handshake(ssl);
                    flushWbioLocked(out);
                    if (r == 1 && verifyPeerLocked() && initSrtpFromSslLocked()) {
                        dtlsReady.store(true);
                        justReady = true;
                    }
                } else {
                    uint8_t scratch[1500];
                    SSL_read(ssl, scratch, sizeof(scratch));
                    flushWbioLocked(out);
                }
            }
            for (const auto& p : out) sendRawIce(p.data(), p.size());
            if (justReady) sendPli();
            return;
        }

        if (dtlsReady.load() && isRtpOrRtcp(data, len)) {
            std::vector<uint8_t> pkt(data, data + len);
            int pktLen = static_cast<int>(pkt.size());
            bool rtcpFlag = isRtcp(data, len);
            {
                std::lock_guard<std::mutex> lock(dtlsMutex);
                if (!srtpIn) return;
                if (rtcpFlag) {
                    if (srtp_unprotect_rtcp(srtpIn, pkt.data(), &pktLen) != srtp_err_status_ok) {
                        return;
                    }
                    return; // RTCP handled
                }
                if (srtp_unprotect(srtpIn, pkt.data(), &pktLen) != srtp_err_status_ok) {
                    return;
                }
            }
            if (pktLen < 12) return;
            const uint8_t cc = pkt[0] & 0x0F;
            const bool ext = (pkt[0] & 0x10) != 0;
            const bool marker = (pkt[1] & 0x80) != 0;
            const int pt = pkt[1] & 0x7F;
            const uint32_t ts = (static_cast<uint32_t>(pkt[4]) << 24) |
                                (static_cast<uint32_t>(pkt[5]) << 16) |
                                (static_cast<uint32_t>(pkt[6]) << 8) |
                                static_cast<uint32_t>(pkt[7]);
            size_t hdrLen = 12 + static_cast<size_t>(cc) * 4;
            if (hdrLen > static_cast<size_t>(pktLen)) return;
            if (ext) {
                if (hdrLen + 4 > static_cast<size_t>(pktLen)) return;
                const size_t extWords =
                    (static_cast<size_t>(pkt[hdrLen + 2]) << 8) | pkt[hdrLen + 3];
                hdrLen += 4 + extWords * 4;
                if (hdrLen > static_cast<size_t>(pktLen)) return;
            }
            const uint8_t* payload = pkt.data() + hdrLen;
            const size_t payloadLen = static_cast<size_t>(pktLen) - hdrLen;
            if (payloadLen == 0) return;

            owner->m_rtpPackets.fetch_add(1, std::memory_order_relaxed);

            std::lock_guard<std::mutex> dlock(decMutex);
            bytesInWin += static_cast<uint64_t>(pktLen);
            auto it = answer.ptToCodec.find(pt);
            const std::string codec = it != answer.ptToCodec.end() ? it->second : "h264";
            if (activeCodec != codec) {
                std::string derr;
                if (!decoder.init(codec, derr)) return;
                activeCodec = codec;
            }

            std::vector<uint8_t> au;
            bool complete = false;
            if (codec == "vp8") {
                complete = vp8Dep.push(payload, payloadLen, marker, au);
            } else {
                complete = h264Dep.push(payload, payloadLen, marker, au);
            }
            if (complete && !au.empty()) {
                auto img = decoder.decodePacket(au.data(), au.size(), ts);
                if (img && !img->empty()) {
                    owner->m_decodedFrames.fetch_add(1, std::memory_order_relaxed);
                    ++framesInWin;
                    ++frameSeq;
                    FrameCallback cb;
                    {
                        std::lock_guard<std::mutex> cblock(owner->m_cbMutex);
                        cb = owner->m_onFrame;
                    }
                    if (cb) cb(img, frameSeq);

                    const auto now = std::chrono::steady_clock::now();
                    const double winSec = std::chrono::duration<double>(now - lastStatus).count();
                    if (winSec >= 2.0) {
                        const int64_t kbps =
                            static_cast<int64_t>((bytesInWin * 8.0 / 1000.0) / winSec);
                        owner->emitState("online", framesInWin / winSec, kbps, img->width(),
                                         img->height(), codec, "");
                        lastStatus = now;
                        framesInWin = 0;
                        bytesInWin = 0;
                    }
                }
            }
        }
    }

    void cleanup() {
        alive.store(false, std::memory_order_release);
        if (!resourceUrl.empty()) {
            whepHttpRequest(http::verb::delete_, resourceUrl,
                            cfg.auth.value("bearer_token", ""), "", 3);
            resourceUrl.clear();
        }
        if (agent) {
            NiceAgent* a = agent;
            guint sid = streamId;
            agent = nullptr;
            streamId = 0;
            NiceLoop::instance().runSync([this, a, sid]() {
                if (sid != 0) {
                    nice_agent_attach_recv(a, sid, 1, NiceLoop::instance().context(), nullptr,
                                           nullptr);
                    nice_agent_remove_stream(a, sid);
                }
                g_signal_handlers_disconnect_by_data(a, this);
                g_object_unref(a);
            });
        }
        std::lock_guard<std::mutex> lock(dtlsMutex);
        if (srtpIn) {
            srtp_dealloc(srtpIn);
            srtpIn = nullptr;
        }
        if (srtpOut) {
            srtp_dealloc(srtpOut);
            srtpOut = nullptr;
        }
        if (ssl) {
            SSL_free(ssl);
            ssl = nullptr;
            rbio = nullptr;
            wbio = nullptr;
        }
        if (sslCtx) {
            SSL_CTX_free(sslCtx);
            sslCtx = nullptr;
        }
    }

    static void onCandidate(NiceAgent*, NiceCandidate* cand, gpointer ud) {
        auto* self = static_cast<Impl*>(ud);
        if (!self->alive.load()) return;
        gchar* sdp = nice_agent_generate_local_candidate_sdp(self->agent, cand);
        if (sdp) {
            std::string line(sdp);
            g_free(sdp);
            if (line.rfind("a=", 0) == 0) line = line.substr(2);
            std::lock_guard<std::mutex> lock(self->candMutex);
            self->localCandidates.push_back(trim(line));
        }
    }

    static void onGatherDone(NiceAgent*, guint, gpointer ud) {
        auto* self = static_cast<Impl*>(ud);
        {
            std::lock_guard<std::mutex> lock(self->candMutex);
            self->gatherDone = true;
        }
        self->gatherCv.notify_all();
    }

    static void onStateChanged(NiceAgent*, guint, guint, NiceComponentState st, gpointer ud) {
        auto* self = static_cast<Impl*>(ud);
        if (!self->alive.load()) return;
        if (st == NICE_COMPONENT_STATE_CONNECTED || st == NICE_COMPONENT_STATE_READY) {
            if (!self->iceReady.exchange(true)) {
                self->startDtls();
            }
        }
    }

    static void onRecv(NiceAgent*, guint, guint, guint len, gchar* buf, gpointer ud) {
        auto* self = static_cast<Impl*>(ud);
        self->handleIncoming(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(len));
    }
};

WhepStreamIn::WhepStreamIn(StreamConfig cfg) : m_cfg(std::move(cfg)) {}

WhepStreamIn::~WhepStreamIn() {
    stop();
}

void WhepStreamIn::setFrameCallback(FrameCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onFrame = std::move(cb);
}

void WhepStreamIn::setStateCallback(StateCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onState = std::move(cb);
}

void WhepStreamIn::emitState(const std::string& status,
                             double fps,
                             int64_t bitrateKbps,
                             int width,
                             int height,
                             const std::string& codec,
                             const std::string& err) {
    StateCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_cbMutex);
        cb = m_onState;
    }
    if (cb) {
        cb(StreamStatusUpdate{
            m_cfg.streamId, status, fps, bitrateKbps, width, height, codec, err, nowMs(),
        });
    }
}

bool WhepStreamIn::start() {
    if (m_running.exchange(true, std::memory_order_acq_rel)) return true;
    m_decodedFrames.store(0, std::memory_order_release);
    m_rtpPackets.store(0, std::memory_order_release);

    m_thread = std::thread([this] {
        emitState("connecting");
        auto impl = std::make_unique<Impl>();
        impl->owner = this;
        impl->cfg = m_cfg;
        impl->cert = LocalCert::generate();
        if (!impl->cert) {
            emitState("error", 0, 0, 0, 0, "", "Failed to generate DTLS certificate");
            m_running.store(false);
            return;
        }

        std::string localUfrag, localPwd;
        NiceLoop::instance().runSync([&]() {
            impl->agent = nice_agent_new(NiceLoop::instance().context(), NICE_COMPATIBILITY_RFC5245);
            g_object_set(G_OBJECT(impl->agent), "controlling-mode", TRUE, "upnp", FALSE,
                         "ice-trickle", TRUE, nullptr);
            if (m_cfg.extra.contains("stun_server") && m_cfg.extra.value("stun_port", 0) > 0) {
                g_object_set(G_OBJECT(impl->agent),
                             "stun-server", m_cfg.extra.value("stun_server", "").c_str(),
                             "stun-server-port", static_cast<guint>(m_cfg.extra.value("stun_port", 0)),
                             nullptr);
            }
            if (m_cfg.extra.value("include_loopback", true)) {
                NiceAddress addr;
                nice_address_init(&addr);
                if (nice_address_set_from_string(&addr, "127.0.0.1")) {
                    nice_agent_add_local_address(impl->agent, &addr);
                }
            }
            impl->streamId = nice_agent_add_stream(impl->agent, 1);
            gchar* u = nullptr;
            gchar* p = nullptr;
            nice_agent_get_local_credentials(impl->agent, impl->streamId, &u, &p);
            if (u) {
                localUfrag = u;
                g_free(u);
            }
            if (p) {
                localPwd = p;
                g_free(p);
            }
            g_signal_connect(impl->agent, "new-candidate-full", G_CALLBACK(Impl::onCandidate),
                             impl.get());
            g_signal_connect(impl->agent, "candidate-gathering-done",
                             G_CALLBACK(Impl::onGatherDone), impl.get());
            g_signal_connect(impl->agent, "component-state-changed",
                             G_CALLBACK(Impl::onStateChanged), impl.get());
            nice_agent_attach_recv(impl->agent, impl->streamId, 1, NiceLoop::instance().context(),
                                   Impl::onRecv, impl.get());
            nice_agent_gather_candidates(impl->agent, impl->streamId);
        });

        {
            std::unique_lock<std::mutex> lock(impl->candMutex);
            impl->gatherCv.wait_for(lock, std::chrono::seconds(3),
                                    [&] { return impl->gatherDone || !m_running.load(); });
        }

        if (!m_running.load()) return;

        std::vector<std::string> cands;
        {
            std::lock_guard<std::mutex> lock(impl->candMutex);
            cands = impl->localCandidates;
        }
        const std::string offer =
            buildWhepOffer(localUfrag, localPwd, impl->cert->fingerprint, cands);
        const std::string token = m_cfg.auth.value("bearer_token", "");
        auto reply = whepHttpRequest(http::verb::post, m_cfg.uri, token, offer, 8);
        if (!reply.error.empty() || (reply.status != 200 && reply.status != 201)) {
            emitState("error", 0, 0, 0, 0, "",
                      !reply.error.empty() ? reply.error
                                           : ("WHEP HTTP " + std::to_string(reply.status)));
            m_running.store(false);
            return;
        }

        impl->resourceUrl = resolveLocation(m_cfg.uri, reply.location);
        impl->answer = parseSdpAnswer(reply.body);
        impl->remoteFingerprint = impl->answer.fingerprint;
        impl->isDtlsClient = (impl->answer.setup != "active");

        NiceLoop::instance().runSync([&]() {
            if (!impl->answer.iceUfrag.empty() && !impl->answer.icePwd.empty()) {
                nice_agent_set_remote_credentials(impl->agent, impl->streamId,
                                                  impl->answer.iceUfrag.c_str(),
                                                  impl->answer.icePwd.c_str());
            }
            GSList* clist = nullptr;
            for (const auto& c : impl->answer.candidates) {
                const std::string line = (c.rfind("a=", 0) == 0) ? c : ("a=" + c);
                NiceCandidate* nc = nice_agent_parse_remote_candidate_sdp(
                    impl->agent, impl->streamId, line.c_str());
                if (nc) clist = g_slist_append(clist, nc);
            }
            if (clist) {
                nice_agent_set_remote_candidates(impl->agent, impl->streamId, 1, clist);
                g_slist_free_full(clist, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
            }
            nice_agent_peer_candidate_gathering_done(impl->agent, impl->streamId);
        });

        emitState("online", 0, 0, 0, 0, "webrtc", "");

        auto lastPli = std::chrono::steady_clock::now();
        while (m_running.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const auto now = std::chrono::steady_clock::now();
            if (impl->dtlsReady.load() && m_decodedFrames.load() == 0 &&
                now - lastPli > std::chrono::seconds(1)) {
                impl->sendPli();
                lastPli = now;
            }
        }
        impl->cleanup();
        emitState("stopped");
    });

    return true;
}

void WhepStreamIn::stop() {
    m_running.store(false, std::memory_order_release);
    if (m_thread.joinable()) {
        m_thread.join();
    }
}

bool WhepStreamIn::probe(const StreamConfig& cfg,
                         int timeoutMs,
                         StreamProbeInfo& outInfo,
                         std::string& errorOut) {
    WhepStreamIn client(cfg);
    std::mutex m;
    std::condition_variable cv;
    bool gotFrame = false;
    std::string lastErr;

    client.setFrameCallback([&](std::shared_ptr<const vision_core::ImageBuffer> frame, uint64_t) {
        if (!frame || frame->empty()) return;
        std::lock_guard<std::mutex> lock(m);
        if (!gotFrame) {
            outInfo.width = frame->width();
            outInfo.height = frame->height();
            outInfo.codec = "webrtc";
            outInfo.firstFrameJpeg = frame->encodeJpeg(80);
            gotFrame = true;
            cv.notify_all();
        }
    });
    client.setStateCallback([&](const StreamStatusUpdate& st) {
        if (st.status == "error" || st.status == "offline") {
            std::lock_guard<std::mutex> lock(m);
            lastErr = st.lastError;
            cv.notify_all();
        }
    });

    client.start();
    {
        std::unique_lock<std::mutex> lock(m);
        cv.wait_for(lock, std::chrono::milliseconds(std::max(1500, timeoutMs)),
                    [&] { return gotFrame || !lastErr.empty(); });
    }
    client.stop();
    if (!gotFrame) {
        errorOut = lastErr.empty() ? "WHEP probe timed out waiting for video frame" : lastErr;
        return false;
    }
    return true;
}

} // namespace vision_engine
