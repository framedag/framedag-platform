// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_STREAM_ISTREAM_IN_H_
#define FRAMEDAG_STREAM_ISTREAM_IN_H_

#include <cstdint>
#include <functional>
#include <memory>

#include "ImageBuffer.h"
#include "StreamTypes.h"

namespace framedag_engine {

using FrameCallback =
    std::function<void(std::shared_ptr<const framedag_core::ImageBuffer>, uint64_t seq)>;
using StateCallback = std::function<void(const StreamStatusUpdate&)>;

// Common interface implemented by all pull/push/WebRTC stream ingests.
// Each implementation owns its worker thread(s); stop() must interrupt any
// blocking I/O and join those threads before returning.
class IStreamIn {
public:
    virtual ~IStreamIn() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;

    virtual void setFrameCallback(FrameCallback cb) = 0;
    virtual void setStateCallback(StateCallback cb) = 0;
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_ISTREAM_IN_H_
