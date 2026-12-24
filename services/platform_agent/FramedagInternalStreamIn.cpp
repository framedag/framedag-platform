// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "FramedagInternalStreamIn.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <thread>
#include <utility>

#include <opencv2/core.hpp>

#include "AudioCodec.h"
#include "FFmpegFrameDecoder.h"
#include "I420Buffer.h"
#include "MediaFramePipeline.h"
#include "internal/InternalClient.h"

extern "C" {
#include <libswscale/swscale.h>
}

#include "ImageBuffer.h"

namespace framedag_engine {

using framedag_base::Frame;
using framedag_base::FrameDestination;
using framedag_base::I420Buffer;
using framedag_base::RawVideoFrame;

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

class NullListener final : public framedag_base::InternalClient::Listener {
public:
    void onConnected() override {}
    void onDisconnected() override {}
};

} // namespace

struct FramedagInternalStreamIn::Impl {
    struct QueuedFrame {
        framedag_base::FrameFormat format = framedag_base::FRAME_FORMAT_UNKNOWN;
        std::vector<uint8_t> payload;
        std::shared_ptr<I420Buffer> i420;
        uint32_t timestamp = 0;
        uint16_t width = 0;
        uint16_t height = 0;
        bool keyFrame = false;
        uint32_t sampleRate = 0;
        uint8_t channels = 0;
        bool discontinuity = false;
        int64_t arrivalNs = 0;
    };

    class VideoSink final : public FrameDestination {
    public:
        explicit VideoSink(Impl* owner) : m_owner(owner) {}
        void onFrame(const Frame& frame) override { m_owner->handleEncodedVideo(frame); }
        void requestKeyFrame() {
            deliverFeedbackMsg(
                framedag_base::FeedbackMsg(framedag_base::VIDEO_FEEDBACK,
                                           framedag_base::REQUEST_KEY_FRAME));
        }
    private:
        Impl* m_owner;
    };

    class DecodedVideoSink final : public FrameDestination {
    public:
        explicit DecodedVideoSink(Impl* owner) : m_owner(owner) {}
        void onFrame(const Frame& frame) override { m_owner->handleDecodedVideo(frame); }
    private:
        Impl* m_owner;
    };

    class AudioSink final : public FrameDestination {
    public:
        explicit AudioSink(Impl* owner) : m_owner(owner) {}
        void onFrame(const Frame& frame) override { m_owner->handleEncodedAudio(frame); }
    private:
        Impl* m_owner;
    };

    explicit Impl(FramedagInternalStreamIn* owner) : m_owner(owner) {}

    bool start() {
        if (m_owner->m_enableVideo && m_owner->m_videoSource.ip.empty()) {
            m_owner->emitState("error", "missing video source endpoint");
            return false;
        }
        if (m_owner->m_enableAudio && m_owner->m_audioSource.ip.empty()) {
            m_owner->emitState("error", "missing audio source endpoint");
            return false;
        }
        if (!m_owner->m_enableVideo && !m_owner->m_enableAudio) {
            m_owner->emitState("error", "no media track selected");
            return false;
        }
        m_owner->emitState("connecting");
        {
            std::scoped_lock lock(m_qMutex);
            m_stop = false;
            m_videoQ.clear();
            m_audioQ.clear();
            m_droppedVideo = 0;
            m_droppedAudioFrames = 0;
            m_audioGap = false;
        }
        m_videoThread = std::thread([this] { videoLoop(); });
        m_audioThread = std::thread([this] { audioLoop(); });
        try {
            const bool sameSource = m_owner->m_enableVideo && m_owner->m_enableAudio &&
                                    m_owner->m_videoSource.id == m_owner->m_audioSource.id &&
                                    m_owner->m_videoSource.ip == m_owner->m_audioSource.ip &&
                                    m_owner->m_videoSource.port == m_owner->m_audioSource.port;
            auto makeClient = [&](const IngestSourceEndpoint& ep, const std::string& streamId) {
                return std::make_unique<framedag_base::InternalClient>(
                    streamId, "tcp", ep.ip, static_cast<unsigned int>(ep.port), &m_listener,
                    ep.useTls, ep.tlsCaFile);
            };
            if (sameSource) {
                m_sharedClient = makeClient(m_owner->m_videoSource, m_owner->m_videoSource.id);
                m_sharedClient->addVideoDestination(&m_videoSink);
                m_sharedClient->addAudioDestination(&m_audioSink);
            } else {
                if (m_owner->m_enableVideo) {
                    m_videoClient = makeClient(m_owner->m_videoSource, m_owner->m_videoSource.id);
                    m_videoClient->addVideoDestination(&m_videoSink);
                }
                if (m_owner->m_enableAudio) {
                    m_audioClient = makeClient(m_owner->m_audioSource, m_owner->m_audioSource.id);
                    m_audioClient->addAudioDestination(&m_audioSink);
                }
            }
            if (m_owner->m_enableVideo) m_videoSink.requestKeyFrame();
        } catch (const std::exception& e) {
            stop();
            m_owner->emitState("error", std::string("internal client init failed: ") + e.what());
            return false;
        }
        return true;
    }

