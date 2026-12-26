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

TEST(ImageGraphTest, DetectionPluginBridgesInsideTypedGraph) {
    framedag_core::PluginLoader loader;
    std::vector<std::string> errors;
    ASSERT_GT(loader.loadPluginsFromDir(FRAMEDAG_PLUGINS_DIR, errors), 0)
        << (errors.empty() ? "" : errors[0]);

    auto jpeg = makeSyntheticJpeg();
    auto decoded = framedag_core::ImageBuffer::decodeEncoded(jpeg);
    ASSERT_TRUE(decoded.has_value());
    const auto img = *decoded;
    json dag = baseGraph(
        json::array({makeSrc(),
                     {{"id", "exp"}, {"type", "image.exposure"}, {"inputs", {{"ev", 0.25}}}},
                     {{"id", "contour"}, {"type", "cv.threshold_contour"},
                      {"inputs", {{"threshold", 150},
                                  {"min_area", 400},
                                  {"label", "block"}}}},
                     makeSink("out")}),
        json::array({{{"from", "src:frame"}, {"to", "exp:frame"}},
                     {{"from", "exp:frame"}, {"to", "contour:frame"}},
                     {{"from", "contour:frame"}, {"to", "out:frame"}}}));
    framedag_engine::typed_graph::GraphRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.compile(dag, {}, &loader, err)) << err;
    auto pkt = makePacket(img);
    std::vector<framedag_engine::typed_graph::DebugNodeResult> debug;
    ASSERT_TRUE(rt.execute(pkt, &debug, err)) << err;
    ASSERT_TRUE(pkt.annotations.contains("detections"));
    EXPECT_GE(pkt.annotations["detections"].size(), 1u);
    bool sawContour = false;
    for (const auto& d : debug) {
        if (d.nodeId == "contour") {
            sawContour = true;
            EXPECT_FALSE(d.previewJpeg.empty());
            EXPECT_TRUE(d.ports.size() >= 1);
        }
    }
    EXPECT_TRUE(sawContour);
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

