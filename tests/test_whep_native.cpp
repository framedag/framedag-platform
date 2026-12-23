#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nice/agent.h>
#include <openssl/ec.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <srtp2/srtp.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}

#include "stream/WhepStreamIn.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace {

std::string certFingerprint(X509* cert) {
    unsigned char d[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    X509_digest(cert, EVP_sha256(), d, &len);
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < len; ++i) {
        if (i) oss << ':';
        oss << std::setw(2) << static_cast<unsigned int>(d[i]);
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
    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!enc) return {};
    AVCodecContext* ctx = avcodec_alloc_context3(enc);
    ctx->width = w;
    ctx->height = h;
    ctx->time_base = {1, 15};
    ctx->framerate = {15, 1};
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->gop_size = 1;
    ctx->max_b_frames = 0;
    av_opt_set(ctx->priv_data, "preset", "ultrafast", 0);
    av_opt_set(ctx->priv_data, "tune", "zerolatency", 0);
    if (avcodec_open2(ctx, enc, nullptr) < 0) {
        avcodec_free_context(&ctx);
        return {};
    }
    AVFrame* f = av_frame_alloc();
    f->format = ctx->pix_fmt;
    f->width = w;
    f->height = h;
    av_frame_get_buffer(f, 32);
    std::memset(f->data[0], 180, static_cast<size_t>(f->linesize[0] * h));
    std::memset(f->data[1], 128, static_cast<size_t>(f->linesize[1] * h / 2));
    std::memset(f->data[2], 128, static_cast<size_t>(f->linesize[2] * h / 2));
    f->pts = 0;
    f->pict_type = AV_PICTURE_TYPE_I;

    AVPacket* pkt = av_packet_alloc();
    std::vector<uint8_t> out;
    if (avcodec_send_frame(ctx, f) == 0 && avcodec_receive_packet(ctx, pkt) == 0) {
        out.assign(pkt->data, pkt->data + pkt->size);
    }
    avcodec_send_frame(ctx, nullptr);
    while (out.empty() && avcodec_receive_packet(ctx, pkt) == 0) {
        out.assign(pkt->data, pkt->data + pkt->size);
    }
    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&ctx);
    return out;
}

std::vector<std::vector<uint8_t>> splitAnnexBNalus(const std::vector<uint8_t>& buf) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < buf.size(); ++i) {
        if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1) {
            starts.push_back(i + 3);
            i += 2;
        } else if (i + 4 < buf.size() && buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 0 &&
                   buf[i + 3] == 1) {
            starts.push_back(i + 4);
            i += 3;
        }
    }
    std::vector<std::vector<uint8_t>> nalus;
    for (size_t idx = 0; idx < starts.size(); ++idx) {
        size_t s = starts[idx];
        size_t e = (idx + 1 < starts.size()) ? starts[idx + 1] : buf.size();
        while (e > s && (buf[e - 1] == 0)) --e;
        if (e > s) nalus.emplace_back(buf.begin() + s, buf.begin() + e);
    }
    return nalus;
}

} // namespace

