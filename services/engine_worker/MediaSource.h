// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_ENGINE_MEDIA_SOURCE_H_
#define VISION_ENGINE_MEDIA_SOURCE_H_

#include <atomic>
#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>
#include <opencv2/videoio.hpp>

#include "ImageBuffer.h"

namespace vision_engine {

class MediaSource {
public:
    MediaSource() = default;
    ~MediaSource() = default;

    bool configure(const std::string& sourceType,
                   const nlohmann::json& config,
                   std::string& errorOut);
    bool nextFrame(vision_core::ImageBuffer& outFrame, uint64_t& frameIdOut);
    int targetFps() const { return m_targetFps; }

private:
    vision_core::ImageBuffer renderTestPatternFrame(uint64_t seq) const;

    std::string m_type = "source.test_pattern";
    int m_width = 640;
    int m_height = 480;
    int m_targetFps = 10;
    std::string m_url;
    cv::VideoCapture m_cap;
    vision_core::ImageBuffer m_staticImage;
    std::atomic<uint64_t> m_seq{0};
};

} // namespace vision_engine

#endif // VISION_ENGINE_MEDIA_SOURCE_H_
