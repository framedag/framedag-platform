// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include "ImageBuffer.h"
#include "StreamTypes.h"

namespace framedag_engine {

using VideoFrameCallback =
    std::function<void(std::shared_ptr<const framedag_core::ImageBuffer>, uint64_t seq)>;
using StateCallback = std::function<void(const StreamStatusUpdate&)>;
using AudioFrameCallback =
    std::function<void(std::shared_ptr<const AudioFrame>, uint64_t seq)>;

// Common interface implemented by all pull/push/WebRTC stream ingests.
// Each implementation owns its worker thread(s); stop() must interrupt any
// blocking I/O and join those threads before returning.
class IStreamIn {
public:
    virtual ~IStreamIn() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;

    virtual void setVideoFrameCallback(VideoFrameCallback cb) = 0;
    virtual void setStateCallback(StateCallback cb) = 0;
    virtual void setAudioFrameCallback(AudioFrameCallback cb) { (void)cb; }
};

} // namespace framedag_engine
