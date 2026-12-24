// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "DagExecutor.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

#include <spdlog/spdlog.h>

#include "Event.h"
#include "MediaSource.h"

namespace framedag_engine {

namespace {

using json = nlohmann::json;

int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t nowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t msToNs(int64_t ms)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::milliseconds(ms))
        .count();
}

json mergePatch(json base, const json& patch)
{
    if (!patch.is_object()) return base;
    for (const auto& [k, v] : patch.items()) {
        base[k] = v;
    }
    return base;
}

void resolveModelPath(json& cfg, const std::unordered_map<std::string, std::string>& modelPaths)
{
    if (cfg.contains("model_id") && cfg["model_id"].is_string()) {
        const std::string mid = cfg["model_id"].get<std::string>();
        auto it = modelPaths.find(mid);
        if (it != modelPaths.end() && !it->second.empty()) {
            cfg["model_path"] = it->second;
        }
    }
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

std::string jsonStringValue(const json& j, std::string_view key, std::string fallback = {})
{
    if (!j.is_object()) return fallback;
    const auto it = j.find(std::string(key));
    if (it == j.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

void applyEventPolicyJson(EventPolicySettings& p, const json& j)
{
    if (!j.is_object()) return;
    if (j.contains("enabled") && j["enabled"].is_boolean()) p.autoEmit = j["enabled"].get<bool>();
    for (const char* k : {"auto_emit", "autoEmit", "emit_outputs", "emitOutputs"}) {
        if (j.contains(k) && j[k].is_boolean()) p.autoEmit = j[k].get<bool>();
    }
    for (const char* k : {"notify", "notify_external"}) {
        if (j.contains(k) && j[k].is_boolean()) p.notify = j[k].get<bool>();
    }
    for (const char* k : {"state_change_only", "stateChangeOnly"}) {
        if (j.contains(k) && j[k].is_boolean()) p.stateChangeOnly = j[k].get<bool>();
    }
    for (const char* k : {"include_snapshot", "includeSnapshot"}) {
        if (j.contains(k) && j[k].is_boolean()) p.includeSnapshot = j[k].get<bool>();
    }
    for (const char* k : {"min_confidence", "minConfidence"}) {
        if (j.contains(k) && j[k].is_number()) p.minConfidence = j[k].get<double>();
    }
    for (const char* k : {"min_interval_ms", "minIntervalMs"}) {
        if (j.contains(k) && j[k].is_number_integer()) {
            p.minIntervalMs = std::max<int64_t>(0, j[k].get<int64_t>());
        }
    }
    for (const char* k : {"max_payload_items", "maxPayloadItems"}) {
        if (j.contains(k) && j[k].is_number_integer()) {
            p.maxPayloadItems = std::clamp(j[k].get<int>(), 0, 10000);
        }
    }
    if (j.contains("severity") && j["severity"].is_string()) {
        p.severity = framedag_core::normalizeEventSeverity(j["severity"].get<std::string>(), "info");
    }
    if (j.contains("label") && j["label"].is_string()) p.label = j["label"].get<std::string>();
    if (j.contains("types") && j["types"].is_array()) {
        p.types.clear();
        for (const auto& t : j["types"]) {
            if (t.is_string()) p.types.push_back(lowerCopy(t.get<std::string>()));
        }
    }
    if (j.contains("event_types") && j["event_types"].is_array()) {
        p.types.clear();
        for (const auto& t : j["event_types"]) {
            if (t.is_string()) p.types.push_back(lowerCopy(t.get<std::string>()));
        }
    }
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

std::string deriveRuntimeFromOperatorType(std::string_view type)
{
    if (type.starts_with("ort.")) return "onnxruntime";
    if (type.starts_with("ov.")) return "openvino";
    if (type.starts_with("trt.")) return "tensorrt";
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
    if (type.starts_with("python.")) return "python_sandbox";
    if (type.starts_with("cv.")) return "cpu";
    if (type.starts_with("track.") || type.starts_with("rule.")) return "cpp";
    if (type.starts_with("sink.")) return "cpp";
    return "";
}

framedag_core::EventSource buildEventSource(const NodeInstance& ni, const json& newRuns)
{
    framedag_core::EventSource src;
    src.nodeId = ni.id;
    src.operatorType = ni.type;
    if (ni.config.contains("model_id") && ni.config["model_id"].is_string()) {
        src.modelId = ni.config["model_id"].get<std::string>();
    }
    if (src.modelId.empty() && ni.config.contains("model_path") && ni.config["model_path"].is_string()) {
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

framedag::common::FrameDAGEvent toProtoEvent(const framedag_core::EventEnvelope& ev,
                                             const std::vector<uint8_t>& snapshotJpeg,
                                             bool attachSnapshot)
{
    framedag::common::FrameDAGEvent out;
    out.set_id(ev.id);
    out.set_deployment_id(ev.deploymentId);
    out.set_pipeline_id(ev.pipelineId);
    out.set_worker_id(ev.workerId);
    out.set_kind(ev.kind.empty() ? ev.eventType : ev.kind);
    out.set_severity(ev.severity);
    out.set_label(ev.label);
    out.set_confidence(static_cast<float>(ev.confidence));
    out.set_payload_json(ev.payload.is_null() ? "{}" : ev.payload.dump());
    if (attachSnapshot && !snapshotJpeg.empty()) {
        out.set_snapshot_jpeg(snapshotJpeg.data(), snapshotJpeg.size());
    }
    out.set_timestamp_ms(ev.timestampMs);
    out.set_is_hard_example(ev.isHardExample);
    out.set_image_width(ev.imageWidth);
    out.set_image_height(ev.imageHeight);
    out.set_schema_version(ev.schemaVersion.empty() ? "1.0" : ev.schemaVersion);
    out.set_event_type(ev.eventType);
    out.set_category(ev.category);
    out.set_source_runtime(ev.source.runtime);
    out.set_source_backend(ev.source.backend);
    out.set_operator_type(ev.source.operatorType);
    out.set_node_id(ev.nodeId.empty() ? ev.source.nodeId : ev.nodeId);
    out.set_pipeline_version(ev.pipelineVersion);
    out.set_frame_id(ev.frameId);
    out.set_stream_id(ev.streamId);
    out.set_group_key(ev.groupKey);
    out.set_subject(ev.subject);
    out.set_object_count(ev.objectCount);
    out.set_value(ev.hasValue ? ev.value : 0.0);
    out.set_unit(ev.unit);
    out.set_tags_json(json(ev.tags).dump());
    for (const auto& a : ev.artifacts) {
        auto* pa = out.add_artifacts();
        pa->set_kind(a.kind);
        pa->set_path(a.path);
        pa->set_mime_type(a.mimeType);
        pa->set_size_bytes(a.sizeBytes);
        pa->set_sha256(a.sha256);
        pa->set_metadata_json(a.metadata.is_null() ? "{}" : a.metadata.dump());
    }
    out.set_model_id(ev.source.modelId);
    out.set_duration_us(ev.durationUs);
    out.set_trace_id(ev.traceId);
    out.set_notify(ev.notify);
    out.set_source_precision(ev.source.precision);
    return out;
}

} // namespace

DagExecutor::DagExecutor(std::string deploymentId,
                         std::string pipelineId,
                         std::string workerId,
                         framedag_core::PluginLoader* plugins,
                         EventCallback onEvent)
    : m_deploymentId(std::move(deploymentId))
    , m_pipelineId(std::move(pipelineId))
    , m_workerId(std::move(workerId))
    , m_plugins(plugins)
    , m_onEvent(std::move(onEvent))
{
}

DagExecutor::~DagExecutor()
{
    stop();
    // NodeInstance owns PluginOperatorHandle, which destroys plugin handles in
    // reverse order when m_nodes is cleared during member destruction.
}

bool DagExecutor::isVirtualSourceOrSink(const std::string& type)
{
    return type.rfind("source.", 0) == 0 || type == "sink.whip_preview" || type == "sink.event";
}

bool DagExecutor::init(const std::string& pipelineJson,
                       const std::unordered_map<std::string, std::string>& modelPaths,
                       std::string& errorOut)
{
    if (!framedag_core::DagSpec::parseAndValidate(std::string_view(pipelineJson),
                                                 m_spec,
                                                 errorOut)) {
        return false;
    }

    m_pipelineEventPolicy = EventPolicySettings{};
    applyEventPolicyJson(m_pipelineEventPolicy, m_spec.eventPolicy);
    m_pipelineVersion = m_spec.version;

    // Pipelines containing typed image/mask/value nodes use the pull-based
    // typed graph runtime. Existing plugin-only DAGs continue through the
    // native v1 execution path below (legacy plugins are still bridged as
    // Frame -> Frame nodes when mixed with typed nodes).
    bool usesTypedNodes = false;
    for (const auto& n : m_spec.nodes) {
        if (typed_graph::findBuiltInDescriptor(n.type) != nullptr) {
            usesTypedNodes = true;
            break;
        }
    }
    if (usesTypedNodes) {
        m_sourceType = "source.test_pattern";
        m_sourceConfig = json::object();
        for (const auto& n : m_spec.nodes) {
            if (n.type.rfind("source.", 0) == 0) {
                m_sourceType = n.type;
                m_sourceConfig = n.config;
                break;
            }
        }
        auto dagJson = json::parse(pipelineJson, nullptr, false);
        if (dagJson.is_discarded() || !dagJson.is_object()) {
            errorOut = "Invalid typed graph JSON object";
            return false;
        }
        m_typedGraph = std::make_unique<typed_graph::GraphRuntime>();
        if (!m_typedGraph->compile(dagJson, modelPaths, m_plugins, errorOut)) {
            m_typedGraph.reset();
            return false;
        }
        return true;
    }

    for (const auto& n : m_spec.nodes) {
        if (n.type.rfind("source.", 0) == 0) {
            m_sourceType = n.type;
            m_sourceConfig = n.config;
            continue;
        }
        if (isVirtualSourceOrSink(n.type)) {
            continue;
        }
        const auto* desc = m_plugins ? m_plugins->findOperator(n.type) : nullptr;
        if (!desc) {
            errorOut = "Operator not found in loaded plugins: " + n.type;
            return false;
        }
        auto ni = std::make_unique<NodeInstance>();
        ni->id = n.id;
        ni->type = n.type;
        ni->config = n.config;
        ni->eventPolicy = m_pipelineEventPolicy;
        if (ni->config.contains("event_policy")) {
            applyEventPolicyJson(ni->eventPolicy, ni->config["event_policy"]);
        }
        if (ni->config.contains("eventPolicy")) {
            applyEventPolicyJson(ni->eventPolicy, ni->config["eventPolicy"]);
        }
        if (ni->config.contains("emit_events")) {
            const auto& ee = ni->config["emit_events"];
            if (ee.is_boolean()) {
                ni->eventPolicy.autoEmit = ee.get<bool>();
            } else if (ee.is_object()) {
                applyEventPolicyJson(ni->eventPolicy, ee);
            }
        }
        resolveModelPath(ni->config, modelPaths);
        ni->op = PluginOperatorHandle(desc, desc->create ? desc->create() : nullptr);
        if (!ni->op.handle) {
            errorOut = "Failed to instantiate operator: " + n.type;
            return false;
        }
        if (desc->configure) {
            char errBuf[512] = {};
            const std::string cfgStr = ni->config.dump();
            if (desc->configure(ni->op.handle, cfgStr.c_str(), errBuf, sizeof(errBuf)) != 0) {
                errorOut = "Failed to configure node '" + n.id + "' (" + n.type + "): " +
                           (errBuf[0] ? std::string(errBuf) : "unknown error");
                return false;
            }
        }
        m_nodes[n.id] = std::move(ni);
    }
    return true;
}

void DagExecutor::bindStream(StreamHub* hub,
                             const std::string& streamId,
                             const StreamConfig* autoStartCfg)
{
    StreamBinding b;
    b.name = "frame";
    b.streamId = streamId;
    if (autoStartCfg) {
        b.hasAutoStart = true;
        b.autoStartCfg = *autoStartCfg;
    }
    bindStreams(hub, {b});
}

void DagExecutor::bindStreams(StreamHub* hub, const std::vector<StreamBinding>& bindings)
{
    std::vector<BoundStream> newInputs;
    newInputs.reserve(bindings.size());
    for (const auto& b : bindings) {
        if (b.streamId.empty()) continue;
        BoundStream bs;
        bs.name = b.name.empty() ? ("input" + std::to_string(newInputs.size())) : b.name;
        bs.streamId = b.streamId;
        bs.hasAutoStart = b.hasAutoStart;
        bs.autoStartCfg = b.autoStartCfg;
        newInputs.push_back(std::move(bs));
    }

    std::string newStreamId;
    json newSourceConfig = json::object();
    if (!newInputs.empty()) {
        newStreamId = newInputs.front().streamId;
        newSourceConfig["stream_id"] = newStreamId;
        if (newInputs.size() > 1) {
            json cfgInputs = json::array();
            for (const auto& bs : newInputs) {
                cfgInputs.push_back({{"name", bs.name}, {"stream_id", bs.streamId}});
            }
            newSourceConfig["inputs"] = std::move(cfgInputs);
        }
    }

    std::lock_guard<std::mutex> lock(m_bindingMutex);
    m_streamHub = hub;
    m_streamInputs = std::move(newInputs);
    m_hasAutoStartCfg = false;
    m_streamId = std::move(newStreamId);
    if (!m_streamInputs.empty()) {
        m_sourceType = "source.managed_stream";
        m_sourceConfig = std::move(newSourceConfig);
    }
}

void DagExecutor::ensureStreamBindingsFromSourceConfig()
{
    StreamHub* hub = nullptr;
    std::string sourceType;
    json sourceConfig = json::object();
    std::string streamId;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        if (!m_streamInputs.empty() || !m_streamHub) return;
        hub = m_streamHub;
        sourceType = m_sourceType;
        sourceConfig = m_sourceConfig;
        streamId = m_streamId;
    }
    if (sourceConfig.contains("inputs") && sourceConfig["inputs"].is_array()) {
        std::vector<StreamBinding> bindings;
        size_t idx = 0;
        for (const auto& item : sourceConfig["inputs"]) {
            if (!item.is_object()) {
                ++idx;
                continue;
            }
            const std::string sid = jsonStringValue(
                item, "stream_id", jsonStringValue(item, "streamId", ""));
            if (sid.empty()) {
                ++idx;
                continue;
            }
            StreamBinding b;
            b.name = jsonStringValue(item, "name", "input" + std::to_string(idx));
            b.streamId = sid;
            bindings.push_back(std::move(b));
            ++idx;
        }
        if (!bindings.empty()) {
            bindStreams(hub, bindings);
            return;
        }
    }
    std::string sid = streamId;
    if (sid.empty() && sourceType == "source.managed_stream") {
        sid = jsonStringValue(sourceConfig, "stream_id");
    }
    if (!sid.empty()) {
        StreamBinding b;
        b.name = "frame";
        b.streamId = sid;
        bindStreams(hub, {b});
    }
}

bool DagExecutor::enqueuePacket(framedag_core::FramePacket&& pkt, bool dropOldest)
{
    const size_t maxQ = static_cast<size_t>(std::max(1, m_spec.queueCapacity));
    std::unique_lock<std::mutex> lock(m_qMutex);
    if (dropOldest) {
        while (m_queue.size() >= maxQ) {
            m_queue.pop_front();
            m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        m_qNotFull.wait(lock, [this, maxQ] {
            return !m_running.load(std::memory_order_acquire) || m_queue.size() < maxQ;
        });
        if (!m_running.load(std::memory_order_acquire)) return false;
    }
    m_queue.push_back(std::move(pkt));
    m_qNotEmpty.notify_one();
    return true;
}

void DagExecutor::flushPreRollToQueue()
{
    StreamHub* hub = nullptr;
    std::vector<BoundStream> inputs;
    size_t maxQ = 1;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hub = m_streamHub;
        inputs = m_streamInputs;
        maxQ = static_cast<size_t>(std::max(1, m_spec.queueCapacity));
    }
    if (!hub || inputs.empty()) return;
    if (inputs.size() == 1) {
        const auto& in = inputs.front();
        auto pre = hub->copyPreRollFrames(in.streamId);
        for (const auto& hf : pre) {
            if (!hf.image || hf.image->empty()) continue;
            framedag_core::FramePacket pkt;
            pkt.frameId = hf.frameId;
            pkt.timestampNs = msToNs(hf.timestampMs);
            pkt.streamId = in.streamId;
            pkt.image = *hf.image;
            pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
            framedag_core::FrameInput fi;
            fi.name = in.name;
            fi.streamId = in.streamId;
            fi.frameId = hf.frameId;
            fi.timestampNs = pkt.timestampNs;
            fi.image = *hf.image;
            fi.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
            pkt.inputs.push_back(std::move(fi));
            {
                std::lock_guard<std::mutex> lock(m_qMutex);
                while (m_queue.size() >= maxQ + pre.size()) m_queue.pop_front();
                m_queue.push_back(std::move(pkt));
            }
        }
        m_qNotEmpty.notify_all();
        return;
    }
    // Multi-stream pre-roll: take the latest buffered frame from every input
    // and emit one barrier-synchronized multi-input packet.
    std::vector<HubFrame> latest;
    latest.reserve(inputs.size());
    for (const auto& in : inputs) {
        auto pre = hub->copyPreRollFrames(in.streamId);
        if (pre.empty()) return;
        latest.push_back(pre.back());
    }
    if (latest.empty() || !latest[0].image || latest[0].image->empty()) return;
    framedag_core::FramePacket pkt;
    pkt.frameId = latest[0].frameId;
    pkt.timestampNs = msToNs(latest[0].timestampMs);
    pkt.streamId = inputs.front().streamId;
    pkt.image = *latest[0].image;
    pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
    for (size_t i = 0; i < inputs.size(); ++i) {
        if (!latest[i].image || latest[i].image->empty()) continue;
        framedag_core::FrameInput fi;
        fi.name = inputs[i].name;
        fi.streamId = inputs[i].streamId;
        fi.frameId = latest[i].frameId;
        fi.timestampNs = msToNs(latest[i].timestampMs);
        fi.image = *latest[i].image;
        fi.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        pkt.inputs.push_back(std::move(fi));
    }
    {
        std::lock_guard<std::mutex> lock(m_qMutex);
        while (m_queue.size() >= maxQ) {
            m_queue.pop_front();
            m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
        }
        m_queue.push_back(std::move(pkt));
    }
    m_qNotEmpty.notify_all();
}

void DagExecutor::setActivation(const ActivationUpdate& upd)
{
    const bool wasActive = m_active.exchange(upd.active, std::memory_order_acq_rel);
    m_alertEnabled.store(upd.alertEnabled, std::memory_order_release);
    if (upd.targetFps > 0) {
        m_targetFps.store(upd.targetFps, std::memory_order_release);
        std::vector<std::shared_ptr<StreamSubscriber>> subscribers;
        {
            std::lock_guard<std::mutex> lock(m_bindingMutex);
            for (const auto& in : m_streamInputs) {
                if (in.subscriber) subscribers.push_back(in.subscriber);
            }
        }
        for (const auto& sub : subscribers) sub->setTargetFps(upd.targetFps);
    }
    {
        std::lock_guard<std::mutex> lock(m_actMutex);
        m_activationState = upd.activationState.empty() ? (upd.active ? "ACTIVE" : "STANDBY")
                                                        : upd.activationState;
        m_activationReason = upd.reason;
    }
    m_motionDetector.configure(upd.motion);

    // Queue pre-roll flushing to the process thread; gRPC activation threads
    // must not touch m_streamInputs/m_spec or the frame queue directly.
    if (upd.flushPreRoll && !wasActive && upd.active) {
        bool hasHub = false;
        {
            std::lock_guard<std::mutex> lock(m_bindingMutex);
            hasHub = m_streamHub != nullptr;
        }
        if (hasHub) {
            {
                std::lock_guard<std::mutex> lock(m_qMutex);
                m_flushPreRollRequested = true;
            }
            m_qNotEmpty.notify_all();
        }
    }
}

bool DagExecutor::start(std::string& errorOut)
{
    if (m_running.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        if (m_streamId.empty() && m_sourceType == "source.managed_stream") {
            m_streamId = jsonStringValue(m_sourceConfig, "stream_id");
        }
    }
    ensureStreamBindingsFromSourceConfig();

    bool hasStreamInputs = false;
    StreamHub* hub = nullptr;
    std::string streamId;
    std::string sourceType;
    json sourceConfig = json::object();
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hasStreamInputs = !m_streamInputs.empty();
        hub = m_streamHub;
        streamId = m_streamId;
        sourceType = m_sourceType;
        sourceConfig = m_sourceConfig;
    }
    if (!hasStreamInputs && (!hub || streamId.empty())) {
        // Validate inline media source opens cleanly before starting threads
        MediaSource probe;
        if (!probe.configure(sourceType, sourceConfig, errorOut)) {
            m_running.store(false, std::memory_order_release);
            return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_qMutex);
        m_queue.clear();
        // Preserve a pre-roll flush request queued before start() (e.g. from
        // initial activation) so the process thread services it immediately.
    }
    m_processThread = std::jthread([this](std::stop_token st) { processLoop(std::move(st)); });
    m_sourceThread = std::jthread([this](std::stop_token st) { sourceLoop(std::move(st)); });
    return true;
}

void DagExecutor::stop()
{
    if (!m_running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (m_sourceThread.joinable()) m_sourceThread.request_stop();
    if (m_processThread.joinable()) m_processThread.request_stop();

    // 1. Close/unsubscribe all current subscribers so blocked pops wake up.
    StreamHub* hub = nullptr;
    std::vector<std::shared_ptr<StreamSubscriber>> subscribers;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hub = m_streamHub;
        for (const auto& in : m_streamInputs) {
            if (in.subscriber) subscribers.push_back(in.subscriber);
        }
    }
    if (hub) {
        for (const auto& sub : subscribers) hub->unsubscribe(sub);
    }

    m_qNotEmpty.notify_all();
    m_qNotFull.notify_all();

    // 2. Join source/process threads before releasing shared subscriber refs.
    if (m_sourceThread.joinable()) m_sourceThread.join();
    if (m_processThread.joinable()) m_processThread.join();

    // 3. Now it is safe to reset shared_ptrs.
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        for (auto& in : m_streamInputs) in.subscriber.reset();
    }
    {
        std::lock_guard<std::mutex> lock(m_qMutex);
        m_queue.clear();
        m_flushPreRollRequested = false;
    }
}

bool DagExecutor::updateNodeConfig(const std::string& nodeId,
                                   const std::string& patchJson,
                                   std::string& errorOut)
{
    if (m_typedGraph) {
        return m_typedGraph->updateNodeConfig(nodeId, patchJson, errorOut);
    }
    auto it = m_nodes.find(nodeId);
    if (it == m_nodes.end()) {
        errorOut = "Node not found or not configurable: " + nodeId;
        return false;
    }
    auto patch = json::parse(patchJson, nullptr, false);
    if (patch.is_discarded() || !patch.is_object()) {
        errorOut = "Invalid patch JSON";
        return false;
    }
    auto& ni = *it->second;
    std::lock_guard<std::mutex> lock(ni.mutex);
    if (!ni.op.desc || !ni.op.desc->hot_update) {
        errorOut = "Node does not support hot configuration updates: " + nodeId;
        return false;
    }
    const json merged = mergePatch(ni.config, patch);
    char errBuf[512] = {};
    const std::string mergedStr = merged.dump();
    if (ni.op.desc->hot_update(ni.op.handle, mergedStr.c_str(), errBuf, sizeof(errBuf)) != 0) {
        errorOut = errBuf[0] ? std::string(errBuf) : "hot_update failed";
        return false;
    }
    ni.config = merged;
    return true;
}

OverlaySnapshot DagExecutor::latestSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_snapMutex);
    return m_latest ? *m_latest : OverlaySnapshot{};
}