    void stop() {
        {
            std::scoped_lock lock(m_qMutex);
            m_stop = true;
        }
        m_qCv.notify_all();
        if (m_sharedClient) {
            m_sharedClient->removeVideoDestination(&m_videoSink);
            m_sharedClient->removeAudioDestination(&m_audioSink);
            m_sharedClient.reset();
        }
        if (m_videoClient) {
            m_videoClient->removeVideoDestination(&m_videoSink);
            m_videoClient.reset();
        }
        if (m_audioClient) {
            m_audioClient->removeAudioDestination(&m_audioSink);
            m_audioClient.reset();
        }
        if (m_videoThread.joinable()) m_videoThread.join();
        if (m_audioThread.joinable()) m_audioThread.join();
        if (m_videoDecoder) {
            m_videoDecoder->removeVideoDestination(&m_decodedVideoSink);
            m_videoDecoder.reset();
        }
        m_videoDecoderFormat = framedag_base::FRAME_FORMAT_UNKNOWN;
        m_audioDecoder.reset();
        {
            std::scoped_lock lock(m_qMutex);
            m_videoQ.clear();
            m_audioQ.clear();
        }
    }

    void handleEncodedVideo(const Frame& frame) {
        if (!frame.payload || frame.length == 0) return;
        QueuedFrame q;
        q.format = frame.format;
        q.timestamp = frame.timeStamp;
        q.width = frame.additionalInfo.video.width;
        q.height = frame.additionalInfo.video.height;
        q.keyFrame = frame.additionalInfo.video.isKeyFrame;
        q.arrivalNs = nowNs();
        if (frame.format == framedag_base::FRAME_FORMAT_I420) {
            const auto* raw = reinterpret_cast<const RawVideoFrame*>(frame.payload);
            if (!raw || !raw->buffer) return;
            q.i420 = raw->buffer;
            q.width = static_cast<uint16_t>(raw->buffer->width());
            q.height = static_cast<uint16_t>(raw->buffer->height());
        } else if (framedag_base::isVideoFrame(frame)) {
            q.payload.assign(frame.payload, frame.payload + frame.length);
        } else {
            return;
        }
        {
            std::scoped_lock lock(m_qMutex);
            if (m_stop) return;
            if (m_videoQ.size() >= kMaxVideoQueue) {
                if (q.keyFrame) {
                    m_videoQ.pop_front();
                } else {
                    ++m_droppedVideo;
                    return;
                }
                ++m_droppedVideo;
            }
            m_videoQ.push_back(std::move(q));
        }
        m_qCv.notify_all();
    }

