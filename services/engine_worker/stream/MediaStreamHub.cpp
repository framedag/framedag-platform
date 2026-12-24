// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MediaStreamHub.h"

#include <algorithm>
#include <utility>

#include "Gb28181StreamIn.h"
#include "LiveStreamIn.h"
#include "WhepStreamIn.h"

namespace framedag_engine {

namespace {

using namespace std::chrono_literals;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool streamConfigEquals(const StreamConfig& a, const StreamConfig& b) {
    return a.streamId == b.streamId && a.protocol == b.protocol && a.uri == b.uri &&
           a.auth == b.auth && a.ingestMode == b.ingestMode &&
           a.lifecycleMode == b.lifecycleMode && a.idleTimeoutSec == b.idleTimeoutSec &&
           a.preRollSec == b.preRollSec && a.reconnectInitialMs == b.reconnectInitialMs &&
           a.reconnectMaxMs == b.reconnectMaxMs &&
           a.reconnectMaxRetries == b.reconnectMaxRetries && a.extra == b.extra;
}

} // namespace

VideoSubscriber::VideoSubscriber(std::string streamId, VideoSubscriberOptions opts)
    : m_streamId(std::move(streamId))
    , m_targetFps(std::max(1, opts.targetFps))
    , m_capacity(std::max<size_t>(1, opts.queueCapacity))
    , m_dropOldest(opts.dropOldest) {}

void VideoSubscriber::setTargetFps(int fps) {
    m_targetFps.store(std::max(1, fps), std::memory_order_release);
}

void VideoSubscriber::close() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_closed = true;
    m_cv.notify_all();
}

void VideoSubscriber::push(const VideoFrame& frame) {
    const auto now = std::chrono::steady_clock::now();
    const int fps = m_targetFps.load(std::memory_order_acquire);
    const auto minGap = std::chrono::milliseconds(std::max(1, 1000 / std::max(1, fps)));

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_closed) return;
    if (m_lastAccept.time_since_epoch().count() > 0 && now - m_lastAccept < minGap) {
        return; // Independent per-subscriber FPS throttling
    }
    if (m_queue.size() >= m_capacity) {
        if (m_dropOldest) {
            m_queue.pop_front();
            m_dropped.fetch_add(1, std::memory_order_relaxed);
        } else {
            m_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    m_lastAccept = now;
    m_queue.push_back(frame);
    m_cv.notify_one();
}

bool VideoSubscriber::pop(VideoFrame& out, int timeoutMs) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_cv.wait_for(lock, std::chrono::milliseconds(std::max(0, timeoutMs)), [&] {
        return m_closed || !m_queue.empty();
    });
    if (m_queue.empty()) return false;
    out = std::move(m_queue.front());
    m_queue.pop_front();
    return true;
}

MediaStreamHub::MediaStreamHub() {
    m_reaperThread = std::jthread([this](std::stop_token st) { reaperLoop(std::move(st)); });
}

AudioSubscriber::AudioSubscriber(std::string streamId,
                                 int maxBufferedMs,
                                 size_t queueCapacity)
    : m_streamId(std::move(streamId))
    , m_maxBufferedMs(std::max(20, maxBufferedMs))
    , m_capacity(std::max<size_t>(1, queueCapacity)) {}

namespace {
int64_t audioFrameDurationMs(const AudioFrame& f) {
    if (f.sampleRate <= 0 || f.channels <= 0 || f.pcm.empty()) return 0;
    const int64_t samples = static_cast<int64_t>(f.pcm.size() / static_cast<size_t>(f.channels));
    return std::max<int64_t>(1, samples * 1000 / f.sampleRate);
}
} // namespace

bool AudioSubscriber::pop(std::shared_ptr<const AudioFrame>& out, int timeoutMs) {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (!m_cv.wait_for(lock, std::chrono::milliseconds(std::max(0, timeoutMs)),
                       [&] { return m_closed || !m_queue.empty(); })) {
        return false;
    }
    if (m_queue.empty()) return false;
    out = std::move(m_queue.front());
    m_queue.pop_front();
    m_bufferedMs = std::max<int64_t>(0, m_bufferedMs - audioFrameDurationMs(*out));
    return true;
}

