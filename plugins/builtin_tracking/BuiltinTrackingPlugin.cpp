// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "framedag_operator_v1.h"

namespace {

using json = nlohmann::json;

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

char* dupCString(const std::string& s)
{
    char* p = new char[s.size() + 1];
    std::memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    return p;
}

void releaseOutput(FrameDAGFrameContext* ctx)
{
    if (!ctx) return;
    delete[] ctx->out_annotations_json;
    ctx->out_annotations_json = nullptr;
}

json parseAnn(const char* s)
{
    auto j = (s && *s) ? json::parse(s, nullptr, false) : json::object();
    if (j.is_discarded() || !j.is_object()) j = json::object();
    if (!j.contains("detections") || !j["detections"].is_array()) j["detections"] = json::array();
    if (!j.contains("events") || !j["events"].is_array()) j["events"] = json::array();
    return j;
}

double computeIoU(const double a[4], const double b[4])
{
    const double x1 = std::max(a[0], b[0]);
    const double y1 = std::max(a[1], b[1]);
    const double x2 = std::min(a[2], b[2]);
    const double y2 = std::min(a[3], b[3]);
    const double inter = std::max(0.0, x2 - x1) * std::max(0.0, y2 - y1);
    const double areaA = std::max(0.0, a[2] - a[0]) * std::max(0.0, a[3] - a[1]);
    const double areaB = std::max(0.0, b[2] - b[0]) * std::max(0.0, b[3] - b[1]);
    const double uni = areaA + areaB - inter;
    return uni > 1e-6 ? (inter / uni) : 0.0;
}

// ---------- 1. track.bytetrack (two-stage high/low confidence IoU tracker) ----------
struct Tracklet {
    int64_t id = 0;
    double bbox[4] = {0, 0, 0, 0};
    double vx = 0, vy = 0;
    int lost = 0;
    int classId = 0;
};

struct ByteTrackState {
    double highThresh = 0.5;
    double matchIou = 0.3;
    int maxLost = 30;
    int64_t nextId = 1;
    std::vector<Tracklet> tracks;
};

void* btCreate() { return new ByteTrackState(); }
void btDestroy(void* p) { delete static_cast<ByteTrackState*>(p); }
int btConfigure(void* p, const char* cfgStr, char*, size_t)
{
    auto* st = static_cast<ByteTrackState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->highThresh = j.value("track_thresh", st->highThresh);
        st->matchIou = j.value("match_iou", st->matchIou);
        st->maxLost = j.value("max_lost", st->maxLost);
    }
    return 0;
}

int btProcess(void* p, FrameDAGFrameContext* ctx, char*, size_t)
{
    auto* st = static_cast<ByteTrackState*>(p);
    json ann = parseAnn(ctx->annotations_json);

    // Constant-velocity predict step
    for (auto& t : st->tracks) {
        t.bbox[0] += t.vx;
        t.bbox[2] += t.vx;
        t.bbox[1] += t.vy;
        t.bbox[3] += t.vy;
        t.lost += 1;
    }

    std::vector<bool> trackUsed(st->tracks.size(), false);
    auto& dets = ann["detections"];

    // Pass 1: high-confidence detections, Pass 2: remaining low-confidence detections
    for (int pass = 0; pass < 2; ++pass) {
        for (auto& d : dets) {
            if (!d.contains("bbox") || d["bbox"].size() != 4) continue;
            if (d.value("track_id", -1LL) > 0) continue;
            const double score = d.value("score", 0.0);
            if (pass == 0 && score < st->highThresh) continue;
            if (pass == 1 && score >= st->highThresh) continue;

            double box[4] = {
                d["bbox"][0].get<double>(), d["bbox"][1].get<double>(),
                d["bbox"][2].get<double>(), d["bbox"][3].get<double>()
            };
            int bestIdx = -1;
            double bestIou = st->matchIou;
            for (size_t i = 0; i < st->tracks.size(); ++i) {
                if (trackUsed[i]) continue;
                const double iou = computeIoU(box, st->tracks[i].bbox);
                if (iou >= bestIou) {
                    bestIou = iou;
                    bestIdx = static_cast<int>(i);
                }
            }
            if (bestIdx >= 0) {
                auto& tr = st->tracks[bestIdx];
                const double oldCx = (tr.bbox[0] + tr.bbox[2]) * 0.5;
                const double oldCy = (tr.bbox[1] + tr.bbox[3]) * 0.5;
                const double newCx = (box[0] + box[2]) * 0.5;
                const double newCy = (box[1] + box[3]) * 0.5;
                tr.vx = 0.5 * tr.vx + 0.5 * (newCx - oldCx);
                tr.vy = 0.5 * tr.vy + 0.5 * (newCy - oldCy);
                std::memcpy(tr.bbox, box, sizeof(box));
                tr.lost = 0;
                trackUsed[bestIdx] = true;
                d["track_id"] = tr.id;
            } else if (pass == 0) {
                Tracklet nt;
                nt.id = st->nextId++;
                std::memcpy(nt.bbox, box, sizeof(box));
                nt.classId = d.value("class_id", 0);
                nt.lost = 0;
                d["track_id"] = nt.id;
                st->tracks.push_back(nt);
                trackUsed.push_back(true);
            }
        }
    }

    st->tracks.erase(
        std::remove_if(st->tracks.begin(), st->tracks.end(),
                       [st](const Tracklet& t) { return t.lost > st->maxLost; }),
        st->tracks.end());

    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

// ---------- 2. rule.polygon_zone (intrusion & debounce rule) ----------
bool pointInPolygon(double px, double py, const std::vector<std::pair<double, double>>& poly)
{
    if (poly.size() < 3) return false;
    bool inside = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const auto [xi, yi] = poly[i];
        const auto [xj, yj] = poly[j];
        const bool intersect =
            ((yi > py) != (yj > py)) &&
            (px < (xj - xi) * (py - yi) / ((yj - yi) == 0 ? 1e-9 : (yj - yi)) + xi);
        if (intersect) inside = !inside;
    }
    return inside;
}

