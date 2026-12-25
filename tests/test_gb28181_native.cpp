// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <regex>
#include <span>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/opt.h>
}

#include "Crypto.h"
#include "Gb28181SipServer.h"
#include "stream/Gb28181StreamIn.h"
#include "stream/MediaStreamHub.h"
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

struct AvFormatContextDeleter {
    void operator()(AVFormatContext* p) const noexcept {
        if (p) avformat_free_context(p);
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
using AvFormatContextPtr = std::unique_ptr<AVFormatContext, AvFormatContextDeleter>;
using AvFramePtr = std::unique_ptr<AVFrame, AvFrameDeleter>;
using AvPacketPtr = std::unique_ptr<AVPacket, AvPacketDeleter>;

struct DynamicIoGuard {
    AVIOContext*& pb;
    uint8_t*& dynBuf;

    ~DynamicIoGuard() {
        if (pb) {
            avio_close_dyn_buf(pb, &dynBuf);
            pb = nullptr;
        }
        if (dynBuf) {
            av_free(dynBuf);
            dynBuf = nullptr;
        }
    }
};

std::vector<uint8_t> muxSyntheticMpegPsH264(int w, int h, int frames) {
    const AVCodec* enc = findH264Encoder();
    if (!enc) return {};

    uint8_t* dynBuf = nullptr;
    AVIOContext* pb = nullptr;
    if (avio_open_dyn_buf(&pb) < 0 || !pb) return {};
    DynamicIoGuard ioGuard{pb, dynBuf};

    AVFormatContext* fmtRaw = nullptr;
    if (avformat_alloc_output_context2(&fmtRaw, nullptr, "mpeg", nullptr) < 0 || !fmtRaw) {
        return {};
    }
    AvFormatContextPtr fmt(fmtRaw, AvFormatContextDeleter{});
    fmt->pb = pb;

    AVStream* st = avformat_new_stream(fmt.get(), nullptr);
    if (!st) return {};
    AVCodecContext* codecRaw = avcodec_alloc_context3(enc);
    if (!codecRaw) return {};
    AvCodecContextPtr c(codecRaw, AvCodecContextDeleter{});
    c->width = w;
    c->height = h;
    c->time_base = {1, 15};
    c->framerate = {15, 1};
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->gop_size = 5;
    c->max_b_frames = 0;
    av_opt_set(c->priv_data, "preset", "ultrafast", 0);
    av_opt_set(c->priv_data, "tune", "zerolatency", 0);
    if (avcodec_open2(c.get(), enc, nullptr) < 0) return {};
    if (avcodec_parameters_from_context(st->codecpar, c.get()) < 0) return {};
    st->time_base = {1, 90000};
    if (avformat_write_header(fmt.get(), nullptr) < 0) return {};

    AVFrame* frameRaw = av_frame_alloc();
    if (!frameRaw) return {};
    AvFramePtr f(frameRaw, AvFrameDeleter{});
    f->format = c->pix_fmt;
    f->width = w;
    f->height = h;
    if (av_frame_get_buffer(f.get(), 32) < 0) return {};
    AVPacket* pktRaw = av_packet_alloc();
    if (!pktRaw) return {};
    AvPacketPtr pkt(pktRaw, AvPacketDeleter{});

    for (int i = 0; i < frames; ++i) {
        std::ranges::fill(
            std::span<uint8_t>(f->data[0], static_cast<size_t>(f->linesize[0]) * h),
            static_cast<uint8_t>(100 + i * 10));
        std::ranges::fill(
            std::span<uint8_t>(f->data[1], static_cast<size_t>(f->linesize[1]) * h / 2),
            uint8_t{128});
        std::ranges::fill(
            std::span<uint8_t>(f->data[2], static_cast<size_t>(f->linesize[2]) * h / 2),
            uint8_t{128});
        f->pts = i;
        f->pict_type = (i == 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        if (avcodec_send_frame(c.get(), f.get()) == 0) {
            while (avcodec_receive_packet(c.get(), pkt.get()) == 0) {
                av_packet_rescale_ts(pkt.get(), c->time_base, st->time_base);
                pkt->stream_index = st->index;
                av_interleaved_write_frame(fmt.get(), pkt.get());
                av_packet_unref(pkt.get());
            }
        }
    }
    avcodec_send_frame(c.get(), nullptr);
    while (avcodec_receive_packet(c.get(), pkt.get()) == 0) {
        av_packet_rescale_ts(pkt.get(), c->time_base, st->time_base);
        pkt->stream_index = st->index;
        av_interleaved_write_frame(fmt.get(), pkt.get());
        av_packet_unref(pkt.get());
    }
    av_write_trailer(fmt.get());

    pkt.reset();
    f.reset();
    c.reset();
    fmt.reset();

    const int sz = avio_close_dyn_buf(pb, &dynBuf);
    pb = nullptr;
    std::vector<uint8_t> out;
    if (sz > 0 && dynBuf) out.assign(dynBuf, dynBuf + sz);
    return out;
}

std::string parseHeaderVal(const std::string& msg, const std::string& regexStr) {
    std::regex re(regexStr, std::regex::icase);
    std::smatch m;
    if (std::regex_search(msg, m, re)) return m[1].str();
    return {};
}

} // namespace

TEST(Gb28181NativeTest, SipRegisterDigestCatalogInviteRtpPsPtzAndBye) {
    EXPECT_EQ(framedag_cp::Gb28181SipServer::buildPtzCmdHex("right", 0.5, 0).size(), 16u);

    framedag_cp::Gb28181Config cfg;
    cfg.bindHost = "127.0.0.1";
    cfg.port = 0; // ephemeral
    cfg.sipId = "34020000002000000001";
    cfg.realm = "3402000000";
    cfg.password = "gbpass123";

    std::atomic<bool> registered{false};
    std::atomic<size_t> catalogCount{0};
    framedag_cp::Gb28181SipServer server(cfg);
    ScopeExit serverGuard([&] { server.stop(); });

    server.setRegisterCallback([&](const framedag_cp::Gb28181DeviceSession& s) {
        if (s.gbDeviceId == "34020000001320000001") registered.store(true);
    });
    server.setCatalogCallback(
        [&](const std::string&, const std::vector<framedag_cp::Gb28181Channel>& chs) {
            catalogCount.store(chs.size());
        });

    std::string err;
    ASSERT_TRUE(server.start(err)) << err;
    const uint16_t sipPort = server.boundPort();
    ASSERT_GT(sipPort, 0);

    // Mock GB28181 device UDP socket
    uint16_t uacPort = 0;
    auto uac = bindUdpLoopback(uacPort);
    ASSERT_TRUE(uac.valid());
    const sockaddr_in srvAddr = makeLoopbackSockaddr(sipPort);

    auto sendSip = [&](const std::string& m) {
        EXPECT_TRUE(sendUdp(uac.get(), m, srvAddr));
    };
    auto recvSip = [&](std::chrono::milliseconds timeout) -> std::string {
        pollfd pfd{uac.get(), POLLIN, 0};
        if (::poll(&pfd, 1, static_cast<int>(timeout.count())) <= 0) return {};
        std::array<char, 8192> buf{};
        const ssize_t n = ::recv(uac.get(), buf.data(), buf.size(), 0);
        if (n <= 0) return {};
        return std::string(buf.data(), static_cast<size_t>(n));
    };

    const std::string devId = "34020000001320000001";
    const std::string uri = "sip:" + cfg.sipId + "@" + cfg.realm;

    // 1. Unauthenticated REGISTER -> expect 401
    sendSip("REGISTER " + uri + " SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(uacPort) +
            ";branch=z9hG4bK-1\r\n"
            "From: <sip:" + devId + "@" + cfg.realm + ">;tag=t1\r\n"
            "To: <sip:" + devId + "@" + cfg.realm + ">\r\n"
            "Call-ID: reg-1\r\nCSeq: 1 REGISTER\r\nExpires: 3600\r\nContent-Length: 0\r\n\r\n");
    const std::string r401 = recvSip(1500ms);
    ASSERT_NE(r401.find("401"), std::string::npos);
    const std::string nonce = parseHeaderVal(r401, R"re(nonce="([^"]+)")re");
    ASSERT_FALSE(nonce.empty());

    // 2. Authenticated REGISTER with MD5 Digest -> expect 200 OK
    const std::string ha1 = framedag_auth::md5Hex(devId + ":" + cfg.realm + ":" + cfg.password);
    const std::string ha2 = framedag_auth::md5Hex("REGISTER:" + uri);
    const std::string resp = framedag_auth::md5Hex(ha1 + ":" + nonce + ":" + ha2);
    sendSip("REGISTER " + uri + " SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(uacPort) +
            ";branch=z9hG4bK-2\r\n"
            "From: <sip:" + devId + "@" + cfg.realm + ">;tag=t1\r\n"
            "To: <sip:" + devId + "@" + cfg.realm + ">\r\n"
            "Call-ID: reg-1\r\nCSeq: 2 REGISTER\r\nExpires: 3600\r\n"
            "Authorization: Digest username=\"" + devId + "\",realm=\"" + cfg.realm +
            "\",nonce=\"" + nonce + "\",uri=\"" + uri + "\",response=\"" + resp +
            "\",algorithm=MD5\r\n"
            "Content-Length: 0\r\n\r\n");
    const std::string r200 = recvSip(1500ms);
    ASSERT_NE(r200.find("200 OK"), std::string::npos);
    ASSERT_TRUE(pollFor(2s, [&] { return registered.load(); }, 10ms));
    EXPECT_TRUE(registered.load());

    // 3. Query Catalog & respond with 2 channels
    ASSERT_TRUE(server.queryCatalog(devId, err)) << err;
    const std::string catQuery = recvSip(1500ms);
    ASSERT_NE(catQuery.find("Catalog"), std::string::npos);

    const std::string catBody =
        "<Response><CmdType>Catalog</CmdType><SN>1</SN><DeviceID>" + devId +
        "</DeviceID>"
        "<SumNum>2</SumNum><DeviceList Num=\"2\">"
        "<Item><DeviceID>34020000001310000001</DeviceID><Name>CH1</Name><Status>ON</Status>"
        "<PTZType>1</PTZType></Item>"
        "<Item><DeviceID>34020000001310000002</DeviceID><Name>CH2</Name><Status>ON</Status>"
        "<PTZType>0</PTZType></Item>"
        "</DeviceList></Response>";
    sendSip("MESSAGE " + uri + " SIP/2.0\r\n"
            "From: <sip:" + devId + "@" + cfg.realm + ">;tag=c1\r\n"
            "To: <sip:" + cfg.sipId + "@" + cfg.realm + ">\r\n"
            "Call-ID: cat-resp\r\nCSeq: 3 MESSAGE\r\nContent-Type: Application/MANSCDP+xml\r\n"
            "Content-Length: " + std::to_string(catBody.size()) + "\r\n\r\n" + catBody);
    (void)recvSip(1500ms); // 200 OK
    ASSERT_TRUE(pollFor(2s, [&] { return catalogCount.load() >= 2; }, 10ms));
    EXPECT_EQ(catalogCount.load(), 2u);

    // 4. Send PTZ DeviceControl
    ASSERT_TRUE(server.sendPtzControl(devId, "34020000001310000001", "right", 0.5, 0, err))
        << err;
    const std::string ptzMsg = recvSip(1500ms);
    EXPECT_NE(ptzMsg.find("DeviceControl"), std::string::npos);
    EXPECT_NE(ptzMsg.find("<PTZCmd>A50F01"), std::string::npos);

    // 5. Open native MediaStreamHub Gb28181StreamIn receiver + SIP INVITE -> send RTP MPEG-PS
    //    -> decode frame
    framedag_engine::MediaStreamHub hub;
    ScopeExit hubGuard([&] { hub.shutdown(); });
    std::string listenIp;
    uint16_t listenPort = 0;
    const uint32_t ssrc = 123456789u;
    ASSERT_TRUE(hub.openGb28181Receiver("gb-test-stream", "127.0.0.1", 0, ssrc, false,
                                        listenIp, listenPort, err))
        << err;
    ASSERT_GT(listenPort, 0);

    std::string callId;
    ASSERT_TRUE(server.sendInvite(devId, "34020000001310000001", listenIp, listenPort,
                                  ssrc, false, callId, err))
        << err;
    const std::string inviteMsg = recvSip(1500ms);
    EXPECT_NE(inviteMsg.find("INVITE "), std::string::npos);
    EXPECT_NE(inviteMsg.find(std::to_string(listenPort)), std::string::npos);

    // Mux real H.264 MPEG-PS and stream over RTP/UDP to Gb28181StreamIn
    const auto psData = muxSyntheticMpegPsH264(160, 120, 20);
    if (psData.empty()) {
        GTEST_SKIP() << "No H.264 encoder available (install libopenh264 or set "
                        "FRAMEDAG_ALLOW_GPL_ENCODERS=1 to permit libx264 in tests)";
    }
    auto sub = hub.subscribeVideo("gb-test-stream", {15, 4, true});
    ASSERT_NE(sub, nullptr);
    ScopeExit subGuard([&] { hub.unsubscribeVideo(sub); });
    ScopedFd mediaFd(::socket(AF_INET, SOCK_DGRAM, 0));
    ASSERT_TRUE(mediaFd.valid());
    const sockaddr_in dst = makeLoopbackSockaddr(listenPort);

    uint16_t seq = 1;
    const size_t kChunk = 1200;
    const std::span<const uint8_t> psSpan(psData);
    for (size_t off = 0; off < psData.size(); off += kChunk) {
        const size_t sz = std::min(kChunk, psData.size() - off);
        std::vector<uint8_t> rtp(12 + sz, 0);
        rtp[0] = 0x80;
        rtp[1] = 96; // PS
        rtp[2] = static_cast<uint8_t>((seq >> 8) & 0xFF);
        rtp[3] = static_cast<uint8_t>(seq & 0xFF);
        ++seq;
        rtp[8] = static_cast<uint8_t>((ssrc >> 24) & 0xFF);
        rtp[9] = static_cast<uint8_t>((ssrc >> 16) & 0xFF);
        rtp[10] = static_cast<uint8_t>((ssrc >> 8) & 0xFF);
        rtp[11] = static_cast<uint8_t>(ssrc & 0xFF);
        std::ranges::copy(psSpan.subspan(off, sz), rtp.begin() + 12);
        EXPECT_TRUE(sendUdp(mediaFd.get(), std::span<const uint8_t>(rtp), dst));
        std::this_thread::sleep_for(1ms);
    }
    mediaFd.reset();

    framedag_engine::VideoFrame frame;
    const bool got = pollFor(3s, [&] { return sub->pop(frame, 50); }, 1ms);
    EXPECT_TRUE(got) << "Expected decoded H.264 frame from GB28181 RTP MPEG-PS stream";
    if (got && frame.image) {
        EXPECT_EQ(frame.image->width(), 160);
        EXPECT_EQ(frame.image->height(), 120);
    }

    // 6. BYE cleanly closes dialog
    EXPECT_TRUE(server.sendBye(callId, err)) << err;
    const std::string byeMsg = recvSip(1500ms);
    EXPECT_NE(byeMsg.find("BYE "), std::string::npos);
}
