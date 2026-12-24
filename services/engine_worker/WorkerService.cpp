// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "WorkerService.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <numeric>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <onnxruntime_cxx_api.h>

#include "OrtBackend.h"

#include "TypedGraph.h"
#include "device/DeviceScannerHub.h"
#include "device/IsapiClient.h"
#include "device/OnvifClient.h"

namespace framedag_engine {

namespace {

using json = nlohmann::json;

double percentile(std::vector<double>& sorted, double p)
{
    if (sorted.empty()) return 0.0;
    const double idx = p * static_cast<double>(sorted.size() - 1);
    const size_t lo = static_cast<size_t>(idx);
    const size_t hi = std::min(lo + 1, sorted.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

void addBuiltInPseudoOperators(
    google::protobuf::RepeatedPtrField<framedag::common::OperatorDescriptor>* out)
{
    {
        auto* op = out->Add();
        op->set_type_id("source.test_pattern");
        op->set_display_name("合成测试流");
        op->set_category("source");
        op->set_runtime("cpp");
        op->set_description("内置工业传送带动态目标测试流（无需真实相机即可调试/演示）");
        op->set_config_json_schema(R"JSON({
          "type": "object",
          "properties": {
            "width": { "type": "integer", "title": "宽度", "default": 640 },
            "height": { "type": "integer", "title": "高度", "default": 480 },
            "target_fps": { "type": "integer", "title": "目标帧率", "default": 10, "minimum": 1, "maximum": 30 }
          }
        })JSON");
        auto* p = op->add_output_ports();
        p->set_name("frame");
        p->set_type("Frame");
        p->set_label("图像帧");
    }
    {
        auto* op = out->Add();
        op->set_type_id("source.video_or_rtsp");
        op->set_display_name("RTSP / 视频文件源");
        op->set_category("source");
        op->set_runtime("cpp");
        op->set_description("通过 OpenCV VideoCapture 接入 RTSP 流或本地视频文件");
        op->set_config_json_schema(R"JSON({
          "type": "object",
          "properties": {
            "url": { "type": "string", "title": "RTSP / 文件路径", "default": "" },
            "target_fps": { "type": "integer", "title": "采样帧率", "default": 15, "minimum": 1, "maximum": 60 }
          }
        })JSON");
        auto* p = op->add_output_ports();
        p->set_name("frame");
        p->set_type("Frame");
        p->set_label("图像帧");
    }
    {
        auto* op = out->Add();
        op->set_type_id("source.managed_stream");
        op->set_display_name("托管视频流 (StreamHub)");
        op->set_category("source");
        op->set_runtime("cpp");
        op->set_description("从平台视频流管理中心订阅 1-to-N 零拷贝帧扇出；单流或通过 inputs 绑定多流多输入（RTSP/RTMP/HLS/SRT/WHEP/File）");
        op->set_config_json_schema(R"JSON({
          "type": "object",
          "properties": {
            "stream_id": { "type": "string", "title": "视频流 ID", "default": "" },
            "inputs": {
              "type": "array",
              "title": "多流输入绑定",
              "items": {
                "type": "object",
                "properties": {
                  "name": { "type": "string", "title": "逻辑输入名" },
                  "stream_id": { "type": "string", "title": "视频流 ID" }
                }
              }
            }
          }
        })JSON");
        auto* p = op->add_output_ports();
        p->set_name("frame");
        p->set_type("Frame");
        p->set_label("图像帧");
    }
    {
        auto* op = out->Add();
        op->set_type_id("sink.whip_preview");
        op->set_display_name("实时预览输出 (WHEP/WS)");
        op->set_category("sink");
        op->set_runtime("cpp");
        op->set_description("输出结构化标注流与实时画面预览（支持按需对接 framedag_portal WHEP）");
        op->set_config_json_schema(R"JSON({
          "type": "object",
          "properties": {
            "portal_url": { "type": "string", "title": "FrameDAG Portal WHIP URL (可选)", "default": "" }
          }
        })JSON");
        auto* p = op->add_input_ports();
        p->set_name("frame");
        p->set_type("Frame");
        p->set_label("图像帧");
        p->set_required(true);
    }
}

json parseJsonObjectOrEmpty(const std::string& text)
{
    if (text.empty()) return json::object();
    auto j = json::parse(text, nullptr, false);
    if (!j.is_discarded() && j.is_object()) return j;
    return json::object();
}

template <typename Request>
StreamConfig protoToStreamConfig(const Request& req)
{
    StreamConfig cfg;
    cfg.streamId = req.stream_id();
    cfg.protocol = req.protocol().empty() ? "test_pattern" : req.protocol();
    cfg.uri = req.uri();
    cfg.auth = parseJsonObjectOrEmpty(req.auth_json());
    cfg.extra = parseJsonObjectOrEmpty(req.extra_json());
    if constexpr (requires { req.ingest_mode(); }) {
        cfg.ingestMode = req.ingest_mode().empty() ? "pull" : req.ingest_mode();
    }
    if constexpr (requires { req.lifecycle_mode(); }) {
        cfg.lifecycleMode =
            req.lifecycle_mode().empty() ? "on_demand" : req.lifecycle_mode();
    }
    if constexpr (requires { req.idle_timeout_sec(); }) {
        cfg.idleTimeoutSec = req.idle_timeout_sec() > 0 ? req.idle_timeout_sec() : 30;
    }
    if constexpr (requires { req.pre_roll_sec(); }) {
        cfg.preRollSec = std::max(0, req.pre_roll_sec());
    }
    if constexpr (requires { req.reconnect_json(); }) {
        const auto rc = parseJsonObjectOrEmpty(req.reconnect_json());
        if (const auto it = rc.find("initial_ms");
            it != rc.end() && it->is_number_integer()) {
            cfg.reconnectInitialMs = it->template get<int>();
        }
        if (const auto it = rc.find("max_ms"); it != rc.end() && it->is_number_integer()) {
            cfg.reconnectMaxMs = it->template get<int>();
        }
        if (const auto it = rc.find("max_retries");
            it != rc.end() && it->is_number_integer()) {
            cfg.reconnectMaxRetries = it->template get<int>();
        }
    }
    return cfg;
}

