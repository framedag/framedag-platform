#include <gtest/gtest.h>
#include <grpcpp/grpcpp.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>

#include <nlohmann/json.hpp>
#include <onnxruntime_cxx_api.h>

#include "OrtBackend.h"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "DagExecutor.h"
#include "PluginLoader.h"
#include "WorkerService.h"
#include "stream/StreamHub.h"

namespace {
std::vector<uint8_t> makeSyntheticJpeg() {
    cv::Mat img(360, 640, CV_8UC3, cv::Scalar(30, 30, 30));
    cv::rectangle(img, cv::Rect(180, 110, 120, 90), cv::Scalar(240, 240, 240), -1);
    std::vector<uint8_t> buf;
    cv::imencode(".jpg", img, buf);
    return buf;
}
} // namespace

TEST(EngineAndOrtTest, FullDagDebugFrameWithOrtAndTrackingAndHardExample) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    const int loaded = loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors);
    EXPECT_GE(loaded, 4) << "Expected at least 4 plugin libraries (CV + ORT + Tracking + Python)";
    EXPECT_GE(loader.listOperators().size(), 6u) << "Expected >= 6 operators registered";
    EXPECT_TRUE(errors.empty()) << (errors.empty() ? "" : errors[0]);

    const std::string yoloPath = std::string(FRAMEDAG_TEST_MODELS_DIR) + "/test_yolo.onnx";
    const std::string clsPath = std::string(FRAMEDAG_TEST_MODELS_DIR) + "/test_cls.onnx";

    nlohmann::json dag = {
        {"id", "ort-test"},
        {"execution_mode", "strict_deterministic"},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"}, {"type", "source.test_pattern"}, {"config", {}}},
             {{"id", "prep"}, {"type", "cv.preprocess"}, {"config", {{"blur_kernel", 3}}}},
             {{"id", "contour"},
              {"type", "cv.threshold_contour"},
              {"config", {{"threshold", 150}, {"min_area", 400}, {"label", "block"}}}},
             {{"id", "yolo"},
              {"type", "ort.yolo_detect"},
              {"config",
               {{"model_path", yoloPath},
                {"input_width", 64},
                {"input_height", 64},
                {"conf", 0.25},
                {"labels", nlohmann::json::array({"ok_part", "defect"})}}}},
             {{"id", "cls"},
              {"type", "ort.classifier"},
              {"config",
               {{"model_path", clsPath},
                {"labels", nlohmann::json::array({"normal", "scratch", "stain"})}}}},
             {{"id", "track"},
              {"type", "track.bytetrack"},
              {"config", {{"track_thresh", 0.4}, {"match_iou", 0.25}, {"max_lost", 10}}}},
             {{"id", "zone"},
              {"type", "rule.polygon_zone"},
              {"config",
               {{"debounce_ms", 0},
                {"zones",
                 nlohmann::json::array(
                     {{{"name", "main_zone"},
                       {"points",
                        nlohmann::json::array({{0, 0}, {640, 0}, {640, 360}, {0, 360}})}}})}}}},
             {{"id", "measure"},
              {"type", "cv.geometry_measure"},
              {"config", {{"mm_per_pixel", 0.25}, {"min_width_mm", 5.0}, {"max_width_mm", 80.0}}}},
             {{"id", "hard"},
              {"type", "sink.hard_example"},
              {"config", {{"min_conf", 0.25}, {"max_conf", 0.65}, {"max_per_min", 60}}}},
         })},
        {"edges",
         nlohmann::json::array({
             {{"from", "src"}, {"to", "prep"}},
             {{"from", "prep"}, {"to", "contour"}},
             {{"from", "contour"}, {"to", "yolo"}},
             {{"from", "yolo"}, {"to", "cls"}},
             {{"from", "cls"}, {"to", "track"}},
             {{"from", "track"}, {"to", "zone"}},
             {{"from", "zone"}, {"to", "measure"}},
             {{"from", "measure"}, {"to", "hard"}},
         })},
    };

    auto jpeg = makeSyntheticJpeg();
    framedag::worker::DebugFrameReply reply;
    const bool ok = framedag_engine::DagExecutor::debugSingleFrame(
        dag.dump(), jpeg.data(), jpeg.size(), {}, &loader, reply);
    ASSERT_TRUE(ok) << reply.error();
    EXPECT_TRUE(reply.ok()) << reply.error();
    EXPECT_GE(reply.nodes_size(), 8);

    auto finalAnn = nlohmann::json::parse(reply.final_annotations_json(), nullptr, false);
    ASSERT_FALSE(finalAnn.is_discarded());
    EXPECT_GE(finalAnn["detections"].size(), 2u);
    EXPECT_GE(finalAnn["measurements"].size(), 1u);
    EXPECT_GE(finalAnn["events"].size(), 1u);

    // Check ByteTrack assigned track_id >= 1
    bool hasTrackId = false;
    for (const auto& d : finalAnn["detections"]) {
        if (d.value("track_id", -1LL) > 0) hasTrackId = true;
    }
    EXPECT_TRUE(hasTrackId);

    // Check hard_example triggered on mid-confidence 0.48 detection from test_yolo.onnx
    EXPECT_TRUE(finalAnn.value("hard_example", false))
        << "Expected hard_example=true for 0.48 detection: " << finalAnn.dump();

    // Canonical Event v1 derived from inference/algorithm outputs and explicit rules.
    ASSERT_GT(reply.events_size(), 0);
    bool sawInferenceDetection = false;
    bool sawAlgorithmMeasurement = false;
    bool sawZoneIntrusion = false;
    bool sawNgJudgement = false;
    for (int i = 0; i < reply.events_size(); ++i) {
        const auto& ev = reply.events(i);
        EXPECT_EQ(ev.schema_version(), "1.0");
        EXPECT_FALSE(ev.event_type().empty());
        EXPECT_FALSE(ev.category().empty());
        if (ev.event_type() == "inference.detection") {
            sawInferenceDetection = true;
            EXPECT_EQ(ev.node_id(), "yolo");
            EXPECT_EQ(ev.operator_type(), "ort.yolo_detect");
            EXPECT_EQ(ev.source_runtime(), "onnxruntime");
            EXPECT_FALSE(ev.source_backend().empty());
            EXPECT_EQ(ev.category(), "inference");
            EXPECT_GE(ev.object_count(), 2);
            EXPECT_GT(ev.confidence(), 0.0);
            EXPECT_NE(ev.group_key().find("yolo:"), std::string::npos);
            auto payload = nlohmann::json::parse(ev.payload_json(), nullptr, false);
            ASSERT_FALSE(payload.is_discarded());
            EXPECT_TRUE(payload.contains("detections"));
            EXPECT_TRUE(payload.contains("labels"));
            EXPECT_NE(ev.tags_json().find("detection"), std::string::npos);
        } else if (ev.event_type() == "inference.classification") {
            EXPECT_EQ(ev.node_id(), "cls");
            EXPECT_EQ(ev.operator_type(), "ort.classifier");
            EXPECT_EQ(ev.source_runtime(), "onnxruntime");
            EXPECT_EQ(ev.category(), "inference");
        } else if (ev.event_type() == "algorithm.measurement") {
            sawAlgorithmMeasurement = true;
            EXPECT_TRUE(ev.node_id() == "contour" || ev.node_id() == "measure")
                << ev.node_id();
            EXPECT_TRUE(ev.operator_type() == "cv.threshold_contour" ||
                        ev.operator_type() == "cv.geometry_measure")
                << ev.operator_type();
            EXPECT_EQ(ev.source_runtime(), "opencv");
            auto payload = nlohmann::json::parse(ev.payload_json(), nullptr, false);
            ASSERT_FALSE(payload.is_discarded());
            EXPECT_TRUE(payload.contains("measurements"));
        } else if (ev.event_type() == "rule.zone_intrusion") {
            sawZoneIntrusion = true;
            EXPECT_EQ(ev.kind(), "zone_intrusion");
            EXPECT_EQ(ev.node_id(), "zone");
            EXPECT_EQ(ev.category(), "rule");
            auto payload = nlohmann::json::parse(ev.payload_json(), nullptr, false);
            ASSERT_FALSE(payload.is_discarded());
            EXPECT_TRUE(payload.contains("eventPayload"));
            EXPECT_TRUE(payload.contains("detections"));
        } else if (ev.event_type() == "quality.judgement") {
            sawNgJudgement = true;
            EXPECT_EQ(ev.category(), "quality");
            EXPECT_EQ(ev.severity(), "critical");
        }
    }
    EXPECT_TRUE(sawInferenceDetection);
    EXPECT_TRUE(sawAlgorithmMeasurement);
    EXPECT_TRUE(sawZoneIntrusion);
    EXPECT_TRUE(sawNgJudgement);

    // BenchmarkModel RPC directly against WorkerService
    framedag_engine::WorkerConfig wcfg;
    wcfg.pluginDir = FRAMEDAG_PLUGINS_DIR;
    framedag_engine::WorkerService svc(wcfg);
    std::vector<std::string> werr;
    ASSERT_TRUE(svc.init(werr));

    framedag::worker::BenchmarkModelRequest breq;
    breq.set_model_id("test_yolo");
    breq.set_model_path(yoloPath);
    breq.set_backend("cpu");
    breq.set_input_width(64);
    breq.set_input_height(64);
    breq.set_warmup_runs(2);
    breq.set_benchmark_runs(5);
    framedag::worker::BenchmarkModelReply brep;
    auto st = svc.BenchmarkModel(nullptr, &breq, &brep);
    ASSERT_TRUE(st.ok());
    ASSERT_TRUE(brep.ok()) << brep.error();
    EXPECT_GT(brep.fps(), 0.0);
    EXPECT_GE(brep.p99_ms(), brep.p50_ms());
}

