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
#include "NodeEventProcessor.h"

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



std::string lowerCopy(std::string_view in)
{
    std::string s(in);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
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




size_t arrayCount(const json& j, const char* key)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_array()) return 0;
    return j[key].size();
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

    // Build the media source configuration from the source node's typed
    // input literals/defaults.
    m_sourceType = "source.test_pattern";
    m_sourceConfig = json::object();
    for (const auto& n : m_spec.nodes) {
        if (n.type.rfind("source.", 0) != 0) continue;
        m_sourceType = n.type;
        json cfg = json::object();
        if (const auto* desc = typed_graph::findBuiltInDescriptor(n.type)) {
            for (const auto& p : desc->inputs) {
                if (!p.defaultValue.is_null()) cfg[p.name] = p.defaultValue;
            }
        }
        if (n.inputs.is_object()) {
            for (const auto& [k, v] : n.inputs.items()) cfg[k] = v;
        }
        m_sourceConfig = std::move(cfg);
        break;
    }

    auto dagJson = json::parse(pipelineJson, nullptr, false);
    if (dagJson.is_discarded() || !dagJson.is_object()) {
        errorOut = "Invalid graph JSON object";
        return false;
    }
    m_graph = std::make_unique<typed_graph::GraphRuntime>();
    if (!m_graph->compile(dagJson, modelPaths, m_plugins, errorOut)) {
        m_graph.reset();
        return false;
    }
    m_eventNodes.clear();
    return true;
}

