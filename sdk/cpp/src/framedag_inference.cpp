// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <framedag_sdk/framedag_inference.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <numeric>

#include <opencv2/imgproc.hpp>

namespace framedag_sdk::inference {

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
    if (!s.empty()) std::memcpy(p.get(), s.data(), s.size());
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
    ctx->out_width = 0;
    ctx->out_height = 0;
    ctx->out_channels = 0;
    ctx->out_stride = 0;
}

bool validateImageView(const FrameDAGImageView& image, std::string* errorOut)
{
    auto fail = [&](std::string_view msg) {
        if (errorOut) *errorOut = std::string(msg);
        return false;
    };
    if (!image.data) return fail("empty input image");
    if (image.width <= 0 || image.height <= 0) return fail("invalid image dimensions");
    if (image.channels != 1 && image.channels != 3) return fail("unsupported image channels");
    if (image.stride < image.width * image.channels) return fail("invalid image stride");
    switch (image.format) {
        case FRAMEDAG_PIX_BGR8:
        case FRAMEDAG_PIX_RGB8:
            if (image.channels != 3) return fail("expected 3-channel image");
            return true;
        case FRAMEDAG_PIX_GRAY8:
            if (image.channels != 1) return fail("expected 1-channel image");
            return true;
        case FRAMEDAG_PIX_FLOAT32_CHW:
        case FRAMEDAG_PIX_NV12:
        case FRAMEDAG_PIX_I420:
            return fail("unsupported image pixel format (expected BGR8/RGB8/GRAY8)");
    }
    return fail("unknown image pixel format");
}

nlohmann::json parseAnnotations(const char* jsonStr)
{
    auto j = (jsonStr && *jsonStr) ? nlohmann::json::parse(jsonStr, nullptr, false)
                                   : nlohmann::json::object();
    if (j.is_discarded() || !j.is_object()) j = nlohmann::json::object();
    if (!j.contains("detections") || !j["detections"].is_array()) {
        j["detections"] = nlohmann::json::array();
    }
    if (!j.contains("classifications") || !j["classifications"].is_array()) {
        j["classifications"] = nlohmann::json::array();
    }
    return j;
}

nlohmann::json parseBackendOptions(const nlohmann::json& value)
{
    if (value.is_object()) return value;
    if (value.is_string()) {
        auto j = nlohmann::json::parse(value.get<std::string>(), nullptr, false);
        if (j.is_object()) return j;
    }
    return nlohmann::json::object();
}

std::unordered_map<std::string, std::string> backendOptionsToStrings(
    const nlohmann::json& options)
{
    std::unordered_map<std::string, std::string> out;
    if (!options.is_object()) return out;
    for (const auto& [key, v] : options.items()) {
        if (v.is_string()) {
            out[key] = v.get<std::string>();
        } else if (v.is_boolean()) {
            out[key] = v.get<bool>() ? "1" : "0";
        } else if (v.is_number_integer()) {
            out[key] = std::to_string(v.get<int64_t>());
        } else if (v.is_number_unsigned()) {
            out[key] = std::to_string(v.get<uint64_t>());
        } else if (v.is_number_float()) {
            out[key] = std::to_string(v.get<double>());
        } else if (!v.is_null()) {
            out[key] = v.dump();
        }
    }
    return out;
}

std::vector<std::string> parseLabels(const nlohmann::json& config,
                                     const std::vector<std::string>& defaults)
{
    if (!config.is_object() || !config.contains("labels") || !config["labels"].is_array()) {
        return defaults;
    }
    std::vector<std::string> labels;
    for (const auto& l : config["labels"]) {
        if (l.is_string()) labels.push_back(l.get<std::string>());
    }
    return labels;
}

void prepareLetterboxNchw(const cv::Mat& srcBgr,
                          int targetW,
                          int targetH,
                          std::vector<float>& nchwOut,
                          float& scaleOut,
                          int& padXOut,
                          int& padYOut)
{
    if (srcBgr.empty() || targetW <= 0 || targetH <= 0) {
        nchwOut.clear();
        scaleOut = 1.0f;
        padXOut = 0;
        padYOut = 0;
        return;
    }
    const float r = std::min(static_cast<float>(targetW) / srcBgr.cols,
                             static_cast<float>(targetH) / srcBgr.rows);
    const int newW = std::max(1, static_cast<int>(std::round(srcBgr.cols * r)));
    const int newH = std::max(1, static_cast<int>(std::round(srcBgr.rows * r)));
    padXOut = (targetW - newW) / 2;
    padYOut = (targetH - newH) / 2;
    scaleOut = r;

    cv::Mat resized;
    cv::resize(srcBgr, resized, cv::Size(newW, newH));
    cv::Mat canvas(targetH, targetW, CV_8UC3, cv::Scalar(114, 114, 114));
    resized.copyTo(canvas(cv::Rect(padXOut, padYOut, newW, newH)));

    cv::Mat rgb;
    cv::cvtColor(canvas, rgb, cv::COLOR_BGR2RGB);

    const size_t plane = static_cast<size_t>(targetW) * static_cast<size_t>(targetH);
    nchwOut.resize(plane * 3);
    for (int y = 0; y < targetH; ++y) {
        const auto* row = rgb.ptr<cv::Vec3b>(y);
        for (int x = 0; x < targetW; ++x) {
            const size_t idx = static_cast<size_t>(y) * targetW + x;
            nchwOut[idx] = row[x][0] / 255.0f;
            nchwOut[plane + idx] = row[x][1] / 255.0f;
            nchwOut[plane * 2 + idx] = row[x][2] / 255.0f;
        }
    }
}