TEST(EngineAndOrtTest, WorkerDeviceProbesMaintenanceAndErrorBranches) {
    framedag_engine::WorkerConfig wcfg;
    wcfg.pluginDir = FRAMEDAG_PLUGINS_DIR;
    framedag_engine::WorkerService svc(wcfg);
    std::vector<std::string> werr;
    ASSERT_TRUE(svc.init(werr));

    // ProbeDevice fast synthetic protocols and generic fallback.
    {
        framedag::worker::ProbeDeviceRequest req;
        req.set_protocol("dahua_dhip");
        req.set_host("10.0.0.10");
        req.set_port(80);
        req.set_rtsp_port(554);
        req.set_auth_json("{bad-json"); // parse failure falls back to empty auth
        req.set_timeout_ms(0);
        framedag::worker::ProbeDeviceReply rep;
        ASSERT_TRUE(svc.ProbeDevice(nullptr, &req, &rep).ok());
        EXPECT_TRUE(rep.ok());
        EXPECT_EQ(rep.vendor(), "Dahua");
        ASSERT_EQ(rep.channels_size(), 1);
        EXPECT_NE(rep.channels(0).profiles_json().find("subtype=1"), std::string::npos);
    }
    {
        framedag::worker::ProbeDeviceRequest req;
        req.set_protocol("v4l2");
        req.set_host("/dev/video0");
        framedag::worker::ProbeDeviceReply rep;
        ASSERT_TRUE(svc.ProbeDevice(nullptr, &req, &rep).ok());
        EXPECT_TRUE(rep.ok());
        EXPECT_EQ(rep.vendor(), "V4L2");
        ASSERT_EQ(rep.channels_size(), 1);
        EXPECT_EQ(rep.channels(0).external_id(), "/dev/video0");
    }
    {
        framedag::worker::ProbeDeviceRequest req;
        req.set_protocol("rtsp");
        req.set_host("192.168.1.50");
        req.set_rtsp_port(8554);
        framedag::worker::ProbeDeviceReply rep;
        ASSERT_TRUE(svc.ProbeDevice(nullptr, &req, &rep).ok());
        EXPECT_TRUE(rep.ok());
        EXPECT_EQ(rep.vendor(), "Generic");
        ASSERT_EQ(rep.channels_size(), 1);
        EXPECT_NE(rep.channels(0).profiles_json().find("8554"), std::string::npos);
    }

    // PTZ unknown protocol and maintenance generic fallback.
    {
        framedag::worker::PtzControlRequest req;
        req.set_protocol("not-supported");
        req.set_host("10.0.0.1");
        req.set_action("up");
        framedag::common::StatusReply rep;
        ASSERT_TRUE(svc.ControlDevicePtz(nullptr, &req, &rep).ok());
        EXPECT_FALSE(rep.ok());
        EXPECT_NE(rep.message().find("not handled"), std::string::npos);
    }
    {
        framedag::worker::DeviceMaintenanceRequest req;
        req.set_protocol("v4l2");
        req.set_host("/dev/video0");
        req.set_action("test_connection");
        req.set_auth_json("{not-json");
        framedag::common::StatusReply rep;
        ASSERT_TRUE(svc.DeviceMaintenance(nullptr, &req, &rep).ok());
        EXPECT_TRUE(rep.ok());
        EXPECT_EQ(rep.message(), "maintenance_not_required");
    }

    // Activation/status RPC error branches for missing entities.
    {
        framedag::worker::ActivationUpdateRequest req;
        req.set_deployment_id("missing-deploy");
        framedag::common::StatusReply rep;
        ASSERT_TRUE(svc.SetDeploymentActivation(nullptr, &req, &rep).ok());
        EXPECT_FALSE(rep.ok());
        EXPECT_EQ(rep.message(), "deployment not found");
    }
    {
        framedag::worker::StreamIdRequest req;
        req.set_stream_id("missing-stream");
        framedag::common::StatusReply rep;
        ASSERT_TRUE(svc.StopStream(nullptr, &req, &rep).ok());
        EXPECT_TRUE(rep.ok());
        EXPECT_EQ(rep.message(), "stream_stopped");
    }

    // GB28181 receiver open + stop lifecycle.
    {
        framedag::worker::Gb28181ReceiverRequest req;
        req.set_stream_id("gb-unit-stream");
        req.set_bind_ip("127.0.0.1");
        req.set_preferred_port(0);
        req.set_ssrc(123456);
        framedag::worker::Gb28181ReceiverReply rep;
        ASSERT_TRUE(svc.OpenGb28181Receiver(nullptr, &req, &rep).ok());
        EXPECT_TRUE(rep.ok()) << rep.error();
        EXPECT_EQ(rep.listen_ip(), "127.0.0.1");
        EXPECT_GT(rep.listen_port(), 0);
        EXPECT_EQ(rep.ssrc(), 123456u);
    }
    {
        framedag::worker::StreamIdRequest req;
        req.set_stream_id("gb-unit-stream");
        framedag::common::StatusReply rep;
        ASSERT_TRUE(svc.StopStream(nullptr, &req, &rep).ok());
        EXPECT_TRUE(rep.ok());
    }
}

