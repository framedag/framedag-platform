// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "Gb28181StreamIn.h"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/mem.h>
}

#include "FFmpegVideoDecoder.h"

namespace framedag_engine {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

struct AvioCtxHolder {
    Gb28181StreamIn* self;
    std::function<int(uint8_t*, int)> readFn;
};

int avioReadPacket(void* opaque, uint8_t* buf, int bufSize) {
    auto* h = static_cast<AvioCtxHolder*>(opaque);
    return h->readFn(buf, bufSize);
}

} // namespace

Gb28181StreamIn::Gb28181StreamIn(StreamConfig cfg) : m_cfg(std::move(cfg)) {
    m_bindIp = m_cfg.extra.value("bind_ip", "0.0.0.0");
    m_preferredPort = static_cast<uint16_t>(m_cfg.extra.value("listen_port", 0));
    m_expectedSsrc = m_cfg.extra.value<uint32_t>("ssrc", 0);
    m_useTcp = m_cfg.extra.value("use_tcp", false);
}

Gb28181StreamIn::~Gb28181StreamIn() {
    stop();
}

void Gb28181StreamIn::setFrameCallback(FrameCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onFrame = std::move(cb);
}

void Gb28181StreamIn::setStateCallback(StateCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onState = std::move(cb);
}

void Gb28181StreamIn::emitState(const std::string& status,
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

bool Gb28181StreamIn::stripRtpHeader(const uint8_t* data, size_t len, uint32_t expectedSsrc,
                                     const uint8_t*& payloadOut, size_t& payloadLenOut) {
    if (!data || len < 12) return false;
    const uint8_t version = (data[0] >> 6) & 0x03;
    if (version != 2) return false;
    const bool padding = (data[0] & 0x20) != 0;
    const bool ext = (data[0] & 0x10) != 0;
    const uint8_t cc = data[0] & 0x0F;

    if (expectedSsrc != 0) {
        const uint32_t ssrc = (static_cast<uint32_t>(data[8]) << 24) |
                              (static_cast<uint32_t>(data[9]) << 16) |
                              (static_cast<uint32_t>(data[10]) << 8) |
                              static_cast<uint32_t>(data[11]);
        if (ssrc != expectedSsrc) return false;
    }

    size_t hdrLen = 12 + static_cast<size_t>(cc) * 4;
    if (hdrLen > len) return false;
    if (ext) {
        if (hdrLen + 4 > len) return false;
        const size_t extWords =
            (static_cast<size_t>(data[hdrLen + 2]) << 8) | static_cast<size_t>(data[hdrLen + 3]);
        hdrLen += 4 + extWords * 4;
        if (hdrLen > len) return false;
    }

    size_t end = len;
    if (padding && end > hdrLen) {
        const uint8_t padLen = data[end - 1];
        if (padLen > 0 && end - hdrLen >= padLen) end -= padLen;
    }
    if (end <= hdrLen) return false;
    payloadOut = data + hdrLen;
    payloadLenOut = end - hdrLen;
    return true;
}

bool Gb28181StreamIn::prepareSocket(std::string& errorOut) {
    if (m_socketPrepared.load(std::memory_order_acquire)) return true;

    const int fd = ::socket(AF_INET, m_useTcp ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (fd < 0) {
        errorOut = "Failed to create GB28181 media socket";
        return false;
    }
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int rcvBuf = 2 * 1024 * 1024;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(m_preferredPort);
    if (m_bindIp.empty() || m_bindIp == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, m_bindIp.c_str(), &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }

    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        errorOut = "Failed to bind GB28181 media socket on " + m_bindIp + ":" +
                   std::to_string(m_preferredPort);
        return false;
    }
    if (m_useTcp && ::listen(fd, 1) < 0) {
        ::close(fd);
        errorOut = "Failed to listen on GB28181 TCP socket";
        return false;
    }

    sockaddr_in actual{};
    socklen_t alen = sizeof(actual);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&actual), &alen) == 0) {
        m_boundPort.store(ntohs(actual.sin_port), std::memory_order_release);
    }
    m_listenFd = fd;
    m_socketPrepared.store(true, std::memory_order_release);
    return true;
}

bool Gb28181StreamIn::start() {
    if (m_running.exchange(true, std::memory_order_acq_rel)) return true;
    std::string err;
    if (!prepareSocket(err)) {
        emitState("error", 0, 0, 0, 0, "", err);
        m_running.store(false, std::memory_order_release);
        return false;
    }
    m_rtpPackets.store(0, std::memory_order_release);
    m_decodedFrames.store(0, std::memory_order_release);
    emitState("connecting", 0, 0, 0, 0, "mpeg-ps", "");

    m_recvThread = std::thread([this] { recvLoop(); });
    m_decodeThread = std::thread([this] { decodeLoop(); });
    return true;
}

void Gb28181StreamIn::closeSockets() {
    if (m_clientFd >= 0) {
        ::close(m_clientFd);
        m_clientFd = -1;
    }
    if (m_listenFd >= 0) {
        ::close(m_listenFd);
        m_listenFd = -1;
    }
    m_socketPrepared.store(false, std::memory_order_release);
}

