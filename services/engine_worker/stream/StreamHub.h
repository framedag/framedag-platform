// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// StreamHub: owt-server MediaFrameMulticaster-style 1-to-N zero-copy fan-out,
// independent subscriber FPS throttling, pre-roll ring buffer, and on_demand idle reaping.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "IStreamIn.h"
#include "StreamTypes.h"

namespace framedag_engine {

struct HubFrame {
    std::shared_ptr<const framedag_core::ImageBuffer> image;
    uint64_t frameId = 0;
    int64_t timestampMs = 0;
};

struct StreamSubscriberOptions {
    int targetFps = 15;
    size_t queueCapacity = 4;
    bool dropOldest = true; // true: realtime_stream, false: strict_deterministic
};

class StreamSubscriber {
public:
    StreamSubscriber(std::string streamId, StreamSubscriberOptions opts);

    bool pop(HubFrame& out, int timeoutMs = 250);
    void push(const HubFrame& frame);
    void setTargetFps(int fps);
    void close();

    uint64_t droppedFrames() const { return m_dropped.load(std::memory_order_relaxed); }
    const std::string& streamId() const { return m_streamId; }

private:
    std::string m_streamId;
    std::atomic<int> m_targetFps{15};
    size_t m_capacity = 4;
    bool m_dropOldest = true;
    bool m_closed = false; // protected by m_mutex
    std::atomic<uint64_t> m_dropped{0};

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<HubFrame> m_queue;
    std::chrono::steady_clock::time_point m_lastAccept{};
};

class AudioSubscriber {
public:
    AudioSubscriber(std::string streamId, int maxBufferedMs, size_t queueCapacity);

    bool pop(std::shared_ptr<const AudioFrame>& out, int timeoutMs = 250);
    void push(std::shared_ptr<const AudioFrame> frame);
    void close();

    uint64_t droppedChunks() const { return m_dropped.load(std::memory_order_relaxed); }
    const std::string& streamId() const { return m_streamId; }

private:
    std::string m_streamId;
    int m_maxBufferedMs = 500;
    size_t m_capacity = 64;
    bool m_closed = false;
    bool m_gapPending = false;
    std::atomic<uint64_t> m_dropped{0};
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::shared_ptr<const AudioFrame>> m_queue;
    int64_t m_bufferedMs = 0;
};

struct PreRollMedia {
    std::vector<HubFrame> video;
    std::vector<AudioFrame> audio;
};

struct StreamSnapshot {
    uint64_t frameId = 0;
    int64_t timestampMs = 0;
    int width = 0;
    int height = 0;
    double fps = 0.0;
    std::vector<uint8_t> jpeg;
    std::string status = "idle";
    std::string codec;
    bool hasAudio = false;
    std::string audioCodec;
    int audioSampleRate = 0;
    int audioChannels = 0;
};

class StreamHub {
public:
    using StatusCallback = std::function<void(const StreamStatusUpdate&)>;

    StreamHub();
    ~StreamHub();

    StreamHub(const StreamHub&) = delete;
    StreamHub& operator=(const StreamHub&) = delete;

    void setStatusCallback(StatusCallback cb);

    bool startStream(const StreamConfig& cfg, std::string& errorOut);
    bool startStreamWithIngest(const StreamConfig& cfg,
                               std::shared_ptr<IStreamIn> ingest,
                               std::string& errorOut);
    bool openGb28181Receiver(const std::string& streamId,
                             const std::string& bindIp,
                             uint16_t preferredPort,
                             uint32_t ssrc,
                             bool useTcp,
                             std::string& listenIpOut,
                             uint16_t& listenPortOut,
                             std::string& errorOut);
    void stopStream(const std::string& streamId);
    bool hasStream(const std::string& streamId) const;
    bool isStreamRunning(const std::string& streamId) const;