TEST(EngineAndOrtTest, WorkerGrpcStreamPreviewAndScanBranches) {
    framedag_engine::WorkerConfig wcfg;
    wcfg.pluginDir = FRAMEDAG_PLUGINS_DIR;
    framedag_engine::WorkerService svc(wcfg);
    std::vector<std::string> werr;
    ASSERT_TRUE(svc.init(werr));

    int port = 0;
    grpc::ServerBuilder builder;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(&svc);
    auto server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);
    ASSERT_GT(port, 0);
    struct Cleanup {
        framedag_engine::WorkerService& svc;
        grpc::Server* server;
        ~Cleanup() {
            svc.shutdown();
            if (server) server->Shutdown();
        }
    } cleanup{svc, server.get()};

    auto stub = framedag::worker::FrameDAGWorkerService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials()));

    // Start a synthetic stream and consume one preview frame over gRPC stream.
    {
        grpc::ClientContext ctx;
        framedag::worker::StreamConfigRequest req;
        req.set_stream_id("unit-preview-stream");
        req.set_protocol("test_pattern");
        req.set_extra_json(R"({"width":96,"height":64,"fps":10})");
        framedag::common::StatusReply rep;
        auto st = stub->StartStream(&ctx, req, &rep);
        ASSERT_TRUE(st.ok());
        ASSERT_TRUE(rep.ok()) << rep.message();
    }
    {
        grpc::ClientContext ctx;
        ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(4));
        framedag::worker::StreamIdRequest req;
        req.set_stream_id("unit-preview-stream");
        auto reader = stub->StreamPreview(&ctx, req);
        framedag::worker::OverlayFrame frame;
        bool got = false;
        for (int i = 0; i < 5 && reader->Read(&frame); ++i) {
            if (frame.frame_id() > 0 && !frame.preview_jpeg().empty()) {
                got = true;
                EXPECT_GT(frame.width(), 0);
                EXPECT_GT(frame.height(), 0);
                break;
            }
        }
        EXPECT_TRUE(got);
        ctx.TryCancel();
    }
    {
        grpc::ClientContext ctx;
        framedag::worker::StreamIdRequest req;
        req.set_stream_id("unit-preview-stream");
        framedag::common::StatusReply rep;
        ASSERT_TRUE(stub->StopStream(&ctx, req, &rep).ok());
        EXPECT_TRUE(rep.ok());
    }

    // Stream preview/overlay error statuses.
    {
        grpc::ClientContext ctx;
        framedag::worker::StreamIdRequest req;
        req.set_stream_id("missing-preview-stream");
        auto reader = stub->StreamPreview(&ctx, req);
        framedag::worker::OverlayFrame frame;
        EXPECT_FALSE(reader->Read(&frame));
        EXPECT_EQ(reader->Finish().error_code(), grpc::StatusCode::NOT_FOUND);
    }
    {
        grpc::ClientContext ctx;
        framedag::worker::OverlayFrameRequest req;
        req.set_deployment_id("missing-deployment");
        auto reader = stub->StreamOverlay(&ctx, req);
        framedag::worker::OverlayFrame frame;
        EXPECT_FALSE(reader->Read(&frame));
        EXPECT_EQ(reader->Finish().error_code(), grpc::StatusCode::NOT_FOUND);
    }

    // ScanDevices request-field parsing and a quick unsupported-protocol scan.
    {
        grpc::ClientContext ctx;
        framedag::worker::ScanDevicesRequest req;
        req.add_protocols("unsupported_protocol");
        req.set_cidr("127.0.0.1/32");
        req.set_timeout_ms(20);
        req.set_extra_json(R"({"target_ip_override":"127.0.0.1","sadp_port_override":1,"onvif_port_override":1,"dhip_port_override":1,"mdns_port_override":1,"loopback_only":true})");
        auto reader = stub->ScanDevices(&ctx, req);
        framedag::common::DiscoveredDevice dev;
        int count = 0;
        while (reader->Read(&dev)) ++count;
        EXPECT_GE(count, 0);
        EXPECT_TRUE(reader->Finish().ok());
    }
}