TEST(WhepNativeTest, H264DepacketizerSingleStapAFuA) {
    framedag_engine::WhepStreamIn::H264Depacketizer dep;
    std::vector<uint8_t> out;

    // Single NAL (SPS type 7) + FU-A fragmented IDR (type 5)
    std::vector<uint8_t> sps = {0x67, 0x42, 0xE0, 0x1F};
    EXPECT_FALSE(dep.push(sps.data(), sps.size(), false, out));

    std::vector<uint8_t> fuStart = {0x7C, 0x85, 0x11, 0x22};
    std::vector<uint8_t> fuEnd = {0x7C, 0x45, 0x33, 0x44};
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
        GTEST_SKIP() << "libx264 encoder unavailable in FFmpeg build";
    }

    srtp_init();

    // Generate server DTLS cert
    EVP_PKEY* pkey = EVP_EC_gen("P-256");
    X509* x509 = X509_new();
    X509_set_version(x509, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x509), 42);
    X509_gmtime_adj(X509_get_notBefore(x509), -3600);
    X509_gmtime_adj(X509_get_notAfter(x509), 3600 * 24);
    X509_set_pubkey(x509, pkey);
    X509_NAME* nm = X509_get_subject_name(x509);
    X509_NAME_add_entry_by_txt(nm, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("whep-test-srv"), -1, -1, 0);
    X509_set_issuer_name(x509, nm);
    X509_sign(x509, pkey, EVP_sha256());
    const std::string srvFp = certFingerprint(x509);

    // Server GLib loop for libnice
    GMainContext* gctx = g_main_context_new();
    GMainLoop* gloop = g_main_loop_new(gctx, FALSE);
    std::thread gthread([&]() {
        g_main_context_push_thread_default(gctx);
        g_main_loop_run(gloop);
        g_main_context_pop_thread_default(gctx);
    });

    NiceAgent* agent = nice_agent_new(gctx, NICE_COMPATIBILITY_RFC5245);
    g_object_set(G_OBJECT(agent), "controlling-mode", FALSE, "upnp", FALSE, "ice-trickle", TRUE,
                 nullptr);
    NiceAddress laddr;
    nice_address_init(&laddr);
    nice_address_set_from_string(&laddr, "127.0.0.1");
    nice_agent_add_local_address(agent, &laddr);
    guint sid = nice_agent_add_stream(agent, 1);

    std::mutex sm;
    std::condition_variable scv;
    std::vector<std::string> srvCands;
    bool gatherDone = false;
    std::atomic<bool> dtlsReady{false};
    std::atomic<bool> deleteReceived{false};
    SSL_CTX* sslCtx = SSL_CTX_new(DTLS_method());
    SSL_CTX_set_verify(sslCtx, SSL_VERIFY_PEER, [](int, X509_STORE_CTX*) { return 1; });
    SSL_CTX_use_certificate(sslCtx, x509);
    SSL_CTX_use_PrivateKey(sslCtx, pkey);
    SSL_CTX_set_tlsext_use_srtp(sslCtx, "SRTP_AEAD_AES_128_GCM:SRTP_AES128_CM_SHA1_80");
    SSL_CTX_set_read_ahead(sslCtx, 1);
    SSL* ssl = SSL_new(sslCtx);
    BIO* rbio = BIO_new(BIO_s_mem());
    BIO* wbio = BIO_new(BIO_s_mem());
    SSL_set_bio(ssl, rbio, wbio);
    SSL_set_accept_state(ssl);
    srtp_t srtpOut = nullptr;

    auto flushWbio = [&]() {
        while (BIO_pending(wbio) > 0) {
            int p = BIO_pending(wbio);
            std::vector<uint8_t> b(static_cast<size_t>(p));
            int n = BIO_read(wbio, b.data(), p);
            if (n > 0) {
                nice_agent_send(agent, sid, 1, static_cast<guint>(n),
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
    } st{&srvCands, &gatherDone, &sm, &scv, ssl, rbio, flushWbio, &dtlsReady, &srtpOut};

    g_signal_connect(agent, "new-candidate-full",
                     G_CALLBACK(+[](NiceAgent* a, NiceCandidate* c, gpointer ud) {
                         auto* s = static_cast<SrvState*>(ud);
                         gchar* txt = nice_agent_generate_local_candidate_sdp(a, c);
                         if (txt) {
                             std::string l(txt);
                             g_free(txt);
                             if (l.rfind("a=", 0) == 0) l = l.substr(2);
                             std::lock_guard<std::mutex> lk(*s->m);
                             s->cands->push_back(l);
                         }
                     }),
                     &st);
    g_signal_connect(agent, "candidate-gathering-done",
                     G_CALLBACK(+[](NiceAgent*, guint, gpointer ud) {
                         auto* s = static_cast<SrvState*>(ud);
                         std::lock_guard<std::mutex> lk(*s->m);
                         *s->done = true;
                         s->cv->notify_all();
                     }),
                     &st);
    nice_agent_attach_recv(
        agent, sid, 1, gctx,
        +[](NiceAgent*, guint, guint, guint len, gchar* buf, gpointer ud) {
            auto* s = static_cast<SrvState*>(ud);
            auto* p = reinterpret_cast<uint8_t*>(buf);
            if (len >= 13 && p[0] >= 20 && p[0] <= 63) {
                std::lock_guard<std::mutex> lk(*s->m);
                BIO_write(s->rbio, p, static_cast<int>(len));
                if (!s->ready->load()) {
                    int r = SSL_do_handshake(s->ssl);
                    s->flush();
                    if (r == 1) {
                        SRTP_PROTECTION_PROFILE* prof = SSL_get_selected_srtp_profile(s->ssl);
                        bool gcm = prof && prof->id == SRTP_AEAD_AES_128_GCM;
                        size_t kl = 16, sl = gcm ? 12 : 14;
                        std::vector<uint8_t> mat(2 * (kl + sl));
                        SSL_export_keying_material(s->ssl, mat.data(), mat.size(),
                                                   "EXTRACTOR-dtls_srtp", 19, nullptr, 0, 0);
                        std::vector<uint8_t> ok(kl + sl);
                        std::memcpy(ok.data(), mat.data() + kl, kl);
                        std::memcpy(ok.data() + kl, mat.data() + 2 * kl + sl, sl);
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
                        }
                    }
                }
            }
        },
        &st);
    nice_agent_gather_candidates(agent, sid);
    {
        std::unique_lock<std::mutex> lk(sm);
        scv.wait_for(lk, std::chrono::seconds(3), [&] { return gatherDone; });
    }
    gchar* su = nullptr;
    gchar* sp = nullptr;
    nice_agent_get_local_credentials(agent, sid, &su, &sp);
    std::string srvUfrag = su ? su : "";
    std::string srvPwd = sp ? sp : "";
    g_free(su);
    g_free(sp);

    // Minimal HTTP WHEP server on ephemeral port
    net::io_context ioc;
    tcp::acceptor acc(ioc, tcp::endpoint(net::ip::make_address("127.0.0.1"), 0));
    const uint16_t port = acc.local_endpoint().port();
    std::atomic<bool> srvRunning{true};
    std::thread httpThread([&]() {
        while (srvRunning.load()) {
            tcp::socket sock(ioc);
            boost::system::error_code ec;
            acc.accept(sock, ec);
            if (ec) break;
            beast::flat_buffer buf;
            http::request<http::string_body> req;
            http::read(sock, buf, req, ec);
            if (ec) continue;
            if (req.method() == http::verb::post) {
                const std::string offer = req.body();
                const std::string ru = parseAttr(offer, "a=ice-ufrag:");
                const std::string rp = parseAttr(offer, "a=ice-pwd:");
                auto rc = parseCandidates(offer);
                nice_agent_set_remote_credentials(agent, sid, ru.c_str(), rp.c_str());
                GSList* cl = nullptr;
                for (const auto& c : rc) {
                    const std::string line = (c.rfind("a=", 0) == 0) ? c : ("a=" + c);
                    NiceCandidate* nc =
                        nice_agent_parse_remote_candidate_sdp(agent, sid, line.c_str());
                    if (nc) cl = g_slist_append(cl, nc);
                }
                if (cl) {
                    nice_agent_set_remote_candidates(agent, sid, 1, cl);
                    g_slist_free_full(cl, reinterpret_cast<GDestroyNotify>(nice_candidate_free));
                }
                nice_agent_peer_candidate_gathering_done(agent, sid);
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
                for (const auto& c : srvCands) ans << "a=" << c << "\r\n";

                http::response<http::string_body> res{http::status::created, 11};
                res.set(http::field::content_type, "application/sdp");
                res.set(http::field::location, "/whep/res/1");
                res.body() = ans.str();
                res.prepare_payload();
                http::write(sock, res, ec);
            } else if (req.method() == http::verb::delete_) {
                deleteReceived.store(true);
                http::response<http::string_body> res{http::status::ok, 11};
                res.prepare_payload();
                http::write(sock, res, ec);
            }
        }
    });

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
    int gotW = 0, gotH = 0;
    client.setFrameCallback([&](std::shared_ptr<const framedag_core::ImageBuffer> frame, uint64_t) {
        if (!frame || frame->empty()) return;
        std::lock_guard<std::mutex> lk(fm);
        gotW = frame->width();
        gotH = frame->height();
        fcv.notify_all();
    });
    const bool started = client.start();
    EXPECT_TRUE(started);

    if (started) {
        // Wait for DTLS handshake and send encrypted H.264 RTP packets
        for (int i = 0; i < 60 && !dtlsReady.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        EXPECT_TRUE(dtlsReady.load()) << "DTLS-SRTP handshake did not complete";
    }

    if (started && dtlsReady.load()) {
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
                std::memcpy(rtp.data() + 12, nalu.data(), nalu.size());
                int plen = static_cast<int>(12 + nalu.size());
                std::lock_guard<std::mutex> lk(sm);
                if (srtp_protect(srtpOut, rtp.data(), &plen) == srtp_err_status_ok) {
                    nice_agent_send(agent, sid, 1, static_cast<guint>(plen),
                                    reinterpret_cast<const gchar*>(rtp.data()));
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        }

        {
            std::unique_lock<std::mutex> lk(fm);
            fcv.wait_for(lk, std::chrono::seconds(4), [&] { return gotW > 0; });
        }
        EXPECT_EQ(gotW, 160);
        EXPECT_EQ(gotH, 120);
        EXPECT_GE(client.rtpPacketsReceived(), 1u);
    }

    client.stop();
    EXPECT_TRUE(deleteReceived.load()) << "Expected HTTP DELETE on WhepStreamIn::stop()";

    srvRunning.store(false);
    acc.close();
    try {
        tcp::socket wake(ioc);
        boost::system::error_code ec;
        wake.connect(tcp::endpoint(net::ip::make_address("127.0.0.1"), port), ec);
    } catch (...) {
    }
    if (httpThread.joinable()) httpThread.join();
    if (srtpOut) srtp_dealloc(srtpOut);
    SSL_free(ssl);
    SSL_CTX_free(sslCtx);
    X509_free(x509);
    EVP_PKEY_free(pkey);
    nice_agent_remove_stream(agent, sid);
    g_object_unref(agent);
    g_main_loop_quit(gloop);
    if (gthread.joinable()) gthread.join();
    g_main_loop_unref(gloop);
    g_main_context_unref(gctx);
}
