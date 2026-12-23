// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>
#include <onnxruntime_cxx_api.h>
#include <opencv2/imgproc.hpp>

#include "InferenceCommon.h"
#include "OrtBackend.h"
#include "framedag_operator_v1.h"

namespace {

using json = nlohmann::json;
using framedag_infer::appendInferenceRun;
using framedag_infer::appendTop1Classification;
using framedag_infer::appendYoloDetections;
using framedag_infer::copyErr;
using framedag_infer::dupCString;
using framedag_infer::parseAnnotations;
using framedag_infer::parseBackendOptions;
using framedag_infer::parseLabels;
using framedag_infer::prepareLetterboxNchw;
using framedag_infer::releaseOutput;

struct CachedSession {
    std::unique_ptr<Ort::Session> session;
    std::string inputName;
    std::vector<int64_t> inputShape; // NCHW
    std::string outputName;
    std::vector<int64_t> outputShape;
    std::string resolvedBackend = "cpu";
    std::string warning;
    std::mutex runMutex;
};

json extractRuntimeConfig(const json& j)
{
    json cfg = json::object();
    if (!j.is_object()) return cfg;
    for (const char* k : {"backend", "runtime", "device", "precision", "cache_dir"}) {
        if (j.contains(k)) cfg[k] = j[k];
    }
    if (j.contains("backend_options")) cfg["backend_options"] = j["backend_options"];
    if (j.contains("backendOptions")) cfg["backend_options"] = j["backendOptions"];
    return cfg;
}

class ModelSessionPool {
public:
    static ModelSessionPool& instance()
    {
        static ModelSessionPool pool;
        return pool;
    }

