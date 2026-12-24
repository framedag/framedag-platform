// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "LiveStreamIn.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <string_view>

#include "FFmpegVideoDecoder.h"
#include "MediaSource.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
}

namespace framedag_engine {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string ffErr(int ret) {
    std::array<char, 256> buf{};
    av_strerror(ret, buf.data(), buf.size());
    return std::string(buf.data());
}

std::string injectAuthIntoUri(std::string_view uri, const nlohmann::json& auth) {
    if (!auth.is_object()) return std::string(uri);
    const std::string user = auth.value("username", "");
    const std::string pass = auth.value("password", "");
    if (user.empty()) return std::string(uri);
    const auto schemePos = uri.find("://");
    if (schemePos == std::string_view::npos) return std::string(uri);
    const auto afterScheme = schemePos + 3;
    const auto slashPos = uri.find('/', afterScheme);
    const auto atPos = uri.find('@', afterScheme);
    if (atPos != std::string_view::npos &&
        (slashPos == std::string_view::npos || atPos < slashPos)) {
        return std::string(uri); // URI already carries credentials
    }
    std::string creds = user;
    if (!pass.empty()) creds += ":" + pass;
    return std::string(uri.substr(0, afterScheme)) + creds + "@" +
           std::string(uri.substr(afterScheme));
}

struct DictDeleter {
    void operator()(AVDictionary* dict) const noexcept {
        if (dict) av_dict_free(&dict);
    }
};

struct FormatContextFreeDeleter {
    void operator()(AVFormatContext* ctx) const noexcept {
        if (ctx) avformat_free_context(ctx);
    }
};

struct FormatContextCloseDeleter {
    void operator()(AVFormatContext* ctx) const noexcept {
        if (ctx) avformat_close_input(&ctx);
    }
};

struct PacketDeleter {
    void operator()(AVPacket* pkt) const noexcept {
        if (pkt) av_packet_free(&pkt);
    }
};

using DictPtr = std::unique_ptr<AVDictionary, DictDeleter>;
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

struct InputOptionsResult {
    DictPtr dict;
    std::string error;
};

InputOptionsResult buildInputOptions(const StreamConfig& cfg) {
    InputOptionsResult out;
    AVDictionary* raw = nullptr;
    auto setOpt = [&](const char* key, const char* value) {
        if (!out.error.empty()) return;
        const int rc = av_dict_set(&raw, key, value, 0);
        if (rc < 0) {
            out.error = "Failed to set FFmpeg option " + std::string(key) + ": " + ffErr(rc);
        }
    };
    if (cfg.protocol == "rtsp" || cfg.uri.starts_with("rtsp://") ||
        cfg.uri.starts_with("rtsps://")) {
        const std::string transport = cfg.extra.value("transport", "tcp");
        setOpt("rtsp_transport", transport.c_str());
        setOpt("stimeout", "5000000");
        setOpt("fflags", "nobuffer");
        setOpt("flags", "low_delay");
    } else if (cfg.protocol == "srt" || cfg.uri.starts_with("srt://")) {
        setOpt("latency", "200000");
    } else if (cfg.protocol == "rtmp" || cfg.protocol == "http_flv" || cfg.protocol == "hls") {
        setOpt("fflags", "nobuffer");
    } else if (cfg.protocol == "v4l2") {
        const std::string sz = std::to_string(cfg.extra.value("width", 640)) + "x" +
                               std::to_string(cfg.extra.value("height", 480));
        setOpt("video_size", sz.c_str());
        const std::string fps = std::to_string(cfg.extra.value("target_fps", 15));
        setOpt("framerate", fps.c_str());
    }
    out.dict.reset(raw);
    return out;
}

double resolveStreamFps(const AVStream* st) {
    if (!st) return 0.0;
    if (st->avg_frame_rate.num > 0 && st->avg_frame_rate.den > 0) {
        return av_q2d(st->avg_frame_rate);
    }
    if (st->r_frame_rate.num > 0 && st->r_frame_rate.den > 0) {
        return av_q2d(st->r_frame_rate);
    }
    return 0.0;
}

auto inputFormatFor(const StreamConfig& cfg) -> decltype(av_find_input_format("")) {
    if (cfg.protocol == "v4l2") {
        return av_find_input_format("video4linux2");
    }
    return nullptr;
}

} // namespace

