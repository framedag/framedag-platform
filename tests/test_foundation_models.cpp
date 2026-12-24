// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "PluginLoader.h"
#include "framedag_operator_v1.h"

namespace {

std::string envOr(const char* key, const std::string& fallback) {
    const char* v = std::getenv(key);
    return (v && *v) ? std::string(v) : fallback;
}

void fillScene(std::vector<uint8_t>& pixels, int w, int h, int shift) {
    pixels.assign(static_cast<size_t>(w) * h * 3, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = (static_cast<size_t>(y) * w + x) * 3;
            pixels[i + 0] = static_cast<uint8_t>(40 + (x * 80) / w);
            pixels[i + 1] = static_cast<uint8_t>(60 + (y * 60) / h);
            pixels[i + 2] = static_cast<uint8_t>(90);
        }
    }
    auto rect = [&](int x1, int y1, int x2, int y2, uint8_t b, uint8_t g, uint8_t r) {
        x1 = std::max(0, x1); y1 = std::max(0, y1);
        x2 = std::min(w, x2); y2 = std::min(h, y2);
        for (int y = y1; y < y2; ++y) {
            for (int x = x1; x < x2; ++x) {
                const size_t i = (static_cast<size_t>(y) * w + x) * 3;
                pixels[i + 0] = b; pixels[i + 1] = g; pixels[i + 2] = r;
            }
        }
    };
    rect(180 + shift, 110, 460 + shift, 330, 30, 200, 240);
    rect(60, 50, 150, 150, 80, 220, 70);
}

void makeContext(FrameDAGFrameContext& ctx,
                 std::vector<uint8_t>& pixels,
                 int w,
                 int h,
                 int frameId,
                 const char* annotationsJson) {
    ctx = FrameDAGFrameContext{};
    ctx.frame_id = static_cast<uint64_t>(frameId);
    ctx.timestamp_ns = static_cast<int64_t>(frameId) * 33333333;
    ctx.stream_id = "foundation-test";
    ctx.image.data = pixels.data();
    ctx.image.width = w;
    ctx.image.height = h;
    ctx.image.channels = 3;
    ctx.image.stride = w * 3;
    ctx.image.format = FRAMEDAG_PIX_BGR8;
    ctx.image.memory_type = FRAMEDAG_MEM_HOST_CPU;
    ctx.annotations_json = annotationsJson;
}

} // namespace

TEST(FoundationModelsTest, SamSegmentPromptBoxRealInference) {
    const std::string modelDir = envOr("FRAMEDAG_SAM_MODEL_DIR", "/opt/framedag-models/slimsam");
    if (!std::filesystem::exists(modelDir + "/vision_encoder.onnx") ||
        !std::filesystem::exists(modelDir + "/prompt_encoder_mask_decoder.onnx")) {
        GTEST_SKIP() << "SAM ONNX model not installed at " << modelDir;
    }

    framedag_core::PluginLoader loader;
    std::vector<std::string> loadErrors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, loadErrors), 4)
        << (loadErrors.empty() ? "" : loadErrors.front());
    const auto* op = loader.findOperator("python.sandbox_op");
    ASSERT_NE(op, nullptr);
    void* handle = op->create();
    ASSERT_NE(handle, nullptr);

    const std::string outDir = "/tmp/framedag_sam_test_masks";
    std::error_code ec;
    std::filesystem::remove_all(outDir, ec);
    std::filesystem::create_directories(outDir, ec);

    nlohmann::json cfg = {
        {"operator", "sam_segment_py"},
        {"model_dir", modelDir},
        {"device", "cpu"},
        {"box", nlohmann::json::array({180, 110, 460, 330})},
        {"label", "cyan_widget"},
        {"mask_output_dir", outDir},
        {"timeout_ms", 120000},
    };
    const std::string cfgStr = cfg.dump();
    char err[1024] = {};
    ASSERT_EQ(op->configure(handle, cfgStr.c_str(), err, sizeof(err)), 0) << err;

    std::vector<uint8_t> pixels;
    fillScene(pixels, 640, 480, 0);
    FrameDAGFrameContext ctx;
    makeContext(ctx, pixels, 640, 480, 11, "{}");
    ASSERT_EQ(op->process(handle, &ctx, err, sizeof(err)), 0) << err;
    ASSERT_NE(ctx.out_annotations_json, nullptr);
    auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
    ASSERT_FALSE(ann.is_discarded()) << ctx.out_annotations_json;
    if (ctx.release_output) ctx.release_output(&ctx);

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
    EXPECT_GT(std::filesystem::file_size(maskPath, ec), 100u);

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
    op->destroy(handle);
}

