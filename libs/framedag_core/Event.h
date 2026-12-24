// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_EVENT_H_
#define FRAMEDAG_CORE_EVENT_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace framedag_core {

// Canonical event envelope v1 shared by inference backends, detection
// algorithms, Python sandbox operators and the control plane.
struct EventSource {
    std::string runtime;      // onnxruntime | openvino | tensorrt | python | opencv | rule | system
    std::string backend;      // cpu | cuda | npu | python_sandbox | ...
    std::string precision;    // fp32 | fp16 | int8 | ...
    std::string operatorType; // ort.yolo_detect | cv.threshold_contour | sam_segment_py ...
    std::string nodeId;       // DAG node id
    std::string modelId;
    std::string plugin;

    nlohmann::json toJson() const;
    static EventSource fromJson(const nlohmann::json& j);
    bool empty() const;
};

struct EventArtifact {
    std::string kind;  // snapshot | mask | point_cloud | overlay | json | ...
    std::string path;
    std::string mimeType;
    int64_t sizeBytes = 0;
    std::string sha256;
    nlohmann::json metadata = nlohmann::json::object();

    nlohmann::json toJson() const;
    static EventArtifact fromJson(const nlohmann::json& j);
};

struct EventEnvelope {
    std::string schemaVersion = "1.0";
    std::string id;
    std::string eventType = "custom";
    std::string category = "custom";
    std::string kind = "custom";
    std::string severity = "info";
    std::string label;
    std::string subject;
    double confidence = 0.0;
    int objectCount = 0;
    bool hasValue = false;
    double value = 0.0;
    std::string unit;
    std::string groupKey;
    std::string deploymentId;
    std::string pipelineId;
    std::string pipelineVersion;
    std::string workerId;
    uint64_t frameId = 0;
    std::string streamId;
    std::string nodeId;
    std::string traceId;
    int64_t timestampMs = 0;
    int64_t durationUs = 0;
    bool notify = true;
    bool isHardExample = false;
    int imageWidth = 0;
    int imageHeight = 0;
    EventSource source;
    std::vector<std::string> tags;
    nlohmann::json payload = nlohmann::json::object();
    std::vector<EventArtifact> artifacts;

    nlohmann::json toJson() const;
    static EventEnvelope fromJson(const nlohmann::json& j);
};

// Normalizes severity to info|warning|critical (defaults to info).
[[nodiscard]] std::string normalizeEventSeverity(std::string_view raw,
                                                 std::string_view fallback = "info");
[[nodiscard]] int severityRank(std::string_view severity);

// Infers category from an event type prefix (inference.*, algorithm.*, ...).
[[nodiscard]] std::string inferEventCategory(std::string_view eventType,
                                             std::string_view fallback = "custom");

// Maps legacy event kind values to canonical dotted event_type values.
[[nodiscard]] std::string canonicalEventTypeFromKind(
    std::string_view kind, std::string_view fallbackCategory = "");

// Normalizes an event object from annotations["events"] / Python SDK / API
// into the canonical envelope. Legacy {kind, severity, label, confidence,
// payload} objects are accepted.
EventEnvelope normalizeEventJson(const nlohmann::json& eventJson,
                                 const EventSource& sourceFallback = {},
                                 std::string_view defaultCategory = "");

// Convenience constructor for operator/algorithm derived events.
nlohmann::json makeEventJson(std::string_view eventType,
                             std::string_view label,
                             double confidence,
                             const EventSource& source = {},
                             nlohmann::json payload = nlohmann::json::object(),
                             std::string_view severity = "info",
                             int objectCount = 0,
                             std::string_view subject = "");

} // namespace framedag_core

#endif // FRAMEDAG_CORE_EVENT_H_
