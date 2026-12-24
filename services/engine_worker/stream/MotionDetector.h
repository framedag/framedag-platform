// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_STREAM_MOTION_DETECTOR_H_
#define FRAMEDAG_STREAM_MOTION_DETECTOR_H_

#include <cstdint>
#include <mutex>

#include <opencv2/core.hpp>

#include "ImageBuffer.h"
#include "StreamTypes.h"

namespace framedag_engine {

// Lightweight grayscale frame-difference motion detector for zero-latency worker wakeups.
class MotionDetector {
public:
    void configure(const MotionConfig& cfg);
    bool enabled() const;

    // Evaluates motion on the incoming frame and maintains the hold_sec wake window.
    // Returns true if motion is currently active (triggered on this frame or inside hold window).
    bool processFrame(const framedag_core::ImageBuffer& frame, int64_t nowMs, bool& freshTriggerOut);
    void reset();

private:
    mutable std::mutex m_cfgMutex;
    MotionConfig m_cfg;
    uint64_t m_cfgGeneration = 0;

    mutable std::mutex m_stateMutex;
    cv::Mat m_prevGray;
    cv::Mat m_roiMask;
    int m_maskW = 0;
    int m_maskH = 0;
    int64_t m_activeUntilMs = 0;
    uint64_t m_stateGeneration = 0;
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_MOTION_DETECTOR_H_
