// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <opencv2/imgproc.hpp>

#include <nlohmann/json.hpp>

#include "PluginLoader.h"
#include "test_support.h"

namespace {

using namespace framedag_test;
using namespace std::chrono_literals;

bool processDeadOrZombie(int pid) {
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    if (!stat) return true;
    std::string line;
    if (!std::getline(stat, line)) return true;
    const auto rparen = line.rfind(')');
    return rparen != std::string::npos && rparen + 2 < line.size() && line[rparen + 2] == 'Z';
}

} // namespace

TEST(PythonSandboxTest, ZeroCopyShmAndCrashAutoRestart) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    const int loaded = loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors);
    ASSERT_GE(loaded, 1) << (errors.empty() ? "" : errors.front());
    const auto* op = loader.findOperator("python.sandbox_op");
    ASSERT_NE(op, nullptr) << "python.sandbox_op not loaded";

    PluginHandle handle = PluginHandle::create(op);
    ASSERT_NE(handle.get(), nullptr);

    nlohmann::json cfg = {
        {"operator", "edge_defect_py"},
        {"sandbox_dir", FRAMEDAG_SANDBOX_DIR},
        {"params", {{"threshold", 40}, {"min_region", 200}}},
        {"timeout_ms", 3000},
    };
    std::array<char, 512> err{};
    ASSERT_EQ(handle.configure(cfg.dump().c_str(), err.data(), err.size()), 0)
        << err.data();

    // 1080p BGR8 test frame with bright defect rectangle
    cv::Mat frame(1080, 1920, CV_8UC3, cv::Scalar(20, 20, 20));
    cv::rectangle(frame, cv::Rect(300, 240, 160, 120), cv::Scalar(255, 255, 255), -1);

    std::string lastError;
    auto runOnce = [&]() -> std::optional<nlohmann::json> {
        std::string initAnn = R"({"detections":[],"events":[]})";
        FrameDAGFrameContext ctx =
            makeFrameContext(makeImageView(frame), 1, 0, nullptr, initAnn.c_str());
        ApiOutputGuard outGuard(ctx);
        std::array<char, 512> perr{};
        const int rc = handle.process(ctx, perr.data(), perr.size());
        if (rc != 0) {
            lastError = perr.data();
            return std::nullopt;
        }
        if (!ctx.out_annotations_json) {
            lastError = "plugin returned null out_annotations_json";
            return std::nullopt;
        }
        auto outAnn = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
        if (outAnn.is_discarded()) {
            lastError = "plugin returned invalid annotations JSON";
            return std::nullopt;
        }
        return outAnn;
    };

    auto ann1 = runOnce();
    ASSERT_TRUE(ann1.has_value()) << lastError;
    EXPECT_GE((*ann1)["detections"].size(), 1u) << ann1->dump();
    const int pid1 = ann1->value("python_sandbox_pid", -1);
    ASSERT_GT(pid1, 0) << ann1->dump();

    // Kill the Python worker subprocess abruptly with SIGKILL
    ASSERT_EQ(kill(pid1, SIGKILL), 0);
    ASSERT_TRUE(pollFor(2s, [&] { return processDeadOrZombie(pid1); }, 10ms))
        << "Python worker process did not exit after SIGKILL";

    // Next call must automatically respawn the Python worker
    auto ann2 = runOnce();
    ASSERT_TRUE(ann2.has_value()) << lastError;
    const int pid2 = ann2->value("python_sandbox_pid", -1);
    EXPECT_GT(pid2, 0);
    EXPECT_NE(pid2, pid1);
    EXPECT_GE(ann2->value("python_sandbox_restarts", 0), 1);

    // Switch dynamically to color_anomaly_py
    nlohmann::json cfg2 = {
        {"operator", "color_anomaly_py"},
        {"sandbox_dir", FRAMEDAG_SANDBOX_DIR},
        {"params", {{"min_region", 200}}},
    };
    ASSERT_EQ(handle.configure(cfg2.dump().c_str(), err.data(), err.size()), 0)
        << err.data();
    auto ann3 = runOnce();
    ASSERT_TRUE(ann3.has_value()) << lastError;
}