void Gb28181StreamIn::stop() {
    const bool wasRunning = m_running.exchange(false, std::memory_order_acq_rel);
    m_psCv.notify_all();
    if (m_recvThread.joinable()) m_recvThread.join();
    if (m_decodeThread.joinable()) m_decodeThread.join();
    closeSockets();
    if (wasRunning) {
        emitState("stopped");
    }
}

void Gb28181StreamIn::pushPsChunk(const uint8_t* data, size_t len) {
    if (!data || len == 0) return;
    std::lock_guard<std::mutex> lock(m_psMutex);
    while (m_psBuf.size() + len > kMaxPsBufBytes && !m_psBuf.empty()) {
        const size_t drop = std::min(m_psBuf.size(), len);
        m_psBuf.erase(m_psBuf.begin(), m_psBuf.begin() + static_cast<ptrdiff_t>(drop));
    }
    m_psBuf.insert(m_psBuf.end(), data, data + len);
    m_psCv.notify_all();
}

int Gb28181StreamIn::readPsBytes(uint8_t* dst, int maxBytes) {
    std::unique_lock<std::mutex> lock(m_psMutex);
    m_psCv.wait_for(lock, std::chrono::milliseconds(100), [&] {
        return !m_psBuf.empty() || !m_running.load(std::memory_order_acquire);
    });
    if (!m_running.load(std::memory_order_acquire) && m_psBuf.empty()) {
        return AVERROR_EOF;
    }
    if (m_psBuf.empty()) {
        return AVERROR(EAGAIN);
    }
    const size_t n = std::min(static_cast<size_t>(maxBytes), m_psBuf.size());
    for (size_t i = 0; i < n; ++i) {
        dst[i] = m_psBuf.front();
        m_psBuf.pop_front();
    }
    return static_cast<int>(n);
}

void Gb28181StreamIn::recvLoop() {
    uint8_t buf[65536];
    std::vector<uint8_t> tcpAcc;

    while (m_running.load(std::memory_order_acquire)) {
        if (!m_useTcp) {
            pollfd pfd{m_listenFd, POLLIN, 0};
            if (::poll(&pfd, 1, 100) <= 0) continue;
            const ssize_t n = ::recv(m_listenFd, buf, sizeof(buf), 0);
            if (n <= 0) continue;
            const uint8_t* payload = nullptr;
            size_t payloadLen = 0;
            if (stripRtpHeader(buf, static_cast<size_t>(n), m_expectedSsrc, payload, payloadLen)) {
                m_rtpPackets.fetch_add(1, std::memory_order_relaxed);
                pushPsChunk(payload, payloadLen);
            }
        } else {
            if (m_clientFd < 0) {
                pollfd pfd{m_listenFd, POLLIN, 0};
                if (::poll(&pfd, 1, 100) <= 0) continue;
                m_clientFd = ::accept(m_listenFd, nullptr, nullptr);
                continue;
            }
            pollfd pfd{m_clientFd, POLLIN, 0};
            if (::poll(&pfd, 1, 100) <= 0) continue;
            const ssize_t n = ::recv(m_clientFd, buf, sizeof(buf), 0);
            if (n <= 0) {
                ::close(m_clientFd);
                m_clientFd = -1;
                tcpAcc.clear();
                continue;
            }
            tcpAcc.insert(tcpAcc.end(), buf, buf + n);
            // RFC 4571 2-byte big-endian length framing
            while (tcpAcc.size() >= 2) {
                const uint16_t pktLen = static_cast<uint16_t>((tcpAcc[0] << 8) | tcpAcc[1]);
                if (tcpAcc.size() < 2 + static_cast<size_t>(pktLen)) break;
                const uint8_t* payload = nullptr;
                size_t payloadLen = 0;
                if (stripRtpHeader(tcpAcc.data() + 2, pktLen, m_expectedSsrc, payload, payloadLen)) {
                    m_rtpPackets.fetch_add(1, std::memory_order_relaxed);
                    pushPsChunk(payload, payloadLen);
                }
                tcpAcc.erase(tcpAcc.begin(),
                             tcpAcc.begin() + static_cast<ptrdiff_t>(2 + pktLen));
            }
        }
    }
}

