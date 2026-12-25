// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "PluginLoader.h"
#include "framedag_operator.h"
#include "test_support.h"

namespace {

using namespace framedag_test;

std::filesystem::path demoRoot() {
    return std::filesystem::path(FRAMEDAG_SOURCE_DIR) / "examples" / "foundation_models" /
           "fourdgs" / "demo";
}

std::string operatorDir() {
    return (std::filesystem::path(FRAMEDAG_SOURCE_DIR) / "examples" / "foundation_models" /
            "operators")
        .string();
}

bool gpuAvailable() {
    return std::filesystem::exists("/dev/nvidia0");
}

bool envFlag(const char* key) {
    const char* v = std::getenv(key);
    if (!v || !*v) return false;
    const std::string s(v);
    return s == "1" || s == "true" || s == "TRUE" || s == "yes" || s == "YES" ||
           s == "on" || s == "ON";
}

std::string absPath(const std::string& rel) {
    std::filesystem::path p(rel);
    if (p.is_absolute()) return p.string();
    return (std::filesystem::path(FRAMEDAG_SOURCE_DIR) / p).string();
}

nlohmann::json loadDemoConfig(const std::string& filename, const std::string& outputDir) {
    const auto path = demoRoot() / "configs" / filename;
    std::ifstream ifs(path);
    if (!ifs) return {};
    nlohmann::json cfg = nlohmann::json::parse(ifs, nullptr, false);
    if (cfg.is_discarded() || !cfg.contains("params") || !cfg["params"].is_object()) return {};
    cfg["operator_dir"] = operatorDir();
    auto& params = cfg["params"];
    if (params.contains("video_path")) {
        params["video_path"] = absPath(params["video_path"].get<std::string>());
    }
    if (params.contains("video_paths")) {
        for (auto& p : params["video_paths"]) p = absPath(p.get<std::string>());
    }
    if (params.contains("cameras_path")) {
        params["cameras_path"] = absPath(params["cameras_path"].get<std::string>());
    }
    params["output_dir"] = outputDir;
    // Keep the example test fast while exercising the full artifact/event pipeline.
    params["iterations"] = 24;
    params["train_size"] = 64;
    params["temporal_frames"] = 8;
    params["num_gaussians"] = 900;
    params["preview_size"] = 96;
    params["preview_seconds"] = 0.5;
    params["preview_fps"] = 8;
    params["export_keyframes"] = 6;
    cfg["timeout_ms"] = 240000;
    return cfg;
}

nlohmann::json runFourDgsConfig(const nlohmann::json& cfg, const std::string& tag) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> loadErrors;
    if (loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, loadErrors) < 4) return {};
    const auto* op = loader.findOperator("python.custom_op");
    if (!op) return {};
    PluginHandle handle = PluginHandle::create(op);
    if (!handle.get()) return {};
    const std::string cfgStr = cfg.dump();
    std::array<char, 2048> err{};
    if (handle.configure(cfgStr.c_str(), err.data(), err.size()) != 0) {
        ADD_FAILURE() << tag << " configure: " << err.data();
        return {};
    }
    std::vector<uint8_t> pixels;
    fillSyntheticScene(pixels, 64, 64, 0);
    FrameDAGFrameContext ctx = makeFrameContext(
        makeImageView(pixels.data(), 64, 64, 3, 64 * 3),
        7, 7LL * 33333333LL, "fourdgs-test", "{}");
    ApiOutputGuard outGuard(ctx);
    if (handle.process(ctx, err.data(), err.size()) != 0) {
        ADD_FAILURE() << tag << " process: " << err.data();
        return {};
    }
    if (!ctx.out_annotations_json) {
        ADD_FAILURE() << tag << " no annotations";
        return {};
    }
    auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
    if (ann.is_discarded()) {
        ADD_FAILURE() << tag << " bad annotations JSON";
        return {};
    }
    return ann;
}

