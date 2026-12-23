// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "StreamHub.h"

#include <algorithm>

#include "Gb28181StreamIn.h"
#include "LiveStreamIn.h"
#include "WhepStreamIn.h"

namespace framedag_engine {

namespace {
int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace

StreamSubscriber::StreamSubscriber(std::string streamId, StreamSubscriberOptions opts)
    : m_streamId(std::move(streamId))
    , m_targetFps(std::max(1, opts.targetFps))
    , m_capacity(std::max<size_t>(1, opts.queueCapacity))
    , m_dropOldest(opts.dropOldest) {}

void StreamSubscriber::setTargetFps(int fps) {
    m_targetFps.store(std::max(1, fps), std::memory_order_release);
}

void StreamSubscriber::close() {
    m_closed.store(true, std::memory_order_release);
    m_cv.notify_all();
}

void StreamSubscriber::push(const HubFrame& frame) {
    if (m_closed.load(std::memory_order_acquire)) return;
    const auto now = std::chrono::steady_clock::now();
    const int fps = m_targetFps.load(std::memory_order_acquire);
    const auto minGap = std::chrono::milliseconds(std::max(1, 1000 / std::max(1, fps)));

    std::lock_guard<std::mutex> lock(m_mutex);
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

bool StreamSubscriber::pop(HubFrame& out, int timeoutMs) {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return m_closed.load(std::memory_order_acquire) || !m_queue.empty();
    });
    if (m_queue.empty()) return false;
    out = std::move(m_queue.front());
    m_queue.pop_front();
    return true;
}

StreamHub::StreamHub() {
    m_reaperThread = std::thread([this] { reaperLoop(); });
}

StreamHub::~StreamHub() {
    shutdown();
}

void StreamHub::shutdown() {
    if (!m_alive.exchange(false, std::memory_order_acq_rel)) return;
    if (m_reaperThread.joinable()) m_reaperThread.join();

    std::vector<std::shared_ptr<Session>> sessions;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& [_, s] : m_sessions) {
            for (auto& sub : s->subscribers) sub->close();
            s->subscribers.clear();
            sessions.push_back(s);
        }
        m_sessions.clear();
    }
    for (auto& s : sessions) stopSessionIngest(s);
}

void StreamHub::setStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_onStatus = std::move(cb);
}

std::unique_ptr<IStreamIn> StreamHub::createIngest(const StreamConfig& cfg) {
    if (cfg.protocol == "whep" || cfg.ingestMode == "webrtc") {
        return std::make_unique<WhepStreamIn>(cfg);
    }
    if (cfg.protocol == "gb28181") {
        return std::make_unique<Gb28181StreamIn>(cfg);
    }
    return std::make_unique<LiveStreamIn>(cfg);
}

void StreamHub::startSessionLocked(const std::shared_ptr<Session>& s) {
    if (s->running) return;
    s->ingest = createIngest(s->cfg);
    s->ingest->setFrameCallback(
        [this, s](std::shared_ptr<const framedag_core::ImageBuffer> img, uint64_t seq) {
            onFrame(s, std::move(img), seq);
        });
    s->ingest->setStateCallback([this, s](const StreamStatusUpdate& upd) {
        StatusCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            s->status = upd.status;
            if (upd.fps > 0) s->fps = upd.fps;
            if (upd.bitrateKbps > 0) s->bitrateKbps = upd.bitrateKbps;
            if (upd.width > 0) s->width = upd.width;
            if (upd.height > 0) s->height = upd.height;
            if (!upd.codec.empty()) s->codec = upd.codec;
            cb = m_onStatus;
        }
        if (cb) cb(upd);
    });
    s->running = true;
    s->status = "connecting";
    s->ingest->start();
}

void StreamHub::stopSessionIngest(const std::shared_ptr<Session>& s) {
    std::unique_ptr<IStreamIn> ing;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!s->running) return;
        s->running = false;
        s->status = "idle";
        ing = std::move(s->ingest);
    }
    if (ing) ing->stop();
}

