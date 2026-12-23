// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MotionDetector.h"

#include <algorithm>
#include <vector>

#include <opencv2/imgproc.hpp>

namespace framedag_engine {

void MotionDetector::configure(const MotionConfig& cfg) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cfg = cfg;
    m_roiMask.release();
    m_maskW = 0;
    m_maskH = 0;
    if (!cfg.enabled) {
        m_prevGray.release();
        m_activeUntilMs = 0;
    }
}

bool MotionDetector::enabled() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cfg.enabled;
}

void MotionDetector::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_prevGray.release();
    m_activeUntilMs = 0;
}

bool MotionDetector::processFrame(const framedag_core::ImageBuffer& frame,
                                  int64_t nowMs,
                                  bool& freshTriggerOut) {
    freshTriggerOut = false;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_cfg.enabled || frame.empty()) return true;

    cv::Mat bgr = frame.toCvMatView();
    if (bgr.empty()) return nowMs < m_activeUntilMs;

    // Downscale to <= 320px wide for sub-millisecond frame-difference cost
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

    if (m_prevGray.empty() || m_prevGray.size() != gray.size()) {
        m_prevGray = gray;
        return nowMs < m_activeUntilMs;
    }

    // Build scaled ROI mask if configured
    double denomArea = static_cast<double>(dstW * dstH);
    if (m_cfg.roi.size() >= 3) {
        if (m_roiMask.empty() || m_maskW != dstW || m_maskH != dstH) {
            m_roiMask = cv::Mat::zeros(dstH, dstW, CV_8UC1);
            std::vector<cv::Point> pts;
            pts.reserve(m_cfg.roi.size());
            for (const auto& [x, y] : m_cfg.roi) {
                pts.emplace_back(static_cast<int>(x * scale), static_cast<int>(y * scale));
            }
            const cv::Point* p = pts.data();
            int npts = static_cast<int>(pts.size());
            cv::fillPoly(m_roiMask, &p, &npts, 1, cv::Scalar(255));
            m_maskW = dstW;
            m_maskH = dstH;
        }
        const double maskPixels = static_cast<double>(cv::countNonZero(m_roiMask));
        if (maskPixels > 1.0) denomArea = maskPixels;
    }

    cv::Mat diff;
    cv::absdiff(m_prevGray, gray, diff);
    m_prevGray = gray;

    const double thresh = std::clamp(m_cfg.sensitivity * 100.0, 5.0, 80.0);
    cv::Mat bin;
    cv::threshold(diff, bin, thresh, 255, cv::THRESH_BINARY);
    if (!m_roiMask.empty()) {
        cv::bitwise_and(bin, m_roiMask, bin);
    }

    const double changed = static_cast<double>(cv::countNonZero(bin));
    const double ratio = changed / std::max(1.0, denomArea);
    if (ratio >= m_cfg.minAreaRatio) {
        const bool wasActive = (nowMs < m_activeUntilMs);
        m_activeUntilMs = nowMs + static_cast<int64_t>(std::max(1, m_cfg.holdSec)) * 1000;
        if (!wasActive) freshTriggerOut = true;
        return true;
    }
    return nowMs < m_activeUntilMs;
}

} // namespace framedag_engine