TEST(PythonSandboxTest, MultiInputViewsTransferAndProbeOperator) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    const int loaded = loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors);
    ASSERT_GE(loaded, 1) << (errors.empty() ? "" : errors.front());
    const auto* op = loader.findOperator("python.sandbox_op");
    ASSERT_NE(op, nullptr) << "python.sandbox_op not loaded";

    PluginHandle handle = PluginHandle::create(op);
    ASSERT_NE(handle.get(), nullptr);
    nlohmann::json cfg = {
        {"operator", "multi_input_probe_py"},
        {"sandbox_dir", FRAMEDAG_SANDBOX_DIR},
        {"max_inputs", 2},
        {"timeout_ms", 5000},
    };
    std::array<char, 512> err{};
    ASSERT_EQ(handle.configure(cfg.dump().c_str(), err.data(), err.size()), 0)
        << err.data();

    cv::Mat left(120, 160, CV_8UC3, cv::Scalar(20, 40, 60));
    cv::rectangle(left, cv::Rect(20, 20, 60, 40), cv::Scalar(230, 220, 210), -1);
    cv::Mat right(140, 200, CV_8UC3, cv::Scalar(110, 30, 10));
    cv::rectangle(right, cv::Rect(80, 50, 60, 50), cv::Scalar(30, 240, 40), -1);

    std::array<FrameDAGInputView, 2> inputs{};
    inputs[0] = makeInputView("cam_left", "stream-left", 7, 7000000,
                              makeImageView(left));
    inputs[1] = makeInputView("cam_right", "stream-right", 9, 9000000,
                              makeImageView(right));

    std::string inAnn = R"({"detections":[],"events":[]})";
    FrameDAGFrameContext ctx =
        makeFrameContext(inputs[0].image, 7, 7000000, "stream-left", inAnn.c_str());
    const std::span<FrameDAGInputView> inputSpan(inputs);
    ctx.inputs = inputSpan.data();
    ctx.input_count = inputSpan.size();

    nlohmann::json ann;
    {
        ApiOutputGuard outGuard(ctx);
        ASSERT_EQ(handle.process(ctx, err.data(), err.size()), 0) << err.data();
        ASSERT_NE(ctx.out_annotations_json, nullptr);
        ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
    }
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
    ASSERT_EQ(handle.configure(cfg.dump().c_str(), err.data(), err.size()), 0)
        << err.data();
    FrameDAGFrameContext tooManyCtx =
        makeFrameContext(inputs[0].image, 7, 0, "stream-left", inAnn.c_str());
    tooManyCtx.inputs = inputSpan.data();
    tooManyCtx.input_count = inputSpan.size();
    ApiOutputGuard tooManyGuard(tooManyCtx);
    std::array<char, 512> perr{};
    EXPECT_NE(handle.process(tooManyCtx, perr.data(), perr.size()), 0);
    EXPECT_NE(std::string(perr.data()).find("max_inputs"), std::string::npos) << perr.data();
}

