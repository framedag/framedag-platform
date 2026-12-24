// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "NodeEventProcessor.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <set>
#include <string_view>
#include <utility>

#include "DagExecutor.h"

namespace framedag_engine {

namespace {

using json = nlohmann::json;

json sliceFromCount(const json& after, size_t beforeSize)
{
    json added = json::array();
    if (!after.is_array()) return added;
    if (after.size() < beforeSize) return after;
    for (size_t i = beforeSize; i < after.size(); ++i) added.push_back(after[i]);
    return added;
}

size_t arrayCount(const json& j, const char* key)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_array()) return 0;
    return j[key].size();
}

std::string lowerCopy(std::string_view in)
{
    std::string s(in);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string fileBaseName(std::string_view path)
{
    const size_t slash = path.find_last_of("/\\");
    const std::string_view base =
        slash == std::string_view::npos ? path : path.substr(slash + 1);
    return std::string(base);
}

std::string deriveRuntimeFromOperatorType(std::string_view type)
{
    if (type.starts_with("ort.")) return "onnxruntime";
    if (type.starts_with("ov.")) return "openvino";
    if (type.starts_with("trt.")) return "tensorrt";
    if (type.starts_with("torch.")) return "libtorch";
    if (type.starts_with("python.")) return "python";
    if (type.starts_with("cv.")) return "opencv";
    if (type.starts_with("track.") || type.starts_with("rule.")) return "rule";
    if (type.starts_with("sink.")) return "system";
    return "";
}

std::string deriveBackendFromOperatorType(std::string_view type)
{
    if (type.starts_with("ort.")) return "cpu";
    if (type.starts_with("ov.")) return "cpu";
    if (type.starts_with("trt.")) return "cuda";
    if (type.starts_with("torch.")) return "libtorch";
    if (type.starts_with("python.")) return "python_sandbox";
    if (type.starts_with("cv.")) return "cpu";
    if (type.starts_with("track.") || type.starts_with("rule.")) return "cpp";
    if (type.starts_with("sink.")) return "cpp";
    return "";
}

bool eventPolicyAllows(const EventPolicySettings& p, const std::string& eventType)
{
    if (!p.autoEmit) return false;
    if (p.types.empty()) return true;
    const std::string et = lowerCopy(eventType);
    const size_t dot = et.find('.');
    const std::string suffix = dot == std::string::npos ? et : et.substr(dot + 1);
    for (const auto& t : p.types) {
        if (t == "all" || t == "*" || t == et || t == suffix) return true;
        if (!t.empty() && t.back() == '*' &&
            et.rfind(t.substr(0, t.size() - 1), 0) == 0) {
            return true;
        }
    }
    return false;
}

framedag_core::EventSource buildEventSource(const NodeInstance& ni, const json& newRuns)
{
    framedag_core::EventSource src;
    src.nodeId = ni.id;
    src.operatorType = ni.type;
    if (ni.config.contains("model_id") && ni.config["model_id"].is_string()) {
        src.modelId = ni.config["model_id"].get<std::string>();
    }
    if (src.modelId.empty() && ni.config.contains("model_path") &&
        ni.config["model_path"].is_string()) {
        src.modelId = fileBaseName(ni.config["model_path"].get<std::string>());
    }
    if (newRuns.is_array()) {
        for (auto it = newRuns.rbegin(); it != newRuns.rend(); ++it) {
            if (!it->is_object()) continue;
            const std::string op = it->value("operatorType", it->value("operator", ""));
            if (!op.empty() && op != ni.type) continue;
            src.runtime = it->value("runtime", "");
            src.backend = it->value("backend", "");
            src.precision = it->value("precision", "");
            if (it->contains("modelId") && (*it)["modelId"].is_string() &&
                !(*it)["modelId"].get<std::string>().empty()) {
                src.modelId = (*it)["modelId"].get<std::string>();
            }
            break;
        }
    }
    if (src.runtime.empty()) src.runtime = deriveRuntimeFromOperatorType(ni.type);
    if (src.backend.empty()) {
        const std::string cfgDevice = ni.config.value("device", ni.config.value("backend", ""));
        src.backend = cfgDevice.empty() ? deriveBackendFromOperatorType(ni.type) : cfgDevice;
    }
    if (src.precision.empty()) src.precision = ni.config.value("precision", ni.config.value("dtype", ""));
    return src;
}

framedag_core::EventArtifact makeFileArtifact(const std::string& kind,
                                              const std::string& path,
                                              const std::string& mimeType,
                                              const json& metadata = json::object())
{
    framedag_core::EventArtifact a;
    a.kind = kind;
    a.path = path;
    a.mimeType = mimeType;
    a.metadata = metadata;
    std::error_code ec;
    if (!path.empty() && std::filesystem::exists(path, ec) && !ec) {
        const auto size = std::filesystem::file_size(path, ec);
        if (!ec) a.sizeBytes = static_cast<int64_t>(size);
    }
    return a;
}

} // namespace

