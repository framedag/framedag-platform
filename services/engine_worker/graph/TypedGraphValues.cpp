// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraphInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <regex>

#include <opencv2/imgproc.hpp>

namespace framedag_engine::typed_graph::detail {

namespace {
std::atomic<uint64_t> g_spaceSeq{1};
} // namespace

uint64_t nextSpaceId()
{
    return g_spaceSeq.fetch_add(1, std::memory_order_relaxed);
}

SpacePtr makeSpace(int width, int height)
{
    auto s = std::make_shared<Space>();
    s->id = nextSpaceId();
    s->width = width;
    s->height = height;
    return s;
}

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


} // namespace framedag_engine::typed_graph::detail