ActivationUpdate protoToActivation(const framedag::worker::ActivationUpdateRequest& req)
{
    ActivationUpdate upd;
    upd.active = req.active();
    upd.targetFps = req.target_fps() > 0 ? req.target_fps() : 15;
    upd.alertEnabled = req.alert_enabled();
    upd.activationState = req.activation_state().empty()
                              ? (req.active() ? "ACTIVE" : "STANDBY")
                              : req.activation_state();
    upd.reason = req.reason();
    upd.flushPreRoll = req.flush_pre_roll();
    if (!req.motion_config_json().empty()) {
        auto mj = json::parse(req.motion_config_json(), nullptr, false);
        if (!mj.is_discarded() && mj.is_object()) {
            upd.motion = MotionConfig::fromJson(mj);
        }
    }
    return upd;
}

} // namespace

WorkerService::WorkerService(WorkerConfig cfg)
    : m_config(std::move(cfg))
    , m_startTime(std::chrono::steady_clock::now())
{
}

WorkerService::~WorkerService()
{
    shutdown();
}

bool WorkerService::init(std::vector<std::string>& pluginErrorsOut)
{
    if (!m_config.pluginDir.empty()) {
        m_plugins.loadPluginsFromDir(m_config.pluginDir, pluginErrorsOut);
    }
    if (!m_config.controlPlaneAddress.empty()) {
        auto ch = grpc::CreateChannel(
            m_config.controlPlaneAddress, grpc::InsecureChannelCredentials());
        std::shared_ptr<framedag::worker::FrameDAGControlService::Stub> stub(
            framedag::worker::FrameDAGControlService::NewStub(ch).release());
        std::lock_guard<std::mutex> lock(m_ctrlMutex);
        m_ctrlStub = std::move(stub);
    }
    m_streamHub.setStatusCallback([this](const StreamStatusUpdate& st) {
        reportStreamStatusAsync(st);
    });
    m_eventThread = std::jthread([this](std::stop_token st) { eventSenderLoop(st); });
    return true;
}

std::shared_ptr<framedag::worker::FrameDAGControlService::Stub> WorkerService::controlStub() const
{
    std::lock_guard<std::mutex> lock(m_ctrlMutex);
    return m_ctrlStub;
}

bool WorkerService::hasControlStub() const
{
    std::lock_guard<std::mutex> lock(m_ctrlMutex);
    return static_cast<bool>(m_ctrlStub);
}

void WorkerService::fillOperators(
    google::protobuf::RepeatedPtrField<framedag::common::OperatorDescriptor>* out) const
{
    addBuiltInPseudoOperators(out);
    for (const auto& d : framedag_engine::typed_graph::builtInDescriptors()) {
        auto* op = out->Add();
        op->set_type_id(d.typeId);
        op->set_display_name(d.displayName);
        op->set_category(d.category);
        op->set_runtime(d.runtime);
        op->set_description(d.description);
        op->set_config_json_schema("{}");
        op->set_node_version(d.version);
        op->set_spatial_effect(d.spatialEffect);
        op->set_node_kind("typed");
        auto addPort = [](google::protobuf::RepeatedPtrField<framedag::common::OperatorPort>* ports,
                          const framedag_engine::typed_graph::PortSpec& spec) {
            auto* p = ports->Add();
            p->set_name(spec.name);
            p->set_type(framedag_engine::typed_graph::typeName(spec.type));
            p->set_label(spec.label);
            p->set_required(spec.required);
            if (!spec.defaultValue.is_null()) p->set_default_json(spec.defaultValue.dump());
            if (!spec.valueSchema.is_null() && !spec.valueSchema.empty()) {
                p->set_value_schema_json(spec.valueSchema.dump());
            }
            if (!spec.ui.is_null() && !spec.ui.empty()) p->set_ui_json(spec.ui.dump());
            p->set_literal(spec.literal);
        };
        for (const auto& p : d.inputs) addPort(op->mutable_input_ports(), p);
        for (const auto& p : d.outputs) addPort(op->mutable_output_ports(), p);
    }
    for (const auto& lo : m_plugins.listOperators()) {
        const auto* d = lo.descriptor;
        auto* op = out->Add();
        op->set_type_id(d->type_id ? d->type_id : "");
        op->set_display_name(d->display_name ? d->display_name : "");
        op->set_category(d->category ? d->category : "cv_classic");
        op->set_runtime(d->runtime ? d->runtime : "cpp");
        op->set_description(d->description ? d->description : "");
        op->set_config_json_schema(d->config_json_schema ? d->config_json_schema : "{}");
        op->set_node_version("1.0.0");
        op->set_spatial_effect("opaque");
        op->set_node_kind("legacy");
        auto mapType = [](const char* t) -> std::string {
            if (!t || std::string_view(t) == "frame" || std::string_view(t) == "any") {
                return "Frame";
            }
            return std::string(t);
        };
        for (size_t i = 0; i < d->input_port_count; ++i) {
            auto* p = op->add_input_ports();
            p->set_name(d->input_ports[i].name ? d->input_ports[i].name : "frame");
            p->set_type(mapType(d->input_ports[i].type));
            p->set_label("图像帧");
            p->set_required(true);
            p->set_literal(false);
        }
        for (size_t i = 0; i < d->output_port_count; ++i) {
            auto* p = op->add_output_ports();
            p->set_name(d->output_ports[i].name ? d->output_ports[i].name : "frame");
            p->set_type(mapType(d->output_ports[i].type));
            p->set_label("图像帧");
        }
    }
}

void WorkerService::startHeartbeatLoop(uint16_t boundPort)
{
    m_boundPort = boundPort;
    if (!hasControlStub()) return;
    if (m_hbThread.joinable()) return;
    m_hbThread = std::jthread([this](std::stop_token st) { heartbeatLoop(std::move(st)); });
}