void processPluginNodeEvents(NodeInstance& ni,
                             const std::string& nodeId,
                             const std::string& nodeType,
                             const json& beforeAnnotations,
                             framedag_core::FramePacket& pkt,
                             std::vector<PendingFrameEvent>& pending,
                             bool& explicitHadHardExample,
                             int64_t durationUs,
                             const NodeEventContext& ctx)
{
    const size_t beforeEvents = arrayCount(beforeAnnotations, "events");
    const size_t beforeDetections = arrayCount(beforeAnnotations, "detections");
    const size_t beforeClassifications = arrayCount(beforeAnnotations, "classifications");
    const size_t beforeSegmentations = arrayCount(beforeAnnotations, "segmentations");
    const size_t beforeMeasurements = arrayCount(beforeAnnotations, "measurements");
    const size_t beforeOcr = arrayCount(beforeAnnotations, "ocr");
    const size_t beforeRuns = arrayCount(beforeAnnotations, "inference_runs");
    const bool hadJudgementBefore = beforeAnnotations.contains("judgement");
    const json judgementBefore =
        hadJudgementBefore ? beforeAnnotations["judgement"] : json::object();
    const bool hadReconstructionBefore = beforeAnnotations.contains("reconstruction") &&
                                          beforeAnnotations["reconstruction"].is_object();
    if (!pkt.annotations.is_object()) pkt.annotations = json::object();
    if (!pkt.annotations.contains("events") || !pkt.annotations["events"].is_array()) {
        pkt.annotations["events"] = json::array();
    }
    const int64_t durUs = durationUs;
    const int64_t packetTs = ctx.packetTs;
    const bool alertsOn = ctx.alertsOn;
    auto fillContext = [&](framedag_core::EventEnvelope& env, int64_t duration) {
        env.deploymentId = ctx.deploymentId;
        env.pipelineId = ctx.pipelineId;
        env.pipelineVersion = ctx.pipelineVersion;
        env.workerId = ctx.workerId;
        env.frameId = pkt.frameId;
        env.streamId = pkt.streamId;
        env.timestampMs = packetTs;
        env.durationUs = duration;
        env.imageWidth = pkt.image.width();
        env.imageHeight = pkt.image.height();
        if (env.schemaVersion.empty()) env.schemaVersion = "1.0";
        if (env.nodeId.empty()) env.nodeId = env.source.nodeId;
        if (env.source.nodeId.empty()) env.source.nodeId = env.nodeId;
    };

        const json newRuns = sliceFromCount(
            pkt.annotations.contains("inference_runs") ? pkt.annotations["inference_runs"]
                                                       : json::array(),
            beforeRuns);
        const framedag_core::EventSource source = buildEventSource(ni, newRuns);
        std::set<std::string> explicitEventTypes;

        // ---- 1. Explicit events emitted by the operator ----
        const json newEvents = sliceFromCount(pkt.annotations["events"], beforeEvents);
        for (const auto& evj : newEvents) {
            if (!evj.is_object()) continue;
            const bool canonical = evj.contains("schemaVersion") || evj.contains("eventType") ||
                                   evj.contains("event_type");
            framedag_core::EventEnvelope env =
                framedag_core::normalizeEventJson(evj, source, "");
            if (canonical) {
                if (env.payload.is_null()) env.payload = json::object();
                env.notify = env.notify && alertsOn;
            } else {
                json framePayload = pkt.annotations;
                if (framePayload.is_object()) {
                    framePayload.erase("events");
                    framePayload.erase("inference_runs");
                    framePayload.erase("node_timings_us");
                    if (evj.contains("payload")) framePayload["eventPayload"] = evj["payload"];
                }
                env.payload = std::move(framePayload);
                env.notify = alertsOn;
            }
            env.isHardExample = pkt.annotations.value("hard_example", false);
            fillContext(env, durUs);
            explicitEventTypes.insert(env.eventType);
            if (env.isHardExample || env.eventType == "system.hard_example") {
                explicitHadHardExample = true;
            }
            // Legacy explicit alert events keep the alert-gate behavior to
            // preserve policy/cascade semantics. Canonical operator events are
            // still recorded for analytics while notify is gated by alertsOn.
            if (alertsOn || canonical) {
                pending.push_back({std::move(env), true});
            }
        }

        // ---- 2. Derived events from structured algorithm/inference outputs ----
        const EventPolicySettings& pol = ni.eventPolicy;
        auto emitDerived = [&](framedag_core::EventEnvelope env,
                               const std::string& eventType,
                               const json& signature,
                               bool forceStateChangeOnly) {
            if (!eventPolicyAllows(pol, eventType)) return;
            if (env.groupKey.empty()) {
                env.groupKey = nodeId + ":" + eventType + ":" + (env.subject.empty() ? env.label
                                                                                      : env.subject);
            }
            const std::string throttleKey = eventType + "|" + env.groupKey;
            EventThrottleState& th = ni.eventThrottle[throttleKey];
            const std::string sig = signature.is_null() ? std::string("{}") : signature.dump();
            if (th.lastEmitMs > 0) {
                if (sig == th.lastSignature) {
                    if (pol.stateChangeOnly || forceStateChangeOnly) return;
                    if (pol.minIntervalMs > 0 && packetTs - th.lastEmitMs < pol.minIntervalMs) {
                        return;
                    }
                } else if (pol.minIntervalMs > 0 &&
                           packetTs - th.lastEmitMs < pol.minIntervalMs) {
                    return;
                }
            }
            th.lastEmitMs = packetTs;
            th.lastSignature = sig;
            env.eventType = eventType;
            if (env.category.empty()) env.category = framedag_core::inferEventCategory(eventType);
            if (env.kind.empty()) env.kind = eventType;
            env.severity = framedag_core::normalizeEventSeverity(env.severity, "info");
            env.notify = pol.notify && alertsOn;
            env.isHardExample = false;
            fillContext(env, durUs);
            pkt.annotations["events"].push_back(env.toJson());
            pending.push_back({std::move(env), pol.includeSnapshot});
        };

        auto nodeIsInference = [&]() {
            return source.runtime == "onnxruntime" || source.runtime == "openvino" ||
                   source.runtime == "tensorrt" || source.runtime == "python" ||
                   source.runtime == "vggt" || source.runtime == "sam" ||
                   source.runtime == "libtorch" ||
                   nodeType.rfind("ort.", 0) == 0 ||
                   nodeType.rfind("torch.", 0) == 0 ||
                   nodeType.rfind("ov.", 0) == 0 ||
                   nodeType.rfind("trt.", 0) == 0 ||
                   nodeType.rfind("python.", 0) == 0;
        };

        // 2a. Detections (inference frameworks or classic CV / Python algorithms)
        {
            const json newDets =
                sliceFromCount(pkt.annotations.contains("detections")
                                   ? pkt.annotations["detections"]
                                   : json::array(),
                               beforeDetections);
            json filtered = json::array();
            std::map<std::string, int> labelCounts;
            double maxScore = 0.0;
            for (const auto& d : newDets) {
                if (!d.is_object()) continue;
                const double score = d.value("score", 0.0);
                if (score < pol.minConfidence) continue;
                filtered.push_back(d);
                const std::string lbl = d.value("label", "object");
                labelCounts[lbl] += 1;
                maxScore = std::max(maxScore, score);
            }
            if (!filtered.empty()) {
                const bool inferNode = nodeIsInference();
                const std::string evType =
                    inferNode ? "inference.detection" : "algorithm.detection";
                if (eventPolicyAllows(pol, evType) && !explicitEventTypes.count(evType)) {
                    std::string topLabel = "object";
                    int topCount = -1;
                    for (const auto& [lbl, cnt] : labelCounts) {
                        if (cnt > topCount) {
                            topCount = cnt;
                            topLabel = lbl;
                        }
                    }
                    json limited = json::array();
                    const size_t limit = pol.maxPayloadItems > 0
                                             ? static_cast<size_t>(pol.maxPayloadItems)
                                             : filtered.size();
                    for (size_t i = 0; i < filtered.size() && i < limit; ++i) {
                        limited.push_back(filtered[i]);
                    }
                    json labels = json::array();
                    for (const auto& [lbl, _] : labelCounts) labels.push_back(lbl);
                    framedag_core::EventEnvelope env;
                    env.eventType = evType;
                    env.category = framedag_core::inferEventCategory(evType);
                    env.kind = "object_detected";
                    env.severity = pol.severity;
                    env.label = pol.label.empty() ? topLabel : pol.label;
                    env.subject = topLabel;
                    env.confidence = maxScore;
                    env.objectCount = static_cast<int>(filtered.size());
                    env.groupKey = nodeId + ":" + evType + ":" + topLabel;
                    env.source = source;
                    env.tags = {"detection"};
                    for (const auto& [lbl, _] : labelCounts) env.tags.push_back(lbl);
                    if (!source.runtime.empty()) env.tags.push_back(source.runtime);
                    env.payload = {
                        {"detections", limited},
                        {"labels", labels},
                        {"objectCount", filtered.size()},
                        {"maxScore", std::round(maxScore * 10000.0) / 10000.0},
                    };
                    json sig = {
                        {"labels", labels},
                        {"count", filtered.size()},
                        {"maxScore", std::round(maxScore * 100.0) / 100.0},
                    };
                    emitDerived(std::move(env), evType, sig, false);
                }
            }
        }

        // 2b. Classifications
        {
            const json newCls =
                sliceFromCount(pkt.annotations.contains("classifications")
                                   ? pkt.annotations["classifications"]
                                   : json::array(),
                               beforeClassifications);
            json filtered = json::array();
            double bestScore = 0.0;
            std::string bestLabel = "unknown";
            for (const auto& c : newCls) {
                if (!c.is_object()) continue;
                const double score = c.value("score", 0.0);
                if (score < pol.minConfidence) continue;
                filtered.push_back(c);
                if (filtered.size() == 1 || score > bestScore) {
                    bestScore = score;
                    bestLabel = c.value("label", "unknown");
                }
            }
            const std::string evType = "inference.classification";
            if (!filtered.empty() && eventPolicyAllows(pol, evType) &&
                !explicitEventTypes.count(evType)) {
                framedag_core::EventEnvelope env;
                env.eventType = evType;
                env.category = "inference";
                env.kind = "classification";
                env.severity = pol.severity;
                env.label = pol.label.empty() ? bestLabel : pol.label;
                env.subject = bestLabel;
                env.confidence = bestScore;
                env.objectCount = static_cast<int>(filtered.size());
                env.groupKey = nodeId + ":" + evType + ":" + bestLabel;
                env.source = source;
                env.tags = {"classification", bestLabel};
                env.payload = {{"classifications", filtered}};
                json sig = {{"label", bestLabel},
                            {"score", std::round(bestScore * 100.0) / 100.0},
                            {"count", filtered.size()}};
                emitDerived(std::move(env), evType, sig, false);
            }
        }

        // 2c. Segmentations (SAM & other mask algorithms)
        {
            const json newSegs =
                sliceFromCount(pkt.annotations.contains("segmentations")
                                   ? pkt.annotations["segmentations"]
                                   : json::array(),
                               beforeSegmentations);
            const std::string evType = "inference.segmentation";
            if (!newSegs.empty() && eventPolicyAllows(pol, evType) &&
                !explicitEventTypes.count(evType)) {
                json summaries = json::array();
                std::vector<framedag_core::EventArtifact> artifacts;
                double bestScore = 0.0;
                std::string topLabel = "object";
                int64_t totalArea = 0;
                json labels = json::array();
                std::set<std::string> seenLabels;
                for (const auto& s : newSegs) {
                    if (!s.is_object()) continue;
                    if (summaries.size() >= static_cast<size_t>(std::max(1, pol.maxPayloadItems))) {
                        break;
                    }
                    const std::string lbl = s.value("label", "object");
                    if (seenLabels.insert(lbl).second) labels.push_back(lbl);
                    const double score = s.value("score", 0.0);
                    if (score >= bestScore) {
                        bestScore = score;
                        topLabel = lbl;
                    }
                    totalArea += static_cast<int64_t>(s.value("area", 0));
                    json sum = {
                        {"id", s.value("id", "")},
                        {"label", lbl},
                        {"score", score},
                        {"area", s.value("area", 0)},
                        {"bbox", s.value("bbox", json::array())},
                        {"backend", s.value("backend", "")},
                        {"model", s.value("model", "")},
                    };
                    if (s.contains("mask_path")) sum["mask_path"] = s["mask_path"];
                    summaries.push_back(sum);
                    if (s.contains("mask_path") && s["mask_path"].is_string() &&
                        !s["mask_path"].get<std::string>().empty()) {
                        artifacts.push_back(makeFileArtifact(
                            "mask", s["mask_path"].get<std::string>(), "image/png",
                            {{"label", lbl}}));
                    }
                }
                framedag_core::EventEnvelope env;
                env.eventType = evType;
                env.category = "inference";
                env.kind = "segmentation";
                env.severity = pol.severity;
                env.label = pol.label.empty() ? topLabel : pol.label;
                env.subject = topLabel;
                env.confidence = bestScore;
                env.objectCount = static_cast<int>(newSegs.size());
                env.hasValue = true;
                env.value = static_cast<double>(totalArea);
                env.unit = "px";
                env.groupKey = nodeId + ":" + evType + ":" + topLabel;
                env.source = source;
                env.tags = {"segmentation"};
                for (const auto& l : labels) env.tags.push_back(l.get<std::string>());
                env.artifacts = std::move(artifacts);
                env.payload = {
                    {"segmentations", summaries},
                    {"labels", labels},
                    {"objectCount", newSegs.size()},
                    {"totalArea", totalArea},
                };
                json sig = {{"labels", labels},
                            {"count", newSegs.size()},
                            {"totalArea", totalArea},
                            {"score", std::round(bestScore * 100.0) / 100.0}};
                emitDerived(std::move(env), evType, sig, false);
            }
        }

        // 2d. 3D reconstruction (VGGT and similar geometric foundation models)
        {
            const bool hasRecon = pkt.annotations.contains("reconstruction") &&
                                  pkt.annotations["reconstruction"].is_object();
            const std::string evType = "inference.reconstruction";
            if (!hadReconstructionBefore && hasRecon && eventPolicyAllows(pol, evType) &&
                !explicitEventTypes.count(evType)) {
                const auto& recon = pkt.annotations["reconstruction"];
                const auto& pc = recon.contains("point_cloud") && recon["point_cloud"].is_object()
                                     ? recon["point_cloud"]
                                     : json::object();
                framedag_core::EventEnvelope env;
                env.eventType = evType;
                env.category = "inference";
                env.kind = "reconstruction";
                env.severity = pol.severity;
                env.label = pol.label.empty() ? "3d_reconstruction" : pol.label;
                env.subject = "multi_view_reconstruction";
                env.confidence = 1.0;
                env.objectCount = recon.value("frame_count", 0);
                env.hasValue = true;
                env.value = pc.value("sampled_points", 0.0);
                env.unit = "points";
                env.groupKey = nodeId + ":" + evType + ":" +
                               std::to_string(recon.value("frame_ids", json::array()).empty()
                                                  ? 0
                                                  : recon["frame_ids"][0].get<int64_t>());
                env.source = source;
                if (env.source.backend.empty()) env.source.backend = recon.value("device", "");
                if (env.source.precision.empty()) env.source.precision = recon.value("dtype", "");
                if (env.source.modelId.empty()) env.source.modelId = recon.value("model", "");
                env.tags = {"reconstruction", "3d", "multi_view"};
                if (pc.contains("path") && pc["path"].is_string() &&
                    !pc["path"].get<std::string>().empty()) {
                    env.artifacts.push_back(makeFileArtifact(
                        "point_cloud", pc["path"].get<std::string>(), "application/x-ply",
                        {{"sampled_points", pc.value("sampled_points", 0)}}));
                }
                if (pc.contains("glb_path") && pc["glb_path"].is_string() &&
                    !pc["glb_path"].get<std::string>().empty()) {
                    env.artifacts.push_back(makeFileArtifact(
                        "glb", pc["glb_path"].get<std::string>(), "model/gltf-binary",
                        {{"sampled_points", pc.value("sampled_points", 0)}}));
                }
                if (recon.contains("camera_poses") && recon["camera_poses"].is_object()) {
                    const auto& cam = recon["camera_poses"];
                    if (cam.contains("path") && cam["path"].is_string() &&
                        !cam["path"].get<std::string>().empty()) {
                        env.artifacts.push_back(makeFileArtifact(
                            "camera_poses", cam["path"].get<std::string>(),
                            "application/json",
                            {{"frame_count", cam.value("frame_count", 0)}}));
                    }
                }
                env.payload = {
                    {"reconstruction", recon},
                };
                json sig = {{"frame_count", recon.value("frame_count", 0)},
                            {"frame_ids", recon.value("frame_ids", json::array())},
                            {"sampled_points", pc.value("sampled_points", 0)}};
                emitDerived(std::move(env), evType, sig, false);
            }
        }

        // 2e. Measurements aggregation
        {
            const json newMeas =
                sliceFromCount(pkt.annotations.contains("measurements")
                                   ? pkt.annotations["measurements"]
                                   : json::array(),
                               beforeMeasurements);
            const std::string evType = "algorithm.measurement";
            if (!newMeas.empty() && eventPolicyAllows(pol, evType) &&
                !explicitEventTypes.count(evType)) {
                int failed = 0;
                std::string firstName = "measurement";
                json sigArr = json::array();
                for (size_t i = 0; i < newMeas.size(); ++i) {
                    if (!newMeas[i].is_object()) continue;
                    if (i == 0) firstName = newMeas[i].value("name", firstName);
                    const bool pass = newMeas[i].value("pass", true);
                    if (!pass) ++failed;
                    sigArr.push_back({{"n", newMeas[i].value("name", "")},
                                      {"v", std::round(newMeas[i].value("value", 0.0) * 100.0) / 100.0},
                                      {"p", pass}});
                }
                framedag_core::EventEnvelope env;
                env.eventType = evType;
                env.category = "algorithm";
                env.kind = "measurement";
                env.severity = (failed > 0 && pol.severity == "info") ? "warning" : pol.severity;
                env.label = pol.label.empty() ? firstName : pol.label;
                env.subject = firstName;
                env.confidence = 1.0;
                env.objectCount = static_cast<int>(newMeas.size());
                env.hasValue = true;
                env.value = static_cast<double>(failed);
                env.unit = "failures";
                env.groupKey = nodeId + ":" + evType + ":" + firstName;
                env.source = source;
                env.tags = failed > 0 ? std::vector<std::string>{"measurement", "failed"}
                                      : std::vector<std::string>{"measurement", "passed"};
                env.payload = {
                    {"measurements", newMeas},
                    {"count", newMeas.size()},
                    {"failed", failed},
                    {"passed", failed == 0},
                };
                json sig = {{"failed", failed}, {"items", sigArr}};
                emitDerived(std::move(env), evType, sig, false);
            }
        }

        // 2f. Quality judgement (OK/NG) - emit on state change
        {
            const bool hasJudgement = pkt.annotations.contains("judgement") &&
                                      pkt.annotations["judgement"].is_object();
            const json judgementAfter =
                hasJudgement ? pkt.annotations["judgement"] : json::object();
            const std::string evType = "quality.judgement";
            if (hasJudgement && judgementAfter != judgementBefore &&
                eventPolicyAllows(pol, evType) && !explicitEventTypes.count(evType)) {
                const bool ok = judgementAfter.value("ok", judgementAfter.value("pass", true));
                const std::string reason = judgementAfter.value("reason", "");
                framedag_core::EventEnvelope env;
                env.eventType = evType;
                env.category = "quality";
                env.kind = "ng_judgement";
                env.severity = ok ? pol.severity : "critical";
                env.label = pol.label.empty() ? (ok ? "OK" : "NG") : pol.label;
                env.subject = env.label;
                env.confidence = 1.0;
                env.groupKey = nodeId + ":" + evType + ":" + env.label;
                env.source = source;
                env.tags = ok ? std::vector<std::string>{"quality", "ok"}
                              : std::vector<std::string>{"quality", "ng", reason};
                env.payload = {{"judgement", judgementAfter}, {"reason", reason}};
                json sig = {{"ok", ok}, {"reason", reason}};
                emitDerived(std::move(env), evType, sig, true);
            }
        }

        // 2g. OCR results
        {
            const json newOcr =
                sliceFromCount(pkt.annotations.contains("ocr") ? pkt.annotations["ocr"]
                                                               : json::array(),
                               beforeOcr);
            const std::string evType = "inference.ocr";
            if (!newOcr.empty() && eventPolicyAllows(pol, evType) &&
                !explicitEventTypes.count(evType)) {
                json texts = json::array();
                double maxScore = 0.0;
                for (const auto& o : newOcr) {
                    if (!o.is_object()) continue;
                    const std::string text = o.value("text", o.value("label", ""));
                    if (!text.empty()) texts.push_back(text);
                    maxScore = std::max(maxScore, o.value("score", o.value("confidence", 0.0)));
                }
                framedag_core::EventEnvelope env;
                env.eventType = evType;
                env.category = "inference";
                env.kind = "ocr";
                env.severity = pol.severity;
                env.label = pol.label.empty() ? (texts.empty() ? "ocr" : texts[0].get<std::string>())
                                             : pol.label;
                env.subject = env.label;
                env.confidence = maxScore;
                env.objectCount = static_cast<int>(newOcr.size());
                env.groupKey = nodeId + ":" + evType + ":" + env.label;
                env.source = source;
                env.tags = {"ocr"};
                env.payload = {{"ocr", newOcr}, {"texts", texts}};
                json sig = {{"texts", texts}, {"count", newOcr.size()}};
                emitDerived(std::move(env), evType, sig, false);
            }
        }
}

