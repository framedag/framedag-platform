// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "DagExecutor.h"

#include <chrono>
#include <cstring>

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
    for (auto& [_, ni] : m_nodes) {
        if (ni->desc && ni->handle && ni->desc->destroy) {
            ni->desc->destroy(ni->handle);
            ni->handle = nullptr;
        }
    }
}

bool DagExecutor::isVirtualSourceOrSink(const std::string& type)
{
    return type.rfind("source.", 0) == 0 || type == "sink.whip_preview" || type == "sink.event";
}

bool DagExecutor::init(const std::string& pipelineJson,
                       const std::unordered_map<std::string, std::string>& modelPaths,
                       std::string& errorOut)
{
    if (!framedag_core::DagSpec::parseAndValidate(pipelineJson, m_spec, errorOut)) {
        return false;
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
        ni->desc = desc;
        ni->config = n.config;
        resolveModelPath(ni->config, modelPaths);
        ni->handle = desc->create();
        if (!ni->handle) {
            errorOut = "Failed to instantiate operator: " + n.type;
            return false;
        }
        if (desc->configure) {
            char errBuf[512] = {};
            const std::string cfgStr = ni->config.dump();
            if (desc->configure(ni->handle, cfgStr.c_str(), errBuf, sizeof(errBuf)) != 0) {
                errorOut = "Failed to configure node '" + n.id + "' (" + n.type + "): " +
                           (errBuf[0] ? std::string(errBuf) : "unknown error");
                desc->destroy(ni->handle);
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
    m_streamHub = hub;
    m_streamId = streamId;
    if (autoStartCfg) {
        m_hasAutoStartCfg = true;
        m_autoStartCfg = *autoStartCfg;
    } else {
        m_hasAutoStartCfg = false;
    }
}

void DagExecutor::setActivation(const ActivationUpdate& upd)
{
    const bool wasActive = m_active.exchange(upd.active, std::memory_order_acq_rel);
    m_alertEnabled.store(upd.alertEnabled, std::memory_order_release);
    if (upd.targetFps > 0) {
        m_targetFps.store(upd.targetFps, std::memory_order_release);
        if (m_subscriber) {
            m_subscriber->setTargetFps(upd.targetFps);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_actMutex);
        m_activationState = upd.activationState.empty() ? (upd.active ? "ACTIVE" : "STANDBY")
                                                        : upd.activationState;
        m_activationReason = upd.reason;
        m_motionDetector.configure(upd.motion);
    }

    // Flush pre-roll frames when waking up if requested
    if (upd.flushPreRoll && !wasActive && upd.active && m_streamHub && !m_streamId.empty()) {
        auto pre = m_streamHub->copyPreRollFrames(m_streamId);
        if (!pre.empty()) {
            std::lock_guard<std::mutex> lock(m_qMutex);
            const size_t maxQ = static_cast<size_t>(std::max(1, m_spec.queueCapacity)) + pre.size();
            for (auto& hf : pre) {
                if (!hf.image || hf.image->empty()) continue;
                framedag_core::FramePacket pkt;
                pkt.frameId = hf.frameId;
                pkt.timestampNs = hf.timestampMs * 1000000LL;
                pkt.streamId = m_streamId;
                pkt.image = *hf.image;
                pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
                if (m_queue.size() < maxQ) m_queue.push_back(std::move(pkt));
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
    if (m_streamId.empty() && m_sourceType == "source.managed_stream") {
        m_streamId = m_sourceConfig.value("stream_id", "");
    }
    if (!m_streamHub || m_streamId.empty()) {
        // Validate inline media source opens cleanly before starting threads
        MediaSource probe;
        if (!probe.configure(m_sourceType, m_sourceConfig, errorOut)) {
            m_running.store(false, std::memory_order_release);
            return false;
        }
    }
    m_processThread = std::thread([this] { processLoop(); });
    m_sourceThread = std::thread([this] { sourceLoop(); });
    return true;
}

void DagExecutor::stop()
{
    if (!m_running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (m_subscriber && m_streamHub) {
        m_streamHub->unsubscribe(m_subscriber);
        m_subscriber.reset();
    }
    m_qNotEmpty.notify_all();
    m_qNotFull.notify_all();
    if (m_sourceThread.joinable()) m_sourceThread.join();
    if (m_processThread.joinable()) m_processThread.join();
}

bool DagExecutor::updateNodeConfig(const std::string& nodeId,
                                   const std::string& patchJson,
                                   std::string& errorOut)
{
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
    ni.config = mergePatch(ni.config, patch);
    if (ni.desc->hot_update) {
        char errBuf[512] = {};
        const std::string merged = ni.config.dump();
        if (ni.desc->hot_update(ni.handle, merged.c_str(), errBuf, sizeof(errBuf)) != 0) {
            errorOut = errBuf[0] ? std::string(errBuf) : "hot_update failed";
            return false;
        }
    }
    return true;
}

OverlaySnapshot DagExecutor::latestSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_snapMutex);
    return m_latest;
}

void DagExecutor::sourceLoop()
{
    const size_t maxQ = static_cast<size_t>(std::max(1, m_spec.queueCapacity));
    const bool dropOldest = (m_spec.executionMode == "realtime_stream");

    if (m_streamHub && !m_streamId.empty()) {
        StreamSubscriberOptions opts;
        opts.targetFps = std::max(1, m_targetFps.load(std::memory_order_acquire));
        opts.queueCapacity = maxQ;
        opts.dropOldest = dropOldest;
        m_subscriber = m_streamHub->subscribe(
            m_streamId, opts, m_hasAutoStartCfg ? &m_autoStartCfg : nullptr);
        if (!m_subscriber) {
            return;
        }
        while (m_running.load(std::memory_order_acquire)) {
            HubFrame hf;
            if (!m_subscriber->pop(hf, 150)) continue;
            if (!hf.image || hf.image->empty()) continue;

            framedag_core::FramePacket pkt;
            pkt.frameId = hf.frameId;
            pkt.timestampNs = hf.timestampMs * 1000000LL;
            pkt.streamId = m_streamId;
            pkt.image = *hf.image;
            pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
            {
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
                    if (!m_running.load(std::memory_order_acquire)) break;
                }
                m_queue.push_back(std::move(pkt));
            }
            m_qNotEmpty.notify_one();
        }
        return;
    }

    MediaSource source;
    std::string err;
    if (!source.configure(m_sourceType, m_sourceConfig, err)) {
        return;
    }
    const int fps = std::max(1, source.targetFps());
    const auto interval = std::chrono::milliseconds(1000 / fps);

    while (m_running.load(std::memory_order_acquire)) {
        const auto t0 = std::chrono::steady_clock::now();
        framedag_core::FramePacket pkt;
        pkt.timestampNs = nowNs();
        pkt.streamId = m_deploymentId;
        pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
        if (!source.nextFrame(pkt.image, pkt.frameId)) {
            if (m_sourceType == "source.video_or_rtsp" || m_sourceType == "source.rtsp") {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            break;
        }

        {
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
                if (!m_running.load(std::memory_order_acquire)) break;
            }
            m_queue.push_back(std::move(pkt));
        }
        m_qNotEmpty.notify_one();

        const auto elapsed = std::chrono::steady_clock::now() - t0;
        if (elapsed < interval) {
            std::this_thread::sleep_for(interval - elapsed);
        }
    }
}

void DagExecutor::executePacket(framedag_core::FramePacket& pkt,
                                std::vector<framedag::common::NodeDebugOutput>* debugOut,
                                std::vector<framedag::common::FrameDAGEvent>* eventsOut)
{
    json timings = json::object();
    if (!pkt.annotations.is_object()) {
        pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
    }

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

            char errBuf[512] = {};
            const int rc = ni.desc->process(ni.handle, &ctx, errBuf, sizeof(errBuf));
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
                    auto copied = framedag_core::ImageBuffer::allocateCpu(
                        ctx.out_width, ctx.out_height, ctx.out_format);
                    const size_t rowBytes =
                        static_cast<size_t>(ctx.out_width) * static_cast<size_t>(ctx.out_channels);
                    for (int y = 0; y < ctx.out_height; ++y) {
                        std::memcpy(copied.data() + static_cast<size_t>(y) * copied.stride(),
                                    ctx.out_image_data + static_cast<size_t>(y) * ctx.out_stride,
                                    rowBytes);
                    }
                    pkt.image = std::move(copied);
                }
            }
            if (ctx.release_output) {
                ctx.release_output(&ctx);
            }
        }
        const int64_t durUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count();
        timings[nodeId] = durUs;
        pkt.annotations["node_timings_us"] = timings;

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

    // Collect emitted events & hard examples (gated by alertEnabled)
    const std::vector<uint8_t> snapJpeg = pkt.image.encodeJpeg(78);
    const bool alertsOn = m_alertEnabled.load(std::memory_order_acquire);
    if (alertsOn) {
        if (pkt.annotations.contains("events") && pkt.annotations["events"].is_array()) {
            for (const auto& evj : pkt.annotations["events"]) {
                if (!evj.is_object()) continue;
                framedag::common::FrameDAGEvent ev;
                ev.set_deployment_id(m_deploymentId);
                ev.set_pipeline_id(m_pipelineId);
                ev.set_worker_id(m_workerId);
                ev.set_kind(evj.value("kind", "custom"));
                ev.set_severity(evj.value("severity", "warning"));
                ev.set_label(evj.value("label", ""));
                ev.set_confidence(static_cast<float>(evj.value("confidence", 0.0)));
                ev.set_payload_json(pkt.annotations.dump());
                ev.set_snapshot_jpeg(snapJpeg.data(), snapJpeg.size());
                ev.set_timestamp_ms(nowMs());
                ev.set_is_hard_example(pkt.annotations.value("hard_example", false));
                ev.set_image_width(pkt.image.width());
                ev.set_image_height(pkt.image.height());
                if (eventsOut) eventsOut->push_back(ev);
                if (m_onEvent) m_onEvent(ev);
            }
        } else if (pkt.annotations.value("hard_example", false) && m_onEvent) {
            framedag::common::FrameDAGEvent ev;
            ev.set_deployment_id(m_deploymentId);
            ev.set_pipeline_id(m_pipelineId);
            ev.set_worker_id(m_workerId);
            ev.set_kind("hard_example");
            ev.set_severity("info");
            ev.set_label(pkt.annotations.value("hard_example_reason", "low_confidence"));
            ev.set_payload_json(pkt.annotations.dump());
            ev.set_snapshot_jpeg(snapJpeg.data(), snapJpeg.size());
            ev.set_timestamp_ms(nowMs());
            ev.set_is_hard_example(true);
            ev.set_image_width(pkt.image.width());
            ev.set_image_height(pkt.image.height());
            m_onEvent(ev);
        }
    }

    std::string actState;
    std::string actReason;
    {
        std::lock_guard<std::mutex> lock(m_actMutex);
        actState = m_activationState;
        actReason = m_activationReason;
    }

    // Update latest preview snapshot for WebSocket overlay stream
    {
        std::lock_guard<std::mutex> lock(m_snapMutex);
        m_latest.frameId = pkt.frameId;
        m_latest.timestampMs = nowMs();
        m_latest.width = pkt.image.width();
        m_latest.height = pkt.image.height();
        m_latest.fps = m_fps.load(std::memory_order_acquire);
        m_latest.droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);
        m_latest.jpeg = snapJpeg;
        m_latest.annotationsJson = pkt.annotations.dump();
        m_latest.nodeTimingsJson = timings.dump();
        m_latest.activationState = actState;
        m_latest.activationReason = actReason;
        m_latest.alertEnabled = alertsOn;
    }
    m_executedFrames.fetch_add(1, std::memory_order_relaxed);
}