void WorkerService::heartbeatLoop(std::stop_token st)
{
    bool registered = false;
    while (m_running.load(std::memory_order_acquire) && !st.stop_requested()) {
        if (!registered) {
            framedag::worker::WorkerInfo info;
            info.set_worker_id(m_config.workerId);
            info.set_host(m_config.grpcIp);
            info.set_grpc_port(m_boundPort);
            info.set_cpu_cores(std::max(1u, std::thread::hardware_concurrency()));
            info.set_memory_total_mb(16384);
            info.set_gpu_info("CPU (CUDA/TensorRT ready)");
            {
                auto addBackend = [&](const std::string& b) {
                    for (int i = 0; i < info.backends_size(); ++i) {
                        if (info.backends(i) == b) return;
                    }
                    info.add_backends(b);
                };
                const auto ops = m_plugins.listOperators();
                bool hasCv = false;
                bool hasOrt = false;
                bool hasTrt = false;
                bool hasOv = false;
                bool hasPython = false;
                for (const auto& lo : ops) {
                    const std::string id =
                        (lo.descriptor && lo.descriptor->type_id) ? lo.descriptor->type_id : "";
                    if (id.starts_with("cv.")) hasCv = true;
                    else if (id.starts_with("ort.")) hasOrt = true;
                    else if (id.starts_with("trt.")) hasTrt = true;
                    else if (id.starts_with("ov.")) hasOv = true;
                    else if (id.starts_with("python.")) hasPython = true;
                }
                if (hasCv) addBackend("opencv");
                if (hasOrt) {
                    addBackend("ort_cpu");
                    for (const auto& provider : framedag_ort::availableProviders()) {
                        if (provider == "CUDAExecutionProvider") addBackend("ort_cuda");
                        else if (provider == "TensorrtExecutionProvider") addBackend("ort_tensorrt");
                        else if (provider == "OpenVINOExecutionProvider") addBackend("ort_openvino");
                        else if (provider == "DmlExecutionProvider") addBackend("ort_directml");
                        else if (provider == "ROCMExecutionProvider") addBackend("ort_rocm");
                        else if (provider == "CoreMLExecutionProvider") addBackend("ort_coreml");
                    }
                }
                if (hasTrt) addBackend("tensorrt");
                if (hasOv) addBackend("openvino");
                if (hasPython) addBackend("python_shm");
            }
            fillOperators(info.mutable_operators());

            if (auto stub = controlStub()) {
                grpc::ClientContext ctx;
                ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(3));
                framedag::common::StatusReply rep;
                if (stub->RegisterWorker(&ctx, info, &rep).ok() && rep.ok()) {
                    registered = true;
                }
            }
        } else {
            double totalFps = 0.0;
            int active = 0;
            std::vector<std::shared_ptr<DagExecutor>> execs;
            {
                std::lock_guard<std::mutex> dlock(m_deployMutex);
                active = static_cast<int>(m_deployments.size());
                execs.reserve(m_deployments.size());
                for (const auto& [_, exec] : m_deployments) {
                    if (exec) execs.push_back(exec);
                }
            }
            for (const auto& exec : execs) {
                totalFps += exec->currentFps();
            }
            const auto up = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::steady_clock::now() - m_startTime)
                                .count();
            framedag::worker::HeartbeatRequest hb;
            hb.set_worker_id(m_config.workerId);
            hb.set_active_deployments(active);
            hb.set_total_fps(totalFps);
            hb.set_uptime_sec(up);
            if (auto stub = controlStub()) {
                grpc::ClientContext ctx;
                ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
                framedag::common::StatusReply rep;
                if (!stub->Heartbeat(&ctx, hb, &rep).ok()) {
                    registered = false;
                }
            }
        }
        std::unique_lock<std::mutex> lock(m_hbMutex);
        m_hbCv.wait_for(lock, std::chrono::seconds(2), [this, &st] {
            return !m_running.load(std::memory_order_acquire) || st.stop_requested();
        });
    }
}

void WorkerService::reportEventAsync(const framedag::common::FrameDAGEvent& ev)
{
    if (!hasControlStub()) return;
    {
        std::lock_guard<std::mutex> lock(m_eventMutex);
        constexpr size_t kMaxQueuedEvents = 4096;
        while (m_eventQueue.size() >= kMaxQueuedEvents) {
            m_eventQueue.pop_front();
        }
        m_eventQueue.push_back(ev);
    }
    m_eventCv.notify_one();
}

void WorkerService::eventSenderLoop(std::stop_token stop)
{
    while (!stop.stop_requested()) {
        bool isEvent = false;
        framedag::common::FrameDAGEvent ev;
        framedag::common::StreamStatusEvent statusEv;
        {
            std::unique_lock<std::mutex> lock(m_eventMutex);
            m_eventCv.wait(lock, [this, &stop] {
                return !m_running.load(std::memory_order_acquire) || stop.stop_requested() ||
                       !m_eventQueue.empty() || !m_statusQueue.empty();
            });
            if (!m_running.load(std::memory_order_acquire) || stop.stop_requested()) break;
            if (!m_eventQueue.empty()) {
                ev = std::move(m_eventQueue.front());
                m_eventQueue.pop_front();
                isEvent = true;
            } else if (!m_statusQueue.empty()) {
                statusEv = std::move(m_statusQueue.front());
                m_statusQueue.pop_front();
            } else {
                continue;
            }
        }
        auto stub = controlStub();
        if (!stub) continue;
        if (isEvent) {
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
            framedag::common::StatusReply rep;
            stub->ReportEvent(&ctx, ev, &rep);
        } else {
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
            framedag::common::StatusReply rep;
            stub->ReportStreamStatus(&ctx, statusEv, &rep);
        }
    }
}