void Gb28181StreamIn::decodeLoop() {
    // Wait for initial MPEG-PS bytes before opening AVFormatContext so stop() never blocks inside probe
    {
        std::unique_lock<std::mutex> lock(m_psMutex);
        m_psCv.wait(lock, [&] {
            return m_psBuf.size() >= 256 || !m_running.load(std::memory_order_acquire);
        });
    }
    if (!m_running.load(std::memory_order_acquire)) return;

    constexpr int kAvioBufSize = 4096;
    auto* avioBuf = static_cast<uint8_t*>(av_malloc(kAvioBufSize));
    if (!avioBuf) return;

    AvioCtxHolder holder{this, [this](uint8_t* dst, int sz) -> int {
                             while (m_running.load(std::memory_order_acquire)) {
                                 const int r = readPsBytes(dst, sz);
                                 if (r != AVERROR(EAGAIN)) return r;
                             }
                             return AVERROR_EOF;
                         }};

    AVIOContext* avioCtx = avio_alloc_context(avioBuf, kAvioBufSize, 0, &holder,
                                              avioReadPacket, nullptr, nullptr);
    if (!avioCtx) {
        av_free(avioBuf);
        return;
    }

    AVFormatContext* fmtCtx = avformat_alloc_context();
    fmtCtx->pb = avioCtx;
    fmtCtx->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_NOBUFFER | AVFMT_FLAG_FLUSH_PACKETS;
    fmtCtx->probesize = 4096;
    fmtCtx->max_analyze_duration = 0;

    const AVInputFormat* mpegFmt = av_find_input_format("mpeg");
    if (avformat_open_input(&fmtCtx, nullptr, const_cast<AVInputFormat*>(mpegFmt), nullptr) < 0) {
        emitState("error", 0, 0, 0, 0, "mpeg-ps", "Failed to open MPEG-PS stream");
        avformat_free_context(fmtCtx);
        av_freep(&avioCtx->buffer);
        avio_context_free(&avioCtx);
        return;
    }

    FFmpegVideoDecoder decoder;
    bool decoderReady = false;
    std::string codecName = "h264";
    int videoIdx = -1;

    AVPacket* pkt = av_packet_alloc();
    uint64_t frameSeq = 0;
    uint64_t winFrames = 0;
    auto lastStat = std::chrono::steady_clock::now();

    while (m_running.load(std::memory_order_acquire)) {
        const int ret = av_read_frame(fmtCtx, pkt);
        if (ret < 0) {
            if (ret == AVERROR_EOF || !m_running.load(std::memory_order_acquire)) break;
            continue;
        }
        const int si = pkt->stream_index;
        if (si < 0 || static_cast<unsigned int>(si) >= fmtCtx->nb_streams) {
            av_packet_unref(pkt);
            continue;
        }
        auto* par = fmtCtx->streams[si]->codecpar;
        if (par->codec_type != AVMEDIA_TYPE_VIDEO) {
            av_packet_unref(pkt);
            continue;
        }
        if (!decoderReady) {
            videoIdx = si;
            if (par->codec_id == AV_CODEC_ID_HEVC) {
                codecName = "hevc";
            } else if (par->codec_id == AV_CODEC_ID_MPEG4) {
                codecName = "mpeg4";
            } else if (par->codec_id == AV_CODEC_ID_H264) {
                codecName = "h264";
            } else {
                // Without PSM (0x000001BC), FFmpeg's mpeg demuxer defaults 0xE0 to mpeg1/mpeg2video.
                // Sniff Annex-B start codes for HEVC VPS/SPS/PPS (NAL types 32/33/34); default to h264.
                codecName = "h264";
                const uint8_t* p = pkt->data;
                const int sz = pkt->size;
                for (int i = 0; i + 4 < sz; ++i) {
                    int off = -1;
                    if (p[i] == 0x00 && p[i + 1] == 0x00 && p[i + 2] == 0x01) {
                        off = i + 3;
                    } else if (i + 5 < sz && p[i] == 0x00 && p[i + 1] == 0x00 &&
                               p[i + 2] == 0x00 && p[i + 3] == 0x01) {
                        off = i + 4;
                    }
                    if (off >= 0 && off < sz) {
                        const uint8_t hevcNal = (p[off] & 0x7E) >> 1;
                        const uint8_t h264Nal = p[off] & 0x1F;
                        if (hevcNal == 32 || hevcNal == 33 || hevcNal == 34) {
                            codecName = "hevc";
                            break;
                        }
                        if (h264Nal == 7 || h264Nal == 8 || h264Nal == 5) {
                            codecName = "h264";
                            break;
                        }
                    }
                }
            }
            std::string derr;
            if (!decoder.init(codecName, derr)) {
                emitState("error", 0, 0, 0, 0, codecName, derr);
                av_packet_unref(pkt);
                break;
            }
            decoderReady = true;
        }
        if (si == videoIdx) {
            auto img = decoder.decodePacket(pkt->data, static_cast<size_t>(pkt->size), pkt->pts);
            if (img && !img->empty()) {
                m_decodedFrames.fetch_add(1, std::memory_order_relaxed);
                ++frameSeq;
                ++winFrames;
                FrameCallback cb;
                {
                    std::lock_guard<std::mutex> lock(m_cbMutex);
                    cb = m_onFrame;
                }
                if (cb) cb(img, frameSeq);

                const auto now = std::chrono::steady_clock::now();
                const double winSec = std::chrono::duration<double>(now - lastStat).count();
                if (winSec >= 2.0 || frameSeq == 1) {
                    emitState("online", winSec > 0.05 ? winFrames / winSec : 0.0, 0,
                              img->width(), img->height(), codecName, "");
                    if (winSec >= 2.0) {
                        lastStat = now;
                        winFrames = 0;
                    }
                }
            }
        }
        av_packet_unref(pkt);
    }

    av_packet_free(&pkt);
    avformat_close_input(&fmtCtx);
    av_freep(&avioCtx->buffer);
    avio_context_free(&avioCtx);
}

} // namespace framedag_engine