TEST(PythonSandboxTest, ExternalCustomOpReceivesParamsAndMultiInputEvents) {
    TempDir opDir("framedag_custom_op_contract");
    ASSERT_TRUE(opDir.valid());
    {
        std::ofstream ofs(opDir.path() / "custom_contract_py.py", std::ios::binary);
        ASSERT_TRUE(static_cast<bool>(ofs));
        ofs << R"PY(
from framedag_sandbox.sdk import emit_event, operator


@operator("custom_contract_py")
def custom_contract_py(frame, config):
    ann = frame.annotations if isinstance(frame.annotations, dict) else {}
    views = [
        {
            "name": str(iv.name),
            "width": int(iv.array.shape[1]),
            "height": int(iv.array.shape[0]),
        }
        for iv in frame.inputs
    ]
    payload = {
        "gain": config.get("gain"),
        "tags": config.get("tags"),
        "view_count": len(views),
        "views": views,
    }
    ann["custom_contract"] = payload
    emit_event(
        ann,
        "algorithm.custom_contract",
        label="custom_contract",
        confidence=1.0,
        object_count=len(views),
        payload=payload,
        source={
            "runtime": "python",
            "backend": "python_sandbox",
            "operatorType": "custom_contract_py",
        },
        tags=["custom", "contract"],
    )
    return ann
)PY";
        ASSERT_TRUE(static_cast<bool>(ofs));
    }

    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    const int loaded = loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors);
    ASSERT_GE(loaded, 1) << (errors.empty() ? "" : errors.front());
    const auto* op = loader.findOperator("python.custom_op");
    ASSERT_NE(op, nullptr) << "python.custom_op not loaded";

    PluginHandle handle = PluginHandle::create(op);
    ASSERT_NE(handle.get(), nullptr);
    nlohmann::json cfg = {
        {"operator", "custom_contract_py"},
        {"operator_dir", opDir.string()},
        {"max_inputs", 2},
        {"timeout_ms", 5000},
        {"params", {{"gain", 2.5}, {"tags", nlohmann::json::array({"a", "b"})}}},
    };
    std::array<char, 512> err{};
    ASSERT_EQ(handle.configure(cfg.dump().c_str(), err.data(), err.size()), 0)
        << err.data();

    cv::Mat left(96, 128, CV_8UC3, cv::Scalar(10, 20, 30));
    cv::Mat right(120, 64, CV_8UC3, cv::Scalar(40, 50, 60));
    std::array<FrameDAGInputView, 2> inputs{};
    inputs[0] = makeInputView("left_view", "stream-left", 1, 1000, makeImageView(left));
    inputs[1] = makeInputView("right_view", "stream-right", 2, 2000, makeImageView(right));

    FrameDAGFrameContext ctx =
        makeFrameContext(inputs[0].image, 1, 1000, "stream-left", "{}");
    ctx.inputs = inputs.data();
    ctx.input_count = inputs.size();
    ApiOutputGuard outGuard(ctx);
    ASSERT_EQ(handle.process(ctx, err.data(), err.size()), 0) << err.data();
    ASSERT_NE(ctx.out_annotations_json, nullptr);
    auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
    ASSERT_FALSE(ann.is_discarded()) << ctx.out_annotations_json;
    ASSERT_TRUE(ann.contains("custom_contract"));
    const auto& c = ann["custom_contract"];
    EXPECT_DOUBLE_EQ(c.value("gain", 0.0), 2.5);
    ASSERT_TRUE(c.contains("tags"));
    ASSERT_EQ(c["tags"].size(), 2u);
    EXPECT_EQ(c["tags"][0], "a");
    EXPECT_EQ(c["tags"][1], "b");
    EXPECT_EQ(c.value("view_count", 0), 2);
    ASSERT_EQ(c["views"].size(), 2u);
    EXPECT_EQ(c["views"][0].value("name", ""), "left_view");
    EXPECT_EQ(c["views"][0].value("width", 0), 128);
    EXPECT_EQ(c["views"][1].value("name", ""), "right_view");
    EXPECT_EQ(c["views"][1].value("height", 0), 120);

    ASSERT_TRUE(ann.contains("events"));
    ASSERT_FALSE(ann["events"].empty());
    const auto& ev = ann["events"][0];
    EXPECT_EQ(ev.value("eventType", ""), "algorithm.custom_contract");
    EXPECT_EQ(ev.value("category", ""), "algorithm");
    EXPECT_EQ(ev.value("objectCount", 0), 2);
    EXPECT_EQ(ev["source"].value("operatorType", ""), "custom_contract_py");
    EXPECT_EQ(ev["payload"].value("gain", 0.0), 2.5);
}