void AudioSubscriber::push(std::shared_ptr<const AudioFrame> frame) {
    if (!frame || frame->pcm.empty()) return;
    {
        std::scoped_lock lock(m_mutex);
        if (m_closed) return;
        const int64_t dur = audioFrameDurationMs(*frame);
        while (!m_queue.empty() &&
               (m_queue.size() >= m_capacity || m_bufferedMs + dur > m_maxBufferedMs)) {
            m_bufferedMs = std::max<int64_t>(0, m_bufferedMs - audioFrameDurationMs(*m_queue.front()));
            m_queue.pop_front();
            m_dropped.fetch_add(1, std::memory_order_relaxed);
            m_gapPending = true;
        }
        if (m_gapPending && !frame->discontinuity) {
            auto copy = std::make_shared<AudioFrame>(*frame);
            copy->discontinuity = true;
            frame = std::move(copy);
            m_gapPending = false;
        } else if (m_gapPending) {
            m_gapPending = false;
        }
        m_queue.push_back(std::move(frame));
        m_bufferedMs += dur;
    }
    m_cv.notify_all();
}

void AudioSubscriber::close() {
    {
        std::scoped_lock lock(m_mutex);
        m_closed = true;
    }
    m_cv.notify_all();
}

MediaStreamHub::~MediaStreamHub() {
    shutdown();
}

void MediaStreamHub::shutdown() {
    {
        std::lock_guard<std::mutex> lock(m_reaperMutex);
        if (!m_alive.exchange(false, std::memory_order_acq_rel)) return;
    }
    if (m_reaperThread.joinable()) {
        m_reaperThread.request_stop();
        m_reaperCv.notify_all();
        m_reaperThread.join();
    }

    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    std::vector<std::shared_ptr<Session>> sessions;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [_, s] : m_sessions) {
            for (auto& sub : s->videoSubscribers) sub->close();
            s->videoSubscribers.clear();
            for (auto& sub : s->audioSubscribers) sub->close();
            s->audioSubscribers.clear();
            sessions.push_back(s);
        }
        m_sessions.clear();
    }
    for (auto& s : sessions) stopSessionIngestNoLock(s);
}

void MediaStreamHub::setStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_onStatus = std::move(cb);
}

std::shared_ptr<IStreamIn> MediaStreamHub::createIngest(const StreamConfig& cfg) {
    if (cfg.protocol == "framedag") {
        // framedag streams are registered through PlatformAgent media sessions
        // via startStreamWithIngest(); never fall back to a local ingest.
        return nullptr;
    }
    if (cfg.protocol == "whep" || cfg.ingestMode == "webrtc") {
        return std::make_shared<WhepStreamIn>(cfg);
    }
    if (cfg.protocol == "gb28181") {
        return std::make_shared<Gb28181StreamIn>(cfg);
    }
    return std::make_shared<LiveStreamIn>(cfg);
}

void MediaStreamHub::wireIngestCallbacks(const std::shared_ptr<Session>& s,
                                    const std::shared_ptr<IStreamIn>& ing) {
    std::weak_ptr<Session> weakSession = s;
    std::weak_ptr<IStreamIn> weakIngest = ing;
    ing->setVideoFrameCallback(
        [this, weakSession, weakIngest](std::shared_ptr<const framedag_core::ImageBuffer> img,
                                        uint64_t seq) {
            const auto session = weakSession.lock();
            const auto source = weakIngest.lock();
            if (!session || !source) return;
            onVideoFrame(session, source, std::move(img), seq);
        });
    ing->setAudioFrameCallback(
        [this, weakSession, weakIngest](std::shared_ptr<const AudioFrame> audio, uint64_t seq) {
            const auto session = weakSession.lock();
            const auto source = weakIngest.lock();
            if (!session || !source) return;
            onAudioFrame(session, source, std::move(audio), seq);
        });
    ing->setStateCallback([this, weakSession, weakIngest](const StreamStatusUpdate& upd) {
        const auto session = weakSession.lock();
        const auto source = weakIngest.lock();
        if (!session || !source) return;
        StatusCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (session->ingest != source) return; // stale callback from stopped ingest
            session->status = upd.status;
            if (upd.fps > 0) session->fps = upd.fps;
            if (upd.bitrateKbps > 0) session->bitrateKbps = upd.bitrateKbps;
            if (upd.width > 0) session->width = upd.width;
            if (upd.height > 0) session->height = upd.height;
            if (!upd.codec.empty()) session->codec = upd.codec;
            cb = m_onStatus;
        }
        if (cb) cb(upd);
    });
}

