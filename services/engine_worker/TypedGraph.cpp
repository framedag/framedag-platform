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
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <string_view>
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

using Value = std::variant<Frame, Mask, double, int64_t, bool, std::string, Color, Transform2D>;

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

std::shared_ptr<const framedag_core::ImageBuffer> cloneImageBuffer(
    const framedag_core::ImageBuffer& src)
{
    if (src.empty()) return nullptr;
    if (src.format() == FRAMEDAG_PIX_FLOAT32_CHW || src.format() == FRAMEDAG_PIX_NV12 ||
        src.format() == FRAMEDAG_PIX_I420) {
        auto out = std::make_shared<framedag_core::ImageBuffer>(
            framedag_core::ImageBuffer::fromCvMatCopy(src.toCvMatBgrClone(), FRAMEDAG_PIX_BGR8));
        return out->empty() ? nullptr : out;
    }
    auto out = framedag_core::ImageBuffer::allocateCpu(src.width(), src.height(), src.format());
    if (out.empty()) return nullptr;
    const size_t rowBytes =
        static_cast<size_t>(src.width()) * static_cast<size_t>(src.channels());
    for (int y = 0; y < src.height(); ++y) {
        std::memcpy(out.data() + static_cast<size_t>(y) * static_cast<size_t>(out.stride()),
                    src.data() + static_cast<size_t>(y) * static_cast<size_t>(src.stride()),
                    rowBytes);
    }
    return std::make_shared<framedag_core::ImageBuffer>(std::move(out));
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
              json ui = json::object())
{
    PortSpec p;
    p.name = std::move(name);
    p.label = std::move(label);
    p.type = type;
    p.required = required;
    p.literal = literal;
    p.defaultValue = std::move(defaultValue);
    p.valueSchema = std::move(valueSchema);
    p.ui = std::move(ui);
    return p;
}

