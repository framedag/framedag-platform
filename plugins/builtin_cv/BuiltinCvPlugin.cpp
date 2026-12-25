// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include <framedag_sdk/framedag_operator.h>
#include <framedag_sdk/framedag_operator_cpp.h>

namespace {

using json = nlohmann::json;

void copyErr(char* errBuf, size_t len, std::string_view msg)
{
    if (!errBuf || len == 0) return;
    const size_t n = std::min(len - 1, msg.size());
    std::memcpy(errBuf, msg.data(), n);
    errBuf[n] = '\0';
}

char* dupCString(std::string_view s)
{
    auto p = std::make_unique<char[]>(s.size() + 1);
    std::memcpy(p.get(), s.data(), s.size());
    p[s.size()] = '\0';
    return p.release();
}

void releaseOutput(FrameDAGFrameContext* ctx)
{
    if (!ctx) return;
    delete[] ctx->out_annotations_json;
    ctx->out_annotations_json = nullptr;
    delete[] ctx->out_image_data;
    ctx->out_image_data = nullptr;
}

bool validateImage(const FrameDAGImageView& img, std::string& err)
{
    if (!img.data) {
        err = "empty input image data";
        return false;
    }
    if (img.width <= 0 || img.height <= 0) {
        err = "invalid input image dimensions";
        return false;
    }
    if (img.channels != 1 && img.channels != 3) {
        err = "unsupported input image channels (expected 1 or 3)";
        return false;
    }
    const int64_t minStride = static_cast<int64_t>(img.width) * img.channels;
    if (img.stride < minStride) {
        err = "input image stride smaller than row width";
        return false;
    }
    switch (img.format) {
        case FRAMEDAG_PIX_BGR8:
            break;
        case FRAMEDAG_PIX_RGB8:
            if (img.channels != 3) {
                err = "RGB8 input image requires 3 channels";
                return false;
            }
            break;
        case FRAMEDAG_PIX_GRAY8:
            if (img.channels != 1) {
                err = "GRAY8 input image requires 1 channel";
                return false;
            }
            break;
        default:
            err = "unsupported input image pixel format";
            return false;
    }
    return true;
}

cv::Mat wrapInputMat(const FrameDAGImageView& img)
{
    const int cvType = (img.channels == 1) ? CV_8UC1 : CV_8UC3;
    return cv::Mat(img.height, img.width, cvType, img.data, static_cast<size_t>(img.stride));
}

cv::Mat normalizeInputMat(const FrameDAGImageView& img, cv::Mat& converted)
{
    cv::Mat src = wrapInputMat(img);
    if (img.format == FRAMEDAG_PIX_RGB8 && src.channels() == 3) {
        cv::cvtColor(src, converted, cv::COLOR_RGB2BGR);
        return converted;
    }
    return src;
}

void writeOutputMat(FrameDAGFrameContext* ctx, const cv::Mat& mat, FrameDAGPixelFormat fmt)
{
    const int ch = mat.channels();
    const int stride = mat.cols * ch;
    const size_t bytes = static_cast<size_t>(stride) * static_cast<size_t>(mat.rows);
    auto buf = std::make_unique<uint8_t[]>(bytes);
    if (mat.isContinuous()) {
        std::memcpy(buf.get(), mat.ptr<uint8_t>(0), bytes);
    } else {
        for (int y = 0; y < mat.rows; ++y) {
            std::memcpy(buf.get() + static_cast<size_t>(y) * stride,
                        mat.ptr<uint8_t>(y), static_cast<size_t>(stride));
        }
    }
    ctx->out_image_data = buf.release();
    ctx->out_width = mat.cols;
    ctx->out_height = mat.rows;
    ctx->out_channels = ch;
    ctx->out_stride = stride;
    ctx->out_format = fmt;
}

json parseAnn(const char* s)
{
    json j;
    if (!s || !*s) {
        j = json::object();
    } else {
        j = json::parse(s, nullptr, false);
        if (j.is_discarded() || !j.is_object()) j = json::object();
    }
    if (!j.contains("detections") || !j["detections"].is_array()) j["detections"] = json::array();
    if (!j.contains("measurements") || !j["measurements"].is_array()) j["measurements"] = json::array();
    if (!j.contains("events") || !j["events"].is_array()) j["events"] = json::array();
    return j;
}

bool readBool(const json& j, const char* key, bool& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_boolean()) return false;
    out = it->get<bool>();
    return true;
}

bool readInt(const json& j, const char* key, int minVal, int maxVal, int& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_number_integer() && !it->is_number_unsigned()) return false;
    const int64_t v = it->get<int64_t>();
    if (v < minVal || v > maxVal) return false;
    out = static_cast<int>(v);
    return true;
}

