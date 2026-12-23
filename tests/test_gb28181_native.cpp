#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <regex>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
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
#include "stream/StreamHub.h"

namespace {

std::vector<uint8_t> muxSyntheticMpegPsH264(int w, int h, int frames) {
    const AVCodec* enc = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!enc) return {};

    uint8_t* dynBuf = nullptr;
    AVIOContext* pb = nullptr;
    if (avio_open_dyn_buf(&pb) < 0) return {};

    AVFormatContext* fmt = nullptr;
    if (avformat_alloc_output_context2(&fmt, nullptr, "mpeg", nullptr) < 0) {
        avio_close_dyn_buf(pb, &dynBuf);
        return {};
    }
    fmt->pb = pb;

    AVStream* st = avformat_new_stream(fmt, nullptr);
    AVCodecContext* c = avcodec_alloc_context3(enc);
    c->width = w;
    c->height = h;
    c->time_base = {1, 15};
    c->framerate = {15, 1};
    c->pix_fmt = AV_PIX_FMT_YUV420P;
    c->gop_size = 5;
    c->max_b_frames = 0;
    av_opt_set(c->priv_data, "preset", "ultrafast", 0);
    av_opt_set(c->priv_data, "tune", "zerolatency", 0);
    if (avcodec_open2(c, enc, nullptr) < 0) {
        avcodec_free_context(&c);
        avformat_free_context(fmt);
        avio_close_dyn_buf(pb, &dynBuf);
        return {};
    }
    avcodec_parameters_from_context(st->codecpar, c);
    st->time_base = {1, 90000};
    if (avformat_write_header(fmt, nullptr) < 0) {
        avcodec_free_context(&c);
        avformat_free_context(fmt);
        avio_close_dyn_buf(pb, &dynBuf);
        return {};
    }

    AVFrame* f = av_frame_alloc();
    f->format = c->pix_fmt;
    f->width = w;
    f->height = h;
    av_frame_get_buffer(f, 32);
    AVPacket* pkt = av_packet_alloc();

    for (int i = 0; i < frames; ++i) {
        std::memset(f->data[0], static_cast<int>(100 + i * 10), static_cast<size_t>(f->linesize[0] * h));
        std::memset(f->data[1], 128, static_cast<size_t>(f->linesize[1] * h / 2));
        std::memset(f->data[2], 128, static_cast<size_t>(f->linesize[2] * h / 2));
        f->pts = i;
        f->pict_type = (i == 0) ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        if (avcodec_send_frame(c, f) == 0) {
            while (avcodec_receive_packet(c, pkt) == 0) {
                av_packet_rescale_ts(pkt, c->time_base, st->time_base);
                pkt->stream_index = st->index;
                av_interleaved_write_frame(fmt, pkt);
                av_packet_unref(pkt);
            }
        }
    }
    avcodec_send_frame(c, nullptr);
    while (avcodec_receive_packet(c, pkt) == 0) {
        av_packet_rescale_ts(pkt, c->time_base, st->time_base);
        pkt->stream_index = st->index;
        av_interleaved_write_frame(fmt, pkt);
        av_packet_unref(pkt);
    }
    av_write_trailer(fmt);

    av_packet_free(&pkt);
    av_frame_free(&f);
    avcodec_free_context(&c);
    avformat_free_context(fmt);

    const int sz = avio_close_dyn_buf(pb, &dynBuf);
    std::vector<uint8_t> out;
    if (sz > 0 && dynBuf) out.assign(dynBuf, dynBuf + sz);
    av_free(dynBuf);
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

    framedag_cp::Gb28181SipServer server(cfg);
    std::atomic<bool> registered{false};
    std::atomic<size_t> catalogCount{0};

    server.setRegisterCallback([&](const framedag_cp::Gb28181DeviceSession& s) {
        if (s.gbDeviceId == "34020000001320000001") registered.store(true);
    });
    server.setCatalogCallback([&](const std::string&, const std::vector<framedag_cp::Gb28181Channel>& chs) {
        catalogCount.store(chs.size());
    });