TEST(InferenceBackendConfigTest, OrtBackendMappingsAndFallback) {
    std::string canonical;
    std::string provider;
    std::string err;
    ASSERT_TRUE(framedag_ort::normalizeBackend("onnxruntime_cuda", canonical, provider, err));
    EXPECT_EQ(canonical, "cuda");
    EXPECT_EQ(provider, "CUDAExecutionProvider");
    ASSERT_TRUE(framedag_ort::normalizeBackend("onnxruntime_tensorrt_fp16", canonical, provider, err));
    EXPECT_EQ(canonical, "tensorrt");
    EXPECT_EQ(provider, "TensorrtExecutionProvider");
    ASSERT_TRUE(framedag_ort::normalizeBackend("OpenVINO", canonical, provider, err));
    EXPECT_EQ(canonical, "openvino");
    EXPECT_EQ(provider, "OpenVINOExecutionProvider");
    EXPECT_FALSE(framedag_ort::normalizeBackend("bogus", canonical, provider, err));
    EXPECT_NE(err.find("Unsupported inference backend"), std::string::npos);

    const auto providers = framedag_ort::availableProviders();
    EXPECT_NE(std::find(providers.begin(), providers.end(), "CPUExecutionProvider"), providers.end());

    Ort::SessionOptions opts;
    std::string resolved;
    std::string warning;
    nlohmann::json cfg = {{"backend", "cuda"}, {"precision", "fp16"}};
    ASSERT_TRUE(framedag_ort::configureSessionOptions(opts, cfg, resolved, warning, err));
    const bool hasCuda = std::find(providers.begin(), providers.end(), "CUDAExecutionProvider") !=
                         providers.end();
    if (hasCuda) {
        EXPECT_EQ(resolved, "cuda");
    } else {
        EXPECT_EQ(resolved, "cpu");
        EXPECT_FALSE(warning.empty());
    }

    Ort::SessionOptions opts2;
    EXPECT_FALSE(framedag_ort::configureSessionOptions(
        opts2, nlohmann::json({{"backend", "not_a_backend"}}), resolved, warning, err));
    EXPECT_NE(err.find("Unsupported inference backend"), std::string::npos);
}