struct ZoneDef {
    std::string name;
    std::vector<std::pair<double, double>> points;
};

struct ZoneRuleState {
    std::vector<ZoneDef> zones;
    int debounceMs = 1500;
    std::unordered_map<std::string, int64_t> lastAlertMs;
};

void* zrCreate() { return new ZoneRuleState(); }
void zrDestroy(void* p) { delete static_cast<ZoneRuleState*>(p); }
int zrConfigure(void* p, const char* cfgStr, char*, size_t)
{
    auto* st = static_cast<ZoneRuleState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->debounceMs = j.value("debounce_ms", st->debounceMs);
        if (j.contains("zones") && j["zones"].is_array()) {
            st->zones.clear();
            for (const auto& zj : j["zones"]) {
                if (!zj.is_object() || !zj.contains("points") || !zj["points"].is_array()) continue;
                ZoneDef zd;
                zd.name = zj.value("name", "zone");
                for (const auto& pt : zj["points"]) {
                    if (pt.is_array() && pt.size() == 2) {
                        zd.points.emplace_back(pt[0].get<double>(), pt[1].get<double>());
                    }
                }
                if (zd.points.size() >= 3) {
                    st->zones.push_back(std::move(zd));
                }
            }
        }
    }
    return 0;
}

int zrProcess(void* p, FrameDAGFrameContext* ctx, char*, size_t)
{
    auto* st = static_cast<ZoneRuleState*>(p);
    json ann = parseAnn(ctx->annotations_json);
    const int64_t ts = nowMs();

    json activeZones = json::array();
    for (const auto& z : st->zones) {
        json pts = json::array();
        for (const auto& [x, y] : z.points) pts.push_back(json::array({x, y}));
        activeZones.push_back(json{{"name", z.name}, {"points", pts}});
    }
    ann["zones"] = activeZones;

    for (const auto& z : st->zones) {
        for (const auto& d : ann["detections"]) {
            if (!d.contains("bbox") || d["bbox"].size() != 4) continue;
            const double cx = (d["bbox"][0].get<double>() + d["bbox"][2].get<double>()) * 0.5;
            const double cy = (d["bbox"][1].get<double>() + d["bbox"][3].get<double>()) * 0.5;
            if (pointInPolygon(cx, cy, z.points)) {
                const std::string key = z.name + ":" + std::to_string(d.value("track_id", -1LL));
                const int64_t prev = st->lastAlertMs[key];
                if (prev == 0 || ts - prev >= st->debounceMs) {
                    st->lastAlertMs[key] = ts;
                    ann["events"].push_back(json{
                        {"kind", "zone_intrusion"},
                        {"severity", "warning"},
                        {"label", d.value("label", "object")},
                        {"confidence", d.value("score", 0.0)},
                        {"payload", {{"zone", z.name}, {"track_id", d.value("track_id", -1LL)}, {"cx", cx}, {"cy", cy}}},
                    });
                }
            }
        }
    }

    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

// ---------- 3. sink.hard_example (active learning sampler) ----------
struct HardExState {
    double minConf = 0.25;
    double maxConf = 0.65;
    int maxPerMin = 12;
    int64_t windowStartMs = 0;
    int windowCount = 0;
};

void* heCreate() { return new HardExState(); }
void heDestroy(void* p) { delete static_cast<HardExState*>(p); }
int heConfigure(void* p, const char* cfgStr, char*, size_t)
{
    auto* st = static_cast<HardExState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->minConf = j.value("min_conf", st->minConf);
        st->maxConf = j.value("max_conf", st->maxConf);
        st->maxPerMin = j.value("max_per_min", st->maxPerMin);
    }
    return 0;
}
int heProcess(void* p, FrameDAGFrameContext* ctx, char*, size_t)
{
    auto* st = static_cast<HardExState*>(p);
    json ann = parseAnn(ctx->annotations_json);
    const int64_t ts = nowMs();
    if (st->windowStartMs == 0 || ts - st->windowStartMs >= 60000) {
        st->windowStartMs = ts;
        st->windowCount = 0;
    }

    bool flagged = false;
    std::string reason;
    for (const auto& d : ann["detections"]) {
        const double sc = d.value("score", 0.0);
        if (sc >= st->minConf && sc <= st->maxConf) {
            flagged = true;
            reason = "uncertain_confidence";
            break;
        }
    }
    if (flagged && st->windowCount < st->maxPerMin) {
        ++st->windowCount;
        ann["hard_example"] = true;
        ann["hard_example_reason"] = reason;
    }

    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

static const FrameDAGOperatorPort kFrameIn[] = {{"frame", "frame"}};
static const FrameDAGOperatorPort kFrameOut[] = {{"frame", "frame"}};

static const char* kBtSchema = R"JSON({
  "type": "object",
  "properties": {
    "track_thresh": { "type": "number", "title": "高置信度阈值", "default": 0.5, "minimum": 0.1, "maximum": 0.99 },
    "match_iou": { "type": "number", "title": "IoU 匹配阈值", "default": 0.3, "minimum": 0.05, "maximum": 0.9 },
    "max_lost": { "type": "integer", "title": "最大丢失帧数", "default": 30, "minimum": 1, "maximum": 300 }
  }
})JSON";

