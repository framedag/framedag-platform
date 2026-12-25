// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>

#include <atomic>
#include <thread>
#include <vector>

#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "stream/LiveStreamIn.h"
#include "stream/MediaStreamHub.h"
#include "test_support.h"

namespace {

using namespace framedag_test;
using namespace std::chrono_literals;

std::optional<std::string> writeSyntheticMp4(const std::filesystem::path& path) {
    cv::VideoWriter writer;
    const int w = 320, h = 240;
    writer.open(path.string(), cv::VideoWriter::fourcc('m', 'p', '4', 'v'), 15.0,
                cv::Size(w, h));
    if (!writer.isOpened()) return std::nullopt;
    for (int i = 0; i < 30; ++i) {
        cv::Mat img(h, w, CV_8UC3, cv::Scalar(20, 24, 30));
        cv::rectangle(img, cv::Rect(20 + i * 6, 80, 50, 50), cv::Scalar(230, 230, 230), -1);
        writer.write(img);
    }
    writer.release();
    return path.string();
}

framedag_engine::StreamConfig makeFileConfig(const std::string& mp4Path) {
    framedag_engine::StreamConfig cfg;
    cfg.streamId = "file-test-1";
    cfg.protocol = "file";
    cfg.uri = mp4Path;
    cfg.lifecycleMode = "on_demand";
    cfg.idleTimeoutSec = 1;
    cfg.preRollSec = 2;
    cfg.extra = {{"loop", true}};
    return cfg;
}

class SyntheticAudioIngest final : public framedag_engine::IStreamIn {
public:
    bool start() override {
        running.store(true, std::memory_order_release);
        worker = std::jthread([this](std::stop_token st) {
            uint64_t seq = 0;
            while (running.load(std::memory_order_acquire) && !st.stop_requested()) {
                auto af = std::make_shared<framedag_engine::AudioFrame>();
                af->sampleRate = 48000;
                af->channels = 2;
                af->pcm.assign(960 * 2, static_cast<int16_t>(1000 + (seq % 100)));
                af->timestampNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
                af->sequence = ++seq;
                if (audioCb) audioCb(af, seq);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
        return true;
    }
    void stop() override {
        running.store(false, std::memory_order_release);
        if (worker.joinable()) worker.join();
    }
    bool isRunning() const override { return running.load(std::memory_order_acquire); }
    void setVideoFrameCallback(framedag_engine::VideoFrameCallback) override {}
    void setStateCallback(framedag_engine::StateCallback cb) override { stateCb = std::move(cb); }
    void setAudioFrameCallback(framedag_engine::AudioFrameCallback cb) override {
        audioCb = std::move(cb);
    }
    framedag_engine::VideoFrameCallback frameCb;
    framedag_engine::AudioFrameCallback audioCb;
    framedag_engine::StateCallback stateCb;
    std::atomic<bool> running{false};
    std::jthread worker;
};

} // namespace

TEST(MediaStreamHubTest, FfmpegProbeSyntheticMp4) {
    TempDir dir("framedag_media_stream_hub_probe");
    ASSERT_TRUE(dir.valid());
    auto mp4Path = writeSyntheticMp4(dir / "probe.mp4");
    ASSERT_TRUE(mp4Path.has_value()) << "Failed to create synthetic MP4";

    const auto cfg = makeFileConfig(*mp4Path);
    framedag_engine::StreamProbeInfo info;
    std::string err;
    ASSERT_TRUE(framedag_engine::LiveStreamIn::probe(cfg, 5000, info, err)) << err;
    EXPECT_EQ(info.width, 320);
    EXPECT_EQ(info.height, 240);
    EXPECT_GT(info.firstFrameJpeg.size(), 500u);
}

TEST(MediaStreamHubTest, FanOutPreRollSnapshotAndIdleReap) {
    TempDir dir("framedag_media_stream_hub_readers");
    ASSERT_TRUE(dir.valid());
    auto mp4Path = writeSyntheticMp4(dir / "fanout.mp4");
    ASSERT_TRUE(mp4Path.has_value()) << "Failed to create synthetic MP4";

    const auto cfg = makeFileConfig(*mp4Path);

    framedag_engine::MediaStreamHub hub;
    ScopeExit hubGuard([&] { hub.shutdown(); });

    // Single decode fanned out to 2 subscribers at independent FPS
    auto subFast = hub.subscribeVideo(cfg.streamId, {15, 4, true}, &cfg);
    auto subSlow = hub.subscribeVideo(cfg.streamId, {3, 4, true}, nullptr);
    ASSERT_NE(subFast, nullptr);
    ASSERT_NE(subSlow, nullptr);
    EXPECT_EQ(hub.videoSubscriberCount(cfg.streamId), 2u);

    int fastCount = 0;
    int slowCount = 0;
    const auto deadline = std::chrono::steady_clock::now() + 1400ms;
    while (std::chrono::steady_clock::now() < deadline) {
        framedag_engine::VideoFrame hf;
        if (subFast->pop(hf, 50)) ++fastCount;
        if (subSlow->pop(hf, 10)) ++slowCount;
    }

    EXPECT_GT(fastCount, slowCount) << "fastCount=" << fastCount << " slowCount=" << slowCount;
    EXPECT_GE(slowCount, 2);
    EXPECT_GE(hub.decodedVideoFrames(cfg.streamId), static_cast<uint64_t>(fastCount));

    // Pre-roll ring buffer captured frames
    auto preRoll = hub.copyPreRollVideo(cfg.streamId);
    EXPECT_GE(preRoll.size(), 2u);

    // Snapshot works
    auto snap = hub.latestSnapshot(cfg.streamId);
    EXPECT_GT(snap.jpeg.size(), 500u);
    EXPECT_EQ(snap.width, 320);

    // Unsubscribing all subscribers causes on_demand idle reaper to stop stream
    hub.unsubscribeVideo(subFast);
    hub.unsubscribeVideo(subSlow);
    EXPECT_EQ(hub.videoSubscriberCount(cfg.streamId), 0u);
    EXPECT_TRUE(pollFor(5s, [&] { return !hub.isStreamRunning(cfg.streamId); }, 25ms))
        << "on_demand stream was not reaped after idle timeout";
}


TEST(MediaStreamHubTest, AudioSubscriberBackpressureAndPreRoll) {
    framedag_engine::MediaStreamHub hub;
    ScopeExit hubGuard([&] { hub.shutdown(); });
    framedag_engine::StreamConfig cfg;
    cfg.streamId = "audio-ingest";
    cfg.protocol = "framedag";
    cfg.lifecycleMode = "always_on";
    cfg.preRollSec = 2;
    auto ingest = std::make_shared<SyntheticAudioIngest>();
    std::string err;
    ASSERT_TRUE(hub.startStreamWithIngest(cfg, ingest, err)) << err;

    auto sub = hub.subscribeAudio(cfg.streamId, 80, 4, nullptr);
    ASSERT_NE(sub, nullptr);
    ASSERT_EQ(hub.audioSubscriberCount(cfg.streamId), 1u);

    int chunks = 0;
    int seenDiscontinuity = 0;
    const auto deadline = std::chrono::steady_clock::now() + 700ms;
    while (std::chrono::steady_clock::now() < deadline) {
        std::shared_ptr<const framedag_engine::AudioFrame> af;
        if (sub->pop(af, 30)) {
            ++chunks;
            if (af->discontinuity) ++seenDiscontinuity;
            EXPECT_EQ(af->sampleRate, 48000);
            EXPECT_EQ(af->channels, 2);
            EXPECT_EQ(af->pcm.size(), 1920u);
            std::this_thread::sleep_for(std::chrono::milliseconds(35));
        }
    }
    EXPECT_GT(chunks, 0);
    EXPECT_GT(hub.decodedAudioFrames(cfg.streamId), 0u);
    EXPECT_GT(sub->droppedFrames(), 0u);
    EXPECT_GT(seenDiscontinuity, 0);

    auto preAudio = hub.copyPreRollAudio(cfg.streamId);
    EXPECT_GE(preAudio.size(), 2u);
    auto media = hub.copyPreRollMedia(cfg.streamId);
    EXPECT_GE(media.audio.size(), 2u);
    auto snap = hub.latestSnapshot(cfg.streamId);
    EXPECT_TRUE(snap.hasAudio);
    EXPECT_EQ(snap.audioSampleRate, 48000);
    EXPECT_EQ(snap.audioChannels, 2);

    hub.unsubscribeAudio(sub);
    EXPECT_EQ(hub.audioSubscriberCount(cfg.streamId), 0u);
    hub.stopStream(cfg.streamId);
    EXPECT_FALSE(hub.isStreamRunning(cfg.streamId));
}
