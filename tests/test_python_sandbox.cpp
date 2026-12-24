#include <gtest/gtest.h>

#include <chrono>
#include <csignal>
#include <opencv2/imgproc.hpp>
#include <thread>

#include <nlohmann/json.hpp>

#include "PluginLoader.h"

TEST(PythonSandboxTest, ZeroCopyShmAndCrashAutoRestart) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors);
    const auto* op = loader.findOperator("python.sandbox_op");
    ASSERT_NE(op, nullptr) << "python.sandbox_op not loaded";

    void* handle = op->create();
    ASSERT_NE(handle, nullptr);

    nlohmann::json cfg = {
        {"operator", "edge_defect_py"},
        {"sandbox_dir", FRAMEDAG_SANDBOX_DIR},
        {"edge_threshold", 40},
        {"min_area", 200},
        {"timeout_ms", 3000},
    };
    char err[512] = {};
    ASSERT_EQ(op->configure(handle, cfg.dump().c_str(), err, sizeof(err)), 0) << err;

    // 1080p BGR8 test frame with bright defect rectangle
    cv::Mat frame(1080, 1920, CV_8UC3, cv::Scalar(20, 20, 20));
    cv::rectangle(frame, cv::Rect(300, 240, 160, 120), cv::Scalar(255, 255, 255), -1);

    auto runOnce = [&](nlohmann::json& outAnn) -> bool {
        FrameDAGFrameContext ctx{};
        ctx.frame_id = 1;
        ctx.image.data = frame.data;
        ctx.image.width = frame.cols;
        ctx.image.height = frame.rows;
        ctx.image.stride = static_cast<int32_t>(frame.step);
        ctx.image.channels = 3;
        ctx.image.format = FRAMEDAG_PIX_BGR8;
        std::string initAnn = R"({"detections":[],"events":[]})";
        ctx.annotations_json = initAnn.c_str();

        char perr[512] = {};
        const int rc = op->process(handle, &ctx, perr, sizeof(perr));
        if (rc != 0) {
            ADD_FAILURE() << "python.sandbox_op failed: " << perr;
            return false;
        }
        outAnn = nlohmann::json::parse(ctx.out_annotations_json ? ctx.out_annotations_json : "{}",
                                       nullptr, false);
        if (ctx.release_output) {
            ctx.release_output(&ctx);
        }
        return !outAnn.is_discarded();
    };

    nlohmann::json ann1;
    ASSERT_TRUE(runOnce(ann1));
    EXPECT_GE(ann1["detections"].size(), 1u) << ann1.dump();
    const int pid1 = ann1.value("python_sandbox_pid", -1);
    ASSERT_GT(pid1, 0) << ann1.dump();

    // Kill the Python worker subprocess abruptly with SIGKILL
    ASSERT_EQ(kill(pid1, SIGKILL), 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // Next call must automatically respawn the Python worker
    nlohmann::json ann2;
    ASSERT_TRUE(runOnce(ann2));
    const int pid2 = ann2.value("python_sandbox_pid", -1);
    EXPECT_GT(pid2, 0);
    EXPECT_NE(pid2, pid1);
    EXPECT_GE(ann2.value("python_sandbox_restarts", 0), 1);

    // Switch dynamically to color_anomaly_py
    nlohmann::json cfg2 = {
        {"operator", "color_anomaly_py"},
        {"sandbox_dir", FRAMEDAG_SANDBOX_DIR},
        {"min_area", 200},
    };
    ASSERT_EQ(op->configure(handle, cfg2.dump().c_str(), err, sizeof(err)), 0) << err;
    nlohmann::json ann3;
    ASSERT_TRUE(runOnce(ann3));

    op->destroy(handle);
}

