#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <thread>

#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "stream/LiveStreamIn.h"
#include "stream/StreamHub.h"

namespace {

std::string writeSyntheticMp4(const std::filesystem::path& path) {
    cv::VideoWriter writer;
    const int w = 320, h = 240;
    writer.open(path.string(), cv::VideoWriter::fourcc('m', 'p', '4', 'v'), 15.0, cv::Size(w, h));
    if (!writer.isOpened()) return {};
    for (int i = 0; i < 30; ++i) {
        cv::Mat img(h, w, CV_8UC3, cv::Scalar(20, 24, 30));
        cv::rectangle(img, cv::Rect(20 + i * 6, 80, 50, 50), cv::Scalar(230, 230, 230), -1);
        writer.write(img);
    }
    writer.release();
    return path.string();
}

} // namespace

TEST(StreamHubTest, FfmpegProbeAndOneToNFanOutAndPreRollAndIdleReap) {
    const auto tmpMp4 =
        std::filesystem::temp_directory_path() / "framedag_stream_hub_test.mp4";
    const std::string mp4Path = writeSyntheticMp4(tmpMp4);
    ASSERT_FALSE(mp4Path.empty()) << "Failed to create synthetic MP4";

    framedag_engine::StreamConfig cfg;
    cfg.streamId = "file-test-1";
    cfg.protocol = "file";
    cfg.uri = mp4Path;
    cfg.lifecycleMode = "on_demand";
    cfg.idleTimeoutSec = 1;
    cfg.preRollSec = 2;
    cfg.extra = {{"loop", true}};

    // 1. FFmpeg probe extracts metadata + first frame JPEG
    framedag_engine::StreamProbeInfo info;
    std::string err;
    ASSERT_TRUE(framedag_engine::LiveStreamIn::probe(cfg, 5000, info, err)) << err;
    EXPECT_EQ(info.width, 320);
    EXPECT_EQ(info.height, 240);
    EXPECT_GT(info.firstFrameJpeg.size(), 500u);

    // 2. Single decode fanned out to 2 subscribers at independent FPS
    framedag_engine::StreamHub hub;
    auto subFast = hub.subscribe(cfg.streamId, {15, 4, true}, &cfg);
    auto subSlow = hub.subscribe(cfg.streamId, {3, 4, true}, nullptr);
    ASSERT_NE(subFast, nullptr);
    ASSERT_NE(subSlow, nullptr);
    EXPECT_EQ(hub.subscriberCount(cfg.streamId), 2u);

    int fastCount = 0;
    int slowCount = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1400);
    while (std::chrono::steady_clock::now() < deadline) {
        framedag_engine::HubFrame hf;
        if (subFast->pop(hf, 50)) ++fastCount;
        if (subSlow->pop(hf, 10)) ++slowCount;
    }

    EXPECT_GT(fastCount, slowCount) << "fastCount=" << fastCount << " slowCount=" << slowCount;
    EXPECT_GE(slowCount, 2);
    EXPECT_GE(hub.decodedFrames(cfg.streamId), static_cast<uint64_t>(fastCount));

    // 3. Pre-roll ring buffer captured frames
    auto preRoll = hub.copyPreRollFrames(cfg.streamId);
    EXPECT_GE(preRoll.size(), 2u);

    // 4. Snapshot works
    auto snap = hub.latestSnapshot(cfg.streamId);
    EXPECT_GT(snap.jpeg.size(), 500u);
    EXPECT_EQ(snap.width, 320);

    // 5. Unsubscribing all subscribers causes on_demand idle reaper to stop stream
    hub.unsubscribe(subFast);
    hub.unsubscribe(subSlow);
    EXPECT_EQ(hub.subscriberCount(cfg.streamId), 0u);
    std::this_thread::sleep_for(std::chrono::milliseconds(1800));
    EXPECT_FALSE(hub.isStreamRunning(cfg.streamId));

    hub.shutdown();
    std::error_code ec;
    std::filesystem::remove(tmpMp4, ec);
}
