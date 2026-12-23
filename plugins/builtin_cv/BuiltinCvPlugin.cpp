// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "framedag_operator_v1.h"

namespace {

using json = nlohmann::json;

void copyErr(char* errBuf, size_t len, const std::string& msg)
{
    if (!errBuf || len == 0) return;
    const size_t n = std::min(len - 1, msg.size());
    std::memcpy(errBuf, msg.data(), n);
    errBuf[n] = '\0';
}

char* dupCString(const std::string& s)
{
    char* p = new char[s.size() + 1];
    std::memcpy(p, s.data(), s.size());
    p[s.size()] = '\0';
    return p;
}

void releaseOutput(FrameDAGFrameContext* ctx)
{
    if (!ctx) return;
    delete[] ctx->out_annotations_json;
    ctx->out_annotations_json = nullptr;
    delete[] ctx->out_image_data;
    ctx->out_image_data = nullptr;
}

cv::Mat wrapInputMat(const FrameDAGImageView& img)
{
    const int cvType = (img.channels == 1) ? CV_8UC1 : CV_8UC3;
    return cv::Mat(img.height, img.width, cvType, img.data, static_cast<size_t>(img.stride));
}

void writeOutputMat(FrameDAGFrameContext* ctx, const cv::Mat& mat, FrameDAGPixelFormat fmt)
{
    const int ch = mat.channels();
    const int stride = mat.cols * ch;
    const size_t bytes = static_cast<size_t>(stride) * static_cast<size_t>(mat.rows);
    uint8_t* buf = new uint8_t[bytes];
    for (int y = 0; y < mat.rows; ++y) {
        std::memcpy(buf + static_cast<size_t>(y) * stride, mat.ptr<uint8_t>(y), static_cast<size_t>(stride));
    }
    ctx->out_image_data = buf;
    ctx->out_width = mat.cols;
    ctx->out_height = mat.rows;
    ctx->out_channels = ch;
    ctx->out_stride = stride;
    ctx->out_format = fmt;
}

json parseAnn(const char* s)
{
    if (!s || !*s) {
        return json{{"detections", json::array()}, {"measurements", json::array()}, {"events", json::array()},
                    {"judgement", {{"ok", true}, {"reason", ""}}}};
    }
    auto j = json::parse(s, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return json{{"detections", json::array()}, {"measurements", json::array()}, {"events", json::array()},
                    {"judgement", {{"ok", true}, {"reason", ""}}}};
    }
    if (!j.contains("detections") || !j["detections"].is_array()) j["detections"] = json::array();
    if (!j.contains("measurements") || !j["measurements"].is_array()) j["measurements"] = json::array();
    if (!j.contains("events") || !j["events"].is_array()) j["events"] = json::array();
    return j;
}

// ---------- 1. cv.preprocess ----------
struct PreprocessState {
    int roiX = 0;
    int roiY = 0;
    int roiW = 0;
    int roiH = 0;
    int outW = 0;
    int outH = 0;
    int blurKernel = 0;
    bool grayscale = false;
};

void* preCreate() { return new PreprocessState(); }
void preDestroy(void* p) { delete static_cast<PreprocessState*>(p); }
int preConfigure(void* p, const char* cfgStr, char*, size_t)
{
    auto* st = static_cast<PreprocessState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        if (j.contains("roi") && j["roi"].is_array() && j["roi"].size() == 4) {
            st->roiX = j["roi"][0].get<int>();
            st->roiY = j["roi"][1].get<int>();
            st->roiW = j["roi"][2].get<int>();
            st->roiH = j["roi"][3].get<int>();
        }
        st->outW = j.value("resize_width", st->outW);
        st->outH = j.value("resize_height", st->outH);
        st->blurKernel = j.value("blur_kernel", st->blurKernel);
        st->grayscale = j.value("grayscale", st->grayscale);
    }
    return 0;
}
int preProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    if (!ctx || !ctx->image.data) {
        copyErr(err, errLen, "empty input image");
        return -1;
    }
    auto* st = static_cast<PreprocessState*>(p);
    cv::Mat img = wrapInputMat(ctx->image).clone();

    if (st->roiW > 0 && st->roiH > 0) {
        const int x = std::clamp(st->roiX, 0, std::max(0, img.cols - 1));
        const int y = std::clamp(st->roiY, 0, std::max(0, img.rows - 1));
        const int w = std::clamp(st->roiW, 1, img.cols - x);
        const int h = std::clamp(st->roiH, 1, img.rows - y);
        img = img(cv::Rect(x, y, w, h)).clone();
    }
    if (st->outW > 0 && st->outH > 0 && (img.cols != st->outW || img.rows != st->outH)) {
        cv::resize(img, img, cv::Size(st->outW, st->outH));
    }
    if (st->blurKernel >= 3) {
        const int k = (st->blurKernel % 2 == 0) ? st->blurKernel + 1 : st->blurKernel;
        cv::GaussianBlur(img, img, cv::Size(k, k), 0.0);
    }
    FrameDAGPixelFormat outFmt = ctx->image.format;
    if (st->grayscale && img.channels() == 3) {
        cv::cvtColor(img, img, cv::COLOR_BGR2GRAY);
        outFmt = FRAMEDAG_PIX_GRAY8;
    }
    writeOutputMat(ctx, img, outFmt);
    ctx->release_output = releaseOutput;
    return 0;
}

