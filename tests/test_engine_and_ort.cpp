#include <gtest/gtest.h>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "DagExecutor.h"
#include "PluginLoader.h"
#include "WorkerService.h"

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
    vision_core::PluginLoader loader;
    std::vector<std::string> errors;
    const int loaded = loader.loadPluginsFromDir(VISION_PLUGINS_DIR, errors);
    EXPECT_EQ(loaded, 4) << "Expected 4 plugin libraries (CV + ORT + Tracking + Python)";
    EXPECT_GE(loader.listOperators().size(), 6u) << "Expected >= 6 operators registered";
    EXPECT_TRUE(errors.empty()) << (errors.empty() ? "" : errors[0]);

    const std::string yoloPath = std::string(VISION_TEST_MODELS_DIR) + "/test_yolo.onnx";
    const std::string clsPath = std::string(VISION_TEST_MODELS_DIR) + "/test_cls.onnx";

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
    vision::worker::DebugFrameReply reply;
    const bool ok = vision_engine::DagExecutor::debugSingleFrame(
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

    // BenchmarkModel RPC directly against WorkerService
    vision_engine::WorkerConfig wcfg;
    wcfg.pluginDir = VISION_PLUGINS_DIR;
    vision_engine::WorkerService svc(wcfg);
    std::vector<std::string> werr;
    ASSERT_TRUE(svc.init(werr));

    vision::worker::BenchmarkModelRequest breq;
    breq.set_model_id("test_yolo");
    breq.set_model_path(yoloPath);
    breq.set_backend("cpu");
    breq.set_input_width(64);
    breq.set_input_height(64);
    breq.set_warmup_runs(2);
    breq.set_benchmark_runs(5);
    vision::worker::BenchmarkModelReply brep;
    auto st = svc.BenchmarkModel(nullptr, &breq, &brep);
    ASSERT_TRUE(st.ok());
    ASSERT_TRUE(brep.ok()) << brep.error();
    EXPECT_GT(brep.fps(), 0.0);
    EXPECT_GE(brep.p99_ms(), brep.p50_ms());
}
