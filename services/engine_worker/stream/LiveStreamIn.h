// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Multi-protocol FFmpeg pull ingest modeled after owt-server LiveStreamIn & StreamingDemuxer.

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>

#include "IStreamIn.h"
#include "TimeoutHandler.h"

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

    void setVideoFrameCallback(VideoFrameCallback cb) override;
    void setStateCallback(StateCallback cb) override;

    uint64_t decodedVideoFrames() const { return m_decodedVideoFrames.load(std::memory_order_acquire); }

    static bool probe(const StreamConfig& cfg,
                      int timeoutMs,
                      StreamProbeInfo& outInfo,
                      std::string& errorOut);

    static std::string buildEffectiveUri(const StreamConfig& cfg);

private:
    void receiveLoop(std::stop_token stopToken);
    void testPatternLoop(std::stop_token stopToken);
    void emitState(const std::string& status,
                   double fps = 0.0,
                   int64_t bitrateKbps = 0,
                   int width = 0,
                   int height = 0,
                   const std::string& codec = "",
                   const std::string& err = "");
    static void interruptibleSleep(std::stop_token stopToken, int totalMs);

    StreamConfig m_cfg;
    std::atomic<bool> m_running{false};
    std::atomic<uint64_t> m_decodedVideoFrames{0};
    std::jthread m_thread;
    std::unique_ptr<TimeoutHandler> m_timeout;

    mutable std::mutex m_cbMutex;
    VideoFrameCallback m_onVideoFrame;
    StateCallback m_onState;
};

} // namespace framedag_engine