std::shared_ptr<const OverlaySnapshot> DagExecutor::latestSnapshotShared() const
{
    std::lock_guard<std::mutex> lock(m_snapMutex);
    return m_latest;
}

bool DagExecutor::latestSnapshotIfNewer(
    uint64_t sinceFrameId,
    std::shared_ptr<const OverlaySnapshot>& out) const
{
    std::lock_guard<std::mutex> lock(m_snapMutex);
    if (!m_latest || m_latest->frameId <= sinceFrameId) return false;
    out = m_latest;
    return true;
}

void DagExecutor::sourceLoop(std::stop_token st)
{
    using namespace std::chrono_literals;
    const size_t maxQ = static_cast<size_t>(std::max(1, m_spec.queueCapacity));
    const bool dropOldest = (m_spec.executionMode == "realtime_stream");
    const auto isRunning = [this, &st] {
        return m_running.load(std::memory_order_acquire) && !st.stop_requested();
    };
    const auto interruptibleSleep = [&](std::chrono::milliseconds total) {
        const auto deadline = std::chrono::steady_clock::now() + total;
        while (isRunning()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            std::this_thread::sleep_for(std::min(remaining, 50ms));
        }
    };

    auto makePacket = [](const std::string& name,
                         const std::string& streamId,
                         const HubFrame& hf) {
        framedag_core::FramePacket pkt;
        pkt.frameId = hf.frameId;
        pkt.timestampNs = msToNs(hf.timestampMs);
        pkt.streamId = streamId;
        pkt.image = *hf.image;
        pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        framedag_core::FrameInput fi;
        fi.name = name.empty() ? "frame" : name;
        fi.streamId = streamId;
        fi.frameId = hf.frameId;
        fi.timestampNs = pkt.timestampNs;
        fi.image = *hf.image;
        fi.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        pkt.inputs.push_back(std::move(fi));
        return pkt;
    };

    struct RuntimeInput {
        std::string name;
        std::string streamId;
        bool hasAutoStart = false;
        StreamConfig autoStartCfg;
        std::shared_ptr<StreamSubscriber> subscriber;
    };

    StreamHub* hub = nullptr;
    std::vector<RuntimeInput> inputs;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hub = m_streamHub;
        inputs.reserve(m_streamInputs.size());
        for (const auto& in : m_streamInputs) {
            inputs.push_back(RuntimeInput{
                .name = in.name,
                .streamId = in.streamId,
                .hasAutoStart = in.hasAutoStart,
                .autoStartCfg = in.autoStartCfg,
                .subscriber = nullptr,
            });
        }
    }

    if (hub && !inputs.empty()) {
        StreamSubscriberOptions opts;
        opts.targetFps = std::max(1, m_targetFps.load(std::memory_order_acquire));
        opts.queueCapacity = maxQ;
        opts.dropOldest = dropOldest;

        const auto cleanupSubscriptions = [&] {
            for (auto& in : inputs) {
                if (in.subscriber) {
                    hub->unsubscribe(in.subscriber);
                    in.subscriber.reset();
                }
            }
            std::lock_guard<std::mutex> lock(m_bindingMutex);
            for (auto& in : m_streamInputs) in.subscriber.reset();
        };

        for (size_t i = 0; i < inputs.size(); ++i) {
            auto& in = inputs[i];
            if (!isRunning()) {
                cleanupSubscriptions();
                return;
            }
            auto sub = hub->subscribe(
                in.streamId, opts, in.hasAutoStart ? &in.autoStartCfg : nullptr);
            if (!sub) {
                cleanupSubscriptions();
                return;
            }
            bool registered = false;
            {
                std::lock_guard<std::mutex> lock(m_bindingMutex);
                if (isRunning() && i < m_streamInputs.size()) {
                    m_streamInputs[i].subscriber = sub;
                    registered = true;
                }
            }
            if (!registered) {
                hub->unsubscribe(sub);
                cleanupSubscriptions();
                return;
            }
            in.subscriber = std::move(sub);
        }

        if (!isRunning()) return;

        if (inputs.size() == 1) {
            auto& in = inputs.front();
            while (isRunning()) {
                HubFrame hf;
                if (!in.subscriber->pop(hf, 150)) continue;
                if (!hf.image || hf.image->empty()) continue;
                if (!enqueuePacket(makePacket(in.name, in.streamId, hf), dropOldest)) break;
            }
            return;
        }

        // Multi-stream barrier sync: keep the latest pending frame per input
        // and emit one multi-input packet once every input has a fresh frame.
        const size_t n = inputs.size();
        std::vector<HubFrame> latest(n);
        std::vector<bool> hasFrame(n, false);
        while (isRunning()) {
            bool gotAny = false;
            for (size_t i = 0; i < n; ++i) {
                HubFrame hf;
                while (inputs[i].subscriber &&
                       inputs[i].subscriber->pop(hf, 0)) {
                    if (!hf.image || hf.image->empty()) continue;
                    if (hasFrame[i]) {
                        m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                    }
                    latest[i] = std::move(hf);
                    hasFrame[i] = true;
                    gotAny = true;
                }
            }
            bool all = true;
            for (size_t i = 0; i < n; ++i) {
                if (!hasFrame[i]) {
                    all = false;
                    break;
                }
            }
            if (!all) {
                if (!gotAny) {
                    interruptibleSleep(2ms);
                }
                continue;
            }
            framedag_core::FramePacket pkt;
            pkt.frameId = latest[0].frameId;
            pkt.timestampNs = msToNs(latest[0].timestampMs);
            pkt.streamId = inputs[0].streamId;
            pkt.image = *latest[0].image;
            pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
            pkt.inputs.reserve(n);
            for (size_t i = 0; i < n; ++i) {
                framedag_core::FrameInput fi;
                fi.name = inputs[i].name;
                fi.streamId = inputs[i].streamId;
                fi.frameId = latest[i].frameId;
                fi.timestampNs = msToNs(latest[i].timestampMs);
                fi.image = *latest[i].image;
                fi.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
                pkt.inputs.push_back(std::move(fi));
            }
            for (size_t i = 0; i < n; ++i) hasFrame[i] = false;
            if (!enqueuePacket(std::move(pkt), dropOldest)) break;
        }
        return;
    }

    std::string sourceType;
    json sourceConfig = json::object();
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        sourceType = m_sourceType;
        sourceConfig = m_sourceConfig;
    }
    MediaSource source;
    std::string err;
    if (!source.configure(sourceType, sourceConfig, err)) {
        return;
    }
    const int fps = std::max(1, source.targetFps());
    const auto interval = std::chrono::milliseconds(1000 / fps);

    while (isRunning()) {
        const auto t0 = std::chrono::steady_clock::now();
        framedag_core::FramePacket pkt;
        pkt.timestampNs = nowNs();
        pkt.streamId = m_deploymentId;
        pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        if (!source.nextFrame(pkt.image, pkt.frameId)) {
            if (sourceType == "source.video_or_rtsp" || sourceType == "source.rtsp") {
                interruptibleSleep(200ms);
                continue;
            }
            break;
        }
        framedag_core::FrameInput fi;
        fi.name = "frame";
        fi.streamId = m_deploymentId;
        fi.frameId = pkt.frameId;
        fi.timestampNs = pkt.timestampNs;
        fi.image = pkt.image;
        fi.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        pkt.inputs.push_back(std::move(fi));

        if (!enqueuePacket(std::move(pkt), dropOldest)) break;

        const auto elapsed = std::chrono::steady_clock::now() - t0;
        if (elapsed < interval) {
            interruptibleSleep(std::chrono::duration_cast<std::chrono::milliseconds>(interval - elapsed));
        }
    }
}