void WorkerService::reportStreamStatusAsync(const StreamStatusUpdate& st)
{
    if (!hasControlStub()) return;
    framedag::common::StreamStatusEvent ev;
    ev.set_stream_id(st.streamId);
    ev.set_worker_id(m_config.workerId);
    ev.set_status(st.status);
    ev.set_fps(st.fps);
    ev.set_bitrate_kbps(st.bitrateKbps);
    ev.set_width(st.width);
    ev.set_height(st.height);
    ev.set_codec(st.codec);
    ev.set_last_error(st.lastError);
    ev.set_timestamp_ms(st.timestampMs);
    {
        std::lock_guard<std::mutex> lock(m_eventMutex);
        constexpr size_t kMaxQueuedStatuses = 1024;
        while (m_statusQueue.size() >= kMaxQueuedStatuses) {
            m_statusQueue.pop_front();
        }
        m_statusQueue.push_back(std::move(ev));
    }
    m_eventCv.notify_one();
}

void WorkerService::shutdown()
{
    {
        std::lock_guard<std::mutex> lock(m_eventMutex);
        if (!m_running.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
    }
    m_eventCv.notify_all();
    {
        std::lock_guard<std::mutex> lock(m_hbMutex);
    }
    m_hbCv.notify_all();

    if (m_hbThread.joinable()) {
        m_hbThread.request_stop();
        m_hbThread.join();
    }
    if (m_eventThread.joinable()) {
        m_eventThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(m_ctrlMutex);
        m_ctrlStub.reset();
    }

    std::unordered_map<std::string, std::shared_ptr<DagExecutor>> deployments;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        deployments.swap(m_deployments);
    }
    for (auto& [_, exec] : deployments) {
        if (exec) exec->stop();
    }
    m_streamHub.setStatusCallback({});
    m_streamHub.shutdown();
}

grpc::Status WorkerService::ListOperators(grpc::ServerContext*,
                                          const framedag::common::Empty*,
                                          framedag::worker::ListOperatorsReply* response)
{
    fillOperators(response->mutable_operators());
    return grpc::Status::OK;
}

grpc::Status WorkerService::DeployPipeline(grpc::ServerContext*,
                                           const framedag::worker::DeployRequest* request,
                                           framedag::common::StatusReply* response)
{
    std::unordered_map<std::string, std::string> models;
    for (const auto& [k, v] : request->model_paths()) {
        models[k] = v;
    }

    auto exec = std::make_shared<DagExecutor>(
        request->deployment_id(),
        request->pipeline_id(),
        m_config.workerId,
        &m_plugins,
        [this](const framedag::common::FrameDAGEvent& ev) { reportEventAsync(ev); });

    std::string err;
    if (!exec->init(request->pipeline_json(), models, err)) {
        response->set_ok(false);
        response->set_message(err);
        return grpc::Status::OK;
    }
    std::vector<StreamBinding> bindings;
    if (request->inputs_size() > 0) {
        for (int i = 0; i < request->inputs_size(); ++i) {
            const auto& inp = request->inputs(i);
            if (inp.stream_id().empty()) continue;
            StreamBinding b;
            b.name = inp.input_name().empty() ? ("input" + std::to_string(i)) : inp.input_name();
            b.streamId = inp.stream_id();
            if (inp.has_stream_config() && !inp.stream_config().stream_id().empty()) {
                b.hasAutoStart = true;
                b.autoStartCfg = protoToStreamConfig(inp.stream_config());
                b.autoStartCfg.streamId = b.streamId;
            }
            bindings.push_back(std::move(b));
        }
    } else if (!request->stream_id().empty()) {
        StreamBinding b;
        b.name = "frame";
        b.streamId = request->stream_id();
        if (request->has_stream_config() && !request->stream_config().stream_id().empty()) {
            b.hasAutoStart = true;
            b.autoStartCfg = protoToStreamConfig(request->stream_config());
            b.autoStartCfg.streamId = b.streamId;
        }
        bindings.push_back(std::move(b));
    }
    // Always attach the StreamHub so multi-input source configs in the DAG can
    // also subscribe to already-running streams when the RPC carries no inputs.
    exec->bindStreams(&m_streamHub, bindings);
    if (request->has_initial_activation()) {
        exec->setActivation(protoToActivation(request->initial_activation()));
    }
    if (!exec->start(err)) {
        response->set_ok(false);
        response->set_message(err);
        return grpc::Status::OK;
    }

    std::shared_ptr<DagExecutor> oldExec;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        if (auto it = m_deployments.find(request->deployment_id());
            it != m_deployments.end()) {
            oldExec = it->second;
            it->second = exec;
        } else {
            m_deployments[request->deployment_id()] = exec;
        }
    }
    if (oldExec && oldExec != exec) {
        oldExec->stop();
    }

    response->set_ok(true);
    response->set_message("deployed");
    return grpc::Status::OK;
}

grpc::Status WorkerService::StopPipeline(grpc::ServerContext*,
                                         const framedag::worker::StopDeployRequest* request,
                                         framedag::common::StatusReply* response)
{
    std::shared_ptr<DagExecutor> exec;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        auto it = m_deployments.find(request->deployment_id());
        if (it == m_deployments.end()) {
            response->set_ok(false);
            response->set_message("deployment not found");
            return grpc::Status::OK;
        }
        exec = it->second;
        m_deployments.erase(it);
    }
    exec->stop();
    response->set_ok(true);
    response->set_message("stopped");
    return grpc::Status::OK;
}

grpc::Status WorkerService::UpdateNodeConfig(grpc::ServerContext*,
                                             const framedag::worker::UpdateNodeConfigRequest* request,
                                             framedag::common::StatusReply* response)
{
    std::shared_ptr<DagExecutor> exec;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        auto it = m_deployments.find(request->deployment_id());
        if (it == m_deployments.end()) {
            response->set_ok(false);
            response->set_message("deployment not found");
            return grpc::Status::OK;
        }
        exec = it->second;
    }
    std::string err;
    if (!exec->updateNodeConfig(request->node_id(), request->patch_json(), err)) {
        response->set_ok(false);
        response->set_message(err);
        return grpc::Status::OK;
    }
    response->set_ok(true);
    response->set_message("updated");
    return grpc::Status::OK;
}

