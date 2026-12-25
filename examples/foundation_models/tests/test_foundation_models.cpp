// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "PluginLoader.h"
#include "framedag_operator.h"
#include "test_support.h"

namespace {

using namespace framedag_test;

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

bool envFlag(const char* key) {
    const char* v = std::getenv(key);
    if (!v || !*v) return false;
    const std::string s(v);
    return s == "1" || s == "true" || s == "TRUE" || s == "yes" || s == "YES" ||
           s == "on" || s == "ON";
}

bool researchModelsEnabled() { return envFlag("FRAMEDAG_ENABLE_RESEARCH_MODELS"); }

std::string operatorDir() {
    return (std::filesystem::path(FRAMEDAG_SOURCE_DIR) / "examples" / "foundation_models" /
            "operators")
        .string();
}

} // namespace

TEST(FoundationModelsTest, SamSegmentPromptBoxRealInference) {
    if (!researchModelsEnabled()) {
        GTEST_SKIP() << "External foundation-model example tests are gated; set "
                        "FRAMEDAG_ENABLE_RESEARCH_MODELS=1 to run them";
    }
    const std::string modelDir = envOr("FRAMEDAG_SAM_MODEL_DIR", "/opt/framedag-models/slimsam");
    if (!std::filesystem::exists(modelDir + "/vision_encoder.onnx") ||
        !std::filesystem::exists(modelDir + "/prompt_encoder_mask_decoder.onnx")) {
        GTEST_SKIP() << "SAM ONNX model not installed at " << modelDir;
    }

    TempDir outDir("framedag_sam_test_masks");
    ASSERT_TRUE(outDir.valid());

    framedag_core::PluginLoader loader;
    std::vector<std::string> loadErrors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, loadErrors), 4)
        << (loadErrors.empty() ? "" : loadErrors.front());
    const auto* op = loader.findOperator("python.custom_op");
    ASSERT_NE(op, nullptr);
    PluginHandle handle = PluginHandle::create(op);
    ASSERT_NE(handle.get(), nullptr);

    nlohmann::json cfg = {
        {"operator", "sam_segment_py"},
        {"operator_dir", operatorDir()},
        {"timeout_ms", 120000},
        {"params",
         {
             {"model_dir", modelDir},
             {"device", "cpu"},
             {"box", nlohmann::json::array({180, 110, 460, 330})},
             {"label", "cyan_widget"},
             {"mask_output_dir", outDir.string()},
         }},
    };
    const std::string cfgStr = cfg.dump();
    std::array<char, 1024> err{};
    ASSERT_EQ(handle.configure(cfgStr.c_str(), err.data(), err.size()), 0)
        << err.data();

    std::vector<uint8_t> pixels;
    fillSyntheticScene(pixels, 640, 480, 0);
    FrameDAGFrameContext ctx = makeFrameContext(
        makeImageView(pixels.data(), 640, 480, 3, 640 * 3),
        11, 11LL * 33333333LL, "foundation-test", "{}");
    ApiOutputGuard outGuard(ctx);
    ASSERT_EQ(handle.process(ctx, err.data(), err.size()), 0) << err.data();
    ASSERT_NE(ctx.out_annotations_json, nullptr);
    auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
    ASSERT_FALSE(ann.is_discarded()) << ctx.out_annotations_json;

    ASSERT_TRUE(ann.contains("segmentations"));
    ASSERT_FALSE(ann["segmentations"].empty());
    const auto& seg = ann["segmentations"][0];
    EXPECT_EQ(seg.value("label", ""), "cyan_widget");
    EXPECT_GT(seg.value("area", 0), 5000);
    ASSERT_TRUE(seg.contains("bbox"));
    ASSERT_EQ(seg["bbox"].size(), 4u);
    EXPECT_GT(seg["bbox"][2].get<int>() - seg["bbox"][0].get<int>(), 100);
    EXPECT_GT(seg["bbox"][3].get<int>() - seg["bbox"][1].get<int>(), 100);
    ASSERT_TRUE(seg.contains("mask_rle"));
    EXPECT_FALSE(seg["mask_rle"].value("counts", nlohmann::json::array()).empty());
    const std::string maskPath = seg.value("mask_path", "");
    ASSERT_FALSE(maskPath.empty());
    EXPECT_TRUE(std::filesystem::exists(maskPath));
    std::error_code maskEc;
    EXPECT_GT(std::filesystem::file_size(maskPath, maskEc), 100u);
    EXPECT_FALSE(maskEc);

    // Python operator also emits a canonical Event v1 segmentation event.
    ASSERT_TRUE(ann.contains("events"));
    ASSERT_FALSE(ann["events"].empty());
    const auto& sev = ann["events"][0];
    EXPECT_EQ(sev.value("eventType", ""), "inference.segmentation");
    EXPECT_EQ(sev.value("category", ""), "inference");
    EXPECT_EQ(sev.value("label", ""), "cyan_widget");
    EXPECT_EQ(sev.value("source", nlohmann::json::object()).value("operatorType", ""),
              "sam_segment_py");
    EXPECT_EQ(sev.value("source", nlohmann::json::object()).value("runtime", ""),
              "onnxruntime");
    ASSERT_TRUE(sev.contains("artifacts"));
    ASSERT_FALSE(sev["artifacts"].empty());
    EXPECT_EQ(sev["artifacts"][0].value("kind", ""), "mask");
    EXPECT_EQ(sev["artifacts"][0].value("path", ""), maskPath);
}

