// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#include "WorkerService.h"

#include <algorithm>
#include <chrono>
#include <numeric>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <onnxruntime_cxx_api.h>

namespace vision_engine {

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
    google::protobuf::RepeatedPtrField<vision::common::OperatorDescriptor>* out)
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
        p->set_type("frame");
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
        p->set_type("frame");
    }
    {
        auto* op = out->Add();
        op->set_type_id("sink.whip_preview");
        op->set_display_name("实时预览输出 (WHEP/WS)");
        op->set_category("sink");
        op->set_runtime("cpp");
        op->set_description("输出结构化标注流与实时画面预览（支持按需对接 owt_portal WHEP）");
        op->set_config_json_schema(R"JSON({
          "type": "object",
          "properties": {
            "portal_url": { "type": "string", "title": "OWT WHIP URL (可选)", "default": "" }
          }
        })JSON");
        auto* p = op->add_input_ports();
        p->set_name("frame");
        p->set_type("frame");
    }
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
        m_ctrlStub = vision::worker::VisionControlService::NewStub(ch);
    }
    return true;
}

void WorkerService::fillOperators(
    google::protobuf::RepeatedPtrField<vision::common::OperatorDescriptor>* out) const
{
    addBuiltInPseudoOperators(out);
    for (const auto& lo : m_plugins.listOperators()) {
        const auto* d = lo.descriptor;
        auto* op = out->Add();
        op->set_type_id(d->type_id ? d->type_id : "");
        op->set_display_name(d->display_name ? d->display_name : "");
        op->set_category(d->category ? d->category : "cv_classic");
        op->set_runtime(d->runtime ? d->runtime : "cpp");
        op->set_description(d->description ? d->description : "");
        op->set_config_json_schema(d->config_json_schema ? d->config_json_schema : "{}");
        for (size_t i = 0; i < d->input_port_count; ++i) {
            auto* p = op->add_input_ports();
            p->set_name(d->input_ports[i].name);
            p->set_type(d->input_ports[i].type);
        }
        for (size_t i = 0; i < d->output_port_count; ++i) {
            auto* p = op->add_output_ports();
            p->set_name(d->output_ports[i].name);
            p->set_type(d->output_ports[i].type);
        }
    }
}

void WorkerService::startHeartbeatLoop(uint16_t boundPort)
{
    m_boundPort = boundPort;
    if (!m_ctrlStub) return;

    m_hbThread = std::thread([this] {
        bool registered = false;
        while (m_running.load(std::memory_order_acquire)) {
            if (!registered) {
                vision::worker::WorkerInfo info;
                info.set_worker_id(m_config.workerId);
                info.set_host(m_config.grpcIp);
                info.set_grpc_port(m_boundPort);
                info.set_cpu_cores(std::max(1u, std::thread::hardware_concurrency()));
                info.set_memory_total_mb(16384);
                info.set_gpu_info("CPU (CUDA/TensorRT ready)");
                info.add_backends("opencv");
                info.add_backends("ort_cpu");
                info.add_backends("python_shm");
                fillOperators(info.mutable_operators());

                grpc::ClientContext ctx;
                ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(3));
                vision::common::StatusReply rep;
                std::lock_guard<std::mutex> lock(m_ctrlMutex);
                if (m_ctrlStub && m_ctrlStub->RegisterWorker(&ctx, info, &rep).ok() && rep.ok()) {
                    registered = true;
                }
            } else {
                double totalFps = 0.0;
                int active = 0;
                {
                    std::lock_guard<std::mutex> dlock(m_deployMutex);
                    active = static_cast<int>(m_deployments.size());
                    for (const auto& [_, exec] : m_deployments) {
                        totalFps += exec->currentFps();
                    }
                }
                const auto up = std::chrono::duration_cast<std::chrono::seconds>(
                                    std::chrono::steady_clock::now() - m_startTime)
                                    .count();
                vision::worker::HeartbeatRequest hb;
                hb.set_worker_id(m_config.workerId);
                hb.set_active_deployments(active);
                hb.set_total_fps(totalFps);
                hb.set_uptime_sec(up);
                grpc::ClientContext ctx;
                ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
                vision::common::StatusReply rep;
                std::lock_guard<std::mutex> lock(m_ctrlMutex);
                if (m_ctrlStub && !m_ctrlStub->Heartbeat(&ctx, hb, &rep).ok()) {
                    registered = false;
                }
            }
            for (int i = 0; i < 20 && m_running.load(std::memory_order_acquire); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    });
}

void WorkerService::reportEventAsync(const vision::common::VisionEvent& ev)
{
    if (!m_ctrlStub) return;
    std::lock_guard<std::mutex> lock(m_ctrlMutex);
    if (!m_ctrlStub) return;
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    vision::common::StatusReply rep;
    m_ctrlStub->ReportEvent(&ctx, ev, &rep);
}

void WorkerService::shutdown()
{
    if (!m_running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (m_hbThread.joinable()) {
        m_hbThread.join();
    }
    std::lock_guard<std::mutex> lock(m_deployMutex);
    for (auto& [_, exec] : m_deployments) {
        exec->stop();
    }
    m_deployments.clear();
}

grpc::Status WorkerService::ListOperators(grpc::ServerContext*,
                                          const vision::common::Empty*,
                                          vision::worker::ListOperatorsReply* response)
{
    fillOperators(response->mutable_operators());
    return grpc::Status::OK;
}

grpc::Status WorkerService::DeployPipeline(grpc::ServerContext*,
                                           const vision::worker::DeployRequest* request,
                                           vision::common::StatusReply* response)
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
        [this](const vision::common::VisionEvent& ev) { reportEventAsync(ev); });

    std::string err;
    if (!exec->init(request->pipeline_json(), models, err)) {
        response->set_ok(false);
        response->set_message(err);
        return grpc::Status::OK;
    }
    if (!exec->start(err)) {
        response->set_ok(false);
        response->set_message(err);
        return grpc::Status::OK;
    }

    {
        std::lock_guard<std::mutex> lock(m_deployMutex);
        auto it = m_deployments.find(request->deployment_id());
        if (it != m_deployments.end()) {
            it->second->stop();
        }
        m_deployments[request->deployment_id()] = std::move(exec);
    }

    response->set_ok(true);
    response->set_message("deployed");
    return grpc::Status::OK;
}