namespace {

struct RawDet {
    int classId = 0;
    float score = 0.0f;
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
};

float boxIoU(const RawDet& a, const RawDet& b)
{
    const float x1 = std::max(a.x1, b.x1);
    const float y1 = std::max(a.y1, b.y1);
    const float x2 = std::min(a.x2, b.x2);
    const float y2 = std::min(a.y2, b.y2);
    const float inter = std::max(0.0f, x2 - x1) * std::max(0.0f, y2 - y1);
    const float areaA = std::max(0.0f, a.x2 - a.x1) * std::max(0.0f, a.y2 - a.y1);
    const float areaB = std::max(0.0f, b.x2 - b.x1) * std::max(0.0f, b.y2 - b.y1);
    const float uni = areaA + areaB - inter;
    return uni > 1e-5f ? (inter / uni) : 0.0f;
}

std::vector<RawDet> nms(std::vector<RawDet> dets, float iouThresh)
{
    std::sort(dets.begin(), dets.end(),
              [](const RawDet& a, const RawDet& b) { return a.score > b.score; });
    std::vector<RawDet> keep;
    std::vector<bool> suppressed(dets.size(), false);
    for (size_t i = 0; i < dets.size(); ++i) {
        if (suppressed[i]) continue;
        keep.push_back(dets[i]);
        for (size_t j = i + 1; j < dets.size(); ++j) {
            if (!suppressed[j] && dets[i].classId == dets[j].classId &&
                boxIoU(dets[i], dets[j]) > iouThresh) {
                suppressed[j] = true;
            }
        }
    }
    return keep;
}

} // namespace

void appendYoloDetections(nlohmann::json& ann,
                          const float* outPtr,
                          const std::vector<int64_t>& shape,
                          const std::vector<std::string>& labels,
                          float conf,
                          float iou,
                          int srcWidth,
                          int srcHeight,
                          float scale,
                          int padX,
                          int padY,
                          const std::string& idPrefix)
{
    if (!outPtr || scale <= 0.0f || srcWidth <= 0 || srcHeight <= 0) return;
    std::vector<RawDet> rawDets;
    if (shape.size() == 3 && shape[2] == 6 && shape[0] > 0 && shape[1] > 0) {
        // [1, N, 6] => x1, y1, x2, y2, score, class_id
        const int64_t n = shape[1];
        if (n > std::numeric_limits<int64_t>::max() / 6) return;
        for (int64_t i = 0; i < n; ++i) {
            const float* row = outPtr + i * 6;
            const float sc = row[4];
            if (sc < conf) continue;
            RawDet d;
            d.x1 = std::clamp((row[0] - padX) / scale, 0.0f, static_cast<float>(srcWidth));
            d.y1 = std::clamp((row[1] - padY) / scale, 0.0f, static_cast<float>(srcHeight));
            d.x2 = std::clamp((row[2] - padX) / scale, 0.0f, static_cast<float>(srcWidth));
            d.y2 = std::clamp((row[3] - padY) / scale, 0.0f, static_cast<float>(srcHeight));
            d.score = sc;
            d.classId = static_cast<int>(std::round(row[5]));
            rawDets.push_back(d);
        }
    } else if (shape.size() == 3 && shape[1] >= 5 && shape[0] > 0 && shape[2] > 0) {
        // YOLOv8/11 [1, 4+C, N]
        const int64_t dims = shape[1];
        const int64_t numClasses = dims - 4;
        const int64_t n = shape[2];
        if (dims > std::numeric_limits<int64_t>::max() / n) return;
        for (int64_t i = 0; i < n; ++i) {
            int bestCls = 0;
            float bestScore = 0.0f;
            for (int64_t c = 0; c < numClasses; ++c) {
                const float sc = outPtr[(4 + c) * n + i];
                if (sc > bestScore) {
                    bestScore = sc;
                    bestCls = static_cast<int>(c);
                }
            }
            if (bestScore < conf) continue;
            const float cx = outPtr[0 * n + i];
            const float cy = outPtr[1 * n + i];
            const float w = outPtr[2 * n + i];
            const float h = outPtr[3 * n + i];
            RawDet d;
            d.x1 = std::clamp(((cx - w * 0.5f) - padX) / scale, 0.0f,
                              static_cast<float>(srcWidth));
            d.y1 = std::clamp(((cy - h * 0.5f) - padY) / scale, 0.0f,
                              static_cast<float>(srcHeight));
            d.x2 = std::clamp(((cx + w * 0.5f) - padX) / scale, 0.0f,
                              static_cast<float>(srcWidth));
            d.y2 = std::clamp(((cy + h * 0.5f) - padY) / scale, 0.0f,
                              static_cast<float>(srcHeight));
            d.score = bestScore;
            d.classId = bestCls;
            rawDets.push_back(d);
        }
    }

    const auto kept = nms(std::move(rawDets), iou);
    int idx = 0;
    for (const auto& d : kept) {
        const std::string lbl = (d.classId >= 0 && static_cast<size_t>(d.classId) < labels.size())
                                    ? labels[static_cast<size_t>(d.classId)]
                                    : ("cls_" + std::to_string(d.classId));
        ann["detections"].push_back(nlohmann::json{
            {"id", idPrefix + "_" + std::to_string(idx++)},
            {"class_id", d.classId},
            {"label", lbl},
            {"score", std::round(d.score * 1000.0f) / 1000.0f},
            {"bbox", nlohmann::json::array({d.x1, d.y1, d.x2, d.y2})},
            {"track_id", -1},
        });
    }
}

