// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraph.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <regex>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>

#include <opencv2/imgproc.hpp>

#include "ImageBuffer.h"

namespace framedag_engine::typed_graph {

namespace {

using json = nlohmann::json;

// ---------------------------------------------------------------------------
// Typed runtime values
// ---------------------------------------------------------------------------

struct Space {
    uint64_t id = 0;
    int width = 0;
    int height = 0;
};
using SpacePtr = std::shared_ptr<const Space>;

std::atomic<uint64_t> g_spaceSeq{1};

SpacePtr makeSpace(int width, int height)
{
    auto s = std::make_shared<Space>();
    s->id = g_spaceSeq.fetch_add(1, std::memory_order_relaxed);
    s->width = width;
    s->height = height;
    return s;
}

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

bool isFinite(double v)
{
    return std::isfinite(v);
}

double srgbToLinear(double c)
{
    if (c <= 0.04045) return c / 12.92;
    return std::pow((c + 0.055) / 1.055, 2.4);
}

double linearToSrgb(double c)
{
    c = std::clamp(c, 0.0, 1.0);
    if (c <= 0.0031308) return 12.92 * c;
    return 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
}

uint8_t encodeLinear(double linear)
{
    return static_cast<uint8_t>(std::clamp(std::lround(linearToSrgb(linear) * 255.0), 0L, 255L));
}

Color parseColorValue(const json& j, std::string& err)
{
    Color out;
    if (j.is_string()) {
        std::string s = j.get<std::string>();
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (s == "black") return out;
        if (s == "white") { out.r = out.g = out.b = 255; return out; }
        if (s == "red") { out.r = 255; return out; }
        if (s == "green") { out.g = 255; return out; }
        if (s == "blue") { out.b = 255; return out; }
        if (s.size() == 7 && s[0] == '#') {
            auto hex = [&](size_t pos) -> int {
                const char h = s[pos];
                const char l = s[pos + 1];
                auto val = [](char ch) -> int {
                    if (ch >= '0' && ch <= '9') return ch - '0';
                    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
                    return -1;
                };
                const int hi = val(h);
                const int lo = val(l);
                if (hi < 0 || lo < 0) return -1;
                return hi * 16 + lo;
            };
            const int r = hex(1), g = hex(3), b = hex(5);
            if (r < 0 || g < 0 || b < 0) {
                err = "invalid hex color: " + s;
                return out;
            }
            out.r = static_cast<uint8_t>(r);
            out.g = static_cast<uint8_t>(g);
            out.b = static_cast<uint8_t>(b);
            return out;
        }
        err = "invalid color literal: " + s;
        return out;
    }
    if (!j.is_object()) {
        err = "color must be a hex string or {r,g,b} object";
        return out;
    }
    double r = 0, g = 0, b = 0, a = 1.0;
    auto read = [&](const char* key, double& dst, bool required) -> bool {
        auto it = j.find(key);
        if (it == j.end()) return !required;
        if (!it->is_number()) return false;
        dst = it->get<double>();
        return isFinite(dst);
    };
    if (!read("r", r, true) || !read("g", g, true) || !read("b", b, true) ||
        !read("a", a, false)) {
        err = "color object requires numeric r,g,b (and optional a)";
        return out;
    }
    out.r = static_cast<uint8_t>(std::clamp(std::lround(r), 0L, 255L));
    out.g = static_cast<uint8_t>(std::clamp(std::lround(g), 0L, 255L));
    out.b = static_cast<uint8_t>(std::clamp(std::lround(b), 0L, 255L));
    out.a = std::clamp(a, 0.0, 1.0);
    return out;
}

json colorToJson(const Color& c)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", c.r, c.g, c.b);
    return json{{"hex", buf}, {"r", c.r}, {"g", c.g}, {"b", c.b}, {"a", c.a}};
}

Transform2D transformFromCv(const cv::Mat& m)
{
    Transform2D t;
    t.a = m.at<double>(0, 0);
    t.b = m.at<double>(0, 1);
    t.tx = m.at<double>(0, 2);
    t.c = m.at<double>(1, 0);
    t.d = m.at<double>(1, 1);
    t.ty = m.at<double>(1, 2);
    return t;
}

cv::Mat transformToCv(const Transform2D& t)
{
    cv::Mat m(2, 3, CV_64F);
    m.at<double>(0, 0) = t.a;
    m.at<double>(0, 1) = t.b;
    m.at<double>(0, 2) = t.tx;
    m.at<double>(1, 0) = t.c;
    m.at<double>(1, 1) = t.d;
    m.at<double>(1, 2) = t.ty;
    return m;
}

std::pair<double, double> applyTransform(const Transform2D& t, double x, double y)
{
    return {t.a * x + t.b * y + t.tx, t.c * x + t.d * y + t.ty};
}


json transformToJson(const Transform2D& t)
{
    return json{{"a", t.a}, {"b", t.b}, {"tx", t.tx},
                {"c", t.c}, {"d", t.d}, {"ty", t.ty}};
}

void transformPointArray(json& arr, const Transform2D& t)
{
    if (!arr.is_array()) return;
    for (auto& p : arr) {
        if (p.is_array() && p.size() >= 2 && p[0].is_number() && p[1].is_number()) {
            const auto [x, y] = applyTransform(t, p[0].get<double>(), p[1].get<double>());
            p[0] = x;
            p[1] = y;
        } else if (p.is_object() && p.contains("x") && p.contains("y") &&
                   p["x"].is_number() && p["y"].is_number()) {
            const auto [x, y] = applyTransform(t, p["x"].get<double>(), p["y"].get<double>());
            p["x"] = x;
            p["y"] = y;
        }
    }
}

void transformBBox(json& obj, const Transform2D& t)
{
    if (!obj.is_object() || !obj.contains("bbox") || !obj["bbox"].is_array() ||
        obj["bbox"].size() != 4) {
        return;
    }
    const auto& b = obj["bbox"];
    if (!b[0].is_number() || !b[1].is_number() || !b[2].is_number() || !b[3].is_number()) {
        return;
    }
    const double x1 = b[0].get<double>(), y1 = b[1].get<double>();
    const double x2 = b[2].get<double>(), y2 = b[3].get<double>();
    const auto p1 = applyTransform(t, x1, y1);
    const auto p2 = applyTransform(t, x2, y1);
    const auto p3 = applyTransform(t, x2, y2);
    const auto p4 = applyTransform(t, x1, y2);
    const double minX = std::min({p1.first, p2.first, p3.first, p4.first});
    const double maxX = std::max({p1.first, p2.first, p3.first, p4.first});
    const double minY = std::min({p1.second, p2.second, p3.second, p4.second});
    const double maxY = std::max({p1.second, p2.second, p3.second, p4.second});
    obj["bbox"] = json::array({minX, minY, maxX, maxY});
}

void transformAnnotations(json& ann, const Transform2D& t)
{
    if (!ann.is_object()) return;
    for (const char* key : {"detections", "segmentations", "ocr"}) {
        auto it = ann.find(key);
        if (it == ann.end() || !it->is_array()) continue;
        for (auto& item : *it) {
            transformBBox(item, t);
            if (item.is_object()) {
                for (const char* ptsKey : {"points", "polygon", "keypoints"}) {
                    auto pit = item.find(ptsKey);
                    if (pit != item.end() && pit->is_array()) transformPointArray(*pit, t);
                }
            }
        }
    }
    for (const char* key : {"zones", "keypoints"}) {
        auto it = ann.find(key);
        if (it == ann.end() || !it->is_array()) continue;
        for (auto& item : *it) {
            if (item.is_object()) {
                for (const char* ptsKey : {"points", "keypoints"}) {
                    auto pit = item.find(ptsKey);
                    if (pit != item.end() && pit->is_array()) transformPointArray(*pit, t);
                }
            } else if (key == std::string_view("keypoints")) {
                transformPointArray(*it, t);
                break;
            }
        }
    }
}

cv::Mat frameMat(const Frame& f)
{
    if (!f.image || f.image->empty()) return {};
    return f.image->toCvMatView();
}

Frame makeFrameFromMat(const Frame& src,
                       const cv::Mat& mat,
                       FrameDAGPixelFormat fmt,
                       bool transformAnnotationsFlag,
                       const Transform2D& transform,
                       SpacePtr newSpace)
{
    Frame out;
    out.image = std::make_shared<framedag_core::ImageBuffer>(
        framedag_core::ImageBuffer::fromCvMatCopy(mat, fmt));
    out.annotations = src.annotations;
    if (transformAnnotationsFlag) transformAnnotations(out.annotations, transform);
    out.space = newSpace ? std::move(newSpace)
                         : (src.space ? src.space : makeSpace(mat.cols, mat.rows));
    out.frameId = src.frameId;
    out.timestampNs = src.timestampNs;
    out.streamId = src.streamId;
    return out;
}

Frame makeFrameSharing(const Frame& src,
                       const std::shared_ptr<const framedag_core::ImageBuffer>& image,
                       json annotations,
                       SpacePtr space)
{
    Frame out = src;
    out.image = image;
    out.annotations = std::move(annotations);
    out.space = space ? std::move(space)
                      : (image ? makeSpace(image->width(), image->height()) : nullptr);
    return out;
}

Mask makeMaskFromMat(const cv::Mat& mat, SpacePtr space)
{
    Mask m;
    m.image = std::make_shared<framedag_core::ImageBuffer>(
        framedag_core::ImageBuffer::fromCvMatCopy(mat, FRAMEDAG_PIX_GRAY8));
    m.space = std::move(space);
    return m;
}

cv::Mat maskMat(const Mask& m)
{
    if (!m.image || m.image->empty()) return {};
    return m.image->toCvMatView();
}

bool sameSpace(const SpacePtr& a, const SpacePtr& b)
{
    return a && b && a.get() == b.get();
}

bool transformMask(const Mask& in,
                   const Transform2D& srcToDst,
                   int outW,
                   int outH,
                   SpacePtr outSpace,
                   Mask& out,
                   std::string& err)
{
    cv::Mat src = maskMat(in);
    if (src.empty() || src.type() != CV_8UC1) {
        err = "invalid mask image";
        return false;
    }
    if (outW <= 0 || outH <= 0) {
        err = "invalid output mask size";
        return false;
    }
    cv::Mat dst;
    cv::warpAffine(src, dst, transformToCv(srcToDst), cv::Size(outW, outH),
                   cv::INTER_NEAREST, cv::BORDER_CONSTANT, cv::Scalar(0));
    out = makeMaskFromMat(dst, std::move(outSpace));
    return true;
}

std::string pixelFormatName(FrameDAGPixelFormat fmt)
{
    switch (fmt) {
        case FRAMEDAG_PIX_BGR8: return "BGR8";
        case FRAMEDAG_PIX_RGB8: return "RGB8";
        case FRAMEDAG_PIX_GRAY8: return "GRAY8";
        case FRAMEDAG_PIX_NV12: return "NV12";
        case FRAMEDAG_PIX_I420: return "I420";
        case FRAMEDAG_PIX_FLOAT32_CHW: return "FLOAT32_CHW";
    }
    return "UNKNOWN";
}

bool packedFormat(FrameDAGPixelFormat fmt)
{
    return fmt == FRAMEDAG_PIX_BGR8 || fmt == FRAMEDAG_PIX_RGB8 || fmt == FRAMEDAG_PIX_GRAY8;
}

bool getFrame(const std::unordered_map<std::string, Value>& in, const char* name, Frame& out)
{
    auto it = in.find(name);
    if (it == in.end()) return false;
    const auto* f = std::get_if<Frame>(&it->second);
    if (!f || !f->image || f->image->empty()) return false;
    out = *f;
    return true;
}

bool getMask(const std::unordered_map<std::string, Value>& in, const char* name, Mask& out)
{
    auto it = in.find(name);
    if (it == in.end()) return false;
    const auto* m = std::get_if<Mask>(&it->second);
    if (!m || !m->image || m->image->empty()) return false;
    out = *m;
    return true;
}

bool getDouble(const std::unordered_map<std::string, Value>& in, const char* name, double& out)
{
    auto it = in.find(name);
    if (it == in.end()) return false;
    if (const auto* d = std::get_if<double>(&it->second)) {
        out = *d;
        return isFinite(out);
    }
    if (const auto* i = std::get_if<int64_t>(&it->second)) {
        out = static_cast<double>(*i);
        return isFinite(out);
    }
    return false;
}

bool getInt(const std::unordered_map<std::string, Value>& in, const char* name, int64_t& out)
{
    auto it = in.find(name);
    if (it == in.end()) return false;
    if (const auto* i = std::get_if<int64_t>(&it->second)) {
        out = *i;
        return true;
    }
    return false;
}

bool getBool(const std::unordered_map<std::string, Value>& in, const char* name, bool& out)
{
    auto it = in.find(name);
    if (it == in.end()) return false;
    const auto* b = std::get_if<bool>(&it->second);
    if (!b) return false;
    out = *b;
    return true;
}

bool getString(const std::unordered_map<std::string, Value>& in, const char* name, std::string& out)
{
    auto it = in.find(name);
    if (it == in.end()) return false;
    const auto* s = std::get_if<std::string>(&it->second);
    if (!s) return false;
    out = *s;
    return true;
}

bool getColor(const std::unordered_map<std::string, Value>& in, const char* name, Color& out)
{
    auto it = in.find(name);
    if (it == in.end()) return false;
    const auto* c = std::get_if<Color>(&it->second);
    if (!c) return false;
    out = *c;
    return true;
}


// ---------------------------------------------------------------------------
// Built-in typed node descriptors
// ---------------------------------------------------------------------------

PortSpec port(std::string name,
              std::string label,
              ValueType type,
              bool required = false,
              bool literal = false,
              json defaultValue = json(),
              json valueSchema = json::object(),
              json ui = json::object(),
              bool variadic = false)
{
    PortSpec p;
    p.name = std::move(name);
    p.label = std::move(label);
    p.type = type;
    p.required = required;
    p.literal = literal;
    p.variadic = variadic;
    p.defaultValue = std::move(defaultValue);
    p.valueSchema = std::move(valueSchema);
    p.ui = std::move(ui);
    return p;
}

PortSpec outPort(std::string name, std::string label, ValueType type, bool variadic = false)
{
    return port(std::move(name), std::move(label), type, false, false, json(), json::object(),
                json::object(), variadic);
}

NodeDescriptor descriptor(std::string typeId,
                          std::string displayName,
                          std::string category,
                          std::string description,
                          std::string spatialEffect,
                          std::vector<PortSpec> inputs,
                          std::vector<PortSpec> outputs)
{
    NodeDescriptor d;
    d.typeId = std::move(typeId);
    d.displayName = std::move(displayName);
    d.category = std::move(category);
    d.description = std::move(description);
    d.spatialEffect = std::move(spatialEffect);
    d.inputs = std::move(inputs);
    d.outputs = std::move(outputs);
    return d;
}

json enumSchema(std::initializer_list<const char*> values)
{
    json arr = json::array();
    for (const char* v : values) arr.push_back(v);
    return json{{"enum", arr}};
}

json numSchema(double minVal, double maxVal)
{
    return json{{"minimum", minVal}, {"maximum", maxVal}};
}

json intSchema(int64_t minVal, int64_t maxVal)
{
    return json{{"minimum", minVal}, {"maximum", maxVal}};
}

json sliderUi(double step, std::string unit = {})
{
    json ui{{"widget", "slider"}, {"step", step}};
    if (!unit.empty()) ui["unit"] = std::move(unit);
    return ui;
}

std::vector<NodeDescriptor> buildDescriptors()
{
    std::vector<NodeDescriptor> d;
    auto frameIn = [] { return port("frame", "Frame", ValueType::Frame, true, false); };
    auto maskOut = [] { return outPort("mask", "Mask", ValueType::Mask); };
    auto transformOut = [] { return outPort("transform", "Transform Matrix", ValueType::Transform2D); };

    // ---- color / tone -----------------------------------------------------
    d.push_back(descriptor(
        "image.exposure", "Exposure Compensation", "image.color",
        "Adjust exposure in linear light by EV (sRGB decode -> gain -> encode)", "none",
        {frameIn(),
         port("ev", "Exposure EV", ValueType::Float, false, true, 0.0,
              numSchema(-10.0, 10.0), sliderUi(0.1, "EV"))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.grayscale", "Grayscale Conversion", "image.color",
        "Convert color image to single-channel grayscale using Rec.601 / Rec.709 / average weights", "none",
        {frameIn(),
         port("weights", "Grayscale Weights", ValueType::Enum, false, true, "rec601",
              enumSchema({"rec601", "rec709", "average"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.channel_extract", "Channel Extraction", "image.color",
        "Extract R/G/B/gray channel according to pixel format semantics", "none",
        {frameIn(),
         port("channel", "Channel", ValueType::Enum, false, true, "R",
              enumSchema({"R", "G", "B", "GRAY"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.convert", "Pixel Format Conversion", "image.color",
        "Explicitly convert pixel format between BGR8 / RGB8 / GRAY8", "none",
        {frameIn(),
         port("format", "Target Format", ValueType::Enum, false, true, "bgr8",
              enumSchema({"bgr8", "rgb8", "gray8"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    // ---- geometry ---------------------------------------------------------
    d.push_back(descriptor(
        "image.resize", "Resize", "image.geometry",
        "Resize image with stretch/fit/pad modes and transform annotations and optional Mask", "transform",
        {frameIn(),
         port("width", "Target Width", ValueType::Int, true, true, 640, intSchema(1, 16384)),
         port("height", "Target Height", ValueType::Int, true, true, 480, intSchema(1, 16384)),
         port("mode", "Resize Mode", ValueType::Enum, false, true, "stretch",
              enumSchema({"stretch", "fit", "fill"}), json{{"widget", "select"}}),
         port("interpolation", "Interpolation", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "area", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("pad_color", "Fill Color", ValueType::Color, false, true, "#000000"),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.rotate", "Rotate", "image.geometry",
        "Rotate image by angle (counter-clockwise positive) with canvas expansion and border fill", "transform",
        {frameIn(),
         port("angle", "Angle", ValueType::Float, false, true, 0.0,
              numSchema(-360.0, 360.0), sliderUi(1.0, "°")),
         port("expand", "Expand Canvas", ValueType::Bool, false, true, false),
         port("border", "Border Mode", ValueType::Enum, false, true, "constant",
              enumSchema({"constant", "replicate", "reflect"}),
              json{{"widget", "select"}}),
         port("interpolation", "Interpolation", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.crop", "Crop", "image.geometry",
        "Crop a rectangle and transform annotations and optional Mask", "transform",
        {frameIn(),
         port("x", "X", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("y", "Y", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("width", "Width", ValueType::Int, true, true, 320, intSchema(1, 16384)),
         port("height", "Height", ValueType::Int, true, true, 240, intSchema(1, 16384)),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.flip", "Flip", "image.geometry",
        "Flip image horizontally/vertically and transform annotations and optional Mask", "transform",
        {frameIn(),
         port("axis", "Flip Axis", ValueType::Enum, false, true, "horizontal",
              enumSchema({"horizontal", "vertical", "both"}),
              json{{"widget", "select"}}),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    // ---- masks ------------------------------------------------------------
    d.push_back(descriptor(
        "mask.rect", "Rectangle Mask", "image.mask",
        "Generate a rectangle Mask in reference image space", "none",
        {port("reference", "Reference Frame", ValueType::Frame, true, false),
         port("x", "X", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("y", "Y", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("width", "Width", ValueType::Int, true, true, 100, intSchema(1, 16384)),
         port("height", "Height", ValueType::Int, true, true, 100, intSchema(1, 16384))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.ellipse", "Ellipse Mask", "image.mask",
        "Generate a filled ellipse Mask in reference image space", "none",
        {port("reference", "Reference Frame", ValueType::Frame, true, false),
         port("cx", "Center X", ValueType::Float, true, true, 100.0, numSchema(0.0, 32768.0)),
         port("cy", "Center Y", ValueType::Float, true, true, 100.0, numSchema(0.0, 32768.0)),
         port("rx", "Radius X", ValueType::Float, true, true, 50.0, numSchema(0.1, 32768.0)),
         port("ry", "Radius Y", ValueType::Float, true, true, 50.0, numSchema(0.1, 32768.0))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.polygon", "Polygon Mask", "image.mask",
        "Generate a polygon Mask in reference image space (points is a JSON array of pixel coordinates)", "none",
        {port("reference", "Reference Frame", ValueType::Frame, true, false),
         port("points", "Vertices [[x,y],...]", ValueType::String, true, true,
              "[[20,20],[180,20],[100,160]]", json::object(),
              json{{"widget", "textarea"}})},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.threshold", "Threshold Mask", "image.mask",
        "Threshold image luminance and output a Mask", "none",
        {frameIn(),
         port("threshold", "Threshold", ValueType::Float, false, true, 128.0,
              numSchema(0.0, 255.0), sliderUi(1.0)),
         port("invert", "Invert", ValueType::Bool, false, true, false)},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.invert", "Invert Mask", "image.mask",
        "Invert Mask: m' = 255 - m", "none",
        {port("mask", "Mask", ValueType::Mask, true, false)},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.combine", "Combine Masks", "image.mask",
        "AND/OR/XOR/difference of two Masks in the same space", "none",
        {port("mask_a", "Mask A", ValueType::Mask, true, false),
         port("mask_b", "Mask B", ValueType::Mask, true, false),
         port("mode", "Operation", ValueType::Enum, false, true, "and",
              enumSchema({"and", "or", "xor", "difference"}),
              json{{"widget", "select"}})},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.feather", "Feather Mask", "image.mask",
        "Apply Gaussian feathering to Mask", "none",
        {port("mask", "Mask", ValueType::Mask, true, false),
         port("radius", "Feather Radius", ValueType::Float, false, true, 3.0,
              numSchema(0.0, 100.0), sliderUi(0.5))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.apply", "Apply Mask", "image.mask",
        "Keep pixels inside Mask and replace outside with the specified color", "none",
        {frameIn(),
         port("mask", "Mask", ValueType::Mask, true, false),
         port("fill", "Fill Color", ValueType::Color, false, true, "#000000"),
         port("opacity", "Opacity", ValueType::Float, false, true, 1.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("invert", "Invert Mask", ValueType::Bool, false, true, false)},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "mask.composite", "Composite Masks", "image.mask",
        "Composite foreground Frame over background Frame in linear light using Mask", "none",
        {port("fg", "Foreground Frame", ValueType::Frame, true, false),
         port("bg", "Background Frame", ValueType::Frame, true, false),
         port("mask", "Mask", ValueType::Mask, true, false),
         port("opacity", "Opacity", ValueType::Float, false, true, 1.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("invert", "Invert Mask", ValueType::Bool, false, true, false)},
        {outPort("frame", "Frame", ValueType::Frame)}));

    // ---- values / parameters ---------------------------------------------
    d.push_back(descriptor(
        "value.number", "Value", "value",
        "Float constant connectable to any Float parameter socket", "none",
        {port("value", "Value", ValueType::Float, false, true, 0.0)},
        {outPort("value", "Value", ValueType::Float)}));

    d.push_back(descriptor(
        "value.int", "Integer", "value",
        "Integer constant connectable to any Int parameter socket", "none",
        {port("value", "Value", ValueType::Int, false, true, 0,
              intSchema(-2147483648LL, 2147483647LL))},
        {outPort("value", "Value", ValueType::Int)}));

    d.push_back(descriptor(
        "value.bool", "Boolean", "value",
        "Boolean constant connectable to any Bool parameter socket", "none",
        {port("value", "Value", ValueType::Bool, false, true, false)},
        {outPort("value", "Value", ValueType::Bool)}));

    d.push_back(descriptor(
        "value.color", "Color", "value",
        "Color constant connectable to any Color parameter socket", "none",
        {port("value", "Color", ValueType::Color, false, true, "#000000")},
        {outPort("value", "Color", ValueType::Color)}));

    d.push_back(descriptor(
        "value.math", "Math Operation", "value",
        "Scalar math operation: add/sub/mul/div/min/max/pow/clamp", "none",
        {port("a", "A", ValueType::Float, false, true, 0.0),
         port("b", "B", ValueType::Float, false, true, 0.0),
         port("c", "C (clamp upper bound)", ValueType::Float, false, true, 0.0),
         port("op", "Operation", ValueType::Enum, false, true, "add",
              enumSchema({"add", "sub", "mul", "div", "min", "max", "pow", "clamp"}),
              json{{"widget", "select"}})},
        {outPort("value", "Result", ValueType::Float)}));

    d.push_back(descriptor(
        "value.compare", "Comparison", "value",
        "Compare scalars and output Bool", "none",
        {port("a", "A", ValueType::Float, false, true, 0.0),
         port("b", "B", ValueType::Float, false, true, 0.0),
         port("op", "Comparison", ValueType::Enum, false, true, "gt",
              enumSchema({"gt", "ge", "lt", "le", "eq", "ne"}),
              json{{"widget", "select"}})},
        {outPort("value", "Result", ValueType::Bool)}));

    d.push_back(descriptor(
        "value.switch", "Conditional Select", "value",
        "Output if_true when condition is true, otherwise if_false", "none",
        {port("condition", "Condition", ValueType::Bool, false, true, false),
         port("if_true", "If True", ValueType::Float, false, true, 1.0),
         port("if_false", "If False", ValueType::Float, false, true, 0.0)},
        {outPort("value", "Result", ValueType::Float)}));

    d.push_back(descriptor(
        "image.size", "Image Size", "image",
        "Read Frame width/height for dynamic parameter calculation in resize and other nodes", "none",
        {frameIn()},
        {outPort("width", "Width", ValueType::Int), outPort("height", "Height", ValueType::Int)}));

    d.push_back(descriptor(
        "image.gaussian_blur", "Gaussian Blur", "image.filter",
        "Gaussian blur (sigma radius)", "none",
        {frameIn(),
         port("sigma", "Sigma", ValueType::Float, false, true, 2.0,
              numSchema(0.0, 100.0), sliderUi(0.5))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.threshold", "Binary Threshold", "image.filter",
        "Binarize grayscale/luminance while preserving pixel format", "none",
        {frameIn(),
         port("threshold", "Threshold", ValueType::Float, false, true, 128.0,
              numSchema(0.0, 255.0), sliderUi(1.0)),
         port("max_value", "Max Value", ValueType::Float, false, true, 255.0,
              numSchema(1.0, 255.0)),
         port("mode", "Mode", ValueType::Enum, false, true, "binary",
              enumSchema({"binary", "binary_inv"}),
              json{{"widget", "select"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.clahe", "CLAHE Contrast Enhancement", "image.filter",
        "Contrast-limited adaptive histogram equalization (processed on luminance channel for color images)", "none",
        {frameIn(),
         port("clip_limit", "Clip Limit", ValueType::Float, false, true, 2.0,
              numSchema(0.1, 40.0), sliderUi(0.1)),
         port("tile_width", "Tile Grid Width", ValueType::Int, false, true, 8, intSchema(1, 64)),
         port("tile_height", "Tile Grid Height", ValueType::Int, false, true, 8, intSchema(1, 64))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.morphology", "Morphological Processing", "image.filter",
        "Erode/dilate/open/close", "none",
        {frameIn(),
         port("op", "Operation", ValueType::Enum, false, true, "open",
              enumSchema({"erode", "dilate", "open", "close"}), json{{"widget", "select"}}),
         port("kernel_size", "Kernel Size", ValueType::Int, false, true, 3, intSchema(1, 31)),
         port("iterations", "Iterations", ValueType::Int, false, true, 1, intSchema(1, 10))},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.lut", "LUT Mapping", "image.color",
        "Map pixel values per channel with a 256-entry LUT (values is 256 integers 0..255)", "none",
        {frameIn(),
         port("values", "LUT Array", ValueType::Json, false, true, json::array(), json::object(),
              json{{"widget", "textarea"}})},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.affine", "Affine Transform", "image.geometry",
        "Transform image by 2x3 affine matrix [a,b,tx,c,d,ty] and transform annotations/Mask", "transform",
        {frameIn(),
         port("matrix", "Affine Matrix [a,b,tx,c,d,ty]", ValueType::Json, false, true,
              json::array({1, 0, 0, 0, 1, 0}), json::object(),
              json{{"widget", "textarea"}}),
         port("width", "Target Width (0=original)", ValueType::Int, false, true, 0, intSchema(0, 16384)),
         port("height", "Target Height (0=original)", ValueType::Int, false, true, 0, intSchema(0, 16384)),
         port("interpolation", "Interpolation", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("border", "Border Mode", ValueType::Enum, false, true, "constant",
              enumSchema({"constant", "replicate", "reflect"}),
              json{{"widget", "select"}}),
         port("mask", "Input Mask (optional)", ValueType::Mask, false, false)},
        {outPort("frame", "Frame", ValueType::Frame), maskOut(), transformOut()}));

    // ---- source / sink ----------------------------------------------------
    d.push_back(descriptor(
        "source.test_pattern", "Synthetic Test Stream", "source",
        "Built-in dynamic test pattern stream", "none",
        {port("width", "Width", ValueType::Int, false, true, 640, intSchema(1, 8192)),
         port("height", "Height", ValueType::Int, false, true, 360, intSchema(1, 8192)),
         port("target_fps", "Target FPS", ValueType::Int, false, true, 15, intSchema(1, 120))},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("frames", "Multiple Frames", ValueType::Frame, true)}));

    d.push_back(descriptor(
        "source.video_or_rtsp", "RTSP / Video File Source", "source",
        "RTSP or local video file input", "none",
        {port("url", "RTSP / File Path", ValueType::String, false, true, ""),
         port("target_fps", "Sample FPS", ValueType::Int, false, true, 15, intSchema(1, 120))},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("frames", "Multiple Frames", ValueType::Frame, true)}));

    d.push_back(descriptor(
        "source.managed_stream", "Managed Video Stream", "source",
        "Subscribe to one or more video streams from MediaStreamHub", "none",
        {port("stream_id", "Stream ID", ValueType::String, false, true, ""),
         port("inputs", "Multi-stream Bindings [{name,stream_id}]", ValueType::Json, false, true,
              json::array(), json::object(), json{{"widget", "textarea"}})},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("frames", "Multiple Frames", ValueType::Frame, true)}));

    d.push_back(descriptor(
        "sink.whip_preview", "Live Preview Output", "sink",
        "Live video and annotation preview output", "none",
        {port("frame", "Frame", ValueType::Frame, true, false),
         port("portal_url", "Portal URL (optional)", ValueType::String, false, true, "")},
        {outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "sink.event", "Event Output", "sink",
        "Event Dispatch Sink", "none",
        {port("frame", "Frame", ValueType::Frame, true, false)},
        {outPort("frame", "Frame", ValueType::Frame)}));

    // ---- vision cascade primitives ----------------------------------------
    d.push_back(descriptor(
        "vision.extract_detections", "Extract Detections", "vision.cascade",
        "Extract typed Detections from frame annotations with optional score/label filtering", "none",
        {frameIn(),
         port("min_score", "Min Score", ValueType::Float, false, true, 0.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("filter_labels", "Filter Labels (comma-separated)", ValueType::String, false, true, "")},
        {outPort("detections", "Detections", ValueType::Detections),
         outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "vision.filter_detections", "Filter Detections", "vision.cascade",
        "Filter Detections by confidence, class labels, and top-K limit", "none",
        {frameIn(),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("min_score", "Min Score", ValueType::Float, false, true, 0.25,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("filter_labels", "Filter Labels (comma-separated)", ValueType::String, false, true, ""),
         port("max_detections", "Max Detections", ValueType::Int, false, true, 100,
              intSchema(1, 1000))},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("detections", "Detections", ValueType::Detections)}));

    d.push_back(descriptor(
        "vision.crop_by_detections", "Crop By Detections", "vision.cascade",
        "Crop detection ROIs into a FrameBatch preserving inverse coordinate transforms", "transform",
        {frameIn(),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("padding", "Padding Ratio", ValueType::Float, false, true, 0.1,
              numSchema(0.0, 2.0), sliderUi(0.05)),
         port("filter_labels", "Filter Labels (comma-separated)", ValueType::String, false, true, ""),
         port("min_score", "Min Score", ValueType::Float, false, true, 0.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("max_crops", "Max Crops", ValueType::Int, false, true, 32,
              intSchema(1, 256)),
         port("min_size", "Min Crop Size (px)", ValueType::Int, false, true, 4,
              intSchema(1, 4096))},
        {outPort("crops", "Crops", ValueType::FrameBatch),
         outPort("detections", "Detections", ValueType::Detections),
         outPort("frame", "Frame", ValueType::Frame)}));

    d.push_back(descriptor(
        "vision.merge_attributes", "Merge Batch Attributes", "vision.cascade",
        "Merge secondary inference outputs from a FrameBatch back into parent detections", "none",
        {frameIn(),
         port("batch", "Processed Crops", ValueType::FrameBatch, true, false),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("attribute_key", "Attribute Key", ValueType::String, false, true, "sub_attributes"),
         port("merge_sub_detections", "Merge Sub-Detections", ValueType::Bool, false, true, true),
         port("replace_label", "Replace Parent Label", ValueType::Bool, false, true, false)},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("detections", "Detections", ValueType::Detections)}));

    d.push_back(descriptor(
        "flow.async_trigger", "Async Slow-Path Trigger", "logic",
        "Non-blocking async trigger for slow models (SAM/VLM/3D); fast path never blocks and reuses latest cached result",
        "none",
        {frameIn(),
         port("detections", "Detections (optional)", ValueType::Detections, false, false),
         port("trigger_condition", "Trigger Condition", ValueType::String, false, true, "interval"),
         port("min_interval_ms", "Min Interval (ms)", ValueType::Int, false, true, 1000, 0, 3600000),
         port("ttl_ms", "Result TTL (ms)", ValueType::Int, false, true, 5000, 0, 3600000),
         port("simulate_delay_ms", "Async Delay (ms)", ValueType::Int, false, true, 0, 0, 60000),
         port("target_op", "Target Builtin Op", ValueType::String, false, true, "")},
        {outPort("frame", "Frame", ValueType::Frame),
         outPort("detections", "Async Detections", ValueType::Detections),
         outPort("status", "Trigger Status", ValueType::String)}));

    return d;
}

// ---------------------------------------------------------------------------
// Built-in node implementations
// ---------------------------------------------------------------------------

bool unpackFrame(const std::unordered_map<std::string, Value>& in,
                 const char* name,
                 Frame& frame,
                 cv::Mat& mat,
                 FrameDAGPixelFormat& fmt,
                 std::string& err)
{
    if (!getFrame(in, name, frame)) {
        err = std::string("missing or invalid Frame input '") + name + "'";
        return false;
    }
    fmt = frame.image->format();
    if (!packedFormat(fmt)) {
        err = std::string("unsupported pixel format for image node (") + pixelFormatName(fmt) +
              "); insert image.convert first";
        return false;
    }
    mat = frameMat(frame);
    if (mat.empty() || mat.depth() != CV_8U) {
        err = "failed to obtain 8-bit image view";
        return false;
    }
    return true;
}

int cvInterpolation(const std::string& name)
{
    if (name == "nearest") return cv::INTER_NEAREST;
    if (name == "area") return cv::INTER_AREA;
    if (name == "cubic") return cv::INTER_CUBIC;
    if (name == "lanczos") return cv::INTER_LANCZOS4;
    return cv::INTER_LINEAR;
}

std::array<double, 3> grayscaleWeights(const std::string& weights)
{
    if (weights == "rec709") return {0.2126, 0.7152, 0.0722};
    if (weights == "average") return {1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0};
    return {0.299, 0.587, 0.114}; // Rec.601, matches OpenCV COLOR_BGR2GRAY
}

void grayChannelOrder(FrameDAGPixelFormat fmt, int& rIdx, int& gIdx, int& bIdx)
{
    if (fmt == FRAMEDAG_PIX_RGB8) {
        rIdx = 0; gIdx = 1; bIdx = 2;
    } else {
        bIdx = 0; gIdx = 1; rIdx = 2; // BGR8
    }
}

cv::Mat toGrayMat(const cv::Mat& src, FrameDAGPixelFormat fmt, const std::string& weights)
{
    cv::Mat gray;
    if (src.channels() == 1) return src.clone();
    const auto w = grayscaleWeights(weights);
    int rIdx = 0, gIdx = 1, bIdx = 2;
    grayChannelOrder(fmt, rIdx, gIdx, bIdx);
    gray.create(src.rows, src.cols, CV_8UC1);
    for (int y = 0; y < src.rows; ++y) {
        const uint8_t* s = src.ptr<uint8_t>(y);
        uint8_t* d = gray.ptr<uint8_t>(y);
        for (int x = 0; x < src.cols; ++x) {
            const uint8_t* p = s + x * 3;
            const double v = w[0] * p[rIdx] + w[1] * p[gIdx] + w[2] * p[bIdx];
            d[x] = static_cast<uint8_t>(std::clamp(std::lround(v), 0L, 255L));
        }
    }
    return gray;
}

std::array<uint8_t, 3> colorPixelForFormat(const Color& c, FrameDAGPixelFormat fmt)
{
    if (fmt == FRAMEDAG_PIX_BGR8) return {c.b, c.g, c.r};
    if (fmt == FRAMEDAG_PIX_RGB8) return {c.r, c.g, c.b};
    const uint8_t y = static_cast<uint8_t>(std::clamp(
        std::lround(0.299 * c.r + 0.587 * c.g + 0.114 * c.b), 0L, 255L));
    return {y, y, y};
}

uint8_t blendLinear8(uint8_t a, uint8_t b, double alpha)
{
    if (alpha <= 0.0) return a;
    if (alpha >= 1.0) return b;
    const double la = srgbToLinear(static_cast<double>(a) / 255.0);
    const double lb = srgbToLinear(static_cast<double>(b) / 255.0);
    return encodeLinear(la * (1.0 - alpha) + lb * alpha);
}

bool execExposure(const std::unordered_map<std::string, Value>& in,
                  std::unordered_map<std::string, Value>& out,
                  std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    double ev = 0.0;
    if (!getDouble(in, "ev", ev)) {
        err = "invalid Float input 'ev'";
        return false;
    }
    if (std::abs(ev) < 1e-9) {
        out["frame"] = f;
        return true;
    }
    std::array<uint8_t, 256> lut{};
    const double gain = std::pow(2.0, std::clamp(ev, -16.0, 16.0));
    for (int i = 0; i < 256; ++i) {
        lut[static_cast<size_t>(i)] =
            encodeLinear(srgbToLinear(static_cast<double>(i) / 255.0) * gain);
    }
    cv::Mat dst = src.clone();
    const size_t total = dst.total() * static_cast<size_t>(dst.channels());
    uint8_t* p = dst.ptr<uint8_t>(0);
    for (size_t i = 0; i < total; ++i) {
        p[i] = lut[p[i]];
    }
    Frame result = makeFrameFromMat(f, dst, fmt, false, Transform2D{}, f.space);
    if (!result.image || result.image->empty()) {
        err = "exposure output allocation failed";
        return false;
    }
    out["frame"] = std::move(result);
    return true;
}

bool execGrayscale(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    std::string weights = "rec601";
    if (!getString(in, "weights", weights)) {
        err = "invalid Enum input 'weights'";
        return false;
    }
    if (src.channels() == 1) {
        out["frame"] = f;
        return true;
    }
    cv::Mat gray = toGrayMat(src, fmt, weights);
    Frame result = makeFrameFromMat(f, gray, FRAMEDAG_PIX_GRAY8, false, Transform2D{}, f.space);
    if (!result.image || result.image->empty()) {
        err = "grayscale output allocation failed";
        return false;
    }
    out["frame"] = std::move(result);
    return true;
}

bool execChannelExtract(const std::unordered_map<std::string, Value>& in,
                        std::unordered_map<std::string, Value>& out,
                        std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    std::string channel = "R";
    if (!getString(in, "channel", channel)) {
        err = "invalid Enum input 'channel'";
        return false;
    }
    if (src.channels() == 1) {
        if (channel != "GRAY" && channel != "Y") {
            err = "cannot extract color channel '" + channel + "' from GRAY8 frame";
            return false;
        }
        out["frame"] = f;
        return true;
    }
    if (channel == "GRAY" || channel == "Y") {
        cv::Mat gray = toGrayMat(src, fmt, "rec601");
        Frame result = makeFrameFromMat(f, gray, FRAMEDAG_PIX_GRAY8, false, Transform2D{}, f.space);
        out["frame"] = std::move(result);
        return true;
    }
    if (channel == "A") {
        err = "input pixel format has no alpha channel";
        return false;
    }
    int rIdx = 0, gIdx = 1, bIdx = 2;
    grayChannelOrder(fmt, rIdx, gIdx, bIdx);
    int idx = -1;
    if (channel == "R") idx = rIdx;
    else if (channel == "G") idx = gIdx;
    else if (channel == "B") idx = bIdx;
    else {
        err = "unknown channel '" + channel + "'";
        return false;
    }
    cv::Mat dst(src.rows, src.cols, CV_8UC1);
    for (int y = 0; y < src.rows; ++y) {
        const uint8_t* s = src.ptr<uint8_t>(y);
        uint8_t* d = dst.ptr<uint8_t>(y);
        for (int x = 0; x < src.cols; ++x) d[x] = s[x * 3 + idx];
    }
    Frame result = makeFrameFromMat(f, dst, FRAMEDAG_PIX_GRAY8, false, Transform2D{}, f.space);
    out["frame"] = std::move(result);
    return true;
}

bool execConvert(const std::unordered_map<std::string, Value>& in,
                 std::unordered_map<std::string, Value>& out,
                 std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    std::string target = "bgr8";
    if (!getString(in, "format", target)) {
        err = "invalid Enum input 'format'";
        return false;
    }
    FrameDAGPixelFormat targetFmt = FRAMEDAG_PIX_BGR8;
    if (target == "rgb8") targetFmt = FRAMEDAG_PIX_RGB8;
    else if (target == "gray8") targetFmt = FRAMEDAG_PIX_GRAY8;
    else if (target != "bgr8") {
        err = "unsupported target format '" + target + "'";
        return false;
    }
    if (targetFmt == fmt) {
        out["frame"] = f;
        return true;
    }
    cv::Mat dst;
    if (targetFmt == FRAMEDAG_PIX_GRAY8) {
        dst = toGrayMat(src, fmt, "rec601");
    } else if (fmt == FRAMEDAG_PIX_GRAY8) {
        cv::cvtColor(src, dst, cv::COLOR_GRAY2BGR);
        if (targetFmt == FRAMEDAG_PIX_RGB8) cv::cvtColor(dst, dst, cv::COLOR_BGR2RGB);
    } else if (fmt == FRAMEDAG_PIX_BGR8 && targetFmt == FRAMEDAG_PIX_RGB8) {
        cv::cvtColor(src, dst, cv::COLOR_BGR2RGB);
    } else if (fmt == FRAMEDAG_PIX_RGB8 && targetFmt == FRAMEDAG_PIX_BGR8) {
        cv::cvtColor(src, dst, cv::COLOR_RGB2BGR);
    } else {
        err = "unsupported pixel format conversion";
        return false;
    }
    Frame result = makeFrameFromMat(f, dst, targetFmt, false, Transform2D{}, f.space);
    out["frame"] = std::move(result);
    return true;
}

bool execResize(const std::unordered_map<std::string, Value>& in,
                std::unordered_map<std::string, Value>& out,
                std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    int64_t width = 0, height = 0;
    if (!getInt(in, "width", width) || !getInt(in, "height", height)) {
        err = "resize requires integer width and height";
        return false;
    }
    if (width < 1 || width > 16384 || height < 1 || height > 16384) {
        err = "resize dimensions out of range (1..16384)";
        return false;
    }
    const int W = static_cast<int>(width), H = static_cast<int>(height);
    std::string mode = "stretch", interpolation = "linear";
    if (!getString(in, "mode", mode) || !getString(in, "interpolation", interpolation)) {
        err = "invalid resize mode/interpolation";
        return false;
    }
    const int interp = cvInterpolation(interpolation);
    Color pad;
    if (in.contains("pad_color") && !getColor(in, "pad_color", pad)) {
        err = "invalid pad_color";
        return false;
    }
    cv::Mat dst;
    Transform2D t;
    if (mode == "stretch" || mode.empty()) {
        cv::resize(src, dst, cv::Size(W, H), 0.0, 0.0, interp);
        t.a = static_cast<double>(W) / static_cast<double>(src.cols);
        t.d = static_cast<double>(H) / static_cast<double>(src.rows);
    } else if (mode == "fit") {
        const double scale = std::min(static_cast<double>(W) / src.cols,
                                      static_cast<double>(H) / src.rows);
        const int rw = std::max(1, static_cast<int>(std::lround(src.cols * scale)));
        const int rh = std::max(1, static_cast<int>(std::lround(src.rows * scale)));
        cv::Mat resized;
        cv::resize(src, resized, cv::Size(rw, rh), 0.0, 0.0, interp);
        std::array<uint8_t, 3> px = colorPixelForFormat(pad, fmt);
        cv::Scalar bg;
        if (src.channels() == 1) bg = cv::Scalar(px[0]);
        else bg = cv::Scalar(px[0], px[1], px[2]);
        dst = cv::Mat(H, W, src.type(), bg);
        const int ox = (W - rw) / 2;
        const int oy = (H - rh) / 2;
        resized.copyTo(dst(cv::Rect(ox, oy, rw, rh)));
        t.a = static_cast<double>(rw) / src.cols;
        t.d = static_cast<double>(rh) / src.rows;
        t.tx = ox;
        t.ty = oy;
    } else if (mode == "fill") {
        const double scale = std::max(static_cast<double>(W) / src.cols,
                                      static_cast<double>(H) / src.rows);
        const int rw = std::max(W, static_cast<int>(std::lround(src.cols * scale)));
        const int rh = std::max(H, static_cast<int>(std::lround(src.rows * scale)));
        cv::Mat resized;
        cv::resize(src, resized, cv::Size(rw, rh), 0.0, 0.0, interp);
        const int cx = (rw - W) / 2;
        const int cy = (rh - H) / 2;
        dst = resized(cv::Rect(cx, cy, W, H)).clone();
        t.a = static_cast<double>(rw) / src.cols;
        t.d = static_cast<double>(rh) / src.rows;
        t.tx = -cx;
        t.ty = -cy;
    } else {
        err = "unknown resize mode '" + mode + "'";
        return false;
    }
    SpacePtr newSpace = makeSpace(W, H);
    Frame result = makeFrameFromMat(f, dst, fmt, true, t, newSpace);
    if (!result.image || result.image->empty()) {
        err = "resize output allocation failed";
        return false;
    }
    out["frame"] = std::move(result);
    out["transform"] = t;
    Mask maskIn;
    if (in.contains("mask") && getMask(in, "mask", maskIn)) {
        if (!sameSpace(maskIn.space, f.space)) {
            err = "resize input mask space does not match frame";
            return false;
        }
        Mask maskOut;
        if (!transformMask(maskIn, t, W, H, newSpace, maskOut, err)) return false;
        out["mask"] = std::move(maskOut);
    }
    return true;
}

bool execRotate(const std::unordered_map<std::string, Value>& in,
                std::unordered_map<std::string, Value>& out,
                std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    double angle = 0.0;
    bool expand = false;
    std::string border = "constant", interpolation = "linear";
    if (!getDouble(in, "angle", angle) || !getBool(in, "expand", expand) ||
        !getString(in, "border", border) || !getString(in, "interpolation", interpolation)) {
        err = "rotate requires numeric angle and enum interpolation";
        return false;
    }
    const double centerX = (src.cols - 1) * 0.5;
    const double centerY = (src.rows - 1) * 0.5;
    cv::Mat m = cv::getRotationMatrix2D(cv::Point2f(static_cast<float>(centerX),
                                                    static_cast<float>(centerY)),
                                        angle, 1.0);
    int outW = src.cols;
    int outH = src.rows;
    if (expand) {
        const Transform2D t0 = transformFromCv(m);
        const std::array<std::pair<double, double>, 4> corners = {{
            applyTransform(t0, 0, 0),
            applyTransform(t0, src.cols, 0),
            applyTransform(t0, src.cols, src.rows),
            applyTransform(t0, 0, src.rows),
        }};
        double minX = corners[0].first, maxX = corners[0].first;
        double minY = corners[0].second, maxY = corners[0].second;
        for (const auto& c : corners) {
            minX = std::min(minX, c.first);
            maxX = std::max(maxX, c.first);
            minY = std::min(minY, c.second);
            maxY = std::max(maxY, c.second);
        }
        outW = std::max(1, static_cast<int>(std::ceil(maxX - minX - 1e-9)));
        outH = std::max(1, static_cast<int>(std::ceil(maxY - minY - 1e-9)));
        // Move the minimum rotated corner to the new canvas origin.
        m.at<double>(0, 2) -= minX;
        m.at<double>(1, 2) -= minY;
    }
    int borderMode = cv::BORDER_CONSTANT;
    if (border == "replicate") borderMode = cv::BORDER_REPLICATE;
    else if (border == "reflect") borderMode = cv::BORDER_REFLECT;
    cv::Mat dst;
    cv::warpAffine(src, dst, m, cv::Size(outW, outH), cvInterpolation(interpolation),
                   borderMode, cv::Scalar(0, 0, 0));
    const Transform2D t = transformFromCv(m);
    SpacePtr newSpace = makeSpace(outW, outH);
    Frame result = makeFrameFromMat(f, dst, fmt, true, t, newSpace);
    out["frame"] = std::move(result);
    out["transform"] = t;
    Mask maskIn;
    if (in.contains("mask") && getMask(in, "mask", maskIn)) {
        if (!sameSpace(maskIn.space, f.space)) {
            err = "rotate input mask space does not match frame";
            return false;
        }
        Mask maskOut;
        if (!transformMask(maskIn, t, outW, outH, newSpace, maskOut, err)) return false;
        out["mask"] = std::move(maskOut);
    }
    return true;
}

bool execCrop(const std::unordered_map<std::string, Value>& in,
              std::unordered_map<std::string, Value>& out,
              std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    int64_t x = 0, y = 0, w = 0, h = 0;
    if (!getInt(in, "x", x) || !getInt(in, "y", y) || !getInt(in, "width", w) ||
        !getInt(in, "height", h)) {
        err = "crop requires integer x,y,width,height";
        return false;
    }
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > src.cols || y + h > src.rows) {
        err = "crop rectangle out of image bounds";
        return false;
    }
    cv::Mat dst = src(cv::Rect(static_cast<int>(x), static_cast<int>(y),
                               static_cast<int>(w), static_cast<int>(h))).clone();
    Transform2D t;
    t.tx = -static_cast<double>(x);
    t.ty = -static_cast<double>(y);
    SpacePtr newSpace = makeSpace(static_cast<int>(w), static_cast<int>(h));
    Frame result = makeFrameFromMat(f, dst, fmt, true, t, newSpace);
    out["frame"] = std::move(result);
    out["transform"] = t;
    Mask maskIn;
    if (in.contains("mask") && getMask(in, "mask", maskIn)) {
        if (!sameSpace(maskIn.space, f.space)) {
            err = "crop input mask space does not match frame";
            return false;
        }
        Mask maskOut;
        if (!transformMask(maskIn, t, static_cast<int>(w), static_cast<int>(h), newSpace, maskOut, err)) {
            return false;
        }
        out["mask"] = std::move(maskOut);
    }
    return true;
}

bool execFlip(const std::unordered_map<std::string, Value>& in,
              std::unordered_map<std::string, Value>& out,
              std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    std::string axis = "horizontal";
    if (!getString(in, "axis", axis)) {
        err = "invalid Enum input 'axis'";
        return false;
    }
    if (axis != "horizontal" && axis != "vertical" && axis != "both") {
        err = "unknown flip axis '" + axis + "'";
        return false;
    }
    cv::Mat dst;
    const int flipCode = axis == "horizontal" ? 1 : (axis == "vertical" ? 0 : -1);
    cv::flip(src, dst, flipCode);
    Transform2D t;
    if (axis == "horizontal" || axis == "both") {
        t.a = -1.0;
        t.tx = src.cols - 1.0;
    }
    if (axis == "vertical" || axis == "both") {
        t.d = -1.0;
        t.ty = src.rows - 1.0;
    }
    SpacePtr newSpace = makeSpace(src.cols, src.rows);
    Frame result = makeFrameFromMat(f, dst, fmt, true, t, newSpace);
    out["frame"] = std::move(result);
    out["transform"] = t;
    Mask maskIn;
    if (in.contains("mask") && getMask(in, "mask", maskIn)) {
        if (!sameSpace(maskIn.space, f.space)) {
            err = "flip input mask space does not match frame";
            return false;
        }
        Mask maskOut;
        if (!transformMask(maskIn, t, src.cols, src.rows, newSpace, maskOut, err)) return false;
        out["mask"] = std::move(maskOut);
    }
    return true;
}

bool execMaskRect(const std::unordered_map<std::string, Value>& in,
                  std::unordered_map<std::string, Value>& out,
                  std::string& err)
{
    Frame ref;
    if (!getFrame(in, "reference", ref)) {
        err = "mask.rect requires Frame input 'reference'";
        return false;
    }
    int64_t x = 0, y = 0, w = 0, h = 0;
    if (!getInt(in, "x", x) || !getInt(in, "y", y) || !getInt(in, "width", w) ||
        !getInt(in, "height", h)) {
        err = "mask.rect requires integer x,y,width,height";
        return false;
    }
    if (w <= 0 || h <= 0) {
        err = "mask.rect width/height must be positive";
        return false;
    }
    const int W = ref.image->width(), H = ref.image->height();
    const int64_t x1 = std::max<int64_t>(0, x);
    const int64_t y1 = std::max<int64_t>(0, y);
    const int64_t x2 = std::min<int64_t>(W, x + w);
    const int64_t y2 = std::min<int64_t>(H, y + h);
    if (x2 <= x1 || y2 <= y1) {
        err = "mask.rect rectangle is outside reference image";
        return false;
    }
    cv::Mat mask = cv::Mat::zeros(H, W, CV_8UC1);
    cv::rectangle(mask, cv::Point(static_cast<int>(x1), static_cast<int>(y1)),
                  cv::Point(static_cast<int>(x2 - 1), static_cast<int>(y2 - 1)),
                  cv::Scalar(255), cv::FILLED);
    out["mask"] = makeMaskFromMat(mask, ref.space);
    return true;
}

bool execMaskEllipse(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err)
{
    Frame ref;
    if (!getFrame(in, "reference", ref)) {
        err = "mask.ellipse requires Frame input 'reference'";
        return false;
    }
    double cx = 0, cy = 0, rx = 0, ry = 0;
    if (!getDouble(in, "cx", cx) || !getDouble(in, "cy", cy) ||
        !getDouble(in, "rx", rx) || !getDouble(in, "ry", ry)) {
        err = "mask.ellipse requires numeric cx,cy,rx,ry";
        return false;
    }
    if (rx <= 0 || ry <= 0) {
        err = "mask.ellipse radii must be positive";
        return false;
    }
    cv::Mat mask = cv::Mat::zeros(ref.image->height(), ref.image->width(), CV_8UC1);
    cv::ellipse(mask,
                cv::Point(static_cast<int>(std::lround(cx)), static_cast<int>(std::lround(cy))),
                cv::Size(static_cast<int>(std::lround(rx)), static_cast<int>(std::lround(ry))),
                0.0, 0.0, 360.0, cv::Scalar(255), cv::FILLED);
    out["mask"] = makeMaskFromMat(mask, ref.space);
    return true;
}

bool execMaskPolygon(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err)
{
    Frame ref;
    if (!getFrame(in, "reference", ref)) {
        err = "mask.polygon requires Frame input 'reference'";
        return false;
    }
    std::string pointsJson;
    if (!getString(in, "points", pointsJson)) {
        err = "mask.polygon requires string input 'points'";
        return false;
    }
    auto parsed = json::parse(pointsJson, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array() || parsed.size() < 3) {
        err = "mask.polygon points must be a JSON array with at least 3 [x,y] points";
        return false;
    }
    std::vector<cv::Point> pts;
    pts.reserve(parsed.size());
    for (const auto& p : parsed) {
        if (!p.is_array() || p.size() < 2 || !p[0].is_number() || !p[1].is_number()) {
            err = "mask.polygon point must be [x,y]";
            return false;
        }
        pts.emplace_back(static_cast<int>(std::lround(p[0].get<double>())),
                         static_cast<int>(std::lround(p[1].get<double>())));
    }
    cv::Mat mask = cv::Mat::zeros(ref.image->height(), ref.image->width(), CV_8UC1);
    cv::fillPoly(mask, std::vector<std::vector<cv::Point>>{pts}, cv::Scalar(255));
    out["mask"] = makeMaskFromMat(mask, ref.space);
    return true;
}

bool execMaskThreshold(const std::unordered_map<std::string, Value>& in,
                       std::unordered_map<std::string, Value>& out,
                       std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    double threshold = 128.0;
    bool invert = false;
    if (!getDouble(in, "threshold", threshold) || !getBool(in, "invert", invert)) {
        err = "mask.threshold requires numeric threshold and bool invert";
        return false;
    }
    cv::Mat gray = toGrayMat(src, fmt, "rec601");
    cv::Mat mask;
    cv::threshold(gray, mask, std::clamp(threshold, 0.0, 255.0), 255.0,
                  invert ? cv::THRESH_BINARY_INV : cv::THRESH_BINARY);
    out["mask"] = makeMaskFromMat(mask, f.space);
    return true;
}

bool execMaskInvert(const std::unordered_map<std::string, Value>& in,
                    std::unordered_map<std::string, Value>& out,
                    std::string& err)
{
    Mask m;
    if (!getMask(in, "mask", m)) {
        err = "mask.invert requires Mask input 'mask'";
        return false;
    }
    cv::Mat dst;
    cv::bitwise_not(maskMat(m), dst);
    out["mask"] = makeMaskFromMat(dst, m.space);
    return true;
}

bool execMaskCombine(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err)
{
    Mask a, b;
    if (!getMask(in, "mask_a", a) || !getMask(in, "mask_b", b)) {
        err = "mask.combine requires Mask inputs mask_a and mask_b";
        return false;
    }
    if (!sameSpace(a.space, b.space)) {
        err = "mask.combine inputs must belong to the same image space";
        return false;
    }
    std::string mode = "and";
    if (!getString(in, "mode", mode)) {
        err = "invalid Enum input 'mode'";
        return false;
    }
    cv::Mat dst;
    if (mode == "and") cv::bitwise_and(maskMat(a), maskMat(b), dst);
    else if (mode == "or") cv::bitwise_or(maskMat(a), maskMat(b), dst);
    else if (mode == "xor") cv::bitwise_xor(maskMat(a), maskMat(b), dst);
    else if (mode == "difference") cv::subtract(maskMat(a), maskMat(b), dst);
    else {
        err = "unknown mask.combine mode '" + mode + "'";
        return false;
    }
    out["mask"] = makeMaskFromMat(dst, a.space);
    return true;
}

bool execMaskFeather(const std::unordered_map<std::string, Value>& in,
                     std::unordered_map<std::string, Value>& out,
                     std::string& err)
{
    Mask m;
    if (!getMask(in, "mask", m)) {
        err = "mask.feather requires Mask input 'mask'";
        return false;
    }
    double radius = 3.0;
    if (!getDouble(in, "radius", radius)) {
        err = "invalid Float input 'radius'";
        return false;
    }
    if (radius <= 0.0) {
        out["mask"] = m;
        return true;
    }
    const int k = std::clamp(static_cast<int>(std::lround(radius * 6.0)) | 1, 1, 199);
    cv::Mat dst;
    cv::GaussianBlur(maskMat(m), dst, cv::Size(k, k), radius);
    out["mask"] = makeMaskFromMat(dst, m.space);
    return true;
}

bool blendFramesWithMask(const Frame& a,
                         const Frame& b,
                         const Mask& mask,
                         double opacity,
                         bool invert,
                         Frame& out,
                         std::string& err)
{
    if (!sameSpace(a.space, b.space) || !sameSpace(a.space, mask.space)) {
        err = "frame and mask spaces do not match";
        return false;
    }
    if (a.image->format() != b.image->format()) {
        err = "compositing frames require identical pixel formats";
        return false;
    }
    cv::Mat ma = frameMat(a), mb = frameMat(b), mm = maskMat(mask);
    if (ma.empty() || mb.empty() || mm.empty() || ma.size() != mb.size() ||
        ma.size() != mm.size()) {
        err = "frame and mask dimensions do not match";
        return false;
    }
    cv::Mat dst = ma.clone();
    const double op = std::clamp(opacity, 0.0, 1.0);
    const int ch = ma.channels();
    for (int y = 0; y < ma.rows; ++y) {
        const uint8_t* pa = ma.ptr<uint8_t>(y);
        const uint8_t* pb = mb.ptr<uint8_t>(y);
        const uint8_t* pm = mm.ptr<uint8_t>(y);
        uint8_t* pd = dst.ptr<uint8_t>(y);
        for (int x = 0; x < ma.cols; ++x) {
            const double mval = invert ? (255.0 - pm[x]) : pm[x];
            const double alpha = (mval / 255.0) * op;
            if (alpha <= 0.0) {
                for (int c = 0; c < ch; ++c) pd[x * ch + c] = pa[x * ch + c];
            } else if (alpha >= 1.0) {
                for (int c = 0; c < ch; ++c) pd[x * ch + c] = pb[x * ch + c];
            } else {
                for (int c = 0; c < ch; ++c) {
                    pd[x * ch + c] = blendLinear8(pb[x * ch + c], pa[x * ch + c], alpha);
                }
            }
        }
    }
    out = makeFrameSharing(a, std::make_shared<framedag_core::ImageBuffer>(
                                  framedag_core::ImageBuffer::fromCvMatCopy(dst, a.image->format())),
                           a.annotations, a.space);
    return out.image && !out.image->empty();
}

bool execMaskApply(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err)
{
    Frame f;
    Mask m;
    if (!getFrame(in, "frame", f) || !getMask(in, "mask", m)) {
        err = "mask.apply requires Frame 'frame' and Mask 'mask'";
        return false;
    }
    if (!sameSpace(f.space, m.space)) {
        err = "mask.apply mask space does not match frame";
        return false;
    }
    Color fill;
    if (!getColor(in, "fill", fill)) {
        err = "invalid Color input 'fill'";
        return false;
    }
    double opacity = 1.0;
    bool invert = false;
    if (!getDouble(in, "opacity", opacity) || !getBool(in, "invert", invert)) {
        err = "mask.apply requires numeric opacity and bool invert";
        return false;
    }
    cv::Mat src = frameMat(f), mm = maskMat(m);
    if (src.empty() || mm.empty() || src.size() != mm.size()) {
        err = "frame and mask dimensions do not match";
        return false;
    }
    if (!packedFormat(f.image->format())) {
        err = "mask.apply requires BGR8/RGB8/GRAY8 frame";
        return false;
    }
    const auto fillPx = colorPixelForFormat(fill, f.image->format());
    const int ch = src.channels();
    cv::Mat dst = src.clone();
    const double op = std::clamp(opacity, 0.0, 1.0);
    for (int y = 0; y < src.rows; ++y) {
        const uint8_t* ps = src.ptr<uint8_t>(y);
        const uint8_t* pm = mm.ptr<uint8_t>(y);
        uint8_t* pd = dst.ptr<uint8_t>(y);
        for (int x = 0; x < src.cols; ++x) {
            const double mval = invert ? (255.0 - pm[x]) : pm[x];
            const double replacement = (1.0 - mval / 255.0) * op;
            for (int c = 0; c < ch; ++c) {
                const uint8_t fv = fillPx[static_cast<size_t>(c)];
                if (replacement <= 0.0) pd[x * ch + c] = ps[x * ch + c];
                else if (replacement >= 1.0) pd[x * ch + c] = fv;
                else pd[x * ch + c] = blendLinear8(ps[x * ch + c], fv, replacement);
            }
        }
    }
    Frame result = makeFrameSharing(f, std::make_shared<framedag_core::ImageBuffer>(
                                           framedag_core::ImageBuffer::fromCvMatCopy(
                                               dst, f.image->format())),
                                    f.annotations, f.space);
    if (!result.image || result.image->empty()) {
        err = "mask.apply output allocation failed";
        return false;
    }
    out["frame"] = std::move(result);
    return true;
}

bool execMaskComposite(const std::unordered_map<std::string, Value>& in,
                       std::unordered_map<std::string, Value>& out,
                       std::string& err)
{
    Frame fg, bg;
    Mask m;
    if (!getFrame(in, "fg", fg) || !getFrame(in, "bg", bg) || !getMask(in, "mask", m)) {
        err = "mask.composite requires fg, bg Frames and mask";
        return false;
    }
    double opacity = 1.0;
    bool invert = false;
    if (!getDouble(in, "opacity", opacity) || !getBool(in, "invert", invert)) {
        err = "mask.composite requires numeric opacity and bool invert";
        return false;
    }
    Frame result;
    if (!blendFramesWithMask(fg, bg, m, opacity, invert, result, err)) return false;
    out["frame"] = std::move(result);
    return true;
}

bool execGaussianBlur(const std::unordered_map<std::string, Value>& in,
                      std::unordered_map<std::string, Value>& out,
                      std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    double sigma = 2.0;
    if (!getDouble(in, "sigma", sigma)) {
        err = "invalid Float input 'sigma'";
        return false;
    }
    if (sigma <= 0.0) {
        out["frame"] = f;
        return true;
    }
    const int k = std::clamp(static_cast<int>(std::lround(sigma * 6.0)) | 1, 1, 199);
    cv::Mat dst;
    cv::GaussianBlur(src, dst, cv::Size(k, k), sigma);
    Frame result = makeFrameFromMat(f, dst, fmt, false, Transform2D{}, f.space);
    out["frame"] = std::move(result);
    return true;
}

bool execThreshold(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    double threshold = 128.0, maxValue = 255.0;
    std::string mode = "binary";
    if (!getDouble(in, "threshold", threshold) || !getDouble(in, "max_value", maxValue) ||
        !getString(in, "mode", mode)) {
        err = "image.threshold requires numeric threshold, max_value and enum mode";
        return false;
    }
    cv::Mat dst;
    const int type = mode == "binary_inv" ? cv::THRESH_BINARY_INV : cv::THRESH_BINARY;
    cv::threshold(src, dst, std::clamp(threshold, 0.0, 255.0),
                  std::clamp(maxValue, 1.0, 255.0), type);
    Frame result = makeFrameFromMat(f, dst, fmt, false, Transform2D{}, f.space);
    out["frame"] = std::move(result);
    return true;
}

bool execValueMath(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err)
{
    double a = 0, b = 0, c = 0;
    std::string op = "add";
    if (!getDouble(in, "a", a) || !getDouble(in, "b", b) || !getDouble(in, "c", c) ||
        !getString(in, "op", op)) {
        err = "value.math requires numeric a,b,c and enum op";
        return false;
    }
    double r = 0.0;
    if (op == "add") r = a + b;
    else if (op == "sub") r = a - b;
    else if (op == "mul") r = a * b;
    else if (op == "div") {
        if (std::abs(b) < 1e-15) {
            err = "division by zero in value.math";
            return false;
        }
        r = a / b;
    } else if (op == "min") r = std::min(a, b);
    else if (op == "max") r = std::max(a, b);
    else if (op == "pow") r = std::pow(a, b);
    else if (op == "clamp") r = std::min(std::max(a, std::min(b, c)), std::max(b, c));
    else {
        err = "unknown value.math op '" + op + "'";
        return false;
    }
    if (!isFinite(r)) {
        err = "value.math result is not finite";
        return false;
    }
    out["value"] = r;
    return true;
}

bool execClahe(const std::unordered_map<std::string, Value>& in,
               std::unordered_map<std::string, Value>& out,
               std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    double clip = 2.0;
    int64_t tw = 8, th = 8;
    if (!getDouble(in, "clip_limit", clip) || !getInt(in, "tile_width", tw) ||
        !getInt(in, "tile_height", th)) {
        err = "image.clahe requires numeric clip_limit and integer tile sizes";
        return false;
    }
    if (tw < 1 || th < 1 || tw > 64 || th > 64) {
        err = "image.clahe tile size out of range";
        return false;
    }
    cv::Ptr<cv::CLAHE> clahe =
        cv::createCLAHE(std::clamp(clip, 0.1, 40.0), cv::Size(static_cast<int>(tw), static_cast<int>(th)));
    cv::Mat dst;
    if (src.channels() == 1) {
        clahe->apply(src, dst);
    } else {
        cv::Mat ycc;
        const int toYcc = (fmt == FRAMEDAG_PIX_RGB8) ? cv::COLOR_RGB2YCrCb : cv::COLOR_BGR2YCrCb;
        const int fromYcc = (fmt == FRAMEDAG_PIX_RGB8) ? cv::COLOR_YCrCb2RGB : cv::COLOR_YCrCb2BGR;
        cv::cvtColor(src, ycc, toYcc);
        std::vector<cv::Mat> planes;
        cv::split(ycc, planes);
        clahe->apply(planes[0], planes[0]);
        cv::merge(planes, ycc);
        cv::cvtColor(ycc, dst, fromYcc);
    }
    Frame result = makeFrameFromMat(f, dst, fmt, false, Transform2D{}, f.space);
    out["frame"] = std::move(result);
    return true;
}

bool execMorphology(const std::unordered_map<std::string, Value>& in,
                    std::unordered_map<std::string, Value>& out,
                    std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    std::string op = "open";
    int64_t ksize = 3, iterations = 1;
    if (!getString(in, "op", op) || !getInt(in, "kernel_size", ksize) ||
        !getInt(in, "iterations", iterations)) {
        err = "image.morphology requires enum op, integer kernel_size and iterations";
        return false;
    }
    if (ksize < 1 || ksize > 31 || iterations < 1 || iterations > 10) {
        err = "image.morphology kernel_size/iterations out of range";
        return false;
    }
    const int k = static_cast<int>(ksize);
    cv::Mat kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(k, k));
    cv::Mat dst;
    const int it = static_cast<int>(iterations);
    if (op == "erode") cv::erode(src, dst, kernel, cv::Point(-1, -1), it);
    else if (op == "dilate") cv::dilate(src, dst, kernel, cv::Point(-1, -1), it);
    else if (op == "open") cv::morphologyEx(src, dst, cv::MORPH_OPEN, kernel, cv::Point(-1, -1), it);
    else if (op == "close") cv::morphologyEx(src, dst, cv::MORPH_CLOSE, kernel, cv::Point(-1, -1), it);
    else {
        err = "unknown image.morphology op '" + op + "'";
        return false;
    }
    Frame result = makeFrameFromMat(f, dst, fmt, false, Transform2D{}, f.space);
    out["frame"] = std::move(result);
    return true;
}

bool execLut(const std::unordered_map<std::string, Value>& in,
             std::unordered_map<std::string, Value>& out,
             std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    auto it = in.find("values");
    const json* jv = nullptr;
    if (it != in.end()) jv = std::get_if<json>(&it->second);
    if (!jv || !jv->is_array() || jv->empty()) {
        out["frame"] = f;
        return true;
    }
    if (jv->size() != 256) {
        err = "image.lut values must contain exactly 256 integers";
        return false;
    }
    cv::Mat lut(1, 256, CV_8UC1);
    for (size_t i = 0; i < 256; ++i) {
        if (!(*jv)[i].is_number()) {
            err = "image.lut values must be integers";
            return false;
        }
        lut.at<uint8_t>(0, static_cast<int>(i)) = static_cast<uint8_t>(
            std::clamp(std::lround((*jv)[i].get<double>()), 0L, 255L));
    }
    cv::Mat dst;
    cv::LUT(src, lut, dst);
    Frame result = makeFrameFromMat(f, dst, fmt, false, Transform2D{}, f.space);
    out["frame"] = std::move(result);
    return true;
}

bool execAffine(const std::unordered_map<std::string, Value>& in,
                std::unordered_map<std::string, Value>& out,
                std::string& err)
{
    Frame f;
    cv::Mat src;
    FrameDAGPixelFormat fmt;
    if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
    auto it = in.find("matrix");
    const json* jm = (it == in.end()) ? nullptr : std::get_if<json>(&it->second);
    if (!jm || !jm->is_array() || jm->size() != 6) {
        err = "image.affine matrix must be [a,b,tx,c,d,ty]";
        return false;
    }
    Transform2D t;
    double vals[6] = {};
    for (size_t i = 0; i < 6; ++i) {
        if (!(*jm)[i].is_number()) {
            err = "image.affine matrix values must be numbers";
            return false;
        }
        vals[i] = (*jm)[i].get<double>();
    }
    t.a = vals[0]; t.b = vals[1]; t.tx = vals[2];
    t.c = vals[3]; t.d = vals[4]; t.ty = vals[5];
    int64_t width = 0, height = 0;
    std::string interpolation = "linear", border = "constant";
    if (!getInt(in, "width", width) || !getInt(in, "height", height) ||
        !getString(in, "interpolation", interpolation) || !getString(in, "border", border)) {
        err = "image.affine invalid output size/interpolation/border";
        return false;
    }
    const int outW = width > 0 ? static_cast<int>(width) : src.cols;
    const int outH = height > 0 ? static_cast<int>(height) : src.rows;
    if (outW < 1 || outH < 1 || outW > 16384 || outH > 16384) {
        err = "image.affine output size out of range";
        return false;
    }
    int borderMode = cv::BORDER_CONSTANT;
    if (border == "replicate") borderMode = cv::BORDER_REPLICATE;
    else if (border == "reflect") borderMode = cv::BORDER_REFLECT;
    cv::Mat dst;
    cv::warpAffine(src, dst, transformToCv(t), cv::Size(outW, outH),
                   cvInterpolation(interpolation), borderMode, cv::Scalar(0, 0, 0));
    SpacePtr newSpace = makeSpace(outW, outH);
    Frame result = makeFrameFromMat(f, dst, fmt, true, t, newSpace);
    out["frame"] = std::move(result);
    out["transform"] = t;
    Mask maskIn;
    if (in.contains("mask") && getMask(in, "mask", maskIn)) {
        if (!sameSpace(maskIn.space, f.space)) {
            err = "image.affine input mask space does not match frame";
            return false;
        }
        Mask maskOut;
        if (!transformMask(maskIn, t, outW, outH, newSpace, maskOut, err)) return false;
        out["mask"] = std::move(maskOut);
    }
    return true;
}

bool executeBuiltin(const std::string& type,
                    const std::unordered_map<std::string, Value>& in,
                    std::unordered_map<std::string, Value>& out,
                    std::string& err)
{
    if (type == "image.exposure") return execExposure(in, out, err);
    if (type == "image.grayscale") return execGrayscale(in, out, err);
    if (type == "image.channel_extract") return execChannelExtract(in, out, err);
    if (type == "image.convert") return execConvert(in, out, err);
    if (type == "image.resize") return execResize(in, out, err);
    if (type == "image.rotate") return execRotate(in, out, err);
    if (type == "image.crop") return execCrop(in, out, err);
    if (type == "image.flip") return execFlip(in, out, err);
    if (type == "mask.rect") return execMaskRect(in, out, err);
    if (type == "mask.ellipse") return execMaskEllipse(in, out, err);
    if (type == "mask.polygon") return execMaskPolygon(in, out, err);
    if (type == "mask.threshold") return execMaskThreshold(in, out, err);
    if (type == "mask.invert") return execMaskInvert(in, out, err);
    if (type == "mask.combine") return execMaskCombine(in, out, err);
    if (type == "mask.feather") return execMaskFeather(in, out, err);
    if (type == "mask.apply") return execMaskApply(in, out, err);
    if (type == "mask.composite") return execMaskComposite(in, out, err);
    if (type == "image.gaussian_blur") return execGaussianBlur(in, out, err);
    if (type == "image.threshold") return execThreshold(in, out, err);
    if (type == "image.clahe") return execClahe(in, out, err);
    if (type == "image.morphology") return execMorphology(in, out, err);
    if (type == "image.lut") return execLut(in, out, err);
    if (type == "image.affine") return execAffine(in, out, err);
    if (type == "image.size") {
        Frame f;
        if (!getFrame(in, "frame", f)) {
            err = "image.size requires Frame input 'frame'";
            return false;
        }
        out["width"] = static_cast<int64_t>(f.image->width());
        out["height"] = static_cast<int64_t>(f.image->height());
        return true;
    }
    if (type == "value.number") {
        auto it = in.find("value");
        if (it == in.end() || !std::holds_alternative<double>(it->second)) {
            err = "value.number requires Float literal/input 'value'";
            return false;
        }
        out["value"] = std::get<double>(it->second);
        return true;
    }
    if (type == "value.int") {
        auto it = in.find("value");
        if (it == in.end() || !std::holds_alternative<int64_t>(it->second)) {
            err = "value.int requires Int literal/input 'value'";
            return false;
        }
        out["value"] = std::get<int64_t>(it->second);
        return true;
    }
    if (type == "value.bool") {
        auto it = in.find("value");
        if (it == in.end() || !std::holds_alternative<bool>(it->second)) {
            err = "value.bool requires Bool literal/input 'value'";
            return false;
        }
        out["value"] = std::get<bool>(it->second);
        return true;
    }
    if (type == "value.color") {
        Color c;
        if (!getColor(in, "value", c)) {
            err = "value.color requires Color literal/input 'value'";
            return false;
        }
        out["value"] = c;
        return true;
    }
    if (type == "value.math") return execValueMath(in, out, err);
    if (type == "value.compare") {
        double a = 0, b = 0;
        std::string op = "gt";
        if (!getDouble(in, "a", a) || !getDouble(in, "b", b) || !getString(in, "op", op)) {
            err = "value.compare requires numeric a,b and enum op";
            return false;
        }
        bool r = false;
        if (op == "gt") r = a > b;
        else if (op == "ge") r = a >= b;
        else if (op == "lt") r = a < b;
        else if (op == "le") r = a <= b;
        else if (op == "eq") r = std::abs(a - b) < 1e-12;
        else if (op == "ne") r = std::abs(a - b) >= 1e-12;
        else {
            err = "unknown value.compare op '" + op + "'";
            return false;
        }
        out["value"] = r;
        return true;
    }
    if (type == "value.switch") {
        bool cond = false;
        double t = 0, f = 0;
        if (!getBool(in, "condition", cond) || !getDouble(in, "if_true", t) ||
            !getDouble(in, "if_false", f)) {
            err = "value.switch requires bool condition and numeric if_true/if_false";
            return false;
        }
        out["value"] = cond ? t : f;
        return true;
    }

    auto parseLabelFilter = [](const std::string& raw) -> std::unordered_set<std::string> {
        std::unordered_set<std::string> labels;
        size_t pos = 0;
        while (pos <= raw.size()) {
            const size_t comma = raw.find(',', pos);
            const size_t end = (comma == std::string::npos) ? raw.size() : comma;
            std::string item = raw.substr(pos, end - pos);
            while (!item.empty() && std::isspace(static_cast<unsigned char>(item.front()))) item.erase(item.begin());
            while (!item.empty() && std::isspace(static_cast<unsigned char>(item.back()))) item.pop_back();
            if (!item.empty()) labels.insert(item);
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return labels;
    };

    auto readDetectionsInput = [&](const std::unordered_map<std::string, Value>& inputs,
                                   const Frame& frame) -> json {
        auto dit = inputs.find("detections");
        if (dit != inputs.end()) {
            if (const auto* vd = std::get_if<VisualData>(&dit->second)) {
                if (vd->items.is_array()) return vd->items;
            } else if (const auto* jv = std::get_if<json>(&dit->second)) {
                if (jv->is_array()) return *jv;
            }
        }
        if (frame.annotations.is_object() && frame.annotations.contains("detections") &&
            frame.annotations["detections"].is_array()) {
            return frame.annotations["detections"];
        }
        return json::array();
    };

    auto detScore = [](const json& det) -> double {
        if (!det.is_object()) return 0.0;
        if (det.contains("score") && det["score"].is_number()) return det["score"].get<double>();
        if (det.contains("confidence") && det["confidence"].is_number()) return det["confidence"].get<double>();
        return 1.0;
    };

    auto detMatches = [&](const json& det, double minScore,
                          const std::unordered_set<std::string>& allowed) -> bool {
        if (!det.is_object()) return false;
        if (detScore(det) < minScore) return false;
        if (!allowed.empty()) {
            const std::string lbl = det.value("label", det.value("class_name", std::string()));
            if (!allowed.contains(lbl)) return false;
        }
        return true;
    };

    if (type == "vision.extract_detections") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        double minScore = 0.0;
        std::string labelStr;
        getDouble(in, "min_score", minScore);
        getString(in, "filter_labels", labelStr);
        const auto allowed = parseLabelFilter(labelStr);
        const json raw = readDetectionsInput(in, f);
        json filtered = json::array();
        for (const auto& det : raw) {
            if (detMatches(det, minScore, allowed)) filtered.push_back(det);
        }
        out["detections"] = VisualData{ValueType::Detections, filtered, f.space};
        out["frame"] = std::move(f);
        return true;
    }

    if (type == "vision.filter_detections") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        double minScore = 0.25;
        std::string labelStr;
        int64_t maxDet = 100;
        getDouble(in, "min_score", minScore);
        getString(in, "filter_labels", labelStr);
        getInt(in, "max_detections", maxDet);
        const size_t limit = static_cast<size_t>(std::clamp<int64_t>(maxDet, 1, 10000));
        const auto allowed = parseLabelFilter(labelStr);
        const json raw = readDetectionsInput(in, f);
        json filtered = json::array();
        for (const auto& det : raw) {
            if (!detMatches(det, minScore, allowed)) continue;
            filtered.push_back(det);
            if (filtered.size() >= limit) break;
        }
        Frame outFrame = f;
        if (!outFrame.annotations.is_object()) outFrame.annotations = json::object();
        outFrame.annotations["detections"] = filtered;
        out["detections"] = VisualData{ValueType::Detections, filtered, f.space};
        out["frame"] = std::move(outFrame);
        return true;
    }

    if (type == "vision.crop_by_detections") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        double padding = 0.1;
        double minScore = 0.0;
        std::string labelStr;
        int64_t maxCrops = 32;
        int64_t minSize = 4;
        getDouble(in, "padding", padding);
        getDouble(in, "min_score", minScore);
        getString(in, "filter_labels", labelStr);
        getInt(in, "max_crops", maxCrops);
        getInt(in, "min_size", minSize);
        padding = std::clamp(padding, 0.0, 2.0);
        const size_t limit = static_cast<size_t>(std::clamp<int64_t>(maxCrops, 1, 256));
        const int minPx = static_cast<int>(std::clamp<int64_t>(minSize, 1, 4096));
        const auto allowed = parseLabelFilter(labelStr);
        const json raw = readDetectionsInput(in, f);

        FrameBatch batch;
        batch.parentSpace = f.space;
        const int imgW = src.cols;
        const int imgH = src.rows;
        for (size_t idx = 0; idx < raw.size() && batch.frames.size() < limit; ++idx) {
            const auto& det = raw[idx];
            if (!detMatches(det, minScore, allowed)) continue;
            if (!det.contains("bbox") || !det["bbox"].is_array() || det["bbox"].size() != 4) continue;
            const auto& b = det["bbox"];
            if (!b[0].is_number() || !b[1].is_number() || !b[2].is_number() || !b[3].is_number()) continue;
            const double b0 = b[0].get<double>();
            const double b1 = b[1].get<double>();
            const double b2 = b[2].get<double>();
            const double b3 = b[3].get<double>();
            // Treat explicit bbox_format == "xyxy" or annotations where b2/b3 are right/bottom corners.
            const std::string bfmt = det.value("bbox_format", std::string());
            const bool isXyxy = (bfmt == "xyxy");
            const double x = b0;
            const double y = b1;
            const double w = isXyxy ? (b2 - b0) : b2;
            const double h = isXyxy ? (b3 - b1) : b3;
            if (w <= 0.0 || h <= 0.0) continue;
            const double padX = w * padding;
            const double padY = h * padding;
            const int x0 = std::clamp(static_cast<int>(std::floor(x - padX)), 0, std::max(0, imgW - 1));
            const int y0 = std::clamp(static_cast<int>(std::floor(y - padY)), 0, std::max(0, imgH - 1));
            const int x1 = std::clamp(static_cast<int>(std::ceil(x + w + padX)), x0 + 1, imgW);
            const int y1 = std::clamp(static_cast<int>(std::ceil(y + h + padY)), y0 + 1, imgH);
            const int cw = x1 - x0;
            const int ch = y1 - y0;
            if (cw < minPx || ch < minPx) continue;

            cv::Mat roi = src(cv::Rect(x0, y0, cw, ch)).clone();
            auto buf = framedag_core::ImageBuffer::fromCvMatCopy(roi, fmt);
            if (buf.empty()) continue;

            Transform2D inv;
            inv.a = 1.0;
            inv.b = 0.0;
            inv.tx = static_cast<double>(x0);
            inv.c = 0.0;
            inv.d = 1.0;
            inv.ty = static_cast<double>(y0);

            CropItemMeta meta;
            meta.detIndex = static_cast<int>(idx);
            meta.detId = det.value("id", std::to_string(idx));
            meta.parentLabel = det.value("label", std::string());
            meta.inverseTransform = inv;
            meta.bboxIsXyxy = isXyxy;

            Frame crop;
            crop.image = std::make_shared<framedag_core::ImageBuffer>(std::move(buf));
            crop.space = makeSpace(cw, ch);
            crop.frameId = f.frameId;
            crop.timestampNs = f.timestampNs;
            crop.streamId = f.streamId;
            crop.name = "crop_" + std::to_string(idx);
            crop.annotations = json{
                {"detections", json::array()},
                {"events", json::array()},
                {"crop_meta",
                 {{"det_index", meta.detIndex},
                  {"det_id", meta.detId},
                  {"parent_label", meta.parentLabel},
                  {"bbox_is_xyxy", meta.bboxIsXyxy},
                  {"offset", json::array({x0, y0})},
                  {"size", json::array({cw, ch})}}},
            };
            batch.frames.push_back(std::move(crop));
            batch.meta.push_back(std::move(meta));
        }

        out["crops"] = std::move(batch);
        out["detections"] = VisualData{ValueType::Detections, raw, f.space};
        out["frame"] = std::move(f);
        return true;
    }

    if (type == "vision.merge_attributes") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        auto bit = in.find("batch");
        if (bit == in.end()) {
            err = "vision.merge_attributes requires FrameBatch input 'batch'";
            return false;
        }
        FrameBatch batch;
        if (const auto* fb = std::get_if<FrameBatch>(&bit->second)) {
            batch = *fb;
        } else if (const auto* sf = std::get_if<Frame>(&bit->second)) {
            batch.frames.push_back(*sf);
            batch.parentSpace = sf->space;
        } else {
            err = "vision.merge_attributes input 'batch' is not a FrameBatch";
            return false;
        }

        std::string attrKey = "sub_attributes";
        bool mergeSubDets = true;
        bool replaceLabel = false;
        getString(in, "attribute_key", attrKey);
        if (attrKey.empty()) attrKey = "sub_attributes";
        getBool(in, "merge_sub_detections", mergeSubDets);
        getBool(in, "replace_label", replaceLabel);

        json dets = readDetectionsInput(in, f);
        if (!dets.is_array()) dets = json::array();
        Frame outFrame = f;
        if (!outFrame.annotations.is_object()) outFrame.annotations = json::object();
        if (!outFrame.annotations.contains("events") || !outFrame.annotations["events"].is_array()) {
            outFrame.annotations["events"] = json::array();
        }
        json allSubDets = json::array();

        for (size_t i = 0; i < batch.frames.size(); ++i) {
            const auto& crop = batch.frames[i];
            if (!crop.annotations.is_object()) continue;
            const bool hasMeta = i < batch.meta.size();
            const CropItemMeta meta = hasMeta ? batch.meta[i] : CropItemMeta{};
            const int detIdx = hasMeta ? meta.detIndex : static_cast<int>(i);
            const bool hasParentDet = detIdx >= 0 && static_cast<size_t>(detIdx) < dets.size() &&
                                      dets[static_cast<size_t>(detIdx)].is_object();

            json attr = json::object();
            if (crop.annotations.contains("classifications") && crop.annotations["classifications"].is_array()) {
                attr["classifications"] = crop.annotations["classifications"];
            }
            if (crop.annotations.contains("classification")) {
                attr["classification"] = crop.annotations["classification"];
            }
            if (crop.annotations.contains("attributes") && crop.annotations["attributes"].is_object()) {
                attr["attributes"] = crop.annotations["attributes"];
            }
            if (crop.annotations.contains("label") && crop.annotations["label"].is_string()) {
                attr["label"] = crop.annotations["label"];
            }
            if (crop.annotations.contains("score") && crop.annotations["score"].is_number()) {
                attr["score"] = crop.annotations["score"];
            }
            if (hasParentDet && !attr.empty()) {
                auto& pdet = dets[static_cast<size_t>(detIdx)];
                pdet[attrKey] = attr;
                if (replaceLabel && attr.contains("label") && attr["label"].is_string()) {
                    pdet["label"] = attr["label"];
                }
            }

            if (mergeSubDets && crop.annotations.contains("detections") &&
                crop.annotations["detections"].is_array()) {
                json mappedSubs = json::array();
                for (auto sub : crop.annotations["detections"]) {
                    if (!sub.is_object()) continue;
                    if (sub.contains("bbox") && sub["bbox"].is_array() && sub["bbox"].size() == 4) {
                        const auto& b = sub["bbox"];
                        if (b[0].is_number() && b[1].is_number() && b[2].is_number() && b[3].is_number()) {
                            const bool subXyxy = (sub.value("bbox_format", std::string()) == "xyxy");
                            if (subXyxy) {
                                transformBBox(sub, meta.inverseTransform);
                            } else {
                                sub["bbox"] = json::array({
                                    b[0].get<double>() + meta.inverseTransform.tx,
                                    b[1].get<double>() + meta.inverseTransform.ty,
                                    b[2].get<double>(),
                                    b[3].get<double>(),
                                });
                            }
                        }
                    }
                    sub["parent_det_index"] = detIdx;
                    if (!meta.detId.empty()) sub["parent_det_id"] = meta.detId;
                    mappedSubs.push_back(sub);
                    allSubDets.push_back(std::move(sub));
                }
                if (hasParentDet && !mappedSubs.empty()) {
                    dets[static_cast<size_t>(detIdx)]["sub_detections"] = mappedSubs;
                }
            }

            if (crop.annotations.contains("events") && crop.annotations["events"].is_array()) {
                for (const auto& ev : crop.annotations["events"]) {
                    outFrame.annotations["events"].push_back(ev);
                }
            }
        }

        outFrame.annotations["detections"] = dets;
        if (!allSubDets.empty()) {
            outFrame.annotations["sub_detections"] = allSubDets;
        }
        out["detections"] = VisualData{ValueType::Detections, dets, outFrame.space};
        out["frame"] = std::move(outFrame);
        return true;
    }

    err = "no built-in executor for node type '" + type + "'";
    return false;
}

// ---------------------------------------------------------------------------
// Literal parsing and helpers
// ---------------------------------------------------------------------------

bool literalToValue(const PortSpec& port, const json& j, Value& out, std::string& err)
{
    const json& schema = port.valueSchema;
    auto checkRange = [&](double v) -> bool {
        if (schema.is_object()) {
            if (schema.contains("minimum") && schema["minimum"].is_number() &&
                v < schema["minimum"].get<double>()) {
                return false;
            }
            if (schema.contains("maximum") && schema["maximum"].is_number() &&
                v > schema["maximum"].get<double>()) {
                return false;
            }
        }
        return true;
    };
    switch (port.type) {
        case ValueType::Float: {
            if (!j.is_number()) {
                err = "port '" + port.name + "' expects a Float literal";
                return false;
            }
            const double v = j.get<double>();
            if (!isFinite(v) || !checkRange(v)) {
                err = "port '" + port.name + "' Float literal out of range";
                return false;
            }
            out = v;
            return true;
        }
        case ValueType::Int: {
            if (!j.is_number_integer() && !j.is_number_unsigned()) {
                err = "port '" + port.name + "' expects an Int literal";
                return false;
            }
            const int64_t v = j.get<int64_t>();
            if (!checkRange(static_cast<double>(v))) {
                err = "port '" + port.name + "' Int literal out of range";
                return false;
            }
            out = v;
            return true;
        }
        case ValueType::Bool: {
            if (!j.is_boolean()) {
                err = "port '" + port.name + "' expects a Bool literal";
                return false;
            }
            out = j.get<bool>();
            return true;
        }
        case ValueType::String:
        case ValueType::Enum: {
            if (!j.is_string()) {
                err = "port '" + port.name + "' expects a String/Enum literal";
                return false;
            }
            const std::string v = j.get<std::string>();
            if (port.type == ValueType::Enum && schema.is_object() &&
                schema.contains("enum") && schema["enum"].is_array()) {
                bool ok = false;
                for (const auto& e : schema["enum"]) {
                    if (e.is_string() && e.get<std::string>() == v) {
                        ok = true;
                        break;
                    }
                }
                if (!ok) {
                    err = "port '" + port.name + "' value '" + v + "' is not in enum";
                    return false;
                }
            }
            if (port.type == ValueType::String && schema.is_object() &&
                schema.contains("enum") && schema["enum"].is_array()) {
                bool ok = false;
                for (const auto& e : schema["enum"]) {
                    if (e.is_string() && e.get<std::string>() == v) ok = true;
                }
                if (!ok) {
                    err = "port '" + port.name + "' value '" + v + "' is not in enum";
                    return false;
                }
            }
            out = v;
            return true;
        }
        case ValueType::Color: {
            std::string cerr;
            Color c = parseColorValue(j, cerr);
            if (!cerr.empty()) {
                err = "port '" + port.name + "': " + cerr;
                return false;
            }
            out = c;
            return true;
        }
        case ValueType::Json: {
            out = j;
            return true;
        }
        case ValueType::Detections:
        case ValueType::Classifications:
        case ValueType::Keypoints:
        case ValueType::Polygons:
        case ValueType::EventList: {
            if (!j.is_array()) {
                err = "port '" + port.name + "' expects a JSON array literal";
                return false;
            }
            out = VisualData{port.type, j, nullptr};
            return true;
        }
        case ValueType::Frame:
        case ValueType::FrameBatch:
        case ValueType::Mask:
        case ValueType::Transform2D:
            err = "port '" + port.name + "' cannot be a literal value";
            return false;
    }
    err = "unsupported value type";
    return false;
}

json valueToJson(const Value& v)
{
    if (const auto* d = std::get_if<double>(&v)) return *d;
    if (const auto* i = std::get_if<int64_t>(&v)) return *i;
    if (const auto* b = std::get_if<bool>(&v)) return *b;
    if (const auto* s = std::get_if<std::string>(&v)) return *s;
    if (const auto* j = std::get_if<json>(&v)) return *j;
    if (const auto* vd = std::get_if<VisualData>(&v)) return vd->items;
    if (const auto* c = std::get_if<Color>(&v)) return colorToJson(*c);
    if (const auto* t = std::get_if<Transform2D>(&v)) return transformToJson(*t);
    return nullptr;
}

bool canWiden(ValueType from, ValueType to)
{
    if (from == to) return true;
    if (from == ValueType::Int && to == ValueType::Float) return true;
    if (from == ValueType::FrameBatch && to == ValueType::Frame) return true;
    if (from == ValueType::Frame && to == ValueType::FrameBatch) return true;
    return false;
}

bool valueTypeFromString(const std::string& name, ValueType& out)
{
    if (name == "Frame") { out = ValueType::Frame; return true; }
    if (name == "FrameBatch") { out = ValueType::FrameBatch; return true; }
    if (name == "Mask") { out = ValueType::Mask; return true; }
    if (name == "Detections") { out = ValueType::Detections; return true; }
    if (name == "Classifications") { out = ValueType::Classifications; return true; }
    if (name == "Keypoints") { out = ValueType::Keypoints; return true; }
    if (name == "Polygons") { out = ValueType::Polygons; return true; }
    if (name == "EventList") { out = ValueType::EventList; return true; }
    if (name == "Float") { out = ValueType::Float; return true; }
    if (name == "Int") { out = ValueType::Int; return true; }
    if (name == "Bool") { out = ValueType::Bool; return true; }
    if (name == "String") { out = ValueType::String; return true; }
    if (name == "Enum") { out = ValueType::Enum; return true; }
    if (name == "Json") { out = ValueType::Json; return true; }
    if (name == "Color") { out = ValueType::Color; return true; }
    if (name == "Transform2D") { out = ValueType::Transform2D; return true; }
    return false;
}

bool parseOptionalJson(const char* text, json& out, std::string& err)
{
    out = json();
    if (!text || !*text) return true;
    auto parsed = json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        err = std::string("invalid JSON in plugin descriptor: ") + text;
        return false;
    }
    out = std::move(parsed);
    return true;
}

bool descriptorFromPlugin(const FrameDAGNodeDescriptor* d, NodeDescriptor& out, std::string& err)
{
    if (!d || !d->type_id || !*d->type_id) {
        err = "plugin descriptor is missing type_id";
        return false;
    }
    out = NodeDescriptor{};
    out.typeId = d->type_id;
    out.displayName = d->display_name ? d->display_name : d->type_id;
    out.category = d->category ? d->category : "plugin";
    out.runtime = d->runtime ? d->runtime : "cpp";
    out.description = d->description ? d->description : "";
    out.spatialEffect = (d->spatial_effect && *d->spatial_effect) ? d->spatial_effect : "none";
    out.plugin = true;
    auto convertPorts = [&](const FrameDAGNodePort* ports, size_t count,
                            std::vector<PortSpec>& dst) -> bool {
        for (size_t i = 0; i < count; ++i) {
            const auto& p = ports[i];
            PortSpec spec;
            spec.name = p.name ? p.name : "";
            if (spec.name.empty()) {
                err = std::string("plugin '") + out.typeId + "' has a port with empty name";
                return false;
            }
            ValueType type = ValueType::Frame;
            if (!valueTypeFromString(p.type ? p.type : "", type)) {
                err = std::string("plugin '") + out.typeId + "' port '" + spec.name +
                      "' has unknown type '" + (p.type ? p.type : "") + "'";
                return false;
            }
            spec.type = type;
            spec.label = p.label ? p.label : spec.name;
            spec.required = p.required != 0;
            spec.literal = p.literal != 0;
            spec.variadic = p.variadic != 0;
            if (!parseOptionalJson(p.default_json, spec.defaultValue, err) ||
                !parseOptionalJson(p.value_schema_json, spec.valueSchema, err) ||
                !parseOptionalJson(p.ui_json, spec.ui, err)) {
                return false;
            }
            if (spec.valueSchema.is_null()) spec.valueSchema = json::object();
            if (spec.ui.is_null()) spec.ui = json::object();
            dst.push_back(std::move(spec));
        }
        return true;
    };
    if (!convertPorts(d->inputs, d->input_count, out.inputs) ||
        !convertPorts(d->outputs, d->output_count, out.outputs)) {
        return false;
    }
    return true;
}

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

// ---------------------------------------------------------------------------
// Graph compiler / runtime implementation
// ---------------------------------------------------------------------------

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

bool executeAsyncTrigger(CompiledNode& node,
                         const std::unordered_map<std::string, Value>& inputs,
                         std::unordered_map<std::string, Value>& outputs,
                         std::string& err)
{
    Frame frame;
    if (!getFrame(inputs, "frame", frame) || !frame.image) {
        err = "flow.async_trigger requires valid Frame input 'frame'";
        return false;
    }
    if (!node.asyncState) {
        node.asyncState = std::make_shared<AsyncTriggerState>();
    }

    VisualData inDet{ValueType::Detections, json::array(), {}};
    if (auto dit = inputs.find("detections"); dit != inputs.end()) {
        if (const auto* vd = std::get_if<VisualData>(&dit->second)) {
            inDet = *vd;
        }
    } else if (frame.annotations.is_object() && frame.annotations.contains("detections") &&
               frame.annotations["detections"].is_array()) {
        inDet.items = frame.annotations["detections"];
    }

    std::string condition = "interval";
    getString(inputs, "trigger_condition", condition);
    int64_t rawMinInterval = 1000;
    getInt(inputs, "min_interval_ms", rawMinInterval);
    const int64_t minIntervalMs = std::max<int64_t>(0, rawMinInterval);
    int64_t rawTtl = 5000;
    getInt(inputs, "ttl_ms", rawTtl);
    const int64_t ttlMs = std::max<int64_t>(0, rawTtl);
    int64_t rawSimDelay = 0;
    getInt(inputs, "simulate_delay_ms", rawSimDelay);
    const int64_t simDelayMs = std::clamp<int64_t>(rawSimDelay, 0, 60000);
    std::string targetOp;
    getString(inputs, "target_op", targetOp);

    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();

    VisualData outDet{ValueType::Detections, json::array(), {}};
    std::string status = "idle";
    bool shouldTrigger = false;
    std::thread oldWorker;

    {
        std::lock_guard<std::mutex> lock(node.asyncState->mutex);
        const bool hasCompleted = node.asyncState->lastCompleteMs > 0;
        const bool cacheValid =
            hasCompleted && (ttlMs == 0 || (nowMs - node.asyncState->lastCompleteMs <= ttlMs));
        if (cacheValid) {
            outDet = node.asyncState->cachedDetections;
        }

        const bool intervalElapsed =
            (node.asyncState->lastTriggerMs == 0) ||
            (nowMs - node.asyncState->lastTriggerMs >= minIntervalMs);
        if (!node.asyncState->inFlight && intervalElapsed) {
            if (condition == "on_detections") {
                shouldTrigger = inDet.items.is_array() && !inDet.items.empty();
            } else {
                shouldTrigger = true;
            }
        }

        if (shouldTrigger) {
            if (node.asyncState->worker.joinable()) {
                oldWorker = std::move(node.asyncState->worker);
            }
            node.asyncState->inFlight = true;
            node.asyncState->lastTriggerMs = nowMs;
            status = "triggered";
        } else if (node.asyncState->inFlight) {
            status = cacheValid ? "cached" : "in_flight";
        } else if (cacheValid) {
            status = "cached";
        } else if (hasCompleted) {
            status = "stale";
        } else {
            status = "idle";
        }
    }

    if (oldWorker.joinable()) {
        oldWorker.join();
    }

    if (shouldTrigger) {
        // Deep-copy frame pixels & annotations for background slow-path execution.
        Frame bgFrame = frame;
        if (frame.image && packedFormat(frame.image->format())) {
            cv::Mat cloned = frameMat(frame).clone();
            bgFrame.image = std::make_shared<framedag_core::ImageBuffer>(
                framedag_core::ImageBuffer::fromCvMatCopy(cloned, frame.image->format()));
        }
        auto state = node.asyncState;
        std::lock_guard<std::mutex> lock(state->mutex);
        state->worker = std::thread([state, bgFrame = std::move(bgFrame), inDet = std::move(inDet),
                                     simDelayMs, targetOp]() mutable {
            if (simDelayMs > 0) {
                int64_t slept = 0;
                while (slept < simDelayMs) {
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        if (state->stopping) return;
                    }
                    const int64_t step = std::min<int64_t>(10, simDelayMs - slept);
                    std::this_thread::sleep_for(std::chrono::milliseconds(step));
                    slept += step;
                }
            }

            VisualData resultDet{ValueType::Detections, json::array(), {}};
            if (!targetOp.empty()) {
                std::unordered_map<std::string, Value> bgIn;
                bgIn["frame"] = bgFrame;
                bgIn["detections"] = inDet;
                std::unordered_map<std::string, Value> bgOut;
                std::string bgErr;
                if (executeBuiltin(targetOp, bgIn, bgOut, bgErr)) {
                    auto dit = bgOut.find("detections");
                    if (dit != bgOut.end()) {
                        if (const auto* vd = std::get_if<VisualData>(&dit->second)) {
                            resultDet = *vd;
                        }
                    } else if (auto fit = bgOut.find("frame"); fit != bgOut.end()) {
                        if (const auto* rf = std::get_if<Frame>(&fit->second)) {
                            if (rf->annotations.is_object() && rf->annotations.contains("detections")) {
                                resultDet.items = rf->annotations["detections"];
                            }
                        }
                    }
                }
            } else {
                resultDet = inDet;
                if (resultDet.items.is_array()) {
                    for (auto& item : resultDet.items) {
                        if (item.is_object()) {
                            item["async_processed"] = true;
                        }
                    }
                }
            }

            const int64_t doneMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count();
            std::lock_guard<std::mutex> lk(state->mutex);
            state->cachedDetections = std::move(resultDet);
            state->lastCompleteMs = doneMs;
            state->inFlight = false;
        });
    }

    outputs["frame"] = std::move(frame);
    outputs["detections"] = std::move(outDet);
    outputs["status"] = status;
    return true;
}

json buildLiteralConfig(const CompiledNode& node)
{
    json cfg = json::object();
    for (const auto& p : node.desc.inputs) {
        if (p.type == ValueType::Frame || p.type == ValueType::FrameBatch ||
            p.type == ValueType::Mask || p.type == ValueType::Transform2D ||
            p.type == ValueType::Detections || p.type == ValueType::Classifications ||
            p.type == ValueType::Keypoints || p.type == ValueType::Polygons ||
            p.type == ValueType::EventList) {
            continue;
        }
        auto it = node.literals.find(p.name);
        if (it == node.literals.end()) continue;
        json v = valueToJson(it->second);
        if (!v.is_null()) cfg[p.name] = std::move(v);
    }
    return cfg;
}

void resolvePluginModelPath(CompiledNode& node,
                            const std::unordered_map<std::string, std::string>& modelPaths)
{
    if (!node.plugin) return;
    auto idIt = node.literals.find("model_id");
    if (idIt == node.literals.end()) return;
    const auto* mid = std::get_if<std::string>(&idIt->second);
    if (!mid || mid->empty()) return;
    bool hasModelPathPort = false;
    bool modelPathConnected = node.incoming.contains("model_path") &&
                              !node.incoming["model_path"].empty();
    for (const auto& p : node.desc.inputs) {
        if (p.name == "model_path") hasModelPathPort = true;
    }
    if (!hasModelPathPort || modelPathConnected) return;
    auto mp = modelPaths.find(*mid);
    if (mp == modelPaths.end() || mp->second.empty()) return;
    auto litIt = node.literals.find("model_path");
    const auto* curPath =
        litIt == node.literals.end() ? nullptr : std::get_if<std::string>(&litIt->second);
    if (!curPath || curPath->empty()) {
        node.literals["model_path"] = mp->second;
    }
}

bool copyPluginImage(const FrameDAGImageView& view,
                     std::shared_ptr<const framedag_core::ImageBuffer>& out,
                     std::string& err)
{
    if (!view.data || view.width <= 0 || view.height <= 0) {
        err = "plugin returned invalid output image dimensions";
        return false;
    }
    if (!packedFormat(view.format)) {
        err = "plugin returned unsupported output pixel format";
        return false;
    }
    const int expectedCh = framedag_core::ImageBuffer::channelsForFormat(view.format);
    const int64_t rowBytes64 = static_cast<int64_t>(view.width) * expectedCh;
    if (view.channels != expectedCh || view.stride < rowBytes64 || rowBytes64 <= 0 ||
        view.stride > (1 << 30) || view.width > 16384 || view.height > 16384) {
        err = "plugin returned invalid output image layout";
        return false;
    }
    auto copied = framedag_core::ImageBuffer::allocateCpu(view.width, view.height, view.format);
    if (copied.empty()) {
        err = "failed to allocate plugin output image";
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(rowBytes64);
    for (int y = 0; y < view.height; ++y) {
        std::memcpy(copied.data() + static_cast<size_t>(y) * copied.stride(),
                    view.data + static_cast<size_t>(y) * view.stride, rowBytes);
    }
    out = std::make_shared<framedag_core::ImageBuffer>(std::move(copied));
    return true;
}

const Frame* firstFrameInput(const std::unordered_map<std::string, Value>& inputs)
{
    for (const auto& [_, v] : inputs) {
        if (const auto* f = std::get_if<Frame>(&v)) return f;
        if (const auto* fl = std::get_if<FrameList>(&v)) {
            if (!fl->frames.empty()) return &fl->frames.front();
        }
    }
    return nullptr;
}

bool executePluginNode(CompiledNode& node,
                       const std::unordered_map<std::string, Value>& inputs,
                       std::unordered_map<std::string, Value>& outputs,
                       std::string& err)
{
    if (!node.pluginOp || !node.pluginOp->desc || !node.pluginOp->desc->process) {
        err = "plugin operator is not initialized";
        return false;
    }
    PluginOperator* op = node.pluginOp.get();
    const FrameDAGNodeDescriptor* desc = op->desc;

    std::vector<FrameDAGValue> inVals(node.desc.inputs.size());
    std::deque<std::string> annStore;
    std::deque<std::string> strStore;
    std::deque<FrameDAGAudioView> audioStore;
    std::vector<std::vector<FrameDAGFrameInput>> frameLists(node.desc.inputs.size());
    auto appendAudioView = [&](const std::shared_ptr<const framedag_core::AudioFrame>& audio) {
        const FrameDAGAudioView* view = nullptr;
        if (audio && !audio->pcm.empty()) {
            FrameDAGAudioView av{};
            av.data = audio->pcm.data();
            av.sample_count = audio->pcm.size();
            av.sample_rate = audio->sampleRate;
            av.channels = audio->channels;
            av.samples_per_channel = audio->samplesPerChannel();
            av.timestamp_ns = audio->timestampNs;
            av.discontinuity = audio->discontinuity ? 1 : 0;
            audioStore.push_back(av);
            view = &audioStore.back();
        }
        return view;
    };
    for (size_t i = 0; i < node.desc.inputs.size(); ++i) {
        const PortSpec& p = node.desc.inputs[i];
        auto it = inputs.find(p.name);
        if (it == inputs.end()) {
            err = "missing input '" + p.name + "'";
            return false;
        }
        const Value& v = it->second;
        FrameDAGValue& fv = inVals[i];
        switch (p.type) {
            case ValueType::Frame: {
                fv.type = FRAMEDAG_VALUE_FRAME;
                if (const auto* fl = std::get_if<FrameList>(&v)) {
                    auto& list = frameLists[i];
                    list.reserve(fl->frames.size());
                    for (const auto& f : fl->frames) {
                        if (!f.image || f.image->empty()) continue;
                        annStore.push_back(f.annotations.is_object() ? f.annotations.dump() : "{}");
                        FrameDAGFrameInput fi{};
                        fi.name = f.name.empty() ? p.name.c_str() : f.name.c_str();
                        fi.stream_id = f.streamId.c_str();
                        fi.frame_id = static_cast<uint64_t>(std::max<int64_t>(0, f.frameId));
                        fi.timestamp_ns = f.timestampNs;
                        fi.image = f.image->view();
                        fi.annotations_json = annStore.back().c_str();
                        list.push_back(fi);
                        if (!fv.audio) fv.audio = appendAudioView(f.audio);
                    }
                    fv.frames = list.data();
                    fv.frame_count = list.size();
                    if (!list.empty()) {
                        fv.image = list.front().image;
                        fv.annotations_json = list.front().annotations_json;
                        fv.frame_id = list.front().frame_id;
                        fv.timestamp_ns = list.front().timestamp_ns;
                        fv.stream_id = list.front().stream_id;
                    }
                } else if (const auto* f = std::get_if<Frame>(&v)) {
                    if (!f->image || f->image->empty()) {
                        err = "input '" + p.name + "' has an empty Frame";
                        return false;
                    }
                    annStore.push_back(f->annotations.is_object() ? f->annotations.dump() : "{}");
                    fv.image = f->image->view();
                    fv.annotations_json = annStore.back().c_str();
                    fv.audio = appendAudioView(f->audio);
                    fv.frame_id = static_cast<uint64_t>(std::max<int64_t>(0, f->frameId));
                    fv.timestamp_ns = f->timestampNs;
                    fv.stream_id = f->streamId.c_str();
                } else {
                    err = "input '" + p.name + "' is not a Frame";
                    return false;
                }
                break;
            }
            case ValueType::Mask: {
                const auto* m = std::get_if<Mask>(&v);
                if (!m || !m->image || m->image->empty()) {
                    err = "input '" + p.name + "' is not a Mask";
                    return false;
                }
                fv.type = FRAMEDAG_VALUE_MASK;
                fv.image = m->image->view();
                break;
            }
            case ValueType::Float:
                fv.type = FRAMEDAG_VALUE_FLOAT;
                if (const auto* d = std::get_if<double>(&v)) fv.float_value = *d;
                else if (const auto* iv = std::get_if<int64_t>(&v)) fv.float_value = static_cast<double>(*iv);
                else { err = "input '" + p.name + "' is not a Float"; return false; }
                break;
            case ValueType::Int:
                fv.type = FRAMEDAG_VALUE_INT;
                if (const auto* iv = std::get_if<int64_t>(&v)) fv.int_value = *iv;
                else { err = "input '" + p.name + "' is not an Int"; return false; }
                break;
            case ValueType::Bool:
                fv.type = FRAMEDAG_VALUE_BOOL;
                if (const auto* b = std::get_if<bool>(&v)) fv.bool_value = *b ? 1 : 0;
                else { err = "input '" + p.name + "' is not a Bool"; return false; }
                break;
            case ValueType::String:
            case ValueType::Enum:
                fv.type = FRAMEDAG_VALUE_STRING;
                if (const auto* sv = std::get_if<std::string>(&v)) {
                    fv.string_value = sv->c_str();
                } else {
                    err = "input '" + p.name + "' is not a String";
                    return false;
                }
                break;
            case ValueType::Json:
                fv.type = FRAMEDAG_VALUE_JSON;
                if (const auto* jv = std::get_if<json>(&v)) {
                    strStore.push_back(jv->dump());
                    fv.string_value = strStore.back().c_str();
                } else {
                    err = "input '" + p.name + "' is not Json";
                    return false;
                }
                break;
            case ValueType::Color: {
                const auto* c = std::get_if<Color>(&v);
                if (!c) { err = "input '" + p.name + "' is not a Color"; return false; }
                fv.type = FRAMEDAG_VALUE_COLOR;
                fv.color[0] = c->r;
                fv.color[1] = c->g;
                fv.color[2] = c->b;
                fv.color[3] = c->a;
                break;
            }
            case ValueType::Transform2D: {
                const auto* t = std::get_if<Transform2D>(&v);
                if (!t) { err = "input '" + p.name + "' is not Transform2D"; return false; }
                fv.type = FRAMEDAG_VALUE_TRANSFORM2D;
                fv.transform[0] = t->a;
                fv.transform[1] = t->b;
                fv.transform[2] = t->tx;
                fv.transform[3] = t->c;
                fv.transform[4] = t->d;
                fv.transform[5] = t->ty;
                break;
            }
            case ValueType::FrameBatch: {
                const auto* fb = std::get_if<FrameBatch>(&v);
                if (!fb) { err = "input '" + p.name + "' is not a FrameBatch"; return false; }
                fv.type = FRAMEDAG_VALUE_FRAME;
                auto& list = frameLists[i];
                list.reserve(fb->frames.size());
                for (const auto& f : fb->frames) {
                    if (!f.image || f.image->empty()) continue;
                    annStore.push_back(f.annotations.is_object() ? f.annotations.dump() : "{}");
                    FrameDAGFrameInput fi{};
                    fi.name = f.name.empty() ? p.name.c_str() : f.name.c_str();
                    fi.stream_id = f.streamId.c_str();
                    fi.frame_id = static_cast<uint64_t>(std::max<int64_t>(0, f.frameId));
                    fi.timestamp_ns = f.timestampNs;
                    fi.image = f.image->view();
                    fi.annotations_json = annStore.back().c_str();
                    list.push_back(fi);
                }
                fv.frames = list.data();
                fv.frame_count = list.size();
                if (!list.empty()) {
                    fv.image = list.front().image;
                    fv.annotations_json = list.front().annotations_json;
                    fv.frame_id = list.front().frame_id;
                    fv.timestamp_ns = list.front().timestamp_ns;
                    fv.stream_id = list.front().stream_id;
                }
                break;
            }
            case ValueType::Detections:
            case ValueType::Classifications:
            case ValueType::Keypoints:
            case ValueType::Polygons:
            case ValueType::EventList: {
                fv.type = FRAMEDAG_VALUE_JSON;
                if (const auto* vd = std::get_if<VisualData>(&v)) {
                    strStore.push_back(vd->items.dump());
                } else if (const auto* jv = std::get_if<json>(&v)) {
                    strStore.push_back(jv->dump());
                } else {
                    strStore.push_back("[]");
                }
                fv.string_value = strStore.back().c_str();
                break;
            }
        }
    }

    std::vector<FrameDAGValue> outVals(node.desc.outputs.size());
    char errBuf[512] = {};
    int rc = 0;
    {
        std::lock_guard<std::mutex> lock(op->mutex);
        try {
            rc = desc->process(op->handle, inVals.data(), inVals.size(),
                               outVals.data(), outVals.size(), errBuf, sizeof(errBuf));
        } catch (const std::exception& ex) {
            rc = -1;
            std::snprintf(errBuf, sizeof(errBuf), "plugin exception: %s", ex.what());
        } catch (...) {
            rc = -1;
            std::snprintf(errBuf, sizeof(errBuf), "plugin exception: unknown");
        }
    }
    if (rc != 0) {
        if (desc->release_outputs) desc->release_outputs(outVals.data(), outVals.size());
        err = errBuf[0] ? std::string(errBuf) : "plugin operator failed";
        return false;
    }

    const Frame* primary = firstFrameInput(inputs);
    bool ok = true;
    for (size_t i = 0; i < node.desc.outputs.size() && ok; ++i) {
        const PortSpec& spec = node.desc.outputs[i];
        const FrameDAGValue& ov = outVals[i];
        switch (spec.type) {
            case ValueType::Frame: {
                if (!primary || !primary->image || primary->image->empty()) {
                    err = "plugin Frame output '" + spec.name + "' requires a Frame input";
                    ok = false;
                    break;
                }
                Frame out = *primary;
                if (ov.image.data) {
                    std::shared_ptr<const framedag_core::ImageBuffer> img;
                    if (!copyPluginImage(ov.image, img, err)) {
                        ok = false;
                        break;
                    }
                    out.image = img;
                    if (!primary->space || img->width() != primary->space->width ||
                        img->height() != primary->space->height) {
                        out.space = makeSpace(img->width(), img->height());
                    }
                }
                if (ov.annotations_json) {
                    auto parsed = json::parse(ov.annotations_json, nullptr, false);
                    if (!parsed.is_discarded() && parsed.is_object()) {
                        out.annotations = std::move(parsed);
                    }
                }
                outputs[spec.name] = std::move(out);
                break;
            }
            case ValueType::Mask: {
                if (!ov.image.data) {
                    err = "plugin Mask output '" + spec.name + "' has no image";
                    ok = false;
                    break;
                }
                std::shared_ptr<const framedag_core::ImageBuffer> img;
                if (!copyPluginImage(ov.image, img, err)) {
                    ok = false;
                    break;
                }
                Mask m;
                m.image = img;
                if (primary && primary->space && primary->space->width == img->width() &&
                    primary->space->height == img->height()) {
                    m.space = primary->space;
                } else {
                    m.space = makeSpace(img->width(), img->height());
                }
                outputs[spec.name] = std::move(m);
                break;
            }
            case ValueType::Float: outputs[spec.name] = ov.float_value; break;
            case ValueType::Int: outputs[spec.name] = ov.int_value; break;
            case ValueType::Bool: outputs[spec.name] = ov.bool_value != 0; break;
            case ValueType::String:
            case ValueType::Enum:
                outputs[spec.name] = ov.string_value ? std::string(ov.string_value) : std::string();
                break;
            case ValueType::Json: {
                auto parsed = ov.string_value
                                  ? json::parse(ov.string_value, nullptr, false)
                                  : json();
                if (parsed.is_discarded()) {
                    err = "plugin returned invalid JSON on output '" + spec.name + "'";
                    ok = false;
                    break;
                }
                outputs[spec.name] = std::move(parsed);
                break;
            }
            case ValueType::Color: {
                Color c;
                c.r = static_cast<uint8_t>(std::clamp(std::lround(ov.color[0]), 0L, 255L));
                c.g = static_cast<uint8_t>(std::clamp(std::lround(ov.color[1]), 0L, 255L));
                c.b = static_cast<uint8_t>(std::clamp(std::lround(ov.color[2]), 0L, 255L));
                c.a = std::clamp(ov.color[3], 0.0, 1.0);
                outputs[spec.name] = c;
                break;
            }
            case ValueType::Transform2D: {
                Transform2D t;
                t.a = ov.transform[0];
                t.b = ov.transform[1];
                t.tx = ov.transform[2];
                t.c = ov.transform[3];
                t.d = ov.transform[4];
                t.ty = ov.transform[5];
                outputs[spec.name] = t;
                break;
            }
            case ValueType::FrameBatch: {
                FrameBatch fb;
                if (primary) {
                    fb.frames.push_back(*primary);
                    fb.parentSpace = primary->space;
                }
                outputs[spec.name] = std::move(fb);
                break;
            }
            case ValueType::Detections:
            case ValueType::Classifications:
            case ValueType::Keypoints:
            case ValueType::Polygons:
            case ValueType::EventList: {
                json parsed = ov.string_value
                                  ? json::parse(ov.string_value, nullptr, false)
                                  : json::array();
                if (parsed.is_discarded() || !parsed.is_array()) parsed = json::array();
                outputs[spec.name] = VisualData{spec.type, std::move(parsed), primary ? primary->space : nullptr};
                break;
            }
        }
    }
    if (desc->release_outputs) desc->release_outputs(outVals.data(), outVals.size());
    return ok;
}

struct DualHash {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 1099511628211ULL ^ 0x9e3779b97f4a7c15ULL;

    void mix(const void* data, size_t len)
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h1 ^= bytes[i];
            h1 *= 1099511628211ULL;
            h2 ^= static_cast<uint64_t>(bytes[i]) + (h1 >> 32);
            h2 *= 1099511628211ULL;
        }
    }

    void mixStr(std::string_view s)
    {
        const uint64_t sz = static_cast<uint64_t>(s.size());
        mix(&sz, sizeof(sz));
        if (!s.empty()) mix(s.data(), s.size());
    }

    std::string hex() const
    {
        char buf[33];
        std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                      static_cast<unsigned long long>(h1),
                      static_cast<unsigned long long>(h2));
        return std::string(buf, 32);
    }
};

void mixImageBuffer(DualHash& dh, const std::shared_ptr<const framedag_core::ImageBuffer>& img)
{
    if (!img || img->empty()) {
        dh.mixStr("<empty_img>");
        return;
    }
    const int32_t meta[4] = {img->width(), img->height(), static_cast<int32_t>(img->format()),
                             img->channels()};
    dh.mix(meta, sizeof(meta));
    const size_t rowBytes = static_cast<size_t>(img->width()) * static_cast<size_t>(img->channels());
    const uint8_t* base = img->data();
    if (!base) return;
    const size_t stride = img->stride();
    for (int y = 0; y < img->height(); ++y) {
        dh.mix(base + static_cast<size_t>(y) * stride, rowBytes);
    }
}

std::string computeFrameHash(const Frame& f)
{
    DualHash dh;
    dh.mixStr("Frame");
    mixImageBuffer(dh, f.image);
    dh.mixStr(f.annotations.dump());
    dh.mixStr(f.streamId);
    dh.mixStr(f.name);
    return dh.hex();
}

std::string computeValueHash(const Value& v)
{
    DualHash dh;
    if (const auto* f = std::get_if<Frame>(&v)) {
        dh.mixStr("Frame");
        mixImageBuffer(dh, f->image);
        dh.mixStr(f->annotations.dump());
    } else if (const auto* fb = std::get_if<FrameBatch>(&v)) {
        dh.mixStr("FrameBatch");
        const uint64_t n = fb->frames.size();
        dh.mix(&n, sizeof(n));
        for (const auto& f : fb->frames) {
            mixImageBuffer(dh, f.image);
            dh.mixStr(f.annotations.dump());
        }
    } else if (const auto* fl = std::get_if<FrameList>(&v)) {
        dh.mixStr("FrameList");
        const uint64_t n = fl->frames.size();
        dh.mix(&n, sizeof(n));
        for (const auto& f : fl->frames) {
            mixImageBuffer(dh, f.image);
            dh.mixStr(f.annotations.dump());
        }
    } else if (const auto* m = std::get_if<Mask>(&v)) {
        dh.mixStr("Mask");
        mixImageBuffer(dh, m->image);
    } else {
        dh.mixStr("Literal");
        dh.mixStr(valueToJson(v).dump());
    }
    return dh.hex();
}

struct MemoEntry {
    std::unordered_map<std::string, Value> outputs;
    std::optional<PluginNodeTrace> trace;
    uint64_t lastUsedSeq = 0;
};

struct EvalState {
    const Frame* external = nullptr;
    const std::vector<Frame>* externalFrames = nullptr;
    DebugMemoCache* memoCache = nullptr;
    std::unordered_map<std::string, std::unordered_map<std::string, Value>> values;
    std::unordered_map<std::string, std::string> nodeHashes;
    std::unordered_set<std::string> cachedNodes;
    std::unordered_map<std::string, int64_t> timings;
    std::unordered_map<std::string, std::string> errors;
    std::unordered_map<std::string, PluginNodeTrace> traces;
    std::set<std::string> inProgress;
};


} // namespace

struct DebugMemoCache::Impl {
    explicit Impl(size_t cap) : maxEntries(std::max<size_t>(1, cap)) {}

    mutable std::mutex mutex;
    size_t maxEntries = 64;
    uint64_t seq = 0;
    std::unordered_map<std::string, MemoEntry> entries;

    bool lookup(const std::string& key,
                std::unordered_map<std::string, Value>& outputsOut,
                std::optional<PluginNodeTrace>& traceOut)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = entries.find(key);
        if (it == entries.end()) return false;
        it->second.lastUsedSeq = ++seq;
        outputsOut = it->second.outputs;
        traceOut = it->second.trace;
        return true;
    }

    void store(const std::string& key,
               const std::unordered_map<std::string, Value>& outputs,
               const std::optional<PluginNodeTrace>& trace)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (entries.size() >= maxEntries && !entries.contains(key)) {
            auto victim = entries.begin();
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (it->second.lastUsedSeq < victim->second.lastUsedSeq) victim = it;
            }
            entries.erase(victim);
        }
        MemoEntry e;
        e.outputs = outputs;
        e.trace = trace;
        e.lastUsedSeq = ++seq;
        entries[key] = std::move(e);
    }
};

DebugMemoCache::DebugMemoCache(size_t maxEntries)
    : m_impl(std::make_unique<Impl>(maxEntries))
{
}

DebugMemoCache::~DebugMemoCache() = default;

void DebugMemoCache::clear()
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->entries.clear();
}

size_t DebugMemoCache::size() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->entries.size();
}

struct GraphRuntime::Impl {
    std::unordered_map<std::string, CompiledNode> nodes;
    std::vector<std::string> topoOrder;
    std::vector<std::string> roots;
    std::string customOperatorDir;
    mutable std::mutex execMutex;

    ~Impl()
    {
        if (!customOperatorDir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(customOperatorDir, ec);
        }
    }

    bool evalNode(const std::string& id, EvalState& state, std::string& err)
    {
        auto vit = state.values.find(id);
        if (vit != state.values.end()) return true;
        auto it = nodes.find(id);
        if (it == nodes.end()) {
            err = "unknown node '" + id + "'";
            return false;
        }
        CompiledNode& node = it->second;
        if (!state.inProgress.insert(id).second) {
            err = "cycle detected at node '" + id + "'";
            return false;
        }
        const auto t0 = std::chrono::steady_clock::now();

        auto fail = [&](std::string message) {
            state.inProgress.erase(id);
            state.errors[id] = message;
            state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
            err = "node '" + id + "' (" + node.desc.typeId + "): " + message;
            return false;
        };

        if (node.source) {
            if (!state.external) return fail("source node has no external frame");
            state.values[id]["frame"] = *state.external;
            FrameList list;
            if (state.externalFrames && !state.externalFrames->empty()) {
                list.frames = *state.externalFrames;
            } else {
                list.frames.push_back(*state.external);
            }
            state.values[id]["frames"] = std::move(list);
            if (state.memoCache) {
                state.nodeHashes[id] = computeFrameHash(*state.external);
            }
            state.inProgress.erase(id);
            state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
            return true;
        }

        std::unordered_map<std::string, Value> inputs;
        std::map<std::string, std::string> inputKeyParts;
        for (const auto& portSpec : node.desc.inputs) {
            auto eit = node.incoming.find(portSpec.name);
            const bool hasIncoming = eit != node.incoming.end() && !eit->second.empty();
            if (hasIncoming) {
                auto fetchValue = [&](const IncomingEdge& edge, Value& v, std::string& hashOut) -> bool {
                    std::string upErr;
                    if (!evalNode(edge.node, state, upErr)) {
                        fail("upstream dependency failed: " + upErr);
                        return false;
                    }
                    auto upNodeIt = nodes.find(edge.node);
                    if (upNodeIt == nodes.end()) {
                        fail("missing upstream node");
                        return false;
                    }
                    const PortSpec* upPort = nullptr;
                    for (const auto& p : upNodeIt->second.desc.outputs) {
                        if (p.name == edge.port) {
                            upPort = &p;
                            break;
                        }
                    }
                    if (!upPort) {
                        fail("missing upstream output port '" + edge.port + "'");
                        return false;
                    }
                    auto uv = state.values.find(edge.node);
                    if (uv == state.values.end()) {
                        fail("upstream produced no values");
                        return false;
                    }
                    auto vIt = uv->second.find(edge.port);
                    if (vIt == uv->second.end()) {
                        fail("upstream output '" + edge.node + ":" + edge.port +
                             "' is unavailable (optional input not connected)");
                        return false;
                    }
                    v = vIt->second;
                    if (state.memoCache) {
                        auto hit = state.nodeHashes.find(edge.node);
                        hashOut = (hit != state.nodeHashes.end() ? hit->second : computeValueHash(v)) +
                                  ":" + edge.port;
                    }
                    if (upPort->type != portSpec.type) {
                        if (upPort->type == ValueType::Int &&
                            portSpec.type == ValueType::Float) {
                            const auto* iv = std::get_if<int64_t>(&v);
                            if (!iv) {
                                fail("expected Int upstream value for widening");
                                return false;
                            }
                            v = static_cast<double>(*iv);
                        } else if (upPort->type == ValueType::Frame &&
                                   portSpec.type == ValueType::FrameBatch) {
                            if (std::holds_alternative<FrameBatch>(v)) {
                                // Already widened by upstream implicit batch mapping.
                            } else if (const auto* fv = std::get_if<Frame>(&v)) {
                                FrameBatch fb;
                                fb.parentSpace = fv->space;
                                fb.frames.push_back(*fv);
                                v = std::move(fb);
                            } else {
                                fail("expected Frame or FrameBatch upstream value for FrameBatch widening");
                                return false;
                            }
                        } else if (upPort->type == ValueType::FrameBatch &&
                                   portSpec.type == ValueType::Frame) {
                            // Keep as FrameBatch for implicit batch mapping below.
                        } else {
                            fail("internal type mismatch on port '" + portSpec.name + "'");
                            return false;
                        }
                    }
                    return true;
                };
                if (portSpec.variadic && portSpec.type == ValueType::Frame) {
                    FrameList list;
                    std::string combinedHash;
                    for (const auto& edge : eit->second) {
                        Value v;
                        std::string eh;
                        if (!fetchValue(edge, v, eh)) return false;
                        if (state.memoCache) combinedHash += eh + ",";
                        if (const auto* f = std::get_if<Frame>(&v)) {
                            list.frames.push_back(*f);
                        } else if (const auto* fl = std::get_if<FrameList>(&v)) {
                            list.frames.insert(list.frames.end(), fl->frames.begin(),
                                               fl->frames.end());
                        } else if (const auto* fb = std::get_if<FrameBatch>(&v)) {
                            if (eit->second.size() == 1) {
                                inputs[portSpec.name] = *fb;
                                list.frames.clear();
                                if (state.memoCache) inputKeyParts[portSpec.name] = combinedHash;
                                break;
                            }
                            list.frames.insert(list.frames.end(), fb->frames.begin(),
                                               fb->frames.end());
                        } else {
                            return fail("variadic Frame input '" + portSpec.name +
                                        "' received a non-Frame value");
                        }
                    }
                    if (!inputs.contains(portSpec.name)) {
                        inputs[portSpec.name] = std::move(list);
                        if (state.memoCache) inputKeyParts[portSpec.name] = std::move(combinedHash);
                    }
                } else {
                    Value v;
                    std::string eh;
                    if (!fetchValue(eit->second.front(), v, eh)) return false;
                    inputs[portSpec.name] = std::move(v);
                    if (state.memoCache) inputKeyParts[portSpec.name] = std::move(eh);
                }
            } else {
                auto lit = node.literals.find(portSpec.name);
                if (lit != node.literals.end()) {
                    inputs[portSpec.name] = lit->second;
                    if (state.memoCache) inputKeyParts[portSpec.name] = "L:" + computeValueHash(lit->second);
                } else if (portSpec.required) {
                    return fail("required input '" + portSpec.name + "' is not connected");
                }
            }
        }

        std::string memoKey;
        const bool memoEligible =
            state.memoCache && !node.sink && node.desc.typeId != "flow.async_trigger";
        if (memoEligible) {
            DualHash kh;
            kh.mixStr(node.desc.typeId);
            kh.mixStr(node.rawInputs.dump());
            for (const auto& [pname, phash] : inputKeyParts) {
                kh.mixStr(pname);
                kh.mixStr(phash);
            }
            memoKey = kh.hex();
            std::unordered_map<std::string, Value> cachedOutputs;
            std::optional<PluginNodeTrace> cachedTrace;
            if (state.memoCache->impl()->lookup(memoKey, cachedOutputs, cachedTrace)) {
                state.values[id] = std::move(cachedOutputs);
                if (cachedTrace.has_value()) {
                    PluginNodeTrace tr = *cachedTrace;
                    tr.nodeId = id;
                    state.traces[id] = std::move(tr);
                }
                state.nodeHashes[id] = memoKey;
                state.cachedNodes.insert(id);
                state.inProgress.erase(id);
                state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
                return true;
            }
        }

        std::string batchInputPort;
        for (const auto& portSpec : node.desc.inputs) {
            if (portSpec.type != ValueType::Frame) continue;
            auto iit = inputs.find(portSpec.name);
            if (iit != inputs.end() && std::holds_alternative<FrameBatch>(iit->second)) {
                batchInputPort = portSpec.name;
                break;
            }
        }

        std::unordered_map<std::string, Value> outputs;
        std::string nodeErr;
        bool ok = false;
        bool wasPlugin = false;
        Frame pluginBefore;
        Frame pluginAfter;
        bool hasPluginFrames = false;
        try {
            if (!batchInputPort.empty() && !node.sink) {
                const FrameBatch inBatch = std::get<FrameBatch>(inputs[batchInputPort]);
                FrameBatch outBatch;
                outBatch.parentSpace = inBatch.parentSpace;
                outBatch.meta = inBatch.meta;
                ok = true;
                for (size_t bi = 0; bi < inBatch.frames.size() && ok; ++bi) {
                    auto itemInputs = inputs;
                    itemInputs[batchInputPort] = inBatch.frames[bi];
                    std::unordered_map<std::string, Value> itemOutputs;
                    std::string itemErr;
                    if (node.builtin) {
                        ok = executeBuiltin(node.desc.typeId, itemInputs, itemOutputs, itemErr);
                    } else if (node.plugin) {
                        ok = executePluginNode(node, itemInputs, itemOutputs, itemErr);
                    } else {
                        ok = false;
                        itemErr = "unsupported node execution kind for batch mapping";
                    }
                    if (!ok) {
                        nodeErr = "batch item " + std::to_string(bi) + ": " + itemErr;
                        break;
                    }
                    bool foundFrame = false;
                    auto fit = itemOutputs.find("frame");
                    if (fit != itemOutputs.end()) {
                        if (const auto* f = std::get_if<Frame>(&fit->second)) {
                            outBatch.frames.push_back(*f);
                            foundFrame = true;
                        }
                    }
                    if (!foundFrame) {
                        for (const auto& [_, ov] : itemOutputs) {
                            if (const auto* f = std::get_if<Frame>(&ov)) {
                                outBatch.frames.push_back(*f);
                                foundFrame = true;
                                break;
                            }
                        }
                    }
                    if (!foundFrame) {
                        outBatch.frames.push_back(inBatch.frames[bi]);
                    }
                }
                if (ok) {
                    outputs["frame"] = std::move(outBatch);
                }
            } else if (node.sink) {
                // Virtual sink: pass through Frame.
                auto fit = inputs.find("frame");
                if (fit == inputs.end() || !std::holds_alternative<Frame>(fit->second)) {
                    return fail("sink requires Frame input 'frame'");
                }
                outputs["frame"] = fit->second;
                ok = true;
            } else if (node.desc.typeId == "flow.async_trigger") {
                ok = executeAsyncTrigger(node, inputs, outputs, nodeErr);
            } else if (node.builtin) {
                ok = executeBuiltin(node.desc.typeId, inputs, outputs, nodeErr);
            } else if (node.plugin) {
                wasPlugin = true;
                const Frame* before = firstFrameInput(inputs);
                if (before) {
                    pluginBefore = *before;
                    hasPluginFrames = true;
                }
                ok = executePluginNode(node, inputs, outputs, nodeErr);
                if (ok && hasPluginFrames) {
                    auto fit = outputs.find("frame");
                    if (fit != outputs.end()) {
                        if (const auto* f = std::get_if<Frame>(&fit->second)) pluginAfter = *f;
                    }
                }
            } else {
                return fail("unsupported node execution kind");
            }
        } catch (const std::exception& ex) {
            ok = false;
            nodeErr = std::string("exception: ") + ex.what();
        } catch (...) {
            ok = false;
            nodeErr = "unknown exception";
        }
        state.inProgress.erase(id);
        const int64_t durUs =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();
        state.timings[id] = durUs;
        if (!ok) {
            if (nodeErr.empty()) nodeErr = "node execution failed";
            state.errors[id] = nodeErr;
            err = "node '" + id + "' (" + node.desc.typeId + "): " + nodeErr;
            return false;
        }
        {
            std::shared_ptr<const framedag_core::AudioFrame> audioFromInput;
            for (const auto& [_, v] : inputs) {
                if (const auto* f = std::get_if<Frame>(&v)) {
                    if (f->audio) { audioFromInput = f->audio; break; }
                } else if (const auto* fl = std::get_if<FrameList>(&v)) {
                    for (const auto& ff : fl->frames) {
                        if (ff.audio) { audioFromInput = ff.audio; break; }
                    }
                    if (audioFromInput) break;
                }
            }
            if (audioFromInput) {
                for (auto& [_, ov] : outputs) {
                    if (auto* f = std::get_if<Frame>(&ov)) {
                        if (!f->audio) f->audio = audioFromInput;
                    } else if (auto* fl = std::get_if<FrameList>(&ov)) {
                        for (auto& ff : fl->frames) {
                            if (!ff.audio) ff.audio = audioFromInput;
                        }
                    }
                }
            }
        }
        std::optional<PluginNodeTrace> savedTrace;
        if (wasPlugin && hasPluginFrames) {
            PluginNodeTrace tr;
            tr.nodeId = id;
            tr.nodeType = node.desc.typeId;
            for (const auto& p : node.desc.inputs) {
                if (p.type == ValueType::Frame || p.type == ValueType::FrameBatch ||
                    p.type == ValueType::Mask) {
                    continue;
                }
                auto it = inputs.find(p.name);
                if (it == inputs.end()) continue;
                json vj = valueToJson(it->second);
                if (!vj.is_null()) tr.config[p.name] = std::move(vj);
            }
            tr.beforeAnnotations = pluginBefore.annotations;
            tr.afterAnnotations = pluginAfter.annotations;
            tr.image = pluginAfter.image ? pluginAfter.image : pluginBefore.image;
            for (const char* key : {"event_policy", "eventPolicy", "emit_events"}) {
                if (node.rawInputs.contains(key)) tr.config[key] = node.rawInputs[key];
            }
            tr.frameId = pluginAfter.frameId;
            tr.timestampNs = pluginAfter.timestampNs;
            tr.streamId = pluginAfter.streamId;
            tr.durationUs = durUs;
            savedTrace = tr;
            state.traces[id] = std::move(tr);
        }
        if (state.memoCache && !memoKey.empty()) {
            state.memoCache->impl()->store(memoKey, outputs, savedTrace);
            state.nodeHashes[id] = std::move(memoKey);
        }
        state.values[id] = std::move(outputs);
        return true;
    }

    void fillDebug(const EvalState& state, std::vector<DebugNodeResult>& out) const
    {
        for (const auto& id : topoOrder) {
            auto tit = state.timings.find(id);
            auto eit = state.errors.find(id);
            if (tit == state.timings.end() && eit == state.errors.end()) continue;
            auto nit = nodes.find(id);
            if (nit == nodes.end()) continue;
            const CompiledNode& node = nit->second;
            DebugNodeResult r;
            r.nodeId = id;
            r.nodeType = node.desc.typeId;
            r.durationUs = tit == state.timings.end() ? 0 : tit->second;
            r.cached = state.cachedNodes.contains(id);
            if (eit != state.errors.end()) r.error = eit->second;
            auto vit = state.values.find(id);
            if (vit != state.values.end()) {
                for (const auto& outPortSpec : node.desc.outputs) {
                    auto vIt = vit->second.find(outPortSpec.name);
                    if (vIt == vit->second.end()) continue;
                    DebugPortResult pr;
                    pr.port = outPortSpec.name;
                    pr.type = typeName(outPortSpec.type);
                    const Value& v = vIt->second;
                    if (const auto* f = std::get_if<Frame>(&v)) {
                        pr.previewJpeg = f->image ? f->image->encodeJpeg(78) : std::vector<uint8_t>{};
                        pr.summaryJson = json{{"kind", "Frame"},
                                              {"width", f->image ? f->image->width() : 0},
                                              {"height", f->image ? f->image->height() : 0},
                                              {"pixelFormat",
                                               f->image ? pixelFormatName(f->image->format())
                                                        : ""},
                                              {"spaceId", f->space ? f->space->id : 0}}
                                               .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                            r.annotationsJson = f->annotations.dump();
                        }
                    } else if (const auto* fb = std::get_if<FrameBatch>(&v)) {
                        if (!fb->frames.empty() && fb->frames[0].image) {
                            pr.previewJpeg = fb->frames[0].image->encodeJpeg(78);
                        }
                        pr.summaryJson = json{{"kind", "FrameBatch"},
                                              {"count", fb->frames.size()}}
                                             .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                            if (!fb->frames.empty()) {
                                r.annotationsJson = fb->frames[0].annotations.dump();
                            }
                        }
                    } else if (const auto* fl = std::get_if<FrameList>(&v)) {
                        if (!fl->frames.empty() && fl->frames[0].image) {
                            pr.previewJpeg = fl->frames[0].image->encodeJpeg(78);
                        } else {
                            pr.previewJpeg = {};
                        }
                        json names = json::array();
                        for (const auto& f : fl->frames) names.push_back(f.name);
                        pr.summaryJson = json{{"kind", "FrameList"}, {"count", fl->frames.size()},
                                              {"names", names}}
                                             .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                            if (!fl->frames.empty()) {
                                r.annotationsJson = fl->frames[0].annotations.dump();
                            }
                        }
                    } else if (const auto* m = std::get_if<Mask>(&v)) {
                        pr.previewJpeg = m->image ? m->image->encodeJpeg(78)
                                                  : std::vector<uint8_t>{};
                        pr.summaryJson = json{{"kind", "Mask"},
                                              {"width", m->image ? m->image->width() : 0},
                                              {"height", m->image ? m->image->height() : 0},
                                              {"spaceId", m->space ? m->space->id : 0}}
                                               .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                        }
                    } else if (const auto* vd = std::get_if<VisualData>(&v)) {
                        json preview = json::array();
                        if (vd->items.is_array()) {
                            for (size_t k = 0; k < vd->items.size() && k < 20; ++k) {
                                preview.push_back(vd->items[k]);
                            }
                        }
                        pr.summaryJson = json{{"kind", typeName(vd->kind)},
                                              {"count", vd->items.is_array() ? vd->items.size() : 0},
                                              {"items", std::move(preview)}}
                                             .dump();
                    } else if (const auto* d = std::get_if<double>(&v)) {
                        pr.summaryJson = json{{"kind", "Float"}, {"value", *d}}.dump();
                    } else if (const auto* i = std::get_if<int64_t>(&v)) {
                        pr.summaryJson = json{{"kind", "Int"}, {"value", *i}}.dump();
                    } else if (const auto* b = std::get_if<bool>(&v)) {
                        pr.summaryJson = json{{"kind", "Bool"}, {"value", *b}}.dump();
                    } else if (const auto* s = std::get_if<std::string>(&v)) {
                        pr.summaryJson = json{{"kind", "String"}, {"value", *s}}.dump();
                    } else if (const auto* jv = std::get_if<json>(&v)) {
                        pr.summaryJson = json{{"kind", "Json"}, {"value", *jv}}.dump();
                    } else if (const auto* c = std::get_if<Color>(&v)) {
                        pr.summaryJson = json{{"kind", "Color"}, {"value", colorToJson(*c)}}.dump();
                    } else if (const auto* t = std::get_if<Transform2D>(&v)) {
                        pr.summaryJson = json{{"kind", "Transform2D"},
                                              {"value", transformToJson(*t)}}
                                               .dump();
                    }
                    r.ports.push_back(std::move(pr));
                }
            }
            out.push_back(std::move(r));
        }
    }
};


const char* typeName(ValueType type)
{
    switch (type) {
        case ValueType::Frame: return "Frame";
        case ValueType::FrameBatch: return "FrameBatch";
        case ValueType::Mask: return "Mask";
        case ValueType::Detections: return "Detections";
        case ValueType::Classifications: return "Classifications";
        case ValueType::Keypoints: return "Keypoints";
        case ValueType::Polygons: return "Polygons";
        case ValueType::EventList: return "EventList";
        case ValueType::Float: return "Float";
        case ValueType::Int: return "Int";
        case ValueType::Bool: return "Bool";
        case ValueType::String: return "String";
        case ValueType::Enum: return "Enum";
        case ValueType::Color: return "Color";
        case ValueType::Transform2D: return "Transform2D";
        case ValueType::Json: return "Json";
    }
    return "Unknown";
}

const std::vector<NodeDescriptor>& builtInDescriptors()
{
    static const std::vector<NodeDescriptor> descs = buildDescriptors();
    return descs;
}

const NodeDescriptor* findBuiltInDescriptor(std::string_view typeId)
{
    for (const auto& d : builtInDescriptors()) {
        if (d.typeId == typeId) return &d;
    }
    return nullptr;
}

const NodeDescriptor* findDescriptorForPortLookup(std::string_view typeId)
{
    return findBuiltInDescriptor(typeId);
}


namespace {

// ---------------------------------------------------------------------------
// Node group expansion
//
// A group is a reusable subgraph stored in DAG.top_level.groups:
//   "groups": {
//     "crop_gray": {
//       "name": "Crop & Grayscale",
//       "inputs":  [{"name":"frame","type":"Frame","required":true,"target":"crop:frame"}],
//       "outputs": [{"name":"frame","type":"Frame","source":"gray:frame"}],
//       "nodes": [...], "edges": [...]
//     }
//   }
// Instances use type "group.<name>". Groups are flattened at compile time;
// nested groups are supported and recursive definitions are rejected.
// ---------------------------------------------------------------------------

struct GroupEndpoint {
    std::string node;
    std::string port;
};

struct GroupNodeIface {
    bool isGroup = false;
    std::string flatNode;
    std::unordered_map<std::string, GroupEndpoint> inputs;
    std::unordered_map<std::string, GroupEndpoint> outputs;
};

struct FlatGraph {
    std::vector<json> nodes;
    std::vector<json> edges;
    std::unordered_map<std::string, size_t> nodeIndex;
};

bool splitRef(const std::string& ref, std::string& node, std::string& port)
{
    const size_t colon = ref.find(':');
    if (colon == std::string::npos) {
        node = ref;
        port = "frame";
        return !node.empty();
    }
    node = ref.substr(0, colon);
    port = ref.substr(colon + 1);
    return !node.empty() && !port.empty();
}

bool addFlatNode(FlatGraph& g, json node, std::string& err)
{
    if (!node.is_object() || !node.contains("id") || !node["id"].is_string()) {
        err = "flattened node is missing string id";
        return false;
    }
    const std::string id = node["id"].get<std::string>();
    if (g.nodeIndex.contains(id)) {
        err = "duplicate flattened node id '" + id + "' (check group/node ids)";
        return false;
    }
    g.nodeIndex[id] = g.nodes.size();
    g.nodes.push_back(std::move(node));
    return true;
}

bool applyGroupLiteral(FlatGraph& g,
                       const GroupEndpoint& target,
                       const json& value,
                       std::string& err)
{
    auto it = g.nodeIndex.find(target.node);
    if (it == g.nodeIndex.end()) {
        err = "group input target node '" + target.node + "' not found";
        return false;
    }
    json& node = g.nodes[it->second];
    if (!node.contains("inputs") || !node["inputs"].is_object()) {
        node["inputs"] = json::object();
    }
    node["inputs"][target.port] = value;
    return true;
}

bool resolveLocalEndpoint(const std::unordered_map<std::string, GroupNodeIface>& localIfaces,
                          const std::string& nodeId,
                          const std::string& port,
                          bool inputSide,
                          GroupEndpoint& out,
                          std::string& err)
{
    auto it = localIfaces.find(nodeId);
    if (it == localIfaces.end()) {
        err = "group references unknown internal node '" + nodeId + "'";
        return false;
    }
    const GroupNodeIface& iface = it->second;
    if (!iface.isGroup) {
        out.node = iface.flatNode;
        out.port = port;
        return true;
    }
    const auto& map = inputSide ? iface.inputs : iface.outputs;
    auto pit = map.find(port);
    if (pit == map.end()) {
        err = std::string("group ") + (inputSide ? "input" : "output") +
              " port '" + port + "' is not exposed by nested group";
        return false;
    }
    out = pit->second;
    return true;
}

bool expandGraphBody(const json& nodes,
                     const json& edges,
                     const std::string& prefix,
                     const json& groups,
                     std::vector<std::string> activeGroups,
                     FlatGraph& out,
                     std::unordered_map<std::string, GroupNodeIface>& localIfaces,
                     std::string& err);

bool expandGroupInstance(const std::string& groupName,
                         const std::string& prefix,
                         const json& groups,
                         std::vector<std::string> activeGroups,
                         FlatGraph& out,
                         GroupNodeIface& iface,
                         std::string& err)
{
    if (!groups.is_object() || !groups.contains(groupName) || !groups[groupName].is_object()) {
        err = "node group '" + groupName + "' is not defined";
        return false;
    }
    if (std::find(activeGroups.begin(), activeGroups.end(), groupName) != activeGroups.end()) {
        err = "recursive node group definition detected: " + groupName;
        return false;
    }
    if (activeGroups.size() > 16) {
        err = "node group nesting too deep";
        return false;
    }
    activeGroups.push_back(groupName);
    const json& def = groups[groupName];
    const json defNodes = def.contains("nodes") && def["nodes"].is_array()
                              ? def["nodes"]
                              : json::array();
    const json defEdges = def.contains("edges") && def["edges"].is_array()
                              ? def["edges"]
                              : json::array();
    std::unordered_map<std::string, GroupNodeIface> innerIfaces;
    if (!expandGraphBody(defNodes, defEdges, prefix, groups, activeGroups, out,
                         innerIfaces, err)) {
        return false;
    }

    iface.isGroup = true;
    iface.flatNode.clear();
    iface.inputs.clear();
    iface.outputs.clear();

    const json defInputs = def.contains("inputs") && def["inputs"].is_array()
                               ? def["inputs"]
                               : json::array();
    for (const auto& in : defInputs) {
        if (!in.is_object() || !in.contains("name") || !in["name"].is_string() ||
            !in.contains("target") || !in["target"].is_string()) {
            err = "node group '" + groupName + "' input needs string name and target";
            return false;
        }
        const std::string name = in["name"].get<std::string>();
        std::string targetNode, targetPort;
        if (!splitRef(in["target"].get<std::string>(), targetNode, targetPort)) {
            err = "node group '" + groupName + "' input '" + name + "' has invalid target";
            return false;
        }
        GroupEndpoint ep;
        if (!resolveLocalEndpoint(innerIfaces, targetNode, targetPort, true, ep, err)) {
            err = "node group '" + groupName + "' input '" + name + "': " + err;
            return false;
        }
        if (iface.inputs.contains(name)) {
            err = "node group '" + groupName + "' has duplicate input '" + name + "'";
            return false;
        }
        iface.inputs[name] = std::move(ep);
    }

    const json defOutputs = def.contains("outputs") && def["outputs"].is_array()
                                ? def["outputs"]
                                : json::array();
    for (const auto& outp : defOutputs) {
        if (!outp.is_object() || !outp.contains("name") || !outp["name"].is_string() ||
            !outp.contains("source") || !outp["source"].is_string()) {
            err = "node group '" + groupName + "' output needs string name and source";
            return false;
        }
        const std::string name = outp["name"].get<std::string>();
        std::string srcNode, srcPort;
        if (!splitRef(outp["source"].get<std::string>(), srcNode, srcPort)) {
            err = "node group '" + groupName + "' output '" + name + "' has invalid source";
            return false;
        }
        GroupEndpoint ep;
        if (!resolveLocalEndpoint(innerIfaces, srcNode, srcPort, false, ep, err)) {
            err = "node group '" + groupName + "' output '" + name + "': " + err;
            return false;
        }
        if (iface.outputs.contains(name)) {
            err = "node group '" + groupName + "' has duplicate output '" + name + "'";
            return false;
        }
        iface.outputs[name] = std::move(ep);
    }
    return true;
}

bool expandGraphBody(const json& nodes,
                     const json& edges,
                     const std::string& prefix,
                     const json& groups,
                     std::vector<std::string> activeGroups,
                     FlatGraph& out,
                     std::unordered_map<std::string, GroupNodeIface>& localIfaces,
                     std::string& err)
{
    if (!nodes.is_array()) {
        err = "graph nodes must be an array";
        return false;
    }
    for (const auto& node : nodes) {
        if (!node.is_object() || !node.contains("id") || !node["id"].is_string() ||
            !node.contains("type") || !node["type"].is_string()) {
            err = "every node needs string id and type";
            return false;
        }
        const std::string localId = node["id"].get<std::string>();
        const std::string type = node["type"].get<std::string>();
        if (localIfaces.contains(localId)) {
            err = "duplicate node id in group: " + localId;
            return false;
        }
        if (type.rfind("group.", 0) == 0) {
            const std::string groupName = type.substr(6);
            GroupNodeIface iface;
            if (!expandGroupInstance(groupName, prefix + localId + "/", groups,
                                     activeGroups, out, iface, err)) {
                return false;
            }
            if (node.contains("inputs")) {
                if (!node["inputs"].is_object()) {
                    err = "group node '" + localId + "' inputs must be an object";
                    return false;
                }
                for (const auto& [key, value] : node["inputs"].items()) {
                    auto pit = iface.inputs.find(key);
                    if (pit == iface.inputs.end()) {
                        err = "group node '" + localId + "' has unknown input '" + key + "'";
                        return false;
                    }
                    if (!applyGroupLiteral(out, pit->second, value, err)) return false;
                }
            }
            localIfaces[localId] = std::move(iface);
        } else {
            json flatNode = node;
            const std::string flatId = prefix + localId;
            flatNode["id"] = flatId;
            if (!addFlatNode(out, std::move(flatNode), err)) return false;
            GroupNodeIface iface;
            iface.isGroup = false;
            iface.flatNode = flatId;
            localIfaces[localId] = std::move(iface);
        }
    }

    if (!edges.is_null()) {
        if (!edges.is_array()) {
            err = "graph edges must be an array";
            return false;
        }
        for (const auto& edge : edges) {
            if (!edge.is_object() || !edge.contains("from") || !edge["from"].is_string() ||
                !edge.contains("to") || !edge["to"].is_string()) {
                err = "every edge needs string from and to";
                return false;
            }
            std::string fromNode, fromPort, toNode, toPort;
            if (!splitRef(edge["from"].get<std::string>(), fromNode, fromPort) ||
                !splitRef(edge["to"].get<std::string>(), toNode, toPort)) {
                err = "invalid edge endpoint";
                return false;
            }
            GroupEndpoint src, dst;
            if (!resolveLocalEndpoint(localIfaces, fromNode, fromPort, false, src, err) ||
                !resolveLocalEndpoint(localIfaces, toNode, toPort, true, dst, err)) {
                return false;
            }
            out.edges.push_back(json{{"from", src.node + ":" + src.port},
                                     {"to", dst.node + ":" + dst.port}});
        }
    }
    return true;
}

bool expandGroupsToDag(const json& dag, json& flatDag, std::string& err)
{
    if (!dag.is_object()) {
        err = "DAG must be an object";
        return false;
    }
    if (!dag.contains("groups") || dag["groups"].is_null() ||
        (dag["groups"].is_object() && dag["groups"].empty())) {
        flatDag = dag;
        return true;
    }
    if (!dag["groups"].is_object()) {
        err = "field 'groups' must be an object";
        return false;
    }
    FlatGraph flat;
    std::unordered_map<std::string, GroupNodeIface> topIfaces;
    const json topEdges = dag.contains("edges") ? dag["edges"] : json::array();
    if (!expandGraphBody(dag["nodes"], topEdges, "", dag["groups"], {}, flat, topIfaces, err)) {
        return false;
    }
    flatDag = dag;
    flatDag["nodes"] = std::move(flat.nodes);
    flatDag["edges"] = std::move(flat.edges);
    flatDag.erase("groups");
    return true;
}

} // namespace

GraphRuntime::GraphRuntime() : m_impl(std::make_unique<Impl>()) {}
GraphRuntime::~GraphRuntime() = default;

bool GraphRuntime::isCompiled() const noexcept
{
    return m_impl && !m_impl->nodes.empty();
}

bool GraphRuntime::compile(const json& dag,
                           const std::unordered_map<std::string, std::string>& modelPaths,
                           framedag_core::PluginLoader* plugins,
                           std::string& errorOut)
{
    auto nextOwner = std::make_unique<Impl>();
    Impl& next = *nextOwner;
    json flattened;
    if (!expandGroupsToDag(dag, flattened, errorOut)) {
        return false;
    }
    framedag_core::DagSpec spec;
    if (!framedag_core::DagSpec::parseAndValidate(flattened, spec, errorOut)) {
        return false;
    }

    // Materialize bundled Python custom operators to a private directory so
    // python.custom_op nodes can load them without any external file sync.
    std::unordered_map<std::string, std::string> bundledCustomOps;
    if (flattened.contains("custom_operators") && flattened["custom_operators"].is_array()) {
        const auto baseDir = std::filesystem::temp_directory_path();
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto dir = baseDir / ("framedag_custom_ops_" + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            errorOut = "failed to create custom operator directory: " + ec.message();
            return false;
        }
        nextOwner->customOperatorDir = dir.string();
        size_t fileIdx = 0;
        for (const auto& item : flattened["custom_operators"]) {
            if (!item.is_object() || !item.contains("name") || !item["name"].is_string() ||
                !item.contains("source") || !item["source"].is_string()) {
                errorOut = "custom_operators entries require string name and source";
                return false;
            }
            const std::string name = item["name"].get<std::string>();
            if (name.empty() || !std::regex_match(name, std::regex("^[A-Za-z_][A-Za-z0-9_.-]{0,63}$"))) {
                errorOut = "invalid custom operator name '" + name + "'";
                return false;
            }
            const auto file = dir / ("custom_op_" + std::to_string(fileIdx++) + ".py");
            std::ofstream ofs(file, std::ios::binary);
            if (!ofs) {
                errorOut = "failed to write custom operator file";
                return false;
            }
            ofs << item["source"].get<std::string>();
            ofs.close();
            if (!ofs) {
                errorOut = "failed to write custom operator file";
                return false;
            }
            bundledCustomOps[name] = item["source"].get<std::string>();
        }
    }

    for (const auto& n : spec.nodes) {
        CompiledNode cn;
        cn.id = n.id;
        cn.rawInputs = n.inputs.is_object() ? n.inputs : json::object();
        if (!bundledCustomOps.empty() && n.type.rfind("python.", 0) == 0 &&
            cn.rawInputs.contains("operator") && cn.rawInputs["operator"].is_string()) {
            const std::string opName = cn.rawInputs["operator"].get<std::string>();
            if (bundledCustomOps.contains(opName)) {
                cn.rawInputs["operator_dir"] = nextOwner->customOperatorDir;
            }
        }

        if (const auto* d = findBuiltInDescriptor(n.type)) {
            cn.desc = *d;
            cn.builtin = true;
            if (n.type.starts_with("source.")) cn.source = true;
            if (n.type == "sink.whip_preview" || n.type == "sink.event") {
                cn.sink = true;
                cn.root = true;
            }
        } else {
            const FrameDAGNodeDescriptor* pd =
                plugins ? plugins->findOperator(n.type) : nullptr;
            if (!pd) {
                errorOut = "unknown node type '" + n.type + "' (node '" + n.id + "')";
                return false;
            }
            if (!descriptorFromPlugin(pd, cn.desc, errorOut)) return false;
            cn.desc.typeId = n.type;
            cn.plugin = true;
            if (n.type.starts_with("sink.")) cn.root = true;
            auto op = std::make_unique<PluginOperator>();
            op->desc = pd;
            op->handle = pd->create ? pd->create(pd) : nullptr;
            if (!op->handle) {
                errorOut = "failed to instantiate plugin operator '" + n.type + "'";
                return false;
            }
            cn.pluginOp = std::move(op);
        }
        next.nodes[cn.id] = std::move(cn);
    }

    // Pre-parse edges (node existence is validated by DagSpec).
    std::vector<std::tuple<std::string, std::string, std::string, std::string>> edgeList;
    for (const auto& e : spec.edges) {
        auto fromIt = next.nodes.find(e.fromNode);
        auto toIt = next.nodes.find(e.toNode);
        if (fromIt == next.nodes.end() || toIt == next.nodes.end()) {
            errorOut = "edge references unknown node";
            return false;
        }
        std::string fromPort = e.fromPort;
        std::string toPort = e.toPort;
        // DagSpec defaults omitted ports to "frame"; for typed nodes with a
        // different first port name we allow the default only when "frame"
        // exists, otherwise fall back to the first declared port.
        bool fromHas = false;
        for (const auto& p : fromIt->second.desc.outputs) {
            if (p.name == fromPort) fromHas = true;
        }
        if (!fromHas && fromIt->second.desc.outputs.size() == 1) {
            fromPort = fromIt->second.desc.outputs.front().name;
        }
        bool toHas = false;
        for (const auto& p : toIt->second.desc.inputs) {
            if (p.name == toPort) toHas = true;
        }
        if (!toHas && toIt->second.desc.inputs.size() == 1) {
            toPort = toIt->second.desc.inputs.front().name;
        }
        if (!fromHas) {
            bool exists = false;
            for (const auto& p : fromIt->second.desc.outputs) {
                if (p.name == fromPort) exists = true;
            }
            if (!exists) {
                errorOut = "edge from node '" + e.fromNode + "' references unknown output port '" +
                           e.fromPort + "'";
                return false;
            }
        }
        if (!toHas) {
            bool exists = false;
            for (const auto& p : toIt->second.desc.inputs) {
                if (p.name == toPort) exists = true;
            }
            if (!exists) {
                errorOut = "edge to node '" + e.toNode + "' references unknown input port '" +
                           e.toPort + "'";
                return false;
            }
        }
        edgeList.emplace_back(e.fromNode, fromPort, e.toNode, toPort);
    }

    // Resolve incoming edges and type-check.
    for (const auto& [fromNode, fromPort, toNode, toPort] : edgeList) {
        auto& target = next.nodes[toNode];
        const auto& source = next.nodes[fromNode];
        const PortSpec* srcPort = nullptr;
        const PortSpec* dstPort = nullptr;
        for (const auto& p : source.desc.outputs) {
            if (p.name == fromPort) srcPort = &p;
        }
        for (const auto& p : target.desc.inputs) {
            if (p.name == toPort) dstPort = &p;
        }
        if (!srcPort || !dstPort) {
            errorOut = "internal port resolution error";
            return false;
        }
        const bool hasExisting = target.incoming.contains(toPort) &&
                                 !target.incoming[toPort].empty();
        if (hasExisting && !dstPort->variadic) {
            errorOut = "input port '" + toNode + ":" + toPort +
                       "' has more than one incoming edge";
            return false;
        }
        if (!canWiden(srcPort->type, dstPort->type)) {
            errorOut = "type mismatch: " + fromNode + ":" + fromPort + " (" + typeName(srcPort->type) +
                       ") cannot connect to " + toNode + ":" + toPort + " (" +
                       typeName(dstPort->type) + ")";
            return false;
        }
        if (dstPort->variadic && srcPort->type != ValueType::Frame &&
            srcPort->type != ValueType::FrameBatch) {
            errorOut = "variadic input '" + toNode + ":" + toPort +
                       "' currently supports Frame/FrameBatch values only";
            return false;
        }
        if (srcPort->variadic && !dstPort->variadic) {
            errorOut = "variadic output " + fromNode + ":" + fromPort +
                       " requires a variadic Frame input";
            return false;
        }
        target.incoming[toPort].push_back(IncomingEdge{fromNode, fromPort});
    }

    // Resolve literals / defaults / required inputs.
    for (auto& [id, node] : next.nodes) {
        std::unordered_set<std::string> inputNames;
        for (const auto& p : node.desc.inputs) inputNames.insert(p.name);
        for (const auto& [key, val] : node.rawInputs.items()) {
            if (node.plugin &&
                (key == "event_policy" || key == "eventPolicy" || key == "emit_events")) {
                continue;
            }
            if (!inputNames.contains(key)) {
                errorOut = "node '" + id + "' (" + node.desc.typeId + ") has unknown input '" +
                           key + "'";
                return false;
            }
        }
        for (const auto& p : node.desc.inputs) {
            if (node.incoming.contains(p.name) && !node.incoming[p.name].empty()) {
                if (node.rawInputs.contains(p.name)) {
                    errorOut = "node '" + id + "' input '" + p.name +
                               "' cannot have both an edge and a literal value";
                    return false;
                }
                continue;
            }
            Value v;
            std::string lerr;
            if (node.rawInputs.contains(p.name)) {
                if (!p.literal) {
                    errorOut = "node '" + id + "' input '" + p.name + "' is not a literal input";
                    return false;
                }
                if (!literalToValue(p, node.rawInputs[p.name], v, lerr)) {
                    errorOut = "node '" + id + "': " + lerr;
                    return false;
                }
                node.literals[p.name] = std::move(v);
            } else if (!p.defaultValue.is_null()) {
                if (!literalToValue(p, p.defaultValue, v, lerr)) {
                    errorOut = "node '" + id + "' default for '" + p.name + "': " + lerr;
                    return false;
                }
                node.literals[p.name] = std::move(v);
            } else if (p.required) {
                errorOut = "node '" + id + "' missing required input '" + p.name + "'";
                return false;
            }
        }
    }
    if (!errorOut.empty()) return false;

    // Plugin instances are configured from their literal/default input values.
    // Dynamic input edges are applied by the adapter when process() sees them.
    for (auto& [id, node] : next.nodes) {
        if (!node.plugin) continue;
        resolvePluginModelPath(node, modelPaths);
        const json cfg = buildLiteralConfig(node);
        const std::string cfgStr = cfg.dump();
        auto* pd = node.pluginOp ? node.pluginOp->desc : nullptr;
        if (pd && pd->configure) {
            char errBuf[512] = {};
            if (pd->configure(node.pluginOp->handle, cfgStr.c_str(), errBuf, sizeof(errBuf)) != 0) {
                errorOut = "failed to configure node '" + id + "' (" + node.desc.typeId + "): " +
                           (errBuf[0] ? std::string(errBuf) : "unknown error");
                return false;
            }
        }
    }

    // Roots: explicit sink.* nodes if present, otherwise graph leaves.
    // Keep topological order so primary output selection is deterministic.
    for (const auto& id : spec.topoOrder) {
        auto nit = next.nodes.find(id);
        if (nit != next.nodes.end() &&
            (nit->second.sink || nit->second.desc.typeId.starts_with("sink."))) {
            next.roots.push_back(id);
        }
    }
    if (next.roots.empty()) {
        std::unordered_set<std::string> hasOutgoing;
        for (const auto& [f, fp, t, tp] : edgeList) hasOutgoing.insert(f);
        for (const auto& id : spec.topoOrder) {
            if (!hasOutgoing.contains(id)) next.roots.push_back(id);
        }
    }
    if (next.roots.empty()) {
        errorOut = "graph has no active output/sink node";
        return false;
    }
    next.topoOrder = spec.topoOrder;

    m_impl = std::move(nextOwner);
    return true;
}

bool GraphRuntime::execute(framedag_core::FramePacket& packet,
                           std::vector<DebugNodeResult>* debugOut,
                           std::string& errorOut)
{
    return execute(packet, debugOut, nullptr, nullptr, errorOut);
}

bool GraphRuntime::execute(framedag_core::FramePacket& packet,
                           std::vector<DebugNodeResult>* debugOut,
                           std::vector<PluginNodeTrace>* pluginTracesOut,
                           std::string& errorOut)
{
    return execute(packet, debugOut, pluginTracesOut, nullptr, errorOut);
}

bool GraphRuntime::execute(framedag_core::FramePacket& packet,
                           std::vector<DebugNodeResult>* debugOut,
                           std::vector<PluginNodeTrace>* pluginTracesOut,
                           DebugMemoCache* memoCache,
                           std::string& errorOut)
{
    std::lock_guard<std::mutex> lock(m_impl->execMutex);
    if (m_impl->nodes.empty()) {
        errorOut = "graph runtime is not compiled";
        return false;
    }
    std::vector<Frame> externalFrames;
    auto addExternal = [&](const framedag_core::ImageBuffer& image,
                           const json& annotations,
                           const std::string& name,
                           const std::string& streamId,
                           uint64_t frameId,
                           int64_t timestampNs,
                           std::shared_ptr<const framedag_core::AudioFrame> audio) {
        Frame f;
        f.image = std::make_shared<framedag_core::ImageBuffer>(image);
        f.annotations = annotations.is_object() ? annotations : json::object();
        f.space = makeSpace(f.image->width(), f.image->height());
        f.name = name.empty() ? "frame" : name;
        f.streamId = streamId;
        f.frameId = static_cast<int64_t>(frameId);
        f.timestampNs = timestampNs;
        f.audio = std::move(audio);
        externalFrames.push_back(std::move(f));
    };
    if (packet.inputs.empty()) {
        addExternal(packet.image, packet.annotations, "frame", packet.streamId,
                    packet.frameId, packet.timestampNs, packet.audio);
    } else {
        for (size_t i = 0; i < packet.inputs.size(); ++i) {
            const auto& fi = packet.inputs[i];
            addExternal(fi.image, fi.annotations, fi.name,
                        fi.streamId.empty() ? packet.streamId : fi.streamId,
                        fi.frameId > 0 ? fi.frameId : packet.frameId,
                        fi.timestampNs != 0 ? fi.timestampNs : packet.timestampNs,
                        i == 0 ? packet.audio
                               : std::shared_ptr<const framedag_core::AudioFrame>());
        }
    }
    if (externalFrames.empty() || !externalFrames.front().image ||
        externalFrames.front().image->empty()) {
        errorOut = "graph input frame is empty";
        return false;
    }

    EvalState state;
    state.external = &externalFrames.front();
    state.externalFrames = &externalFrames;
    state.memoCache = memoCache;
    for (const auto& root : m_impl->roots) {
        std::string e;
        if (!m_impl->evalNode(root, state, e)) {
            errorOut = e;
            if (debugOut) {
                debugOut->clear();
                m_impl->fillDebug(state, *debugOut);
            }
            return false;
        }
    }

    // Select the primary Frame output: last root Frame, else last evaluated
    // node in reverse topological order with a Frame output.
    std::optional<Frame> primary;
    for (auto it = m_impl->roots.rbegin(); it != m_impl->roots.rend(); ++it) {
        auto vit = state.values.find(*it);
        if (vit == state.values.end()) continue;
        for (const auto& p : m_impl->nodes[*it].desc.outputs) {
            if (p.type != ValueType::Frame) continue;
            auto v = vit->second.find(p.name);
            if (v != vit->second.end() && std::holds_alternative<Frame>(v->second)) {
                primary = std::get<Frame>(v->second);
                break;
            }
        }
        if (primary) break;
    }
    if (!primary) {
        for (auto it = m_impl->topoOrder.rbegin(); it != m_impl->topoOrder.rend(); ++it) {
            auto vit = state.values.find(*it);
            if (vit == state.values.end()) continue;
            for (const auto& p : m_impl->nodes[*it].desc.outputs) {
                if (p.type != ValueType::Frame) continue;
                auto v = vit->second.find(p.name);
                if (v != vit->second.end() && std::holds_alternative<Frame>(v->second)) {
                    primary = std::get<Frame>(v->second);
                    break;
                }
            }
            if (primary) break;
        }
    }
    if (!primary || !primary->image || primary->image->empty()) {
        errorOut = "graph produced no Frame output";
        if (debugOut) {
            debugOut->clear();
            m_impl->fillDebug(state, *debugOut);
        }
        return false;
    }

    json timings = json::object();
    for (const auto& id : m_impl->topoOrder) {
        auto t = state.timings.find(id);
        if (t != state.timings.end()) timings[id] = t->second;
    }
    packet.image = *primary->image;
    packet.annotations = primary->annotations;
    if (!packet.annotations.is_object()) packet.annotations = json::object();
    packet.annotations["node_timings_us"] = timings;
    if (!packet.inputs.empty()) {
        packet.inputs[0].image = packet.image;
        packet.inputs[0].annotations = packet.annotations;
    }
    if (debugOut) {
        debugOut->clear();
        m_impl->fillDebug(state, *debugOut);
    }
    if (pluginTracesOut) {
        pluginTracesOut->clear();
        for (const auto& id : m_impl->topoOrder) {
            auto it = state.traces.find(id);
            if (it != state.traces.end()) pluginTracesOut->push_back(it->second);
        }
    }
    return true;
}

bool GraphRuntime::updateNodeConfig(const std::string& nodeId,
                                    const std::string& patchJson,
                                    std::string& errorOut)
{
    std::lock_guard<std::mutex> lock(m_impl->execMutex);
    auto it = m_impl->nodes.find(nodeId);
    if (it == m_impl->nodes.end()) {
        errorOut = "Node not found: " + nodeId;
        return false;
    }
    auto patch = json::parse(patchJson, nullptr, false);
    if (patch.is_discarded() || !patch.is_object()) {
        errorOut = "Invalid patch JSON";
        return false;
    }
    CompiledNode& node = it->second;
    // Validate all patched inputs first.
    std::unordered_map<std::string, Value> updates;
    for (const auto& [key, value] : patch.items()) {
        const PortSpec* portSpec = nullptr;
        for (const auto& p : node.desc.inputs) {
            if (p.name == key) portSpec = &p;
        }
        if (!portSpec) {
            errorOut = "Unknown input '" + key + "' on node '" + nodeId + "'";
            return false;
        }
        if (node.incoming.contains(key) && !node.incoming[key].empty()) {
            errorOut = "Input '" + key + "' is connected by an edge and cannot be hot-updated";
            return false;
        }
        if (!portSpec->literal) {
            errorOut = "Input '" + key + "' is not a literal input";
            return false;
        }
        Value v;
        std::string lerr;
        if (!literalToValue(*portSpec, value, v, lerr)) {
            errorOut = lerr;
            return false;
        }
        updates[key] = std::move(v);
    }
    if (updates.empty()) return true;

    auto oldLiterals = node.literals;
    for (auto& [k, v] : updates) node.literals[k] = v;

    if (node.plugin) {
        if (!node.pluginOp || !node.pluginOp->desc) {
            node.literals = std::move(oldLiterals);
            errorOut = "Plugin node is not initialized";
            return false;
        }
        const json cfg = buildLiteralConfig(node);
        const std::string cfgStr = cfg.dump();
        char errBuf[512] = {};
        const auto* desc = node.pluginOp->desc;
        int rc = -1;
        if (desc->hot_update) {
            rc = desc->hot_update(node.pluginOp->handle, cfgStr.c_str(), errBuf, sizeof(errBuf));
        } else if (desc->configure) {
            rc = desc->configure(node.pluginOp->handle, cfgStr.c_str(), errBuf, sizeof(errBuf));
        }
        if (rc != 0) {
            node.literals = std::move(oldLiterals);
            errorOut = errBuf[0] ? std::string(errBuf) : "hot_update failed";
            return false;
        }
        return true;
    }
    return true;
}

} // namespace framedag_engine::typed_graph
