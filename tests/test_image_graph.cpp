// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "DagExecutor.h"
#include "PluginLoader.h"
#include "TypedGraph.h"
#include "test_support.h"

using namespace framedag_test;
using json = nlohmann::json;

namespace {

framedag_core::ImageBuffer makeBgrImage(const std::vector<cv::Vec3b>& pixels, int rows, int cols)
{
    cv::Mat m(rows, cols, CV_8UC3);
    for (int y = 0; y < rows; ++y) {
        for (int x = 0; x < cols; ++x) {
            m.at<cv::Vec3b>(y, x) = pixels[static_cast<size_t>(y * cols + x)];
        }
    }
    return framedag_core::ImageBuffer::fromCvMatCopy(m, FRAMEDAG_PIX_BGR8);
}

framedag_core::FramePacket makePacket(const framedag_core::ImageBuffer& img)
{
    framedag_core::FramePacket pkt;
    pkt.frameId = 7;
    pkt.timestampNs = 123456;
    pkt.streamId = "unit";
    pkt.image = img;
    pkt.annotations = framedag_core::FramePacket::makeEmptyAnnotations();
    return pkt;
}

json baseGraph(json nodes, json edges)
{
    return json{{"id", "image-graph-test"},
                {"name", "image-graph-test"},
                {"execution_mode", "strict_deterministic"},
                {"nodes", std::move(nodes)},
                {"edges", std::move(edges)}};
}

json makeSrc(const char* id = "src")
{
    return json{{"id", id}, {"type", "source.test_pattern"}, {"inputs", json::object()}};
}

json makeSink(const char* id = "out")
{
    return json{{"id", id}, {"type", "sink.whip_preview"}, {"inputs", json::object()}};
}

std::vector<uint8_t> encodePngBgr(const framedag_core::ImageBuffer& img)
{
    std::vector<uint8_t> out;
    cv::Mat mat = img.toCvMatView();
    cv::imencode(".png", mat, out);
    return out;
}

bool compileGraph(const json& dag, framedag_engine::typed_graph::GraphRuntime& rt,
                  framedag_core::PluginLoader* plugins = nullptr)
{
    std::string err;
    const bool ok = rt.compile(dag, {}, plugins, err);
    if (!ok) {
        ADD_FAILURE() << "compile failed: " << err;
    }
    return ok;
}

} // namespace