    std::string err;
    ASSERT_TRUE(server.start(err)) << err;
    const uint16_t sipPort = server.boundPort();
    ASSERT_GT(sipPort, 0);

    // Mock GB28181 device UDP socket
    int uac = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(uac, 0);
    sockaddr_in uaddr{};
    uaddr.sin_family = AF_INET;
    uaddr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
    uaddr.sin_port = 0;
    ASSERT_EQ(::bind(uac, reinterpret_cast<sockaddr*>(&uaddr), sizeof(uaddr)), 0);
    socklen_t ulen = sizeof(uaddr);
    ::getsockname(uac, reinterpret_cast<sockaddr*>(&uaddr), &ulen);
    const uint16_t uacPort = ntohs(uaddr.sin_port);

    sockaddr_in srvAddr{};
    srvAddr.sin_family = AF_INET;
    srvAddr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
    srvAddr.sin_port = htons(sipPort);

    auto sendSip = [&](const std::string& m) {
        ::sendto(uac, m.data(), m.size(), 0, reinterpret_cast<sockaddr*>(&srvAddr), sizeof(srvAddr));
    };
    auto recvSip = [&](int timeoutMs) -> std::string {
        pollfd pfd{uac, POLLIN, 0};
        if (::poll(&pfd, 1, timeoutMs) <= 0) return {};
        char buf[8192];
        ssize_t n = ::recv(uac, buf, sizeof(buf) - 1, 0);
        if (n <= 0) return {};
        buf[n] = '\0';
        return std::string(buf, static_cast<size_t>(n));
    };

    const std::string devId = "34020000001320000001";
    const std::string uri = "sip:" + cfg.sipId + "@" + cfg.realm;

