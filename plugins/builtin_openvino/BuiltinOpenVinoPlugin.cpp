// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cctype>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>
#include <openvino/openvino.hpp>

#include "InferenceCommon.h"
#include "framedag_operator_v1.h"

namespace {

using json = nlohmann::json;
using framedag_infer::appendInferenceRun;
using framedag_infer::appendTop1Classification;
using framedag_infer::appendYoloDetections;
using framedag_infer::backendOptionsToStrings;
using framedag_infer::copyErr;
using framedag_infer::dupCString;
using framedag_infer::parseAnnotations;
using framedag_infer::parseBackendOptions;
using framedag_infer::parseLabels;
using framedag_infer::prepareLetterboxNchw;
using framedag_infer::releaseOutput;

std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

json extractRuntimeConfig(const json& j)
{
    json cfg = json::object();
    if (!j.is_object()) return cfg;
    for (const char* k : {"device", "backend", "precision", "cache_dir"}) {
        if (j.contains(k)) cfg[k] = j[k];
    }
    if (j.contains("backend_options")) cfg["backend_options"] = j["backend_options"];
    if (j.contains("backendOptions")) cfg["backend_options"] = j["backendOptions"];
    return cfg;
}

std::string resolveDevice(const json& cfg)
{
    std::string dev = cfg.value("device", "");
    if (dev.empty()) dev = cfg.value("backend", "cpu");
    dev = toLower(dev);
    if (dev.empty() || dev == "cpu" || dev == "ov_cpu" || dev == "openvino_cpu") return "CPU";
    if (dev == "gpu" || dev == "ov_gpu" || dev == "openvino_gpu") return "GPU";
    if (dev == "npu" || dev == "ov_npu" || dev == "openvino_npu") return "NPU";
    if (dev == "auto" || dev == "ov_auto" || dev == "openvino_auto") return "AUTO";
    if (dev == "gpu.0" || dev == "gpu.1") return dev;
    if (dev.find("cpu") != std::string::npos) return "CPU";
    if (dev.find("gpu") != std::string::npos) return "GPU";
    if (dev.find("npu") != std::string::npos) return "NPU";
    return "CPU";
}

struct CachedCompiledModel {
    std::shared_ptr<ov::CompiledModel> compiled;
    int inputW = 0;
    int inputH = 0;
    bool inputFloat32 = true;
};

class CompilePool {
public:
    static CompilePool& instance()
    {
        static CompilePool pool;
        return pool;
    }

    std::shared_ptr<CachedCompiledModel> acquire(const std::string& modelPath,
                                                 const json& cfg,
                                                 std::string& errorOut)
    {
        const std::string device = resolveDevice(cfg);
        const std::string precision = toLower(cfg.value("precision", "fp32"));
        const json rawOptions = cfg.contains("backend_options")
                                    ? parseBackendOptions(cfg["backend_options"])
                                    : json::object();
        const std::string key = modelPath + "|" + device + "|" + precision + "|" +
                                rawOptions.dump() + "|" + cfg.value("cache_dir", "");
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_models.find(key);
        if (it != m_models.end()) return it->second;
        try {
            ov::AnyMap ovOptions;
            for (const auto& [k, v] : backendOptionsToStrings(rawOptions)) {
                ovOptions[k] = v;
            }
            if (precision == "fp16" && !ovOptions.count("INFERENCE_PRECISION_HINT")) {
                ovOptions["INFERENCE_PRECISION_HINT"] = "f16";
            } else if (precision == "fp32" && !ovOptions.count("INFERENCE_PRECISION_HINT")) {
                ovOptions["INFERENCE_PRECISION_HINT"] = "f32";
            }
            const std::string cacheDir = cfg.value("cache_dir", "");
            if (!cacheDir.empty() && !ovOptions.count("CACHE_DIR")) {
                ovOptions["CACHE_DIR"] = cacheDir;
            }
            auto model = m_core.read_model(modelPath);
            auto cached = std::make_shared<CachedCompiledModel>();
            cached->compiled = std::make_shared<ov::CompiledModel>(
                m_core.compile_model(model, device, ovOptions));

            const auto input = cached->compiled->input(0);
            cached->inputFloat32 = (input.get_element_type() == ov::element::f32);
            const auto partial = input.get_partial_shape();
            if (partial.is_static() && partial.size() == 4) {
                const auto shape = partial.to_shape();
                if (shape[2] > 0) cached->inputH = static_cast<int>(shape[2]);
                if (shape[3] > 0) cached->inputW = static_cast<int>(shape[3]);
            }
            m_models[key] = cached;
            return cached;
        } catch (const std::exception& ex) {
            errorOut = std::string("OpenVINO load failed: ") + ex.what();
            return nullptr;
        }
    }

private:
    CompilePool() = default;
    ov::Core m_core;
    std::mutex m_mutex;
    std::unordered_map<std::string, std::shared_ptr<CachedCompiledModel>> m_models;
};

// ---------- 1. ov.yolo_detect ----------
struct OvYoloState {
    std::string modelPath;
    json runtimeConfig = json::object();
    int inputW = 640;
    int inputH = 640;
    float conf = 0.35f;
    float iou = 0.50f;
    std::vector<std::string> labels = {"object", "defect", "person"};
    std::string configSignature;
    std::shared_ptr<CachedCompiledModel> compiled;
    std::unique_ptr<ov::InferRequest> request;
    std::mutex runMutex;
};

void* yoloCreate() { return new OvYoloState(); }
void yoloDestroy(void* p) { delete static_cast<OvYoloState*>(p); }
int yoloConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    auto* st = static_cast<OvYoloState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        const std::string prevPath = st->modelPath;
        const std::string prevSig = st->configSignature;
        st->modelPath = j.value("model_path", st->modelPath);
        st->runtimeConfig = extractRuntimeConfig(j);
        st->inputW = j.value("input_width", st->inputW);
        st->inputH = j.value("input_height", st->inputH);
        st->conf = j.value("conf", st->conf);
        st->iou = j.value("iou", st->iou);
        st->labels = parseLabels(j, st->labels);
        st->configSignature = st->runtimeConfig.dump();
        if (!st->modelPath.empty() &&
            (st->modelPath != prevPath || st->configSignature != prevSig || !st->compiled)) {
            std::string loadErr;
            auto cached = CompilePool::instance().acquire(st->modelPath, st->runtimeConfig, loadErr);
            if (!cached) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (!cached->inputFloat32) {
                copyErr(err, errLen, "ov.yolo_detect only supports float32 model inputs");
                return -1;
            }
            st->compiled = cached;
            if (cached->inputW > 0) st->inputW = cached->inputW;
            if (cached->inputH > 0) st->inputH = cached->inputH;
            st->request = std::make_unique<ov::InferRequest>(
                cached->compiled->create_infer_request());
        }
    }
    return 0;
}

int yoloProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    auto* st = static_cast<OvYoloState*>(p);
    if (!ctx || !ctx->image.data) {
        copyErr(err, errLen, "empty input image");
        return -1;
    }
    if (!st->compiled || !st->request) {
        copyErr(err, errLen, "ov.yolo_detect model not loaded (set model_path or model_id)");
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

    std::vector<int64_t> shapeOut;
    const float* outPtr = nullptr;
    try {
        ov::Tensor inputTensor(ov::element::f32,
                               ov::Shape{1, 3, static_cast<size_t>(st->inputH),
                                         static_cast<size_t>(st->inputW)});
        std::copy(inputData.begin(), inputData.end(), static_cast<float*>(inputTensor.data()));
        std::lock_guard<std::mutex> lock(st->runMutex);
        st->request->set_input_tensor(inputTensor);
        st->request->infer();
        const ov::Tensor output = st->request->get_output_tensor(0);
        for (size_t dim : output.get_shape()) shapeOut.push_back(static_cast<int64_t>(dim));
        const float* ptr = static_cast<const float*>(output.data());
        // Copy before request reuse while holding the lock.
        std::vector<float> outputCopy(ptr, ptr + output.get_size());
        json ann = parseAnnotations(ctx->annotations_json);
        appendYoloDetections(ann, outputCopy.data(), shapeOut, st->labels, st->conf, st->iou,
                             bgr.cols, bgr.rows, scale, padX, padY,
                             "ov_" + std::to_string(ctx->frame_id));
        appendInferenceRun(ann, "ov.yolo_detect", "openvino",
                           resolveDevice(st->runtimeConfig),
                           st->runtimeConfig.value("precision", "fp32"), "detection",
                           "", st->modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("OpenVINO run failed: ") + ex.what());
        return -1;
    }
    (void)outPtr;
}

// ---------- 2. ov.classifier ----------
struct OvClsState {
    std::string modelPath;
    json runtimeConfig = json::object();
    int inputW = 224;
    int inputH = 224;
    std::vector<std::string> labels = {"ok", "ng"};
    std::string configSignature;
    std::shared_ptr<CachedCompiledModel> compiled;
    std::unique_ptr<ov::InferRequest> request;
    std::mutex runMutex;
};

void* clsCreate() { return new OvClsState(); }
void clsDestroy(void* p) { delete static_cast<OvClsState*>(p); }
int clsConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    auto* st = static_cast<OvClsState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->modelPath = j.value("model_path", st->modelPath);
        st->runtimeConfig = extractRuntimeConfig(j);
        st->labels = parseLabels(j, st->labels);
        st->configSignature = st->runtimeConfig.dump();
        if (!st->modelPath.empty()) {
            std::string loadErr;
            auto cached = CompilePool::instance().acquire(st->modelPath, st->runtimeConfig, loadErr);
            if (!cached) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (!cached->inputFloat32) {
                copyErr(err, errLen, "ov.classifier only supports float32 model inputs");
                return -1;
            }
            st->compiled = cached;
            if (cached->inputW > 0) st->inputW = cached->inputW;
            if (cached->inputH > 0) st->inputH = cached->inputH;
            st->request = std::make_unique<ov::InferRequest>(
                cached->compiled->create_infer_request());
        }
    }
    return 0;
}

int clsProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    auto* st = static_cast<OvClsState*>(p);
    if (!ctx || !ctx->image.data || !st->compiled || !st->request) {
        copyErr(err, errLen, "ov.classifier missing image or model");
        return -1;
    }
    cv::Mat src(ctx->image.height, ctx->image.width,
                ctx->image.channels == 1 ? CV_8UC1 : CV_8UC3,
                ctx->image.data, static_cast<size_t>(ctx->image.stride));
    cv::Mat bgr = src;
    if (src.channels() == 1) cv::cvtColor(src, bgr, cv::COLOR_GRAY2BGR);

    std::vector<float> inputData;
    float scale = 1.0f;
    int px = 0, py = 0;
    prepareLetterboxNchw(bgr, st->inputW, st->inputH, inputData, scale, px, py);

    try {
        ov::Tensor inputTensor(ov::element::f32,
                               ov::Shape{1, 3, static_cast<size_t>(st->inputH),
                                         static_cast<size_t>(st->inputW)});
        std::copy(inputData.begin(), inputData.end(), static_cast<float*>(inputTensor.data()));
        std::lock_guard<std::mutex> lock(st->runMutex);
        st->request->set_input_tensor(inputTensor);
        st->request->infer();
        const ov::Tensor output = st->request->get_output_tensor(0);
        const size_t total = output.get_size();
        std::vector<float> outputCopy(static_cast<const float*>(output.data()), static_cast<const float*>(output.data()) + total);
        json ann = parseAnnotations(ctx->annotations_json);
        appendTop1Classification(ann, outputCopy.data(), total, st->labels);
        appendInferenceRun(ann, "ov.classifier", "openvino",
                           resolveDevice(st->runtimeConfig),
                           st->runtimeConfig.value("precision", "fp32"), "classification",
                           "", st->modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("OpenVINO run failed: ") + ex.what());
        return -1;
    }
}

static const FrameDAGOperatorPort kFrameIn[] = {{"frame", "frame"}};
static const FrameDAGOperatorPort kFrameOut[] = {{"frame", "frame"}};

static const char* kYoloSchema = R"JSON({
  "type": "object",
  "properties": {
    "model_id": { "type": "string", "title": "模型 ID", "default": "" },
    "model_path": { "type": "string", "title": "ONNX 模型路径", "default": "" },
    "device": { "type": "string", "title": "OpenVINO 设备", "enum": ["cpu", "gpu", "npu", "auto"], "default": "cpu" },
    "precision": { "type": "string", "title": "推理精度", "enum": ["fp32", "fp16"], "default": "fp32" },
    "backend_options": { "type": "object", "title": "OpenVINO 属性", "default": {} },
    "cache_dir": { "type": "string", "title": "模型缓存目录", "default": "" },
    "conf": { "type": "number", "title": "置信度阈值", "default": 0.35 },
    "iou": { "type": "number", "title": "NMS IoU 阈值", "default": 0.5 }
  }
})JSON";

static const char* kClsSchema = R"JSON({
  "type": "object",
  "properties": {
    "model_id": { "type": "string", "title": "模型 ID", "default": "" },
    "model_path": { "type": "string", "title": "ONNX 模型路径", "default": "" },
    "device": { "type": "string", "title": "OpenVINO 设备", "enum": ["cpu", "gpu", "npu", "auto"], "default": "cpu" },
    "precision": { "type": "string", "title": "推理精度", "enum": ["fp32", "fp16"], "default": "fp32" },
    "backend_options": { "type": "object", "title": "OpenVINO 属性", "default": {} },
    "cache_dir": { "type": "string", "title": "模型缓存目录", "default": "" }
  }
})JSON";

static const FrameDAGOperatorDescriptorV1 kOperators[] = {
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "ov.yolo_detect",
        "OpenVINO 目标检测 (YOLO)",
        "ai_infer",
        "cpp",
        "Intel OpenVINO 通用目标检测（CPU/iGPU/NPU，支持 ONNX 直接加载 + Letterbox + NMS）",
        kYoloSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        yoloCreate, yoloConfigure, yoloConfigure, yoloProcess, yoloDestroy,
    },
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "ov.classifier",
        "OpenVINO 图像分类",
        "ai_infer",
        "cpp",
        "Intel OpenVINO 图像分类与 OK/NG 质量判别",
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