TEST(ImageGraphTest, ExposureUsesLinearLightAndIdentityAtZero) {
    const auto img = makeBgrImage({{64, 128, 192}}, 1, 1);

    framedag_engine::typed_graph::GraphRuntime rt;
    json dag = baseGraph(
        json::array({makeSrc(), {{"id", "exp"}, {"type", "image.exposure"}, {"inputs", {{"ev", 0.0}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "exp:frame"}},
                     {{"from", "exp:frame"}, {"to", "out:frame"}}}));
    ASSERT_TRUE(compileGraph(dag, rt));
    auto pkt = makePacket(img);
    std::string err;
    ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
    const cv::Mat mat = pkt.image.toCvMatView();
    ASSERT_FALSE(mat.empty());
    EXPECT_EQ(mat.at<cv::Vec3b>(0, 0), cv::Vec3b(64, 128, 192));

    // +1 EV doubles linear-light values and must preserve pixel format/layout.
    json dag2 = baseGraph(
        json::array({makeSrc(), {{"id", "exp"}, {"type", "image.exposure"}, {"inputs", {{"ev", 1.0}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "exp:frame"}},
                     {{"from", "exp:frame"}, {"to", "out:frame"}}}));
    framedag_engine::typed_graph::GraphRuntime rt2;
    ASSERT_TRUE(compileGraph(dag2, rt2));
    auto pkt2 = makePacket(img);
    ASSERT_TRUE(rt2.execute(pkt2, nullptr, err)) << err;
    const cv::Vec3b out = pkt2.image.toCvMatView().at<cv::Vec3b>(0, 0);
    // sRGB(64/255) * 2 re-encoded is significantly brighter but below 255.
    EXPECT_GT(out[0], 64);
    EXPECT_LT(out[0], 180);
    EXPECT_EQ(pkt2.image.format(), FRAMEDAG_PIX_BGR8);
}

TEST(ImageGraphTest, GrayscaleWeightsAndChannelOrder) {
    const auto img = makeBgrImage({{10, 20, 30}, {200, 100, 50}}, 1, 2);
    auto runSingle = [&](const char* type, json inputs, framedag_core::ImageBuffer& out) {
        framedag_engine::typed_graph::GraphRuntime rt;
        json dag = baseGraph(
            json::array({makeSrc(), {{"id", "op"}, {"type", type}, {"inputs", std::move(inputs)}},
                         {{"id", "out"}, {"type", "sink.whip_preview"}, {"inputs", json::object()}}}),
            json::array({{{"from", "src:frame"}, {"to", "op:frame"}},
                         {{"from", "op:frame"}, {"to", "out:frame"}}}));
        ASSERT_TRUE(compileGraph(dag, rt));
        auto pkt = makePacket(img);
        std::string err;
        ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
        out = pkt.image;
    };
    framedag_core::ImageBuffer gray;
    runSingle("image.grayscale", {{"weights", "rec601"}}, gray);
    const cv::Mat gm = gray.toCvMatView();
    ASSERT_FALSE(gm.empty());
    EXPECT_EQ(static_cast<int>(gm.at<uint8_t>(0, 0)), std::lround(0.299 * 30 + 0.587 * 20 + 0.114 * 10));
    EXPECT_EQ(gray.format(), FRAMEDAG_PIX_GRAY8);

    framedag_core::ImageBuffer red;
    runSingle("image.channel_extract", {{"channel", "R"}}, red);
    const cv::Mat rm = red.toCvMatView();
    ASSERT_FALSE(rm.empty());
    EXPECT_EQ(static_cast<int>(rm.at<uint8_t>(0, 0)), 30);
    EXPECT_EQ(static_cast<int>(rm.at<uint8_t>(0, 1)), 50);
}

TEST(ImageGraphTest, ResizeTransformsAnnotationsAndMask) {
    const auto img = makeBgrImage(std::vector<cv::Vec3b>(100 * 200, {0, 0, 0}), 100, 200);
    framedag_engine::typed_graph::GraphRuntime rt;
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "roi"}, {"type", "mask.rect"},
                      {"inputs", {{"x", 0}, {"y", 0}, {"width", 100}, {"height", 100}}}},
                     {{"id", "resize"}, {"type", "image.resize"},
                      {"inputs", {{"width", 50}, {"height", 50}, {"mode", "stretch"}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "roi:reference"}},
                     {{"from", "src:frame"}, {"to", "resize:frame"}},
                     {{"from", "roi:mask"}, {"to", "resize:mask"}},
                     {{"from", "resize:frame"}, {"to", "out:frame"}}}));
    ASSERT_TRUE(compileGraph(dag, rt));
    auto pkt = makePacket(img);
    pkt.annotations["detections"] = json::array(
        {{{"id", "d1"}, {"label", "x"}, {"score", 0.9}, {"bbox", {10, 20, 110, 80}}}});
    std::string err;
    ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
    EXPECT_EQ(pkt.image.width(), 50);
    EXPECT_EQ(pkt.image.height(), 50);
    ASSERT_TRUE(pkt.annotations.contains("detections"));
    const auto& bbox = pkt.annotations["detections"][0]["bbox"];
    EXPECT_DOUBLE_EQ(bbox[0].get<double>(), 2.5);
    EXPECT_DOUBLE_EQ(bbox[1].get<double>(), 10.0);
    EXPECT_DOUBLE_EQ(bbox[2].get<double>(), 27.5);
    EXPECT_DOUBLE_EQ(bbox[3].get<double>(), 40.0);
}

