// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MotionDetector.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace framedag_engine {

void MotionDetector::configure(const MotionConfig& cfg) {
    MotionConfig sanitized = cfg;
    sanitized.sensitivity = std::clamp(sanitized.sensitivity, 0.0, 1.0);
    sanitized.minAreaRatio = std::clamp(sanitized.minAreaRatio, 0.0, 1.0);
    sanitized.holdSec = std::clamp(sanitized.holdSec, 1, 86400);
    const bool enabled = sanitized.enabled;

    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_cfgMutex);
        m_cfg = std::move(sanitized);
        generation = ++m_cfgGeneration;
    }
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_stateGeneration = generation;
        m_roiMask.release();
        m_maskW = 0;
        m_maskH = 0;
        if (!enabled) {
            m_prevGray.release();
            m_activeUntilMs = 0;
        }
    }
}

bool MotionDetector::enabled() const {
    std::lock_guard<std::mutex> lock(m_cfgMutex);
    return m_cfg.enabled;
}

void MotionDetector::reset() {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    m_prevGray.release();
    m_activeUntilMs = 0;
}

bool MotionDetector::processFrame(const framedag_core::ImageBuffer& frame,
                                  int64_t nowMs,
                                  bool& freshTriggerOut) {
    freshTriggerOut = false;

    MotionConfig cfg;
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(m_cfgMutex);
        cfg = m_cfg;
        generation = m_cfgGeneration;
    }
    if (!cfg.enabled || frame.empty()) return true;

    cv::Mat bgr = frame.toCvMatView();
    if (bgr.empty()) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        return m_stateGeneration == generation && nowMs < m_activeUntilMs;
    }

    // Downscale to <= 320px wide for sub-millisecond frame-difference cost.
    const int dstW = std::min(320, bgr.cols);
    const double scale = static_cast<double>(dstW) / static_cast<double>(bgr.cols);
    const int dstH = std::max(1, static_cast<int>(bgr.rows * scale));

    cv::Mat small;
    cv::resize(bgr, small, cv::Size(dstW, dstH), 0, 0, cv::INTER_AREA);
    cv::Mat gray;
    if (small.channels() == 3) {
        cv::cvtColor(small, gray, cv::COLOR_BGR2GRAY);
    } else {
        gray = small.clone();
    }
    cv::GaussianBlur(gray, gray, cv::Size(5, 5), 0);

    cv::Mat prevGray;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (m_stateGeneration != generation) return nowMs < m_activeUntilMs;
        prevGray = m_prevGray;
    }

    if (prevGray.empty() || prevGray.size() != gray.size()) {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (m_stateGeneration != generation) return nowMs < m_activeUntilMs;
        m_prevGray = gray;
        return nowMs < m_activeUntilMs;
    }

    // Build/cache the scaled ROI mask when configured.
    cv::Mat roiMask;
    if (cfg.roi.size() >= 3) {
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            if (m_stateGeneration == generation && !m_roiMask.empty() &&
                m_maskW == dstW && m_maskH == dstH) {
                roiMask = m_roiMask;
            }
        }
        if (roiMask.empty()) {
            cv::Mat built = cv::Mat::zeros(dstH, dstW, CV_8UC1);
            std::vector<cv::Point> pts;
            pts.reserve(cfg.roi.size());
            for (const auto& pt : cfg.roi) {
                const int px = static_cast<int>(static_cast<double>(pt.x) * scale);
                const int py = static_cast<int>(static_cast<double>(pt.y) * scale);
                pts.emplace_back(std::clamp(px, 0, dstW - 1),
                                 std::clamp(py, 0, dstH - 1));
            }
            const cv::Point* p = pts.data();
            int npts = static_cast<int>(pts.size());
            cv::fillPoly(built, &p, &npts, 1, cv::Scalar(255));
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                if (m_stateGeneration == generation) {
                    m_roiMask = built;
                    m_maskW = dstW;
                    m_maskH = dstH;
                }
            }
            roiMask = std::move(built);
        }
    }

    double denomArea = static_cast<double>(dstW * dstH);
    if (!roiMask.empty()) {
        const double maskPixels = static_cast<double>(cv::countNonZero(roiMask));
        if (maskPixels > 1.0) denomArea = maskPixels;
    }

    cv::Mat diff;
    cv::absdiff(prevGray, gray, diff);

    const double thresh = std::clamp(cfg.sensitivity * 100.0, 5.0, 80.0);
    cv::Mat bin;
    cv::threshold(diff, bin, thresh, 255, cv::THRESH_BINARY);
    if (!roiMask.empty()) {
        cv::bitwise_and(bin, roiMask, bin);
    }

    const double changed = static_cast<double>(cv::countNonZero(bin));
    const double ratio = changed / std::max(1.0, denomArea);
    const bool triggered = ratio >= cfg.minAreaRatio;
    const auto holdMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            cfg.holdDuration())
                            .count();

    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (m_stateGeneration != generation) return nowMs < m_activeUntilMs;
    m_prevGray = gray;
    if (triggered) {
        const bool wasActive = nowMs < m_activeUntilMs;
        m_activeUntilMs = nowMs + holdMs;
        if (!wasActive) freshTriggerOut = true;
        return true;
    }
    return nowMs < m_activeUntilMs;
}

} // namespace framedag_engine
