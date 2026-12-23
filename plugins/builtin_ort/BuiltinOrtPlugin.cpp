// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>
#include <onnxruntime_cxx_api.h>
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
}

json parseAnn(const char* s)
{
    auto j = (s && *s) ? json::parse(s, nullptr, false) : json::object();
    if (j.is_discarded() || !j.is_object()) j = json::object();
    if (!j.contains("detections") || !j["detections"].is_array()) j["detections"] = json::array();
    if (!j.contains("classifications") || !j["classifications"].is_array()) j["classifications"] = json::array();
    return j;
}

struct CachedSession {
    std::unique_ptr<Ort::Session> session;
    std::string inputName;
    std::vector<int64_t> inputShape; // NCHW
    std::string outputName;
    std::vector<int64_t> outputShape;
    std::mutex runMutex;
};

class ModelSessionPool {
public:
    static ModelSessionPool& instance()
    {
        static ModelSessionPool pool;
        return pool;
    }

    std::shared_ptr<CachedSession> acquire(const std::string& modelPath,
                                           const std::string& backend,
                                           std::string& errorOut)
    {
        const std::string key = backend + "|" + modelPath;
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(key);
        if (it != m_sessions.end()) {
            return it->second;
        }
        try {
            Ort::SessionOptions opts;
            opts.SetIntraOpNumThreads(2);
            opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            if (backend == "cuda") {
                // Reserved hook for GPU builds; falls back cleanly to CPU EP when CUDA EP is absent.
            }
            auto cs = std::make_shared<CachedSession>();
            cs->session = std::make_unique<Ort::Session>(m_env, modelPath.c_str(), opts);

            Ort::AllocatorWithDefaultOptions alloc;
            auto inName = cs->session->GetInputNameAllocated(0, alloc);
            cs->inputName = inName.get();
            cs->inputShape = cs->session->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();

            auto outName = cs->session->GetOutputNameAllocated(0, alloc);
            cs->outputName = outName.get();
            cs->outputShape = cs->session->GetOutputTypeInfo(0).GetTensorTypeAndShapeInfo().GetShape();

            m_sessions[key] = cs;
            return cs;
        } catch (const std::exception& ex) {
            errorOut = std::string("ONNX Runtime load failed: ") + ex.what();
            return nullptr;
        }
    }

private:
    ModelSessionPool()
        : m_env(ORT_LOGGING_LEVEL_WARNING, "FrameDAGORT")
    {
    }

    Ort::Env m_env;
    std::mutex m_mutex;
    std::unordered_map<std::string, std::shared_ptr<CachedSession>> m_sessions;
};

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

void prepareLetterboxNchw(const cv::Mat& srcBgr,
                          int targetW,
                          int targetH,
                          std::vector<float>& nchwOut,
                          float& scaleOut,
                          int& padXOut,
                          int& padYOut)
{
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

// ---------- 1. ort.yolo_detect ----------
struct YoloState {
    std::string modelPath;
    std::string modelId;
    std::string backend = "cpu";
    int inputW = 640;
    int inputH = 640;
    float conf = 0.35f;
    float iou = 0.50f;
    std::vector<std::string> labels = {"object", "defect", "person"};
    std::shared_ptr<CachedSession> session;
};

void* yoloCreate() { return new YoloState(); }
void yoloDestroy(void* p) { delete static_cast<YoloState*>(p); }
int yoloConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    auto* st = static_cast<YoloState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        const std::string prevPath = st->modelPath;
        const std::string prevBackend = st->backend;
        st->modelPath = j.value("model_path", st->modelPath);
        st->modelId = j.value("model_id", st->modelId);
        st->backend = j.value("backend", st->backend);
        st->inputW = j.value("input_width", st->inputW);
        st->inputH = j.value("input_height", st->inputH);
        st->conf = j.value("conf", st->conf);
        st->iou = j.value("iou", st->iou);
        if (j.contains("labels") && j["labels"].is_array()) {
            st->labels.clear();
            for (const auto& l : j["labels"]) {
                if (l.is_string()) st->labels.push_back(l.get<std::string>());
            }
        }
        if (!st->modelPath.empty() &&
            (st->modelPath != prevPath || st->backend != prevBackend || !st->session)) {
            std::string loadErr;
            st->session = ModelSessionPool::instance().acquire(st->modelPath, st->backend, loadErr);
            if (!st->session) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (st->session->inputShape.size() == 4) {
                if (st->session->inputShape[2] > 0) st->inputH = static_cast<int>(st->session->inputShape[2]);
                if (st->session->inputShape[3] > 0) st->inputW = static_cast<int>(st->session->inputShape[3]);
            }
        }
    }
    return 0;
}

int yoloProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    auto* st = static_cast<YoloState*>(p);
    if (!ctx || !ctx->image.data) {
        copyErr(err, errLen, "empty input image");
        return -1;
    }
    if (!st->session) {
        copyErr(err, errLen, "ort.yolo_detect model not loaded (set model_path or model_id)");
        return -1;
    }
    cv::Mat src(ctx->image.height, ctx->image.width,
                ctx->image.channels == 1 ? CV_8UC1 : CV_8UC3,
                ctx->image.data, static_cast<size_t>(ctx->image.stride));
    cv::Mat bgr;
    if (src.channels() == 1) cv::cvtColor(src, bgr, cv::COLOR_GRAY2BGR);
    else bgr = src;

    std::vector<float> inputData;
    float scale = 1.0f;
    int padX = 0, padY = 0;
    prepareLetterboxNchw(bgr, st->inputW, st->inputH, inputData, scale, padX, padY);

    std::vector<int64_t> inShape = {1, 3, st->inputH, st->inputW};
    Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
        memInfo, inputData.data(), inputData.size(), inShape.data(), inShape.size());

    const char* inNames[] = {st->session->inputName.c_str()};
    const char* outNames[] = {st->session->outputName.c_str()};

    std::vector<Ort::Value> outputs;
    try {
        std::lock_guard<std::mutex> lock(st->session->runMutex);
        outputs = st->session->session->Run(
            Ort::RunOptions{nullptr}, inNames, &inputTensor, 1, outNames, 1);
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("ORT Run failed: ") + ex.what());
        return -1;
    }

    auto& outTensor = outputs[0];
    const auto info = outTensor.GetTensorTypeAndShapeInfo();
    const auto shape = info.GetShape();
    const float* outPtr = outTensor.GetTensorData<float>();

    std::vector<RawDet> rawDets;
    if (shape.size() == 3 && shape[2] == 6) {
        // [1, N, 6] => x1, y1, x2, y2, score, class_id
        const int64_t n = shape[1];
        for (int64_t i = 0; i < n; ++i) {
            const float* row = outPtr + i * 6;
            const float sc = row[4];
            if (sc < st->conf) continue;
            RawDet d;
            d.x1 = std::clamp((row[0] - padX) / scale, 0.0f, static_cast<float>(bgr.cols));
            d.y1 = std::clamp((row[1] - padY) / scale, 0.0f, static_cast<float>(bgr.rows));
            d.x2 = std::clamp((row[2] - padX) / scale, 0.0f, static_cast<float>(bgr.cols));
            d.y2 = std::clamp((row[3] - padY) / scale, 0.0f, static_cast<float>(bgr.rows));
            d.score = sc;
            d.classId = static_cast<int>(std::round(row[5]));
            rawDets.push_back(d);
        }
    } else if (shape.size() == 3 && shape[1] >= 5) {
        // YOLOv8/11 [1, 4+C, N]
        const int64_t dims = shape[1];
        const int64_t numClasses = dims - 4;
        const int64_t n = shape[2];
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
            if (bestScore < st->conf) continue;
            const float cx = outPtr[0 * n + i];
            const float cy = outPtr[1 * n + i];
            const float w = outPtr[2 * n + i];
            const float h = outPtr[3 * n + i];
            RawDet d;
            d.x1 = std::clamp(((cx - w * 0.5f) - padX) / scale, 0.0f, static_cast<float>(bgr.cols));
            d.y1 = std::clamp(((cy - h * 0.5f) - padY) / scale, 0.0f, static_cast<float>(bgr.rows));
            d.x2 = std::clamp(((cx + w * 0.5f) - padX) / scale, 0.0f, static_cast<float>(bgr.cols));
            d.y2 = std::clamp(((cy + h * 0.5f) - padY) / scale, 0.0f, static_cast<float>(bgr.rows));
            d.score = bestScore;
            d.classId = bestCls;
            rawDets.push_back(d);
        }
    }

    const auto kept = nms(std::move(rawDets), st->iou);
    json ann = parseAnn(ctx->annotations_json);
    int idx = 0;
    for (const auto& d : kept) {
        const std::string lbl = (d.classId >= 0 && static_cast<size_t>(d.classId) < st->labels.size())
                                    ? st->labels[static_cast<size_t>(d.classId)]
                                    : ("cls_" + std::to_string(d.classId));
        ann["detections"].push_back(json{
            {"id", "ort_" + std::to_string(ctx->frame_id) + "_" + std::to_string(idx++)},
            {"class_id", d.classId},
            {"label", lbl},
            {"score", std::round(d.score * 1000.0f) / 1000.0f},
            {"bbox", json::array({d.x1, d.y1, d.x2, d.y2})},
            {"track_id", -1},
        });
    }
    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

// ---------- 2. ort.classifier ----------
struct ClsState {
    std::string modelPath;
    std::string backend = "cpu";
    int inputW = 224;
    int inputH = 224;
    std::vector<std::string> labels = {"ok", "ng"};
    std::shared_ptr<CachedSession> session;
};