TEST(ImageGraphTest, VisualTypesAndCascadeCropBatchMerge) {
    // 1. Cascade: extract_detections -> crop_by_detections -> implicit batch exposure -> merge_attributes
    cv::Mat m(120, 160, CV_8UC3, cv::Scalar(20, 30, 40));
    cv::rectangle(m, cv::Rect(20, 10, 40, 30), cv::Scalar(200, 100, 50), -1);
    const auto img = framedag_core::ImageBuffer::fromCvMatCopy(m, FRAMEDAG_PIX_BGR8);

    const json dag = baseGraph(
        json::array({
            makeSrc(),
            {{"id", "ext"}, {"type", "vision.extract_detections"},
             {"inputs", {{"min_score", 0.5}}}},
            {{"id", "crop"}, {"type", "vision.crop_by_detections"},
             {"inputs", {{"padding", 0.0}, {"filter_labels", "person"}, {"min_size", 4}}}},
            {{"id", "exp"}, {"type", "image.exposure"},
             {"inputs", {{"ev", 0.5}}}},
            {{"id", "merge"}, {"type", "vision.merge_attributes"},
             {"inputs", {{"attribute_key", "sub_attributes"}, {"merge_sub_detections", true}}}},
            makeSink("out"),
        }),
        json::array({
            {{"from", "src:frame"}, {"to", "ext:frame"}},
            {{"from", "ext:frame"}, {"to", "crop:frame"}},
            {{"from", "ext:detections"}, {"to", "crop:detections"}},
            {{"from", "crop:crops"}, {"to", "exp:frame"}},
            {{"from", "src:frame"}, {"to", "merge:frame"}},
            {{"from", "exp:frame"}, {"to", "merge:batch"}},
            {{"from", "ext:detections"}, {"to", "merge:detections"}},
            {{"from", "merge:frame"}, {"to", "out:frame"}},
        }));

    framedag_engine::typed_graph::GraphRuntime rt;
    ASSERT_TRUE(compileGraph(dag, rt));

    auto pkt = makePacket(img);
    pkt.annotations["detections"] = json::array({
        {{"id", "d0"}, {"label", "person"}, {"score", 0.9}, {"bbox", {20, 10, 40, 30}}},
        {{"id", "d1"}, {"label", "car"}, {"score", 0.8}, {"bbox", {80, 60, 40, 30}}},
        {{"id", "d2"}, {"label", "person"}, {"score", 0.2}, {"bbox", {5, 5, 20, 20}}},
    });

    std::vector<framedag_engine::typed_graph::DebugNodeResult> dbg;
    std::string err;
    ASSERT_TRUE(rt.execute(pkt, &dbg, err)) << err;
    ASSERT_TRUE(pkt.annotations.contains("detections"));
    // extract_detections filtered out d2 (score 0.2 < 0.5) -> 2 detections remain.
    ASSERT_EQ(pkt.annotations["detections"].size(), 2u);
    EXPECT_EQ(pkt.annotations["detections"][0].value("id", ""), "d0");

    // Verify crop_by_detections emitted exactly 1 crop (for "person") and exposure processed it.
    bool sawCropCount = false;
    for (const auto& dn : dbg) {
        if (dn.nodeId == "crop") {
            for (const auto& p : dn.ports) {
                if (p.port == "crops") {
                    EXPECT_EQ(p.type, "FrameBatch");
                    const auto sum = json::parse(p.summaryJson);
                    EXPECT_EQ(sum.value("count", 0), 1);
                    sawCropCount = true;
                }
            }
        }
    }
    EXPECT_TRUE(sawCropCount);

    // 2. Empty detections frame must run cleanly through batch mapping.
    auto emptyPkt = makePacket(img);
    emptyPkt.annotations["detections"] = json::array();
    ASSERT_TRUE(rt.execute(emptyPkt, nullptr, err)) << err;
    ASSERT_TRUE(emptyPkt.annotations.contains("detections"));
    EXPECT_TRUE(emptyPkt.annotations["detections"].empty());

    // 3. Type mismatch: connecting Detections port into Mask input must fail compilation.
    const json badDag = baseGraph(
        json::array({
            makeSrc(),
            {{"id", "ext"}, {"type", "vision.extract_detections"}, {"inputs", json::object()}},
            {{"id", "apply"}, {"type", "mask.apply"}, {"inputs", json::object()}},
            makeSink("out"),
        }),
        json::array({
            {{"from", "src:frame"}, {"to", "ext:frame"}},
            {{"from", "src:frame"}, {"to", "apply:frame"}},
            {{"from", "ext:detections"}, {"to", "apply:mask"}},
            {{"from", "apply:frame"}, {"to", "out:frame"}},
        }));
    framedag_engine::typed_graph::GraphRuntime badRt;
    std::string badErr;
    EXPECT_FALSE(badRt.compile(badDag, {}, nullptr, badErr));
    EXPECT_NE(badErr.find("type mismatch"), std::string::npos) << badErr;
}

TEST(ImageGraphTest, DebugMemoizationReusesUpstreamNodesOnDownstreamChange) {
    cv::Mat m(64, 64, CV_8UC3, cv::Scalar(100, 120, 140));
    const auto img1 = framedag_core::ImageBuffer::fromCvMatCopy(m, FRAMEDAG_PIX_BGR8);
    cv::Mat m2(64, 64, CV_8UC3, cv::Scalar(20, 40, 60));
    const auto img2 = framedag_core::ImageBuffer::fromCvMatCopy(m2, FRAMEDAG_PIX_BGR8);

    auto makeDag = [](double minScore) {
        return baseGraph(
            json::array({
                makeSrc(),
                {{"id", "blur"}, {"type", "image.gaussian_blur"}, {"inputs", {{"sigma", 2.0}}}},
                {{"id", "filt"}, {"type", "vision.filter_detections"},
                 {"inputs", {{"min_score", minScore}}}},
                makeSink("out"),
            }),
            json::array({
                {{"from", "src:frame"}, {"to", "blur:frame"}},
                {{"from", "blur:frame"}, {"to", "filt:frame"}},
                {{"from", "filt:frame"}, {"to", "out:frame"}},
            }));
    };

    framedag_engine::typed_graph::DebugMemoCache cache(16);
    std::string err;

    // Run 1: cold cache
    framedag_engine::typed_graph::GraphRuntime rt1;
    ASSERT_TRUE(compileGraph(makeDag(0.3), rt1));
    auto pkt1 = makePacket(img1);
    std::vector<framedag_engine::typed_graph::DebugNodeResult> dbg1;
    ASSERT_TRUE(rt1.execute(pkt1, &dbg1, nullptr, &cache, err)) << err;
    EXPECT_GT(cache.size(), 0u);
    for (const auto& dn : dbg1) {
        EXPECT_FALSE(dn.cached) << dn.nodeId;
    }

    // Run 2: change ONLY downstream min_score -> upstream 'blur' MUST hit cache, 'filt' MUST miss
    framedag_engine::typed_graph::GraphRuntime rt2;
    ASSERT_TRUE(compileGraph(makeDag(0.7), rt2));
    auto pkt2 = makePacket(img1);
    std::vector<framedag_engine::typed_graph::DebugNodeResult> dbg2;
    ASSERT_TRUE(rt2.execute(pkt2, &dbg2, nullptr, &cache, err)) << err;
    bool blurCached = false;
    bool filtCached = true;
    for (const auto& dn : dbg2) {
        if (dn.nodeId == "blur") blurCached = dn.cached;
        if (dn.nodeId == "filt") filtCached = dn.cached;
    }
    EXPECT_TRUE(blurCached);
    EXPECT_FALSE(filtCached);

    // Run 3: change input image pixels -> 'blur' MUST invalidate and recompute
    auto pkt3 = makePacket(img2);
    std::vector<framedag_engine::typed_graph::DebugNodeResult> dbg3;
    ASSERT_TRUE(rt2.execute(pkt3, &dbg3, nullptr, &cache, err)) << err;
    bool blurCachedAfterPixelChange = true;
    for (const auto& dn : dbg3) {
        if (dn.nodeId == "blur") blurCachedAfterPixelChange = dn.cached;
    }
    EXPECT_FALSE(blurCachedAfterPixelChange);
}