void appendTop1Classification(nlohmann::json& ann,
                              std::span<const float> data,
                              const std::vector<std::string>& labels)
{
    if (data.empty()) return;
    const float* ptr = data.data();
    const size_t total = data.size();
    size_t bestIdx = 0;
    float bestVal = -1e9f;
    for (size_t i = 0; i < total; ++i) {
        if (ptr[i] > bestVal) {
            bestVal = ptr[i];
            bestIdx = i;
        }
    }
    const std::string lbl = bestIdx < labels.size() ? labels[bestIdx]
                                                     : ("cls_" + std::to_string(bestIdx));
    ann["classifications"].push_back(nlohmann::json{
        {"class_id", bestIdx},
        {"label", lbl},
        {"score", bestVal},
    });
}

void appendTop1Classification(nlohmann::json& ann,
                              const float* data,
                              size_t total,
                              const std::vector<std::string>& labels)
{
    if (!data || total == 0) return;
    appendTop1Classification(ann, std::span<const float>(data, total), labels);
}


void appendInferenceRun(nlohmann::json& ann,
                        const std::string& operatorType,
                        const std::string& runtime,
                        const std::string& backend,
                        const std::string& precision,
                        const std::string& task,
                        const std::string& modelId,
                        const std::string& modelPath)
{
    if (!ann.is_object()) ann = nlohmann::json::object();
    if (!ann.contains("inference_runs") || !ann["inference_runs"].is_array()) {
        ann["inference_runs"] = nlohmann::json::array();
    }
    nlohmann::json run = {
        {"operatorType", operatorType},
        {"runtime", runtime},
        {"backend", backend},
        {"precision", precision},
        {"task", task},
    };
    if (!modelId.empty()) run["modelId"] = modelId;
    if (!modelPath.empty()) run["modelPath"] = modelPath;
    ann["inference_runs"].push_back(std::move(run));
}

nlohmann::json buildBenchmarkResult(const std::string& backend,
                                    const std::string& resolvedBackend,
                                    std::vector<double> latenciesMs,
                                    int warmupRuns,
                                    const nlohmann::json& inputNames,
                                    const nlohmann::json& outputNames,
                                    const nlohmann::json& inputShapes,
                                    const nlohmann::json& outputShapes)
{
    latenciesMs.erase(
        std::remove_if(latenciesMs.begin(), latenciesMs.end(),
                       [](double v) { return !std::isfinite(v) || v < 0.0; }),
        latenciesMs.end());
    std::sort(latenciesMs.begin(), latenciesMs.end());
    auto percentile = [&latenciesMs](double p) -> double {
        if (latenciesMs.empty()) return 0.0;
        const double idx = p * static_cast<double>(latenciesMs.size() - 1);
        const size_t lo = static_cast<size_t>(idx);
        const size_t hi = std::min(lo + 1, latenciesMs.size() - 1);
        const double frac = idx - static_cast<double>(lo);
        return latenciesMs[lo] * (1.0 - frac) + latenciesMs[hi] * frac;
    };
    const double meanMs =
        latenciesMs.empty()
            ? 0.0
            : std::accumulate(latenciesMs.begin(), latenciesMs.end(), 0.0) /
                  static_cast<double>(latenciesMs.size());
    return nlohmann::json{
        {"backend", backend},
        {"resolvedBackend", resolvedBackend},
        {"fps", meanMs > 1e-9 ? 1000.0 / meanMs : 0.0},
        {"meanMs", meanMs},
        {"minMs", latenciesMs.empty() ? 0.0 : latenciesMs.front()},
        {"maxMs", latenciesMs.empty() ? 0.0 : latenciesMs.back()},
        {"p50Ms", percentile(0.50)},
        {"p95Ms", percentile(0.95)},
        {"p99Ms", percentile(0.99)},
        {"runs", latenciesMs.size()},
        {"warmupRuns", std::max(0, warmupRuns)},
        {"inputNames", inputNames},
        {"outputNames", outputNames},
        {"inputShapes", inputShapes},
        {"outputShapes", outputShapes},
    };
}

} // namespace framedag_sdk::inference
