// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_STREAM_FFMPEG_VIDEO_DECODER_H_
#define FRAMEDAG_STREAM_FFMPEG_VIDEO_DECODER_H_

#include <memory>
#include <string>

#include "ImageBuffer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

namespace framedag_engine {

class FFmpegVideoDecoder {
public:
    FFmpegVideoDecoder() = default;
    ~FFmpegVideoDecoder();

    FFmpegVideoDecoder(const FFmpegVideoDecoder&) = delete;
    FFmpegVideoDecoder& operator=(const FFmpegVideoDecoder&) = delete;

    bool init(const std::string& codecName, std::string& errorOut);
    bool initFromCodecParameters(const AVCodecParameters* par, std::string& errorOut);

    // Decode raw packet bytes (Annex-B for H264/HEVC, VP8/VP9 frame, MJPEG, etc.).
    // Returns nullptr if decoder needs more data; returns BGR8 ImageBuffer when a frame is ready.
    std::shared_ptr<framedag_core::ImageBuffer> decodePacket(const uint8_t* data,
                                                           size_t size,
                                                           int64_t pts = AV_NOPTS_VALUE);
    std::shared_ptr<framedag_core::ImageBuffer> decodeAvPacket(const AVPacket* pkt);

    void reset();
    int width() const { return m_width; }
    int height() const { return m_height; }
    std::string codecName() const { return m_codecName; }

    static AVCodecID codecIdFromName(const std::string& name);
    static std::string codecNameFromId(AVCodecID id);

private:
    std::shared_ptr<framedag_core::ImageBuffer> convertFrame(const AVFrame* frame);

    AVCodecContext* m_ctx = nullptr;
    AVFrame* m_frame = nullptr;
    AVPacket* m_pkt = nullptr;
    SwsContext* m_sws = nullptr;
    int m_swsW = 0;
    int m_swsH = 0;
    AVPixelFormat m_swsFmt = AV_PIX_FMT_NONE;
    int m_width = 0;
    int m_height = 0;
    std::string m_codecName;
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_FFMPEG_VIDEO_DECODER_H_
