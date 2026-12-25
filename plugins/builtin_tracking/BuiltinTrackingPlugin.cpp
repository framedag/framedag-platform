// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <framedag_sdk/framedag_operator.h>
#include <framedag_sdk/framedag_operator_cpp.h>

namespace {

using json = nlohmann::json;
using SteadyClock = std::chrono::steady_clock;
using namespace std::chrono_literals;

void copyErr(char* errBuf, size_t len, std::string_view msg)
{
    if (!errBuf || len == 0) return;
    const size_t n = std::min(len - 1, msg.size());
    std::memcpy(errBuf, msg.data(), n);
    errBuf[n] = '\0';
}

char* dupCString(std::string_view s)
{
    auto p = std::make_unique<char[]>(s.size() + 1);
    std::memcpy(p.get(), s.data(), s.size());
    p[s.size()] = '\0';
    return p.release();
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

bool readNumber(const json& j, const char* key, double minVal, double maxVal, double& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_number()) return false;
    const double v = it->get<double>();
    if (!std::isfinite(v) || v < minVal || v > maxVal) return false;
    out = v;
    return true;
}

bool readInt(const json& j, const char* key, int minVal, int maxVal, int& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_number_integer() && !it->is_number_unsigned()) return false;
    const int64_t v = it->get<int64_t>();
    if (v < minVal || v > maxVal) return false;
    out = static_cast<int>(v);
    return true;
}

bool parseBBox(const json& det, std::array<double, 4>& box)
{
    if (!det.is_object()) return false;
    auto it = det.find("bbox");
    if (it == det.end() || !it->is_array() || it->size() != 4) return false;
    for (size_t i = 0; i < box.size(); ++i) {
        if (!(*it)[i].is_number()) return false;
        const double v = (*it)[i].get<double>();
        if (!std::isfinite(v)) return false;
        box[i] = v;
    }
    return true;
}

bool safeNumber(const json& obj, const char* key, double& out)
{
    if (!obj.is_object()) return false;
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return false;
    const double v = it->get<double>();
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

double numberOr(const json& obj, const char* key, double fallback)
{
    double v = fallback;
    return safeNumber(obj, key, v) ? v : fallback;
}

int64_t integerOr(const json& obj, const char* key, int64_t fallback)
{
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (!it->is_number_integer() && !it->is_number_unsigned()) return fallback;
    return it->get<int64_t>();
}

std::string stringOr(const json& obj, const char* key, std::string_view fallback)
{
    if (!obj.is_object()) return std::string(fallback);
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return std::string(fallback);
    return it->get<std::string>();
}

double computeIoU(std::span<const double, 4> a, std::span<const double, 4> b)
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
    std::array<double, 4> bbox{0, 0, 0, 0};
    double vx = 0;
    double vy = 0;
    int lost = 0;
};

struct ByteTrackState {
    double highThresh = 0.5;
    double matchIou = 0.3;
    int maxLost = 30;
    int64_t nextId = 1;
    std::vector<Tracklet> tracks;
};

void* btCreate()
{
    try {
        return std::make_unique<ByteTrackState>().release();
    } catch (...) {
        return nullptr;
    }
}

void btDestroy(void* p)
{
    try {
        delete static_cast<ByteTrackState*>(p);
    } catch (...) {
    }
}

int btConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ByteTrackState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid track.bytetrack config JSON");
            return -1;
        }
        double highThresh = 0.5;
        double matchIou = 0.3;
        int maxLost = 30;
        if (!readNumber(j, "track_thresh", 0.1, 0.99, highThresh) ||
            !readNumber(j, "match_iou", 0.05, 0.9, matchIou) ||
            !readInt(j, "max_lost", 1, 300, maxLost)) {
            copyErr(err, errLen, "invalid track.bytetrack config field");
            return -1;
        }
        st->highThresh = highThresh;
        st->matchIou = matchIou;
        st->maxLost = maxLost;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("track.bytetrack configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "track.bytetrack configure failed: unknown error");
        return -1;
    }
}

int btProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ByteTrackState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        if (!ctx) {
            copyErr(err, errLen, "empty frame context");
            return -1;
        }
        json ann = parseAnn(ctx->annotations_json);

        for (auto& t : st->tracks) {
            t.bbox[0] += t.vx;
            t.bbox[2] += t.vx;
            t.bbox[1] += t.vy;
            t.bbox[3] += t.vy;
            t.lost += 1;
        }

        std::vector<bool> trackUsed(st->tracks.size(), false);
        auto& dets = ann["detections"];

        for (int pass = 0; pass < 2; ++pass) {
            for (auto& d : dets) {
                std::array<double, 4> box{};
                if (!parseBBox(d, box)) continue;
                if (integerOr(d, "track_id", -1) > 0) continue;
                const double score = numberOr(d, "score", 0.0);
                if (pass == 0 && score < st->highThresh) continue;
                if (pass == 1 && score >= st->highThresh) continue;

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
                    auto& tr = st->tracks[static_cast<size_t>(bestIdx)];
                    const double oldCx = (tr.bbox[0] + tr.bbox[2]) * 0.5;
                    const double oldCy = (tr.bbox[1] + tr.bbox[3]) * 0.5;
                    const double newCx = (box[0] + box[2]) * 0.5;
                    const double newCy = (box[1] + box[3]) * 0.5;
                    tr.vx = 0.5 * tr.vx + 0.5 * (newCx - oldCx);
                    tr.vy = 0.5 * tr.vy + 0.5 * (newCy - oldCy);
                    tr.bbox = box;
                    tr.lost = 0;
                    trackUsed[static_cast<size_t>(bestIdx)] = true;
                    d["track_id"] = tr.id;
                } else if (pass == 0) {
                    Tracklet nt;
                    nt.id = st->nextId++;
                    nt.bbox = box;
                    nt.lost = 0;
                    d["track_id"] = nt.id;
                    st->tracks.push_back(nt);
                    trackUsed.push_back(true);
                }
            }
        }

        std::erase_if(st->tracks,
                      [st](const Tracklet& t) { return t.lost > st->maxLost; });

        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("track.bytetrack failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "track.bytetrack failed: unknown error");
        return -1;
    }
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
    json zonesJson = json::array();
    int debounceMs = 1500;
    std::unordered_map<std::string, SteadyClock::time_point> lastAlertAt;
};

void* zrCreate()
{
    try {
        return std::make_unique<ZoneRuleState>().release();
    } catch (...) {
        return nullptr;
    }
}

void zrDestroy(void* p)
{
    try {
        delete static_cast<ZoneRuleState*>(p);
    } catch (...) {
    }
}

int zrConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ZoneRuleState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid rule.polygon_zone config JSON");
            return -1;
        }
        int debounceMs = 1500;
        if (!readInt(j, "debounce_ms", 0, 60000, debounceMs)) {
            copyErr(err, errLen, "invalid rule.polygon_zone debounce_ms");
            return -1;
        }
        std::vector<ZoneDef> zones;
        json zonesJson = json::array();
        if (j.contains("zones")) {
            const auto& zjArr = j["zones"];
            if (!zjArr.is_array()) {
                copyErr(err, errLen, "zones must be an array");
                return -1;
            }
            for (const auto& zj : zjArr) {
                if (!zj.is_object() || !zj.contains("points") || !zj["points"].is_array()) {
                    copyErr(err, errLen, "zone requires an object with points array");
                    return -1;
                }
                ZoneDef zd;
                if (zj.contains("name")) {
                    if (!zj["name"].is_string()) {
                        copyErr(err, errLen, "zone name must be a string");
                        return -1;
                    }
                    zd.name = zj["name"].get<std::string>();
                } else {
                    zd.name = "zone";
                }
                json ptsJson = json::array();
                for (const auto& pt : zj["points"]) {
                    if (!pt.is_array() || pt.size() != 2 || !pt[0].is_number() ||
                        !pt[1].is_number()) {
                        copyErr(err, errLen, "zone point must be [x, y] numbers");
                        return -1;
                    }
                    const double x = pt[0].get<double>();
                    const double y = pt[1].get<double>();
                    if (!std::isfinite(x) || !std::isfinite(y)) {
                        copyErr(err, errLen, "zone point must be finite");
                        return -1;
                    }
                    zd.points.emplace_back(x, y);
                    ptsJson.push_back(json::array({x, y}));
                }
                if (zd.points.size() < 3) {
                    copyErr(err, errLen, "zone requires at least 3 points");
                    return -1;
                }
                zonesJson.push_back(json{{"name", zd.name}, {"points", ptsJson}});
                zones.push_back(std::move(zd));
            }
        }
        st->debounceMs = debounceMs;
        st->zones = std::move(zones);
        st->zonesJson = std::move(zonesJson);
        st->lastAlertAt.clear();
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("rule.polygon_zone configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "rule.polygon_zone configure failed: unknown error");
        return -1;
    }
}

int zrProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ZoneRuleState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        if (!ctx) {
            copyErr(err, errLen, "empty frame context");
            return -1;
        }
        json ann = parseAnn(ctx->annotations_json);
        const auto now = SteadyClock::now();
        const auto debounce = std::chrono::milliseconds(st->debounceMs);
        if (st->debounceMs <= 0) {
            st->lastAlertAt.clear();
        } else {
            std::erase_if(st->lastAlertAt, [&](const auto& kv) {
                return now - kv.second >= debounce;
            });
        }

        ann["zones"] = st->zonesJson;

        const auto& dets = ann["detections"];
        for (const auto& z : st->zones) {
            size_t detIndex = 0;
            for (const auto& d : dets) {
                const size_t currentIndex = detIndex++;
                std::array<double, 4> box{};
                if (!parseBBox(d, box)) continue;
                const double cx = (box[0] + box[2]) * 0.5;
                const double cy = (box[1] + box[3]) * 0.5;
                if (!pointInPolygon(cx, cy, z.points)) continue;

                const int64_t trackId = integerOr(d, "track_id", -1);
                std::string key;
                if (trackId > 0) {
                    key = z.name + ":track:" + std::to_string(trackId);
                } else {
                    const std::string detId = stringOr(d, "id", "");
                    if (!detId.empty()) {
                        key = z.name + ":untracked:" + detId;
                    } else {
                        key = z.name + ":untracked_idx:" + std::to_string(currentIndex);
                    }
                }

                bool due = true;
                if (st->debounceMs > 0) {
                    auto it = st->lastAlertAt.find(key);
                    due = (it == st->lastAlertAt.end()) ||
                          (now - it->second >= debounce);
                    if (due) st->lastAlertAt[key] = now;
                }
                if (due) {
                    ann["events"].push_back(json{
                        {"kind", "zone_intrusion"},
                        {"severity", "warning"},
                        {"label", stringOr(d, "label", "object")},
                        {"confidence", numberOr(d, "score", 0.0)},
                        {"payload",
                         {{"zone", z.name},
                          {"track_id", trackId},
                          {"cx", cx},
                          {"cy", cy}}},
                    });
                }
            }
        }

        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("rule.polygon_zone failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "rule.polygon_zone failed: unknown error");
        return -1;
    }
}

// ---------- 3. sink.hard_example (active learning sampler) ----------
struct HardExState {
    double minConf = 0.25;
    double maxConf = 0.65;
    int maxPerMin = 12;
    bool windowActive = false;
    SteadyClock::time_point windowStart{};
    int windowCount = 0;
};

void* heCreate()
{
    try {
        return std::make_unique<HardExState>().release();
    } catch (...) {
        return nullptr;
    }
}

void heDestroy(void* p)
{
    try {
        delete static_cast<HardExState*>(p);
    } catch (...) {
    }
}

int heConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<HardExState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid sink.hard_example config JSON");
            return -1;
        }
        double minConf = 0.25;
        double maxConf = 0.65;
        int maxPerMin = 12;
        if (!readNumber(j, "min_conf", 0.0, 1.0, minConf) ||
            !readNumber(j, "max_conf", 0.0, 1.0, maxConf) ||
            !readInt(j, "max_per_min", 1, 120, maxPerMin)) {
            copyErr(err, errLen, "invalid sink.hard_example config field");
            return -1;
        }
        if (minConf > maxConf) {
            copyErr(err, errLen, "min_conf must not exceed max_conf");
            return -1;
        }
        st->minConf = minConf;
        st->maxConf = maxConf;
        st->maxPerMin = maxPerMin;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("sink.hard_example configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "sink.hard_example configure failed: unknown error");
        return -1;
    }
}

int heProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<HardExState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        if (!ctx) {
            copyErr(err, errLen, "empty frame context");
            return -1;
        }
        json ann = parseAnn(ctx->annotations_json);
        const auto now = SteadyClock::now();
        if (!st->windowActive || now - st->windowStart >= 1min) {
            st->windowStart = now;
            st->windowCount = 0;
            st->windowActive = true;
        }

        bool flagged = false;
        std::string reason;
        for (const auto& d : ann["detections"]) {
            if (!d.is_object()) continue;
            const double sc = numberOr(d, "score", 0.0);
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
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("sink.hard_example failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "sink.hard_example failed: unknown error");
        return -1;
    }
}

FRAMEDAG_TYPED_WRAPPER(bt, btCreate, btConfigure, btProcess, btDestroy)
FRAMEDAG_TYPED_WRAPPER(zr, zrCreate, zrConfigure, zrProcess, zrDestroy)
FRAMEDAG_TYPED_WRAPPER(he, heCreate, heConfigure, heProcess, heDestroy)

static const FrameDAGNodePort kBtIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("track_thresh", "Float", "High Confidence Threshold", "0.5", R"({"minimum":0.1,"maximum":0.99})", R"({"widget":"slider","step":0.01})"),
    FRAMEDAG_PORT_PARAM("match_iou", "Float", "IoU Match Threshold", "0.3", R"({"minimum":0.05,"maximum":0.9})", R"({"widget":"slider","step":0.01})"),
    FRAMEDAG_PORT_PARAM("max_lost", "Int", "Max Lost Frames", "30", R"({"minimum":1,"maximum":300})", "{}"),
};
static const FrameDAGNodePort kZrIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("debounce_ms", "Int", "Alert Debounce (ms)", "1500", R"({"minimum":0,"maximum":60000})", "{}"),
    FRAMEDAG_PORT_PARAM("zones", "Json", "Geo-fence Polygon ROI", "[]", "{}", R"({"widget":"textarea"})"),
};
static const FrameDAGNodePort kHeIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("min_conf", "Float", "Min Collection Confidence", "0.25", R"({"minimum":0.0,"maximum":1.0})", "{}"),
    FRAMEDAG_PORT_PARAM("max_conf", "Float", "Max Collection Confidence", "0.65", R"({"minimum":0.0,"maximum":1.0})", "{}"),
    FRAMEDAG_PORT_PARAM("max_per_min", "Int", "Max per Minute", "12", R"({"minimum":1,"maximum":120})", "{}"),
};
static const FrameDAGNodePort kFrameOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOperators[] = {
    {
        "track.bytetrack", "ByteTrack Multi-object Tracking", "logic", "cpp",
        "Two-stage high/low confidence IoU + constant-velocity tracking with stable track_id assignment", "none",
        kBtIn, std::size(kBtIn), kFrameOut, std::size(kFrameOut),
        btTypedCreate, btTypedConfigure, btTypedConfigure, btTypedProcess,
        btTypedDestroy, btTypedRelease,
    },
    {
        "rule.polygon_zone", "Polygon ROI Intrusion", "logic", "cpp",
        "Ray-casting checks whether object centers enter the alert zone, with debounce and live ROI drawing", "none",
        kZrIn, std::size(kZrIn), kFrameOut, std::size(kFrameOut),
        zrTypedCreate, zrTypedConfigure, zrTypedConfigure, zrTypedProcess,
        zrTypedDestroy, zrTypedRelease,
    },
    {
        "sink.hard_example", "Automatic Hard-Example Sampling", "sink", "cpp",
        "Automatically mark low-confidence hard examples by confidence range and rate limiting for YOLO/COCO export", "none",
        kHeIn, std::size(kHeIn), kFrameOut, std::size(kFrameOut),
        heTypedCreate, heTypedConfigure, heTypedConfigure, heTypedProcess,
        heTypedDestroy, heTypedRelease,
    },
};

} // namespace

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGNodeDescriptor* framedag_register_operators(
    size_t* out_count)
{
    if (out_count) {
        *out_count = std::size(kOperators);
    }
    return kOperators;
}
