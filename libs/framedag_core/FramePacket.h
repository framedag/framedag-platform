// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ImageBuffer.h"

namespace framedag_core {

struct Detection {
    std::string id;
    int classId = 0;
    std::string label;
    float score = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    float x2 = 0.0f;
    float y2 = 0.0f;
    int64_t trackId = -1;
};

struct Measurement {
    std::string name;
    double value = 0.0;
    std::string unit = "px";
    bool pass = true;
    double minTol = 0.0;
    double maxTol = 0.0;
};

struct FrameEvent {
    std::string kind;
    std::string severity = "warning";
    std::string label;
    float confidence = 0.0f;
    nlohmann::json payload = nlohmann::json::object();
};

struct AudioFrame {
    std::vector<int16_t> pcm; // interleaved S16
    int sampleRate = 48000;
    int channels = 2;
    int64_t timestampNs = 0;
    uint64_t sequence = 0;
    bool discontinuity = false;

    [[nodiscard]] size_t samplesPerChannel() const {
        return channels > 0 ? pcm.size() / static_cast<size_t>(channels) : 0;
    }
};

struct FrameInput {
    std::string name;       // logical input name, e.g. "cam_left" / "frame"
    std::string streamId;   // source stream id
    uint64_t frameId = 0;
    int64_t timestampNs = 0;
    ImageBuffer image;
    nlohmann::json annotations = nlohmann::json::object();
};

struct FramePacket {
    uint64_t frameId = 0;
    int64_t timestampNs = 0;
    std::string streamId;
    ImageBuffer image;
    nlohmann::json annotations = nlohmann::json::object();
    // Named multi-input views for multi-stream / multi-port pipelines.
    // For legacy single-stream frames this may be empty; consumers should
    // fall back to the primary image/streamId fields above.
    std::vector<FrameInput> inputs;
    // Optional audio sidecar aligned to this frame's time window (from the
    // primary input). Video-only pipelines keep this null.
    std::shared_ptr<const AudioFrame> audio;

    static nlohmann::json makeEmptyAnnotations();
    static std::string toYoloTxt(const nlohmann::json& annotations, int imgW, int imgH);
    static nlohmann::json toCocoAnnotations(int imageId,
                                            const nlohmann::json& annotations,
                                            int imgW,
                                            int imgH,
                                            int& nextAnnId);
};

} // namespace framedag_core
