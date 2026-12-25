// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "PolicyEngine.h"
#include "stream/MotionDetector.h"
#include "test_support.h"

namespace {

int64_t makeUtcEpochMs(int y, int monthValue, int dayValue, int hour, int minute) {
    using namespace std::chrono;
    const year_month_day ymd{
        year{y},
        month{static_cast<unsigned>(monthValue)},
        day{static_cast<unsigned>(dayValue)},
    };
    const sys_days date{ymd};
    const auto tp = date + hours{hour} + minutes{minute};
    return duration_cast<milliseconds>(tp.time_since_epoch()).count();
}

nlohmann::json makeSmartPolicy() {
    return {
        {"id", "pol_1"},
        {"timezone", "UTC"},
        {"action_mode", "compute_gate"},
        {"active_fps", 15},
        {"standby_fps", 1},
        {"logic", "ANY"},
        {"rules",
         nlohmann::json::array({
             {{"id", "ext"},
              {"type", "external_event"},
              {"event_types", {"plc.start"}},
              {"source_filter", "line-*"},
              {"hold_sec", 10},
              {"cooldown_sec", 5},
              {"pre_roll_sec", 2}},
             {{"id", "cas"},
              {"type", "upstream_framedag_event"},
              {"source_deployment_id", "dep_gate"},
              {"event_kinds", {"zone_intrusion"}},
              {"min_confidence", 0.5},
              {"hold_sec", 20}},
         })},
    };
}

nlohmann::json makeDeployments() {
    return nlohmann::json::array({
        {{"id", "dep_1"}, {"streamId", "s1"}, {"policyId", "pol_1"}},
    });
}

} // namespace

TEST(PolicyEngineTest, OvernightWindowAndExcludeDatesAndTimezone) {
    nlohmann::json rule = {
        {"id", "night"},
        {"type", "time_schedule"},
        {"windows",
         nlohmann::json::array({{{"days", {1, 2, 3, 4, 5}}, {"start", "20:00"}, {"end", "07:30"}}})},
        {"exclude_dates", {"2026-10-01"}},
    };

    // 2026-09-28 is Monday. 13:00 UTC = 21:00 Asia/Shanghai -> ACTIVE
    EXPECT_TRUE(framedag_cp::PolicyEngine::matchTimeScheduleRule(
        rule, "Asia/Shanghai", makeUtcEpochMs(2026, 9, 28, 13, 0)));
    // 2026-09-28 23:00 UTC = 2026-09-29 (Tue) 07:00 Asia/Shanghai -> ACTIVE (overnight tail!)
    EXPECT_TRUE(framedag_cp::PolicyEngine::matchTimeScheduleRule(
        rule, "Asia/Shanghai", makeUtcEpochMs(2026, 9, 28, 23, 0)));
    // 2026-09-29 04:00 UTC = 2026-09-29 12:00 Asia/Shanghai -> STANDBY
    EXPECT_FALSE(framedag_cp::PolicyEngine::matchTimeScheduleRule(
        rule, "Asia/Shanghai", makeUtcEpochMs(2026, 9, 29, 4, 0)));
    // Excluded holiday 2026-10-01 21:00 Asia/Shanghai (13:00 UTC) -> FALSE
    EXPECT_FALSE(framedag_cp::PolicyEngine::matchTimeScheduleRule(
        rule, "Asia/Shanghai", makeUtcEpochMs(2026, 10, 1, 13, 0)));
}

TEST(PolicyEngineTest, ExternalTriggerLatchHoldAndCooldown) {
    using namespace std::chrono_literals;
    framedag_cp::PolicyEngine pe;
    const nlohmann::json polSmart = makeSmartPolicy();
    const nlohmann::json deps = makeDeployments();
    const nlohmann::json polMap = {{"pol_1", polSmart}};

    const int64_t t0 = 1790000000000LL;
    const auto at = [t0](std::chrono::seconds offset) {
        return t0 + std::chrono::duration_cast<std::chrono::milliseconds>(offset).count();
    };

    auto e0 = pe.evaluate("dep_1", polSmart, true, {}, t0);
    EXPECT_EQ(e0.activationState, "STANDBY");
    EXPECT_FALSE(e0.active);

    // Non-matching source filter ignored
    const framedag_cp::ExternalTriggerEvent bad{
        .eventType = "plc.start",
        .source = "other-1",
        .streamId = "s1",
        .deploymentId = "",
        .payload = nlohmann::json::object(),
        .timestampMs = t0,
    };
    EXPECT_TRUE(pe.fireExternalTrigger(bad, deps, polMap, t0).empty());

    // Matching trigger wakes deployment + requests pre-roll flush
    const framedag_cp::ExternalTriggerEvent ok{
        .eventType = "plc.start",
        .source = "line-A",
        .streamId = "s1",
        .deploymentId = "",
        .payload = nlohmann::json::object(),
        .timestampMs = t0,
    };
    ASSERT_EQ(pe.fireExternalTrigger(ok, deps, polMap, t0).size(), 1u);
    auto e1 = pe.evaluate("dep_1", polSmart, true, {}, at(1s));
    EXPECT_EQ(e1.activationState, "ACTIVE");
    EXPECT_TRUE(e1.active);
    EXPECT_TRUE(e1.flushPreRoll);

    // After hold_sec (10s) expires -> STANDBY
    auto e2 = pe.evaluate("dep_1", polSmart, true, {}, at(12s));
    EXPECT_EQ(e2.activationState, "STANDBY");

    // Re-trigger during cooldown (12s < 10+5=15s) suppressed
    EXPECT_TRUE(pe.fireExternalTrigger(ok, deps, polMap, at(12s)).empty());
}