    void handleDecodedVideo(const Frame& frame) {
        if (!frame.payload) return;
        const auto* raw = reinterpret_cast<const RawVideoFrame*>(frame.payload);
        if (!raw || !raw->buffer) return;
        m_waitingKeyframe.store(false, std::memory_order_release);
        convertI420AndEmit(raw->buffer, frame.timeStamp);
    }

    void convertI420AndEmit(std::shared_ptr<I420Buffer> buf, uint32_t timestamp) {
        if (!buf) return;
        const int w = buf->width();
        const int h = buf->height();
        if (w <= 0 || h <= 0) return;
        auto out = framedag_core::ImageBuffer::allocateCpu(w, h, FRAMEDAG_PIX_BGR8);
        if (out.empty()) return;
        if (!m_sws || m_swsW != w || m_swsH != h) {
            if (m_sws) sws_freeContext(m_sws);
            m_sws = sws_getContext(w, h, AV_PIX_FMT_YUV420P, w, h, AV_PIX_FMT_BGR24,
                                   SWS_BILINEAR, nullptr, nullptr, nullptr);
            m_swsW = w;
            m_swsH = h;
        }
        if (!m_sws) return;
        const uint8_t* srcData[3] = {buf->DataY(), buf->DataU(), buf->DataV()};
        int srcStride[3] = {buf->StrideY(), buf->StrideU(), buf->StrideV()};
        uint8_t* dstData[1] = {out.data()};
        int dstStride[1] = {out.stride()};
        sws_scale(m_sws, srcData, srcStride, 0, h, dstData, dstStride);
        const int oldW = width.exchange(w, std::memory_order_relaxed);
        const int oldH = height.exchange(h, std::memory_order_relaxed);
        const bool dimensionsChanged = (oldW != w || oldH != h);
        m_owner->m_videoFrames.fetch_add(1, std::memory_order_relaxed);
        m_owner->m_lastVideoTimestamp.store(timestamp, std::memory_order_relaxed);
        auto shared = std::make_shared<framedag_core::ImageBuffer>(std::move(out));
        m_owner->emitVideo(std::move(shared));
        if (dimensionsChanged) {
            m_owner->emitState("online");
        }
    }

    void handleEncodedAudio(const Frame& frame) {
        if (!frame.payload || frame.length == 0) return;
        if (!framedag_base::isAudioFrame(frame)) return;
        QueuedFrame q;
        q.format = frame.format;
        q.timestamp = frame.timeStamp;
        q.sampleRate = frame.additionalInfo.audio.sampleRate
                           ? frame.additionalInfo.audio.sampleRate
                           : (frame.format == framedag_base::FRAME_FORMAT_OPUS ? 48000u : 8000u);
        q.channels = frame.additionalInfo.audio.channels
                         ? frame.additionalInfo.audio.channels
                         : static_cast<uint8_t>(frame.format == framedag_base::FRAME_FORMAT_OPUS ? 2 : 1);
        q.discontinuity = frame.format == framedag_base::FRAME_FORMAT_PCM_48000_2 &&
                          frame.additionalInfo.audio.nbSamples == 0 && false;
        q.payload.assign(frame.payload, frame.payload + frame.length);
        q.arrivalNs = nowNs();
        {
            std::scoped_lock lock(m_qMutex);
            if (m_stop) return;
            while (m_audioQ.size() >= kMaxAudioQueue) {
                m_audioQ.pop_front();
                ++m_droppedAudioFrames;
                m_audioGap = true;
            }
            if (m_audioGap) {
                q.discontinuity = true;
                m_audioGap = false;
            }
            m_audioQ.push_back(std::move(q));
        }
        m_qCv.notify_all();
    }