    std::shared_ptr<CachedSession> acquire(const std::string& modelPath,
                                           const json& nodeConfig,
                                           std::string& errorOut,
                                           std::string& warningOut)
    {
        warningOut.clear();
        const json options = nodeConfig.contains("backend_options")
                                 ? parseBackendOptions(nodeConfig["backend_options"])
                                 : json::object();
        const std::string key = modelPath + "|" +
                                framedag_ort::canonicalBackendFromConfig(nodeConfig) + "|" +
                                nodeConfig.value("precision", "fp32") + "|" + options.dump();
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(key);
        if (it != m_sessions.end()) {
            warningOut = it->second->warning;
            return it->second;
        }
        try {
            Ort::SessionOptions opts;
            opts.SetIntraOpNumThreads(2);
            opts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
            std::string resolvedBackend;
            std::string err;
            if (!framedag_ort::configureSessionOptions(
                    opts, nodeConfig, resolvedBackend, warningOut, err)) {
                errorOut = err;
                return nullptr;
            }
            auto cs = std::make_shared<CachedSession>();
            cs->resolvedBackend = resolvedBackend;
            cs->warning = warningOut;
            try {
                cs->session = std::make_unique<Ort::Session>(m_env, modelPath.c_str(), opts);
            } catch (const std::exception& ex) {
                if (resolvedBackend != "cpu") {
                    warningOut = "Execution provider '" + resolvedBackend +
                                 "' session creation failed (" + ex.what() +
                                 "); falling back to CPU";
                    Ort::SessionOptions cpuOpts;
                    cpuOpts.SetIntraOpNumThreads(2);
                    cpuOpts.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
                    cs->session = std::make_unique<Ort::Session>(m_env, modelPath.c_str(), cpuOpts);
                    cs->resolvedBackend = "cpu";
                    cs->warning = warningOut;
                } else {
                    throw;
                }
            }

            Ort::AllocatorWithDefaultOptions alloc;
            auto inName = cs->session->GetInputNameAllocated(0, alloc);
            cs->inputName = inName.get();
            cs->inputShape = cs->session->GetInputTypeInfo(0)
                                 .GetTensorTypeAndShapeInfo()
                                 .GetShape();

            auto outName = cs->session->GetOutputNameAllocated(0, alloc);
            cs->outputName = outName.get();
            cs->outputShape = cs->session->GetOutputTypeInfo(0)
                                  .GetTensorTypeAndShapeInfo()
                                  .GetShape();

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

// ---------- 1. ort.yolo_detect ----------
struct YoloState {
    std::string modelPath;
    std::string modelId;
    json runtimeConfig = json::object();
    int inputW = 640;
    int inputH = 640;
    float conf = 0.35f;
    float iou = 0.50f;
    std::vector<std::string> labels = {"object", "defect", "person"};
    std::string configSignature;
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
        const std::string prevSig = st->configSignature;
        st->modelPath = j.value("model_path", st->modelPath);
        st->modelId = j.value("model_id", st->modelId);
        st->runtimeConfig = extractRuntimeConfig(j);
        st->inputW = j.value("input_width", st->inputW);
        st->inputH = j.value("input_height", st->inputH);
        st->conf = j.value("conf", st->conf);
        st->iou = j.value("iou", st->iou);
        st->labels = parseLabels(j, st->labels);
        st->configSignature = st->runtimeConfig.dump();
        if (!st->modelPath.empty() &&
            (st->modelPath != prevPath || st->configSignature != prevSig || !st->session)) {
            std::string loadErr;
            std::string warning;
            st->session = ModelSessionPool::instance().acquire(
                st->modelPath, st->runtimeConfig, loadErr, warning);
            if (!st->session) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            (void)warning;
            if (st->session->inputShape.size() == 4) {
                if (st->session->inputShape[2] > 0) {
                    st->inputH = static_cast<int>(st->session->inputShape[2]);
                }
                if (st->session->inputShape[3] > 0) {
                    st->inputW = static_cast<int>(st->session->inputShape[3]);
                }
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

    json ann = parseAnnotations(ctx->annotations_json);
    appendYoloDetections(ann, outPtr, shape, st->labels, st->conf, st->iou,
                         bgr.cols, bgr.rows, scale, padX, padY,
                         "ort_" + std::to_string(ctx->frame_id));
    appendInferenceRun(ann, "ort.yolo_detect", "onnxruntime",
                       st->session->resolvedBackend,
                       st->runtimeConfig.value("precision", "fp32"), "detection",
                       st->modelId, st->modelPath);
    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

// ---------- 2. ort.classifier ----------
struct ClsState {
    std::string modelPath;
    json runtimeConfig = json::object();
    int inputW = 224;
    int inputH = 224;
    std::vector<std::string> labels = {"ok", "ng"};
    std::string configSignature;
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
        st->runtimeConfig = extractRuntimeConfig(j);
        st->labels = parseLabels(j, st->labels);
        st->configSignature = st->runtimeConfig.dump();
        if (!st->modelPath.empty()) {
            std::string loadErr;
            std::string warning;
            st->session = ModelSessionPool::instance().acquire(
                st->modelPath, st->runtimeConfig, loadErr, warning);
            if (!st->session) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            (void)warning;
            if (st->session->inputShape.size() == 4) {
                if (st->session->inputShape[2] > 0) {
                    st->inputH = static_cast<int>(st->session->inputShape[2]);
                }
                if (st->session->inputShape[3] > 0) {
                    st->inputW = static_cast<int>(st->session->inputShape[3]);
                }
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
    json ann = parseAnnotations(ctx->annotations_json);
    appendTop1Classification(ann, data, total, st->labels);
    appendInferenceRun(ann, "ort.classifier", "onnxruntime",
                       st->session->resolvedBackend,
                       st->runtimeConfig.value("precision", "fp32"), "classification",
                       st->modelPath.empty() ? "" : st->modelPath, st->modelPath);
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
    "backend": { "type": "string", "title": "推理后端", "enum": ["cpu", "cuda", "tensorrt", "openvino", "directml", "rocm", "onnxruntime_cpu", "onnxruntime_cuda", "onnxruntime_tensorrt", "onnxruntime_openvino"], "default": "cpu" },
    "precision": { "type": "string", "title": "推理精度", "enum": ["fp32", "fp16", "int8", "auto"], "default": "fp32" },
    "backend_options": { "type": "object", "title": "后端选项", "default": {} },
    "cache_dir": { "type": "string", "title": "引擎缓存目录", "default": "" },
    "conf": { "type": "number", "title": "置信度阈值", "default": 0.35, "minimum": 0.01, "maximum": 0.99 },
    "iou": { "type": "number", "title": "NMS IoU 阈值", "default": 0.5, "minimum": 0.05, "maximum": 0.95 }
  }
})JSON";

static const char* kClsSchema = R"JSON({
  "type": "object",
  "properties": {
    "model_id": { "type": "string", "title": "模型 ID", "default": "" },
    "model_path": { "type": "string", "title": "ONNX 模型路径", "default": "" },
    "backend": { "type": "string", "title": "推理后端", "enum": ["cpu", "cuda", "tensorrt", "openvino", "directml", "rocm", "onnxruntime_cpu", "onnxruntime_cuda", "onnxruntime_tensorrt", "onnxruntime_openvino"], "default": "cpu" },
    "precision": { "type": "string", "title": "推理精度", "enum": ["fp32", "fp16", "int8", "auto"], "default": "fp32" },
    "backend_options": { "type": "object", "title": "后端选项", "default": {} },
    "cache_dir": { "type": "string", "title": "引擎缓存目录", "default": "" }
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