TEST(PolicyEngineTest, UpstreamCascadeManualSuppressAndOffline) {
    using namespace std::chrono_literals;
    framedag_cp::PolicyEngine pe;
    const nlohmann::json polSmart = makeSmartPolicy();
    const nlohmann::json deps = makeDeployments();
    const nlohmann::json polMap = {{"pol_1", polSmart}};
    const int64_t t0 = 1790000000000LL;
    const auto at = [t0](std::chrono::seconds offset) {
        return t0 + std::chrono::duration_cast<std::chrono::milliseconds>(offset).count();
    };

    // Upstream FrameDAG event cascade wakes dep_1
    auto woken = pe.onFrameDAGEvent("dep_gate", "zone_intrusion", 0.85, deps, polMap, at(20s));
    ASSERT_EQ(woken.size(), 1u);
    EXPECT_EQ(woken[0], "dep_1");
    auto e3 = pe.evaluate("dep_1", polSmart, true, {}, at(21s));
    EXPECT_EQ(e3.activationState, "ACTIVE");

    // Manual suppress overrides active policy until TTL expires
    nlohmann::json sup = {{"mode", "suppress"}, {"expires_at_ms", at(25s)}};
    auto eSup = pe.evaluate("dep_1", polSmart, true, sup, at(22s));
    EXPECT_EQ(eSup.activationState, "MANUAL_SUPPRESSED");
    EXPECT_FALSE(eSup.alertEnabled);

    // Stream offline suspends deployment
    auto eOff = pe.evaluate("dep_1", polSmart, false, {}, at(22s));
    EXPECT_EQ(eOff.activationState, "SUSPENDED_OFFLINE");
    EXPECT_FALSE(eOff.active);
}

TEST(PolicyEngineTest, SimulationModesAndUriMasking) {
    const nlohmann::json polSmart = makeSmartPolicy();
    const int64_t t0 = 1790000000000LL;

    // alert_gate keeps active=true while muting alerts
    auto polAlert = polSmart;
    polAlert["action_mode"] = "alert_gate";
    auto simOff = framedag_cp::PolicyEngine::simulate(polAlert, t0, {}, false);
    EXPECT_TRUE(simOff.active);
    EXPECT_FALSE(simOff.alertEnabled);

    // fps_profile drops FPS on standby
    auto polFps = polSmart;
    polFps["action_mode"] = "fps_profile";
    polFps["standby_fps"] = 2;
    auto simFps = framedag_cp::PolicyEngine::simulate(polFps, t0, {}, false);
    EXPECT_TRUE(simFps.active);
    EXPECT_EQ(simFps.targetFps, 2);

    // URI credential masking
    EXPECT_EQ(framedag_cp::PolicyEngine::maskUriCredentials(
                  "rtsp://admin:secret@10.0.0.5:554/ch1"),
              "rtsp://***:***@10.0.0.5:554/ch1");
}

TEST(PolicyEngineTest, MotionDetectorStaticVsMoving) {
    framedag_engine::MotionDetector md;
    const framedag_engine::MotionConfig cfg{
        .enabled = true,
        .sensitivity = 0.15,
        .minAreaRatio = 0.02,
        .holdSec = 5,
        .roi = {},
    };
    md.configure(cfg);

    cv::Mat bg(240, 320, CV_8UC3, cv::Scalar(30, 30, 30));
    auto b1 = framedag_core::ImageBuffer::fromCvMatCopy(bg);
    bool fresh = false;
    EXPECT_FALSE(md.processFrame(b1, 1000, fresh));
    EXPECT_FALSE(md.processFrame(b1, 1100, fresh));

    cv::Mat moved = bg.clone();
    cv::rectangle(moved, cv::Rect(80, 60, 120, 100), cv::Scalar(240, 240, 240), -1);
    auto b2 = framedag_core::ImageBuffer::fromCvMatCopy(moved);
    EXPECT_TRUE(md.processFrame(b2, 1200, fresh));
    EXPECT_TRUE(fresh);
    // Remains active during hold_sec window even after scene becomes static again
    EXPECT_TRUE(md.processFrame(b2, 3000, fresh));
    EXPECT_FALSE(md.processFrame(b2, 7000, fresh));
}