bool StreamHub::startStream(const StreamConfig& cfg, std::string& /*errorOut*/) {
    std::shared_ptr<Session> toRestart;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(cfg.streamId);
        if (it == m_sessions.end()) {
            auto s = std::make_shared<Session>();
            s->cfg = cfg;
            m_sessions[cfg.streamId] = s;
            startSessionLocked(s);
            return true;
        }
        auto s = it->second;
        s->cfg = cfg;
        if (!s->running) {
            startSessionLocked(s);
        }
    }
    return true;
}

bool StreamHub::openGb28181Receiver(const std::string& streamId,
                                    const std::string& bindIp,
                                    uint16_t preferredPort,
                                    uint32_t ssrc,
                                    bool useTcp,
                                    std::string& listenIpOut,
                                    uint16_t& listenPortOut,
                                    std::string& errorOut) {
    std::shared_ptr<Session> oldSession;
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

    auto gb = std::make_unique<Gb28181StreamIn>(cfg);
    if (!gb->prepareSocket(errorOut)) {
        return false;
    }
    listenIpOut = (bindIp.empty() || bindIp == "0.0.0.0") ? "127.0.0.1" : bindIp;
    listenPortOut = gb->boundPort();
    cfg.extra["listen_port"] = static_cast<int>(listenPortOut);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (auto it = m_sessions.find(streamId); it != m_sessions.end()) {
            oldSession = it->second;
        }
    }
    if (oldSession && oldSession->running) {
        stopSessionIngest(oldSession);
    }

    Gb28181StreamIn* gbRaw = nullptr;
    std::shared_ptr<Session> s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s = oldSession ? oldSession : std::make_shared<Session>();
        s->cfg = cfg;
        gbRaw = gb.get();
        s->ingest = std::move(gb);
        s->ingest->setFrameCallback(
            [this, s](std::shared_ptr<const framedag_core::ImageBuffer> img, uint64_t seq) {
                onFrame(s, std::move(img), seq);
            });
        s->ingest->setStateCallback([this, s](const StreamStatusUpdate& upd) {
            StatusCallback cb;
            {
                std::lock_guard<std::mutex> l(m_mutex);
                s->status = upd.status;
                if (upd.fps > 0) s->fps = upd.fps;
                if (upd.width > 0) s->width = upd.width;
                if (upd.height > 0) s->height = upd.height;
                if (!upd.codec.empty()) s->codec = upd.codec;
                cb = m_onStatus;
            }
            if (cb) cb(upd);
        });
        s->running = true;
        s->status = "connecting";
        m_sessions[streamId] = s;
    }
    if (!gbRaw->start()) {
        std::lock_guard<std::mutex> lock(m_mutex);
        s->running = false;
        s->status = "error";
        errorOut = "Failed to start GB28181 media receiver";
        return false;
    }
    return true;
}

void StreamHub::stopStream(const std::string& streamId) {
    std::shared_ptr<Session> s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(streamId);
        if (it == m_sessions.end()) return;
        s = it->second;
    }
    stopSessionIngest(s);
    StatusCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s->status = "stopped";
        cb = m_onStatus;
    }
    if (cb) {
        cb(StreamStatusUpdate{streamId, "stopped", 0, 0, s->width, s->height, s->codec, "", nowMs()});
    }
}

bool StreamHub::hasStream(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_sessions.count(streamId) > 0;
}

bool StreamHub::isStreamRunning(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it != m_sessions.end() && it->second->running;
}

std::shared_ptr<StreamSubscriber> StreamHub::subscribe(const std::string& streamId,
                                                       const StreamSubscriberOptions& opts,
                                                       const StreamConfig* autoStartCfg) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    if (it == m_sessions.end()) {
        if (!autoStartCfg) return nullptr;
        auto s = std::make_shared<Session>();
        s->cfg = *autoStartCfg;
        m_sessions[streamId] = s;
        it = m_sessions.find(streamId);
    }
    auto s = it->second;
    auto sub = std::make_shared<StreamSubscriber>(streamId, opts);
    s->subscribers.push_back(sub);
    if (!s->running) {
        startSessionLocked(s);
    }
    return sub;
}

