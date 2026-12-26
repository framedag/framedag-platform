// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraphInternal.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

#include <opencv2/imgproc.hpp>

namespace framedag_engine::typed_graph::detail {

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


} // namespace framedag_engine::typed_graph::detail