grpc::Status WorkerService::DebugSingleFrame(grpc::ServerContext*,
                                             const framedag::worker::DebugFrameRequest* request,
                                             framedag::worker::DebugFrameReply* response)
{
    std::unordered_map<std::string, std::string> models;
    for (const auto& [k, v] : request->model_paths()) {
        models[k] = v;
    }
    const std::string& bytes = request->image_bytes();
    DagExecutor::debugSingleFrame(
        request->pipeline_json(),
        reinterpret_cast<const uint8_t*>(bytes.data()),
        bytes.size(),
        models,
        &m_plugins,
        *response);
    return grpc::Status::OK;
}

grpc::Status WorkerService::BenchmarkModel(grpc::ServerContext*,
                                           const framedag::worker::BenchmarkModelRequest* request,
                                           framedag::worker::BenchmarkModelReply* response)
{
    try {
        nlohmann::json cfg = json::object();
        cfg["backend"] = request->backend().empty() ? "cpu" : request->backend();
        if (!request->backend_options_json().empty()) {
            auto opts = json::parse(request->backend_options_json(), nullptr, false);
            if (opts.is_discarded() || !opts.is_object()) {
                response->set_ok(false);
                response->set_error("invalid backend_options_json (expected JSON object)");
                return grpc::Status::OK;
            }
            cfg["backend_options"] = opts;
        }
        const std::string requested = framedag_ort::canonicalBackendFromConfig(cfg);

        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "FrameDAGBenchmark");
        std::string resolvedBackend = "cpu";
        std::string warning;
        std::string backendErr;
        (void)warning;
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(2);
        if (!framedag_ort::configureSessionOptions(
                opts, cfg, resolvedBackend, warning, backendErr)) {
            response->set_ok(false);
            response->set_error(backendErr);
            return grpc::Status::OK;
        }
        std::unique_ptr<Ort::Session> session;
        try {
            session = std::make_unique<Ort::Session>(env, request->model_path().c_str(), opts);
        } catch (const std::exception& ex) {
            if (resolvedBackend != "cpu") {
                resolvedBackend = "cpu";
                Ort::SessionOptions fallback;
                fallback.SetIntraOpNumThreads(2);
                session = std::make_unique<Ort::Session>(
                    env, request->model_path().c_str(), fallback);
            } else {
                throw;
            }
        }

        Ort::AllocatorWithDefaultOptions alloc;
        json inNames = json::array();
        json inShapes = json::array();
        const size_t inputCount = session->GetInputCount();
        std::vector<std::string> inNameStrs;
        inNameStrs.reserve(inputCount);
        std::vector<std::vector<int64_t>> resolvedInShapes;
        resolvedInShapes.reserve(inputCount);

        for (size_t i = 0; i < inputCount; ++i) {
            auto name = session->GetInputNameAllocated(i, alloc);
            inNameStrs.emplace_back(name.get());
            inNames.push_back(name.get());
            auto shape = session->GetInputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape();
            inShapes.push_back(shape);
            for (size_t d = 0; d < shape.size(); ++d) {
                if (shape[d] <= 0) {
                    if (d == 0) shape[d] = 1;
                    else if (d == 2) shape[d] = request->input_height() > 0 ? request->input_height() : 640;
                    else if (d == 3) shape[d] = request->input_width() > 0 ? request->input_width() : 640;
                    else shape[d] = 3;
                }
            }
            resolvedInShapes.push_back(std::move(shape));
        }

        json outNames = json::array();
        json outShapes = json::array();
        const size_t outputCount = session->GetOutputCount();
        std::vector<std::string> outNameStrs;
        outNameStrs.reserve(outputCount);
        for (size_t i = 0; i < outputCount; ++i) {
            auto name = session->GetOutputNameAllocated(i, alloc);
            outNameStrs.emplace_back(name.get());
            outNames.push_back(name.get());
            outShapes.push_back(session->GetOutputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape());
        }

        std::vector<const char*> inPtrs;
        inPtrs.reserve(inNameStrs.size());
        std::vector<std::vector<float>> buffers;
        buffers.reserve(inNameStrs.size());
        std::vector<Ort::Value> tensors;
        tensors.reserve(inNameStrs.size());
        Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        for (size_t i = 0; i < inNameStrs.size(); ++i) {
            inPtrs.push_back(inNameStrs[i].c_str());
            size_t total = 1;
            for (auto d : resolvedInShapes[i]) total *= static_cast<size_t>(std::max<int64_t>(1, d));
            buffers.emplace_back(total, 0.5f);
            tensors.push_back(Ort::Value::CreateTensor<float>(
                memInfo, buffers.back().data(), buffers.back().size(),
                resolvedInShapes[i].data(), resolvedInShapes[i].size()));
        }
        std::vector<const char*> outPtrs;
        outPtrs.reserve(outNameStrs.size());
        for (const auto& s : outNameStrs) outPtrs.push_back(s.c_str());

        const int warmup = std::clamp(request->warmup_runs(), 0, 20);
        const int runs = std::clamp(request->benchmark_runs() > 0 ? request->benchmark_runs() : 10, 1, 100);
        for (int i = 0; i < warmup; ++i) {
            session->Run(Ort::RunOptions{nullptr}, inPtrs.data(), tensors.data(), tensors.size(),
                         outPtrs.data(), outPtrs.size());
        }

        std::vector<double> latenciesMs;
        latenciesMs.reserve(static_cast<size_t>(runs));
        for (int i = 0; i < runs; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            session->Run(Ort::RunOptions{nullptr}, inPtrs.data(), tensors.data(), tensors.size(),
                         outPtrs.data(), outPtrs.size());
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count();
            latenciesMs.push_back(ms);
        }
        std::sort(latenciesMs.begin(), latenciesMs.end());
        const double meanMs =
            std::accumulate(latenciesMs.begin(), latenciesMs.end(), 0.0) / latenciesMs.size();

        response->set_ok(true);
        response->set_backend(requested.empty() ? "cpu" : requested);
        response->set_resolved_backend(resolvedBackend);
        response->set_fps(meanMs > 1e-6 ? 1000.0 / meanMs : 0.0);
        response->set_p50_ms(percentile(latenciesMs, 0.50));
        response->set_p95_ms(percentile(latenciesMs, 0.95));
        response->set_p99_ms(percentile(latenciesMs, 0.99));
        response->set_input_names_json(inNames.dump());
        response->set_output_names_json(outNames.dump());
        response->set_input_shapes_json(inShapes.dump());
        response->set_output_shapes_json(outShapes.dump());
    } catch (const std::exception& ex) {
        response->set_ok(false);
        response->set_error(ex.what());
    }
    return grpc::Status::OK;
}