void emitHardExampleFallback(framedag_core::FramePacket& pkt,
                             std::vector<PendingFrameEvent>& pending,
                             bool& explicitHadHardExample,
                             const NodeEventContext& ctx)
{
    const bool alertsOn = ctx.alertsOn;
    if (alertsOn && pkt.annotations.value("hard_example", false) && !explicitHadHardExample) {
        framedag_core::EventEnvelope env;
        env.eventType = "system.hard_example";
        env.category = "system";
        env.kind = "hard_example";
        env.severity = "info";
        env.label = pkt.annotations.value("hard_example_reason", "low_confidence");
        env.subject = env.label;
        env.confidence = 0.0;
        if (pkt.annotations.contains("detections") && pkt.annotations["detections"].is_array()) {
            for (const auto& d : pkt.annotations["detections"]) {
                if (d.is_object()) env.confidence = std::max(env.confidence, d.value("score", 0.0));
            }
            env.objectCount = static_cast<int>(pkt.annotations["detections"].size());
        }
        env.source.runtime = "system";
        env.source.backend = "cpp";
        env.source.operatorType = "system.hard_example";
        env.groupKey = "system.hard_example:" + env.label;
        env.tags = {"hard_example"};
        env.isHardExample = true;
        env.notify = true;
        json framePayload = pkt.annotations;
        if (framePayload.is_object()) {
            framePayload.erase("events");
            framePayload.erase("inference_runs");
            framePayload.erase("node_timings_us");
        }
        env.payload = std::move(framePayload);
        env.deploymentId = ctx.deploymentId;
        env.pipelineId = ctx.pipelineId;
        env.pipelineVersion = ctx.pipelineVersion;
        env.workerId = ctx.workerId;
        env.frameId = pkt.frameId;
        env.streamId = pkt.streamId;
        env.timestampMs = ctx.packetTs;
        env.durationUs = 0;
        env.imageWidth = pkt.image.width();
        env.imageHeight = pkt.image.height();
        if (env.schemaVersion.empty()) env.schemaVersion = "1.0";
        if (env.nodeId.empty()) env.nodeId = env.source.nodeId;
        if (env.source.nodeId.empty()) env.source.nodeId = env.nodeId;
        pkt.annotations["events"].push_back(env.toJson());
        pending.push_back({std::move(env), true});
    }

}

} // namespace framedag_engine