void DagExecutor::executeTypedPacket(
    framedag_core::FramePacket& pkt,
    std::vector<framedag::common::NodeDebugOutput>* debugOut,
    std::vector<framedag::common::FrameDAGEvent>* eventsOut)
{
    m_lastTypedError.clear();
    std::vector<typed_graph::DebugNodeResult> debug;
    std::string err;
    const bool ok = m_typedGraph &&
                    m_typedGraph->execute(pkt, debugOut ? &debug : nullptr, err);
    if (debugOut) {
        for (const auto& d : debug) {
            framedag::common::NodeDebugOutput out;
            out.set_node_id(d.nodeId);
            out.set_node_type(d.nodeType);
            out.set_duration_us(d.durationUs);
            if (!d.previewJpeg.empty()) {
                out.set_preview_jpeg(d.previewJpeg.data(), d.previewJpeg.size());
            }
            out.set_annotations_json(d.annotationsJson.empty() ? "{}" : d.annotationsJson);
            if (!d.error.empty()) out.set_error(d.error);
            for (const auto& p : d.ports) {
                auto* pp = out.add_ports();
                pp->set_port(p.port);
                pp->set_type(p.type);
                if (!p.previewJpeg.empty()) {
                    pp->set_preview_jpeg(p.previewJpeg.data(), p.previewJpeg.size());
                }
                pp->set_summary_json(p.summaryJson.empty() ? "{}" : p.summaryJson);
            }
            debugOut->push_back(std::move(out));
        }
    }
    if (!ok || !m_typedGraph) {
        m_lastTypedError = err.empty() ? "typed graph execution failed" : err;
        spdlog::warn("Deployment {} typed graph frame failed: {}", m_deploymentId,
                     m_lastTypedError);
        return;
    }

    json timings = pkt.annotations.value("node_timings_us", json::object());
    if (!pkt.annotations.contains("events") || !pkt.annotations["events"].is_array()) {
        pkt.annotations["events"] = json::array();
    }
    const int64_t packetTs = nowMs();
    const bool alertsOn = m_alertEnabled.load(std::memory_order_acquire);
    const std::vector<uint8_t> snapJpeg = pkt.image.encodeJpeg(78);
    std::string actState;
    std::string actReason;
    {
        std::lock_guard<std::mutex> lock(m_actMutex);
        actState = m_activationState;
        actReason = m_activationReason;
    }
    auto snap = std::make_shared<OverlaySnapshot>();
    snap->frameId = pkt.frameId;
    snap->timestampMs = packetTs;
    snap->width = pkt.image.width();
    snap->height = pkt.image.height();
    snap->fps = m_fps.load(std::memory_order_acquire);
    snap->droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);
    snap->jpeg = snapJpeg;
    snap->annotationsJson = pkt.annotations.dump();
    snap->nodeTimingsJson = timings.dump();
    snap->activationState = actState;
    snap->activationReason = actReason;
    snap->alertEnabled = alertsOn;
    std::lock_guard<std::mutex> lock(m_snapMutex);
    m_latest = std::move(snap);
    m_executedFrames.fetch_add(1, std::memory_order_relaxed);
    (void)eventsOut;
}

