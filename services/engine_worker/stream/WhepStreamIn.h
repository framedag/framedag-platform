// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Native C++20 WebRTC WHEP (RFC 9725) client using libnice + OpenSSL DTLS + libsrtp2 + FFmpeg.
// Aligned with owt-server's lightweight WebRtcTransport stack without heavy libwebrtc dependency.

#ifndef FRAMEDAG_STREAM_WHEP_STREAM_IN_H_
#define FRAMEDAG_STREAM_WHEP_STREAM_IN_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "IStreamIn.h"

namespace framedag_engine {

class WhepStreamIn final : public IStreamIn {
public:
    explicit WhepStreamIn(StreamConfig cfg);
    ~WhepStreamIn() override;

    WhepStreamIn(const WhepStreamIn&) = delete;
    WhepStreamIn& operator=(const WhepStreamIn&) = delete;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return m_running.load(std::memory_order_acquire); }

    void setFrameCallback(FrameCallback cb) override;
    void setStateCallback(StateCallback cb) override;

    uint64_t decodedFrames() const { return m_decodedFrames.load(std::memory_order_acquire); }
    uint64_t rtpPacketsReceived() const { return m_rtpPackets.load(std::memory_order_acquire); }

    static bool probe(const StreamConfig& cfg,
                      int timeoutMs,
                      StreamProbeInfo& outInfo,
                      std::string& errorOut);

    // Public helpers used by unit tests (RFC 6184 H.264 / RFC 7741 VP8 depacketizers)
    struct H264Depacketizer {
        static constexpr size_t kMaxFrameBytes = 4 * 1024 * 1024;
        std::vector<uint8_t> frameBuf;
        std::vector<uint8_t> fuaBuf;
        bool inFua = false;

        // Returns complete Annex-B access unit when RTP marker bit completes a frame
        bool push(const uint8_t* payload, size_t len, bool marker, std::vector<uint8_t>& outAu);
        void reset();
    };

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    StreamConfig m_cfg;
    std::atomic<bool> m_running{false};
    std::atomic<uint64_t> m_decodedFrames{0};
    std::atomic<uint64_t> m_rtpPackets{0};
    std::jthread m_thread;

    mutable std::mutex m_cbMutex;
    FrameCallback m_onFrame;
    StateCallback m_onState;

    std::mutex m_stopMutex;
    std::condition_variable m_stopCv;

    void emitState(const std::string& status,
                   double fps = 0.0,
                   int64_t bitrateKbps = 0,
                   int width = 0,
                   int height = 0,
                   const std::string& codec = "",
                   const std::string& err = "");
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_WHEP_STREAM_IN_H_