    void videoLoop() {
        int64_t lastKeyRequestMs = 0;
        while (true) {
            QueuedFrame q;
            {
                std::unique_lock lock(m_qMutex);
                m_qCv.wait(lock, [&] { return m_stop || !m_videoQ.empty(); });
                if (m_stop) return;
                q = std::move(m_videoQ.front());
                m_videoQ.pop_front();
            }
            if (q.format == framedag_base::FRAME_FORMAT_I420) {
                convertI420AndEmit(q.i420, q.timestamp);
                continue;
            }
            if (!m_videoDecoder || m_videoDecoderFormat != q.format) {
                if (m_videoDecoder) {
                    m_videoDecoder->removeVideoDestination(&m_decodedVideoSink);
                    m_videoDecoder.reset();
                }
                if (!framedag_base::FFmpegFrameDecoder::supportFormat(q.format)) {
                    m_owner->emitState("error",
                                       std::string("unsupported video format: ") +
                                           framedag_base::getFormatStr(q.format));
                    continue;
                }
                auto dec = std::make_unique<framedag_base::FFmpegFrameDecoder>();
                if (!dec->init(q.format)) {
                    m_owner->emitState("error",
                                       std::string("failed to init decoder: ") +
                                           framedag_base::getFormatStr(q.format));
                    continue;
                }
                dec->addVideoDestination(&m_decodedVideoSink);
                m_videoDecoder = std::move(dec);
                m_videoDecoderFormat = q.format;
                m_waitingKeyframe.store(true, std::memory_order_release);
                m_nonKeyAttempts = 0;
                m_videoSink.requestKeyFrame();
                lastKeyRequestMs = nowMs();
            }
            if (m_waitingKeyframe.load(std::memory_order_acquire)) {
                if (!q.keyFrame) {
                    // Give up waiting after a bounded number of packets to avoid
                    // stalling forever if an upstream source omits keyframe flags.
                    if (++m_nonKeyAttempts < 45) {
                        const int64_t now = nowMs();
                        if (now - lastKeyRequestMs > 500) {
                            m_videoSink.requestKeyFrame();
                            lastKeyRequestMs = now;
                        }
                        continue;
                    }
                }
            }
            framedag_base::Frame frame{};
            frame.format = q.format;
            frame.payload = q.payload.data();
            frame.length = static_cast<uint32_t>(q.payload.size());
            frame.timeStamp = q.timestamp;
            frame.additionalInfo.video.width = q.width;
            frame.additionalInfo.video.height = q.height;
            frame.additionalInfo.video.isKeyFrame = q.keyFrame;
            m_videoDecoder->onFrame(frame);
        }
    }

    void audioLoop() {
        uint64_t seq = 0;
        while (true) {
            QueuedFrame q;
            {
                std::unique_lock lock(m_qMutex);
                m_qCv.wait(lock, [&] { return m_stop || !m_audioQ.empty(); });
                if (m_stop) return;
                q = std::move(m_audioQ.front());
                m_audioQ.pop_front();
            }
            std::vector<int16_t> pcm;
            if (q.format == framedag_base::FRAME_FORMAT_PCM_48000_2) {
                if ((q.payload.size() % sizeof(int16_t)) != 0) continue;
                pcm.resize(q.payload.size() / sizeof(int16_t));
                std::memcpy(pcm.data(), q.payload.data(), q.payload.size());
            } else {
                if (!m_audioDecoder || m_audioDecoder->format() != q.format) {
                    m_audioDecoder = std::make_unique<framedag_audio::AudioDecoder>();
                    if (!m_audioDecoder->init(q.format, static_cast<int>(q.sampleRate),
                                              static_cast<int>(q.channels))) {
                        m_owner->emitState("error",
                                           std::string("unsupported audio format: ") +
                                               framedag_base::getFormatStr(q.format));
                        m_audioDecoder.reset();
                        continue;
                    }
                }
                if (!m_audioDecoder->decode(q.payload.data(), q.payload.size(), pcm)) {
                    continue;
                }
            }
            if (pcm.empty()) continue;
            auto audio = std::make_shared<AudioFrame>();
            audio->pcm = std::move(pcm);
            audio->sampleRate = 48000;
            audio->channels = 2;
            audio->timestampNs = q.arrivalNs;
            audio->sequence = ++seq;
            audio->discontinuity = q.discontinuity;
            m_owner->m_audioFrames.fetch_add(1, std::memory_order_relaxed);
            m_owner->emitAudio(std::move(audio));
        }
    }