bool MediaStreamHub::startSession(const std::shared_ptr<Session>& s,
                             const StreamConfig& cfg,
                             std::string& errorOut) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (s->running) return true;
        s->cfg = cfg;
    }
    auto ing = createIngest(cfg);
    if (!ing) {
        errorOut = "Failed to create stream ingest";
        return false;
    }
    wireIngestCallbacks(s, ing);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (s->running) return true;
        s->ingest = ing;
        s->running = true;
        s->status = "connecting";
    }
    // Intentionally call start() without holding m_mutex: start() may
    // synchronously invoke state callbacks which need m_mutex.
    if (!ing->start()) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (s->ingest == ing) s->ingest.reset();
            s->running = false;
            s->status = "error";
        }
        if (errorOut.empty()) errorOut = "Failed to start stream ingest";
        return false;
    }
    return true;
}

void MediaStreamHub::stopSessionIngestNoLock(const std::shared_ptr<Session>& s) {
    std::shared_ptr<IStreamIn> ing;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ing = std::move(s->ingest);
        s->ingest.reset();
        if (!s->running && !ing) return;
        s->running = false;
        s->status = "idle";
    }
    if (ing) ing->stop();
}

void MediaStreamHub::stopSessionIngest(const std::shared_ptr<Session>& s) {
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    stopSessionIngestNoLock(s);
}

bool MediaStreamHub::startStream(const StreamConfig& cfg, std::string& errorOut) {
    if (cfg.streamId.empty()) {
        errorOut = "stream_id is required";
        return false;
    }
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    std::shared_ptr<Session> s;
    bool restart = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(cfg.streamId);
        if (it == m_sessions.end()) {
            s = std::make_shared<Session>();
            s->cfg = cfg;
            m_sessions[cfg.streamId] = s;
        } else {
            s = it->second;
            if (s->running && streamConfigEquals(s->cfg, cfg)) {
                errorOut.clear();
                return true;
            }
            restart = s->running;
            if (!restart) s->cfg = cfg;
        }
    }
    if (restart) {
        stopSessionIngestNoLock(s);
        std::lock_guard<std::mutex> lock(m_mutex);
        s->videoPreRoll.clear();
        s->latestVideo = {};
        s->decodedVideoFrames.store(0, std::memory_order_release);
        s->width = 0;
        s->height = 0;
        s->fps = 0.0;
        s->bitrateKbps = 0;
        s->codec.clear();
    }
    errorOut.clear();
    return startSession(s, cfg, errorOut);
}

bool MediaStreamHub::startStreamWithIngest(const StreamConfig& cfg,
                                       std::shared_ptr<IStreamIn> ingest,
                                       std::string& errorOut) {
    if (cfg.streamId.empty() || !ingest) {
        errorOut = "stream_id and ingest are required";
        return false;
    }
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    std::shared_ptr<Session> s;
    bool restart = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(cfg.streamId);
        if (it == m_sessions.end()) {
            s = std::make_shared<Session>();
            s->cfg = cfg;
            m_sessions[cfg.streamId] = s;
        } else {
            s = it->second;
            restart = s->running;
            s->cfg = cfg;
        }
    }
    if (restart) stopSessionIngestNoLock(s);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s->cfg = cfg;
        s->ingest = ingest;
        s->running = true;
        s->status = "connecting";
        s->videoPreRoll.clear();
        s->audioPreRoll.clear();
        s->latestVideo = {};
        s->latestAudio.reset();
        s->decodedVideoFrames.store(0, std::memory_order_release);
        s->decodedAudioFrames.store(0, std::memory_order_release);
        s->width = 0;
        s->height = 0;
        s->fps = 0.0;
        s->bitrateKbps = 0;
        s->codec.clear();
    }
    wireIngestCallbacks(s, ingest);
    if (!ingest->start()) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (s->ingest == ingest) s->ingest.reset();
            s->running = false;
            s->status = "error";
        }
        errorOut = "Failed to start external stream ingest";
        return false;
    }
    return true;
}