bool readNumber(const json& j, const char* key, double minVal, double maxVal, double& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_number()) return false;
    const double v = it->get<double>();
    if (!std::isfinite(v) || v < minVal || v > maxVal) return false;
    out = v;
    return true;
}

bool readString(const json& j, const char* key, std::string& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_string()) return false;
    out = it->get<std::string>();
    return true;
}

bool parseBBox(const json& det, std::array<double, 4>& box)
{
    if (!det.is_object()) return false;
    auto it = det.find("bbox");
    if (it == det.end() || !it->is_array() || it->size() != 4) return false;
    for (size_t i = 0; i < box.size(); ++i) {
        if (!(*it)[i].is_number()) return false;
        const double v = (*it)[i].get<double>();
        if (!std::isfinite(v)) return false;
        box[i] = v;
    }
    return true;
}

std::string safeString(const json& obj, const char* key, std::string_view fallback)
{
    if (!obj.is_object()) return std::string(fallback);
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return std::string(fallback);
    return it->get<std::string>();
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

void* preCreate()
{
    try {
        return std::make_unique<PreprocessState>().release();
    } catch (...) {
        return nullptr;
    }
}

void preDestroy(void* p)
{
    try {
        delete static_cast<PreprocessState*>(p);
    } catch (...) {
    }
}

int preConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<PreprocessState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid cv.preprocess config JSON");
            return -1;
        }
        PreprocessState next;
        if (j.contains("roi")) {
            const auto& r = j["roi"];
            if (!r.is_array() || r.size() != 4) {
                copyErr(err, errLen, "roi must be [x, y, w, h]");
                return -1;
            }
            int vals[4] = {};
            for (size_t i = 0; i < 4; ++i) {
                if (!r[i].is_number_integer() && !r[i].is_number_unsigned()) {
                    copyErr(err, errLen, "roi entries must be integers");
                    return -1;
                }
                const int64_t v = r[i].get<int64_t>();
                if (v < -1000000 || v > 1000000) {
                    copyErr(err, errLen, "roi entry out of range");
                    return -1;
                }
                vals[i] = static_cast<int>(v);
            }
            next.roiX = vals[0];
            next.roiY = vals[1];
            next.roiW = vals[2];
            next.roiH = vals[3];
            if (next.roiW < 0 || next.roiH < 0 ||
                ((next.roiW > 0) != (next.roiH > 0))) {
                copyErr(err, errLen, "roi width and height must both be positive or both zero");
                return -1;
            }
        }
        if (!readInt(j, "resize_width", 0, 4096, next.outW) ||
            !readInt(j, "resize_height", 0, 4096, next.outH) ||
            !readInt(j, "blur_kernel", 0, 31, next.blurKernel) ||
            !readBool(j, "grayscale", next.grayscale)) {
            copyErr(err, errLen, "invalid cv.preprocess config field");
            return -1;
        }
        if ((next.outW == 0) != (next.outH == 0)) {
            copyErr(err, errLen, "resize_width and resize_height must both be 0 or positive");
            return -1;
        }
        *st = next;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("cv.preprocess configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "cv.preprocess configure failed: unknown error");
        return -1;
    }
}

int preProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<PreprocessState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        if (!ctx) {
            copyErr(err, errLen, "empty frame context");
            return -1;
        }
        std::string verr;
        if (!validateImage(ctx->image, verr)) {
            copyErr(err, errLen, verr);
            return -1;
        }
        cv::Mat converted;
        cv::Mat img = normalizeInputMat(ctx->image, converted);

        if (st->roiW > 0 && st->roiH > 0) {
            const int x = std::clamp(st->roiX, 0, std::max(0, img.cols - 1));
            const int y = std::clamp(st->roiY, 0, std::max(0, img.rows - 1));
            const int w = std::clamp(st->roiW, 1, img.cols - x);
            const int h = std::clamp(st->roiH, 1, img.rows - y);
            img = img(cv::Rect(x, y, w, h));
        }
        if (st->outW > 0 && st->outH > 0 && (img.cols != st->outW || img.rows != st->outH)) {
            cv::Mat resized;
            cv::resize(img, resized, cv::Size(st->outW, st->outH));
            img = resized;
        }
        if (st->blurKernel >= 3) {
            const int k = (st->blurKernel % 2 == 0) ? st->blurKernel + 1 : st->blurKernel;
            cv::Mat blurred;
            cv::GaussianBlur(img, blurred, cv::Size(k, k), 0.0);
            img = blurred;
        }
        FrameDAGPixelFormat outFmt =
            (img.channels() == 1) ? FRAMEDAG_PIX_GRAY8 : FRAMEDAG_PIX_BGR8;
        if (st->grayscale && img.channels() == 3) {
            cv::Mat gray;
            cv::cvtColor(img, gray, cv::COLOR_BGR2GRAY);
            img = gray;
            outFmt = FRAMEDAG_PIX_GRAY8;
        }
        writeOutputMat(ctx, img, outFmt);
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("cv.preprocess failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "cv.preprocess failed: unknown error");
        return -1;
    }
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

