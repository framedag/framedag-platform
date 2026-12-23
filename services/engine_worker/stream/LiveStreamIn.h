// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Multi-protocol FFmpeg pull ingest modeled after owt-server LiveStreamIn & StreamingDemuxer.

#ifndef FRAMEDAG_STREAM_LIVE_STREAM_IN_H_
#define FRAMEDAG_STREAM_LIVE_STREAM_IN_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "FFmpegVideoDecoder.h"
#include "IStreamIn.h"
#include "TimeoutHandler.h"

extern "C" {
#include <libavcodec/bsf.h>
#include <libavformat/avformat.h>
}

namespace framedag_engine {

class LiveStreamIn final : public IStreamIn {
public:
    explicit LiveStreamIn(StreamConfig cfg);
    ~LiveStreamIn() override;

    LiveStreamIn(const LiveStreamIn&) = delete;
    LiveStreamIn& operator=(const LiveStreamIn&) = delete;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return m_running.load(std::memory_order_acquire); }

    void setFrameCallback(FrameCallback cb) override;
    void setStateCallback(StateCallback cb) override;

    uint64_t decodedFrames() const { return m_decodedFrames.load(std::memory_order_acquire); }

    static bool probe(const StreamConfig& cfg,
                      int timeoutMs,
                      StreamProbeInfo& outInfo,
                      std::string& errorOut);

    static std::string buildEffectiveUri(const StreamConfig& cfg);

private:
    void receiveLoop();
    void testPatternLoop();
    void emitState(const std::string& status,
                   double fps = 0.0,
                   int64_t bitrateKbps = 0,
                   int width = 0,
                   int height = 0,
                   const std::string& codec = "",
                   const std::string& err = "");
    static void interruptibleSleep(std::atomic<bool>& running, int totalMs);

    StreamConfig m_cfg;
    std::atomic<bool> m_running{false};
    std::atomic<uint64_t> m_decodedFrames{0};
    std::thread m_thread;
    TimeoutHandler m_timeout;

    mutable std::mutex m_cbMutex;
    FrameCallback m_onFrame;
    StateCallback m_onState;
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_LIVE_STREAM_IN_H_