TEST(InferenceBackendConfigTest, PluginInvalidBackendAndOptionalBackends) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors), 4);

    const auto* yolo = loader.findOperator("ort.yolo_detect");
    ASSERT_NE(yolo, nullptr);
    EXPECT_NE(yolo->config_json_schema, nullptr);
    EXPECT_NE(std::string(yolo->config_json_schema).find("backend_options"), std::string::npos);
    void* handle = yolo->create();
    ASSERT_NE(handle, nullptr);
    char errBuf[512] = {};
    const std::string badCfg =
        nlohmann::json({{"model_path", std::string(FRAMEDAG_TEST_MODELS_DIR) + "/test_yolo.onnx"},
                        {"backend", "bogus_backend"}})
            .dump();
    EXPECT_NE(yolo->configure(handle, badCfg.c_str(), errBuf, sizeof(errBuf)), 0);
    EXPECT_NE(std::string(errBuf).find("Unsupported inference backend"), std::string::npos);

    const std::filesystem::path pluginDir = FRAMEDAG_PLUGINS_DIR;
    if (std::filesystem::exists(pluginDir / "libframedag_plugin_openvino.so")) {
        EXPECT_NE(loader.findOperator("ov.yolo_detect"), nullptr);
        EXPECT_NE(loader.findOperator("ov.classifier"), nullptr);
    }
    if (std::filesystem::exists(pluginDir / "libframedag_plugin_tensorrt.so")) {
        EXPECT_NE(loader.findOperator("trt.yolo_detect"), nullptr);
        EXPECT_NE(loader.findOperator("trt.classifier"), nullptr);
    }
    yolo->destroy(handle);
}

