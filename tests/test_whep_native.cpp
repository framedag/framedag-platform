// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iomanip>
#include <memory>
#include <mutex>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nice/agent.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <srtp2/srtp.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}

#include "stream/WhepStreamIn.h"
#include "test_support.h"

namespace {

using namespace framedag_test;
using namespace std::chrono_literals;

bool gplEncodersAllowed() {
    const char* v = std::getenv("FRAMEDAG_ALLOW_GPL_ENCODERS");
    if (!v || !*v) return false;
    const std::string s(v);
    return s == "1" || s == "true" || s == "TRUE" || s == "yes" || s == "YES" ||
           s == "on" || s == "ON";
}

const AVCodec* findH264Encoder() {
    if (const AVCodec* enc = avcodec_find_encoder_by_name("libopenh264")) {
        return enc;
    }
    if (gplEncodersAllowed()) {
        if (const AVCodec* enc = avcodec_find_encoder_by_name("libx264")) {
            return enc;
        }
    }
    return nullptr;
}

struct AvCodecContextDeleter {
    void operator()(AVCodecContext* p) const noexcept {
        if (p) avcodec_free_context(&p);
    }
};

struct AvFrameDeleter {
    void operator()(AVFrame* p) const noexcept {
        if (p) av_frame_free(&p);
    }
};

struct AvPacketDeleter {
    void operator()(AVPacket* p) const noexcept {
        if (p) av_packet_free(&p);
    }
};

using AvCodecContextPtr = std::unique_ptr<AVCodecContext, AvCodecContextDeleter>;
using AvFramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;
using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;

struct GMainContextDeleter {
    void operator()(GMainContext* p) const noexcept {
        if (p) g_main_context_unref(p);
    }
};

struct GMainLoopDeleter {
    void operator()(GMainLoop* p) const noexcept {
        if (p) g_main_loop_unref(p);
    }
};

struct GObjectDeleter {
    void operator()(gpointer p) const noexcept {
        if (p) g_object_unref(p);
    }
};

struct GFreeDeleter {
    void operator()(gpointer p) const noexcept {
        if (p) g_free(p);
    }
};

using GMainContextPtr = std::unique_ptr<GMainContext, GMainContextDeleter>;
using GMainLoopPtr = std::unique_ptr<GMainLoop, GMainLoopDeleter>;
using NiceAgentPtr = std::unique_ptr<NiceAgent, GObjectDeleter>;
using GCharPtr = std::unique_ptr<gchar, GFreeDeleter>;

struct SrtpHolder {
    srtp_t ctx = nullptr;
    SrtpHolder() = default;
    SrtpHolder(const SrtpHolder&) = delete;
    SrtpHolder& operator=(const SrtpHolder&) = delete;
    ~SrtpHolder() {
        if (ctx) srtp_dealloc(ctx);
    }
};

std::string certFingerprint(X509* cert) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int len = 0;
    if (X509_digest(cert, EVP_sha256(), digest.data(), &len) != 1) return {};
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setfill('0');
    const std::span<const unsigned char> bytes(digest.data(), len);
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i) oss << ':';
        oss << std::setw(2) << static_cast<unsigned int>(bytes[i]);
    }
    return oss.str();
}

std::string parseAttr(const std::string& sdp, const std::string& prefix) {
    std::istringstream iss(sdp);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind(prefix, 0) == 0) return line.substr(prefix.size());
    }
    return {};
}

std::vector<std::string> parseCandidates(const std::string& sdp) {
    std::vector<std::string> out;
    std::istringstream iss(sdp);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("a=candidate:", 0) == 0) out.push_back(line.substr(2));
    }
    return out;
}

