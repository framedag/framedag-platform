// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "FFmpegVideoDecoder.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>

namespace framedag_engine {

namespace {

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

struct CodecCtxDeleter {
    void operator()(AVCodecContext* ctx) const noexcept {
        if (ctx) avcodec_free_context(&ctx);
    }
};

struct FrameDeleter {
    void operator()(AVFrame* frame) const noexcept {
        if (frame) av_frame_free(&frame);
    }
};

struct PacketDeleter {
    void operator()(AVPacket* pkt) const noexcept {
        if (pkt) av_packet_free(&pkt);
    }
};

struct SwsDeleter {
    void operator()(SwsContext* sws) const noexcept {
        if (sws) sws_freeContext(sws);
    }
};

using CodecCtxPtr = std::unique_ptr<AVCodecContext, CodecCtxDeleter>;
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;
using SwsPtr = std::unique_ptr<SwsContext, SwsDeleter>;

} // namespace

struct FFmpegVideoDecoder::Impl {
    CodecCtxPtr ctx;
    FramePtr frame;
    PacketPtr pkt;
    SwsPtr sws;
    int swsW = 0;
    int swsH = 0;
    AVPixelFormat swsFmt = AV_PIX_FMT_NONE;
    int width = 0;
    int height = 0;
    std::string codecName;

    void reset() {
        sws.reset();
        pkt.reset();
        frame.reset();
        ctx.reset();
        swsW = 0;
        swsH = 0;
        swsFmt = AV_PIX_FMT_NONE;
        width = 0;
        height = 0;
        codecName.clear();
    }
};

FFmpegVideoDecoder::FFmpegVideoDecoder() : m_impl(std::make_unique<Impl>()) {}

FFmpegVideoDecoder::~FFmpegVideoDecoder() = default;

void FFmpegVideoDecoder::reset() {
    if (m_impl) m_impl->reset();
}

AVCodecID FFmpegVideoDecoder::codecIdFromName(const std::string& name) {
    const std::string lo = toLower(name);
    if (lo == "h264" || lo == "avc" || lo == "avc1") return AV_CODEC_ID_H264;
    if (lo == "h265" || lo == "hevc" || lo == "hev1" || lo == "hvc1") return AV_CODEC_ID_HEVC;
    if (lo == "vp8") return AV_CODEC_ID_VP8;
    if (lo == "vp9") return AV_CODEC_ID_VP9;
    if (lo == "av1") return AV_CODEC_ID_AV1;
    if (lo == "mjpeg" || lo == "mjpg" || lo == "jpeg") return AV_CODEC_ID_MJPEG;
    if (lo == "mpeg4" || lo == "mp4v") return AV_CODEC_ID_MPEG4;
    return AV_CODEC_ID_NONE;
}

std::string FFmpegVideoDecoder::codecNameFromId(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264: return "h264";
        case AV_CODEC_ID_HEVC: return "hevc";
        case AV_CODEC_ID_VP8: return "vp8";
        case AV_CODEC_ID_VP9: return "vp9";
        case AV_CODEC_ID_AV1: return "av1";
        case AV_CODEC_ID_MJPEG: return "mjpeg";
        case AV_CODEC_ID_MPEG4: return "mpeg4";
        default: {
            const char* n = avcodec_get_name(id);
            return n ? std::string(n) : "unknown";
        }
    }
}

bool FFmpegVideoDecoder::init(const std::string& codecName, std::string& errorOut) {
    reset();
    const AVCodecID id = codecIdFromName(codecName);
    if (id == AV_CODEC_ID_NONE) {
        errorOut = "Unsupported video codec: " + codecName;
        return false;
    }
    const AVCodec* dec = avcodec_find_decoder(id);
    if (!dec) {
        errorOut = "FFmpeg decoder not found for codec: " + codecName;
        return false;
    }
    m_impl->ctx.reset(avcodec_alloc_context3(dec));
    if (!m_impl->ctx) {
        errorOut = "Failed to allocate AVCodecContext";
        return false;
    }
    m_impl->ctx->thread_count = 2;
    m_impl->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(m_impl->ctx.get(), dec, nullptr) < 0) {
        errorOut = "Failed to open FFmpeg decoder for: " + codecName;
        reset();
        return false;
    }
    m_impl->frame.reset(av_frame_alloc());
    if (!m_impl->frame) {
        errorOut = "Failed to allocate AVFrame";
        reset();
        return false;
    }
    m_impl->pkt.reset(av_packet_alloc());
    if (!m_impl->pkt) {
        errorOut = "Failed to allocate AVPacket";
        reset();
        return false;
    }
    m_impl->codecName = codecNameFromId(id);
    return true;
}

