// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MediaSource.h"

#include <algorithm>
#include <cmath>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace framedag_engine {

bool MediaSource::configure(const std::string& sourceType,
                            const nlohmann::json& config,
                            std::string& errorOut)
{
    m_type = sourceType;
    m_width = std::clamp(config.value("width", 640), 160, 1920);
    m_height = std::clamp(config.value("height", 480), 120, 1080);
    m_targetFps = std::clamp(config.value("target_fps", 10), 1, 60);
    m_url = config.value("url", config.value("path", ""));

    if (m_type == "source.video_or_rtsp" || m_type == "source.rtsp") {
        if (m_url.empty()) {
            errorOut = "source.video_or_rtsp requires 'url'";
            return false;
        }
        if (!m_cap.open(m_url)) {
            errorOut = "Failed to open video/RTSP source: " + m_url;
            return false;
        }
    } else if (m_type == "source.image" && !m_url.empty()) {
        cv::Mat img = cv::imread(m_url, cv::IMREAD_COLOR);
        if (img.empty()) {
            errorOut = "Failed to load image: " + m_url;
            return false;
        }
        m_staticImage = framedag_core::ImageBuffer::fromCvMatCopy(img, FRAMEDAG_PIX_BGR8);
    }
    return true;
}

framedag_core::ImageBuffer MediaSource::renderTestPatternFrame(uint64_t seq) const
{
    // Clean synthetic industrial conveyor frame with moving workpiece & defect blob
    cv::Mat frame(m_height, m_width, CV_8UC3, cv::Scalar(32, 34, 38));

    // Conveyor guide lines
    cv::line(frame, cv::Point(0, 48), cv::Point(m_width, 48), cv::Scalar(70, 74, 82), 2);
    cv::line(frame, cv::Point(0, m_height - 48), cv::Point(m_width, m_height - 48), cv::Scalar(70, 74, 82), 2);

    // Subtle grid
    for (int x = 0; x < m_width; x += 64) {
        cv::line(frame, cv::Point(x, 48), cv::Point(x, m_height - 48), cv::Scalar(42, 44, 50), 1);
    }

    // Moving bright target 1 (triggers OpenCV contour & ByteTrack & zone intrusion!)
    const int span = std::max(1, m_width - 140);
    const int x1 = 40 + static_cast<int>((seq * 11) % static_cast<uint64_t>(span));
    const int y1 = static_cast<int>(m_height * 0.35 + 38.0 * std::sin(seq * 0.12));
    cv::rectangle(frame, cv::Rect(x1, y1, 78, 62), cv::Scalar(225, 228, 232), cv::FILLED);
    cv::rectangle(frame, cv::Rect(x1 + 12, y1 + 12, 22, 14), cv::Scalar(48, 52, 210), cv::FILLED);

    // Secondary moving bright blob (defect anomaly)
    const int x2 = m_width - 120 - static_cast<int>((seq * 7) % static_cast<uint64_t>(span));
    const int y2 = static_cast<int>(m_height * 0.62 + 24.0 * std::cos(seq * 0.09));
    cv::circle(frame, cv::Point(x2 + 24, y2 + 24), 24, cv::Scalar(215, 220, 225), cv::FILLED);

    // Stamp frame counter
    cv::putText(frame,
                "FRAMEDAG SYNTHETIC STREAM  #" + std::to_string(seq),
                cv::Point(18, 30),
                cv::FONT_HERSHEY_SIMPLEX,
                0.55,
                cv::Scalar(185, 190, 200),
                1,
                cv::LINE_AA);

    return framedag_core::ImageBuffer::fromCvMatCopy(frame, FRAMEDAG_PIX_BGR8);
}

bool MediaSource::nextFrame(framedag_core::ImageBuffer& outFrame, uint64_t& frameIdOut)
{
    const uint64_t seq = m_seq.fetch_add(1) + 1;
    frameIdOut = seq;

    if (m_type == "source.video_or_rtsp" || m_type == "source.rtsp") {
        cv::Mat img;
        if (!m_cap.read(img) || img.empty()) {
            return false;
        }
        outFrame = framedag_core::ImageBuffer::fromCvMatCopy(img, FRAMEDAG_PIX_BGR8);
        return !outFrame.empty();
    }
    if (m_type == "source.image" && !m_staticImage.empty()) {
        outFrame = m_staticImage;
        return true;
    }
    outFrame = renderTestPatternFrame(seq);
    return !outFrame.empty();
}

} // namespace framedag_engine