void DagExecutor::processLoop()
{
    auto fpsWindowStart = std::chrono::steady_clock::now();
    uint64_t fpsFrames = 0;

    while (m_running.load(std::memory_order_acquire)) {
        framedag_core::FramePacket pkt;
        {
            std::unique_lock<std::mutex> lock(m_qMutex);
            m_qNotEmpty.wait(lock, [this] {
                return !m_running.load(std::memory_order_acquire) || !m_queue.empty();
            });
            if (!m_running.load(std::memory_order_acquire) && m_queue.empty()) {
                break;
            }
            pkt = std::move(m_queue.front());
            m_queue.pop_front();
        }
        m_qNotFull.notify_one();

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
            std::lock_guard<std::mutex> lock(m_snapMutex);
            m_latest.frameId = pkt.frameId;
            m_latest.timestampMs = nowMs();
            m_latest.width = pkt.image.width();
            m_latest.height = pkt.image.height();
            m_latest.fps = 0.0;
            m_latest.droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);
            m_latest.jpeg = snapJpeg;
            m_latest.annotationsJson = framedag_core::FramePacket::makeEmptyAnnotations().dump();
            m_latest.nodeTimingsJson = "{}";
            m_latest.activationState = actState;
            m_latest.activationReason = actReason;
            m_latest.alertEnabled = m_alertEnabled.load(std::memory_order_acquire);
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

    std::vector<framedag::common::NodeDebugOutput> nodeOutputs;
    exec.executePacket(pkt, &nodeOutputs, nullptr);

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
    return true;
}

} // namespace framedag_engine
