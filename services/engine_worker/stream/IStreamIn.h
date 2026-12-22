// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_STREAM_ISTREAM_IN_H_
#define VISION_STREAM_ISTREAM_IN_H_

#include <functional>
#include <memory>

#include "ImageBuffer.h"
#include "StreamTypes.h"

namespace vision_engine {

using PacketCallback = std::function<void(const EncodedVideoPacket&)>;
using FrameCallback = std::function<void(std::shared_ptr<const vision_core::ImageBuffer>, uint64_t seq)>;
using StateCallback = std::function<void(const StreamStatusUpdate&)>;

class IStreamIn {
public:
    virtual ~IStreamIn() = default;

    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;

    virtual void setFrameCallback(FrameCallback cb) = 0;
    virtual void setStateCallback(StateCallback cb) = 0;
};

} // namespace vision_engine

#endif // VISION_STREAM_ISTREAM_IN_H_