grpc::Status WorkerService::StopPipeline(grpc::ServerContext*,
                                         const vision::worker::StopDeployRequest* request,
                                         vision::common::StatusReply* response)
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
                                             const vision::worker::UpdateNodeConfigRequest* request,
                                             vision::common::StatusReply* response)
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
                                             const vision::worker::DebugFrameRequest* request,
                                             vision::worker::DebugFrameReply* response)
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
                                           const vision::worker::BenchmarkModelRequest* request,
                                           vision::worker::BenchmarkModelReply* response)
{
    try {
        Ort::Env env(ORT_LOGGING_LEVEL_WARNING, "VisionBenchmark");
        Ort::SessionOptions opts;
        opts.SetIntraOpNumThreads(2);
        Ort::Session session(env, request->model_path().c_str(), opts);

        Ort::AllocatorWithDefaultOptions alloc;
        json inNames = json::array();
        json inShapes = json::array();
        std::vector<std::string> inNameStrs;
        std::vector<std::vector<int64_t>> resolvedInShapes;

        for (size_t i = 0; i < session.GetInputCount(); ++i) {
            auto name = session.GetInputNameAllocated(i, alloc);
            inNameStrs.emplace_back(name.get());
            inNames.push_back(name.get());
            auto shape = session.GetInputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape();
            inShapes.push_back(shape);
            for (size_t d = 0; d < shape.size(); ++d) {
                if (shape[d] <= 0) {
                    if (d == 0) shape[d] = 1;
                    else if (d == 2) shape[d] = request->input_height() > 0 ? request->input_height() : 640;
                    else if (d == 3) shape[d] = request->input_width() > 0 ? request->input_width() : 640;
                    else shape[d] = 3;
                }
            }
            resolvedInShapes.push_back(shape);
        }

        json outNames = json::array();
        json outShapes = json::array();
        std::vector<std::string> outNameStrs;
        for (size_t i = 0; i < session.GetOutputCount(); ++i) {
            auto name = session.GetOutputNameAllocated(i, alloc);
            outNameStrs.emplace_back(name.get());
            outNames.push_back(name.get());
            outShapes.push_back(session.GetOutputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape());
        }

        std::vector<const char*> inPtrs;
        std::vector<std::vector<float>> buffers;
        std::vector<Ort::Value> tensors;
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
        for (const auto& s : outNameStrs) outPtrs.push_back(s.c_str());

        const int warmup = std::clamp(request->warmup_runs(), 0, 20);
        const int runs = std::clamp(request->benchmark_runs() > 0 ? request->benchmark_runs() : 10, 1, 100);
        for (int i = 0; i < warmup; ++i) {
            session.Run(Ort::RunOptions{nullptr}, inPtrs.data(), tensors.data(), tensors.size(),
                        outPtrs.data(), outPtrs.size());
        }

        std::vector<double> latenciesMs;
        latenciesMs.reserve(static_cast<size_t>(runs));
        for (int i = 0; i < runs; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            session.Run(Ort::RunOptions{nullptr}, inPtrs.data(), tensors.data(), tensors.size(),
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
        response->set_backend(request->backend().empty() ? "cpu" : request->backend());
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
    const vision::worker::OverlayFrameRequest* request,
    grpc::ServerWriter<vision::worker::OverlayFrame>* writer)
{
    uint64_t lastFrameId = 0;
    while (!context->IsCancelled() && m_running.load(std::memory_order_acquire)) {
        std::shared_ptr<DagExecutor> exec;
        {
            std::lock_guard<std::mutex> lock(m_deployMutex);
            auto it = m_deployments.find(request->deployment_id());
            if (it != m_deployments.end()) exec = it->second;
        }
        if (!exec) {
            return grpc::Status(grpc::StatusCode::NOT_FOUND, "deployment not running");
        }
        auto snap = exec->latestSnapshot();
        if (snap.frameId > lastFrameId && !snap.jpeg.empty()) {
            lastFrameId = snap.frameId;
            vision::worker::OverlayFrame out;
            out.set_deployment_id(request->deployment_id());
            out.set_frame_id(snap.frameId);
            out.set_timestamp_ms(snap.timestampMs);
            out.set_width(snap.width);
            out.set_height(snap.height);
            out.set_fps(snap.fps);
            out.set_dropped_frames(snap.droppedFrames);
            out.set_preview_jpeg(snap.jpeg.data(), snap.jpeg.size());
            out.set_annotations_json(snap.annotationsJson);
            out.set_node_timings_json(snap.nodeTimingsJson);
            if (!writer->Write(out)) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    }
    return grpc::Status::OK;
}

} // namespace vision_engine
