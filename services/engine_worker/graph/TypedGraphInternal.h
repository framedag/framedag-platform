// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "TypedGraph.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include "ImageBuffer.h"

namespace framedag_engine::typed_graph::detail {

using json = nlohmann::json;

struct Space {
    uint64_t id = 0;
    int width = 0;
    int height = 0;
};
using SpacePtr = std::shared_ptr<const Space>;

uint64_t nextSpaceId();
SpacePtr makeSpace(int width, int height);

struct Frame {
    std::shared_ptr<const framedag_core::ImageBuffer> image;
    json annotations = json::object();
    SpacePtr space;
    int64_t frameId = 0;
    int64_t timestampNs = 0;
    std::string streamId;
    std::string name = "frame";
    std::shared_ptr<const framedag_core::AudioFrame> audio;
};

struct FrameList {
    std::vector<Frame> frames;
};

struct Mask {
    std::shared_ptr<const framedag_core::ImageBuffer> image; // GRAY8 coverage 0..255
    SpacePtr space;
};

struct Color {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
    double a = 1.0;
};

// Maps source pixel coordinates to destination pixel coordinates:
//   x' = a*x + b*y + tx
//   y' = c*x + d*y + ty
struct Transform2D {
    double a = 1.0;
    double b = 0.0;
    double tx = 0.0;
    double c = 0.0;
    double d = 1.0;
    double ty = 0.0;
};

struct CropItemMeta {
    int detIndex = -1;
    std::string detId;
    std::string parentLabel;
    Transform2D inverseTransform;
    bool bboxIsXyxy = false;
};

struct FrameBatch {
    std::vector<Frame> frames;
    std::vector<CropItemMeta> meta;
    SpacePtr parentSpace;
};

struct VisualData {
    ValueType kind = ValueType::Detections;
    json items = json::array();
    SpacePtr space;
};

using Value = std::variant<
    Frame,
    FrameList,
    FrameBatch,
    Mask,
    VisualData,
    double,
    int64_t,
    bool,
    std::string,
    json,
    Color,
    Transform2D>;

struct PluginOperator {
    const FrameDAGNodeDescriptor* desc = nullptr;
    void* handle = nullptr;
    std::mutex mutex;

    PluginOperator() = default;
    PluginOperator(const PluginOperator&) = delete;
    PluginOperator& operator=(const PluginOperator&) = delete;
    ~PluginOperator()
    {
        if (desc && handle && desc->destroy) {
            try {
                desc->destroy(handle);
            } catch (...) {
            }
        }
    }
};

struct IncomingEdge {
    std::string node;
    std::string port;
};

struct AsyncTriggerState {
    std::mutex mutex;
    bool inFlight = false;
    bool stopping = false;
    int64_t lastTriggerMs = 0;
    int64_t lastCompleteMs = 0;
    VisualData cachedDetections{ValueType::Detections, json::array(), {}};
    std::thread worker;

    ~AsyncTriggerState()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        if (worker.joinable()) {
            worker.join();
        }
    }
};

struct CompiledNode {
    std::string id;
    NodeDescriptor desc;
    bool builtin = false;
    bool plugin = false;
    bool source = false;
    bool sink = false;
    bool root = false;
    json rawInputs = json::object();
    std::unordered_map<std::string, std::vector<IncomingEdge>> incoming;
    std::unordered_map<std::string, Value> literals;
    std::unique_ptr<PluginOperator> pluginOp;
    std::shared_ptr<AsyncTriggerState> asyncState;
};

// TypedGraphValues.cpp
bool isFinite(double v);
double srgbToLinear(double c);
double linearToSrgb(double c);
uint8_t encodeLinear(double linear);
uint8_t blendLinear8(uint8_t a, uint8_t b, double alpha);
Color parseColorValue(const json& j, std::string& err);
json colorToJson(const Color& c);
Transform2D transformFromCv(const cv::Mat& m);
cv::Mat transformToCv(const Transform2D& t);
std::pair<double, double> applyTransform(const Transform2D& t, double x, double y);
json transformToJson(const Transform2D& t);
void transformPointArray(json& arr, const Transform2D& t);
void transformBBox(json& obj, const Transform2D& t);
void transformAnnotations(json& ann, const Transform2D& t);
cv::Mat frameMat(const Frame& f);
Frame makeFrameFromMat(const Frame& src,
                       const cv::Mat& mat,
                       FrameDAGPixelFormat fmt,
                       bool transformAnnotationsFlag,
                       const Transform2D& transform,
                       SpacePtr newSpace);
Frame makeFrameSharing(const Frame& src,
                       const std::shared_ptr<const framedag_core::ImageBuffer>& image,
                       json annotations,
                       SpacePtr space);
Mask makeMaskFromMat(const cv::Mat& mat, SpacePtr space);
cv::Mat maskMat(const Mask& m);
bool sameSpace(const SpacePtr& a, const SpacePtr& b);
bool transformMask(const Mask& in,
                   const Transform2D& srcToDst,
                   int outW,
                   int outH,
                   SpacePtr outSpace,
                   Mask& out,
                   std::string& err);
