// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "FramePacket.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace framedag_core {

using json = nlohmann::json;

namespace {

bool getNumber(const json& obj, const char* key, double& out)
{
    if (!obj.is_object() || !obj.contains(key)) return false;
    const auto& v = obj[key];
    if (!v.is_number()) return false;
    out = v.get<double>();
    return std::isfinite(out);
}

bool getNumberAt(const json& arr, size_t idx, double& out)
{
    if (!arr.is_array() || idx >= arr.size() || !arr[idx].is_number()) return false;
    out = arr[idx].get<double>();
    return std::isfinite(out);
}

int getInt(const json& obj, const char* key, int fallback)
{
    if (!obj.is_object() || !obj.contains(key)) return fallback;
    const auto& v = obj[key];
    if (v.is_number_integer()) return v.get<int>();
    if (v.is_number_unsigned()) {
        const auto u = v.get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int>::max())) return fallback;
        return static_cast<int>(u);
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        if (!std::isfinite(d)) return fallback;
        return static_cast<int>(std::clamp(d,
            static_cast<double>(std::numeric_limits<int>::min()),
            static_cast<double>(std::numeric_limits<int>::max())));
    }
    return fallback;
}

} // namespace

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
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(6);
    for (const auto& det : annotations["detections"]) {
        if (!det.is_object() || !det.contains("bbox") || !det["bbox"].is_array() ||
            det["bbox"].size() != 4) {
            continue;
        }
        double bx1 = 0, by1 = 0, bx2 = 0, by2 = 0;
        if (!getNumberAt(det["bbox"], 0, bx1) || !getNumberAt(det["bbox"], 1, by1) ||
            !getNumberAt(det["bbox"], 2, bx2) || !getNumberAt(det["bbox"], 3, by2)) {
            continue;
        }
        const int clsId = getInt(det, "class_id", 0);
        const double x1 = std::clamp(bx1, 0.0, static_cast<double>(imgW));
        const double y1 = std::clamp(by1, 0.0, static_cast<double>(imgH));
        const double x2 = std::clamp(bx2, 0.0, static_cast<double>(imgW));
        const double y2 = std::clamp(by2, 0.0, static_cast<double>(imgH));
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
        double x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        if (!getNumberAt(det["bbox"], 0, x1) || !getNumberAt(det["bbox"], 1, y1) ||
            !getNumberAt(det["bbox"], 2, x2) || !getNumberAt(det["bbox"], 3, y2)) {
            continue;
        }
        double score = 1.0;
        if (!getNumber(det, "score", score)) score = 1.0;
        const double w = std::max(0.0, x2 - x1);
        const double h = std::max(0.0, y2 - y1);
        arr.push_back(json{
            {"id", nextAnnId++},
            {"image_id", imageId},
            {"category_id", getInt(det, "class_id", 0) + 1},
            {"bbox", json::array({x1, y1, w, h})},
            {"area", w * h},
            {"iscrowd", 0},
            {"score", score},
        });
    }
    return arr;
}

} // namespace framedag_core
