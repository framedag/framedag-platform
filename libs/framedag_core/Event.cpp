// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "Event.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <string_view>

namespace framedag_core {

using json = nlohmann::json;

namespace {

std::string lower(std::string_view input)
{
    std::string s(input);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string objString(const json& j, const char* key, std::string_view fallback = "")
{
    if (!j.is_object() || !j.contains(key)) return std::string(fallback);
    const auto& v = j[key];
    if (v.is_string()) return v.get<std::string>();
    return std::string(fallback);
}

std::string firstObjString(const json& j, std::initializer_list<const char*> keys,
                           std::string_view fallback = "")
{
    if (!j.is_object()) return std::string(fallback);
    for (const char* k : keys) {
        if (!j.contains(k)) continue;
        const auto& v = j[k];
        if (v.is_string()) {
            const auto& sv = v.get_ref<const std::string&>();
            if (!sv.empty()) return sv;
        }
    }
    return std::string(fallback);
}

double objNumber(const json& j, const char* key, double fallback = 0.0)
{
    if (!j.is_object() || !j.contains(key)) return fallback;
    const auto& v = j[key];
    if (v.is_number()) return v.get<double>();
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        double parsed = 0.0;
        const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), parsed);
        if (ec == std::errc{} && ptr == s.data() + s.size() && std::isfinite(parsed)) {
            return parsed;
        }
    }
    return fallback;
}

int64_t objInt(const json& j, const char* key, int64_t fallback = 0)
{
    if (!j.is_object() || !j.contains(key)) return fallback;
    const auto& v = j[key];
    if (v.is_number_integer()) return v.get<int64_t>();
    if (v.is_number_unsigned()) {
        const auto u = v.get<uint64_t>();
        if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return fallback;
        return static_cast<int64_t>(u);
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        if (!std::isfinite(d) || d < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
            d > static_cast<double>(std::numeric_limits<int64_t>::max())) {
            return fallback;
        }
        return static_cast<int64_t>(d);
    }
    if (v.is_string()) {
        const std::string& s = v.get_ref<const std::string&>();
        int64_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), parsed);
        if (ec == std::errc{} && ptr == s.data() + s.size()) return parsed;
    }
    return fallback;
}

bool objBool(const json& j, const char* key, bool fallback = false)
{
    if (!j.is_object() || !j.contains(key)) return fallback;
    const auto& v = j[key];
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number()) return v.get<double>() != 0.0;
    if (v.is_string()) {
        const std::string s = lower(v.get<std::string>());
        return s == "true" || s == "1" || s == "yes" || s == "on";
    }
    return fallback;
}

std::vector<std::string> objStringArray(const json& j, const char* key)
{
    std::vector<std::string> out;
    if (!j.is_object() || !j.contains(key)) return out;
    const auto& v = j[key];
    if (v.is_array()) {
        for (const auto& item : v) {
            if (item.is_string()) out.push_back(item.get<std::string>());
        }
    } else if (v.is_string()) {
        const std::string s = v.get<std::string>();
        if (!s.empty()) out.push_back(s);
    }
    return out;
}

int clampInt(int64_t v, int lo = std::numeric_limits<int>::min(),
             int hi = std::numeric_limits<int>::max())
{
    return static_cast<int>(std::clamp<int64_t>(v, lo, hi));
}

uint64_t clampU64(int64_t v)
{
    return v <= 0 ? 0 : static_cast<uint64_t>(v);
}

void mergeSourceFallback(EventSource& source, const EventSource& fallback)
{
    if (source.runtime.empty()) source.runtime = fallback.runtime;
    if (source.backend.empty()) source.backend = fallback.backend;
    if (source.precision.empty()) source.precision = fallback.precision;
    if (source.operatorType.empty()) source.operatorType = fallback.operatorType;
    if (source.nodeId.empty()) source.nodeId = fallback.nodeId;
    if (source.modelId.empty()) source.modelId = fallback.modelId;
    if (source.plugin.empty()) source.plugin = fallback.plugin;
}

} // namespace

