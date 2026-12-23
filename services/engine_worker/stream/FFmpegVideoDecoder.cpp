// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "FFmpegVideoDecoder.h"

#include <algorithm>
#include <cctype>
#include <cstring>

namespace framedag_engine {

namespace {
std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}
} // namespace

FFmpegVideoDecoder::~FFmpegVideoDecoder() {
    reset();
}

void FFmpegVideoDecoder::reset() {
    if (m_sws) {
        sws_freeContext(m_sws);
        m_sws = nullptr;
    }
    if (m_pkt) {
        av_packet_free(&m_pkt);
        m_pkt = nullptr;
    }
    if (m_frame) {
        av_frame_free(&m_frame);
        m_frame = nullptr;
    }
    if (m_ctx) {
        avcodec_free_context(&m_ctx);
        m_ctx = nullptr;
    }
    m_swsW = 0;
    m_swsH = 0;
    m_swsFmt = AV_PIX_FMT_NONE;
    m_width = 0;
    m_height = 0;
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
    m_ctx = avcodec_alloc_context3(dec);
    if (!m_ctx) {
        errorOut = "Failed to allocate AVCodecContext";
        return false;
    }
    m_ctx->thread_count = 2;
    m_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(m_ctx, dec, nullptr) < 0) {
        errorOut = "Failed to open FFmpeg decoder for: " + codecName;
        reset();
        return false;
    }
    m_frame = av_frame_alloc();
    m_pkt = av_packet_alloc();
    m_codecName = codecNameFromId(id);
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
    m_ctx = avcodec_alloc_context3(dec);
    if (!m_ctx) {
        errorOut = "Failed to allocate AVCodecContext";
        return false;
    }
    if (avcodec_parameters_to_context(m_ctx, par) < 0) {
        errorOut = "Failed to copy codec parameters";
        reset();
        return false;
    }
    m_ctx->thread_count = 2;
    m_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    if (avcodec_open2(m_ctx, dec, nullptr) < 0) {
        errorOut = "Failed to open FFmpeg decoder";
        reset();
        return false;
    }
    m_frame = av_frame_alloc();
    m_pkt = av_packet_alloc();
    m_width = par->width;
    m_height = par->height;
    m_codecName = codecNameFromId(par->codec_id);
    return true;
}

std::shared_ptr<framedag_core::ImageBuffer> FFmpegVideoDecoder::convertFrame(const AVFrame* frame) {
    if (!frame || frame->width <= 0 || frame->height <= 0) return nullptr;
    const auto srcFmt = static_cast<AVPixelFormat>(frame->format);
    if (!m_sws || m_swsW != frame->width || m_swsH != frame->height || m_swsFmt != srcFmt) {
        if (m_sws) sws_freeContext(m_sws);
        m_sws = sws_getContext(frame->width, frame->height, srcFmt,
                               frame->width, frame->height, AV_PIX_FMT_BGR24,
                               SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!m_sws) return nullptr;
        m_swsW = frame->width;
        m_swsH = frame->height;
        m_swsFmt = srcFmt;
    }
    m_width = frame->width;
    m_height = frame->height;

    auto out = std::make_shared<framedag_core::ImageBuffer>(
        framedag_core::ImageBuffer::allocateCpu(frame->width, frame->height, FRAMEDAG_PIX_BGR8));
    if (out->empty()) return nullptr;

    uint8_t* dstData[4] = {out->data(), nullptr, nullptr, nullptr};
    int dstStride[4] = {out->stride(), 0, 0, 0};
    sws_scale(m_sws, frame->data, frame->linesize, 0, frame->height, dstData, dstStride);
    return out;
}

std::shared_ptr<framedag_core::ImageBuffer> FFmpegVideoDecoder::decodePacket(const uint8_t* data,
                                                                           size_t size,
                                                                           int64_t pts) {
    if (!m_ctx || !m_pkt || !m_frame || !data || size == 0) return nullptr;
    av_packet_unref(m_pkt);
    if (av_new_packet(m_pkt, static_cast<int>(size)) < 0) return nullptr;
    std::memcpy(m_pkt->data, data, size);
    m_pkt->pts = pts;
    m_pkt->dts = pts;
    auto res = decodeAvPacket(m_pkt);
    av_packet_unref(m_pkt);
    return res;
}

std::shared_ptr<framedag_core::ImageBuffer> FFmpegVideoDecoder::decodeAvPacket(const AVPacket* pkt) {
    if (!m_ctx || !m_frame || !pkt) return nullptr;
    const int sendRet = avcodec_send_packet(m_ctx, pkt);
    if (sendRet < 0 && sendRet != AVERROR(EAGAIN)) {
        return nullptr;
    }
    std::shared_ptr<framedag_core::ImageBuffer> latest;
    while (avcodec_receive_frame(m_ctx, m_frame) == 0) {
        latest = convertFrame(m_frame);
        av_frame_unref(m_frame);
    }
    return latest;
}

} // namespace framedag_engine