LiveStreamIn::LiveStreamIn(StreamConfig cfg) : m_cfg(std::move(cfg)) {}

LiveStreamIn::~LiveStreamIn() {
    stop();
}

std::string LiveStreamIn::buildEffectiveUri(const StreamConfig& cfg) {
    if (cfg.uri.starts_with("file://")) {
        return cfg.uri.substr(7);
    }
    return injectAuthIntoUri(cfg.uri, cfg.auth);
}

void LiveStreamIn::setVideoFrameCallback(VideoFrameCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onVideoFrame = std::move(cb);
}

void LiveStreamIn::setStateCallback(StateCallback cb) {
    std::lock_guard<std::mutex> lock(m_cbMutex);
    m_onState = std::move(cb);
}

void LiveStreamIn::emitState(const std::string& status,
                             double fps,
                             int64_t bitrateKbps,
                             int width,
                             int height,
                             const std::string& codec,
                             const std::string& err) {
    StateCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_cbMutex);
        cb = m_onState;
    }
    if (cb) {
        cb(StreamStatusUpdate{
            m_cfg.streamId, status, fps, bitrateKbps, width, height, codec, err, nowMs(),
        });
    }
}

void LiveStreamIn::interruptibleSleep(std::stop_token stopToken, int totalMs) {
    int slept = 0;
    while (!stopToken.stop_requested() && slept < totalMs) {
        const int step = std::min(50, totalMs - slept);
        std::this_thread::sleep_for(std::chrono::milliseconds(step));
        slept += step;
    }
}