json EventSource::toJson() const
{
    json j = json::object();
    if (!runtime.empty()) j["runtime"] = runtime;
    if (!backend.empty()) j["backend"] = backend;
    if (!precision.empty()) j["precision"] = precision;
    if (!operatorType.empty()) j["operatorType"] = operatorType;
    if (!nodeId.empty()) j["nodeId"] = nodeId;
    if (!modelId.empty()) j["modelId"] = modelId;
    if (!plugin.empty()) j["plugin"] = plugin;
    return j;
}

EventSource EventSource::fromJson(const json& j)
{
    EventSource s;
    if (!j.is_object()) return s;
    s.runtime = firstObjString(j, {"runtime", "sourceRuntime", "source_runtime", "framework"});
    s.backend = firstObjString(j, {"backend", "device", "sourceBackend", "source_backend",
                                   "provider", "providers"});
    s.precision = firstObjString(j, {"precision", "sourcePrecision", "source_precision"});
    s.operatorType = firstObjString(j, {"operatorType", "operator_type", "operator", "method"});
    s.nodeId = firstObjString(j, {"nodeId", "node_id"});
    s.modelId = firstObjString(j, {"modelId", "model_id", "model"});
    s.plugin = firstObjString(j, {"plugin", "source_plugin"});
    return s;
}

bool EventSource::empty() const
{
    return runtime.empty() && backend.empty() && precision.empty() && operatorType.empty() &&
           nodeId.empty() && modelId.empty() && plugin.empty();
}

json EventArtifact::toJson() const
{
    json j = {
        {"kind", kind},
        {"path", path},
    };
    if (!mimeType.empty()) j["mimeType"] = mimeType;
    if (sizeBytes > 0) j["sizeBytes"] = sizeBytes;
    if (!sha256.empty()) j["sha256"] = sha256;
    if (metadata.is_object() && !metadata.empty()) j["metadata"] = metadata;
    return j;
}

EventArtifact EventArtifact::fromJson(const json& j)
{
    EventArtifact a;
    if (!j.is_object()) return a;
    a.kind = firstObjString(j, {"kind", "type"});
    a.path = firstObjString(j, {"path", "uri", "file"});
    a.mimeType = firstObjString(j, {"mimeType", "mime_type", "contentType"});
    a.sizeBytes = objInt(j, "sizeBytes", objInt(j, "size_bytes", 0));
    a.sha256 = objString(j, "sha256");
    if (j.contains("metadata") && j["metadata"].is_object()) a.metadata = j["metadata"];
    return a;
}

json EventEnvelope::toJson() const
{
    json j = {
        {"schemaVersion", schemaVersion.empty() ? "1.0" : schemaVersion},
        {"id", id},
        {"eventType", eventType},
        {"category", category},
        {"kind", kind},
        {"severity", severity},
        {"label", label},
        {"subject", subject},
        {"confidence", confidence},
        {"objectCount", objectCount},
        {"unit", unit},
        {"groupKey", groupKey},
        {"deploymentId", deploymentId},
        {"pipelineId", pipelineId},
        {"pipelineVersion", pipelineVersion},
        {"workerId", workerId},
        {"frameId", frameId},
        {"streamId", streamId},
        {"nodeId", nodeId.empty() ? source.nodeId : nodeId},
        {"traceId", traceId},
        {"timestampMs", timestampMs},
        {"durationUs", durationUs},
        {"notify", notify},
        {"isHardExample", isHardExample},
        {"imageWidth", imageWidth},
        {"imageHeight", imageHeight},
        {"source", source.toJson()},
        {"tags", tags},
        {"payload", payload.is_null() ? json::object() : payload},
    };
    if (hasValue) j["value"] = value;
    json arts = json::array();
    for (const auto& a : artifacts) arts.push_back(a.toJson());
    j["artifacts"] = std::move(arts);
    return j;
}