void DagExecutor::executePacket(framedag_core::FramePacket& pkt,
                                std::vector<framedag::common::NodeDebugOutput>* debugOut,
                                std::vector<framedag::common::FrameDAGEvent>* eventsOut)
{
    if (m_typedGraph) {
        executeTypedPacket(pkt, debugOut, eventsOut);
        return;
    }
    json timings = json::object();
    if (!pkt.annotations.is_object()) {
        pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
    }
    if (!pkt.annotations.contains("events") || !pkt.annotations["events"].is_array()) {
        pkt.annotations["events"] = json::array();
    }

    const bool alertsOn = m_alertEnabled.load(std::memory_order_acquire);
    const int64_t packetTs = nowMs();
    struct PendingEvent {
        framedag_core::EventEnvelope env;
        bool includeSnapshot = true;
    };
    std::vector<PendingEvent> pending;
    bool explicitHadHardExample = false;

    auto fillContext = [&](framedag_core::EventEnvelope& env, int64_t durationUs) {
        env.deploymentId = m_deploymentId;
        env.pipelineId = m_pipelineId;
        env.pipelineVersion = m_pipelineVersion;
        env.workerId = m_workerId;
        env.frameId = pkt.frameId;
        env.streamId = pkt.streamId;
        env.timestampMs = packetTs;
        env.durationUs = durationUs;
        env.imageWidth = pkt.image.width();
        env.imageHeight = pkt.image.height();
        if (env.schemaVersion.empty()) env.schemaVersion = "1.0";
        if (env.nodeId.empty()) env.nodeId = env.source.nodeId;
        if (env.source.nodeId.empty()) env.source.nodeId = env.nodeId;
    };

    for (const auto& nodeId : m_spec.topoOrder) {
        const auto* specNode = m_spec.findNode(nodeId);
        if (!specNode) continue;

        if (isVirtualSourceOrSink(specNode->type)) {
            if (debugOut) {
                framedag::common::NodeDebugOutput dbg;
                dbg.set_node_id(nodeId);
                dbg.set_node_type(specNode->type);
                dbg.set_duration_us(0);
                auto jpg = pkt.image.encodeJpeg(78);
                dbg.set_preview_jpeg(jpg.data(), jpg.size());
                dbg.set_annotations_json(pkt.annotations.dump());
                debugOut->push_back(std::move(dbg));
            }
            continue;
        }

        auto it = m_nodes.find(nodeId);
        if (it == m_nodes.end()) continue;
        auto& ni = *it->second;

        // Capture pre-node output sizes so we can attribute newly produced
        // detections/classifications/... to this node.
        const size_t beforeEvents = arrayCount(pkt.annotations, "events");
        const size_t beforeDetections = arrayCount(pkt.annotations, "detections");
        const size_t beforeClassifications = arrayCount(pkt.annotations, "classifications");
        const size_t beforeSegmentations = arrayCount(pkt.annotations, "segmentations");
        const size_t beforeMeasurements = arrayCount(pkt.annotations, "measurements");
        const size_t beforeOcr = arrayCount(pkt.annotations, "ocr");
        const size_t beforeRuns = arrayCount(pkt.annotations, "inference_runs");
        const bool hadJudgementBefore = pkt.annotations.contains("judgement");
        const json judgementBefore =
            hadJudgementBefore ? pkt.annotations["judgement"] : json::object();
        const bool hadReconstructionBefore = pkt.annotations.contains("reconstruction") &&
                                              pkt.annotations["reconstruction"].is_object();

        const auto t0 = std::chrono::steady_clock::now();
        std::string nodeErr;
        {
            std::lock_guard<std::mutex> lock(ni.mutex);
            FrameDAGFrameContext ctx{};
            ctx.frame_id = pkt.frameId;
            ctx.timestamp_ns = pkt.timestampNs;
            ctx.stream_id = pkt.streamId.c_str();
            ctx.image = pkt.image.view();
            const std::string inAnn = pkt.annotations.dump();
            ctx.annotations_json = inAnn.c_str();
            std::vector<FrameDAGInputView> inputViews;
            if (pkt.inputs.empty()) {
                FrameDAGInputView iv{};
                iv.name = "frame";
                iv.stream_id = pkt.streamId.c_str();
                iv.frame_id = pkt.frameId;
                iv.timestamp_ns = pkt.timestampNs;
                iv.image = pkt.image.view();
                iv.annotations_json = inAnn.c_str();
                inputViews.push_back(iv);
            } else {
                inputViews.reserve(pkt.inputs.size());
                for (const auto& fi : pkt.inputs) {
                    FrameDAGInputView iv{};
                    iv.name = fi.name.empty() ? "input" : fi.name.c_str();
                    iv.stream_id = fi.streamId.empty() ? pkt.streamId.c_str() : fi.streamId.c_str();
                    iv.frame_id = fi.frameId > 0 ? fi.frameId : pkt.frameId;
                    iv.timestamp_ns = fi.timestampNs != 0 ? fi.timestampNs : pkt.timestampNs;
                    iv.image = fi.image.view();
                    iv.annotations_json = inAnn.c_str();
                    inputViews.push_back(iv);
                }
            }
            ctx.inputs = inputViews.data();
            ctx.input_count = inputViews.size();

            char errBuf[512] = {};
            const int rc = ni.op.desc->process(ni.op.handle, &ctx, errBuf, sizeof(errBuf));
            if (rc != 0) {
                nodeErr = errBuf[0] ? std::string(errBuf) : "operator failed";
            } else {
                if (ctx.out_annotations_json) {
                    auto parsed = json::parse(ctx.out_annotations_json, nullptr, false);
                    if (!parsed.is_discarded() && parsed.is_object()) {
                        pkt.annotations = std::move(parsed);
                    }
                }
                if (ctx.out_image_data && ctx.out_width > 0 && ctx.out_height > 0) {
                    const bool packedFormat = ctx.out_format == FRAMEDAG_PIX_BGR8 ||
                                              ctx.out_format == FRAMEDAG_PIX_RGB8 ||
                                              ctx.out_format == FRAMEDAG_PIX_GRAY8;
                    const int expectedChannels =
                        packedFormat
                            ? framedag_core::ImageBuffer::channelsForFormat(ctx.out_format)
                            : 0;
                    const int64_t rowBytes64 =
                        packedFormat
                            ? static_cast<int64_t>(ctx.out_width) * expectedChannels
                            : 0;
                    const bool validLayout =
                        packedFormat && ctx.out_channels == expectedChannels && rowBytes64 > 0 &&
                        ctx.out_stride >= rowBytes64 && ctx.out_stride <= (1 << 30) &&
                        ctx.out_width <= 16384 && ctx.out_height <= 16384;
                    if (!validLayout) {
                        if (nodeErr.empty()) {
                            nodeErr = "operator returned invalid output image layout";
                        }
                    } else {
                        auto copied = framedag_core::ImageBuffer::allocateCpu(
                            ctx.out_width, ctx.out_height, ctx.out_format);
                        if (copied.empty()) {
                            if (nodeErr.empty()) {
                                nodeErr = "failed to allocate operator output image";
                            }
                        } else {
                            const size_t rowBytes = static_cast<size_t>(rowBytes64);
                            const size_t srcStride = static_cast<size_t>(ctx.out_stride);
                            for (int y = 0; y < ctx.out_height; ++y) {
                                std::copy_n(ctx.out_image_data + static_cast<size_t>(y) * srcStride,
                                            rowBytes,
                                            copied.data() +
                                                static_cast<size_t>(y) * copied.stride());
                            }
                            pkt.image = std::move(copied);
                            if (!pkt.inputs.empty()) pkt.inputs[0].image = pkt.image;
                        }
                    }
                }
            }
            if (ctx.release_output) {
                ctx.release_output(&ctx);
            }
        }
        if (!pkt.annotations.is_object()) {
            pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        }
        if (!pkt.annotations.contains("events") || !pkt.annotations["events"].is_array()) {
            pkt.annotations["events"] = json::array();
        }
        const int64_t durUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count();
        timings[nodeId] = durUs;
        pkt.annotations["node_timings_us"] = timings;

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
                   specNode->type.rfind("ort.", 0) == 0 ||
                   specNode->type.rfind("ov.", 0) == 0 ||
                   specNode->type.rfind("trt.", 0) == 0 ||
                   specNode->type.rfind("python.", 0) == 0;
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

        if (debugOut) {
            framedag::common::NodeDebugOutput dbg;
            dbg.set_node_id(nodeId);
            dbg.set_node_type(specNode->type);
            dbg.set_duration_us(durUs);
            auto jpg = pkt.image.encodeJpeg(78);
            dbg.set_preview_jpeg(jpg.data(), jpg.size());
            dbg.set_annotations_json(pkt.annotations.dump());
            if (!nodeErr.empty()) dbg.set_error(nodeErr);
            debugOut->push_back(std::move(dbg));
        }
    }

    // ---- 3. Hard-example event fallback (when no explicit event covered it) ----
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
        fillContext(env, 0);
        pkt.annotations["events"].push_back(env.toJson());
        pending.push_back({std::move(env), true});
    }

    const std::vector<uint8_t> snapJpeg = pkt.image.encodeJpeg(78);
    std::vector<framedag::common::FrameDAGEvent> frameEvents;
    for (const auto& pe : pending) {
        framedag::common::FrameDAGEvent ev = toProtoEvent(pe.env, snapJpeg, pe.includeSnapshot);
        if (eventsOut) eventsOut->push_back(ev);
        if (m_onEvent) m_onEvent(ev);
        frameEvents.push_back(std::move(ev));
    }

    std::string actState;
    std::string actReason;
    {
        std::lock_guard<std::mutex> lock(m_actMutex);
        actState = m_activationState;
        actReason = m_activationReason;
    }

    // Publish latest preview snapshot for WebSocket overlay stream
    {
        auto snap = std::make_shared<OverlaySnapshot>();
        snap->frameId = pkt.frameId;
        snap->timestampMs = nowMs();
        snap->width = pkt.image.width();
        snap->height = pkt.image.height();
        snap->fps = m_fps.load(std::memory_order_acquire);
        snap->droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);
        snap->jpeg = snapJpeg;
        snap->annotationsJson = pkt.annotations.dump();
        snap->nodeTimingsJson = timings.dump();
        snap->activationState = actState;
        snap->activationReason = actReason;
        snap->alertEnabled = alertsOn;
        snap->events = std::move(frameEvents);
        std::lock_guard<std::mutex> lock(m_snapMutex);
        m_latest = std::move(snap);
    }
    m_executedFrames.fetch_add(1, std::memory_order_relaxed);
}