    std::shared_ptr<StreamSubscriber> subscribe(const std::string& streamId,
                                                const StreamSubscriberOptions& opts,
                                                const StreamConfig* autoStartCfg = nullptr);
    void unsubscribe(const std::shared_ptr<StreamSubscriber>& sub);

    std::shared_ptr<AudioSubscriber> subscribeAudio(const std::string& streamId,
                                                    int maxBufferedMs = 500,
                                                    size_t queueCapacity = 64,
                                                    const StreamConfig* autoStartCfg = nullptr);
    void unsubscribeAudio(const std::shared_ptr<AudioSubscriber>& sub);

    std::vector<HubFrame> copyPreRollFrames(const std::string& streamId) const;
    std::vector<AudioFrame> copyPreRollAudio(const std::string& streamId) const;
    PreRollMedia copyPreRollMedia(const std::string& streamId,
                                  int64_t fromMs = 0,
                                  int64_t toMs = 0) const;
    StreamSnapshot latestSnapshot(const std::string& streamId) const;
    uint64_t decodedFrames(const std::string& streamId) const;
    uint64_t decodedAudioFrames(const std::string& streamId) const;
    size_t subscriberCount(const std::string& streamId) const;
    size_t audioSubscriberCount(const std::string& streamId) const;

    static bool probeStream(const StreamConfig& cfg,
                            int timeoutMs,
                            StreamProbeInfo& outInfo,
                            std::string& errorOut);

    void shutdown();

private:
    struct Session {
        StreamConfig cfg;
        std::shared_ptr<IStreamIn> ingest;
        bool running = false;
        std::string status = "idle";
        double fps = 0.0;
        int64_t bitrateKbps = 0;
        int width = 0;
        int height = 0;
        std::string codec;
        std::atomic<uint64_t> decodedFrames{0};
        std::atomic<uint64_t> decodedAudioFrames{0};
        std::shared_ptr<const AudioFrame> latestAudio;

        std::vector<std::shared_ptr<StreamSubscriber>> subscribers;
        std::vector<std::shared_ptr<AudioSubscriber>> audioSubscribers;
        std::deque<HubFrame> preRoll;
        std::deque<AudioFrame> audioPreRoll;
        std::chrono::steady_clock::time_point lastPreRoll{};
        std::chrono::steady_clock::time_point lastSubscriberLeft = std::chrono::steady_clock::now();
        HubFrame latest;
    };

    std::shared_ptr<IStreamIn> createIngest(const StreamConfig& cfg);
    void wireIngestCallbacks(const std::shared_ptr<Session>& s,
                             const std::shared_ptr<IStreamIn>& ing);
    // startSession/stopSessionIngestNoLock must be called with m_lifecycleMutex held.
    bool startSession(const std::shared_ptr<Session>& s,
                      const StreamConfig& cfg,
                      std::string& errorOut);
    void stopSessionIngestNoLock(const std::shared_ptr<Session>& s);
    void stopSessionIngest(const std::shared_ptr<Session>& s);
    void onFrame(const std::shared_ptr<Session>& s,
                 const std::shared_ptr<IStreamIn>& source,
                 std::shared_ptr<const framedag_core::ImageBuffer> img,
                 uint64_t seq);
    void onAudio(const std::shared_ptr<Session>& s,
                 const std::shared_ptr<IStreamIn>& source,
                 std::shared_ptr<const AudioFrame> audio,
                 uint64_t seq);
    void reaperLoop(std::stop_token st);

    mutable std::mutex m_mutex;
    std::unordered_map<std::string, std::shared_ptr<Session>> m_sessions;
    StatusCallback m_onStatus;

    // Serializes ingest start/stop transitions without holding m_mutex across
    // potentially blocking IStreamIn::start()/stop() calls.
    std::mutex m_lifecycleMutex;

    std::atomic<bool> m_alive{true};
    std::mutex m_reaperMutex;
    std::condition_variable m_reaperCv;
    std::jthread m_reaperThread;
};

} // namespace framedag_engine