static const char* kZrSchema = R"JSON({
  "type": "object",
  "properties": {
    "debounce_ms": { "type": "integer", "title": "告警防抖(ms)", "default": 1500, "minimum": 0, "maximum": 60000 },
    "zones": {
      "type": "array",
      "title": "电子围栏多边形 ROI",
      "default": []
    }
  }
})JSON";

static const char* kHeSchema = R"JSON({
  "type": "object",
  "properties": {
    "min_conf": { "type": "number", "title": "最低采集置信度", "default": 0.25, "minimum": 0.0, "maximum": 1.0 },
    "max_conf": { "type": "number", "title": "最高采集置信度", "default": 0.65, "minimum": 0.0, "maximum": 1.0 },
    "max_per_min": { "type": "integer", "title": "每分钟上限", "default": 12, "minimum": 1, "maximum": 120 }
  }
})JSON";

static const FrameDAGOperatorDescriptorV1 kOperators[] = {
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "track.bytetrack",
        "ByteTrack 多目标跟踪",
        "logic",
        "cpp",
        "双阶段高低置信度 IoU + 恒速预测目标跟踪，分配稳定 track_id",
        kBtSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        btCreate, btConfigure, btConfigure, btProcess, btDestroy,
    },
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "rule.polygon_zone",
        "多边形 ROI 区域入侵",
        "logic",
        "cpp",
        "射线法判断目标中心是否进入告警区域，支持防抖与在线热绘 ROI",
        kZrSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        zrCreate, zrConfigure, zrConfigure, zrProcess, zrDestroy,
    },
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "sink.hard_example",
        "难例自动回流采样",
        "sink",
        "cpp",
        "按置信度区间与限流规则自动标记低置信度难例样本，供 YOLO/COCO 导出",
        kHeSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        heCreate, heConfigure, heConfigure, heProcess, heDestroy,
    },
};

} // namespace

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGOperatorDescriptorV1* framedag_register_operators(
    size_t* out_count)
{
    if (out_count) {
        *out_count = sizeof(kOperators) / sizeof(kOperators[0]);
    }
    return kOperators;
}