bool LiveStreamIn::start() {
    if (m_running.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_timeout = std::make_unique<TimeoutHandler>();
    m_decodedVideoFrames.store(0, std::memory_order_release);
    if (m_cfg.protocol == "test_pattern") {
        m_thread = std::jthread([this](std::stop_token st) { testPatternLoop(st); });
    } else {
        m_thread = std::jthread([this](std::stop_token st) { receiveLoop(st); });
    }
    return true;
}

void LiveStreamIn::stop() {
    m_running.store(false, std::memory_order_release);
    if (m_timeout) m_timeout->stop();
    if (m_thread.joinable()) {
        m_thread.request_stop();
        m_thread.join();
    }
}

void LiveStreamIn::testPatternLoop(std::stop_token stopToken) {
    const auto active = [&] {
        return !stopToken.stop_requested() && m_running.load(std::memory_order_acquire);
    };
    MediaSource src;
    std::string err;
    nlohmann::json cfg = m_cfg.extra;
    if (!cfg.contains("width")) cfg["width"] = 640;
    if (!cfg.contains("height")) cfg["height"] = 360;
    if (!cfg.contains("target_fps")) cfg["target_fps"] = 15;
    if (!src.configure("source.test_pattern", cfg, err)) {
        emitState("error", 0, 0, 0, 0, "", err);
        m_running.store(false, std::memory_order_release);
        return;
    }
    const int width = cfg.value("width", 640);
    const int height = cfg.value("height", 360);
    const int targetFps = std::max(1, src.targetFps());
    const auto interval = std::chrono::milliseconds(1000 / targetFps);

    emitState("online", targetFps, 1200, width, height, "raw_synth", "");
    auto lastStatus = std::chrono::steady_clock::now();
    uint64_t framesInWin = 0;

    while (active()) {
        const auto t0 = std::chrono::steady_clock::now();
        framedag_core::ImageBuffer buf;
        uint64_t seq = 0;
        if (src.nextFrame(buf, seq)) {
            auto sp = std::make_shared<const framedag_core::ImageBuffer>(std::move(buf));
            m_decodedVideoFrames.fetch_add(1, std::memory_order_relaxed);
            ++framesInWin;
            VideoFrameCallback cb;
            {
                std::lock_guard<std::mutex> lock(m_cbMutex);
                cb = m_onVideoFrame;
            }
            if (cb) cb(sp, seq);
        }
        const auto now = std::chrono::steady_clock::now();
        const double winSec = std::chrono::duration<double>(now - lastStatus).count();
        if (winSec >= 2.0) {
            emitState("online", framesInWin / winSec, 1200, width, height, "raw_synth", "");
            lastStatus = now;
            framesInWin = 0;
        }
        const auto elapsed = std::chrono::steady_clock::now() - t0;
        if (elapsed < interval && active()) {
            const auto remainMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(interval - elapsed).count();
            if (remainMs > 0) interruptibleSleep(stopToken, static_cast<int>(remainMs));
        }
    }
    emitState("stopped", 0, 0, width, height, "raw_synth", "");
}

void LiveStreamIn::receiveLoop(std::stop_token stopToken) {
    const auto active = [&] {
        return !stopToken.stop_requested() && m_running.load(std::memory_order_acquire);
    };
    const std::string effectiveUri = buildEffectiveUri(m_cfg);
    if (effectiveUri.empty()) {
        emitState("error", 0, 0, 0, 0, "", "Stream URI is empty");
        m_running.store(false, std::memory_order_release);
        return;
    }

    const bool isFile =
        (m_cfg.protocol == "file" || effectiveUri.find("://") == std::string::npos);
    const bool loopFile = isFile && m_cfg.extra.value("loop", true);

    int retries = 0;
    int backoffMs = std::max(200, m_cfg.reconnectInitialMs);
    const int maxBackoffMs = std::max(backoffMs, m_cfg.reconnectMaxMs);
    uint64_t seq = 0;

    while (active()) {
        emitState(retries == 0 ? "connecting" : "reconnecting");

        std::unique_ptr<AVFormatContext, FormatContextFreeDeleter> fmtHolder(
            avformat_alloc_context());
        if (!fmtHolder) {
            emitState("error", 0, 0, 0, 0, "", "avformat_alloc_context failed");
            m_running.store(false, std::memory_order_release);
            break;
        }
        fmtHolder->interrupt_callback = {&TimeoutHandler::checkInterrupt, m_timeout.get()};
        m_timeout->reset(8000);

        auto optRes = buildInputOptions(m_cfg);
        if (!optRes.error.empty()) {
            emitState("error", 0, 0, 0, 0, "", optRes.error);
            m_running.store(false, std::memory_order_release);
            break;
        }
        AVDictionary* rawOpts = optRes.dict.release();
        AVFormatContext* opened = fmtHolder.release();
        int ret = avformat_open_input(&opened, effectiveUri.c_str(), inputFormatFor(m_cfg),
                                      &rawOpts);
        optRes.dict.reset(rawOpts);
        if (ret < 0 || !opened) {
            if (opened) avformat_close_input(&opened);
            const std::string emsg = ffErr(ret);
            ++retries;
            if (m_cfg.reconnectMaxRetries > 0 && retries >= m_cfg.reconnectMaxRetries) {
                emitState("offline", 0, 0, 0, 0, "", emsg);
                m_running.store(false, std::memory_order_release);
                break;
            }
            emitState("reconnecting", 0, 0, 0, 0, "", emsg);
            interruptibleSleep(stopToken, backoffMs);
            backoffMs = std::min(maxBackoffMs, backoffMs * 2);
            continue;
        }
        std::unique_ptr<AVFormatContext, FormatContextCloseDeleter> fmtCtx(opened);

        m_timeout->reset(8000);
        ret = avformat_find_stream_info(fmtCtx.get(), nullptr);
        if (ret < 0) {
            ++retries;
            emitState("reconnecting", 0, 0, 0, 0, "", ffErr(ret));
            interruptibleSleep(stopToken, backoffMs);
            backoffMs = std::min(maxBackoffMs, backoffMs * 2);
            continue;
        }

        const int vIdx = av_find_best_stream(fmtCtx.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vIdx < 0) {
            emitState("error", 0, 0, 0, 0, "", "No video stream found");
            m_running.store(false, std::memory_order_release);
            break;
        }

        AVStream* vst = fmtCtx->streams[vIdx];
        FFmpegVideoDecoder decoder;
        std::string decErr;
        if (!decoder.initFromCodecParameters(vst->codecpar, decErr)) {
            emitState("error", 0, 0, 0, 0, "", decErr);
            m_running.store(false, std::memory_order_release);
            break;
        }

        const int width = vst->codecpar->width;
        const int height = vst->codecpar->height;
        const std::string codec = decoder.codecName();
        const double nominalFps = resolveStreamFps(vst);
        const auto filePace = (isFile && nominalFps > 1.0)
                                  ? std::chrono::milliseconds(static_cast<int>(1000.0 / nominalFps))
                                  : std::chrono::milliseconds(33);

        retries = 0;
        backoffMs = std::max(200, m_cfg.reconnectInitialMs);
        emitState("online", nominalFps, fmtCtx->bit_rate / 1000, width, height, codec, "");

        PacketPtr pkt(av_packet_alloc());
        if (!pkt) {
            emitState("error", 0, 0, 0, 0, codec, "av_packet_alloc failed");
            m_running.store(false, std::memory_order_release);
            break;
        }
        auto lastStatus = std::chrono::steady_clock::now();
        uint64_t framesInWin = 0;
        uint64_t bytesInWin = 0;
        bool cleanEof = false;

        while (active()) {
            const auto t0 = std::chrono::steady_clock::now();
            m_timeout->reset(5000);
            ret = av_read_frame(fmtCtx.get(), pkt.get());
            if (ret < 0) {
                if (ret == AVERROR_EOF) {
                    cleanEof = true;
                    break;
                }
                if (ret == AVERROR(EAGAIN)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    continue;
                }
                break;
            }
            if (pkt->stream_index == vIdx) {
                bytesInWin += static_cast<uint64_t>(std::max(0, pkt->size));
                auto img = decoder.decodeAvPacket(pkt.get());
                if (img && !img->empty()) {
                    m_decodedVideoFrames.fetch_add(1, std::memory_order_relaxed);
                    ++framesInWin;
                    ++seq;
                    VideoFrameCallback cb;
                    {
                        std::lock_guard<std::mutex> lock(m_cbMutex);
                        cb = m_onVideoFrame;
                    }
                    if (cb) cb(img, seq);
                    if (isFile) {
                        const auto elapsed = std::chrono::steady_clock::now() - t0;
                        if (elapsed < filePace && active()) {
                            const auto remainMs =
                                std::chrono::duration_cast<std::chrono::milliseconds>(filePace -
                                                                                     elapsed)
                                    .count();
                            if (remainMs > 0) {
                                interruptibleSleep(stopToken, static_cast<int>(remainMs));
                            }
                        }
                    }
                }
            }
            av_packet_unref(pkt.get());

            const auto now = std::chrono::steady_clock::now();
            const double winSec = std::chrono::duration<double>(now - lastStatus).count();
            if (winSec >= 2.0) {
                const int64_t kbps = static_cast<int64_t>((bytesInWin * 8.0 / 1000.0) / winSec);
                emitState("online", framesInWin / winSec, kbps,
                          decoder.width() > 0 ? decoder.width() : width,
                          decoder.height() > 0 ? decoder.height() : height, codec, "");
                lastStatus = now;
                framesInWin = 0;
                bytesInWin = 0;
            }
        }

        if (!active()) {
            emitState("stopped", 0, 0, width, height, codec, "");
            return;
        }
        if (cleanEof && isFile) {
            if (loopFile) {
                continue;
            }
            emitState("stopped", 0, 0, width, height, codec, "EOF");
            m_running.store(false, std::memory_order_release);
            return;
        }

        ++retries;
        if (m_cfg.reconnectMaxRetries > 0 && retries >= m_cfg.reconnectMaxRetries) {
            emitState("offline", 0, 0, width, height, codec, "max_retries_exceeded");
            m_running.store(false, std::memory_order_release);
            return;
        }
        emitState("reconnecting", 0, 0, width, height, codec, "stream_interrupted");
        interruptibleSleep(stopToken, backoffMs);
        backoffMs = std::min(maxBackoffMs, backoffMs * 2);
    }
}

bool LiveStreamIn::probe(const StreamConfig& cfg,
                         int timeoutMs,
                         StreamProbeInfo& outInfo,
                         std::string& errorOut) {
    if (cfg.protocol == "test_pattern") {
        MediaSource src;
        nlohmann::json ec = cfg.extra;
        if (!ec.contains("width")) ec["width"] = 640;
        if (!ec.contains("height")) ec["height"] = 360;
        if (!ec.contains("target_fps")) ec["target_fps"] = 15;
        if (!src.configure("source.test_pattern", ec, errorOut)) return false;
        framedag_core::ImageBuffer frame;
        uint64_t seq = 0;
        if (!src.nextFrame(frame, seq)) {
            errorOut = "Failed to generate test pattern frame";
            return false;
        }
        outInfo.codec = "raw_synth";
        outInfo.width = frame.width();
        outInfo.height = frame.height();
        outInfo.fps = src.targetFps();
        outInfo.bitrateKbps = 1200;
        outInfo.firstFrameJpeg = frame.encodeJpeg(80);
        return true;
    }

    const std::string effectiveUri = buildEffectiveUri(cfg);
    if (effectiveUri.empty()) {
        errorOut = "Stream URI is empty";
        return false;
    }

    TimeoutHandler th;
    th.reset(std::max(1000, timeoutMs));
    std::unique_ptr<AVFormatContext, FormatContextFreeDeleter> fmtHolder(
        avformat_alloc_context());
    if (!fmtHolder) {
        errorOut = "avformat_alloc_context failed";
        return false;
    }
    fmtHolder->interrupt_callback = {&TimeoutHandler::checkInterrupt, &th};

    auto optRes = buildInputOptions(cfg);
    if (!optRes.error.empty()) {
        errorOut = optRes.error;
        return false;
    }
    AVDictionary* rawOpts = optRes.dict.release();
    AVFormatContext* opened = fmtHolder.release();
    int ret = avformat_open_input(&opened, effectiveUri.c_str(), inputFormatFor(cfg), &rawOpts);
    optRes.dict.reset(rawOpts);
    if (ret < 0 || !opened) {
        if (opened) avformat_close_input(&opened);
        errorOut = "open_input failed: " + ffErr(ret);
        return false;
    }
    std::unique_ptr<AVFormatContext, FormatContextCloseDeleter> fmtCtx(opened);

    ret = avformat_find_stream_info(fmtCtx.get(), nullptr);
    if (ret < 0) {
        errorOut = "find_stream_info failed: " + ffErr(ret);
        return false;
    }

    const int vIdx = av_find_best_stream(fmtCtx.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vIdx < 0) {
        errorOut = "No video stream found";
        return false;
    }
    AVStream* vst = fmtCtx->streams[vIdx];
    outInfo.width = vst->codecpar->width;
    outInfo.height = vst->codecpar->height;
    outInfo.fps = resolveStreamFps(vst);
    outInfo.bitrateKbps = fmtCtx->bit_rate / 1000;
    outInfo.codec = FFmpegVideoDecoder::codecNameFromId(vst->codecpar->codec_id);

    FFmpegVideoDecoder decoder;
    std::string decErr;
    if (decoder.initFromCodecParameters(vst->codecpar, decErr)) {
        PacketPtr pkt(av_packet_alloc());
        if (!pkt) {
            errorOut = "av_packet_alloc failed";
            return false;
        }
        for (int tries = 0; tries < 60 && outInfo.firstFrameJpeg.empty(); ++tries) {
            th.reset(std::max(1000, timeoutMs));
            if (av_read_frame(fmtCtx.get(), pkt.get()) < 0) break;
            if (pkt->stream_index == vIdx) {
                auto img = decoder.decodeAvPacket(pkt.get());
                if (img && !img->empty()) {
                    outInfo.width = img->width();
                    outInfo.height = img->height();
                    outInfo.firstFrameJpeg = img->encodeJpeg(80);
                }
            }
            av_packet_unref(pkt.get());
        }
    }

    return true;
}

} // namespace framedag_engine
