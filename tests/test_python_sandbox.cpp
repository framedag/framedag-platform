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
