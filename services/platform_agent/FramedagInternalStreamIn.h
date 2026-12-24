// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "stream/IStreamIn.h"
#include "stream/StreamTypes.h"

namespace framedag_base {
class InternalClient;
class FFmpegFrameDecoder;
class FrameDestination;
}
struct SwsContext;

namespace framedag_audio {
class AudioDecoder;
}

namespace framedag_engine {

struct IngestSourceEndpoint {
    std::string id;
    std::string ip;
    int port = 0;
    bool useTls = false;
    std::string tlsCaFile;
};

// IStreamIn implementation backed by framedag's internal media distribution
// protocol (framedag_base::InternalClient). Video/audio frames are decoded with
// framedag's own FFmpegFrameDecoder / AudioDecoder and forwarded into the
// platform MediaStreamHub through the standard callbacks.
class FramedagInternalStreamIn final : public IStreamIn {
public:
    FramedagInternalStreamIn(StreamConfig cfg,
                             IngestSourceEndpoint audioSource,
                             IngestSourceEndpoint videoSource,
                             bool enableAudio,
                             bool enableVideo);
    ~FramedagInternalStreamIn() override;

    FramedagInternalStreamIn(const FramedagInternalStreamIn&) = delete;
    FramedagInternalStreamIn& operator=(const FramedagInternalStreamIn&) = delete;

    bool start() override;
    void stop() override;
    bool isRunning() const override { return m_running.load(std::memory_order_acquire); }

    void setVideoFrameCallback(VideoFrameCallback cb) override;
    void setStateCallback(StateCallback cb) override;
    void setAudioFrameCallback(AudioFrameCallback cb) override;

    uint64_t decodedVideoFrames() const { return m_videoFrames.load(std::memory_order_relaxed); }
    uint64_t decodedAudioFrames() const { return m_audioFrames.load(std::memory_order_relaxed); }
    uint64_t droppedVideoFrames() const;
    uint64_t droppedAudioFrames() const;
    std::string status() const;
    std::string lastError() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;

    StreamConfig m_cfg;
    IngestSourceEndpoint m_audioSource;
    IngestSourceEndpoint m_videoSource;
    bool m_enableAudio = true;
    bool m_enableVideo = true;

    std::atomic<bool> m_running{false};
    std::atomic<uint64_t> m_videoFrames{0};
    std::atomic<uint64_t> m_audioFrames{0};
    std::atomic<uint32_t> m_lastVideoTimestamp{0};

    mutable std::mutex m_cbMutex;
    VideoFrameCallback m_onVideoFrame;
    AudioFrameCallback m_onAudioFrame;
    StateCallback m_onState;

    mutable std::mutex m_stateMutex;
    std::string m_status = "idle";
    std::string m_lastError;

    void emitState(const std::string& status, const std::string& err = "");
    void emitVideo(std::shared_ptr<const framedag_core::ImageBuffer> image);
    void emitAudio(std::shared_ptr<const AudioFrame> audio);
};

} // namespace framedag_engine