bool MediaStreamHub::openGb28181Receiver(const std::string& streamId,
                                    const std::string& bindIp,
                                    uint16_t preferredPort,
                                    uint32_t ssrc,
                                    bool useTcp,
                                    std::string& listenIpOut,
                                    uint16_t& listenPortOut,
                                    std::string& errorOut) {
    StreamConfig cfg;
    cfg.streamId = streamId;
    cfg.protocol = "gb28181";
    cfg.ingestMode = "push";
    cfg.lifecycleMode = "always_on";
    cfg.extra = {
        {"bind_ip", bindIp.empty() ? "0.0.0.0" : bindIp},
        {"listen_port", static_cast<int>(preferredPort)},
        {"ssrc", ssrc},
        {"use_tcp", useTcp},
    };

    auto gb = std::make_shared<Gb28181StreamIn>(cfg);
    if (!gb->prepareSocket(errorOut)) {
        return false;
    }
    listenIpOut = (bindIp.empty() || bindIp == "0.0.0.0") ? "127.0.0.1" : bindIp;
    listenPortOut = gb->boundPort();
    cfg.extra["listen_port"] = static_cast<int>(listenPortOut);

    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    std::shared_ptr<Session> oldSession;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (auto it = m_sessions.find(streamId); it != m_sessions.end()) {
            oldSession = it->second;
        }
    }
    if (oldSession) stopSessionIngestNoLock(oldSession);

    std::shared_ptr<Session> s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s = oldSession ? oldSession : std::make_shared<Session>();
        s->cfg = cfg;
        s->ingest = gb;
        s->running = true;
        s->status = "connecting";
        s->videoPreRoll.clear();
        s->latestVideo = {};
        s->decodedVideoFrames.store(0, std::memory_order_release);
        s->width = 0;
        s->height = 0;
        s->fps = 0.0;
        s->bitrateKbps = 0;
        s->codec.clear();
        m_sessions[streamId] = s;
    }
    wireIngestCallbacks(s, gb);
    // Keep a local shared_ptr so the ingest remains alive while start() runs,
    // even if another thread later stops/replaces the session.
    if (!gb->start()) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (s->ingest == gb) s->ingest.reset();
            s->running = false;
            s->status = "error";
        }
        errorOut = "Failed to start GB28181 media receiver";
        return false;
    }
    return true;
}

void MediaStreamHub::stopStream(const std::string& streamId) {
    std::shared_ptr<Session> s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(streamId);
        if (it == m_sessions.end()) return;
        s = it->second;
    }
    stopSessionIngest(s);
    StatusCallback cb;
    StreamStatusUpdate upd;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s->status = "stopped";
        cb = m_onStatus;
        upd.streamId = streamId;
        upd.status = "stopped";
        upd.width = s->width;
        upd.height = s->height;
        upd.codec = s->codec;
        upd.timestampMs = nowMs();
    }
    if (cb) cb(upd);
}

bool MediaStreamHub::hasStream(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.count(streamId) > 0;
}

bool MediaStreamHub::isStreamRunning(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it != m_sessions.end() && it->second->running;
}

std::shared_ptr<VideoSubscriber> MediaStreamHub::subscribeVideo(
    const std::string& streamId,
    const VideoSubscriberOptions& opts,
    const StreamConfig* autoStartCfg) {
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    std::shared_ptr<Session> s;
    std::shared_ptr<VideoSubscriber> sub;
    StreamConfig cfgForStart;
    bool needStart = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(streamId);
        if (it == m_sessions.end()) {
            if (!autoStartCfg) return nullptr;
            s = std::make_shared<Session>();
            s->cfg = *autoStartCfg;
            s->cfg.streamId = streamId;
            m_sessions[streamId] = s;
            it = m_sessions.find(streamId);
        } else {
            s = it->second;
        }
        sub = std::make_shared<VideoSubscriber>(streamId, opts);
        s->videoSubscribers.push_back(sub);
        needStart = !s->running &&
                    (s->cfg.protocol != "framedag" || autoStartCfg != nullptr);
        if (needStart) cfgForStart = s->cfg;
    }
    if (needStart) {
        std::string startErr;
        // startSession releases m_mutex before invoking ingest start/callbacks.
        startSession(s, cfgForStart, startErr);
    }
    return sub;
}

void MediaStreamHub::unsubscribeVideo(const std::shared_ptr<VideoSubscriber>& sub) {
    if (!sub) return;
    sub->close();
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(sub->streamId());
    if (it == m_sessions.end()) return;
    auto& vec = it->second->videoSubscribers;
    vec.erase(std::remove(vec.begin(), vec.end(), sub), vec.end());
    if (vec.empty() && it->second->audioSubscribers.empty()) {
        it->second->lastSubscriberLeft = std::chrono::steady_clock::now();
    }
}