    FramedagInternalStreamIn* m_owner;
    NullListener m_listener;
    VideoSink m_videoSink{this};
    DecodedVideoSink m_decodedVideoSink{this};
    AudioSink m_audioSink{this};

    std::unique_ptr<framedag_base::InternalClient> m_sharedClient;
    std::unique_ptr<framedag_base::InternalClient> m_videoClient;
    std::unique_ptr<framedag_base::InternalClient> m_audioClient;

    std::mutex m_qMutex;
    std::condition_variable m_qCv;
    std::deque<QueuedFrame> m_videoQ;
    std::deque<QueuedFrame> m_audioQ;
    static constexpr size_t kMaxVideoQueue = 64;
    static constexpr size_t kMaxAudioQueue = 256;
    bool m_stop = false;
    bool m_audioGap = false;
    uint64_t m_droppedVideo = 0;
    uint64_t m_droppedAudioFrames = 0;
    std::thread m_videoThread;
    std::thread m_audioThread;

    std::unique_ptr<framedag_base::FFmpegFrameDecoder> m_videoDecoder;
    framedag_base::FrameFormat m_videoDecoderFormat = framedag_base::FRAME_FORMAT_UNKNOWN;
    std::unique_ptr<framedag_audio::AudioDecoder> m_audioDecoder;
    int m_nonKeyAttempts = 0;
    std::atomic<bool> m_waitingKeyframe{false};

    SwsContext* m_sws = nullptr;
    int m_swsW = 0;
    int m_swsH = 0;
    std::atomic<int> width{0};
    std::atomic<int> height{0};
};

FramedagInternalStreamIn::FramedagInternalStreamIn(StreamConfig cfg,
                                                   IngestSourceEndpoint audioSource,
                                                   IngestSourceEndpoint videoSource,
                                                   bool enableAudio,
                                                   bool enableVideo)
    : m_impl(std::make_unique<Impl>(this))
    , m_cfg(std::move(cfg))
    , m_audioSource(std::move(audioSource))
    , m_videoSource(std::move(videoSource))
    , m_enableAudio(enableAudio)
    , m_enableVideo(enableVideo) {}

FramedagInternalStreamIn::~FramedagInternalStreamIn() {
    stop();
    if (m_impl && m_impl->m_sws) {
        sws_freeContext(m_impl->m_sws);
        m_impl->m_sws = nullptr;
    }
}