std::vector<uint8_t> encodeOneH264Idr(int w, int h) {
    const AVCodec* enc = findH264Encoder();
    if (!enc) return {};
    AVCodecContext* rawCtx = avcodec_alloc_context3(enc);
    if (!rawCtx) return {};
    AvCodecContextPtr ctx(rawCtx, AvCodecContextDeleter{});
    ctx->width = w;
    ctx->height = h;
    ctx->time_base = {1, 15};
    ctx->framerate = {15, 1};
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->gop_size = 1;
    ctx->max_b_frames = 0;
    av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
    av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
    if (avcodec_open2(ctx.get(), enc, nullptr) < 0) return {};

    AVFrame* rawFrame = av_frame_alloc();
    if (!rawFrame) return {};
    AvFramePtr f(rawFrame, AvFrameDeleter{});
    f->format = ctx->pix_fmt;
    f->width = w;
    f->height = h;
    if (av_frame_get_buffer(f.get(), 32) < 0) return {};
    std::ranges::fill(
        std::span<uint8_t>(f->data[0], static_cast<size_t>(f->linesize[0]) * h),
        uint8_t{180});
    std::ranges::fill(
        std::span<uint8_t>(f->data[1], static_cast<size_t>(f->linesize[1]) * h / 2),
        uint8_t{128});
    std::ranges::fill(
        std::span<uint8_t>(f->data[2], static_cast<size_t>(f->linesize[2]) * h / 2),
        uint8_t{128});
    f->pts = 0;
    f->pict_type = AV_PICTURE_TYPE_I;

    AVPacket* rawPkt = av_packet_alloc();
    if (!rawPkt) return {};
    AvPacketPtr pkt(rawPkt, AvPacketDeleter{});
    std::vector<uint8_t> out;
    if (avcodec_send_frame(ctx.get(), f.get()) == 0 &&
        avcodec_receive_packet(ctx.get(), pkt.get()) == 0) {
        out.assign(pkt->data, pkt->data + pkt->size);
    }
    avcodec_send_frame(ctx.get(), nullptr);
    while (out.empty() && avcodec_receive_packet(ctx.get(), pkt.get()) == 0) {
        out.assign(pkt->data, pkt->data + pkt->size);
    }
    return out;
}

std::vector<std::vector<uint8_t>> splitAnnexBNalus(std::span<const uint8_t> buf) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < buf.size(); ++i) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            starts.push_back(i + 3);
            i += 2;
        } else if (i + 4 < buf.size() && buf[i] == 0 && buf[i + 1] == 0 &&
                   buf[i + 2] == 0 && buf[i + 3] == 1) {
            starts.push_back(i + 4);
            i += 3;
        }
    }
    std::vector<std::vector<uint8_t>> nalus;
    for (size_t idx = 0; idx < starts.size(); ++idx) {
        size_t s = starts[idx];
        size_t e = (idx + 1 < starts.size()) ? starts[idx + 1] : buf.size();
        while (e > s && buf[e - 1] == 0) --e;
        if (e > s) nalus.emplace_back(buf.begin() + static_cast<ptrdiff_t>(s),
                                     buf.begin() + static_cast<ptrdiff_t>(e));
    }
    return nalus;
}

} // namespace

TEST(WhepNativeTest, H264DepacketizerSingleStapAFuA) {
    framedag_engine::WhepStreamIn::H264Depacketizer dep;
    std::vector<uint8_t> out;

    // Single NAL (SPS type 7) + FU-A fragmented IDR (type 5)
    const std::array<uint8_t, 4> sps = {0x67, 0x42, 0xE0, 0x1F};
    EXPECT_FALSE(dep.push(sps.data(), sps.size(), false, out));

    const std::array<uint8_t, 4> fuStart = {0x7C, 0x85, 0x11, 0x22};
    const std::array<uint8_t, 4> fuEnd = {0x7C, 0x45, 0x33, 0x44};
    EXPECT_FALSE(dep.push(fuStart.data(), fuStart.size(), false, out));
    ASSERT_TRUE(dep.push(fuEnd.data(), fuEnd.size(), true, out));
    // Expect 00 00 00 01 67 42 E0 1F 00 00 00 01 65 11 22 33 44
    ASSERT_EQ(out.size(), 17u);
    EXPECT_EQ(out[4], 0x67);
    EXPECT_EQ(out[12], 0x65);
    EXPECT_EQ(out[16], 0x44);
}