PortSpec outPort(std::string name, std::string label, ValueType type)
{
    return port(std::move(name), std::move(label), type, false, false);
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
    auto frameIn = [] { return port("frame", "图像帧", ValueType::Frame, true, false); };
    auto maskOut = [] { return outPort("mask", "Mask", ValueType::Mask); };
    auto transformOut = [] { return outPort("transform", "变换矩阵", ValueType::Transform2D); };

    // ---- color / tone -----------------------------------------------------
    d.push_back(descriptor(
        "image.exposure", "曝光补偿", "image.color",
        "线性光空间按 EV 调整曝光（sRGB 解码 -> 增益 -> 编码）", "none",
        {frameIn(),
         port("ev", "曝光 EV", ValueType::Float, false, true, 0.0,
              numSchema(-10.0, 10.0), sliderUi(0.1, "EV"))},
        {outPort("frame", "图像帧", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.grayscale", "灰度处理", "image.color",
        "彩色图转单通道灰度，可选 Rec.601 / Rec.709 / 平均权重", "none",
        {frameIn(),
         port("weights", "灰度权重", ValueType::Enum, false, true, "rec601",
              enumSchema({"rec601", "rec709", "average"}),
              json{{"widget", "select"}})},
        {outPort("frame", "图像帧", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.channel_extract", "颜色通道提取", "image.color",
        "按像素格式语义提取 R/G/B/灰度通道输出单通道帧", "none",
        {frameIn(),
         port("channel", "提取通道", ValueType::Enum, false, true, "R",
              enumSchema({"R", "G", "B", "GRAY"}),
              json{{"widget", "select"}})},
        {outPort("frame", "图像帧", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.convert", "像素格式转换", "image.color",
        "在 BGR8 / RGB8 / GRAY8 之间显式转换像素格式", "none",
        {frameIn(),
         port("format", "目标格式", ValueType::Enum, false, true, "bgr8",
              enumSchema({"bgr8", "rgb8", "gray8"}),
              json{{"widget", "select"}})},
        {outPort("frame", "图像帧", ValueType::Frame)}));

    // ---- geometry ---------------------------------------------------------
    d.push_back(descriptor(
        "image.resize", "缩放", "image.geometry",
        "缩放图像，支持拉伸/适配/填充模式，并同步变换 annotations 与可选 Mask", "transform",
        {frameIn(),
         port("width", "目标宽度", ValueType::Int, true, true, 640, intSchema(1, 16384)),
         port("height", "目标高度", ValueType::Int, true, true, 480, intSchema(1, 16384)),
         port("mode", "缩放模式", ValueType::Enum, false, true, "stretch",
              enumSchema({"stretch", "fit", "fill"}), json{{"widget", "select"}}),
         port("interpolation", "插值算法", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "area", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("pad_color", "填充颜色", ValueType::Color, false, true, "#000000"),
         port("mask", "输入 Mask（可选）", ValueType::Mask, false, false)},
        {outPort("frame", "图像帧", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.rotate", "旋转", "image.geometry",
        "按角度旋转图像（逆时针为正），支持扩展画布和边界填充", "transform",
        {frameIn(),
         port("angle", "角度", ValueType::Float, false, true, 0.0,
              numSchema(-360.0, 360.0), sliderUi(1.0, "°")),
         port("expand", "扩展画布", ValueType::Bool, false, true, false),
         port("border", "边界模式", ValueType::Enum, false, true, "constant",
              enumSchema({"constant", "replicate", "reflect"}),
              json{{"widget", "select"}}),
         port("interpolation", "插值算法", ValueType::Enum, false, true, "linear",
              enumSchema({"nearest", "linear", "cubic", "lanczos"}),
              json{{"widget", "select"}}),
         port("mask", "输入 Mask（可选）", ValueType::Mask, false, false)},
        {outPort("frame", "图像帧", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.crop", "裁剪", "image.geometry",
        "裁剪矩形区域并同步变换 annotations 与可选 Mask", "transform",
        {frameIn(),
         port("x", "X", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("y", "Y", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("width", "宽度", ValueType::Int, true, true, 320, intSchema(1, 16384)),
         port("height", "高度", ValueType::Int, true, true, 240, intSchema(1, 16384)),
         port("mask", "输入 Mask（可选）", ValueType::Mask, false, false)},
        {outPort("frame", "图像帧", ValueType::Frame), maskOut(), transformOut()}));

    d.push_back(descriptor(
        "image.flip", "翻转", "image.geometry",
        "水平/垂直翻转图像，并同步变换 annotations 与可选 Mask", "transform",
        {frameIn(),
         port("axis", "翻转方向", ValueType::Enum, false, true, "horizontal",
              enumSchema({"horizontal", "vertical", "both"}),
              json{{"widget", "select"}}),
         port("mask", "输入 Mask（可选）", ValueType::Mask, false, false)},
        {outPort("frame", "图像帧", ValueType::Frame), maskOut(), transformOut()}));

    // ---- masks ------------------------------------------------------------
    d.push_back(descriptor(
        "mask.rect", "矩形遮罩", "image.mask",
        "在参考图像空间生成矩形 Mask", "none",
        {port("reference", "参考图像帧", ValueType::Frame, true, false),
         port("x", "X", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("y", "Y", ValueType::Int, true, true, 0, intSchema(0, 16384)),
         port("width", "宽度", ValueType::Int, true, true, 100, intSchema(1, 16384)),
         port("height", "高度", ValueType::Int, true, true, 100, intSchema(1, 16384))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.ellipse", "椭圆遮罩", "image.mask",
        "在参考图像空间生成填充椭圆 Mask", "none",
        {port("reference", "参考图像帧", ValueType::Frame, true, false),
         port("cx", "中心 X", ValueType::Float, true, true, 100.0, numSchema(0.0, 32768.0)),
         port("cy", "中心 Y", ValueType::Float, true, true, 100.0, numSchema(0.0, 32768.0)),
         port("rx", "半径 X", ValueType::Float, true, true, 50.0, numSchema(0.1, 32768.0)),
         port("ry", "半径 Y", ValueType::Float, true, true, 50.0, numSchema(0.1, 32768.0))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.polygon", "多边形遮罩", "image.mask",
        "在参考图像空间生成多边形 Mask（points 为像素坐标 JSON 数组）", "none",
        {port("reference", "参考图像帧", ValueType::Frame, true, false),
         port("points", "顶点 [[x,y],...]", ValueType::String, true, true,
              "[[20,20],[180,20],[100,160]]", json::object(),
              json{{"widget", "textarea"}})},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.threshold", "阈值遮罩", "image.mask",
        "对图像亮度做阈值化并输出 Mask", "none",
        {frameIn(),
         port("threshold", "阈值", ValueType::Float, false, true, 128.0,
              numSchema(0.0, 255.0), sliderUi(1.0)),
         port("invert", "反转", ValueType::Bool, false, true, false)},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.invert", "反转遮罩", "image.mask",
        "Mask 反相：m' = 255 - m", "none",
        {port("mask", "Mask", ValueType::Mask, true, false)},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.combine", "合并遮罩", "image.mask",
        "两个同空间 Mask 的 AND/OR/XOR/差集运算", "none",
        {port("mask_a", "Mask A", ValueType::Mask, true, false),
         port("mask_b", "Mask B", ValueType::Mask, true, false),
         port("mode", "运算", ValueType::Enum, false, true, "and",
              enumSchema({"and", "or", "xor", "difference"}),
              json{{"widget", "select"}})},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.feather", "遮罩羽化", "image.mask",
        "对 Mask 做高斯羽化", "none",
        {port("mask", "Mask", ValueType::Mask, true, false),
         port("radius", "羽化半径", ValueType::Float, false, true, 3.0,
              numSchema(0.0, 100.0), sliderUi(0.5))},
        {maskOut()}));

    d.push_back(descriptor(
        "mask.apply", "遮罩应用", "image.mask",
        "保留 Mask 内图像，将 Mask 外区域替换为指定颜色", "none",
        {frameIn(),
         port("mask", "Mask", ValueType::Mask, true, false),
         port("fill", "填充颜色", ValueType::Color, false, true, "#000000"),
         port("opacity", "不透明度", ValueType::Float, false, true, 1.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("invert", "反转遮罩", ValueType::Bool, false, true, false)},
        {outPort("frame", "图像帧", ValueType::Frame)}));

    d.push_back(descriptor(
        "mask.composite", "遮罩合成", "image.mask",
        "按 Mask 将前景 Frame 与背景 Frame 在线性光空间合成", "none",
        {port("fg", "前景图像帧", ValueType::Frame, true, false),
         port("bg", "背景图像帧", ValueType::Frame, true, false),
         port("mask", "Mask", ValueType::Mask, true, false),
         port("opacity", "不透明度", ValueType::Float, false, true, 1.0,
              numSchema(0.0, 1.0), sliderUi(0.05)),
         port("invert", "反转遮罩", ValueType::Bool, false, true, false)},
        {outPort("frame", "图像帧", ValueType::Frame)}));

    // ---- values / parameters ---------------------------------------------
    d.push_back(descriptor(
        "value.number", "数值", "value",
        "浮点常量，可连接到任意 Float 参数 socket", "none",
        {port("value", "值", ValueType::Float, false, true, 0.0)},
        {outPort("value", "值", ValueType::Float)}));

    d.push_back(descriptor(
        "value.int", "整数", "value",
        "整数常量，可连接到任意 Int 参数 socket", "none",
        {port("value", "值", ValueType::Int, false, true, 0,
              intSchema(-2147483648LL, 2147483647LL))},
        {outPort("value", "值", ValueType::Int)}));

    d.push_back(descriptor(
        "value.bool", "布尔", "value",
        "布尔常量，可连接到任意 Bool 参数 socket", "none",
        {port("value", "值", ValueType::Bool, false, true, false)},
        {outPort("value", "值", ValueType::Bool)}));

    d.push_back(descriptor(
        "value.color", "颜色", "value",
        "颜色常量，可连接到 Color 参数 socket", "none",
        {port("value", "颜色", ValueType::Color, false, true, "#000000")},
        {outPort("value", "颜色", ValueType::Color)}));

    d.push_back(descriptor(
        "value.math", "数学运算", "value",
        "标量数学运算：add/sub/mul/div/min/max/pow/clamp", "none",
        {port("a", "A", ValueType::Float, false, true, 0.0),
         port("b", "B", ValueType::Float, false, true, 0.0),
         port("c", "C (clamp 上限)", ValueType::Float, false, true, 0.0),
         port("op", "运算", ValueType::Enum, false, true, "add",
              enumSchema({"add", "sub", "mul", "div", "min", "max", "pow", "clamp"}),
              json{{"widget", "select"}})},
        {outPort("value", "结果", ValueType::Float)}));

    d.push_back(descriptor(
        "value.compare", "比较", "value",
        "标量比较，输出 Bool", "none",
        {port("a", "A", ValueType::Float, false, true, 0.0),
         port("b", "B", ValueType::Float, false, true, 0.0),
         port("op", "比较", ValueType::Enum, false, true, "gt",
              enumSchema({"gt", "ge", "lt", "le", "eq", "ne"}),
              json{{"widget", "select"}})},
        {outPort("value", "结果", ValueType::Bool)}));

    d.push_back(descriptor(
        "value.switch", "条件选择", "value",
        "condition 为真时输出 if_true，否则 if_false", "none",
        {port("condition", "条件", ValueType::Bool, false, true, false),
         port("if_true", "真值", ValueType::Float, false, true, 1.0),
         port("if_false", "假值", ValueType::Float, false, true, 0.0)},
        {outPort("value", "结果", ValueType::Float)}));

    d.push_back(descriptor(
        "image.size", "图像尺寸", "image",
        "读取 Frame 的宽高，供 resize 等节点动态计算参数", "none",
        {frameIn()},
        {outPort("width", "宽度", ValueType::Int), outPort("height", "高度", ValueType::Int)}));

    d.push_back(descriptor(
        "image.gaussian_blur", "高斯模糊", "image.filter",
        "高斯模糊（sigma 半径）", "none",
        {frameIn(),
         port("sigma", "Sigma", ValueType::Float, false, true, 2.0,
              numSchema(0.0, 100.0), sliderUi(0.5))},
        {outPort("frame", "图像帧", ValueType::Frame)}));

    d.push_back(descriptor(
        "image.threshold", "阈值二值化", "image.filter",
        "对灰度/亮度做二值化，保持原像素格式", "none",
        {frameIn(),
         port("threshold", "阈值", ValueType::Float, false, true, 128.0,
              numSchema(0.0, 255.0), sliderUi(1.0)),
         port("max_value", "最大值", ValueType::Float, false, true, 255.0,
              numSchema(1.0, 255.0)),
         port("mode", "模式", ValueType::Enum, false, true, "binary",
              enumSchema({"binary", "binary_inv"}),
              json{{"widget", "select"}})},
        {outPort("frame", "图像帧", ValueType::Frame)}));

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
        case ValueType::Frame:
        case ValueType::Mask:
        case ValueType::Transform2D:
            err = "port '" + port.name + "' cannot be a literal value";
            return false;
    }
    err = "unsupported value type";
    return false;
}

bool canWiden(ValueType from, ValueType to)
{
    if (from == to) return true;
    return from == ValueType::Int && to == ValueType::Float;
}

NodeDescriptor makeVirtualSourceDescriptor(const std::string& type)
{
    NodeDescriptor d;
    d.typeId = type;
    d.displayName = type == "source.test_pattern" ? "合成测试流" : "视频流源";
    d.category = "source";
    d.runtime = "cpp";
    d.description = "由引擎绑定的外部视频帧输入";
    d.outputs.push_back(outPort("frame", "图像帧", ValueType::Frame));
    return d;
}

NodeDescriptor makeVirtualSinkDescriptor(const std::string& type)
{
    NodeDescriptor d;
    d.typeId = type;
    d.displayName = type == "sink.event" ? "事件输出" : "实时预览输出";
    d.category = "sink";
    d.runtime = "cpp";
    d.description = "活动输出终端（图求值根节点）";
    d.inputs.push_back(port("frame", "图像帧", ValueType::Frame, true, false));
    d.outputs.push_back(outPort("frame", "图像帧", ValueType::Frame));
    return d;
}

NodeDescriptor makeLegacyDescriptor(const std::string& type,
                                    const FrameDAGOperatorDescriptorV1* d)
{
    NodeDescriptor out;
    out.typeId = type;
    out.version = "1.0.0";
    out.displayName = (d && d->display_name) ? d->display_name : type;
    out.category = (d && d->category) ? d->category : "cv_classic";
    out.runtime = (d && d->runtime) ? d->runtime : "cpp";
    out.description = (d && d->description) ? d->description : "";
    out.legacy = true;
    out.spatialEffect = "opaque";
    out.inputs.push_back(port("frame", "图像帧", ValueType::Frame, true, false));
    out.outputs.push_back(outPort("frame", "图像帧", ValueType::Frame));
    return out;
}

struct LegacyOperator {
    const FrameDAGOperatorDescriptorV1* desc = nullptr;
    void* handle = nullptr;
    std::mutex mutex;

    LegacyOperator() = default;
    LegacyOperator(const LegacyOperator&) = delete;
    LegacyOperator& operator=(const LegacyOperator&) = delete;
    ~LegacyOperator()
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

struct CompiledNode {
    std::string id;
    NodeDescriptor desc;
    bool builtin = false;
    bool legacy = false;
    bool source = false;
    bool sink = false;
    bool root = false;
    json config = json::object();
    json rawInputs = json::object();
    std::unordered_map<std::string, IncomingEdge> incoming;
    std::unordered_map<std::string, Value> literals;
    std::unique_ptr<LegacyOperator> legacyOp;
};

json resolveModelPathCopy(json cfg,
                          const std::unordered_map<std::string, std::string>& modelPaths)
{
    if (cfg.is_object() && cfg.contains("model_id") && cfg["model_id"].is_string()) {
        const std::string mid = cfg["model_id"].get<std::string>();
        auto it = modelPaths.find(mid);
        if (it != modelPaths.end() && !it->second.empty()) {
            cfg["model_path"] = it->second;
        }
    }
    return cfg;
}

bool executeLegacyNode(CompiledNode& node,
                       const Frame& in,
                       Frame& out,
                       std::string& err)
{
    if (!node.legacyOp || !node.legacyOp->desc || !node.legacyOp->desc->process) {
        err = "legacy operator is not initialized";
        return false;
    }
    auto* op = node.legacyOp.get();
    // Clone input so a legacy plugin cannot mutate a shared branch buffer.
    auto cloned = cloneImageBuffer(*in.image);
    if (!cloned || cloned->empty()) {
        err = "failed to clone input frame for legacy operator";
        return false;
    }
    framedag_core::ImageBuffer img = *cloned;
    std::string inAnn = in.annotations.is_object() ? in.annotations.dump() : "{}";
    const std::string streamId = in.streamId;

    FrameDAGImageView view = img.view();
    FrameDAGInputView inputView{};
    inputView.name = "frame";
    inputView.stream_id = streamId.c_str();
    inputView.frame_id = static_cast<uint64_t>(std::max<int64_t>(0, in.frameId));
    inputView.timestamp_ns = in.timestampNs;
    inputView.image = view;
    inputView.annotations_json = inAnn.c_str();

    FrameDAGFrameContext ctx{};
    ctx.frame_id = inputView.frame_id;
    ctx.timestamp_ns = in.timestampNs;
    ctx.stream_id = streamId.c_str();
    ctx.image = view;
    ctx.annotations_json = inAnn.c_str();
    ctx.inputs = &inputView;
    ctx.input_count = 1;

    char errBuf[512] = {};
    int rc = 0;
    {
        std::lock_guard<std::mutex> lock(op->mutex);
        try {
            rc = op->desc->process(op->handle, &ctx, errBuf, sizeof(errBuf));
        } catch (const std::exception& ex) {
            err = std::string("legacy operator exception: ") + ex.what();
            if (ctx.release_output) ctx.release_output(&ctx);
            return false;
        } catch (...) {
            err = "legacy operator exception: unknown";
            if (ctx.release_output) ctx.release_output(&ctx);
            return false;
        }
    }
    if (rc != 0) {
        err = errBuf[0] ? std::string(errBuf) : "legacy operator failed";
        if (ctx.release_output) ctx.release_output(&ctx);
        return false;
    }

    json annotations = in.annotations;
    if (ctx.out_annotations_json) {
        auto parsed = json::parse(ctx.out_annotations_json, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) annotations = std::move(parsed);
    }

    std::shared_ptr<const framedag_core::ImageBuffer> outImage = in.image;
    if (ctx.out_image_data && ctx.out_width > 0 && ctx.out_height > 0) {
        const bool packed = packedFormat(ctx.out_format);
        const int expectedCh =
            packed ? framedag_core::ImageBuffer::channelsForFormat(ctx.out_format) : 0;
        const int64_t rowBytes64 =
            packed ? static_cast<int64_t>(ctx.out_width) * expectedCh : 0;
        const bool valid = packed && ctx.out_channels == expectedCh && rowBytes64 > 0 &&
                           ctx.out_stride >= rowBytes64 && ctx.out_stride <= (1 << 30) &&
                           ctx.out_width <= 16384 && ctx.out_height <= 16384;
        if (!valid) {
            err = "legacy operator returned invalid output image layout";
            if (ctx.release_output) ctx.release_output(&ctx);
            return false;
        }
        auto copied = framedag_core::ImageBuffer::allocateCpu(
            ctx.out_width, ctx.out_height, ctx.out_format);
        if (copied.empty()) {
            err = "failed to allocate legacy operator output image";
            if (ctx.release_output) ctx.release_output(&ctx);
            return false;
        }
        const size_t rowBytes = static_cast<size_t>(rowBytes64);
        for (int y = 0; y < ctx.out_height; ++y) {
            std::memcpy(copied.data() + static_cast<size_t>(y) * copied.stride(),
                        ctx.out_image_data + static_cast<size_t>(y) * ctx.out_stride,
                        rowBytes);
        }
        outImage = std::make_shared<framedag_core::ImageBuffer>(std::move(copied));
    }
    if (ctx.release_output) ctx.release_output(&ctx);

    out = in;
    out.image = outImage;
    out.annotations = std::move(annotations);
    if (!in.space || outImage->width() != in.space->width ||
        outImage->height() != in.space->height) {
        out.space = makeSpace(outImage->width(), outImage->height());
    }
    return true;
}


struct EvalState {
    const Frame* external = nullptr;
    std::unordered_map<std::string, std::unordered_map<std::string, Value>> values;
    std::unordered_map<std::string, int64_t> timings;
    std::unordered_map<std::string, std::string> errors;
    std::set<std::string> inProgress;
};


} // namespace

struct GraphRuntime::Impl {
    std::unordered_map<std::string, CompiledNode> nodes;
    std::vector<std::string> topoOrder;
    std::vector<std::string> roots;
    mutable std::mutex execMutex;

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
            state.inProgress.erase(id);
            state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
            return true;
        }

        std::unordered_map<std::string, Value> inputs;
        for (const auto& portSpec : node.desc.inputs) {
            auto eit = node.incoming.find(portSpec.name);
            if (eit != node.incoming.end()) {
                const auto& edge = eit->second;
                std::string upErr;
                if (!evalNode(edge.node, state, upErr)) {
                    return fail("upstream dependency failed: " + upErr);
                }
                auto upNodeIt = nodes.find(edge.node);
                if (upNodeIt == nodes.end()) return fail("missing upstream node");
                const PortSpec* upPort = nullptr;
                for (const auto& p : upNodeIt->second.desc.outputs) {
                    if (p.name == edge.port) {
                        upPort = &p;
                        break;
                    }
                }
                if (!upPort) return fail("missing upstream output port '" + edge.port + "'");
                auto uv = state.values.find(edge.node);
                if (uv == state.values.end()) return fail("upstream produced no values");
                auto vIt = uv->second.find(edge.port);
                if (vIt == uv->second.end()) {
                    return fail("upstream output '" + edge.node + ":" + edge.port +
                                "' is unavailable (optional input not connected)");
                }
                Value v = vIt->second;
                if (upPort->type != portSpec.type) {
                    if (upPort->type == ValueType::Int && portSpec.type == ValueType::Float) {
                        const auto* iv = std::get_if<int64_t>(&v);
                        if (!iv) return fail("expected Int upstream value for widening");
                        v = static_cast<double>(*iv);
                    } else {
                        return fail("internal type mismatch on port '" + portSpec.name + "'");
                    }
                }
                inputs[portSpec.name] = std::move(v);
            } else {
                auto lit = node.literals.find(portSpec.name);
                if (lit != node.literals.end()) {
                    inputs[portSpec.name] = lit->second;
                } else if (portSpec.required) {
                    return fail("required input '" + portSpec.name + "' is not connected");
                }
            }
        }

        std::unordered_map<std::string, Value> outputs;
        std::string nodeErr;
        bool ok = false;
        try {
            if (node.sink) {
                // Virtual sink: pass through Frame.
                auto fit = inputs.find("frame");
                if (fit == inputs.end() || !std::holds_alternative<Frame>(fit->second)) {
                    return fail("sink requires Frame input 'frame'");
                }
                outputs["frame"] = fit->second;
                ok = true;
            } else if (node.builtin) {
                ok = executeBuiltin(node.desc.typeId, inputs, outputs, nodeErr);
            } else if (node.legacy) {
                Frame inFrame;
                auto fit = inputs.find("frame");
                if (fit == inputs.end() || !std::holds_alternative<Frame>(fit->second)) {
                    return fail("legacy operator requires Frame input 'frame'");
                }
                inFrame = std::get<Frame>(fit->second);
                Frame outFrame;
                ok = executeLegacyNode(node, inFrame, outFrame, nodeErr);
                if (ok) outputs["frame"] = std::move(outFrame);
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
        state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
        if (!ok) {
            if (nodeErr.empty()) nodeErr = "node execution failed";
            state.errors[id] = nodeErr;
            err = "node '" + id + "' (" + node.desc.typeId + "): " + nodeErr;
            return false;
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
                    } else if (const auto* d = std::get_if<double>(&v)) {
                        pr.summaryJson = json{{"kind", "Float"}, {"value", *d}}.dump();
                    } else if (const auto* i = std::get_if<int64_t>(&v)) {
                        pr.summaryJson = json{{"kind", "Int"}, {"value", *i}}.dump();
                    } else if (const auto* b = std::get_if<bool>(&v)) {
                        pr.summaryJson = json{{"kind", "Bool"}, {"value", *b}}.dump();
                    } else if (const auto* s = std::get_if<std::string>(&v)) {
                        pr.summaryJson = json{{"kind", "String"}, {"value", *s}}.dump();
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
        case ValueType::Mask: return "Mask";
        case ValueType::Float: return "Float";
        case ValueType::Int: return "Int";
        case ValueType::Bool: return "Bool";
        case ValueType::String: return "String";
        case ValueType::Enum: return "Enum";
        case ValueType::Color: return "Color";
        case ValueType::Transform2D: return "Transform2D";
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
    framedag_core::DagSpec spec;
    if (!framedag_core::DagSpec::parseAndValidate(dag, spec, errorOut)) {
        return false;
    }
    for (const auto& n : spec.nodes) {
        CompiledNode cn;
        cn.id = n.id;
        cn.config = n.config.is_object() ? n.config : json::object();
        cn.rawInputs = n.inputs.is_object() ? n.inputs : json::object();

        if (n.type.starts_with("source.")) {
            cn.source = true;
            cn.desc = makeVirtualSourceDescriptor(n.type);
            cn.builtin = true;
        } else if (n.type == "sink.whip_preview" || n.type == "sink.event") {
            cn.sink = true;
            cn.root = true;
            cn.builtin = true;
            cn.desc = makeVirtualSinkDescriptor(n.type);
        } else if (const auto* d = findBuiltInDescriptor(n.type)) {
            cn.desc = *d;
            cn.builtin = true;
        } else {
            const FrameDAGOperatorDescriptorV1* pd =
                plugins ? plugins->findOperator(n.type) : nullptr;
            if (!pd) {
                errorOut = "unknown node type '" + n.type + "' (node '" + n.id + "')";
                return false;
            }
            cn.legacy = true;
            cn.desc = makeLegacyDescriptor(n.type, pd);
            cn.config = resolveModelPathCopy(cn.config, modelPaths);
            auto op = std::make_unique<LegacyOperator>();
            op->desc = pd;
            op->handle = pd->create ? pd->create() : nullptr;
            if (!op->handle) {
                errorOut = "failed to instantiate legacy operator '" + n.type + "'";
                return false;
            }
            if (pd->configure) {
                char errBuf[512] = {};
                const std::string cfg = cn.config.dump();
                if (pd->configure(op->handle, cfg.c_str(), errBuf, sizeof(errBuf)) != 0) {
                    errorOut = "failed to configure node '" + n.id + "' (" + n.type + "): " +
                               (errBuf[0] ? std::string(errBuf) : "unknown error");
                    return false;
                }
            }
            cn.legacyOp = std::move(op);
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
        if (target.incoming.contains(toPort)) {
            errorOut = "input port '" + toNode + ":" + toPort +
                       "' has more than one incoming edge";
            return false;
        }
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
        if (!canWiden(srcPort->type, dstPort->type)) {
            errorOut = "type mismatch: " + fromNode + ":" + fromPort + " (" + typeName(srcPort->type) +
                       ") cannot connect to " + toNode + ":" + toPort + " (" +
                       typeName(dstPort->type) + ")";
            return false;
        }
        target.incoming[toPort] = IncomingEdge{fromNode, fromPort};
    }

    // Resolve literals / defaults / required inputs.
    for (auto& [id, node] : next.nodes) {
        if (node.legacy) {
            // Legacy v1 operators keep their opaque config object.
            continue;
        }
        std::unordered_set<std::string> inputNames;
        for (const auto& p : node.desc.inputs) inputNames.insert(p.name);
        for (const auto& [key, val] : node.rawInputs.items()) {
            if (!inputNames.contains(key)) {
                errorOut = "node '" + id + "' (" + node.desc.typeId + ") has unknown input '" +
                           key + "'";
                return false;
            }
        }
        for (const auto& p : node.desc.inputs) {
            if (node.incoming.contains(p.name)) {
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

    // Roots: explicit sink.* nodes if present, otherwise graph leaves.
    // Keep topological order so primary output selection is deterministic.
    for (const auto& id : spec.topoOrder) {
        auto nit = next.nodes.find(id);
        if (nit != next.nodes.end() && nit->second.sink) next.roots.push_back(id);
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
    std::lock_guard<std::mutex> lock(m_impl->execMutex);
    if (m_impl->nodes.empty()) {
        errorOut = "graph runtime is not compiled";
        return false;
    }
    Frame external;
    external.image = std::make_shared<framedag_core::ImageBuffer>(packet.image);
    external.annotations = packet.annotations.is_object() ? packet.annotations : json::object();
    external.space = makeSpace(external.image->width(), external.image->height());
    external.frameId = static_cast<int64_t>(packet.frameId);
    external.timestampNs = packet.timestampNs;
    external.streamId = packet.streamId;

    EvalState state;
    state.external = &external;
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
    if (node.legacy) {
        if (!node.legacyOp || !node.legacyOp->desc) {
            errorOut = "Legacy node is not initialized";
            return false;
        }
        json merged = node.config;
        for (const auto& [k, v] : patch.items()) merged[k] = v;
        char errBuf[512] = {};
        const std::string cfg = merged.dump();
        const auto* desc = node.legacyOp->desc;
        int rc = -1;
        if (desc->hot_update) {
            rc = desc->hot_update(node.legacyOp->handle, cfg.c_str(), errBuf, sizeof(errBuf));
        } else if (desc->configure) {
            rc = desc->configure(node.legacyOp->handle, cfg.c_str(), errBuf, sizeof(errBuf));
        }
        if (rc != 0) {
            errorOut = errBuf[0] ? std::string(errBuf) : "hot_update failed";
            return false;
        }
        node.config = std::move(merged);
        return true;
    }
    if (node.builtin) {
        for (const auto& [key, value] : patch.items()) {
            const PortSpec* portSpec = nullptr;
            for (const auto& p : node.desc.inputs) {
                if (p.name == key) portSpec = &p;
            }
            if (!portSpec) {
                errorOut = "Unknown input '" + key + "' on node '" + nodeId + "'";
                return false;
            }
            if (node.incoming.contains(key)) {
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
            node.literals[key] = std::move(v);
        }
        return true;
    }
    errorOut = "Node does not support configuration updates: " + nodeId;
    return false;
}

} // namespace framedag_engine::typed_graph