EventEnvelope EventEnvelope::fromJson(const json& j)
{
    EventEnvelope e;
    if (!j.is_object()) return e;
    e.schemaVersion = firstObjString(j, {"schemaVersion", "schema_version"}, "1.0");
    e.id = objString(j, "id");
    e.eventType = firstObjString(j, {"eventType", "event_type", "type"});
    e.category = objString(j, "category");
    e.kind = objString(j, "kind");
    e.severity = normalizeEventSeverity(objString(j, "severity", "info"));
    e.label = objString(j, "label");
    e.subject = objString(j, "subject");
    e.confidence = objNumber(j, "confidence", 0.0);
    e.objectCount = clampInt(objInt(j, "objectCount", objInt(j, "object_count", 0)), 0, std::numeric_limits<int>::max());
    if (j.contains("value") && j["value"].is_number()) {
        e.hasValue = true;
        e.value = j["value"].get<double>();
    }
    e.unit = objString(j, "unit");
    e.groupKey = firstObjString(j, {"groupKey", "group_key"});
    e.deploymentId = firstObjString(j, {"deploymentId", "deployment_id"});
    e.pipelineId = firstObjString(j, {"pipelineId", "pipeline_id"});
    e.pipelineVersion = firstObjString(j, {"pipelineVersion", "pipeline_version"});
    e.workerId = firstObjString(j, {"workerId", "worker_id"});
    e.frameId = clampU64(objInt(j, "frameId", objInt(j, "frame_id", 0)));
    e.streamId = firstObjString(j, {"streamId", "stream_id"});
    e.nodeId = firstObjString(j, {"nodeId", "node_id"});
    e.traceId = firstObjString(j, {"traceId", "trace_id"});
    e.timestampMs = objInt(j, "timestampMs", objInt(j, "created_at_ms", 0));
    e.durationUs = objInt(j, "durationUs", objInt(j, "duration_us", 0));
    e.notify = objBool(j, "notify", true);
    e.isHardExample = objBool(j, "isHardExample", objBool(j, "is_hard_example", false));
    e.imageWidth = clampInt(objInt(j, "imageWidth", objInt(j, "image_width", 0)), 0, std::numeric_limits<int>::max());
    e.imageHeight = clampInt(objInt(j, "imageHeight", objInt(j, "image_height", 0)), 0, std::numeric_limits<int>::max());
    e.source = EventSource::fromJson(j);
    if (j.contains("source") && j["source"].is_object()) {
        EventSource nested = EventSource::fromJson(j["source"]);
        mergeSourceFallback(nested, e.source);
        e.source = std::move(nested);
    }
    if (e.nodeId.empty()) e.nodeId = e.source.nodeId;
    if (e.source.nodeId.empty()) e.source.nodeId = e.nodeId;
    if (j.contains("tags")) e.tags = objStringArray(j, "tags");
    if (j.contains("payload")) {
        e.payload = j["payload"];
    } else if (j.contains("payload_json")) {
        const std::string ps = objString(j, "payload_json");
        auto parsed = json::parse(ps, nullptr, false);
        e.payload = parsed.is_discarded() ? json::object() : parsed;
    } else {
        e.payload = json::object();
    }
    if (j.contains("artifacts") && j["artifacts"].is_array()) {
        for (const auto& a : j["artifacts"]) e.artifacts.push_back(EventArtifact::fromJson(a));
    }
    if (!e.eventType.empty()) {
        if (e.category.empty()) e.category = inferEventCategory(e.eventType);
    } else if (!e.kind.empty()) {
        e.eventType = canonicalEventTypeFromKind(e.kind, e.category);
        if (e.category.empty()) e.category = inferEventCategory(e.eventType);
    } else {
        e.eventType = "custom";
        if (e.category.empty()) e.category = "custom";
    }
    if (e.kind.empty()) e.kind = e.eventType;
    return e;
}

std::string normalizeEventSeverity(std::string_view raw, std::string_view fallback)
{
    const std::string s = lower(raw);
    if (s == "info" || s == "warning" || s == "critical") return s;
    if (s == "warn" || s == "medium" || s == "major") return "warning";
    if (s == "error" || s == "fatal" || s == "high" || s == "emergency") return "critical";
    if (s == "debug" || s == "notice" || s == "low" || s == "ok") return "info";
    return fallback.empty() ? std::string("info") : std::string(fallback);
}

int severityRank(std::string_view severity)
{
    const std::string s = normalizeEventSeverity(severity);
    if (s == "critical") return 3;
    if (s == "warning") return 2;
    return 1;
}

