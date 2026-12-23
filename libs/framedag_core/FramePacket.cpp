// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "FramePacket.h"

#include <algorithm>
#include <iomanip>
#include <sstream>

namespace framedag_core {

using json = nlohmann::json;

json FramePacket::makeEmptyAnnotations()
{
    return json{
        {"detections", json::array()},
        {"masks", json::array()},
        {"measurements", json::array()},
        {"ocr", json::array()},
        {"events", json::array()},
        {"judgement", {{"ok", true}, {"reason", ""}}},
        {"hard_example", false},
        {"hard_example_reason", ""},
        {"node_timings_us", json::object()},
    };
}

std::string FramePacket::toYoloTxt(const json& annotations, int imgW, int imgH)
{
    if (imgW <= 0 || imgH <= 0 || !annotations.contains("detections") ||
        !annotations["detections"].is_array()) {
        return "";
    }
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(6);
    for (const auto& det : annotations["detections"]) {
        if (!det.is_object() || !det.contains("bbox") || !det["bbox"].is_array() ||
            det["bbox"].size() != 4) {
            continue;
        }
        const int clsId = det.value("class_id", 0);
        const double x1 = std::clamp(det["bbox"][0].get<double>(), 0.0, static_cast<double>(imgW));
        const double y1 = std::clamp(det["bbox"][1].get<double>(), 0.0, static_cast<double>(imgH));
        const double x2 = std::clamp(det["bbox"][2].get<double>(), 0.0, static_cast<double>(imgW));
        const double y2 = std::clamp(det["bbox"][3].get<double>(), 0.0, static_cast<double>(imgH));
        const double bw = std::max(0.0, x2 - x1);
        const double bh = std::max(0.0, y2 - y1);
        const double cx = (x1 + bw * 0.5) / imgW;
        const double cy = (y1 + bh * 0.5) / imgH;
        const double nw = bw / imgW;
        const double nh = bh / imgH;
        oss << clsId << " " << cx << " " << cy << " " << nw << " " << nh << "\n";
    }
    return oss.str();
}

json FramePacket::toCocoAnnotations(int imageId,
                                    const json& annotations,
                                    int imgW,
                                    int imgH,
                                    int& nextAnnId)
{
    json arr = json::array();
    if (imgW <= 0 || imgH <= 0 || !annotations.contains("detections") ||
        !annotations["detections"].is_array()) {
        return arr;
    }
    for (const auto& det : annotations["detections"]) {
        if (!det.is_object() || !det.contains("bbox") || !det["bbox"].is_array() ||
            det["bbox"].size() != 4) {
            continue;
        }
        const double x1 = det["bbox"][0].get<double>();
        const double y1 = det["bbox"][1].get<double>();
        const double x2 = det["bbox"][2].get<double>();
        const double y2 = det["bbox"][3].get<double>();
        const double w = std::max(0.0, x2 - x1);
        const double h = std::max(0.0, y2 - y1);
        arr.push_back(json{
            {"id", nextAnnId++},
            {"image_id", imageId},
            {"category_id", det.value("class_id", 0) + 1},
            {"bbox", json::array({x1, y1, w, h})},
            {"area", w * h},
            {"iscrowd", 0},
            {"score", det.value("score", 1.0)},
        });
    }
    return arr;
}

} // namespace framedag_core