std::shared_ptr<AudioSubscriber> MediaStreamHub::subscribeAudio(
    const std::string& streamId,
    int maxBufferedMs,
    size_t queueCapacity,
    const StreamConfig* autoStartCfg) {
    std::lock_guard<std::mutex> lifecycle(m_lifecycleMutex);
    std::shared_ptr<Session> s;
    std::shared_ptr<AudioSubscriber> sub;
    StreamConfig cfgForStart;
    bool needStart = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(streamId);
        if (it == m_sessions.end()) {
            if (!autoStartCfg) return nullptr;
            s = std::make_shared<Session>();
            s->cfg = *autoStartCfg;
            s->cfg.streamId = streamId;
            m_sessions[streamId] = s;
            it = m_sessions.find(streamId);
        } else {
            s = it->second;
        }
        sub = std::make_shared<AudioSubscriber>(streamId, maxBufferedMs, queueCapacity);
        s->audioSubscribers.push_back(sub);
        needStart = !s->running &&
                    (s->cfg.protocol != "framedag" || autoStartCfg != nullptr);
        if (needStart) cfgForStart = s->cfg;
    }
    if (needStart) {
        std::string startErr;
        startSession(s, cfgForStart, startErr);
    }
    return sub;
}

void MediaStreamHub::unsubscribeAudio(const std::shared_ptr<AudioSubscriber>& sub) {
    if (!sub) return;
    sub->close();
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(sub->streamId());
    if (it == m_sessions.end()) return;
    auto& vec = it->second->audioSubscribers;
    vec.erase(std::remove(vec.begin(), vec.end(), sub), vec.end());
    if (vec.empty() && it->second->videoSubscribers.empty()) {
        it->second->lastSubscriberLeft = std::chrono::steady_clock::now();
    }
}

void MediaStreamHub::onVideoFrame(const std::shared_ptr<Session>& s,
                        const std::shared_ptr<IStreamIn>& source,
                        std::shared_ptr<const framedag_core::ImageBuffer> img,
                        uint64_t seq) {
    if (!img || img->empty()) return;
    VideoFrame hf{std::move(img), seq, nowMs()};

    std::vector<std::shared_ptr<VideoSubscriber>> videoSubs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (s->ingest != source) return; // stale frame from a replaced/stopped ingest
        s->decodedVideoFrames.fetch_add(1, std::memory_order_relaxed);
        s->latestVideo = hf;
        s->width = hf.image->width();
        s->height = hf.image->height();

        // Pre-roll ring buffer (sampled at <= 5 FPS to bound memory)
        if (s->cfg.preRollSec > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (s->lastPreRoll.time_since_epoch().count() == 0 ||
                now - s->lastPreRoll >= 200ms) {
                s->lastPreRoll = now;
                const size_t maxKeep =
                    static_cast<size_t>(std::max(1, s->cfg.preRollSec) * 5);
                s->videoPreRoll.push_back(hf);
                while (s->videoPreRoll.size() > maxKeep) s->videoPreRoll.pop_front();
            }
        }
        videoSubs = s->videoSubscribers;
    }

    for (auto& sub : videoSubs) {
        sub->push(hf);
    }
}

void MediaStreamHub::onAudioFrame(const std::shared_ptr<Session>& s,
                        const std::shared_ptr<IStreamIn>& source,
                        std::shared_ptr<const AudioFrame> audio,
                        uint64_t seq) {
    if (!audio || audio->pcm.empty()) return;
    std::vector<std::shared_ptr<AudioSubscriber>> audioSubs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (s->ingest != source) return;
        s->decodedAudioFrames.fetch_add(1, std::memory_order_relaxed);
        s->latestAudio = audio;
        if (s->cfg.preRollSec > 0) {
            s->audioPreRoll.push_back(*audio);
            const size_t maxKeep =
                static_cast<size_t>(std::max(1, s->cfg.preRollSec) * 50 + 2);
            while (s->audioPreRoll.size() > maxKeep) s->audioPreRoll.pop_front();
        }
        audioSubs = s->audioSubscribers;
    }
    (void)seq;
    for (auto& sub : audioSubs) sub->push(audio);
}

std::vector<VideoFrame> MediaStreamHub::copyPreRollVideo(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    if (it == m_sessions.end()) return {};
    return {it->second->videoPreRoll.begin(), it->second->videoPreRoll.end()};
}

std::vector<AudioFrame> MediaStreamHub::copyPreRollAudio(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    if (it == m_sessions.end()) return {};
    return {it->second->audioPreRoll.begin(), it->second->audioPreRoll.end()};
}