TEST(ImageGraphTest, MaskApplyMasksOutsideRegion) {
    const auto img = makeBgrImage({{10, 20, 30}, {40, 50, 60}, {70, 80, 90}, {100, 110, 120}}, 1, 4);
    framedag_engine::typed_graph::GraphRuntime rt;
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "roi"}, {"type", "mask.rect"},
                      {"inputs", {{"x", 1}, {"y", 0}, {"width", 2}, {"height", 1}}}},
                     {{"id", "apply"}, {"type", "mask.apply"},
                      {"inputs", {{"fill", "#FFFFFF"}, {"opacity", 1.0}, {"invert", false}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "roi:reference"}},
                     {{"from", "src:frame"}, {"to", "apply:frame"}},
                     {{"from", "roi:mask"}, {"to", "apply:mask"}},
                     {{"from", "apply:frame"}, {"to", "out:frame"}}}));
    ASSERT_TRUE(compileGraph(dag, rt));
    auto pkt = makePacket(img);
    std::string err;
    ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
    const cv::Mat m = pkt.image.toCvMatView();
    EXPECT_EQ(m.at<cv::Vec3b>(0, 0), cv::Vec3b(255, 255, 255));
    EXPECT_EQ(m.at<cv::Vec3b>(0, 1), cv::Vec3b(40, 50, 60));
    EXPECT_EQ(m.at<cv::Vec3b>(0, 2), cv::Vec3b(70, 80, 90));
    EXPECT_EQ(m.at<cv::Vec3b>(0, 3), cv::Vec3b(255, 255, 255));
}

TEST(ImageGraphTest, RotateExpandProducesSwappedDimensions) {
    const auto img = makeBgrImage({{1, 2, 3}, {4, 5, 6}}, 1, 2);
    framedag_engine::typed_graph::GraphRuntime rt;
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "rot"}, {"type", "image.rotate"},
                      {"inputs", {{"angle", 90.0}, {"expand", true}, {"interpolation", "nearest"}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "rot:frame"}},
                     {{"from", "rot:frame"}, {"to", "out:frame"}}}));
    ASSERT_TRUE(compileGraph(dag, rt));
    auto pkt = makePacket(img);
    std::string err;
    ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
    EXPECT_EQ(pkt.image.width(), 1);
    EXPECT_EQ(pkt.image.height(), 2);
}

TEST(ImageGraphTest, ParameterSocketOverridesLiteralAndHotUpdate) {
    const auto img = makeBgrImage({{100, 100, 100}}, 1, 1);
    framedag_engine::typed_graph::GraphRuntime rt;
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "ev"}, {"type", "value.number"}, {"inputs", {{"value", 0.0}}}},
                     {{"id", "exp"}, {"type", "image.exposure"}, {"inputs", json::object()}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "exp:frame"}},
                     {{"from", "ev:value"}, {"to", "exp:ev"}},
                     {{"from", "exp:frame"}, {"to", "out:frame"}}}));
    ASSERT_TRUE(compileGraph(dag, rt));
    auto pkt = makePacket(img);
    std::string err;
    ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
    const cv::Vec3b base = pkt.image.toCvMatView().at<cv::Vec3b>(0, 0);
    EXPECT_EQ(base, cv::Vec3b(100, 100, 100));

    ASSERT_TRUE(rt.updateNodeConfig("ev",R"({"value":2.0})", err)) << err;
    auto pkt2 = makePacket(img);
    ASSERT_TRUE(rt.execute(pkt2, nullptr, err)) << err;
    const cv::Vec3b brighter = pkt2.image.toCvMatView().at<cv::Vec3b>(0, 0);
    EXPECT_GT(brighter[0], 100);
}