namespace {
void runNativeBackendInference(const char* prefix,
                               const char* pluginFile,
                               const nlohmann::json& runtimeConfig,
                               const std::string& cacheDir)
{
    const std::filesystem::path pluginDir = FRAMEDAG_PLUGINS_DIR;
    if (!std::filesystem::exists(pluginDir / pluginFile)) {
        GTEST_SKIP() << "Optional backend plugin not built: " << pluginFile;
    }
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors), 4)
        << (errors.empty() ? "" : errors.front());
    const std::string yoloType = std::string(prefix) + ".yolo_detect";
    const std::string clsType = std::string(prefix) + ".classifier";
    const auto* yolo = loader.findOperator(yoloType);
    const auto* cls = loader.findOperator(clsType);
    ASSERT_NE(yolo, nullptr) << yoloType;
    ASSERT_NE(cls, nullptr) << clsType;

    cv::Mat img(360, 640, CV_8UC3, cv::Scalar(30, 40, 50));
    cv::rectangle(img, cv::Rect(160, 80, 220, 140), cv::Scalar(220, 220, 220), -1);

    auto makeCtx = [&](FrameDAGFrameContext& ctx, const char* annJson) {
        ctx = FrameDAGFrameContext{};
        ctx.frame_id = 7;
        ctx.timestamp_ns = 123456789;
        ctx.stream_id = "native-test";
        ctx.image.data = img.data;
        ctx.image.width = img.cols;
        ctx.image.height = img.rows;
        ctx.image.channels = img.channels();
        ctx.image.stride = static_cast<int32_t>(img.step);
        ctx.image.format = FRAMEDAG_PIX_BGR8;
        ctx.image.memory_type = FRAMEDAG_MEM_HOST_CPU;
        ctx.annotations_json = annJson;
    };

    {
        void* handle = yolo->create();
        ASSERT_NE(handle, nullptr);
        nlohmann::json cfg = runtimeConfig;
        cfg["model_path"] = std::string(FRAMEDAG_TEST_MODELS_DIR) + "/test_yolo.onnx";
        cfg["conf"] = 0.25;
        cfg["iou"] = 0.5;
        cfg["labels"] = nlohmann::json::array({"ok_part", "defect"});
        if (!cacheDir.empty()) cfg["cache_dir"] = cacheDir;
        const std::string cfgStr = cfg.dump();
        char err[512] = {};
        ASSERT_EQ(yolo->configure(handle, cfgStr.c_str(), err, sizeof(err)), 0) << err;
        FrameDAGFrameContext ctx;
        makeCtx(ctx, "{}");
        ASSERT_EQ(yolo->process(handle, &ctx, err, sizeof(err)), 0) << err;
        ASSERT_NE(ctx.out_annotations_json, nullptr);
        auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
        ASSERT_FALSE(ann.is_discarded());
        EXPECT_GE(ann["detections"].size(), 2u);
        bool sawDefect = false;
        for (const auto& d : ann["detections"]) {
            if (d.value("label", "") == "defect") sawDefect = true;
        }
        EXPECT_TRUE(sawDefect);
        if (ctx.release_output) ctx.release_output(&ctx);
        yolo->destroy(handle);
    }
    {
        void* handle = cls->create();
        ASSERT_NE(handle, nullptr);
        nlohmann::json cfg = runtimeConfig;
        cfg["model_path"] = std::string(FRAMEDAG_TEST_MODELS_DIR) + "/test_cls.onnx";
        cfg["labels"] = nlohmann::json::array({"normal", "scratch", "stain"});
        if (!cacheDir.empty()) cfg["cache_dir"] = cacheDir;
        const std::string cfgStr = cfg.dump();
        char err[512] = {};
        ASSERT_EQ(cls->configure(handle, cfgStr.c_str(), err, sizeof(err)), 0) << err;
        FrameDAGFrameContext ctx;
        makeCtx(ctx, "{}");
        ASSERT_EQ(cls->process(handle, &ctx, err, sizeof(err)), 0) << err;
        ASSERT_NE(ctx.out_annotations_json, nullptr);
        auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
        ASSERT_FALSE(ann.is_discarded());
        ASSERT_EQ(ann["classifications"].size(), 1u);
        EXPECT_GT(ann["classifications"][0].value("score", 0.0f), 0.0f);
        if (ctx.release_output) ctx.release_output(&ctx);
        cls->destroy(handle);
    }
    if (!cacheDir.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(cacheDir, ec);
    }
}
} // namespace