TEST(FoundationModelsTest, VggtTwoViewReconstructionRealInference) {
    if (!researchModelsEnabled()) {
        GTEST_SKIP() << "External foundation-model example tests are gated; set "
                        "FRAMEDAG_ENABLE_RESEARCH_MODELS=1 to run them";
    }
    if (!envFlag("FRAMEDAG_ACCEPT_NONCOMMERCIAL_MODELS")) {
        GTEST_SKIP() << "VGGT-1B weights are CC-BY-NC-4.0 (non-commercial); set "
                        "FRAMEDAG_ACCEPT_NONCOMMERCIAL_MODELS=1 only for "
                        "non-commercial/research use";
    }
    const std::string modelPath = envOr(
        "FRAMEDAG_VGGT_MODEL_PATH", "/opt/framedag-models/vggt-1b/model.safetensors");
    const std::string codeDir = envOr(
        "FRAMEDAG_VGGT_CODE_DIR", "/opt/framedag-models/vggt-src");
    if (!std::filesystem::exists(modelPath) ||
        !std::filesystem::exists(codeDir + "/vggt/models/vggt.py")) {
        GTEST_SKIP() << "VGGT model/source not installed at " << modelPath;
    }

    TempDir outDir("framedag_vggt_test_output");
    ASSERT_TRUE(outDir.valid());

    framedag_core::PluginLoader loader;
    std::vector<std::string> loadErrors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, loadErrors), 4)
        << (loadErrors.empty() ? "" : loadErrors.front());
    const auto* op = loader.findOperator("python.custom_op");
    ASSERT_NE(op, nullptr);
    PluginHandle handle = PluginHandle::create(op);
    ASSERT_NE(handle.get(), nullptr);

    nlohmann::json cfg = {
        {"operator", "vggt_reconstruct_py"},
        {"operator_dir", operatorDir()},
        {"max_inputs", 2},
        {"timeout_ms", 240000},
        {"params",
         {
             {"model_path", modelPath},
             {"code_dir", codeDir},
             {"device", "cuda"},
             {"dtype", "bf16"},
             {"num_frames", 2},
             {"preprocess_mode", "pad"},
             {"max_points", 4000},
             {"output_dir", outDir.string()},
         }},
    };
    const std::string cfgStr = cfg.dump();
    std::array<char, 1024> err{};
    ASSERT_EQ(handle.configure(cfgStr.c_str(), err.data(), err.size()), 0)
        << err.data();

    nlohmann::json finalAnn;
    for (int i = 0; i < 2; ++i) {
        std::vector<uint8_t> pixels;
        fillSyntheticScene(pixels, 518, 518, i * 20);
        FrameDAGFrameContext ctx = makeFrameContext(
            makeImageView(pixels.data(), 518, 518, 3, 518 * 3),
            static_cast<uint64_t>(100 + i),
            static_cast<int64_t>(100 + i) * 33333333LL,
            "foundation-test", "{}");
        ApiOutputGuard outGuard(ctx);
        ASSERT_EQ(handle.process(ctx, err.data(), err.size()), 0) << err.data();
        ASSERT_NE(ctx.out_annotations_json, nullptr);
        auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
        ASSERT_FALSE(ann.is_discarded()) << ctx.out_annotations_json;
        if (i == 0) {
            ASSERT_TRUE(ann.contains("reconstruction_pending"));
            EXPECT_EQ(ann["reconstruction_pending"].value("buffered_frames", 0), 1);
            EXPECT_EQ(ann["reconstruction_pending"].value("required_frames", 0), 2);
        } else {
            finalAnn = std::move(ann);
        }
    }
    ASSERT_TRUE(finalAnn.contains("reconstruction"));
    const auto& rec = finalAnn["reconstruction"];
    EXPECT_EQ(rec.value("frame_count", 0), 2);
    ASSERT_TRUE(rec.contains("extrinsics"));
    ASSERT_EQ(rec["extrinsics"].size(), 2u);
    ASSERT_TRUE(rec.contains("intrinsics"));
    ASSERT_EQ(rec["intrinsics"].size(), 2u);
    ASSERT_TRUE(rec.contains("depth_stats"));
    ASSERT_EQ(rec["depth_stats"].size(), 2u);
    ASSERT_TRUE(rec.contains("point_cloud"));
    const auto& pc = rec["point_cloud"];
    EXPECT_GT(pc.value("sampled_points", 0), 100);
    std::error_code outEc;
    const std::string plyPath = pc.value("path", "");
    ASSERT_FALSE(plyPath.empty());
    EXPECT_TRUE(std::filesystem::exists(plyPath));
    EXPECT_GT(std::filesystem::file_size(plyPath, outEc), 1000u);
    EXPECT_FALSE(outEc);

    // GLB scene (same colored point cloud) and camera-poses JSON for browser viewing.
    const std::string glbPath = pc.value("glb_path", "");
    ASSERT_FALSE(glbPath.empty());
    EXPECT_TRUE(std::filesystem::exists(glbPath));
    outEc.clear();
    EXPECT_GT(std::filesystem::file_size(glbPath, outEc), 1000u);
    EXPECT_FALSE(outEc);
    {
        std::ifstream ifs(glbPath, std::ios::binary);
        ASSERT_TRUE(static_cast<bool>(ifs));
        std::array<char, 4> magic{};
        ifs.read(magic.data(), static_cast<std::streamsize>(magic.size()));
        ASSERT_EQ(ifs.gcount(), static_cast<std::streamsize>(magic.size()));
        EXPECT_EQ(std::string_view(magic.data(), magic.size()), "glTF");
    }
    ASSERT_TRUE(rec.contains("camera_poses"));
    const std::string cameraPath = rec["camera_poses"].value("path", "");
    ASSERT_FALSE(cameraPath.empty());
    EXPECT_TRUE(std::filesystem::exists(cameraPath));
    {
        std::ifstream ifs(cameraPath);
        ASSERT_TRUE(static_cast<bool>(ifs));
        nlohmann::json cameras = nlohmann::json::parse(ifs, nullptr, false);
        ASSERT_FALSE(cameras.is_discarded());
        EXPECT_EQ(cameras.value("schema", ""), "framedag.cameras.v1");
        ASSERT_TRUE(cameras.contains("extrinsics"));
        ASSERT_EQ(cameras["extrinsics"].size(), 2u);
        ASSERT_TRUE(cameras.contains("intrinsics"));
        ASSERT_EQ(cameras["intrinsics"].size(), 2u);
        ASSERT_TRUE(cameras.contains("frameIds"));
        ASSERT_EQ(cameras["frameIds"].size(), 2u);
    }

    // VGGT emits a canonical Event v1 reconstruction event with PLY/GLB/camera artifacts.
    ASSERT_TRUE(finalAnn.contains("events"));
    bool sawReconEvent = false;
    for (const auto& ev : finalAnn["events"]) {
        if (!ev.is_object() || ev.value("eventType", "") != "inference.reconstruction") {
            continue;
        }
        sawReconEvent = true;
        EXPECT_EQ(ev.value("category", ""), "inference");
        EXPECT_EQ(ev.value("objectCount", 0), 2);
        EXPECT_EQ(ev.value("source", nlohmann::json::object()).value("operatorType", ""),
                  "vggt_reconstruct_py");
        EXPECT_EQ(ev.value("source", nlohmann::json::object()).value("runtime", ""), "python");
        ASSERT_TRUE(ev.contains("artifacts"));
        ASSERT_FALSE(ev["artifacts"].empty());
        EXPECT_EQ(ev["artifacts"][0].value("kind", ""), "point_cloud");
        EXPECT_EQ(ev["artifacts"][0].value("path", ""), plyPath);
        bool sawGlbArtifact = false;
        bool sawCameraArtifact = false;
        for (const auto& art : ev["artifacts"]) {
            if (art.value("kind", "") == "glb") {
                sawGlbArtifact = true;
                EXPECT_EQ(art.value("path", ""), glbPath);
                EXPECT_EQ(art.value("mimeType", ""), "model/gltf-binary");
            } else if (art.value("kind", "") == "camera_poses") {
                sawCameraArtifact = true;
                EXPECT_EQ(art.value("path", ""), cameraPath);
            }
        }
        EXPECT_TRUE(sawGlbArtifact);
        EXPECT_TRUE(sawCameraArtifact);
    }
    EXPECT_TRUE(sawReconEvent);

    // Multi-input ABI: one call carries two named views from two streams.
    {
        std::vector<uint8_t> leftPixels;
        std::vector<uint8_t> rightPixels;
        fillSyntheticScene(leftPixels, 518, 518, 0);
        fillSyntheticScene(rightPixels, 518, 518, 30);
        std::array<FrameDAGInputView, 2> views{};
        views[0] = makeInputView(
            "cam_left", "stream-left", 200, 2000000000LL,
            makeImageView(leftPixels.data(), 518, 518, 3, 518 * 3));
        views[1] = makeInputView(
            "cam_right", "stream-right", 201, 2033333333LL,
            makeImageView(rightPixels.data(), 518, 518, 3, 518 * 3));

        FrameDAGFrameContext mctx = makeFrameContext(
            views[0].image, 200, 2000000000LL, "stream-left", "{}");
        mctx.inputs = views.data();
        mctx.input_count = views.size();
        ApiOutputGuard outGuard(mctx);
        std::array<char, 1024> merr{};
        ASSERT_EQ(handle.process(mctx, merr.data(), merr.size()), 0)
            << merr.data();
        ASSERT_NE(mctx.out_annotations_json, nullptr);
        auto mann = nlohmann::json::parse(mctx.out_annotations_json, nullptr, false);
        ASSERT_FALSE(mann.is_discarded());
        ASSERT_TRUE(mann.contains("reconstruction"));
        const auto& mrec = mann["reconstruction"];
        EXPECT_EQ(mrec.value("frame_count", 0), 2);
        ASSERT_TRUE(mrec.contains("views"));
        ASSERT_EQ(mrec["views"].size(), 2u);
        EXPECT_EQ(mrec["views"][0].value("name", ""), "cam_left");
        EXPECT_EQ(mrec["views"][0].value("stream_id", ""), "stream-left");
        EXPECT_EQ(mrec["views"][0].value("frame_id", 0), 200);
        EXPECT_EQ(mrec["views"][1].value("name", ""), "cam_right");
        EXPECT_EQ(mrec["views"][1].value("stream_id", ""), "stream-right");
        EXPECT_EQ(mrec["views"][1].value("frame_id", 0), 201);
        ASSERT_TRUE(mrec.contains("stream_ids"));
        ASSERT_EQ(mrec["stream_ids"].size(), 2u);
        EXPECT_EQ(mrec["stream_ids"][0], "stream-left");
        EXPECT_EQ(mrec["stream_ids"][1], "stream-right");
        ASSERT_TRUE(mrec.contains("point_cloud"));
        EXPECT_GT(mrec["point_cloud"].value("sampled_points", 0), 100);

        const std::string mcameraPath = mrec["camera_poses"].value("path", "");
        ASSERT_FALSE(mcameraPath.empty());
        {
            std::ifstream ifs(mcameraPath);
            ASSERT_TRUE(static_cast<bool>(ifs));
            nlohmann::json cameras = nlohmann::json::parse(ifs, nullptr, false);
            ASSERT_FALSE(cameras.is_discarded());
            ASSERT_TRUE(cameras.contains("streamIds"));
            EXPECT_EQ(cameras["streamIds"][0], "stream-left");
            EXPECT_EQ(cameras["streamIds"][1], "stream-right");
            ASSERT_TRUE(cameras.contains("inputNames"));
            EXPECT_EQ(cameras["inputNames"][0], "cam_left");
            EXPECT_EQ(cameras["inputNames"][1], "cam_right");
        }
        bool sawMultiEvent = false;
        if (mann.contains("events")) {
            for (const auto& ev : mann["events"]) {
                if (!ev.is_object() ||
                    ev.value("eventType", "") != "inference.reconstruction") {
                    continue;
                }
                sawMultiEvent = true;
                const auto& payload = ev["payload"];
                ASSERT_TRUE(payload.contains("input_names"));
                EXPECT_EQ(payload["input_names"][0], "cam_left");
                ASSERT_TRUE(payload.contains("stream_ids"));
                EXPECT_EQ(payload["stream_ids"][1], "stream-right");
            }
        }
        EXPECT_TRUE(sawMultiEvent);
    }
}