void StreamHub::unsubscribe(const std::shared_ptr<StreamSubscriber>& sub) {
    if (!sub) return;
    sub->close();
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(sub->streamId());
    if (it == m_sessions.end()) return;
    auto& vec = it->second->subscribers;
    vec.erase(std::remove(vec.begin(), vec.end(), sub), vec.end());
    if (vec.empty()) {
        it->second->lastSubscriberLeft = std::chrono::steady_clock::now();
    }
}

void StreamHub::onFrame(const std::shared_ptr<Session>& s,
                        std::shared_ptr<const framedag_core::ImageBuffer> img,
                        uint64_t seq) {
    if (!img || img->empty()) return;
    HubFrame hf{std::move(img), seq, nowMs()};
    s->decodedFrames.fetch_add(1, std::memory_order_relaxed);

    std::vector<std::shared_ptr<StreamSubscriber>> subs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s->latest = hf;
        s->width = hf.image->width();
        s->height = hf.image->height();

        // Pre-roll ring buffer (sampled at <= 5 FPS to bound memory)
        if (s->cfg.preRollSec > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (s->lastPreRoll.time_since_epoch().count() == 0 ||
                now - s->lastPreRoll >= std::chrono::milliseconds(200)) {
                s->lastPreRoll = now;
                const size_t maxKeep = static_cast<size_t>(std::max(1, s->cfg.preRollSec) * 5);
                s->preRoll.push_back(hf);
                while (s->preRoll.size() > maxKeep) s->preRoll.pop_front();
            }
        }
        subs = s->subscribers;
    }

    for (auto& sub : subs) {
        sub->push(hf);
    }
}

std::vector<HubFrame> StreamHub::copyPreRollFrames(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    if (it == m_sessions.end()) return {};
    return std::vector<HubFrame>(it->second->preRoll.begin(), it->second->preRoll.end());
}

StreamSnapshot StreamHub::latestSnapshot(const std::string& streamId) const {
    HubFrame hf;
    StreamSnapshot snap;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(streamId);
        if (it == m_sessions.end()) return snap;
        const auto& s = it->second;
        hf = s->latest;
        snap.fps = s->fps;
        snap.width = s->width;
        snap.height = s->height;
        snap.status = s->status;
        snap.codec = s->codec;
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

uint64_t StreamHub::decodedFrames(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it == m_sessions.end() ? 0 : it->second->decodedFrames.load(std::memory_order_relaxed);
}

size_t StreamHub::subscriberCount(const std::string& streamId) const {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(streamId);
    return it == m_sessions.end() ? 0 : it->second->subscribers.size();
}

void StreamHub::reaperLoop() {
    while (m_alive.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        std::vector<std::shared_ptr<Session>> toStop;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& [_, s] : m_sessions) {
                if (s->running && s->cfg.lifecycleMode == "on_demand" &&
                    s->subscribers.empty()) {
                    const int timeoutSec = std::max(1, s->cfg.idleTimeoutSec);
                    if (now - s->lastSubscriberLeft >= std::chrono::seconds(timeoutSec)) {
                        toStop.push_back(s);
                    }
                }
            }
        }
        for (auto& s : toStop) {
            stopSessionIngest(s);
            StatusCallback cb;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                cb = m_onStatus;
            }
            if (cb) {
                cb(StreamStatusUpdate{s->cfg.streamId, "idle", 0, 0, s->width, s->height,
                                      s->codec, "", nowMs()});
            }
        }
    }
}

bool StreamHub::probeStream(const StreamConfig& cfg,
                            int timeoutMs,
                            StreamProbeInfo& outInfo,
                            std::string& errorOut) {
    if (cfg.protocol == "whep" || cfg.ingestMode == "webrtc") {
        return WhepStreamIn::probe(cfg, timeoutMs, outInfo, errorOut);
    }
    return LiveStreamIn::probe(cfg, timeoutMs, outInfo, errorOut);
}

} // namespace framedag_engine