grpc::Status WorkerService::StreamOverlay(
    grpc::ServerContext* context,
    const framedag::worker::OverlayFrameRequest* request,
    grpc::ServerWriter<framedag::worker::OverlayFrame>* writer)
{
    uint64_t lastFrameId = 0;
    while (!(context && context->IsCancelled()) &&
           m_running.load(std::memory_order_acquire)) {
        std::shared_ptr<DagExecutor> exec;
        {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            auto it = m_deployments.find(request->deployment_id());
            if (it != m_deployments.end()) exec = it->second;
        }
        if (!exec) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND, "deployment not running");
        }
        // Cheap frame-id check returns the shared immutable snapshot without
        // copying JPEG/annotations unless a new frame actually arrived.
        std::shared_ptr<const OverlaySnapshot> snap;
        if (!exec->latestSnapshotIfNewer(lastFrameId, snap) || !snap ||
            snap->jpeg.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            continue;
        }
        lastFrameId = snap->frameId;
        framedag::worker::OverlayFrame out;
        out.set_deployment_id(request->deployment_id());
        out.set_frame_id(snap->frameId);
        out.set_timestamp_ms(snap->timestampMs);
        out.set_width(snap->width);
        out.set_height(snap->height);
        out.set_fps(snap->fps);
        out.set_dropped_frames(snap->droppedFrames);
        out.set_preview_jpeg(snap->jpeg.data(), snap->jpeg.size());
        out.set_annotations_json(snap->annotationsJson);
        out.set_node_timings_json(snap->nodeTimingsJson);
        out.set_activation_state(snap->activationState);
        out.set_activation_reason(snap->activationReason);
        out.set_alert_enabled(snap->alertEnabled);
        for (const auto& ev : snap->events) {
            *out.add_events() = ev;
        }
        if (!writer->Write(out)) break;
    }
    return grpc::Status::OK;
}

grpc::Status WorkerService::ProbeStream(grpc::ServerContext*,
                                        const framedag::worker::ProbeStreamRequest* request,
                                        framedag::worker::ProbeStreamReply* response)
{
    StreamConfig cfg = protoToStreamConfig(*request);
    if (cfg.protocol == "whep") cfg.ingestMode = "webrtc";

    StreamProbeInfo info;
    std::string err;
    const int timeoutMs = request->timeout_ms() > 0 ? request->timeout_ms() : 8000;
    if (!StreamHub::probeStream(cfg, timeoutMs, info, err)) {
        response->set_ok(false);
        response->set_error(err);
        return grpc::Status::OK;
    }
    response->set_ok(true);
    auto* pi = response->mutable_info();
    pi->set_codec(info.codec);
    pi->set_width(info.width);
    pi->set_height(info.height);
    pi->set_fps(info.fps);
    pi->set_bitrate_kbps(info.bitrateKbps);
    if (!info.firstFrameJpeg.empty()) {
        pi->set_first_frame_jpeg(info.firstFrameJpeg.data(), info.firstFrameJpeg.size());
    }
    return grpc::Status::OK;
}

grpc::Status WorkerService::StartStream(grpc::ServerContext*,
                                        const framedag::worker::StreamConfigRequest* request,
                                        framedag::common::StatusReply* response)
{
    auto cfg = protoToStreamConfig(*request);
    std::string err;
    const bool ok = m_streamHub.startStream(cfg, err);
    response->set_ok(ok);
    response->set_message(ok ? "stream_started" : err);
    return grpc::Status::OK;
}

grpc::Status WorkerService::StopStream(grpc::ServerContext*,
                                       const framedag::worker::StreamIdRequest* request,
                                       framedag::common::StatusReply* response)
{
    m_streamHub.stopStream(request->stream_id());
    response->set_ok(true);
    response->set_message("stream_stopped");
    return grpc::Status::OK;
}

grpc::Status WorkerService::StreamPreview(
    grpc::ServerContext* context,
    const framedag::worker::StreamIdRequest* request,
    grpc::ServerWriter<framedag::worker::OverlayFrame>* writer)
{
    const std::string sid = request->stream_id();
    auto sub = m_streamHub.subscribe(
        sid, StreamSubscriberOptions{.targetFps = 10, .queueCapacity = 2, .dropOldest = true},
        nullptr);
    if (!sub) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, "stream not active");
    }
    struct UnsubGuard {
        StreamHub* hub;
        std::shared_ptr<StreamSubscriber> sub;
        ~UnsubGuard() { hub->unsubscribe(sub); }
    } guard{&m_streamHub, sub};

    while (!(context && context->IsCancelled()) &&
           m_running.load(std::memory_order_acquire)) {
        HubFrame hf;
        if (!sub->pop(hf, 200)) continue;
        if (!hf.image || hf.image->empty()) continue;
        auto jpg = hf.image->encodeJpeg(75);
        framedag::worker::OverlayFrame out;
        out.set_deployment_id(sid);
        out.set_frame_id(hf.frameId);
        out.set_timestamp_ms(hf.timestampMs);
        out.set_width(hf.image->width());
        out.set_height(hf.image->height());
        out.set_fps(10.0);
        out.set_preview_jpeg(jpg.data(), jpg.size());
        out.set_annotations_json("{}");
        out.set_node_timings_json("{}");
        out.set_activation_state("PREVIEW");
        out.set_activation_reason("bare_stream");
        out.set_alert_enabled(false);
        if (!writer->Write(out)) break;
    }
    return grpc::Status::OK;
}

