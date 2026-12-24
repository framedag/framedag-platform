// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "FramePacket.h"

namespace framedag_engine {

struct Point {
    int x = 0;
    int y = 0;

    bool operator==(const Point&) const = default;
};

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

    std::chrono::seconds idleTimeout() const {
        return std::chrono::seconds(std::max(0, idleTimeoutSec));
    }
    std::chrono::seconds preRoll() const {
        return std::chrono::seconds(std::max(0, preRollSec));
    }
    std::chrono::milliseconds reconnectInitial() const {
        return std::chrono::milliseconds(std::max(0, reconnectInitialMs));
    }
    std::chrono::milliseconds reconnectMax() const {
        return std::chrono::milliseconds(std::max(0, reconnectMaxMs));
    }
};


using AudioFrame = framedag_core::AudioFrame;

struct VideoFrame {
    std::shared_ptr<const framedag_core::ImageBuffer> image;
    uint64_t frameId = 0;
    int64_t timestampMs = 0;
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

// Legacy transport packet description kept for stream type compatibility.
// IStreamIn implementations exchange decoded video/audio frames via VideoFrameCallback / AudioFrameCallback.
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
    std::vector<Point> roi;      // optional polygon in pixel coordinates

    std::chrono::seconds holdDuration() const {
        return std::chrono::seconds(std::max(1, holdSec));
    }

    // Parses a JSON object leniently: invalid/mistyped fields keep defaults and
    // malformed JSON values never throw across the gRPC activation boundary.
    static MotionConfig fromJson(const nlohmann::json& j) {
        MotionConfig cfg;
        if (!j.is_object()) return cfg;
        const auto number = [&](const char* key) -> const nlohmann::json* {
            const auto it = j.find(key);
            if (it == j.end() || !it->is_number()) return nullptr;
            return &(*it);
        };
        if (const auto it = j.find("enabled"); it != j.end() && it->is_boolean()) {
            cfg.enabled = it->get<bool>();
        }
        if (const auto* v = number("sensitivity")) {
            const double d = v->get<double>();
            if (std::isfinite(d)) cfg.sensitivity = std::clamp(d, 0.0, 1.0);
        }
        if (const auto* v = number("min_area_ratio")) {
            const double d = v->get<double>();
            if (std::isfinite(d)) cfg.minAreaRatio = std::clamp(d, 0.0, 1.0);
        } else if (const auto* v2 = number("minAreaRatio")) {
            const double d = v2->get<double>();
            if (std::isfinite(d)) cfg.minAreaRatio = std::clamp(d, 0.0, 1.0);
        }
        if (const auto it = j.find("hold_sec"); it != j.end() && it->is_number_integer()) {
            try {
                cfg.holdSec = std::clamp(it->get<int>(), 1, 86400);
            } catch (const nlohmann::json::exception&) {
            }
        } else if (const auto it2 = j.find("holdSec");
                   it2 != j.end() && it2->is_number_integer()) {
            try {
                cfg.holdSec = std::clamp(it2->get<int>(), 1, 86400);
            } catch (const nlohmann::json::exception&) {
            }
        }
        if (const auto it = j.find("roi"); it != j.end() && it->is_array()) {
            try {
                cfg.roi.reserve(it->size());
                for (const auto& pt : *it) {
                    if (!pt.is_array() || pt.size() < 2 || !pt[0].is_number() ||
                        !pt[1].is_number()) {
                        continue;
                    }
                    const double x = pt[0].get<double>();
                    const double y = pt[1].get<double>();
                    if (!std::isfinite(x) || !std::isfinite(y)) continue;
                    // Pixel coordinates are validated/clamped to the actual
                    // frame bounds by MotionDetector; clamp here to a sane
                    // host-independent range to prevent int overflow.
                    constexpr double kMaxCoord = 100000.0;
                    cfg.roi.push_back(Point{
                        static_cast<int>(std::clamp(x, 0.0, kMaxCoord)),
                        static_cast<int>(std::clamp(y, 0.0, kMaxCoord)),
                    });
                }
            } catch (const nlohmann::json::exception&) {
                cfg.roi.clear();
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