TEST(InferenceBackendConfigTest, OpenVinoPluginRealInference) {
    runNativeBackendInference("ov", "libframedag_plugin_openvino.so",
                              nlohmann::json({{"device", "cpu"}, {"precision", "fp32"}}), "");
}

TEST(InferenceBackendConfigTest, TensorRtPluginRealInference) {
    runNativeBackendInference("trt", "libframedag_plugin_tensorrt.so",
                              nlohmann::json({{"precision", "fp32"}, {"workspace_mb", 256},
                                              {"device_id", 0}}),
                              "/tmp/framedag_trt_test_cache");
}

TEST(EngineAndOrtTest, EventPolicyControlsDerivedOutputEvents) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors), 4)
        << (errors.empty() ? "" : errors.front());
    auto jpeg = makeSyntheticJpeg();

    auto makeDag = [](const nlohmann::json& policy) {
        nlohmann::json dag = {
            {"id", "event-policy-test"},
            {"execution_mode", "strict_deterministic"},
            {"nodes",
             nlohmann::json::array({
                 {{"id", "contour"},
                  {"type", "cv.threshold_contour"},
                  {"config", {{"threshold", 150}, {"min_area", 400}, {"label", "block"}}}},
             })},
            {"edges", nlohmann::json::array()},
        };
        dag["event_policy"] = policy;
        return dag;
    };

    {
        // Auto emission disabled at pipeline level: no derived output events.
        framedag::worker::DebugFrameReply reply;
        auto dag = makeDag({{"enabled", false}});
        ASSERT_TRUE(framedag_engine::DagExecutor::debugSingleFrame(
            dag.dump(), jpeg.data(), jpeg.size(), {}, &loader, reply))
            << reply.error();
        EXPECT_TRUE(reply.ok());
        EXPECT_EQ(reply.events_size(), 0);
    }
    {
        // Default policy emits canonical algorithm.detection events with source attribution.
        framedag::worker::DebugFrameReply reply;
        auto dag = makeDag({{"min_interval_ms", 0}, {"severity", "info"},
                            {"types", nlohmann::json::array({"detection"})}});
        ASSERT_TRUE(framedag_engine::DagExecutor::debugSingleFrame(
            dag.dump(), jpeg.data(), jpeg.size(), {}, &loader, reply))
            << reply.error();
        ASSERT_EQ(reply.events_size(), 1);
        const auto& ev = reply.events(0);
        EXPECT_EQ(ev.event_type(), "algorithm.detection");
        EXPECT_EQ(ev.category(), "algorithm");
        EXPECT_EQ(ev.kind(), "object_detected");
        EXPECT_EQ(ev.node_id(), "contour");
        EXPECT_EQ(ev.operator_type(), "cv.threshold_contour");
        EXPECT_EQ(ev.source_runtime(), "opencv");
        EXPECT_GE(ev.object_count(), 1);
        auto payload = nlohmann::json::parse(ev.payload_json(), nullptr, false);
        ASSERT_FALSE(payload.is_discarded());
        EXPECT_TRUE(payload.contains("detections"));
        EXPECT_EQ(payload["detections"].size(), 1u);
    }
    {
        // Node-level emit_events=false overrides pipeline auto emission.
        framedag::worker::DebugFrameReply reply;
        auto dag = makeDag({{"min_interval_ms", 0}});
        dag["nodes"][0]["config"]["emit_events"] = false;
        ASSERT_TRUE(framedag_engine::DagExecutor::debugSingleFrame(
            dag.dump(), jpeg.data(), jpeg.size(), {}, &loader, reply))
            << reply.error();
        EXPECT_EQ(reply.events_size(), 0);
    }
}