TEST(FoundationModelsTest, VggtTwoViewReconstructionRealInference) {
    const std::string modelPath = envOr(
        "FRAMEDAG_VGGT_MODEL_PATH", "/opt/framedag-models/vggt-1b/model.safetensors");
    const std::string codeDir = envOr(
        "FRAMEDAG_VGGT_CODE_DIR", "/opt/framedag-models/vggt-src");
    if (!std::filesystem::exists(modelPath) || !std::filesystem::exists(codeDir + "/vggt/models/vggt.py")) {
        GTEST_SKIP() << "VGGT model/source not installed at " << modelPath;
    }

    framedag_core::PluginLoader loader;
    std::vector<std::string> loadErrors;
    ASSERT_GE(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, loadErrors), 4)
        << (loadErrors.empty() ? "" : loadErrors.front());
    const auto* op = loader.findOperator("python.sandbox_op");
    ASSERT_NE(op, nullptr);
    void* handle = op->create();
    ASSERT_NE(handle, nullptr);

    const std::string outDir = "/tmp/framedag_vggt_test_output";
    std::error_code ec;
    std::filesystem::remove_all(outDir, ec);
    std::filesystem::create_directories(outDir, ec);

    nlohmann::json cfg = {
        {"operator", "vggt_reconstruct_py"},
        {"model_path", modelPath},
        {"code_dir", codeDir},
        {"device", "cuda"},
        {"dtype", "bf16"},
        {"num_frames", 2},
        {"preprocess_mode", "pad"},
        {"max_points", 4000},
        {"output_dir", outDir},
        {"timeout_ms", 240000},
    };
    const std::string cfgStr = cfg.dump();
    char err[1024] = {};
    ASSERT_EQ(op->configure(handle, cfgStr.c_str(), err, sizeof(err)), 0) << err;

    nlohmann::json finalAnn;
    for (int i = 0; i < 2; ++i) {
        std::vector<uint8_t> pixels;
        fillScene(pixels, 518, 518, i * 20);
        FrameDAGFrameContext ctx;
        makeContext(ctx, pixels, 518, 518, 100 + i, "{}");
        ASSERT_EQ(op->process(handle, &ctx, err, sizeof(err)), 0) << err;
        ASSERT_NE(ctx.out_annotations_json, nullptr);
        auto ann = nlohmann::json::parse(ctx.out_annotations_json, nullptr, false);
        ASSERT_FALSE(ann.is_discarded()) << ctx.out_annotations_json;
        if (ctx.release_output) ctx.release_output(&ctx);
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
    const std::string plyPath = pc.value("path", "");
    ASSERT_FALSE(plyPath.empty());
    EXPECT_TRUE(std::filesystem::exists(plyPath));
    EXPECT_GT(std::filesystem::file_size(plyPath, ec), 1000u);

    // GLB scene (same colored point cloud) and camera-poses JSON for browser viewing.
    const std::string glbPath = pc.value("glb_path", "");
    ASSERT_FALSE(glbPath.empty());
    EXPECT_TRUE(std::filesystem::exists(glbPath));
    EXPECT_GT(std::filesystem::file_size(glbPath, ec), 1000u);
    {
        std::ifstream ifs(glbPath, std::ios::binary);
        char magic[4] = {};
        ifs.read(magic, 4);
        EXPECT_EQ(std::string(magic, 4), "glTF");
    }
    ASSERT_TRUE(rec.contains("camera_poses"));
    const std::string cameraPath = rec["camera_poses"].value("path", "");
    ASSERT_FALSE(cameraPath.empty());
    EXPECT_TRUE(std::filesystem::exists(cameraPath));
    {
        std::ifstream ifs(cameraPath);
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
        fillScene(leftPixels, 518, 518, 0);
        fillScene(rightPixels, 518, 518, 30);
        auto makeImageView = [](std::vector<uint8_t>& pixels) {
            FrameDAGImageView v{};
            v.data = pixels.data();
            v.width = 518;
            v.height = 518;
            v.channels = 3;
            v.stride = 518 * 3;
            v.format = FRAMEDAG_PIX_BGR8;
            v.memory_type = FRAMEDAG_MEM_HOST_CPU;
            return v;
        };
        FrameDAGInputView views[2]{};
        views[0].name = "cam_left";
        views[0].stream_id = "stream-left";
        views[0].frame_id = 200;
        views[0].timestamp_ns = 2000000000LL;
        views[0].image = makeImageView(leftPixels);
        views[1].name = "cam_right";
        views[1].stream_id = "stream-right";
        views[1].frame_id = 201;
        views[1].timestamp_ns = 2033333333LL;
        views[1].image = makeImageView(rightPixels);

        FrameDAGFrameContext mctx{};
        mctx.frame_id = 200;
        mctx.timestamp_ns = 2000000000LL;
        mctx.stream_id = "stream-left";
        mctx.image = views[0].image;
        mctx.annotations_json = "{}";
        mctx.inputs = views;
        mctx.input_count = 2;
        char merr[1024] = {};
        ASSERT_EQ(op->process(handle, &mctx, merr, sizeof(merr)), 0) << merr;
        ASSERT_NE(mctx.out_annotations_json, nullptr);
        auto mann = nlohmann::json::parse(mctx.out_annotations_json, nullptr, false);
        if (mctx.release_output) mctx.release_output(&mctx);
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
                if (!ev.is_object() || ev.value("eventType", "") != "inference.reconstruction") {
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
    op->destroy(handle);
}