void DagExecutor::processLoop(std::stop_token st)
{
    auto fpsWindowStart = std::chrono::steady_clock::now();
    uint64_t fpsFrames = 0;
    const auto isRunning = [this, &st] {
        return m_running.load(std::memory_order_acquire) && !st.stop_requested();
    };

    while (isRunning()) {
        framedag_core::FramePacket pkt;
        bool flushRequested = false;
        {
            std::unique_lock<std::mutex> lock(m_qMutex);
            m_qNotEmpty.wait(lock, [&] {
                return !isRunning() || !m_queue.empty() || m_flushPreRollRequested;
            });
            flushRequested = m_flushPreRollRequested;
            m_flushPreRollRequested = false;
            if (flushRequested && isRunning()) {
                lock.unlock();
                flushPreRollToQueue();
                continue;
            }
            if (!isRunning()) break;
            if (m_queue.empty()) continue;
            pkt = std::move(m_queue.front());
            m_queue.pop_front();
        }
        m_qNotFull.notify_all();

        bool runFrame = m_active.load(std::memory_order_acquire);
        std::string actState;
        std::string actReason;
        if (!runFrame && m_motionDetector.enabled()) {
            bool fresh = false;
            if (m_motionDetector.processFrame(pkt.image, nowMs(), fresh)) {
                runFrame = true;
                actState = "ACTIVE";
                actReason = "motion_detect";
            }
        }

        if (!runFrame) {
            {
                std::lock_guard<std::mutex> lock(m_actMutex);
                actState = m_activationState;
                actReason = m_activationReason;
            }
            const auto snapJpeg = pkt.image.encodeJpeg(70);
            auto snap = std::make_shared<OverlaySnapshot>();
            snap->frameId = pkt.frameId;
            snap->timestampMs = nowMs();
            snap->width = pkt.image.width();
            snap->height = pkt.image.height();
            snap->fps = 0.0;
            snap->droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);
            snap->jpeg = snapJpeg;
            snap->annotationsJson = framedag_core::FramePacket::makeEmptyAnnotations().dump();
            snap->nodeTimingsJson = "{}";
            snap->activationState = actState;
            snap->activationReason = actReason;
            snap->alertEnabled = m_alertEnabled.load(std::memory_order_acquire);
            std::lock_guard<std::mutex> lock(m_snapMutex);
            m_latest = std::move(snap);
            continue;
        }

        executePacket(pkt, nullptr, nullptr);

        ++fpsFrames;
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(now - fpsWindowStart).count();
        if (dt >= 0.5) {
            m_fps.store(static_cast<double>(fpsFrames) / dt, std::memory_order_release);
            fpsFrames = 0;
            fpsWindowStart = now;
        }
    }
}