    // 1. Unauthenticated REGISTER -> expect 401
    sendSip("REGISTER " + uri + " SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(uacPort) + ";branch=z9hG4bK-1\r\n"
            "From: <sip:" + devId + "@" + cfg.realm + ">;tag=t1\r\n"
            "To: <sip:" + devId + "@" + cfg.realm + ">\r\n"
            "Call-ID: reg-1\r\nCSeq: 1 REGISTER\r\nExpires: 3600\r\nContent-Length: 0\r\n\r\n");
    const std::string r401 = recvSip(1500);
    ASSERT_NE(r401.find("401"), std::string::npos);
    const std::string nonce = parseHeaderVal(r401, R"re(nonce="([^"]+)")re");
    ASSERT_FALSE(nonce.empty());

    // 2. Authenticated REGISTER with MD5 Digest -> expect 200 OK
    const std::string ha1 = framedag_auth::md5Hex(devId + ":" + cfg.realm + ":" + cfg.password);
    const std::string ha2 = framedag_auth::md5Hex("REGISTER:" + uri);
    const std::string resp = framedag_auth::md5Hex(ha1 + ":" + nonce + ":" + ha2);
    sendSip("REGISTER " + uri + " SIP/2.0\r\n"
            "Via: SIP/2.0/UDP 127.0.0.1:" + std::to_string(uacPort) + ";branch=z9hG4bK-2\r\n"
            "From: <sip:" + devId + "@" + cfg.realm + ">;tag=t1\r\n"
            "To: <sip:" + devId + "@" + cfg.realm + ">\r\n"
            "Call-ID: reg-1\r\nCSeq: 2 REGISTER\r\nExpires: 3600\r\n"
            "Authorization: Digest username=\"" + devId + "\",realm=\"" + cfg.realm +
            "\",nonce=\"" + nonce + "\",uri=\"" + uri + "\",response=\"" + resp + "\",algorithm=MD5\r\n"
            "Content-Length: 0\r\n\r\n");
    const std::string r200 = recvSip(1500);
    ASSERT_NE(r200.find("200 OK"), std::string::npos);
    for (int i = 0; i < 20 && !registered.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(registered.load());

    // 3. Query Catalog & respond with 2 channels
    ASSERT_TRUE(server.queryCatalog(devId, err)) << err;
    const std::string catQuery = recvSip(1500);
    ASSERT_NE(catQuery.find("Catalog"), std::string::npos);

    const std::string catBody =
        "<Response><CmdType>Catalog</CmdType><SN>1</SN><DeviceID>" + devId + "</DeviceID>"
        "<SumNum>2</SumNum><DeviceList Num=\"2\">"
        "<Item><DeviceID>34020000001310000001</DeviceID><Name>CH1</Name><Status>ON</Status><PTZType>1</PTZType></Item>"
        "<Item><DeviceID>34020000001310000002</DeviceID><Name>CH2</Name><Status>ON</Status><PTZType>0</PTZType></Item>"
        "</DeviceList></Response>";
    sendSip("MESSAGE " + uri + " SIP/2.0\r\n"
            "From: <sip:" + devId + "@" + cfg.realm + ">;tag=c1\r\n"
            "To: <sip:" + cfg.sipId + "@" + cfg.realm + ">\r\n"
            "Call-ID: cat-resp\r\nCSeq: 3 MESSAGE\r\nContent-Type: Application/MANSCDP+xml\r\n"
            "Content-Length: " + std::to_string(catBody.size()) + "\r\n\r\n" + catBody);
    (void)recvSip(1500); // 200 OK
    for (int i = 0; i < 30 && catalogCount.load() < 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_EQ(catalogCount.load(), 2u);

    // 4. Send PTZ DeviceControl
    ASSERT_TRUE(server.sendPtzControl(devId, "34020000001310000001", "right", 0.5, 0, err)) << err;
    const std::string ptzMsg = recvSip(1500);
    EXPECT_NE(ptzMsg.find("DeviceControl"), std::string::npos);
    EXPECT_NE(ptzMsg.find("<PTZCmd>A50F01"), std::string::npos);

    // 5. Open native StreamHub Gb28181StreamIn receiver + SIP INVITE -> send RTP MPEG-PS -> decode frame
    framedag_engine::StreamHub hub;
    std::string listenIp;
    uint16_t listenPort = 0;
    const uint32_t ssrc = 123456789u;
    ASSERT_TRUE(hub.openGb28181Receiver("gb-test-stream", "127.0.0.1", 0, ssrc, false,
                                        listenIp, listenPort, err)) << err;
    ASSERT_GT(listenPort, 0);

    std::string callId;
    ASSERT_TRUE(server.sendInvite(devId, "34020000001310000001", listenIp, listenPort,
                                  ssrc, false, callId, err)) << err;
    const std::string inviteMsg = recvSip(1500);
    EXPECT_NE(inviteMsg.find("INVITE "), std::string::npos);
    EXPECT_NE(inviteMsg.find(std::to_string(listenPort)), std::string::npos);

    // Mux real H.264 MPEG-PS and stream over RTP/UDP to Gb28181StreamIn
    auto psData = muxSyntheticMpegPsH264(160, 120, 20);
    if (!psData.empty()) {
        auto sub = hub.subscribe("gb-test-stream", {15, 4, true});
        int mediaFd = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_addr.s_addr = ::inet_addr("127.0.0.1");
        dst.sin_port = htons(listenPort);

        uint16_t seq = 1;
        const size_t kChunk = 1200;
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
            std::memcpy(rtp.data() + 12, psData.data() + off, sz);
            ::sendto(mediaFd, rtp.data(), rtp.size(), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ::close(mediaFd);

        framedag_engine::HubFrame frame;
        bool got = false;
        for (int i = 0; i < 15 && !got; ++i) {
            got = sub->pop(frame, 200);
        }
        EXPECT_TRUE(got) << "Expected decoded H.264 frame from GB28181 RTP MPEG-PS stream";
        if (got && frame.image) {
            EXPECT_EQ(frame.image->width(), 160);
            EXPECT_EQ(frame.image->height(), 120);
        }
        hub.unsubscribe(sub);
    }

    // 6. BYE cleanly closes dialog
    EXPECT_TRUE(server.sendBye(callId, err)) << err;
    const std::string byeMsg = recvSip(1500);
    EXPECT_NE(byeMsg.find("BYE "), std::string::npos);

    hub.shutdown();
    ::close(uac);
    server.stop();
}