std::string pixelFormatName(FrameDAGPixelFormat fmt);
bool packedFormat(FrameDAGPixelFormat fmt);
bool getFrame(const std::unordered_map<std::string, Value>& in, const char* name, Frame& out);
bool getMask(const std::unordered_map<std::string, Value>& in, const char* name, Mask& out);
bool getDouble(const std::unordered_map<std::string, Value>& in, const char* name, double& out);
bool getInt(const std::unordered_map<std::string, Value>& in, const char* name, int64_t& out);
bool getBool(const std::unordered_map<std::string, Value>& in, const char* name, bool& out);
bool getString(const std::unordered_map<std::string, Value>& in, const char* name, std::string& out);
bool getColor(const std::unordered_map<std::string, Value>& in, const char* name, Color& out);
bool unpackFrame(const std::unordered_map<std::string, Value>& in,
                 const char* name,
                 Frame& frame,
                 cv::Mat& mat,
                 FrameDAGPixelFormat& fmt,
                 std::string& err);
int cvInterpolation(const std::string& name);
std::array<double, 3> grayscaleWeights(const std::string& weights);
void grayChannelOrder(FrameDAGPixelFormat fmt, int& rIdx, int& gIdx, int& bIdx);
cv::Mat toGrayMat(const cv::Mat& src, FrameDAGPixelFormat fmt, const std::string& weights);
std::array<uint8_t, 3> colorPixelForFormat(const Color& c, FrameDAGPixelFormat fmt);
bool literalToValue(const PortSpec& port, const json& j, Value& out, std::string& err);
json valueToJson(const Value& v);
bool canWiden(ValueType from, ValueType to);
bool valueTypeFromString(const std::string& name, ValueType& out);
bool parseOptionalJson(const char* text, json& out, std::string& err);
bool descriptorFromPlugin(const FrameDAGNodeDescriptor* d, NodeDescriptor& out, std::string& err);

// TypedGraphDescriptors.cpp
std::vector<NodeDescriptor> buildDescriptors();

// TypedGraphImageOps.cpp
bool execExposure(const std::unordered_map<std::string, Value>& in,
                  std::unordered_map<std::string, Value>& out,
                  std::string& err);
bool execGrayscale(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err);
bool execChannelExtract(const std::unordered_map<std::string, Value>& in,
                        std::unordered_map<std::string, Value>& out,
                        std::string& err);
bool execConvert(const std::unordered_map<std::string, Value>& in,
                 std::unordered_map<std::string, Value>& out,
                 std::string& err);
bool execResize(const std::unordered_map<std::string, Value>& in,
                std::unordered_map<std::string, Value>& out,
                std::string& err);
bool execRotate(const std::unordered_map<std::string, Value>& in,
                std::unordered_map<std::string, Value>& out,
                std::string& err);
bool execCrop(const std::unordered_map<std::string, Value>& in,
              std::unordered_map<std::string, Value>& out,
              std::string& err);
bool execFlip(const std::unordered_map<std::string, Value>& in,
              std::unordered_map<std::string, Value>& out,
              std::string& err);
bool execGaussianBlur(const std::unordered_map<std::string, Value>& in,
                      std::unordered_map<std::string, Value>& out,
                      std::string& err);
bool execThreshold(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err);
bool execClahe(const std::unordered_map<std::string, Value>& in,
               std::unordered_map<std::string, Value>& out,
               std::string& err);
bool execMorphology(const std::unordered_map<std::string, Value>& in,
                    std::unordered_map<std::string, Value>& out,
                    std::string& err);
bool execLut(const std::unordered_map<std::string, Value>& in,
             std::unordered_map<std::string, Value>& out,
             std::string& err);
bool execAffine(const std::unordered_map<std::string, Value>& in,
                std::unordered_map<std::string, Value>& out,
                std::string& err);

// TypedGraphMaskOps.cpp
bool execMaskRect(const std::unordered_map<std::string, Value>& in,
                  std::unordered_map<std::string, Value>& out,
                  std::string& err);
bool execMaskEllipse(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err);
bool execMaskPolygon(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err);
bool execMaskThreshold(const std::unordered_map<std::string, Value>& in,
                       std::unordered_map<std::string, Value>& out,
                       std::string& err);
bool execMaskInvert(const std::unordered_map<std::string, Value>& in,
                    std::unordered_map<std::string, Value>& out,
                    std::string& err);
bool execMaskCombine(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err);
bool execMaskFeather(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err);
bool blendFramesWithMask(const Frame& a,
                         const Frame& b,
                         const Mask& mask,
                         double opacity,
                         bool invert,
                         Frame& out,
                         std::string& err);
bool execMaskApply(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err);
bool execMaskComposite(const std::unordered_map<std::string, Value>& in,
                       std::unordered_map<std::string, Value>& out,
                       std::string& err);

// TypedGraphCascadeOps.cpp
bool execValueMath(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err);
bool executeBuiltin(const std::string& type,
                    const std::unordered_map<std::string, Value>& in,
                    std::unordered_map<std::string, Value>& out,
                    std::string& err);
bool executeAsyncTrigger(CompiledNode& node,
                         const std::unordered_map<std::string, Value>& inputs,
                         std::unordered_map<std::string, Value>& outputs,
                         std::string& err);

// TypedGraphPluginBridge.cpp
json buildLiteralConfig(const CompiledNode& node);
void resolvePluginModelPath(CompiledNode& node,
                            const std::unordered_map<std::string, std::string>& modelPaths);
bool copyPluginImage(const FrameDAGImageView& view,
                     std::shared_ptr<const framedag_core::ImageBuffer>& out,
                     std::string& err);
const Frame* firstFrameInput(const std::unordered_map<std::string, Value>& inputs);
bool executePluginNode(CompiledNode& node,
                       const std::unordered_map<std::string, Value>& inputs,
                       std::unordered_map<std::string, Value>& outputs,
                       std::string& err);

// TypedGraphGroups.cpp
bool expandGroupsToDag(const json& dag, json& flatDag, std::string& err);

} // namespace framedag_engine::typed_graph::detail