void* ctrCreate()
{
    try {
        return std::make_unique<ContourState>().release();
    } catch (...) {
        return nullptr;
    }
}

void ctrDestroy(void* p)
{
    try {
        delete static_cast<ContourState*>(p);
    } catch (...) {
    }
}

int ctrConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ContourState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid cv.threshold_contour config JSON");
            return -1;
        }
        ContourState next;
        if (!readInt(j, "threshold", 0, 255, next.threshold) ||
            !readBool(j, "use_otsu", next.useOtsu) ||
            !readBool(j, "invert", next.invert) ||
            !readInt(j, "min_area", 1, 500000, next.minArea) ||
            !readInt(j, "max_area", 10, 5000000, next.maxArea) ||
            !readNumber(j, "mm_per_pixel", 0.0001, 10.0, next.mmPerPixel) ||
            !readString(j, "label", next.label)) {
            copyErr(err, errLen, "invalid cv.threshold_contour config field");
            return -1;
        }
        if (next.minArea > next.maxArea) {
            copyErr(err, errLen, "min_area must not exceed max_area");
            return -1;
        }
        *st = std::move(next);
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen,
                std::string("cv.threshold_contour configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "cv.threshold_contour configure failed: unknown error");
        return -1;
    }
}

int ctrProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ContourState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        if (!ctx) {
            copyErr(err, errLen, "empty frame context");
            return -1;
        }
        std::string verr;
        if (!validateImage(ctx->image, verr)) {
            copyErr(err, errLen, verr);
            return -1;
        }
        cv::Mat converted;
        cv::Mat src = normalizeInputMat(ctx->image, converted);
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
            const std::string detId =
                "cv_" + std::to_string(ctx->frame_id) + "_" + std::to_string(idx++);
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
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("cv.threshold_contour failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "cv.threshold_contour failed: unknown error");
        return -1;
    }
}

// ---------- 3. cv.geometry_measure (industrial OK/NG tolerance check) ----------
struct MeasureState {
    double mmPerPixel = 0.05;
    double minWidthMm = 1.0;
    double maxWidthMm = 20.0;
    int maxDefects = 0;
};

void* measCreate()
{
    try {
        return std::make_unique<MeasureState>().release();
    } catch (...) {
        return nullptr;
    }
}

void measDestroy(void* p)
{
    try {
        delete static_cast<MeasureState*>(p);
    } catch (...) {
    }
}

int measConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<MeasureState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid cv.geometry_measure config JSON");
            return -1;
        }
        MeasureState next;
        if (!readNumber(j, "mm_per_pixel", 0.0001, 10.0, next.mmPerPixel) ||
            !readNumber(j, "min_width_mm", 0.0, 500.0, next.minWidthMm) ||
            !readNumber(j, "max_width_mm", 0.0, 500.0, next.maxWidthMm) ||
            !readInt(j, "max_defects", -1, 100, next.maxDefects)) {
            copyErr(err, errLen, "invalid cv.geometry_measure config field");
            return -1;
        }
        if (next.minWidthMm > next.maxWidthMm) {
            copyErr(err, errLen, "min_width_mm must not exceed max_width_mm");
            return -1;
        }
        *st = next;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen,
                std::string("cv.geometry_measure configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "cv.geometry_measure configure failed: unknown error");
        return -1;
    }
}

int measProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<MeasureState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        if (!ctx) {
            copyErr(err, errLen, "empty frame context");
            return -1;
        }
        json ann = parseAnn(ctx->annotations_json);
        bool allOk = true;
        std::string reason;

        int count = 0;
        for (const auto& d : ann["detections"]) {
            std::array<double, 4> box{};
            if (!parseBBox(d, box)) continue;
            const double wPx = box[2] - box[0];
            const double wMm = wPx * st->mmPerPixel;
            const bool pass = (wMm >= st->minWidthMm && wMm <= st->maxWidthMm);
            const std::string label = safeString(d, "label", "obj");
            ann["measurements"].push_back(json{
                {"name", label + "_span"},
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
                {"payload",
                 {{"count", count}, {"max_defects", st->maxDefects}, {"reason", reason}}},
            });
        }
        ann["judgement"] = {{"ok", allOk}, {"reason", reason}};
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("cv.geometry_measure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "cv.geometry_measure failed: unknown error");
        return -1;
    }
}