// ---------- 2. cv.threshold_contour (industrial defect / blob detector) ----------
struct ContourState {
    int threshold = 160;
    bool useOtsu = true;
    bool invert = false;
    int minArea = 150;
    int maxArea = 500000;
    double mmPerPixel = 0.05;
    std::string label = "blob_defect";
};

void* ctrCreate() { return new ContourState(); }
void ctrDestroy(void* p) { delete static_cast<ContourState*>(p); }
int ctrConfigure(void* p, const char* cfgStr, char*, size_t)
{
    auto* st = static_cast<ContourState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->threshold = j.value("threshold", st->threshold);
        st->useOtsu = j.value("use_otsu", st->useOtsu);
        st->invert = j.value("invert", st->invert);
        st->minArea = j.value("min_area", st->minArea);
        st->maxArea = j.value("max_area", st->maxArea);
        st->mmPerPixel = j.value("mm_per_pixel", st->mmPerPixel);
        st->label = j.value("label", st->label);
    }
    return 0;
}
int ctrProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    if (!ctx || !ctx->image.data) {
        copyErr(err, errLen, "empty input image");
        return -1;
    }
    auto* st = static_cast<ContourState*>(p);
    cv::Mat src = wrapInputMat(ctx->image);
    cv::Mat gray;
    if (src.channels() == 3) {
        cv::cvtColor(src, gray, cv::COLOR_BGR2GRAY);
    } else {
        gray = src;
    }

    cv::Mat bin;
    int flag = st->invert ? cv::THRESH_BINARY_INV : cv::THRESH_BINARY;
    if (st->useOtsu) flag |= cv::THRESH_OTSU;
    cv::threshold(gray, bin, st->threshold, 255, flag);

    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(bin, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);

    json ann = parseAnn(ctx->annotations_json);
    int idx = 0;
    for (const auto& c : contours) {
        const double area = cv::contourArea(c);
        if (area < st->minArea || area > st->maxArea) continue;
        const cv::Rect box = cv::boundingRect(c);
        const std::string detId = "cv_" + std::to_string(ctx->frame_id) + "_" + std::to_string(idx++);
        ann["detections"].push_back(json{
            {"id", detId},
            {"class_id", 0},
            {"label", st->label},
            {"score", 0.90},
            {"bbox", json::array({box.x, box.y, box.x + box.width, box.y + box.height})},
            {"track_id", -1},
            {"area_px", area},
        });
        ann["measurements"].push_back(json{
            {"name", detId + "_width"},
            {"value", box.width * st->mmPerPixel},
            {"unit", "mm"},
            {"pass", true},
            {"min_tol", 0.0},
            {"max_tol", 999.0},
        });
    }
    if (idx > 0) {
        ann["calibration"] = {{"mm_per_pixel", st->mmPerPixel}};
    }
    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

// ---------- 3. cv.geometry_measure (industrial OK/NG tolerance check) ----------
struct MeasureState {
    double mmPerPixel = 0.05;
    double minWidthMm = 1.0;
    double maxWidthMm = 20.0;
    int maxDefects = 0;
};

