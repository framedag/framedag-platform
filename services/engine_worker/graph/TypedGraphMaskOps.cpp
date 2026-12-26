// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraphInternal.h"

#include <algorithm>
#include <cmath>

#include <opencv2/imgproc.hpp>

namespace framedag_engine::typed_graph::detail {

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


} // namespace framedag_engine::typed_graph::detail