FRAMEDAG_TYPED_WRAPPER(pre, preCreate, preConfigure, preProcess, preDestroy)
FRAMEDAG_TYPED_WRAPPER(ctr, ctrCreate, ctrConfigure, ctrProcess, ctrDestroy)
FRAMEDAG_TYPED_WRAPPER(meas, measCreate, measConfigure, measProcess, measDestroy)

static const FrameDAGNodePort kPreIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("resize_width", "Int", "Resize Width", "0", R"({"minimum":0,"maximum":4096})", "{}"),
    FRAMEDAG_PORT_PARAM("resize_height", "Int", "Resize Height", "0", R"({"minimum":0,"maximum":4096})", "{}"),
    FRAMEDAG_PORT_PARAM("blur_kernel", "Int", "Gaussian Blur Kernel", "0", R"({"minimum":0,"maximum":31})", "{}"),
    FRAMEDAG_PORT_PARAM("grayscale", "Bool", "Convert to Grayscale", "false", "{}", "{}"),
};
static const FrameDAGNodePort kCtrIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("threshold", "Int", "Binarization Threshold", "160", R"({"minimum":0,"maximum":255})", R"({"widget":"slider","step":1})"),
    FRAMEDAG_PORT_PARAM("use_otsu", "Bool", "Auto Otsu Threshold", "true", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("invert", "Bool", "Invert Foreground/Background", "false", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("min_area", "Int", "Min Area (px²)", "150", R"({"minimum":1,"maximum":500000})", "{}"),
    FRAMEDAG_PORT_PARAM("max_area", "Int", "Max Area (px²)", "500000", R"({"minimum":10,"maximum":5000000})", "{}"),
    FRAMEDAG_PORT_PARAM("mm_per_pixel", "Float", "Pixel Scale (mm/px)", "0.05", R"({"minimum":0.0001,"maximum":10})", "{}"),
    FRAMEDAG_PORT_PARAM("label", "String", "Detection Label", "\"blob_defect\"", "{}", "{}"),
};
static const FrameDAGNodePort kMeasIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("mm_per_pixel", "Float", "Pixel Scale (mm/px)", "0.05", R"({"minimum":0.0001,"maximum":10})", "{}"),
    FRAMEDAG_PORT_PARAM("min_width_mm", "Float", "Min Width Tolerance (mm)", "1.0", R"({"minimum":0,"maximum":500})", "{}"),
    FRAMEDAG_PORT_PARAM("max_width_mm", "Float", "Max Width Tolerance (mm)", "20.0", R"({"minimum":0,"maximum":500})", "{}"),
    FRAMEDAG_PORT_PARAM("max_defects", "Int", "Max Allowed Defects", "0", R"({"minimum":-1,"maximum":100})", "{}"),
};
static const FrameDAGNodePort kFrameOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOperators[] = {
    {
        "cv.preprocess", "Image Preprocess", "preprocess", "cpp",
        "ROI crop, resize, Gaussian blur and grayscale conversion (OpenCV)", "none",
        kPreIn, std::size(kPreIn), kFrameOut, std::size(kFrameOut),
        preTypedCreate, preTypedConfigure, preTypedConfigure, preTypedProcess,
        preTypedDestroy, preTypedRelease,
    },
    {
        "cv.threshold_contour", "Threshold & Contour Defect Detection", "cv_classic", "cpp",
        "Otsu/fixed threshold binarization with contour extraction and pixel area measurement (OpenCV)", "none",
        kCtrIn, std::size(kCtrIn), kFrameOut, std::size(kFrameOut),
        ctrTypedCreate, ctrTypedConfigure, ctrTypedConfigure, ctrTypedProcess,
        ctrTypedDestroy, ctrTypedRelease,
    },
    {
        "cv.geometry_measure", "Geometric Measurement & Tolerance", "logic", "cpp",
        "Convert detection boxes to physical millimeter dimensions and evaluate OK/NG tolerance and count", "none",
        kMeasIn, std::size(kMeasIn), kFrameOut, std::size(kFrameOut),
        measTypedCreate, measTypedConfigure, measTypedConfigure, measTypedProcess,
        measTypedDestroy, measTypedRelease,
    },
};

} // namespace

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGNodeDescriptor* framedag_register_operators(
    size_t* out_count)
{
    if (out_count) {
        *out_count = std::size(kOperators);
    }
    return kOperators;
}

extern "C" FRAMEDAG_PLUGIN_EXPORT const char* framedag_plugin_capabilities()
{
    return R"({"provider":"opencv","backends":["opencv"]})";
}