bool FFmpegVideoDecoder::initFromCodecParameters(const AVCodecParameters* par,
                                                 std::string& errorOut) {
    reset();
    if (!par) {
        errorOut = "Null AVCodecParameters";
        return false;
    }
    const AVCodec* dec = avcodec_find_decoder(par->codec_id);
    if (!dec) {
        errorOut = "FFmpeg decoder not found for codec id " + std::to_string(par->codec_id);
        return false;
    }
    m_impl->ctx.reset(avcodec_alloc_context3(dec));
    if (!m_impl->ctx) {
        errorOut = "Failed to allocate AVCodecContext";
        return false;
    }
    if (avcodec_parameters_to_context(m_impl->ctx.get(), par) < 0) {
        errorOut = "Failed to copy codec parameters";
        reset();
        return false;
    }
    m_impl->ctx->thread_count = 2;
    m_impl->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(m_impl->ctx.get(), dec, nullptr) < 0) {
        errorOut = "Failed to open FFmpeg decoder";
        reset();
        return false;
    }
    m_impl->frame.reset(av_frame_alloc());
    if (!m_impl->frame) {
        errorOut = "Failed to allocate AVFrame";
        reset();
        return false;
    }
    m_impl->pkt.reset(av_packet_alloc());
    if (!m_impl->pkt) {
        errorOut = "Failed to allocate AVPacket";
        reset();
        return false;
    }
    m_impl->width = par->width;
    m_impl->height = par->height;
    m_impl->codecName = codecNameFromId(par->codec_id);
    return true;
}

int FFmpegVideoDecoder::width() const {
    return m_impl ? m_impl->width : 0;
}

int FFmpegVideoDecoder::height() const {
    return m_impl ? m_impl->height : 0;
}

std::string FFmpegVideoDecoder::codecName() const {
    return m_impl ? m_impl->codecName : std::string{};
}

std::shared_ptr<framedag_core::ImageBuffer> FFmpegVideoDecoder::convertFrame(const AVFrame* frame) {
    if (!frame || frame->width <= 0 || frame->height <= 0) return nullptr;
    const auto srcFmt = static_cast<AVPixelFormat>(frame->format);
    if (!m_impl->sws || m_impl->swsW != frame->width || m_impl->swsH != frame->height ||
        m_impl->swsFmt != srcFmt) {
        m_impl->sws.reset();
        m_impl->sws.reset(sws_getContext(frame->width, frame->height, srcFmt,
                                         frame->width, frame->height, AV_PIX_FMT_BGR24,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr));
        if (!m_impl->sws) {
            m_impl->swsW = 0;
            m_impl->swsH = 0;
            m_impl->swsFmt = AV_PIX_FMT_NONE;
            return nullptr;
        }
        m_impl->swsW = frame->width;
        m_impl->swsH = frame->height;
        m_impl->swsFmt = srcFmt;
    }
    m_impl->width = frame->width;
    m_impl->height = frame->height;

    auto out = std::make_shared<framedag_core::ImageBuffer>(
        framedag_core::ImageBuffer::allocateCpu(frame->width, frame->height, FRAMEDAG_PIX_BGR8));
    if (out->empty()) return nullptr;

    uint8_t* dstData[4] = {out->data(), nullptr, nullptr, nullptr};
    int dstStride[4] = {out->stride(), 0, 0, 0};
    const int scaled = sws_scale(m_impl->sws.get(), frame->data, frame->linesize, 0, frame->height,
                                 dstData, dstStride);
    if (scaled <= 0) return nullptr;
    return out;
}

std::shared_ptr<framedag_core::ImageBuffer> FFmpegVideoDecoder::decodePacket(const uint8_t* data,
                                                                             size_t size,
                                                                             int64_t pts) {
    if (!m_impl->ctx || !m_impl->pkt || !m_impl->frame || !data || size == 0) return nullptr;
    if (size > static_cast<size_t>(std::numeric_limits<int>::max())) return nullptr;
    const int pktSize = static_cast<int>(size);
    av_packet_unref(m_impl->pkt.get());
    if (av_new_packet(m_impl->pkt.get(), pktSize) < 0) return nullptr;
    std::memcpy(m_impl->pkt->data, data, size);
    m_impl->pkt->pts = pts;
    m_impl->pkt->dts = pts;
    auto res = decodeAvPacket(m_impl->pkt.get());
    av_packet_unref(m_impl->pkt.get());
    return res;
}

std::shared_ptr<framedag_core::ImageBuffer> FFmpegVideoDecoder::decodeAvPacket(const AVPacket* pkt) {
    if (!m_impl->ctx || !m_impl->frame || !pkt) return nullptr;
    const int sendRet = avcodec_send_packet(m_impl->ctx.get(), pkt);
    if (sendRet < 0 && sendRet != AVERROR(EAGAIN)) {
        return nullptr;
    }
    std::shared_ptr<framedag_core::ImageBuffer> latest;
    while (avcodec_receive_frame(m_impl->ctx.get(), m_impl->frame.get()) == 0) {
        latest = convertFrame(m_impl->frame.get());
        av_frame_unref(m_impl->frame.get());
    }
    return latest;
}

} // namespace framedag_engine