TEST(ImageGraphTest, CompileRejectsTypeMismatchAndMissingInput) {
    framedag_engine::typed_graph::GraphRuntime rt;
    std::string err;
    json badType = baseGraph(
        json::array({makeSrc(),
                     {{"id", "exp"}, {"type", "image.exposure"}, {"inputs", {{"ev", 0.0}}}},
                     {{"id", "gray"}, {"type", "image.grayscale"}, {"inputs", {{"weights", "rec601"}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "exp:frame"}},
                     {{"from", "exp:ev"}, {"to", "gray:weights"}},
                     {{"from", "gray:frame"}, {"to", "out:frame"}}}));
    EXPECT_FALSE(rt.compile(badType, {}, nullptr, err));
    EXPECT_NE(err.find("type mismatch"), std::string::npos) << err;

    json missing = baseGraph(
        json::array({makeSrc(),
                     {{"id", "apply"}, {"type", "mask.apply"}, {"inputs", json::object()}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "apply:frame"}},
                     {{"from", "apply:frame"}, {"to", "out:frame"}}}));
    framedag_engine::typed_graph::GraphRuntime rt2;
    err.clear();
    EXPECT_FALSE(rt2.compile(missing, {}, nullptr, err));
    EXPECT_NE(err.find("missing required input"), std::string::npos) << err;
}

TEST(ImageGraphTest, LegacyInferencePluginBridgesInsideTypedGraph) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    ASSERT_GT(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors), 0) << (errors.empty() ? "" : errors[0]);

    const std::string yoloPath = std::string(FRAMEDAG_TEST_MODELS_DIR) + "/test_yolo.onnx";
    auto jpeg = makeSyntheticJpeg();
    auto decoded = framedag_core::ImageBuffer::decodeEncoded(jpeg);
    ASSERT_TRUE(decoded.has_value());
    const auto img = *decoded;
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "exp"}, {"type", "image.exposure"}, {"inputs", {{"ev", 0.25}}}},
                     {{"id", "yolo"}, {"type", "ort.yolo_detect"},
                      {"inputs", {{"model_path", yoloPath},
                                  {"input_width", 64},
                                  {"input_height", 64},
                                  {"conf", 0.25},
                                  {"labels", json::array({"ok_part", "defect"})}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "exp:frame"}},
                     {{"from", "exp:frame"}, {"to", "yolo:frame"}},
                     {{"from", "yolo:frame"}, {"to", "out:frame"}}}));
    framedag_engine::typed_graph::GraphRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.compile(dag, {}, &loader, err)) << err;
    auto pkt = makePacket(img);
    std::vector<framedag_engine::typed_graph::DebugNodeResult> debug;
    ASSERT_TRUE(rt.execute(pkt, &debug, err)) << err;
    ASSERT_TRUE(pkt.annotations.contains("detections"));
    EXPECT_GE(pkt.annotations["detections"].size(), 1u);
    bool sawYolo = false;
    for (const auto& d : debug) {
        if (d.nodeId == "yolo") {
            sawYolo = true;
            EXPECT_FALSE(d.previewJpeg.empty());
            EXPECT_TRUE(d.ports.size() >= 1);
        }
    }
    EXPECT_TRUE(sawYolo);
}

TEST(ImageGraphTest, DebugSingleFrameTypedPipelineReturnsPortMetadata) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    ASSERT_GT(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors), 0);

    const auto img = makeBgrImage({{10, 20, 30}, {40, 50, 60}}, 1, 2);
    auto png = encodePngBgr(img);
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "gray"}, {"type", "image.grayscale"}, {"inputs", {{"weights", "rec601"}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "gray:frame"}},
                     {{"from", "gray:frame"}, {"to", "out:frame"}}}));
    framedag::worker::DebugFrameReply reply;
    const bool ok = framedag_engine::DagExecutor::debugSingleFrame(
        dag.dump(), png.data(), png.size(), {}, &loader, reply);
    ASSERT_TRUE(ok) << reply.error();
    ASSERT_TRUE(reply.ok()) << reply.error();
    EXPECT_GE(reply.nodes_size(), 2);
    bool sawPorts = false;
    for (const auto& n : reply.nodes()) {
        if (n.node_id() == "gray") {
            sawPorts = n.ports_size() > 0;
            if (n.ports_size() > 0) {
                EXPECT_EQ(n.ports(0).port(), "frame");
                EXPECT_EQ(n.ports(0).type(), "Frame");
            }
        }
    }
    EXPECT_TRUE(sawPorts);
}