TEST(PythonSandboxTest, MultiInputViewsTransferAndProbeOperator) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors);
    const auto* op = loader.findOperator("python.sandbox_op");
    ASSERT_NE(op, nullptr) << "python.sandbox_op not loaded";

    void* handle = op->create();
    ASSERT_NE(handle, nullptr);
    nlohmann::json cfg = {
        {"operator", "multi_input_probe_py"},
        {"sandbox_dir", FRAMEDAG_SANDBOX_DIR},
        {"max_inputs", 2},
        {"timeout_ms", 5000},
    };
    char err[512] = {};
    ASSERT_EQ(op->configure(handle, cfg.dump().c_str(), err, sizeof(err)), 0) << err;

    cv::Mat left(120, 160, CV_8UC3, cv::Scalar(20, 40, 60));
    cv::rectangle(left, cv::Rect(20, 20, 60, 40), cv::Scalar(230, 220, 210), -1);
    cv::Mat right(140, 200, CV_8UC3, cv::Scalar(110, 30, 10));
    cv::rectangle(right, cv::Rect(80, 50, 60, 50), cv::Scalar(30, 240, 40), -1);

    auto makeView = [](cv::Mat& m) {
        FrameDAGImageView v{};
        v.data = m.data;
        v.width = m.cols;
        v.height = m.rows;
        v.channels = m.channels();
        v.stride = static_cast<int32_t>(m.step);
        v.format = FRAMEDAG_PIX_BGR8;
        v.memory_type = FRAMEDAG_MEM_HOST_CPU;
        return v;
    };
    FrameDAGInputView inputs[2]{};
    inputs[0].name = "cam_left";
    inputs[0].stream_id = "stream-left";
    inputs[0].frame_id = 7;
    inputs[0].timestamp_ns = 7000000;
    inputs[0].image = makeView(left);
    inputs[1].name = "cam_right";
    inputs[1].stream_id = "stream-right";
    inputs[1].frame_id = 9;
    inputs[1].timestamp_ns = 9000000;
    inputs[1].image = makeView(right);

    std::string inAnn = R"({"detections":[],"events":[]})";
    FrameDAGFrameContext ctx{};
    ctx.frame_id = 7;
    ctx.timestamp_ns = 7000000;
    ctx.stream_id = "stream-left";
    ctx.image = inputs[0].image;
    ctx.annotations_json = inAnn.c_str();
    ctx.inputs = inputs;
    ctx.input_count = 2;

    ASSERT_EQ(op->process(handle, &ctx, err, sizeof(err)), 0) << err;
    ASSERT_NE(ctx.out_annotations_json, nullptr);
    auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
    if (ctx.release_output) ctx.release_output(&ctx);
    ASSERT_FALSE(ann.is_discarded());
    ASSERT_TRUE(ann.contains("multi_input_probe"));
    const auto& probe = ann["multi_input_probe"];
    EXPECT_EQ(probe.value("input_count", 0), 2);
    EXPECT_EQ(probe.value("mode", ""), "multi_input");
    ASSERT_EQ(probe["inputs"].size(), 2u);
    EXPECT_EQ(probe["inputs"][0].value("name", ""), "cam_left");
    EXPECT_EQ(probe["inputs"][0].value("stream_id", ""), "stream-left");
    EXPECT_EQ(probe["inputs"][0].value("width", 0), 160);
    EXPECT_EQ(probe["inputs"][0].value("height", 0), 120);
    EXPECT_EQ(probe["inputs"][1].value("name", ""), "cam_right");
    EXPECT_EQ(probe["inputs"][1].value("stream_id", ""), "stream-right");
    EXPECT_EQ(probe["inputs"][1].value("width", 0), 200);
    EXPECT_EQ(probe["inputs"][1].value("height", 0), 140);
    EXPECT_NE(probe["inputs"][0]["mean_bgr"][0].get<double>(),
              probe["inputs"][1]["mean_bgr"][0].get<double>());
    EXPECT_GT(probe["inputs"][0].value("checksum", 0), 0);
    EXPECT_GT(probe["inputs"][1].value("checksum", 0), 0);
    // Different frame ids/timestamps must survive the SHM per-input protocol.
    EXPECT_EQ(probe["inputs"][0].value("frame_id", 0), 7);
    EXPECT_EQ(probe["inputs"][1].value("frame_id", 0), 9);

    ASSERT_TRUE(ann.contains("events"));
    ASSERT_FALSE(ann["events"].empty());
    EXPECT_EQ(ann["events"][0].value("eventType", ""), "algorithm.multi_input");
    EXPECT_EQ(ann["events"][0].value("objectCount", 0), 2);

    // Exceeding max_inputs must fail with a clear error instead of corrupting SHM.
    cfg["max_inputs"] = 1;
    ASSERT_EQ(op->configure(handle, cfg.dump().c_str(), err, sizeof(err)), 0) << err;
    ctx = FrameDAGFrameContext{};
    ctx.frame_id = 7;
    ctx.stream_id = "stream-left";
    ctx.image = inputs[0].image;
    ctx.annotations_json = inAnn.c_str();
    ctx.inputs = inputs;
    ctx.input_count = 2;
    char perr[512] = {};
    EXPECT_NE(op->process(handle, &ctx, perr, sizeof(perr)), 0);
    EXPECT_NE(std::string(perr).find("max_inputs"), std::string::npos) << perr;

    op->destroy(handle);
}