grpc::Status WorkerService::SetDeploymentActivation(
    grpc::ServerContext*,
    const framedag::worker::ActivationUpdateRequest* request,
    framedag::common::StatusReply* response)
{
    std::shared_ptr<DagExecutor> exec;
    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        auto it = m_deployments.find(request->deployment_id());
        if (it != m_deployments.end()) exec = it->second;
    }
    if (!exec) {
        response->set_ok(false);
        response->set_message("deployment not found");
        return grpc::Status::OK;
    }
    exec->setActivation(protoToActivation(*request));
    response->set_ok(true);
    response->set_message("activation_updated");
    return grpc::Status::OK;
}

grpc::Status WorkerService::ScanDevices(
    grpc::ServerContext* context,
    const framedag::worker::ScanDevicesRequest* request,
    grpc::ServerWriter<framedag::common::DiscoveredDevice>* writer)
{
    framedag_device::DeviceScanOptions opts;
    opts.protocols.clear();
    for (const auto& p : request->protocols()) {
        opts.protocols.push_back(p);
    }
    opts.cidr = request->cidr();
    opts.timeoutMs = request->timeout_ms() > 0 ? request->timeout_ms() : 2500;
    if (!request->extra_json().empty()) {
        auto ej = json::parse(request->extra_json(), nullptr, false);
        if (!ej.is_discarded() && ej.is_object()) {
            opts.targetIpOverride = ej.value("target_ip_override", "");
            opts.sadpPortOverride = ej.value("sadp_port_override", 0);
            opts.onvifPortOverride = ej.value("onvif_port_override", 0);
            opts.dhipPortOverride = ej.value("dhip_port_override", 0);
            opts.mdnsPortOverride = ej.value("mdns_port_override", 0);
            opts.loopbackOnly = ej.value("loopback_only", false);
        }
    }

    // DeviceScannerHub invokes onFound while holding its internal discovery
    // deduplication lock. Enqueue discovered devices here and perform the
    // potentially blocking gRPC writer->Write() calls on a dedicated thread.
    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<framedag_device::DiscoveredDeviceInfo> queue;
    bool scanDone = false;
    std::atomic<bool> writeOk{true};

    std::jthread writerThread([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
            framedag_device::DiscoveredDeviceInfo d;
            {
                std::unique_lock<std::mutex> lock(queueMutex);
                queueCv.wait(lock, [&] {
                    return scanDone || stop.stop_requested() || !queue.empty();
                });
                if (stop.stop_requested() || (queue.empty() && scanDone)) break;
                if (!writeOk.load(std::memory_order_acquire)) break;
                d = std::move(queue.front());
                queue.pop_front();
            }
            if (context && context->IsCancelled()) {
                writeOk.store(false, std::memory_order_release);
                break;
            }
            framedag::common::DiscoveredDevice out;
            out.set_protocol(d.protocol);
            out.set_vendor(d.vendor);
            out.set_model(d.model);
            out.set_serial_number(d.serialNumber);
            out.set_mac_address(d.macAddress);
            out.set_host(d.host);
            out.set_port(d.port);
            out.set_rtsp_port(d.rtspPort);
            out.set_xaddr(d.xaddr);
            out.set_endpoint_uuid(d.endpointUuid);
            out.set_firmware_version(d.firmwareVersion);
            out.set_activated(d.activated);
            out.set_channel_count(d.channelCount);
            out.set_extra_json(d.extra.dump());
            if (!writer->Write(out)) {
                writeOk.store(false, std::memory_order_release);
                break;
            }
        }
    });

    const auto finishScan = [&] {
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            scanDone = true;
        }
        queueCv.notify_all();
    };

    try {
        framedag_device::DeviceScannerHub::scan(
            opts, [&](const framedag_device::DiscoveredDeviceInfo& d) {
                if (!writeOk.load(std::memory_order_acquire)) return;
                {
                    std::lock_guard<std::mutex> lock(queueMutex);
                    if (!writeOk.load(std::memory_order_acquire)) return;
                    queue.push_back(d);
                }
                queueCv.notify_one();
            });
    } catch (...) {
        finishScan();
        if (writerThread.joinable()) writerThread.join();
        throw;
    }
    finishScan();
    if (writerThread.joinable()) writerThread.join();
    return grpc::Status::OK;
}

