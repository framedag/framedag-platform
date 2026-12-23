// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_ENGINE_MEDIA_SOURCE_H_
#define FRAMEDAG_ENGINE_MEDIA_SOURCE_H_

#include <atomic>
#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>
#include <opencv2/videoio.hpp>

#include "ImageBuffer.h"

namespace framedag_engine {

class MediaSource {
public:
    MediaSource() = default;
    ~MediaSource() = default;

    bool configure(const std::string& sourceType,
                   const nlohmann::json& config,
                   std::string& errorOut);
    bool nextFrame(framedag_core::ImageBuffer& outFrame, uint64_t& frameIdOut);
    int targetFps() const { return m_targetFps; }

private:
    framedag_core::ImageBuffer renderTestPatternFrame(uint64_t seq) const;

    std::string m_type = "source.test_pattern";
    int m_width = 640;
    int m_height = 480;
    int m_targetFps = 10;
    std::string m_url;
    cv::VideoCapture m_cap;
    framedag_core::ImageBuffer m_staticImage;
    std::atomic<uint64_t> m_seq{0};
};

} // namespace framedag_engine

#endif // FRAMEDAG_ENGINE_MEDIA_SOURCE_H_