void* clsCreate() { return new ClsState(); }
void clsDestroy(void* p) { delete static_cast<ClsState*>(p); }
int clsConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    auto* st = static_cast<ClsState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->modelPath = j.value("model_path", st->modelPath);
        st->backend = j.value("backend", st->backend);
        if (j.contains("labels") && j["labels"].is_array()) {
            st->labels.clear();
            for (const auto& l : j["labels"]) {
                if (l.is_string()) st->labels.push_back(l.get<std::string>());
            }
        }
        if (!st->modelPath.empty()) {
            std::string loadErr;
            st->session = ModelSessionPool::instance().acquire(st->modelPath, st->backend, loadErr);
            if (!st->session) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (st->session->inputShape.size() == 4) {
                if (st->session->inputShape[2] > 0) st->inputH = static_cast<int>(st->session->inputShape[2]);
                if (st->session->inputShape[3] > 0) st->inputW = static_cast<int>(st->session->inputShape[3]);
            }
        }
    }
    return 0;
}

int clsProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    auto* st = static_cast<ClsState*>(p);
    if (!ctx || !ctx->image.data || !st->session) {
        copyErr(err, errLen, "ort.classifier missing image or model");
        return -1;
    }
    cv::Mat src(ctx->image.height, ctx->image.width,
                ctx->image.channels == 1 ? CV_8UC1 : CV_8UC3,
                ctx->image.data, static_cast<size_t>(ctx->image.stride));
    cv::Mat bgr = (src.channels() == 1) ? [&] { cv::Mat tmp; cv::cvtColor(src, tmp, cv::COLOR_GRAY2BGR); return tmp; }() : src;

    std::vector<float> inputData;
    float scale = 1.0f;
    int px = 0, py = 0;
    prepareLetterboxNchw(bgr, st->inputW, st->inputH, inputData, scale, px, py);

    std::vector<int64_t> inShape = {1, 3, st->inputH, st->inputW};
    Ort::MemoryInfo memInfo = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
        memInfo, inputData.data(), inputData.size(), inShape.data(), inShape.size());
    const char* inNames[] = {st->session->inputName.c_str()};
    const char* outNames[] = {st->session->outputName.c_str()};

    std::vector<Ort::Value> outputs;
    try {
        std::lock_guard<std::mutex> lock(st->session->runMutex);
        outputs = st->session->session->Run(
            Ort::RunOptions{nullptr}, inNames, &inputTensor, 1, outNames, 1);
    } catch (const std::exception& ex) {
        copyErr(err, errLen, ex.what());
        return -1;
    }

    auto info = outputs[0].GetTensorTypeAndShapeInfo();
    const size_t total = info.GetElementCount();
    const float* data = outputs[0].GetTensorData<float>();
    size_t bestIdx = 0;
    float bestVal = -1e9f;
    for (size_t i = 0; i < total; ++i) {
        if (data[i] > bestVal) {
            bestVal = data[i];
            bestIdx = i;
        }
    }
    const std::string lbl = bestIdx < st->labels.size() ? st->labels[bestIdx] : ("cls_" + std::to_string(bestIdx));
    json ann = parseAnn(ctx->annotations_json);
    ann["classifications"].push_back(json{
        {"class_id", bestIdx},
        {"label", lbl},
        {"score", bestVal},
    });
    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

static const FrameDAGOperatorPort kFrameIn[] = {{"frame", "frame"}};
static const FrameDAGOperatorPort kFrameOut[] = {{"frame", "frame"}};

static const char* kYoloSchema = R"JSON({
  "type": "object",
  "properties": {
    "model_id": { "type": "string", "title": "模型 ID", "default": "" },
    "model_path": { "type": "string", "title": "ONNX 模型路径", "default": "" },
    "backend": { "type": "string", "title": "推理后端", "enum": ["cpu", "cuda"], "default": "cpu" },
    "conf": { "type": "number", "title": "置信度阈值", "default": 0.35, "minimum": 0.01, "maximum": 0.99 },
    "iou": { "type": "number", "title": "NMS IoU 阈值", "default": 0.5, "minimum": 0.05, "maximum": 0.95 }
  }
})JSON";

static const char* kClsSchema = R"JSON({
  "type": "object",
  "properties": {
    "model_id": { "type": "string", "title": "模型 ID", "default": "" },
    "model_path": { "type": "string", "title": "ONNX 模型路径", "default": "" },
    "backend": { "type": "string", "title": "推理后端", "enum": ["cpu", "cuda"], "default": "cpu" }
  }
})JSON";

static const FrameDAGOperatorDescriptorV1 kOperators[] = {
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "ort.yolo_detect",
        "ONNX 目标检测 (YOLO)",
        "ai_infer",
        "cpp",
        "ONNX Runtime 通用目标检测（支持 YOLOv8/11 [1,4+C,N] 与 [1,N,6] + Letterbox + NMS）",
        kYoloSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        yoloCreate, yoloConfigure, yoloConfigure, yoloProcess, yoloDestroy,
    },
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "ort.classifier",
        "ONNX 图像分类",
        "ai_infer",
        "cpp",
        "ONNX Runtime 图像分类与 OK/NG 质量判别",
        kClsSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        clsCreate, clsConfigure, clsConfigure, clsProcess, clsDestroy,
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