grpc::Status WorkerService::ProbeDevice(
    grpc::ServerContext*,
    const framedag::worker::ProbeDeviceRequest* request,
    framedag::worker::ProbeDeviceReply* response)
{
    json auth = json::object();
    if (!request->auth_json().empty()) {
        auto parsed = json::parse(request->auth_json(), nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) auth = parsed;
    }
    const int timeoutMs = request->timeout_ms() > 0 ? request->timeout_ms() : 4000;
    framedag_device::DeviceProbeResult pr;

    if (request->protocol() == "hik_sadp") {
        pr = framedag_device::IsapiClient::probeDevice(
            request->host(), request->port() > 0 ? request->port() : 80,
            request->rtsp_port() > 0 ? request->rtsp_port() : 554, auth, timeoutMs);
    } else if (request->protocol() == "onvif") {
        const std::string target = !request->xaddr().empty() ? request->xaddr() : request->host();
        pr = framedag_device::OnvifClient::probeDevice(
            target, request->port() > 0 ? request->port() : 80, auth, timeoutMs);
    } else if (request->protocol() == "dahua_dhip") {
        pr.ok = true;
        pr.vendor = "Dahua";
        pr.model = "Dahua IPC/NVR";
        pr.capabilities = {{"rtsp", true}, {"ptz", false}};
        framedag_device::DeviceChannelInfo ch;
        ch.channelNo = 1;
        ch.externalId = "1";
        ch.name = "通道 1";
        ch.status = "online";
        const int rtspPort = request->rtsp_port() > 0 ? request->rtsp_port() : 554;
        ch.profiles = json::array({
            {{"profile", "main"}, {"token", "1_0"}, {"codec", "h264"}, {"width", 1920}, {"height", 1080}, {"fps", 25},
             {"uri", "rtsp://" + request->host() + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=0"}},
            {{"profile", "sub"}, {"token", "1_1"}, {"codec", "h264"}, {"width", 640}, {"height", 360}, {"fps", 15},
             {"uri", "rtsp://" + request->host() + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=1"}},
        });
        pr.channels.push_back(std::move(ch));
    } else if (request->protocol() == "v4l2") {
        pr.ok = true;
        pr.vendor = "V4L2";
        pr.model = request->host();
        pr.capabilities = {{"v4l2", true}};
        framedag_device::DeviceChannelInfo ch;
        ch.channelNo = 1;
        ch.externalId = request->host();
        ch.name = request->host();
        ch.status = "online";
        ch.profiles = json::array({
            {{"profile", "main"}, {"token", "v4l2"}, {"codec", "raw"}, {"width", 640}, {"height", 480}, {"fps", 30},
             {"uri", request->host()}},
        });
        pr.channels.push_back(std::move(ch));
    } else {
        // Generic RTSP / mDNS / CIDR / manual fallback
        pr.ok = true;
        pr.vendor = "Generic";
        pr.model = "IP Camera";
        pr.capabilities = {{"rtsp", true}};
        framedag_device::DeviceChannelInfo ch;
        ch.channelNo = 1;
        ch.externalId = "1";
        ch.name = "通道 1";
        ch.status = "online";
        const int rtspPort = request->rtsp_port() > 0 ? request->rtsp_port() : 554;
        ch.profiles = json::array({
            {{"profile", "main"}, {"token", "main"}, {"codec", "h264"}, {"width", 1920}, {"height", 1080}, {"fps", 25},
             {"uri", "rtsp://" + request->host() + ":" + std::to_string(rtspPort) + "/stream1"}},
        });
        pr.channels.push_back(std::move(ch));
    }

    response->set_ok(pr.ok);
    response->set_error(pr.error);
    response->set_vendor(pr.vendor);
    response->set_model(pr.model);
    response->set_serial_number(pr.serialNumber);
    response->set_mac_address(pr.macAddress);
    response->set_firmware_version(pr.firmwareVersion);
    response->set_capabilities_json(pr.capabilities.dump());
    for (const auto& ch : pr.channels) {
        auto* out = response->add_channels();
        out->set_channel_no(ch.channelNo);
        out->set_external_id(ch.externalId);
        out->set_name(ch.name);
        out->set_status(ch.status);
        out->set_ptz_supported(ch.ptzSupported);
        out->set_profiles_json(ch.profiles.dump());
        out->set_extra_json(ch.extra.dump());
    }
    return grpc::Status::OK;
}

grpc::Status WorkerService::ControlDevicePtz(
    grpc::ServerContext*,
    const framedag::worker::PtzControlRequest* request,
    framedag::common::StatusReply* response)
{
    framedag_device::PtzCommand cmd;
    cmd.protocol = request->protocol();
    cmd.host = request->host();
    cmd.port = request->port() > 0 ? request->port() : 80;
    cmd.xaddr = request->xaddr();
    cmd.channelExternalId = request->channel_external_id();
    cmd.channelNo = request->channel_no() > 0 ? request->channel_no() : 1;
    cmd.action = request->action();
    cmd.speed = request->speed() > 0.0 ? request->speed() : 0.5;
    cmd.presetId = request->preset_id() > 0 ? request->preset_id() : 1;
    if (!request->auth_json().empty()) {
        auto parsed = json::parse(request->auth_json(), nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) cmd.auth = parsed;
    }

    std::string msg;
    bool ok = false;
    if (cmd.protocol == "hik_sadp") {
        ok = framedag_device::IsapiClient::controlPtz(cmd, msg);
    } else if (cmd.protocol == "onvif") {
        ok = framedag_device::OnvifClient::controlPtz(cmd, msg);
    } else {
        msg = "PTZ not handled by worker for protocol: " + cmd.protocol;
    }
    response->set_ok(ok);
    response->set_message(msg);
    return grpc::Status::OK;
}

grpc::Status WorkerService::DeviceMaintenance(
    grpc::ServerContext*,
    const framedag::worker::DeviceMaintenanceRequest* request,
    framedag::common::StatusReply* response)
{
    framedag_device::MaintenanceRequest req;
    req.protocol = request->protocol();
    req.host = request->host();
    req.port = request->port() > 0 ? request->port() : 80;
    req.xaddr = request->xaddr();
    req.action = request->action();
    if (!request->auth_json().empty()) {
        auto parsed = json::parse(request->auth_json(), nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) req.auth = parsed;
    }

    std::string msg;
    bool ok = false;
    if (req.protocol == "hik_sadp") {
        ok = framedag_device::IsapiClient::maintenance(req, msg);
    } else if (req.protocol == "onvif") {
        ok = framedag_device::OnvifClient::maintenance(req, msg);
    } else {
        ok = true;
        msg = "maintenance_not_required";
    }
    response->set_ok(ok);
    response->set_message(msg);
    return grpc::Status::OK;
}

grpc::Status WorkerService::OpenGb28181Receiver(
    grpc::ServerContext*,
    const framedag::worker::Gb28181ReceiverRequest* request,
    framedag::worker::Gb28181ReceiverReply* response)
{
    std::string listenIp;
    uint16_t listenPort = 0;
    std::string err;
    const bool ok = m_streamHub.openGb28181Receiver(
        request->stream_id(),
        request->bind_ip().empty() ? m_config.grpcIp : request->bind_ip(),
        static_cast<uint16_t>(request->preferred_port()),
        request->ssrc(),
        request->use_tcp(),
        listenIp,
        listenPort,
        err);
    response->set_ok(ok);
    response->set_error(err);
    response->set_listen_ip(listenIp);
    response->set_listen_port(static_cast<int32_t>(listenPort));
    response->set_ssrc(request->ssrc());
    return grpc::Status::OK;
}

} // namespace framedag_engine