std::string inferEventCategory(std::string_view eventType, std::string_view fallback)
{
    const std::string s = lower(eventType);
    if (s.rfind("inference.", 0) == 0 || s.rfind("infer.", 0) == 0) return "inference";
    if (s.rfind("algorithm.", 0) == 0 || s.rfind("detection.", 0) == 0 ||
        s.rfind("segmentation.", 0) == 0) {
        return "algorithm";
    }
    if (s.rfind("quality.", 0) == 0) return "quality";
    if (s.rfind("rule.", 0) == 0) return "rule";
    if (s.rfind("system.", 0) == 0) return "system";
    return fallback.empty() ? std::string("custom") : std::string(fallback);
}

std::string canonicalEventTypeFromKind(std::string_view kind, std::string_view fallbackCategory)
{
    const std::string k = lower(kind);
    if (k.find('.') != std::string::npos) return k;
    if (k == "zone_intrusion") return "rule.zone_intrusion";
    if (k == "tripwire") return "rule.tripwire";
    if (k == "ng_judgement" || k == "judgement") return "quality.judgement";
    if (k == "defect") return "algorithm.defect";
    if (k == "hard_example") return "system.hard_example";
    if (k == "object_detected" || k == "detection" || k == "detected") {
        return fallbackCategory == "inference" ? "inference.detection" : "algorithm.detection";
    }
    if (k == "classification") return "inference.classification";
    if (k == "segmentation") return "inference.segmentation";
    if (k == "reconstruction") return "inference.reconstruction";
    if (k == "ocr") return "inference.ocr";
    if (k == "measurement") return "algorithm.measurement";
    if (k == "custom" || k.empty()) return "custom";
    return k;
}

EventEnvelope normalizeEventJson(const json& eventJson,
                                 const EventSource& sourceFallback,
                                 std::string_view defaultCategory)
{
    EventEnvelope e;
    if (!eventJson.is_object()) {
        e.eventType = "custom";
        e.category = defaultCategory.empty() ? "custom" : std::string(defaultCategory);
        e.kind = "custom";
        e.severity = "info";
        e.source = sourceFallback;
        return e;
    }
    e = EventEnvelope::fromJson(eventJson);
    if (e.category.empty()) {
        e.category = inferEventCategory(e.eventType, defaultCategory);
    }
    if (e.eventType == "custom" && !e.kind.empty() && e.kind != "custom") {
        e.eventType = canonicalEventTypeFromKind(e.kind, e.category);
        if (defaultCategory.empty()) e.category = inferEventCategory(e.eventType, e.category);
    }
    // Merge source fallbacks (node/operator/runtime) into explicit event source.
    mergeSourceFallback(e.source, sourceFallback);
    if (e.nodeId.empty()) e.nodeId = e.source.nodeId;
    if (e.subject.empty()) e.subject = e.label;
    if (e.groupKey.empty()) {
        e.groupKey = (e.source.nodeId.empty() ? e.source.operatorType : e.source.nodeId) + ":" +
                     e.eventType + ":" + (e.label.empty() ? e.subject : e.label);
    }
    // Preserve legacy explicit payload under event.payload; callers decide how
    // to combine it with frame annotations.
    if (!eventJson.contains("payload") && eventJson.contains("frame_payload")) {
        e.payload = eventJson["frame_payload"];
    }
    return e;
}

json makeEventJson(std::string_view eventType,
                   std::string_view label,
                   double confidence,
                   const EventSource& source,
                   json payload,
                   std::string_view severity,
                   int objectCount,
                   std::string_view subject)
{
    EventEnvelope e;
    e.eventType = eventType;
    e.category = inferEventCategory(eventType);
    e.kind = eventType;
    e.severity = normalizeEventSeverity(severity);
    e.label = label;
    e.subject = subject.empty() ? std::string(label) : std::string(subject);
    e.confidence = confidence;
    e.objectCount = objectCount;
    e.source = source;
    e.nodeId = source.nodeId;
    e.payload = std::move(payload);
    e.groupKey = (source.nodeId.empty() ? source.operatorType : source.nodeId) + ":" +
                 std::string(eventType) + ":" + e.subject;
    return e.toJson();
}

} // namespace framedag_core