bool DagExecutor::debugSingleFrame(const std::string& pipelineJson,
                                   const uint8_t* imageBytes,
                                   size_t imageSize,
                                   const std::unordered_map<std::string, std::string>& modelPaths,
                                   framedag_core::PluginLoader* plugins,
                                   framedag::worker::DebugFrameReply& replyOut)
{
    const auto t0 = std::chrono::steady_clock::now();
    std::optional<framedag_core::ImageBuffer> img;
    if (imageBytes && imageSize > 0) {
        img = framedag_core::ImageBuffer::decodeEncoded(imageBytes, imageSize);
    } else {
        MediaSource src;
        std::string srcErr;
        if (src.configure("source.test_pattern",
                          nlohmann::json{{"width", 640}, {"height", 360}}, srcErr)) {
            framedag_core::ImageBuffer synth;
            uint64_t fid = 0;
            if (src.nextFrame(synth, fid)) {
                img = std::move(synth);
            }
        }
    }
    if (!img || img->empty()) {
        replyOut.set_ok(false);
        replyOut.set_error("Failed to decode debug image");
        return false;
    }

    DagExecutor exec("debug", "debug", "debug-worker", plugins);
    std::string initErr;
    if (!exec.init(pipelineJson, modelPaths, initErr)) {
        replyOut.set_ok(false);
        replyOut.set_error(initErr);
        return false;
    }

    framedag_core::FramePacket pkt;
    pkt.frameId = 1;
    pkt.timestampNs = nowNs();
    pkt.streamId = "debug";
    pkt.image = std::move(*img);
    pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
    {
        framedag_core::FrameInput fi;
        fi.name = "frame";
        fi.streamId = pkt.streamId;
        fi.frameId = pkt.frameId;
        fi.timestampNs = pkt.timestampNs;
        fi.image = pkt.image;
        fi.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        pkt.inputs.push_back(std::move(fi));
    }

    std::vector<framedag::common::NodeDebugOutput> nodeOutputs;
    std::vector<framedag::common::FrameDAGEvent> events;
    exec.executePacket(pkt, &nodeOutputs, &events);

    if (!exec.m_lastTypedError.empty()) {
        replyOut.set_ok(false);
        replyOut.set_error(exec.m_lastTypedError);
        for (auto& no : nodeOutputs) {
            *replyOut.add_nodes() = std::move(no);
        }
        return false;
    }
    replyOut.set_ok(true);
    replyOut.set_image_width(pkt.image.width());
    replyOut.set_image_height(pkt.image.height());
    replyOut.set_final_annotations_json(pkt.annotations.dump());
    replyOut.set_total_duration_us(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0)
            .count());
    for (auto& no : nodeOutputs) {
        *replyOut.add_nodes() = std::move(no);
    }
    for (auto& ev : events) {
        *replyOut.add_events() = std::move(ev);
    }
    return true;
}

} // namespace framedag_engine
