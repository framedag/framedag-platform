// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_STREAM_MOTION_DETECTOR_H_
#define VISION_STREAM_MOTION_DETECTOR_H_

#include <cstdint>
#include <mutex>

#include <opencv2/core.hpp>

#include "ImageBuffer.h"
#include "StreamTypes.h"

namespace vision_engine {

// Lightweight grayscale frame-difference motion detector for zero-latency worker wakeups.
class MotionDetector {
public:
    void configure(const MotionConfig& cfg);
    bool enabled() const;

    // Evaluates motion on the incoming frame and maintains the hold_sec wake window.
    // Returns true if motion is currently active (triggered on this frame or inside hold window).
    bool processFrame(const vision_core::ImageBuffer& frame, int64_t nowMs, bool& freshTriggerOut);
    void reset();

private:
    mutable std::mutex m_mutex;
    MotionConfig m_cfg;
    cv::Mat m_prevGray;
    cv::Mat m_roiMask;
    int m_maskW = 0;
    int m_maskH = 0;
    int64_t m_activeUntilMs = 0;
};

} // namespace vision_engine

#endif // VISION_STREAM_MOTION_DETECTOR_H_
