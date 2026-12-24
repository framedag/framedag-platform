#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>

#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include "stream/LiveStreamIn.h"
#include "stream/StreamHub.h"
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

} // namespace

TEST(StreamHubTest, FfmpegProbeSyntheticMp4) {
    TempDir dir("framedag_stream_hub_probe");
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

TEST(StreamHubTest, FanOutPreRollSnapshotAndIdleReap) {
    TempDir dir("framedag_stream_hub_readers");
    ASSERT_TRUE(dir.valid());
    auto mp4Path = writeSyntheticMp4(dir / "fanout.mp4");
    ASSERT_TRUE(mp4Path.has_value()) << "Failed to create synthetic MP4";

    const auto cfg = makeFileConfig(*mp4Path);

    framedag_engine::StreamHub hub;
    ScopeExit hubGuard([&] { hub.shutdown(); });

    // Single decode fanned out to 2 subscribers at independent FPS
    auto subFast = hub.subscribe(cfg.streamId, {15, 4, true}, &cfg);
    auto subSlow = hub.subscribe(cfg.streamId, {3, 4, true}, nullptr);
    ASSERT_NE(subFast, nullptr);
    ASSERT_NE(subSlow, nullptr);
    EXPECT_EQ(hub.subscriberCount(cfg.streamId), 2u);

    int fastCount = 0;
    int slowCount = 0;
    const auto deadline = std::chrono::steady_clock::now() + 1400ms;
    while (std::chrono::steady_clock::now() < deadline) {
        framedag_engine::HubFrame hf;
        if (subFast->pop(hf, 50)) ++fastCount;
        if (subSlow->pop(hf, 10)) ++slowCount;
    }

    EXPECT_GT(fastCount, slowCount) << "fastCount=" << fastCount << " slowCount=" << slowCount;
    EXPECT_GE(slowCount, 2);
    EXPECT_GE(hub.decodedFrames(cfg.streamId), static_cast<uint64_t>(fastCount));

    // Pre-roll ring buffer captured frames
    auto preRoll = hub.copyPreRollFrames(cfg.streamId);
    EXPECT_GE(preRoll.size(), 2u);

    // Snapshot works
    auto snap = hub.latestSnapshot(cfg.streamId);
    EXPECT_GT(snap.jpeg.size(), 500u);
    EXPECT_EQ(snap.width, 320);

    // Unsubscribing all subscribers causes on_demand idle reaper to stop stream
    hub.unsubscribe(subFast);
    hub.unsubscribe(subSlow);
    EXPECT_EQ(hub.subscriberCount(cfg.streamId), 0u);
    EXPECT_TRUE(pollFor(5s, [&] { return !hub.isStreamRunning(cfg.streamId); }, 25ms))
        << "on_demand stream was not reaped after idle timeout";
}