void DagExecutor::bindStream(MediaStreamHub* hub,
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

void DagExecutor::bindStreams(MediaStreamHub* hub, const std::vector<StreamBinding>& bindings)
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
    m_mediaStreamHub = hub;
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
    MediaStreamHub* hub = nullptr;
    std::string sourceType;
    json sourceConfig = json::object();
    std::string streamId;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        if (!m_streamInputs.empty() || !m_mediaStreamHub) return;
        hub = m_mediaStreamHub;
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
    MediaStreamHub* hub = nullptr;
    std::vector<BoundStream> inputs;
    size_t maxQ = 1;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hub = m_mediaStreamHub;
        inputs = m_streamInputs;
        maxQ = static_cast<size_t>(std::max(1, m_spec.queueCapacity));
    }
    if (!hub || inputs.empty()) return;
    if (inputs.size() == 1) {
        const auto& in = inputs.front();
        auto pre = hub->copyPreRollVideo(in.streamId);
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
    std::vector<VideoFrame> latest;
    latest.reserve(inputs.size());
    for (const auto& in : inputs) {
        auto pre = hub->copyPreRollVideo(in.streamId);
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
        std::vector<std::shared_ptr<VideoSubscriber>> videoSubscribers;
        {
            std::lock_guard<std::mutex> lock(m_bindingMutex);
            for (const auto& in : m_streamInputs) {
                if (in.videoSubscriber) videoSubscribers.push_back(in.videoSubscriber);
            }
        }
        for (const auto& sub : videoSubscribers) sub->setTargetFps(upd.targetFps);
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
            hasHub = m_mediaStreamHub != nullptr;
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
    MediaStreamHub* hub = nullptr;
    std::string streamId;
    std::string sourceType;
    json sourceConfig = json::object();
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hasStreamInputs = !m_streamInputs.empty();
        hub = m_mediaStreamHub;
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
    MediaStreamHub* hub = nullptr;
    std::vector<std::shared_ptr<VideoSubscriber>> videoSubscribers;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hub = m_mediaStreamHub;
        for (const auto& in : m_streamInputs) {
            if (in.videoSubscriber) videoSubscribers.push_back(in.videoSubscriber);
        }
    }
    if (hub) {
        for (const auto& sub : videoSubscribers) hub->unsubscribeVideo(sub);
    }

    m_qNotEmpty.notify_all();
    m_qNotFull.notify_all();

    // 2. Join source/process threads before releasing shared subscriber refs.
    if (m_sourceThread.joinable()) m_sourceThread.join();
    if (m_processThread.joinable()) m_processThread.join();

    // 3. Now it is safe to reset shared_ptrs.
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        for (auto& in : m_streamInputs) in.videoSubscriber.reset();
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
    if (!m_graph) {
        errorOut = "Graph is not initialized";
        return false;
    }
    return m_graph->updateNodeConfig(nodeId, patchJson, errorOut);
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

    auto buildAudioFrame = [](const std::vector<std::shared_ptr<const AudioFrame>>& audioFrames) {
        if (audioFrames.empty()) return std::shared_ptr<const framedag_core::AudioFrame>();
        auto out = std::make_shared<framedag_core::AudioFrame>();
        out->sampleRate = audioFrames.front()->sampleRate;
        out->channels = audioFrames.front()->channels;
        out->timestampNs = audioFrames.front()->timestampNs;
        bool discontinuity = false;
        size_t total = 0;
        for (const auto& audioFrame : audioFrames) {
            if (!audioFrame) continue;
            if (audioFrame->sampleRate != out->sampleRate ||
                audioFrame->channels != out->channels) {
                continue;
            }
            total += audioFrame->pcm.size();
            discontinuity = discontinuity || audioFrame->discontinuity;
        }
        out->pcm.reserve(total);
        for (const auto& audioFrame : audioFrames) {
            if (!audioFrame || audioFrame->sampleRate != out->sampleRate ||
                audioFrame->channels != out->channels) {
                continue;
            }
            out->pcm.insert(out->pcm.end(), audioFrame->pcm.begin(), audioFrame->pcm.end());
        }
        out->discontinuity = discontinuity;
        return std::shared_ptr<const framedag_core::AudioFrame>(std::move(out));
    };
    auto makePacket = [](const std::string& name,
                         const std::string& streamId,
                         const VideoFrame& hf,
                         std::shared_ptr<const framedag_core::AudioFrame> audio) {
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
        pkt.audio = std::move(audio);
        return pkt;
    };

    struct RuntimeInput {
        std::string name;
        std::string streamId;
        bool hasAutoStart = false;
        StreamConfig autoStartCfg;
        std::shared_ptr<VideoSubscriber> videoSubscriber;
    };

    MediaStreamHub* hub = nullptr;
    std::vector<RuntimeInput> inputs;
    {
        std::lock_guard<std::mutex> lock(m_bindingMutex);
        hub = m_mediaStreamHub;
        inputs.reserve(m_streamInputs.size());
        for (const auto& in : m_streamInputs) {
            inputs.push_back(RuntimeInput{
                .name = in.name,
                .streamId = in.streamId,
                .hasAutoStart = in.hasAutoStart,
                .autoStartCfg = in.autoStartCfg,
                .videoSubscriber = nullptr,
            });
        }
    }

    if (hub && !inputs.empty()) {
        VideoSubscriberOptions opts;
        opts.targetFps = std::max(1, m_targetFps.load(std::memory_order_acquire));
        opts.queueCapacity = maxQ;
        opts.dropOldest = dropOldest;
        std::shared_ptr<AudioSubscriber> audioSubscriber;
        std::vector<std::shared_ptr<const AudioFrame>> pendingAudioFrames;
        auto drainAudioFrames = [&] {
            if (!audioSubscriber) return;
            std::shared_ptr<const AudioFrame> audioFrame;
            size_t guard = 0;
            while (guard++ < 64 && audioSubscriber->pop(audioFrame, 0)) {
                if (!audioFrame) continue;
                pendingAudioFrames.push_back(std::move(audioFrame));
                if (pendingAudioFrames.size() > 250) pendingAudioFrames.erase(pendingAudioFrames.begin());
            }
        };
        auto takeAudioFrame = [&]() {
            drainAudioFrames();
            auto buf = buildAudioFrame(pendingAudioFrames);
            pendingAudioFrames.clear();
            return buf;
        };

        const auto cleanupSubscriptions = [&] {
            if (audioSubscriber) {
                hub->unsubscribeAudio(audioSubscriber);
                audioSubscriber.reset();
            }
            for (auto& in : inputs) {
                if (in.videoSubscriber) {
                    hub->unsubscribeVideo(in.videoSubscriber);
                    in.videoSubscriber.reset();
                }
            }
            std::lock_guard<std::mutex> lock(m_bindingMutex);
            for (auto& in : m_streamInputs) in.videoSubscriber.reset();
        };

        for (size_t i = 0; i < inputs.size(); ++i) {
            auto& in = inputs[i];
            if (!isRunning()) {
                cleanupSubscriptions();
                return;
            }
            auto sub = hub->subscribeVideo(
                in.streamId, opts, in.hasAutoStart ? &in.autoStartCfg : nullptr);
            if (!sub) {
                cleanupSubscriptions();
                return;
            }
            bool registered = false;
            {
                std::lock_guard<std::mutex> lock(m_bindingMutex);
                if (isRunning() && i < m_streamInputs.size()) {
                    m_streamInputs[i].videoSubscriber = sub;
                    registered = true;
                }
            }
            if (!registered) {
                hub->unsubscribeVideo(sub);
                cleanupSubscriptions();
                return;
            }
            in.videoSubscriber = std::move(sub);
        }
        audioSubscriber = hub->subscribeAudio(
            inputs.front().streamId, 500, 64,
            inputs.front().hasAutoStart ? &inputs.front().autoStartCfg : nullptr);

        if (!isRunning()) {
            cleanupSubscriptions();
            return;
        }

        if (inputs.size() == 1) {
            auto& in = inputs.front();
            while (isRunning()) {
                VideoFrame videoFrame;
                if (!in.videoSubscriber->pop(videoFrame, 150)) {
                    // Keep draining audio while waiting so stale chunks do not pile up.
                    drainAudioFrames();
                    pendingAudioFrames.clear();
                    continue;
                }
                if (!videoFrame.image || videoFrame.image->empty()) continue;
                auto audioFrame = takeAudioFrame();
                if (!enqueuePacket(makePacket(in.name, in.streamId, videoFrame,
                                              std::move(audioFrame)), dropOldest)) {
                    break;
                }
            }
            cleanupSubscriptions();
            return;
        }

        // Multi-stream barrier sync: keep the latest pending frame per input
        // and emit one multi-input packet once every input has a fresh frame.
        const size_t n = inputs.size();
        std::vector<VideoFrame> latest(n);
        std::vector<bool> hasFrame(n, false);
        while (isRunning()) {
            drainAudioFrames();
            bool gotAny = false;
            for (size_t i = 0; i < n; ++i) {
                VideoFrame videoFrame;
                while (inputs[i].videoSubscriber &&
                       inputs[i].videoSubscriber->pop(videoFrame, 0)) {
                    if (!videoFrame.image || videoFrame.image->empty()) continue;
                    if (hasFrame[i]) {
                        m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                    }
                    latest[i] = std::move(videoFrame);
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
            pkt.audio = takeAudioFrame();
            for (size_t i = 0; i < n; ++i) hasFrame[i] = false;
            if (!enqueuePacket(std::move(pkt), dropOldest)) break;
        }
        cleanupSubscriptions();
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

NodeInstance& DagExecutor::eventNodeFor(const typed_graph::PluginNodeTrace& trace)
{
    auto it = m_eventNodes.find(trace.nodeId);
    if (it == m_eventNodes.end()) {
        auto ni = std::make_unique<NodeInstance>();
        ni->id = trace.nodeId;
        ni->type = trace.nodeType;
        ni->eventPolicy = m_pipelineEventPolicy;
        ni->config = trace.config.is_object() ? trace.config : json::object();
        if (ni->config.contains("event_policy")) {
            applyEventPolicyJson(ni->eventPolicy, ni->config["event_policy"]);
        }
        if (ni->config.contains("eventPolicy")) {
            applyEventPolicyJson(ni->eventPolicy, ni->config["eventPolicy"]);
        }
        if (ni->config.contains("emit_events")) {
            const auto& ee = ni->config["emit_events"];
            if (ee.is_boolean()) ni->eventPolicy.autoEmit = ee.get<bool>();
            else if (ee.is_object()) applyEventPolicyJson(ni->eventPolicy, ee);
        }
        m_eventNodes[trace.nodeId] = std::move(ni);
        return *m_eventNodes[trace.nodeId];
    }
    auto& ni = *it->second;
    ni.config = trace.config.is_object() ? trace.config : json::object();
    return ni;
}

namespace {

framedag_engine::typed_graph::DebugMemoCache& globalDebugMemoCache()
{
    static framedag_engine::typed_graph::DebugMemoCache cache(64);
    return cache;
}

} // namespace

void DagExecutor::clearDebugMemoCache()
{
    globalDebugMemoCache().clear();
}

void DagExecutor::executePacket(framedag_core::FramePacket& pkt,
                                std::vector<framedag::common::NodeDebugOutput>* debugOut,
                                std::vector<framedag::common::FrameDAGEvent>* eventsOut,
                                typed_graph::DebugMemoCache* debugCache)
{
    m_lastGraphError.clear();
    std::vector<typed_graph::DebugNodeResult> debug;
    std::vector<typed_graph::PluginNodeTrace> traces;
    std::string err;
    const bool ok = m_graph &&
                    m_graph->execute(pkt, debugOut ? &debug : nullptr, &traces, debugCache, err);
    if (debugOut) {
        for (const auto& d : debug) {
            framedag::common::NodeDebugOutput out;
            out.set_node_id(d.nodeId);
            out.set_node_type(d.nodeType);
            out.set_duration_us(d.durationUs);
            if (!d.previewJpeg.empty()) {
                out.set_preview_jpeg(d.previewJpeg.data(), d.previewJpeg.size());
            }
            if (d.cached) {
                auto parsed = d.annotationsJson.empty()
                                  ? json::object()
                                  : json::parse(d.annotationsJson, nullptr, false);
                if (parsed.is_discarded() || !parsed.is_object()) parsed = json::object();
                parsed["__debug_cached"] = true;
                out.set_annotations_json(parsed.dump());
            } else {
                out.set_annotations_json(d.annotationsJson.empty() ? "{}" : d.annotationsJson);
            }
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
    if (!ok || !m_graph) {
        m_lastGraphError = err.empty() ? "graph execution failed" : err;
        spdlog::warn("Deployment {} graph frame failed: {}", m_deploymentId, m_lastGraphError);
        return;
    }

    if (!pkt.annotations.is_object()) pkt.annotations = json::object();
    if (!pkt.annotations.contains("events") || !pkt.annotations["events"].is_array()) {
        pkt.annotations["events"] = json::array();
    }

    const int64_t packetTs = nowMs();
    const bool alertsOn = m_alertEnabled.load(std::memory_order_acquire);
    NodeEventContext eventCtx;
    eventCtx.deploymentId = m_deploymentId;
    eventCtx.pipelineId = m_pipelineId;
    eventCtx.pipelineVersion = m_pipelineVersion;
    eventCtx.workerId = m_workerId;
    eventCtx.packetTs = packetTs;
    eventCtx.alertsOn = alertsOn;

    std::vector<PendingFrameEvent> pending;
    bool explicitHadHardExample = false;
    for (const auto& tr : traces) {
        if (!tr.image || tr.image->empty()) continue;
        NodeInstance& ni = eventNodeFor(tr);
        framedag_core::FramePacket eventPkt;
        eventPkt.frameId = static_cast<uint64_t>(std::max<int64_t>(0, tr.frameId));
        eventPkt.timestampNs = tr.timestampNs;
        eventPkt.streamId = tr.streamId;
        eventPkt.image = *tr.image;
        eventPkt.annotations = tr.afterAnnotations.is_object() ? tr.afterAnnotations : json::object();
        if (!eventPkt.annotations.contains("events") ||
            !eventPkt.annotations["events"].is_array()) {
            eventPkt.annotations["events"] = json::array();
        }
        const size_t beforeEvents = arrayCount(eventPkt.annotations, "events");
        processPluginNodeEvents(ni, tr.nodeId, tr.nodeType, tr.beforeAnnotations, eventPkt,
                                pending, explicitHadHardExample, tr.durationUs, eventCtx);
        if (eventPkt.annotations.contains("events") &&
            eventPkt.annotations["events"].is_array()) {
            const auto& evs = eventPkt.annotations["events"];
            for (size_t i = beforeEvents; i < evs.size(); ++i) {
                pkt.annotations["events"].push_back(evs[i]);
            }
        }
    }
    emitHardExampleFallback(pkt, pending, explicitHadHardExample, eventCtx);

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
    json timings = pkt.annotations.value("node_timings_us", json::object());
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
    {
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
    exec.executePacket(pkt, &nodeOutputs, &events, &globalDebugMemoCache());

    if (!exec.m_lastGraphError.empty()) {
        replyOut.set_ok(false);
        replyOut.set_error(exec.m_lastGraphError);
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