TEST(ImageGraphTest, CustomPythonOperatorOutputsProcessedImage) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    ASSERT_GT(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors), 0)
        << (errors.empty() ? "" : errors[0]);

    const auto img = makeBgrImage({{10, 20, 30}, {100, 110, 120}}, 1, 2);
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "custom"}, {"type", "python.custom_op"},
                      {"inputs", {{"operator", "custom_example_py"},
                                  {"operator_dir", std::string(FRAMEDAG_SANDBOX_DIR) + "/custom_operators"},
                                  {"params", {{"gain", 1.5}}},
                                  {"timeout_ms", 5000}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "custom:frame"}},
                     {{"from", "custom:frame"}, {"to", "out:frame"}}}));
    framedag_engine::typed_graph::GraphRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.compile(dag, {}, &loader, err)) << err;
    auto pkt = makePacket(img);
    ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
    const cv::Mat out = pkt.image.toCvMatView();
    ASSERT_FALSE(out.empty());
    EXPECT_EQ(pkt.image.format(), FRAMEDAG_PIX_BGR8);
    EXPECT_EQ(out.at<cv::Vec3b>(0, 0), cv::Vec3b(15, 30, 45));
    EXPECT_EQ(out.at<cv::Vec3b>(0, 1), cv::Vec3b(150, 165, 180));
    ASSERT_TRUE(pkt.annotations.contains("custom_example"));
    EXPECT_EQ(pkt.annotations["custom_example"]["gain"].get<double>(), 1.5);
}

TEST(ImageGraphTest, NodeGroupExpandsAndPropagatesLiteralInputs) {
    const auto img = makeBgrImage({{80, 80, 80}}, 1, 1);
    json group = {
        {"name", "曝光灰度"},
        {"inputs",
         json::array({
             {{"name", "frame"}, {"type", "Frame"}, {"required", true}, {"target", "exp:frame"}},
             {{"name", "ev"}, {"type", "Float"}, {"literal", true}, {"defaultValue", 0.0}, {"target", "exp:ev"}},
         })},
        {"outputs",
         json::array({
             {{"name", "frame"}, {"type", "Frame"}, {"source", "gray:frame"}},
         })},
        {"nodes",
         json::array({
             {{"id", "exp"}, {"type", "image.exposure"}, {"inputs", {{"ev", 0.0}}}},
             {{"id", "gray"}, {"type", "image.grayscale"}, {"inputs", {{"weights", "rec601"}}}},
         })},
        {"edges",
         json::array({
             {{"from", "exp:frame"}, {"to", "gray:frame"}},
         })},
    };
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "g"}, {"type", "group.boost_gray"}, {"inputs", {{"ev", 1.0}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "g:frame"}},
                     {{"from", "g:frame"}, {"to", "out:frame"}}}));
    dag["groups"] = json{{"boost_gray", group}};

    framedag_engine::typed_graph::GraphRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.compile(dag, {}, nullptr, err)) << err;
    auto pkt = makePacket(img);
    std::vector<framedag_engine::typed_graph::DebugNodeResult> debug;
    ASSERT_TRUE(rt.execute(pkt, &debug, err)) << err;
    EXPECT_EQ(pkt.image.format(), FRAMEDAG_PIX_GRAY8);
    // +1 EV in linear light should make 80 noticeably brighter.
    EXPECT_GT(pkt.image.toCvMatView().at<uint8_t>(0, 0), 90);
    bool sawFlattened = false;
    for (const auto& d : debug) {
        if (d.nodeId == "g/exp" || d.nodeId == "g/gray") sawFlattened = true;
    }
    EXPECT_TRUE(sawFlattened);
    EXPECT_FALSE(pkt.annotations.contains("groups"));
}