void* measCreate() { return new MeasureState(); }
void measDestroy(void* p) { delete static_cast<MeasureState*>(p); }
int measConfigure(void* p, const char* cfgStr, char*, size_t)
{
    auto* st = static_cast<MeasureState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->mmPerPixel = j.value("mm_per_pixel", st->mmPerPixel);
        st->minWidthMm = j.value("min_width_mm", st->minWidthMm);
        st->maxWidthMm = j.value("max_width_mm", st->maxWidthMm);
        st->maxDefects = j.value("max_defects", st->maxDefects);
    }
    return 0;
}
int measProcess(void* p, FrameDAGFrameContext* ctx, char*, size_t)
{
    auto* st = static_cast<MeasureState*>(p);
    json ann = parseAnn(ctx->annotations_json);
    bool allOk = true;
    std::string reason;

    const auto& dets = ann["detections"];
    int count = 0;
    for (const auto& d : dets) {
        if (!d.contains("bbox") || d["bbox"].size() != 4) continue;
        const double wPx = d["bbox"][2].get<double>() - d["bbox"][0].get<double>();
        const double wMm = wPx * st->mmPerPixel;
        const bool pass = (wMm >= st->minWidthMm && wMm <= st->maxWidthMm);
        ann["measurements"].push_back(json{
            {"name", d.value("label", "obj") + "_span"},
            {"value", std::round(wMm * 1000.0) / 1000.0},
            {"unit", "mm"},
            {"pass", pass},
            {"min_tol", st->minWidthMm},
            {"max_tol", st->maxWidthMm},
        });
        if (!pass) {
            allOk = false;
            reason = "dimension_out_of_tolerance";
        }
        ++count;
    }
    if (st->maxDefects >= 0 && count > st->maxDefects) {
        allOk = false;
        reason = "defect_count_exceeded";
        ann["events"].push_back(json{
            {"kind", "ng_judgement"},
            {"severity", "critical"},
            {"label", "NG"},
            {"confidence", 1.0},
            {"payload", {{"count", count}, {"max_defects", st->maxDefects}, {"reason", reason}}},
        });
    }
    ann["judgement"] = {{"ok", allOk}, {"reason", reason}};
    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

static const FrameDAGOperatorPort kFrameIn[] = {{"frame", "frame"}};
static const FrameDAGOperatorPort kFrameOut[] = {{"frame", "frame"}};

static const char* kPreSchema = R"JSON({
  "type": "object",
  "properties": {
    "resize_width": { "type": "integer", "title": "缩放宽度", "default": 0, "minimum": 0, "maximum": 4096 },
    "resize_height": { "type": "integer", "title": "缩放高度", "default": 0, "minimum": 0, "maximum": 4096 },
    "blur_kernel": { "type": "integer", "title": "高斯模糊核", "default": 0, "minimum": 0, "maximum": 31 },
    "grayscale": { "type": "boolean", "title": "转灰度图", "default": false }
  }
})JSON";

static const char* kCtrSchema = R"JSON({
  "type": "object",
  "properties": {
    "threshold": { "type": "integer", "title": "二值化阈值", "default": 160, "minimum": 0, "maximum": 255 },
    "use_otsu": { "type": "boolean", "title": "自动 Otsu 阈值", "default": true },
    "invert": { "type": "boolean", "title": "反转前景/背景", "default": false },
    "min_area": { "type": "integer", "title": "最小面积(px²)", "default": 150, "minimum": 1, "maximum": 500000 },
    "max_area": { "type": "integer", "title": "最大面积(px²)", "default": 500000, "minimum": 10, "maximum": 5000000 },
    "mm_per_pixel": { "type": "number", "title": "像素当量(mm/px)", "default": 0.05, "minimum": 0.0001, "maximum": 10 },
    "label": { "type": "string", "title": "检出标签名", "default": "blob_defect" }
  }
})JSON";

static const char* kMeasSchema = R"JSON({
  "type": "object",
  "properties": {
    "mm_per_pixel": { "type": "number", "title": "像素当量(mm/px)", "default": 0.05, "minimum": 0.0001, "maximum": 10 },
    "min_width_mm": { "type": "number", "title": "最小宽度公差(mm)", "default": 1.0, "minimum": 0, "maximum": 500 },
    "max_width_mm": { "type": "number", "title": "最大宽度公差(mm)", "default": 20.0, "minimum": 0, "maximum": 500 },
    "max_defects": { "type": "integer", "title": "允许最大缺陷数", "default": 0, "minimum": -1, "maximum": 100 }
  }
})JSON";

static const FrameDAGOperatorDescriptorV1 kOperators[] = {
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "cv.preprocess",
        "图像预处理",
        "preprocess",
        "cpp",
        "ROI 裁剪、缩放、高斯滤波与灰度转换（OpenCV）",
        kPreSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        preCreate, preConfigure, preConfigure, preProcess, preDestroy,
    },
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "cv.threshold_contour",
        "阈值与轮廓缺陷检测",
        "cv_classic",
        "cpp",
        "Otsu/固定阈值二值化并提取轮廓目标与像素面积（OpenCV）",
        kCtrSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        ctrCreate, ctrConfigure, ctrConfigure, ctrProcess, ctrDestroy,
    },
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "cv.geometry_measure",
        "几何测量与公差判定",
        "logic",
        "cpp",
        "将检出框换算为物理毫米尺寸并执行 OK/NG 公差与数量判定",
        kMeasSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        measCreate, measConfigure, measConfigure, measProcess, measDestroy,
    },
};

} // namespace

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGOperatorDescriptorV1* framedag_register_operators(
    size_t* out_count)
{
    if (out_count) {
        *out_count = sizeof(kOperators) / sizeof(kOperators[0]);
    }
    return kOperators;
}