TEST(WhepNativeTest, LoopbackWhepIceDtlsSrtpH264EndToEnd) {
    auto h264Frame = encodeOneH264Idr(160, 120);
    auto nalus = splitAnnexBNalus(h264Frame);
    if (nalus.empty()) {
        GTEST_SKIP() << "No H.264 encoder available (install libopenh264 or set "
                        "FRAMEDAG_ALLOW_GPL_ENCODERS=1 to permit libx264 in tests)";
    }

    ASSERT_EQ(srtp_init(), srtp_err_status_ok);
    ScopeExit srtpGuard([] { srtp_shutdown(); });

    // Generate server DTLS cert
    PkeyPtr pkey(EVP_EC_gen("P-256"), &EVP_PKEY_free);
    ASSERT_NE(pkey.get(), nullptr);
    X509Ptr x509(X509_new(), &X509_free);
    ASSERT_NE(x509.get(), nullptr);
    X509_set_version(x509.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x509.get()), 42);
    X509_gmtime_adj(X509_get_notBefore(x509.get()), -3600);
    X509_gmtime_adj(X509_get_notAfter(x509.get()), 3600 * 24);
    X509_set_pubkey(x509.get(), pkey.get());
    X509_NAME* nm = X509_get_subject_name(x509.get());
    X509_NAME_add_entry_by_txt(
        nm, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("whep-test-srv"), -1, -1, 0);
    X509_set_issuer_name(x509.get(), nm);
    ASSERT_GT(X509_sign(x509.get(), pkey.get(), EVP_sha256()), 0);
    const std::string srvFp = certFingerprint(x509.get());
    ASSERT_FALSE(srvFp.empty());

    // Server GLib loop for libnice
    GMainContextPtr gctx(g_main_context_new(), GMainContextDeleter{});
    ASSERT_NE(gctx.get(), nullptr);
    GMainLoopPtr gloop(g_main_loop_new(gctx.get(), FALSE), GMainLoopDeleter{});
    ASSERT_NE(gloop.get(), nullptr);
    std::jthread gthread([&]() {
        g_main_context_push_thread_default(gctx.get());
        g_main_loop_run(gloop.get());
        g_main_context_pop_thread_default(gctx.get());
    });
    ScopeExit gloopQuit([&]() {
        if (gthread.joinable() && gloop) g_main_loop_quit(gloop.get());
    });
    ASSERT_TRUE(pollFor(1s, [&] { return g_main_loop_is_running(gloop.get()) != FALSE; }, 1ms))
        << "GLib main loop thread did not start";

    SslCtxPtr sslCtx(SSL_CTX_new(DTLS_method()), &SSL_CTX_free);
    ASSERT_NE(sslCtx.get(), nullptr);
    SSL_CTX_set_verify(sslCtx.get(), SSL_VERIFY_PEER, [](int, X509_STORE_CTX*) { return 1; });
    SSL_CTX_use_certificate(sslCtx.get(), x509.get());
    SSL_CTX_use_PrivateKey(sslCtx.get(), pkey.get());
    SSL_CTX_set_tlsext_use_srtp(sslCtx.get(),
                                "SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80");
    SSL_CTX_set_read_ahead(sslCtx.get(), 1);
    SslPtr ssl(SSL_new(sslCtx.get()), &SSL_free);
    ASSERT_NE(ssl.get(), nullptr);
    BioPtr rbioHolder(BIO_new(BIO_s_mem()), &BIO_free);
    BioPtr wbioHolder(BIO_new(BIO_s_mem()), &BIO_free);
    ASSERT_NE(rbioHolder.get(), nullptr);
    ASSERT_NE(wbioHolder.get(), nullptr);
    BIO* rbio = rbioHolder.release();
    BIO* wbio = wbioHolder.release();
    SSL_set_bio(ssl.get(), rbio, wbio); // ssl owns rbio/wbio now
    SSL_set_accept_state(ssl.get());

    NiceAgent* agentRaw = nullptr;
    guint sid = 0;
    SrtpHolder srtpOut;

    std::mutex sm;
    std::condition_variable scv;
    std::vector<std::string> srvCands;
    bool gatherDone = false;
    std::atomic<bool> dtlsReady{false};
    std::atomic<bool> deleteReceived{false};

    auto flushWbio = [&]() {
        while (BIO_pending(wbio) > 0) {
            const int p = BIO_pending(wbio);
            std::vector<uint8_t> b(static_cast<size_t>(p));
            const int n = BIO_read(wbio, b.data(), p);
            if (n > 0 && agentRaw) {
                nice_agent_send(agentRaw, sid, 1, static_cast<guint>(n),
                                reinterpret_cast<const gchar*>(b.data()));
            }
        }
    };

    struct SrvState {
        std::vector<std::string>* cands;
        bool* done;
        std::mutex* m;
        std::condition_variable* cv;
        SSL* ssl;
        BIO* rbio;
        std::function<void()> flush;
        std::atomic<bool>* ready;
        srtp_t* srtpOut;
    } st{&srvCands, &gatherDone, &sm, &scv, ssl.get(), rbio, flushWbio, &dtlsReady, &srtpOut.ctx};

    NiceAgentPtr agent(nice_agent_new(gctx.get(), NICE_COMPATIBILITY_RFC5245));
    ASSERT_NE(agent.get(), nullptr);
    agentRaw = agent.get();
    ScopeExit removeStream([&] {
        if (agent && sid != 0) nice_agent_remove_stream(agent.get(), sid);
    });
    g_object_set(G_OBJECT(agent.get()), "controlling-mode", FALSE, "upnp", FALSE,
                 "ice-trickle", TRUE, nullptr);
    NiceAddress laddr;
    nice_address_init(&laddr);
    nice_address_set_from_string(&laddr, "127.0.0.1");
    nice_agent_add_local_address(agent.get(), &laddr);
    sid = nice_agent_add_stream(agent.get(), 1);
    ASSERT_NE(sid, 0u);

    g_signal_connect(
        agent.get(), "new-candidate-full",
        G_CALLBACK(+[](NiceAgent* a, NiceCandidate* c, gpointer ud) {
            auto* s = static_cast<SrvState*>(ud);
            gchar* rawTxt = nice_agent_generate_local_candidate_sdp(a, c);
            GCharPtr txt(rawTxt);
            if (txt) {
                std::string l(txt.get());
                if (l.rfind("a=", 0) == 0) l = l.substr(2);
                std::lock_guard<std::mutex> lk(*s->m);
                s->cands->push_back(l);
            }
        }),
        &st);
    g_signal_connect(
        agent.get(), "candidate-gathering-done",
        G_CALLBACK(+[](NiceAgent*, guint, gpointer ud) {
            auto* s = static_cast<SrvState*>(ud);
            std::lock_guard<std::mutex> lk(*s->m);
            *s->done = true;
            s->cv->notify_all();
        }),
        &st);
    nice_agent_attach_recv(
        agent.get(), sid, 1, gctx.get(),
        +[](NiceAgent*, guint, guint, guint len, gchar* buf, gpointer ud) {
            auto* s = static_cast<SrvState*>(ud);
            auto* p = reinterpret_cast<uint8_t*>(buf);
            if (len >= 13 && p[0] >= 20 && p[0] <= 63) {
                std::lock_guard<std::mutex> lk(*s->m);
                BIO_write(s->rbio, p, static_cast<int>(len));
                if (!s->ready->load()) {
                    const int r = SSL_do_handshake(s->ssl);
                    s->flush();
                    if (r == 1) {
                        SRTP_PROTECTION_PROFILE* prof = SSL_get_selected_srtp_profile(s->ssl);
                        const bool gcm = prof && prof->id == SRTP_AEAD_AES_128_GCM;
                        const size_t kl = 16;
                        const size_t sl = gcm ? 12 : 14;
                        std::vector<uint8_t> mat(2 * (kl + sl));
                        SSL_export_keying_material(s->ssl, mat.data(), mat.size(),
                                                   "EXTRACTOR-dtls_srtp", 19, nullptr, 0, 0);
                        std::vector<uint8_t> ok(kl + sl);
                        const std::span<const uint8_t> matSpan(mat);
                        std::ranges::copy(matSpan.subspan(kl, kl), ok.begin());
                        std::ranges::copy(matSpan.subspan(2 * kl + sl, sl), ok.begin() + kl);
                        srtp_policy_t pol{};
                        if (gcm) {
                            srtp_crypto_policy_set_aes_gcm_128_16_auth(&pol.rtp);
                            srtp_crypto_policy_set_aes_gcm_128_16_auth(&pol.rtcp);
                        } else {
                            srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&pol.rtp);
                            srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&pol.rtcp);
                        }
                        pol.ssrc.type = ssrc_any_outbound;
                        pol.key = ok.data();
                        if (srtp_create(s->srtpOut, &pol) == srtp_err_status_ok) {
                            s->ready->store(true);
                            s->cv->notify_all();
                        }
                    }
                }
            }
        },
        &st);
    nice_agent_gather_candidates(agent.get(), sid);
    {
        std::unique_lock<std::mutex> lk(sm);
        ASSERT_TRUE(waitForCv(scv, lk, 3s, [&] { return gatherDone; }))
            << "ICE candidate gathering did not complete";
    }
    gchar* rawUfrag = nullptr;
    gchar* rawPwd = nullptr;
    nice_agent_get_local_credentials(agent.get(), sid, &rawUfrag, &rawPwd);
    GCharPtr ufragOwner(rawUfrag);
    GCharPtr pwdOwner(rawPwd);
    const std::string srvUfrag = ufragOwner ? ufragOwner.get() : "";
    const std::string srvPwd = pwdOwner ? pwdOwner.get() : "";

    // Quit and join the GLib loop before tearing down the NiceAgent.
    ScopeExit gthreadStop([&]() {
        if (gloop) g_main_loop_quit(gloop.get());
        if (gthread.joinable()) gthread.join();
    });

    // Minimal HTTP WHEP server on ephemeral port
    LoopbackHttpServer httpServer([&](const HttpRequestView& req) -> HttpResponseSpec {
        if (req.method == "POST") {
            const std::string& offer = req.body;
            const std::string ru = parseAttr(offer, "a=ice-ufrag:");
            const std::string rp = parseAttr(offer, "a=ice-pwd:");
            const auto rc = parseCandidates(offer);
            nice_agent_set_remote_credentials(agent.get(), sid, ru.c_str(), rp.c_str());
            GSList* cl = nullptr;
            ScopeExit freeCandidates([&]() {
                if (cl) {
                    g_slist_free_full(cl, [](gpointer p) {
                        if (p) nice_candidate_free(static_cast<NiceCandidate*>(p));
                    });
                }
            });
            for (const auto& c : rc) {
                const std::string line = (c.rfind("a=", 0) == 0) ? c : ("a=" + c);
                NiceCandidate* nc =
                    nice_agent_parse_remote_candidate_sdp(agent.get(), sid, line.c_str());
                if (nc) cl = g_slist_append(cl, nc);
            }
            if (cl) {
                nice_agent_set_remote_candidates(agent.get(), sid, 1, cl);
            }
            nice_agent_peer_candidate_gathering_done(agent.get(), sid);
            std::ostringstream ans;
            ans << "v=0\r\n"
                << "o=- 1 2 IN IP4 127.0.0.1\r\n"
                << "s=TestWHEP\r\n"
                << "t=0 0\r\n"
                << "a=group:BUNDLE 0\r\n"
                << "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
                << "c=IN IP4 127.0.0.1\r\n"
                << "a=ice-ufrag:" << srvUfrag << "\r\n"
                << "a=ice-pwd:" << srvPwd << "\r\n"
                << "a=fingerprint:sha-256 " << srvFp << "\r\n"
                << "a=setup:passive\r\n"
                << "a=mid:0\r\n"
                << "a=sendonly\r\n"
                << "a=rtcp-mux\r\n"
                << "a=rtpmap:96 H264/90000\r\n"
                << "a=ssrc:123456 cname:test\r\n";
            {
                std::lock_guard<std::mutex> lk(sm);
                for (const auto& c : srvCands) ans << "a=" << c << "\r\n";
            }
            HttpResponseSpec res;
            res.status = 201;
            res.contentType = "application/sdp";
            res.body = ans.str();
            res.headers.emplace_back("Location", "/whep/res/1");
            return res;
        }
        if (req.method == "DELETE") {
            deleteReceived.store(true);
            HttpResponseSpec res;
            res.status = 200;
            res.contentType = "";
            return res;
        }
        return makeJsonResponse(404, R"({"error":"not_found"})");
    });
    ASSERT_TRUE(httpServer.valid());
    const uint16_t port = httpServer.port();

    // Connect native WhepStreamIn client
    framedag_engine::StreamConfig cfg;
    cfg.streamId = "whep-loopback";
    cfg.protocol = "whep";
    cfg.ingestMode = "webrtc";
    cfg.uri = "http://127.0.0.1:" + std::to_string(port) + "/whep/demo";
    cfg.extra = {{"include_loopback", true}};

    framedag_engine::WhepStreamIn client(cfg);
    std::mutex fm;
    std::condition_variable fcv;
    int gotW = 0;
    int gotH = 0;
    client.setVideoFrameCallback(
        [&](std::shared_ptr<const framedag_core::ImageBuffer> frame, uint64_t) {
            if (!frame || frame->empty()) return;
            std::lock_guard<std::mutex> lk(fm);
            gotW = frame->width();
            gotH = frame->height();
            fcv.notify_all();
        });
    ASSERT_TRUE(client.start());

    // Wait for DTLS handshake and send encrypted H.264 RTP packets
    {
        std::unique_lock<std::mutex> lk(sm);
        ASSERT_TRUE(waitForCv(scv, lk, 10s, [&] { return dtlsReady.load(); }))
            << "DTLS-SRTP handshake did not complete";
    }

    uint16_t seq = 1;
    for (int repeat = 0; repeat < 3; ++repeat) {
        for (size_t i = 0; i < nalus.size(); ++i) {
            const auto& nalu = nalus[i];
            std::vector<uint8_t> rtp(12 + nalu.size() + SRTP_MAX_TRAILER_LEN, 0);
            rtp[0] = 0x80;
            rtp[1] = static_cast<uint8_t>(96 | ((i + 1 == nalus.size()) ? 0x80 : 0x00));
            rtp[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
            rtp[3] = static_cast<uint8_t>(seq & 0xFF);
            ++seq;
            const uint32_t ts = static_cast<uint32_t>(repeat * 6000);
            rtp[4] = static_cast<uint8_t>((ts >> 24) & 0xFF);
            rtp[5] = static_cast<uint8_t>((ts >> 16) & 0xFF);
            rtp[6] = static_cast<uint8_t>((ts >> 8) & 0xFF);
            rtp[7] = static_cast<uint8_t>(ts & 0xFF);
            rtp[8] = 0x00;
            rtp[9] = 0x01;
            rtp[10] = 0xE2;
            rtp[11] = 0x40;
            std::ranges::copy(nalu, rtp.begin() + 12);
            int plen = static_cast<int>(12 + nalu.size());
            std::lock_guard<std::mutex> lk(sm);
            if (srtpOut.ctx &&
                srtp_protect(srtpOut.ctx, rtp.data(), &plen) == srtp_err_status_ok) {
                nice_agent_send(agent.get(), sid, 1, static_cast<guint>(plen),
                                reinterpret_cast<const gchar*>(rtp.data()));
            }
        }
        std::this_thread::sleep_for(60ms);
    }

    {
        std::unique_lock<std::mutex> lk(fm);
        ASSERT_TRUE(waitForCv(fcv, lk, 4s, [&] { return gotW > 0; }))
            << "Timed out waiting for decoded WHEP frame";
        EXPECT_EQ(gotW, 160);
        EXPECT_EQ(gotH, 120);
    }
    EXPECT_GE(client.rtpPacketsReceived(), 1u);

    client.stop();
    EXPECT_TRUE(deleteReceived.load()) << "Expected HTTP DELETE on WhepStreamIn::stop()";
}
