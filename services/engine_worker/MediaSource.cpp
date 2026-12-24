// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MediaSource.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <optional>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "ImageBuffer.h"

namespace framedag_engine {

namespace {

using json = nlohmann::json;

std::optional<int> readJsonInt(const json& cfg, const char* key) {
    const auto it = cfg.find(key);
    if (it == cfg.end() || it->is_null()) return std::nullopt;
    try {
        if (it->is_number_integer()) {
            return it->get<int>();
        }
        if (it->is_number_float()) {
            const double d = it->get<double>();
            if (!std::isfinite(d) || d < static_cast<double>(std::numeric_limits<int>::min()) ||
                d > static_cast<double>(std::numeric_limits<int>::max())) {
                return std::nullopt;
            }
            return static_cast<int>(d);
        }
    } catch (const json::exception&) {
        return std::nullopt;
    }
    return std::nullopt;
}

std::string readJsonString(const json& cfg, const char* key) {
    const auto it = cfg.find(key);
    if (it == cfg.end() || !it->is_string()) return {};
    try {
        return it->get<std::string>();
    } catch (const json::exception&) {
        return {};
    }
}

} // namespace

MediaSource::MediaSource() = default;
MediaSource::~MediaSource() = default;

bool MediaSource::configure(const std::string& sourceType,
                            const nlohmann::json& config,
                            std::string& errorOut) {
    m_type = sourceType;
    m_lastError.clear();
    m_cap.reset();
    m_staticImage.reset();
    m_width = std::clamp(readJsonInt(config, "width").value_or(640), 160, 1920);
    m_height = std::clamp(readJsonInt(config, "height").value_or(480), 120, 1080);
    m_targetFps = std::clamp(readJsonInt(config, "target_fps").value_or(10), 1, 60);
    m_url = readJsonString(config, "url");
    if (m_url.empty()) m_url = readJsonString(config, "path");

    if (m_type == "source.video_or_rtsp" || m_type == "source.rtsp") {
        if (m_url.empty()) {
            m_lastError = "source.video_or_rtsp requires 'url'";
            errorOut = m_lastError;
            return false;
        }
        const int openTimeoutMs =
            std::clamp(readJsonInt(config, "open_timeout_ms").value_or(5000), 100, 60000);
        const int readTimeoutMs =
            std::clamp(readJsonInt(config, "read_timeout_ms").value_or(openTimeoutMs), 100, 60000);
        const std::vector<int> params = {
            cv::CAP_PROP_OPEN_TIMEOUT_MSEC,
            openTimeoutMs,
            cv::CAP_PROP_READ_TIMEOUT_MSEC,
            readTimeoutMs,
        };
        m_cap = std::make_unique<cv::VideoCapture>();
        bool opened = m_cap->open(m_url, cv::CAP_FFMPEG, params);
        if (!opened && m_url.find("://") == std::string_view::npos) {
            // Local devices/files may be better served by OpenCV's default backend.
            m_cap->release();
            opened = m_cap->open(m_url);
        }
        if (!opened) {
            m_lastError = "Failed to open video/RTSP source: " + m_url +
                          " (open_timeout_ms=" + std::to_string(openTimeoutMs) +
                          ", read_timeout_ms=" + std::to_string(readTimeoutMs) + ")";
            errorOut = m_lastError;
            m_cap.reset();
            return false;
        }
    } else if (m_type == "source.image" && !m_url.empty()) {
        std::error_code ec;
        if (!std::filesystem::exists(m_url, ec) || ec) {
            m_lastError = "Failed to load image: " + m_url;
            errorOut = m_lastError;
            return false;
        }
        cv::Mat img = cv::imread(m_url, cv::IMREAD_COLOR);
        if (img.empty()) {
            m_lastError = "Failed to decode image: " + m_url;
            errorOut = m_lastError;
            return false;
        }
        auto loaded = framedag_core::ImageBuffer::fromCvMatCopy(img, FRAMEDAG_PIX_BGR8);
        if (loaded.empty()) {
            m_lastError = "Failed to convert image: " + m_url;
            errorOut = m_lastError;
            return false;
        }
        m_staticImage = std::make_unique<framedag_core::ImageBuffer>(std::move(loaded));
    }
    return true;
}

framedag_core::ImageBuffer MediaSource::renderTestPatternFrame(uint64_t seq) const {
    // Clean synthetic industrial conveyor frame with moving workpiece & defect blob
    cv::Mat frame(m_height, m_width, CV_8UC3, cv::Scalar(32, 34, 38));

    // Conveyor guide lines
    cv::line(frame, cv::Point(0, 48), cv::Point(m_width, 48), cv::Scalar(70, 74, 82), 2);
    cv::line(frame, cv::Point(0, m_height - 48), cv::Point(m_width, m_height - 48),
             cv::Scalar(70, 74, 82), 2);

    // Subtle grid
    for (int x = 0; x < m_width; x += 64) {
        cv::line(frame, cv::Point(x, 48), cv::Point(x, m_height - 48), cv::Scalar(42, 44, 50), 1);
    }

    // Moving bright target 1 (triggers OpenCV contour & ByteTrack & zone intrusion!)
    const int span = std::max(1, m_width - 140);
    const double seqf = static_cast<double>(seq);
    const int x1 = 40 + static_cast<int>((seq * 11) % static_cast<uint64_t>(span));
    const int y1 = static_cast<int>(m_height * 0.35 + 38.0 * std::sin(seqf * 0.12));
    cv::rectangle(frame, cv::Rect(x1, y1, 78, 62), cv::Scalar(225, 228, 232), cv::FILLED);
    cv::rectangle(frame, cv::Rect(x1 + 12, y1 + 12, 22, 14), cv::Scalar(48, 52, 210), cv::FILLED);

    // Secondary moving bright blob (defect anomaly)
    const int x2 = m_width - 120 - static_cast<int>((seq * 7) % static_cast<uint64_t>(span));
    const int y2 = static_cast<int>(m_height * 0.62 + 24.0 * std::cos(seqf * 0.09));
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

bool MediaSource::nextFrame(framedag_core::ImageBuffer& outFrame, uint64_t& frameIdOut) {
    const uint64_t seq = m_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    frameIdOut = seq;

    if (m_type == "source.video_or_rtsp" || m_type == "source.rtsp") {
        if (!m_cap || !m_cap->isOpened()) {
            m_lastError = "Video source is not open";
            return false;
        }
        cv::Mat img;
        if (!m_cap->read(img) || img.empty()) {
            m_lastError = "Failed to read frame from video/RTSP source";
            return false;
        }
        outFrame = framedag_core::ImageBuffer::fromCvMatCopy(img, FRAMEDAG_PIX_BGR8);
        if (outFrame.empty()) {
            m_lastError = "Failed to convert video/RTSP frame";
            return false;
        }
        m_lastError.clear();
        return true;
    }
    if (m_type == "source.image" && m_staticImage && !m_staticImage->empty()) {
        outFrame = *m_staticImage;
        return true;
    }
    outFrame = renderTestPatternFrame(seq);
    if (outFrame.empty()) {
        m_lastError = "Failed to render test pattern frame";
        return false;
    }
    return true;
}

} // namespace framedag_engine