PreRollMedia MediaStreamHub::copyPreRollMedia(const std::string& streamId,
                                         int64_t fromMs,
                                         int64_t toMs) const {
    PreRollMedia out;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    if (it == m_sessions.end()) return out;
    const auto inRange = [&](int64_t tsMs) {
        return (fromMs <= 0 || tsMs >= fromMs) && (toMs <= 0 || tsMs <= toMs);
    };
    for (const auto& f : it->second->videoPreRoll) {
        if (inRange(f.timestampMs)) out.video.push_back(f);
    }
    for (const auto& a : it->second->audioPreRoll) {
        const int64_t tsMs = a.timestampNs / 1000000LL;
        if (inRange(tsMs)) out.audio.push_back(a);
    }
    return out;
}

StreamSnapshot MediaStreamHub::latestSnapshot(const std::string& streamId) const {
    VideoFrame hf;
    StreamSnapshot snap;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(streamId);
        if (it == m_sessions.end()) return snap;
        const auto& s = it->second;
        hf = s->latestVideo;
        snap.fps = s->fps;
        snap.width = s->width;
        snap.height = s->height;
        snap.status = s->status;
        snap.codec = s->codec;
        snap.hasAudio = s->latestAudio != nullptr;
        if (s->latestAudio) {
            snap.audioSampleRate = s->latestAudio->sampleRate;
            snap.audioChannels = s->latestAudio->channels;
        }
    }
    if (hf.image && !hf.image->empty()) {
        snap.frameId = hf.frameId;
        snap.timestampMs = hf.timestampMs;
        snap.width = hf.image->width();
        snap.height = hf.image->height();
        snap.jpeg = hf.image->encodeJpeg(78);
    }
    return snap;
}

uint64_t MediaStreamHub::decodedVideoFrames(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it == m_sessions.end() ? 0 : it->second->decodedVideoFrames.load(std::memory_order_relaxed);
}

uint64_t MediaStreamHub::decodedAudioFrames(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it == m_sessions.end() ? 0
                                  : it->second->decodedAudioFrames.load(std::memory_order_relaxed);
}

size_t MediaStreamHub::videoSubscriberCount(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it == m_sessions.end() ? 0 : it->second->videoSubscribers.size();
}

size_t MediaStreamHub::audioSubscriberCount(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it == m_sessions.end() ? 0 : it->second->audioSubscribers.size();
}

void MediaStreamHub::reaperLoop(std::stop_token st) {
    std::unique_lock<std::mutex> waitLock(m_reaperMutex);
    while (m_alive.load(std::memory_order_acquire) && !st.stop_requested()) {
        m_reaperCv.wait_for(waitLock, 500ms, [&] {
            return !m_alive.load(std::memory_order_acquire) || st.stop_requested();
        });
        if (!m_alive.load(std::memory_order_acquire) || st.stop_requested()) break;
        waitLock.unlock();

        std::vector<std::shared_ptr<Session>> toStop;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& [_, s] : m_sessions) {
                if (s->running && s->cfg.lifecycleMode == "on_demand" &&
                    s->videoSubscribers.empty() && s->audioSubscribers.empty()) {
                    const auto timeout =
                        std::chrono::seconds(std::max(1, s->cfg.idleTimeoutSec));
                    if (now - s->lastSubscriberLeft >= timeout) {
                        toStop.push_back(s);
                    }
                }
            }
        }
        for (auto& s : toStop) {
            stopSessionIngest(s);
            StatusCallback cb;
            StreamStatusUpdate upd;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                cb = m_onStatus;
                upd.streamId = s->cfg.streamId;
                upd.status = "idle";
                upd.width = s->width;
                upd.height = s->height;
                upd.codec = s->codec;
                upd.timestampMs = nowMs();
            }
            if (cb) cb(upd);
        }
        waitLock.lock();
    }
}

bool MediaStreamHub::probeStream(const StreamConfig& cfg,
                            int timeoutMs,
                            StreamProbeInfo& outInfo,
                            std::string& errorOut) {
    if (cfg.protocol == "whep" || cfg.ingestMode == "webrtc") {
        return WhepStreamIn::probe(cfg, timeoutMs, outInfo, errorOut);
    }
    return LiveStreamIn::probe(cfg, timeoutMs, outInfo, errorOut);
}

} // namespace framedag_engine