TEST(ImageGraphTest, NodeGroupRejectsRecursiveDefinitions) {
    json recursive = {
        {"name", "recursive"},
        {"inputs", json::array({{{"name", "frame"}, {"type", "Frame"}, {"target", "self:frame"}}})},
        {"outputs", json::array({{{"name", "frame"}, {"type", "Frame"}, {"source", "self:frame"}}})},
        {"nodes", json::array({{{"id", "self"}, {"type", "group.recursive"}}})},
        {"edges", json::array()},
    };
    json dag = baseGraph(
        json::array({makeSrc(), {{"id", "g"}, {"type", "group.recursive"}}, makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "g:frame"}},
                     {{"from", "g:frame"}, {"to", "out:frame"}}}));
    dag["groups"] = json{{"recursive", recursive}};
    framedag_engine::typed_graph::GraphRuntime rt;
    std::string err;
    EXPECT_FALSE(rt.compile(dag, {}, nullptr, err));
    EXPECT_NE(err.find("recursive node group"), std::string::npos) << err;
}

TEST(ImageGraphTest, ExtraFiltersAndAffineTransform) {
    const auto img = makeBgrImage({{10, 20, 30}, {40, 50, 60}, {70, 80, 90}}, 1, 3);
    auto run = [&](const char* type, json inputs, framedag_core::ImageBuffer& out) {
        framedag_engine::typed_graph::GraphRuntime rt;
        json dag = baseGraph(
            json::array({makeSrc(), {{"id", "op"}, {"type", type}, {"inputs", std::move(inputs)}},
                         makeSink("out")}),
            json::array({{{"from", "src:frame"}, {"to", "op:frame"}},
                         {{"from", "op:frame"}, {"to", "out:frame"}}}));
        ASSERT_TRUE(compileGraph(dag, rt));
        auto pkt = makePacket(img);
        std::string err;
        ASSERT_TRUE(rt.execute(pkt, nullptr, err)) << err;
        out = pkt.image;
    };

    json lutVals = json::array();
    for (int i = 0; i < 256; ++i) lutVals.push_back(255 - i);
    framedag_core::ImageBuffer lutOut;
    run("image.lut", {{"values", lutVals}}, lutOut);
    EXPECT_EQ(lutOut.toCvMatView().at<cv::Vec3b>(0, 0), cv::Vec3b(245, 235, 225));

    framedag_core::ImageBuffer morphOut;
    run("image.morphology", {{"op", "dilate"}, {"kernel_size", 3}, {"iterations", 1}}, morphOut);
    EXPECT_EQ(morphOut.width(), 3);
    EXPECT_EQ(morphOut.height(), 1);
    EXPECT_GT(morphOut.toCvMatView().at<cv::Vec3b>(0, 1)[0], 40);

    framedag_core::ImageBuffer claheOut;
    run("image.clahe", {{"clip_limit", 2.0}, {"tile_width", 4}, {"tile_height", 4}}, claheOut);
    EXPECT_EQ(claheOut.width(), 3);

    // Affine horizontal flip: x' = -x + (W - 1)
    framedag_core::ImageBuffer flipOut;
    run("image.affine", {{"matrix", json::array({-1, 0, 2, 0, 1, 0})},
                         {"interpolation", "nearest"}}, flipOut);
    const cv::Mat fm = flipOut.toCvMatView();
    ASSERT_EQ(fm.cols, 3);
    EXPECT_EQ(fm.at<cv::Vec3b>(0, 0)[0], 70);
    EXPECT_EQ(fm.at<cv::Vec3b>(0, 2)[0], 10);

    // Compile-level parameter validation for LUT length.
    framedag_engine::typed_graph::GraphRuntime rt;
    std::string err;
    json bad = baseGraph(
        json::array({makeSrc(), {{"id", "lut"}, {"type", "image.lut"}, {"inputs", {{"values", json::array({1, 2})}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "lut:frame"}},
                     {{"from", "lut:frame"}, {"to", "out:frame"}}}));
    ASSERT_TRUE(rt.compile(bad, {}, nullptr, err));
    auto pkt = makePacket(img);
    EXPECT_FALSE(rt.execute(pkt, nullptr, err));
    EXPECT_NE(err.find("256"), std::string::npos) << err;
}
