// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "WhepStreamIn.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string_view>
#include <system_error>
#include <utility>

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

#include "FFmpegVideoDecoder.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace framedag_engine {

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

std::string toLower(std::string_view s) {
    std::string out;
    out.resize(s.size());
    std::transform(s.begin(), s.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string_view trimView(std::string_view s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string trim(std::string_view s) {
    return std::string(trimView(s));
}

std::string normalizeFp(std::string_view fp) {
    std::string out;
    out.reserve(fp.size());
    for (unsigned char c : fp) {
        if (std::isxdigit(c)) out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

std::string computeCertSha256(const X509* cert) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (!cert || X509_digest(cert, EVP_sha256(), digest.data(), &len) != 1 || len == 0) return {};
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(static_cast<size_t>(len) * 3 - 1);
    for (unsigned int i = 0; i < len; ++i) {
        if (i > 0) out.push_back(':');
        out.push_back(kHex[(digest[i] >> 4) & 0x0F]);
        out.push_back(kHex[digest[i] & 0x0F]);
    }
    return out;
}

int verifyAlwaysOk(int, X509_STORE_CTX*) {
    // Peer authenticity is verified against SDP SHA-256 fingerprint.
    return 1;
}

struct SslCtxDeleter {
    void operator()(SSL_CTX* ctx) const noexcept {
        if (ctx) SSL_CTX_free(ctx);
    }
};

struct SslDeleter {
    void operator()(SSL* ssl) const noexcept {
        if (ssl) SSL_free(ssl);
    }
};

struct X509Deleter {
    void operator()(X509* x) const noexcept {
        if (x) X509_free(x);
    }
};

struct SrtpDeleter {
    void operator()(srtp_ctx_t* ctx) const noexcept {
        if (ctx) srtp_dealloc(ctx);
    }
};

struct NiceAgentDeleter {
    void operator()(NiceAgent* agent) const noexcept {
        if (agent) g_object_unref(agent);
    }
};

struct NiceCandidateListGuard {
    GSList* list = nullptr;
    ~NiceCandidateListGuard() {
        if (list) {
            g_slist_free_full(list, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
        }
    }
};

using SslCtxPtr = std::unique_ptr<SSL_CTX, SslCtxDeleter>;
using SslPtr = std::unique_ptr<SSL, SslDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using SrtpPtr = std::unique_ptr<srtp_ctx_t, SrtpDeleter>;
using NiceAgentPtr = std::unique_ptr<NiceAgent, NiceAgentDeleter>;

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
        if (X509_set_version(c->x509, 2) != 1) return nullptr;
        if (!ASN1_INTEGER_set(X509_get_serialNumber(c->x509),
                              static_cast<long>(randomU32() & 0x7fffffff))) {
            return nullptr;
        }
        if (!X509_gmtime_adj(X509_get_notBefore(c->x509), -3600)) return nullptr;
        if (!X509_gmtime_adj(X509_get_notAfter(c->x509), 365L * 86400L)) return nullptr;
        if (!X509_set_pubkey(c->x509, c->pkey)) return nullptr;
        X509_NAME* name = X509_get_subject_name(c->x509);
        if (!name) return nullptr;
        if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                        reinterpret_cast<const unsigned char*>("framedag-whep"),
                                        -1, -1, 0)) {
            return nullptr;
        }
        if (!X509_set_issuer_name(c->x509, name)) return nullptr;
        if (X509_sign(c->x509, c->pkey, EVP_sha256()) <= 0) return nullptr;
        c->fingerprint = computeCertSha256(c->x509);
        if (c->fingerprint.empty()) return nullptr;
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
        return ensureStarted() ? m_ctx : nullptr;
    }

    void runSync(std::function<void()> fn) {
        if (!ensureStarted()) {
            fn();
            return;
        }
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
        struct Holder {
            std::shared_ptr<Job> job;
        };
        auto job = std::make_shared<Job>();
        job->fn = std::move(fn);
        GSource* source = g_idle_source_new();
        if (!source) {
            job->fn();
            return;
        }
        auto* holder = new Holder{job};
        g_source_set_priority(source, G_PRIORITY_HIGH);
        g_source_set_callback(
            source,
            [](gpointer data) -> gboolean {
                auto* h = static_cast<Holder*>(data);
                if (h && h->job) {
                    h->job->fn();
                    {
                        std::lock_guard<std::mutex> lock(h->job->m);
                        h->job->done = true;
                    }
                    h->job->cv.notify_all();
                }
                return G_SOURCE_REMOVE;
            },
            holder,
            [](gpointer data) { delete static_cast<Holder*>(data); });
        const guint id = g_source_attach(source, m_ctx);
        g_source_unref(source);
        if (id == 0) {
            job->fn();
            return;
        }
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
    bool ensureStarted() {
        std::lock_guard<std::mutex> lock(m_initMutex);
        if (m_started) return true;
        if (m_failed) return false;
        GMainContext* ctx = g_main_context_new();
        if (!ctx) {
            m_failed = true;
            return false;
        }
        GMainLoop* loop = g_main_loop_new(ctx, FALSE);
        if (!loop) {
            g_main_context_unref(ctx);
            m_failed = true;
            return false;
        }
        m_ctx = ctx;
        m_loop = loop;
        auto readyPromise = std::make_shared<std::promise<void>>();
        auto readyFuture = readyPromise->get_future();
        try {
            m_thread = std::jthread([this, readyPromise](std::stop_token) {
                g_main_context_push_thread_default(m_ctx);
                readyPromise->set_value();
                g_main_loop_run(m_loop);
                g_main_context_pop_thread_default(m_ctx);
            });
        } catch (...) {
            m_ctx = nullptr;
            m_loop = nullptr;
            g_main_loop_unref(loop);
            g_main_context_unref(ctx);
            m_failed = true;
            return false;
        }
        readyFuture.wait();
        m_started = true;
        return true;
    }

    std::mutex m_initMutex;
    bool m_started = false;
    bool m_failed = false;
    GMainContext* m_ctx = nullptr;
    GMainLoop* m_loop = nullptr;
    std::jthread m_thread;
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
        req.set(http::field::user_agent, "FrameDAG-WHEP/1.0");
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

bool parseSdpAnswer(std::string_view sdp, ParsedAnswer& a, std::string& errorOut) {
    a = ParsedAnswer{};
    errorOut.clear();
    bool inVideo = false;
    size_t start = 0;
    while (start < sdp.size()) {
        const size_t nl = sdp.find('\n', start);
        const size_t lineLen = (nl == std::string_view::npos) ? sdp.size() - start : nl - start;
        const std::string_view line = trimView(sdp.substr(start, lineLen));
        if (line.starts_with("m=video")) {
            inVideo = true;
        } else if (line.starts_with("m=")) {
            inVideo = false;
        } else if (line.starts_with("a=ice-ufrag:")) {
            if (a.iceUfrag.empty() || inVideo) a.iceUfrag = trim(line.substr(12));
        } else if (line.starts_with("a=ice-pwd:")) {
            if (a.icePwd.empty() || inVideo) a.icePwd = trim(line.substr(10));
        } else if (line.starts_with("a=fingerprint:")) {
            const std::string_view rest = trimView(line.substr(14));
            const size_t sp = rest.find(' ');
            if (sp != std::string_view::npos) {
                a.fingerprint = trim(rest.substr(sp + 1));
            }
        } else if (line.starts_with("a=setup:")) {
            a.setup = toLower(trimView(line.substr(8)));
        } else if (line.starts_with("a=candidate:")) {
            a.candidates.emplace_back(trimView(line.substr(2))); // "candidate:..."
        } else if (inVideo && line.starts_with("a=rtpmap:")) {
            // a=rtpmap:96 H264/90000
            const std::string_view rest = trimView(line.substr(9));
            const size_t sp = rest.find(' ');
            if (sp != std::string_view::npos) {
                const std::string_view ptStr = rest.substr(0, sp);
                int pt = 0;
                const auto [ptr, ec] =
                    std::from_chars(ptStr.data(), ptStr.data() + ptStr.size(), pt);
                if (ec != std::errc{} || ptr != ptStr.data() + ptStr.size() || pt < 0 ||
                    pt > 127) {
                    errorOut = "Invalid SDP rtpmap payload type: " + std::string(ptStr);
                    return false;
                }
                const std::string_view enc = rest.substr(sp + 1);
                const size_t slash = enc.find('/');
                a.ptToCodec[pt] =
                    toLower(slash == std::string_view::npos ? enc : enc.substr(0, slash));
            }
        } else if (inVideo && line.starts_with("a=ssrc:") && a.remoteVideoSsrc == 0) {
            const std::string_view rest = trimView(line.substr(7));
            const size_t sp = rest.find(' ');
            const std::string_view numStr =
                sp == std::string_view::npos ? rest : rest.substr(0, sp);
            uint32_t ssrc = 0;
            const auto [ptr, ec] =
                std::from_chars(numStr.data(), numStr.data() + numStr.size(), ssrc);
            if (ec == std::errc{} && ptr == numStr.data() + numStr.size()) {
                a.remoteVideoSsrc = ssrc;
            }
        }
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }
    return true;
}

std::string buildWhepOffer(const std::string& ufrag,
                           const std::string& pwd,
                           const std::string& fingerprint,
                           const std::vector<std::string>& localCandidates) {
    std::ostringstream s;
    s << "v=0\r\n"
      << "o=- 100001 2 IN IP4 127.0.0.1\r\n"
      << "s=FrameDAG-WHEP\r\n"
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

constexpr std::array<uint8_t, 4> kAnnexBStartCode{0x00, 0x00, 0x00, 0x01};
constexpr size_t kMaxDepacketizerFrameBytes = 4 * 1024 * 1024;

bool appendBounded(std::vector<uint8_t>& dst,
                   const uint8_t* data,
                   size_t len,
                   size_t limit) {
    if (len > limit || dst.size() > limit - len) return false;
    if (len > 0) dst.insert(dst.end(), data, data + len);
    return true;
}

bool appendStartCodeBounded(std::vector<uint8_t>& dst, size_t limit) {
    return appendBounded(dst, kAnnexBStartCode.data(), kAnnexBStartCode.size(), limit);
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
        if (!appendBounded(frameBuf, payload + off, len - off, kMaxDepacketizerFrameBytes)) {
            frameBuf.clear();
            return false;
        }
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
    auto fail = [&] {
        reset();
        return false;
    };
    auto appendFua = [&](const uint8_t* data, size_t n) {
        return appendBounded(fuaBuf, data, n, kMaxFrameBytes);
    };
    const uint8_t nalType = payload[0] & 0x1F;

    if (nalType >= 1 && nalType <= 23) {
        // Single NAL unit
        if (!appendStartCodeBounded(frameBuf, kMaxFrameBytes) ||
            !appendBounded(frameBuf, payload, len, kMaxFrameBytes)) {
            return fail();
        }
    } else if (nalType == 24) {
        // STAP-A
        size_t off = 1;
        while (off + 2 <= len) {
            const uint16_t naluSize =
                static_cast<uint16_t>((payload[off] << 8) | payload[off + 1]);
            off += 2;
            if (naluSize == 0 || naluSize > len - off) break;
            if (!appendStartCodeBounded(frameBuf, kMaxFrameBytes) ||
                !appendBounded(frameBuf, payload + off, naluSize, kMaxFrameBytes)) {
                return fail();
            }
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
            if (!appendStartCodeBounded(fuaBuf, kMaxFrameBytes)) return fail();
            const uint8_t nalHeader = static_cast<uint8_t>((fuIndicator & 0xE0) | origType);
            if (!appendFua(&nalHeader, 1) || !appendFua(payload + 2, len - 2)) return fail();
            inFua = true;
        } else if (inFua) {
            if (!appendFua(payload + 2, len - 2)) return fail();
        }
        if (end && inFua) {
            if (!appendBounded(frameBuf, fuaBuf.data(), fuaBuf.size(), kMaxFrameBytes)) {
                return fail();
            }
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

    NiceAgentPtr agent;
    guint streamId = 0;
    std::mutex candMutex;
    std::vector<std::string> localCandidates;
    bool gatherDone = false;
    std::condition_variable gatherCv;

    std::atomic<bool> iceReady{false};
    std::atomic<bool> dtlsReady{false};
    std::atomic<bool> alive{true};
    std::atomic<bool> cleanedUp{false};
    std::string resourceUrl;

    // DTLS & SRTP
    std::mutex dtlsMutex;
    SslCtxPtr sslCtx;
    SslPtr ssl;
    BIO* rbio = nullptr; // owned by ssl
    BIO* wbio = nullptr; // owned by ssl
    SrtpPtr srtpIn;
    SrtpPtr srtpOut;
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
        nice_agent_send(agent.get(), streamId, 1, static_cast<guint>(len),
                        reinterpret_cast<const gchar*>(data));
    }

    void sendPli() {
        std::lock_guard<std::mutex> lock(dtlsMutex);
        if (!dtlsReady.load() || !srtpOut || answer.remoteVideoSsrc == 0) return;
        std::array<uint8_t, 12 + SRTP_MAX_TRAILER_LEN> buf{};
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
        if (srtp_protect_rtcp(srtpOut.get(), buf.data(), &len) == srtp_err_status_ok) {
            sendRawIce(buf.data(), static_cast<size_t>(len));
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
        if (!ssl) return false;
        SRTP_PROTECTION_PROFILE* profile = SSL_get_selected_srtp_profile(ssl.get());
        if (!profile) return false;
        const bool useGcm = (profile->id == SRTP_AEAD_AES_128_GCM);
        constexpr size_t keyLen = 16;
        const size_t saltLen = useGcm ? 12 : 14;

        std::vector<uint8_t> mat(2 * (keyLen + saltLen), 0);
        constexpr const char kLabel[] = "EXTRACTOR-dtls_srtp";
        if (SSL_export_keying_material(ssl.get(), mat.data(), mat.size(), kLabel,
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

        srtp_t createdIn = nullptr;
        srtp_t createdOut = nullptr;
        if (srtp_create(&createdIn, &polIn) != srtp_err_status_ok) return false;
        if (srtp_create(&createdOut, &polOut) != srtp_err_status_ok) {
            srtp_dealloc(createdIn);
            return false;
        }
        srtpIn.reset(createdIn);
        srtpOut.reset(createdOut);
        return true;
    }

    bool startDtls() {
        std::vector<std::vector<uint8_t>> out;
        {
            std::lock_guard<std::mutex> lock(dtlsMutex);
            if (ssl) return true;
            if (!cert || !cert->x509 || !cert->pkey) return false;
            SslCtxPtr newCtx(SSL_CTX_new(DTLS_method()));
            if (!newCtx) return false;
            SSL_CTX_set_verify(newCtx.get(), SSL_VERIFY_PEER, verifyAlwaysOk);
            if (SSL_CTX_use_certificate(newCtx.get(), cert->x509) != 1) return false;
            if (SSL_CTX_use_PrivateKey(newCtx.get(), cert->pkey) != 1) return false;
            if (SSL_CTX_set_tlsext_use_srtp(
                    newCtx.get(), "SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80") != 0) {
                return false;
            }
            SSL_CTX_set_read_ahead(newCtx.get(), 1);

            SslPtr newSsl(SSL_new(newCtx.get()));
            if (!newSsl) return false;
            BIO* newRbio = BIO_new(BIO_s_mem());
            if (!newRbio) return false;
            BIO* newWbio = BIO_new(BIO_s_mem());
            if (!newWbio) {
                BIO_free(newRbio);
                return false;
            }
            SSL_set_bio(newSsl.get(), newRbio, newWbio);
            sslCtx = std::move(newCtx);
            ssl = std::move(newSsl);
            rbio = newRbio;
            wbio = newWbio;
            if (isDtlsClient) {
                SSL_set_connect_state(ssl.get());
            } else {
                SSL_set_accept_state(ssl.get());
            }
            const int r = SSL_do_handshake(ssl.get());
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
        if (remoteFingerprint.empty()) return false;
        if (!ssl) return false;
        X509Ptr peer(SSL_get1_peer_certificate(ssl.get()));
        if (!peer) return false;
        const std::string got = computeCertSha256(peer.get());
        return normalizeFp(got) == normalizeFp(remoteFingerprint);
    }

    void handleIncoming(const uint8_t* data, size_t len) {
        if (!alive.load(std::memory_order_acquire) || len == 0) return;

        if (isDtlsPacket(data, len)) {
            if (len > static_cast<size_t>(std::numeric_limits<int>::max())) return;
            std::vector<std::vector<uint8_t>> out;
            bool justReady = false;
            {
                std::lock_guard<std::mutex> lock(dtlsMutex);
                if (!ssl || !rbio) return;
                const int written = BIO_write(rbio, data, static_cast<int>(len));
                if (written != static_cast<int>(len)) return;
                if (!dtlsReady.load()) {
                    const int r = SSL_do_handshake(ssl.get());
                    flushWbioLocked(out);
                    if (r == 1 && verifyPeerLocked() && initSrtpFromSslLocked()) {
                        dtlsReady.store(true);
                        justReady = true;
                    }
                } else {
                    std::array<uint8_t, 1500> scratch{};
                    SSL_read(ssl.get(), scratch.data(), static_cast<int>(scratch.size()));
                    flushWbioLocked(out);
                }
            }
            for (const auto& p : out) sendRawIce(p.data(), p.size());
            if (justReady) sendPli();
            return;
        }

        if (dtlsReady.load() && isRtpOrRtcp(data, len)) {
            if (len > static_cast<size_t>(std::numeric_limits<int>::max())) return;
            std::vector<uint8_t> pkt(data, data + len);
            int pktLen = static_cast<int>(pkt.size());
            bool rtcpFlag = isRtcp(data, len);
            {
                std::lock_guard<std::mutex> lock(dtlsMutex);
                if (!srtpIn) return;
                if (rtcpFlag) {
                    if (srtp_unprotect_rtcp(srtpIn.get(), pkt.data(), &pktLen) !=
                        srtp_err_status_ok) {
                        return;
                    }
                    return; // RTCP handled
                }
                if (srtp_unprotect(srtpIn.get(), pkt.data(), &pktLen) != srtp_err_status_ok) {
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

            std::shared_ptr<framedag_core::ImageBuffer> outImg;
            FrameCallback frameCb;
            uint64_t outSeq = 0;
            bool emitOnline = false;
            std::string emitCodec;
            double emitFps = 0.0;
            int64_t emitKbps = 0;
            int emitW = 0;
            int emitH = 0;
            {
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
                        outSeq = frameSeq;
                        outImg = std::move(img);
                        {
                            std::lock_guard<std::mutex> cblock(owner->m_cbMutex);
                            frameCb = owner->m_onFrame;
                        }
                        const auto now = std::chrono::steady_clock::now();
                        const double winSec =
                            std::chrono::duration<double>(now - lastStatus).count();
                        if (winSec >= 2.0) {
                            emitOnline = true;
                            emitKbps =
                                static_cast<int64_t>((bytesInWin * 8.0 / 1000.0) / winSec);
                            emitFps = framesInWin / winSec;
                            emitW = outImg->width();
                            emitH = outImg->height();
                            emitCodec = codec;
                            lastStatus = now;
                            framesInWin = 0;
                            bytesInWin = 0;
                        }
                    }
                }
            }
            if (outImg) {
                if (frameCb) frameCb(outImg, outSeq);
                if (emitOnline) {
                    owner->emitState("online", emitFps, emitKbps, emitW, emitH, emitCodec, "");
                }
            }
        }
    }

    void cleanup() {
        if (cleanedUp.exchange(true, std::memory_order_acq_rel)) return;
        alive.store(false, std::memory_order_release);
        std::string url = std::move(resourceUrl);
        resourceUrl.clear();
        if (!url.empty()) {
            whepHttpRequest(http::verb::delete_, url, cfg.auth.value("bearer_token", ""), "", 3);
        }
        if (agent) {
            const guint sid = streamId;
            streamId = 0;
            GMainContext* loopCtx = NiceLoop::instance().context();
            NiceLoop::instance().runSync([this, sid, loopCtx]() {
                NiceAgent* a = agent.get();
                if (!a) return;
                if (sid != 0) {
                    nice_agent_attach_recv(a, sid, 1, loopCtx, nullptr, nullptr);
                    nice_agent_remove_stream(a, sid);
                }
                g_signal_handlers_disconnect_by_data(a, this);
                agent.reset();
            });
        }
        std::lock_guard<std::mutex> lock(dtlsMutex);
        srtpIn.reset();
        srtpOut.reset();
        if (ssl) {
            ssl.reset();
            rbio = nullptr;
            wbio = nullptr;
        }
        sslCtx.reset();
    }

    static void onCandidate(NiceAgent*, NiceCandidate* cand, gpointer ud) {
        auto* self = static_cast<Impl*>(ud);
        if (!self->alive.load() || !self->agent) return;
        gchar* sdp = nice_agent_generate_local_candidate_sdp(self->agent.get(), cand);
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
    if (m_thread.joinable()) m_thread.join();
    m_decodedFrames.store(0, std::memory_order_release);
    m_rtpPackets.store(0, std::memory_order_release);

    m_thread = std::jthread([this](std::stop_token stopToken) {
        const auto active = [&] {
            return !stopToken.stop_requested() && m_running.load(std::memory_order_acquire);
        };
        emitState("connecting");
        auto impl = std::make_unique<Impl>();
        impl->owner = this;
        impl->cfg = m_cfg;
        impl->cert = LocalCert::generate();
        if (!impl->cert) {
            emitState("error", 0, 0, 0, 0, "", "Failed to generate DTLS certificate");
            m_running.store(false, std::memory_order_release);
            return;
        }

        GMainContext* loopCtx = NiceLoop::instance().context();
        if (!loopCtx) {
            emitState("error", 0, 0, 0, 0, "", "Failed to initialize GLib main loop");
            m_running.store(false, std::memory_order_release);
            return;
        }

        std::string localUfrag;
        std::string localPwd;
        bool setupOk = true;
        std::string setupErr;
        NiceLoop::instance().runSync([&]() {
            impl->agent.reset(nice_agent_new(loopCtx, NICE_COMPATIBILITY_RFC5245));
            if (!impl->agent) {
                setupOk = false;
                setupErr = "Failed to create libnice agent";
                return;
            }
            g_object_set(G_OBJECT(impl->agent.get()), "controlling-mode", TRUE, "upnp", FALSE,
                         "ice-trickle", TRUE, nullptr);
            if (m_cfg.extra.contains("stun_server") && m_cfg.extra.value("stun_port", 0) > 0) {
                g_object_set(G_OBJECT(impl->agent.get()),
                             "stun-server", m_cfg.extra.value("stun_server", "").c_str(),
                             "stun-server-port",
                             static_cast<guint>(m_cfg.extra.value("stun_port", 0)), nullptr);
            }
            if (m_cfg.extra.value("include_loopback", true)) {
                NiceAddress addr;
                nice_address_init(&addr);
                if (nice_address_set_from_string(&addr, "127.0.0.1")) {
                    nice_agent_add_local_address(impl->agent.get(), &addr);
                }
            }
            impl->streamId = nice_agent_add_stream(impl->agent.get(), 1);
            if (impl->streamId == 0) {
                setupOk = false;
                setupErr = "Failed to add libnice stream";
                return;
            }
            gchar* u = nullptr;
            gchar* p = nullptr;
            if (!nice_agent_get_local_credentials(impl->agent.get(), impl->streamId, &u, &p) ||
                !u || !p) {
                g_free(u);
                g_free(p);
                setupOk = false;
                setupErr = "Failed to get libnice ICE credentials";
                return;
            }
            localUfrag = u;
            localPwd = p;
            g_free(u);
            g_free(p);
            g_signal_connect(impl->agent.get(), "new-candidate-full",
                             G_CALLBACK(Impl::onCandidate), impl.get());
            g_signal_connect(impl->agent.get(), "candidate-gathering-done",
                             G_CALLBACK(Impl::onGatherDone), impl.get());
            g_signal_connect(impl->agent.get(), "component-state-changed",
                             G_CALLBACK(Impl::onStateChanged), impl.get());
            if (!nice_agent_attach_recv(impl->agent.get(), impl->streamId, 1, loopCtx,
                                        Impl::onRecv, impl.get())) {
                setupOk = false;
                setupErr = "Failed to attach libnice receive handler";
                return;
            }
            if (!nice_agent_gather_candidates(impl->agent.get(), impl->streamId)) {
                setupOk = false;
                setupErr = "Failed to start ICE candidate gathering";
                return;
            }
        });

        if (!setupOk) {
            emitState("error", 0, 0, 0, 0, "", setupErr);
            m_running.store(false, std::memory_order_release);
            return;
        }
        if (!active()) return;

        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            std::unique_lock<std::mutex> lock(impl->candMutex);
            while (!impl->gatherDone && active() &&
                   std::chrono::steady_clock::now() < deadline) {
                impl->gatherCv.wait_for(lock, std::chrono::milliseconds(100));
            }
        }

        if (!active()) return;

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
                      !reply.error.empty()
                          ? reply.error
                          : ("WHEP HTTP " + std::to_string(reply.status)));
            m_running.store(false, std::memory_order_release);
            return;
        }

        impl->resourceUrl = resolveLocation(m_cfg.uri, reply.location);
        ParsedAnswer parsedAnswer;
        std::string sdpError;
        if (!parseSdpAnswer(reply.body, parsedAnswer, sdpError)) {
            emitState("error", 0, 0, 0, 0, "", sdpError);
            m_running.store(false, std::memory_order_release);
            return;
        }
        if (parsedAnswer.fingerprint.empty()) {
            emitState("error", 0, 0, 0, 0, "", "WHEP SDP missing DTLS fingerprint");
            m_running.store(false, std::memory_order_release);
            return;
        }
        impl->answer = std::move(parsedAnswer);
        impl->remoteFingerprint = impl->answer.fingerprint;
        impl->isDtlsClient = (impl->answer.setup != "active");

        NiceLoop::instance().runSync([&]() {
            NiceAgent* a = impl->agent.get();
            if (!a || impl->streamId == 0) return;
            if (!impl->answer.iceUfrag.empty() && !impl->answer.icePwd.empty()) {
                nice_agent_set_remote_credentials(a, impl->streamId,
                                                  impl->answer.iceUfrag.c_str(),
                                                  impl->answer.icePwd.c_str());
            }
            NiceCandidateListGuard clist;
            for (const auto& c : impl->answer.candidates) {
                const std::string line = c.rfind("a=", 0) == 0 ? c : ("a=" + c);
                NiceCandidate* nc =
                    nice_agent_parse_remote_candidate_sdp(a, impl->streamId, line.c_str());
                if (nc) clist.list = g_slist_append(clist.list, nc);
            }
            if (clist.list) {
                nice_agent_set_remote_candidates(a, impl->streamId, 1, clist.list);
            }
            nice_agent_peer_candidate_gathering_done(a, impl->streamId);
        });

        emitState("online", 0, 0, 0, 0, "webrtc", "");

        auto lastPli = std::chrono::steady_clock::now();
        {
            std::unique_lock<std::mutex> stopLock(m_stopMutex);
            while (active()) {
                m_stopCv.wait_for(stopLock, std::chrono::milliseconds(100), [&] {
                    return !active();
                });
                if (!active()) break;
                const auto now = std::chrono::steady_clock::now();
                if (impl->dtlsReady.load() && m_decodedFrames.load() == 0 &&
                    now - lastPli > std::chrono::seconds(1)) {
                    impl->sendPli();
                    lastPli = now;
                }
            }
        }
        impl->cleanup();
        emitState("stopped");
    });

    return true;
}

void WhepStreamIn::stop() {
    m_thread.request_stop();
    m_running.store(false, std::memory_order_release);
    m_stopCv.notify_all();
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

    client.setFrameCallback([&](std::shared_ptr<const framedag_core::ImageBuffer> frame, uint64_t) {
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

} // namespace framedag_engine
