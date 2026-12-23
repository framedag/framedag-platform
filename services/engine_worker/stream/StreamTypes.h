// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_STREAM_TYPES_H_
#define FRAMEDAG_STREAM_TYPES_H_

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace framedag_engine {

struct StreamConfig {
    std::string streamId;
    std::string protocol = "test_pattern"; // rtsp | rtmp | http_flv | hls | srt | mjpeg | whep | v4l2 | file | test_pattern
    std::string uri;
    nlohmann::json auth = nlohmann::json::object();      // username, password, bearer_token
    std::string ingestMode = "pull";                     // pull | push | webrtc
    std::string lifecycleMode = "on_demand";             // always_on | on_demand
    int idleTimeoutSec = 30;
    int preRollSec = 0;
    int reconnectInitialMs = 1000;
    int reconnectMaxMs = 30000;
    int reconnectMaxRetries = 0; // 0 = unlimited
    nlohmann::json extra = nlohmann::json::object();     // transport, loop, width, height, target_fps, include_loopback, stun_server, stun_port
};

struct StreamProbeInfo {
    std::string codec;
    int width = 0;
    int height = 0;
    double fps = 0.0;
    int64_t bitrateKbps = 0;
    std::vector<uint8_t> firstFrameJpeg;
};

struct StreamStatusUpdate {
    std::string streamId;
    std::string status; // registered | probing | idle | connecting | online | reconnecting | offline | stopped | error
    double fps = 0.0;
    int64_t bitrateKbps = 0;
    int width = 0;
    int height = 0;
    std::string codec;
    std::string lastError;
    int64_t timestampMs = 0;
};

struct EncodedVideoPacket {
    std::string codec; // h264 | hevc | vp8 | vp9 | mjpeg | mpeg4
    std::vector<uint8_t> data;
    int64_t pts = 0;
    bool isKeyFrame = false;
    int width = 0;
    int height = 0;
};

struct MotionConfig {
    bool enabled = false;
    double sensitivity = 0.15;   // 0.01..1.0 (lower = more sensitive)
    double minAreaRatio = 0.01;  // fraction of frame/ROI area
    int holdSec = 15;
    std::vector<std::pair<int, int>> roi; // optional polygon in pixel coordinates

    static MotionConfig fromJson(const nlohmann::json& j) {
        MotionConfig cfg;
        if (!j.is_object()) return cfg;
        cfg.enabled = j.value("enabled", false);
        cfg.sensitivity = j.value("sensitivity", 0.15);
        cfg.minAreaRatio = j.value("min_area_ratio", j.value("minAreaRatio", 0.01));
        cfg.holdSec = j.value("hold_sec", j.value("holdSec", 15));
        if (j.contains("roi") && j["roi"].is_array()) {
            for (const auto& pt : j["roi"]) {
                if (pt.is_array() && pt.size() >= 2 && pt[0].is_number() && pt[1].is_number()) {
                    cfg.roi.emplace_back(pt[0].get<int>(), pt[1].get<int>());
                }
            }
        }
        return cfg;
    }
};

struct ActivationUpdate {
    bool active = true;
    int targetFps = 15;
    bool alertEnabled = true;
    std::string activationState = "ACTIVE";
    std::string reason = "always_active";
    bool flushPreRoll = false;
    MotionConfig motion;
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_TYPES_H_