bool FramedagInternalStreamIn::start() {
    if (m_running.load(std::memory_order_acquire)) return true;
    if (!m_impl) return false;
    m_running.store(true, std::memory_order_release);
    if (!m_impl->start()) {
        m_running.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

void FramedagInternalStreamIn::stop() {
    if (!m_impl) return;
    const bool wasRunning = m_running.exchange(false, std::memory_order_acq_rel);
    m_impl->stop();
    {
        std::scoped_lock lock(m_cbMutex);
        m_onVideoFrame = nullptr;
        m_onAudioFrame = nullptr;
        m_onState = nullptr;
    }
    if (wasRunning) {
        StateCallback cb;
        // state callback already cleared; status updated below via emitState without callback
    }
    std::scoped_lock lock(m_stateMutex);
    m_status = "stopped";
}

void FramedagInternalStreamIn::setVideoFrameCallback(VideoFrameCallback cb) {
    std::scoped_lock lock(m_cbMutex);
    m_onVideoFrame = std::move(cb);
}

void FramedagInternalStreamIn::setAudioFrameCallback(AudioFrameCallback cb) {
    std::scoped_lock lock(m_cbMutex);
    m_onAudioFrame = std::move(cb);
}

void FramedagInternalStreamIn::setStateCallback(StateCallback cb) {
    std::scoped_lock lock(m_cbMutex);
    m_onState = std::move(cb);
}

std::string FramedagInternalStreamIn::status() const {
    std::scoped_lock lock(m_stateMutex);
    return m_status;
}

std::string FramedagInternalStreamIn::lastError() const {
    std::scoped_lock lock(m_stateMutex);
    return m_lastError;
}

uint64_t FramedagInternalStreamIn::droppedVideoFrames() const {
    if (!m_impl) return 0;
    std::scoped_lock lock(m_impl->m_qMutex);
    return m_impl->m_droppedVideo;
}

uint64_t FramedagInternalStreamIn::droppedAudioFrames() const {
    if (!m_impl) return 0;
    std::scoped_lock lock(m_impl->m_qMutex);
    return m_impl->m_droppedAudioFrames;
}

void FramedagInternalStreamIn::emitState(const std::string& status, const std::string& err) {
    {
        std::scoped_lock lock(m_stateMutex);
        m_status = status;
        if (!err.empty()) m_lastError = err;
    }
    StateCallback cb;
    {
        std::scoped_lock lock(m_cbMutex);
        cb = m_onState;
    }
    if (cb) {
        StreamStatusUpdate upd;
        upd.streamId = m_cfg.streamId;
        upd.status = status;
        upd.lastError = err;
        upd.width = m_impl ? m_impl->width.load(std::memory_order_relaxed) : 0;
        upd.height = m_impl ? m_impl->height.load(std::memory_order_relaxed) : 0;
        upd.codec = "framedag";
        upd.timestampMs = nowMs();
        cb(upd);
    }
}

void FramedagInternalStreamIn::emitVideo(
    std::shared_ptr<const framedag_core::ImageBuffer> image) {
    if (!image || image->empty()) return;
    bool first = false;
    {
        std::scoped_lock lock(m_stateMutex);
        if (m_status != "online") {
            m_status = "online";
            m_lastError.clear();
            first = true;
        }
    }
    VideoFrameCallback cb;
    {
        std::scoped_lock lock(m_cbMutex);
        cb = m_onVideoFrame;
    }
    if (cb) cb(std::move(image), m_videoFrames.load(std::memory_order_relaxed));
    if (first) {
        StateCallback scb;
        {
            std::scoped_lock lock(m_cbMutex);
            scb = m_onState;
        }
        if (scb) {
            StreamStatusUpdate upd;
            upd.streamId = m_cfg.streamId;
            upd.status = "online";
            upd.width = m_impl ? m_impl->width.load(std::memory_order_relaxed) : 0;
            upd.height = m_impl ? m_impl->height.load(std::memory_order_relaxed) : 0;
            upd.codec = "framedag";
            upd.timestampMs = nowMs();
            scb(upd);
        }
    }
}

void FramedagInternalStreamIn::emitAudio(std::shared_ptr<const AudioFrame> audio) {
    if (!audio || audio->pcm.empty()) return;
    bool first = false;
    {
        std::scoped_lock lock(m_stateMutex);
        if (m_status != "online") {
            m_status = "online";
            m_lastError.clear();
            first = true;
        }
    }
    AudioFrameCallback cb;
    {
        std::scoped_lock lock(m_cbMutex);
        cb = m_onAudioFrame;
    }
    if (cb) cb(std::move(audio), m_audioFrames.load(std::memory_order_relaxed));
    if (first) {
        StateCallback scb;
        {
            std::scoped_lock lock(m_cbMutex);
            scb = m_onState;
        }
        if (scb) {
            StreamStatusUpdate upd;
            upd.streamId = m_cfg.streamId;
            upd.status = "online";
            upd.width = m_impl ? m_impl->width.load(std::memory_order_relaxed) : 0;
            upd.height = m_impl ? m_impl->height.load(std::memory_order_relaxed) : 0;
            upd.codec = "framedag";
            upd.timestampMs = nowMs();
            scb(upd);
        }
    }
}

} // namespace framedag_engine