TEST(EngineAndOrtTest, MultiStreamSyncMultiInputDagExecutor) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> loadErrors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, loadErrors), 4)
        << (loadErrors.empty() ? "" : loadErrors.front());

    framedag_engine::StreamHub hub;
    framedag_engine::StreamConfig left;
    left.streamId = "ms-left";
    left.protocol = "test_pattern";
    left.lifecycleMode = "always_on";
    left.extra = {{"width", 160}, {"height", 120}, {"target_fps", 10}};
    framedag_engine::StreamConfig right;
    right.streamId = "ms-right";
    right.protocol = "test_pattern";
    right.lifecycleMode = "always_on";
    right.extra = {{"width", 200}, {"height", 140}, {"target_fps", 8}};
    std::string err;
    ASSERT_TRUE(hub.startStream(left, err)) << err;
    ASSERT_TRUE(hub.startStream(right, err)) << err;

    nlohmann::json dag = {
        {"id", "multi-input-test"},
        {"schema_version", "1.0"},
        {"execution_mode", "realtime_stream"},
        {"queue_capacity", 4},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"},
              {"type", "source.managed_stream"},
              {"config",
               {{"stream_id", "ms-left"},
                {"inputs", nlohmann::json::array({
                               {{"name", "cam_left"}, {"stream_id", "ms-left"}},
                               {{"name", "cam_right"}, {"stream_id", "ms-right"}},
                           })}}}},
             {{"id", "probe"},
              {"type", "python.sandbox_op"},
              {"config",
               {{"operator", "multi_input_probe_py"},
                {"timeout_ms", 5000},
                {"max_inputs", 2},
                {"label", "dual_camera_probe"}}}},
         })},
        {"edges", nlohmann::json::array({{{"from", "src"}, {"to", "probe"}}})},
    };

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<framedag::common::FrameDAGEvent> multiEvents;
    framedag_engine::DagExecutor exec(
        "dep-ms", "pipe-ms", "worker-test", &loader,
        [&](const framedag::common::FrameDAGEvent& ev) {
            if (ev.event_type() != "algorithm.multi_input") return;
            std::lock_guard<std::mutex> lock(mutex);
            multiEvents.push_back(ev);
            cv.notify_all();
        });
    std::string initErr;
    ASSERT_TRUE(exec.init(dag.dump(), {}, initErr)) << initErr;
    std::vector<framedag_engine::StreamBinding> bindings(2);
    bindings[0].name = "cam_left";
    bindings[0].streamId = "ms-left";
    bindings[1].name = "cam_right";
    bindings[1].streamId = "ms-right";
    exec.bindStreams(&hub, bindings);
    ASSERT_TRUE(exec.start(err)) << err;

    {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(8),
                                [&] { return !multiEvents.empty(); }))
            << "Timed out waiting for multi_stream probe event";
    }

    nlohmann::json ann = nlohmann::json::object();
    bool ready = false;
    for (int i = 0; i < 80; ++i) {
        auto snap = exec.latestSnapshot();
        auto parsed = nlohmann::json::parse(snap.annotationsJson, nullptr, false);
        if (!parsed.is_discarded() && parsed.contains("multi_input_probe")) {
            ann = std::move(parsed);
            ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    ASSERT_TRUE(ready) << "Snapshot never contained multi_input_probe annotations";
    const auto& probe = ann["multi_input_probe"];
    EXPECT_EQ(probe.value("input_count", 0), 2);
    EXPECT_EQ(probe.value("mode", ""), "multi_input");
    ASSERT_EQ(probe["inputs"].size(), 2u);
    EXPECT_EQ(probe["inputs"][0].value("name", ""), "cam_left");
    EXPECT_EQ(probe["inputs"][0].value("stream_id", ""), "ms-left");
    EXPECT_EQ(probe["inputs"][0].value("width", 0), 160);
    EXPECT_EQ(probe["inputs"][0].value("height", 0), 120);
    EXPECT_EQ(probe["inputs"][1].value("name", ""), "cam_right");
    EXPECT_EQ(probe["inputs"][1].value("stream_id", ""), "ms-right");
    EXPECT_EQ(probe["inputs"][1].value("width", 0), 200);
    EXPECT_EQ(probe["inputs"][1].value("height", 0), 140);

    framedag::common::FrameDAGEvent ev;
    {
        std::lock_guard<std::mutex> lock(mutex);
        ASSERT_FALSE(multiEvents.empty());
        ev = multiEvents.front();
    }
    EXPECT_EQ(ev.event_type(), "algorithm.multi_input");
    EXPECT_EQ(ev.category(), "algorithm");
    EXPECT_EQ(ev.node_id(), "probe");
    EXPECT_EQ(ev.stream_id(), "ms-left");
    auto payload = nlohmann::json::parse(ev.payload_json(), nullptr, false);
    ASSERT_FALSE(payload.is_discarded());
    EXPECT_EQ(payload.value("input_count", 0), 2);
    ASSERT_EQ(payload["inputs"].size(), 2u);
    EXPECT_EQ(payload["inputs"][1].value("stream_id", ""), "ms-right");

    exec.stop();
    EXPECT_EQ(hub.subscriberCount("ms-left"), 0u);
    EXPECT_EQ(hub.subscriberCount("ms-right"), 0u);
    hub.shutdown();
}