TEST(ImageGraphTest, AsyncTriggerDoesNotBlockFastPathAndCachesResult) {
    cv::Mat m(64, 64, CV_8UC3, cv::Scalar(15, 25, 35));
    const auto img = framedag_core::ImageBuffer::fromCvMatCopy(m, FRAMEDAG_PIX_BGR8);

    const json dag = baseGraph(
        json::array({
            makeSrc(),
            {{"id", "async"},
             {"type", "flow.async_trigger"},
             {"inputs",
              {{"trigger_condition", "interval"},
               {"min_interval_ms", 2000},
               {"ttl_ms", 5000},
               {"simulate_delay_ms", 120}}}},
            makeSink("out"),
        }),
        json::array({
            {{"from", "src:frame"}, {"to", "async:frame"}},
            {{"from", "async:frame"}, {"to", "out:frame"}},
        }));

    framedag_engine::typed_graph::GraphRuntime rt;
    ASSERT_TRUE(compileGraph(dag, rt));

    auto pkt1 = makePacket(img);
    pkt1.annotations["detections"] = json::array({
        {{"id", "d1"}, {"label", "person"}, {"score", 0.92}, {"bbox", {5, 5, 20, 20}}},
    });

    std::vector<framedag_engine::typed_graph::DebugNodeResult> dbg1;
    std::string err;
    const auto t0 = std::chrono::steady_clock::now();
    ASSERT_TRUE(rt.execute(pkt1, &dbg1, err)) << err;
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - t0)
                               .count();
    EXPECT_LT(elapsedMs, 80) << "Fast path must not block on 120ms slow path";

    std::string status1;
    for (const auto& dn : dbg1) {
        if (dn.nodeId == "async") {
            for (const auto& p : dn.ports) {
                if (p.port == "status") {
                    const auto j = json::parse(p.summaryJson);
                    status1 = j.value("value", "");
                }
            }
        }
    }
    EXPECT_EQ(status1, "triggered");

    // Wait for background slow path to complete, then run frame 2 within min_interval_ms.
    std::this_thread::sleep_for(std::chrono::milliseconds(170));
    auto pkt2 = makePacket(img);
    std::vector<framedag_engine::typed_graph::DebugNodeResult> dbg2;
    ASSERT_TRUE(rt.execute(pkt2, &dbg2, err)) << err;

    std::string status2;
    int asyncDetCount = 0;
    bool sawAsyncFlag = false;
    for (const auto& dn : dbg2) {
        if (dn.nodeId == "async") {
            for (const auto& p : dn.ports) {
                if (p.port == "status") {
                    status2 = json::parse(p.summaryJson).value("value", "");
                } else if (p.port == "detections") {
                    const auto j = json::parse(p.summaryJson);
                    asyncDetCount = j.value("count", 0);
                    if (j.contains("items") && j["items"].is_array() && !j["items"].empty()) {
                        sawAsyncFlag = j["items"][0].value("async_processed", false);
                    }
                }
            }
        }
    }
    EXPECT_EQ(status2, "cached");
    EXPECT_EQ(asyncDetCount, 1);
    EXPECT_TRUE(sawAsyncFlag);
}