void verifyCommonArtifacts(const nlohmann::json& ann, const std::string& mode, int expectedViews) {
    ASSERT_TRUE(ann.contains("reconstruction"));
    const auto& rec = ann["reconstruction"];
    EXPECT_EQ(rec.value("mode", ""), mode);
    EXPECT_GE(rec.value("frame_count", 0), 2);
    EXPECT_EQ(rec.value("view_count", 0), expectedViews);
    EXPECT_GT(rec.value("num_gaussians", 0), 100);
    EXPECT_TRUE(rec.contains("loss"));
    ASSERT_TRUE(rec.contains("point_cloud"));
    const auto& pc = rec["point_cloud"];
    const std::string plyPath = pc.value("path", "");
    const std::string glbPath = pc.value("glb_path", "");
    ASSERT_FALSE(plyPath.empty());
    ASSERT_FALSE(glbPath.empty());
    EXPECT_TRUE(std::filesystem::exists(plyPath));
    EXPECT_GT(std::filesystem::file_size(plyPath), 1000u);
    {
        std::ifstream ifs(glbPath, std::ios::binary);
        ASSERT_TRUE(static_cast<bool>(ifs));
        std::array<char, 4> magic{};
        ifs.read(magic.data(), 4);
        EXPECT_EQ(std::string_view(magic.data(), 4), "glTF");
    }
    ASSERT_TRUE(rec.contains("camera_poses"));
    const std::string camPath = rec["camera_poses"].value("path", "");
    ASSERT_FALSE(camPath.empty());
    {
        std::ifstream ifs(camPath);
        ASSERT_TRUE(static_cast<bool>(ifs));
        nlohmann::json cameras = nlohmann::json::parse(ifs, nullptr, false);
        ASSERT_FALSE(cameras.is_discarded());
        EXPECT_EQ(cameras.value("schema", ""), "framedag.cameras.v1");
        ASSERT_TRUE(cameras.contains("extrinsics"));
        ASSERT_TRUE(cameras.contains("intrinsics"));
    }
    ASSERT_TRUE(rec.contains("four_d_gaussians"));
    const auto& fd = rec["four_d_gaussians"];
    const std::string fdPath = fd.value("path", "");
    ASSERT_FALSE(fdPath.empty());
    EXPECT_EQ(fd.value("schema", ""), "framedag.4dgs.v1");
    EXPECT_GE(fd.value("keyframes", 0), 2);
    {
        std::ifstream ifs(fdPath);
        ASSERT_TRUE(static_cast<bool>(ifs));
        nlohmann::json fdJson = nlohmann::json::parse(ifs, nullptr, false);
        ASSERT_FALSE(fdJson.is_discarded());
        EXPECT_EQ(fdJson.value("schema", ""), "framedag.4dgs.v1");
        EXPECT_EQ(fdJson.value("mode", ""), mode);
        ASSERT_TRUE(fdJson.contains("keyframes"));
        ASSERT_GE(fdJson["keyframes"].size(), 2u);
        EXPECT_TRUE(fdJson["keyframes"][0].contains("positions"));
        EXPECT_TRUE(fdJson["keyframes"][0].contains("colors"));
        EXPECT_TRUE(fdJson.contains("scales"));
        EXPECT_TRUE(fdJson.contains("opacities"));
    }
    ASSERT_TRUE(rec.contains("preview_video"));
    const auto& prev = rec["preview_video"];
    const std::string previewPath = prev.value("path", "");
    ASSERT_FALSE(previewPath.empty());
    EXPECT_TRUE(std::filesystem::exists(previewPath));
    EXPECT_GT(std::filesystem::file_size(previewPath), 500u);
    ASSERT_TRUE(rec.contains("contact_sheet"));
    const std::string contactPath = rec.value("contact_sheet", "");
    ASSERT_FALSE(contactPath.empty());
    EXPECT_TRUE(std::filesystem::exists(contactPath));

    ASSERT_TRUE(ann.contains("events"));
    bool sawEvent = false;
    for (const auto& ev : ann["events"]) {
        if (!ev.is_object() || ev.value("eventType", "") != "inference.reconstruction") continue;
        if (ev.value("source", nlohmann::json::object()).value("operatorType", "") !=
            "fourdgs_reconstruct_py") {
            continue;
        }
        sawEvent = true;
        EXPECT_EQ(ev.value("category", ""), "inference");
        EXPECT_EQ(ev.value("label", ""), "4dgs_" + mode);
        ASSERT_TRUE(ev.contains("artifacts"));
        bool sawPointCloud = false, sawGlb = false, sawCameras = false, saw4d = false,
             sawVideo = false;
        for (const auto& art : ev["artifacts"]) {
            const std::string kind = art.value("kind", "");
            if (kind == "point_cloud") sawPointCloud = true;
            else if (kind == "glb") sawGlb = true;
            else if (kind == "camera_poses") sawCameras = true;
            else if (kind == "four_d_gaussians") saw4d = true;
            else if (kind == "preview_video") sawVideo = true;
        }
        EXPECT_TRUE(sawPointCloud);
        EXPECT_TRUE(sawGlb);
        EXPECT_TRUE(sawCameras);
        EXPECT_TRUE(saw4d);
        EXPECT_TRUE(sawVideo);
    }
    EXPECT_TRUE(sawEvent);
}

} // namespace

TEST(FourDGSTest, SingleViewBouncingBallsRealInference) {
    if (!envFlag("FRAMEDAG_ENABLE_RESEARCH_MODELS")) {
        GTEST_SKIP() << "External 4DGS example tests are gated; set "
                        "FRAMEDAG_ENABLE_RESEARCH_MODELS=1 to run them";
    }
    if (!gpuAvailable() || !std::filesystem::exists(demoRoot() / "configs" /
                                                    "single_view_dnerf_bouncingballs.json")) {
        GTEST_SKIP() << "4DGS demo inputs or CUDA GPU unavailable";
    }
    TempDir outDir("framedag_fourdgs_single_test");
    ASSERT_TRUE(outDir.valid());
    auto cfg = loadDemoConfig("single_view_dnerf_bouncingballs.json", outDir.string());
    ASSERT_FALSE(cfg.empty());
    auto ann = runFourDgsConfig(cfg, "single_view");
    if (ann.empty()) return;
    verifyCommonArtifacts(ann, "single_view", 1);
    EXPECT_EQ(ann["reconstruction"].value("frame_count", 0), 8);
}

TEST(FourDGSTest, MultiViewRabbitRealInference) {
    if (!envFlag("FRAMEDAG_ENABLE_RESEARCH_MODELS")) {
        GTEST_SKIP() << "External 4DGS example tests are gated; set "
                        "FRAMEDAG_ENABLE_RESEARCH_MODELS=1 to run them";
    }
    if (!gpuAvailable() || !std::filesystem::exists(demoRoot() / "configs" /
                                                    "multi_view_mv4d_rabbit.json")) {
        GTEST_SKIP() << "4DGS demo inputs or CUDA GPU unavailable";
    }
    TempDir outDir("framedag_fourdgs_multi_test");
    ASSERT_TRUE(outDir.valid());
    auto cfg = loadDemoConfig("multi_view_mv4d_rabbit.json", outDir.string());
    ASSERT_FALSE(cfg.empty());
    auto ann = runFourDgsConfig(cfg, "multi_view");
    if (ann.empty()) return;
    verifyCommonArtifacts(ann, "multi_view", 4);
    EXPECT_EQ(ann["reconstruction"].value("frame_count", 0), 8);
}
