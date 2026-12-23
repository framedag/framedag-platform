// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <NvInfer.h>
#include <NvOnnxParser.h>
#include <cuda_runtime_api.h>
#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "InferenceCommon.h"
#include "framedag_operator_v1.h"

namespace {

using json = nlohmann::json;
using framedag_infer::appendInferenceRun;
using framedag_infer::appendTop1Classification;
using framedag_infer::appendYoloDetections;
using framedag_infer::copyErr;
using framedag_infer::dupCString;
using framedag_infer::parseAnnotations;
using framedag_infer::prepareLetterboxNchw;
using framedag_infer::releaseOutput;

class TrtLogger final : public nvinfer1::ILogger {
public:
    void log(Severity severity, const char* msg) noexcept override
    {
        if (severity <= Severity::kWARNING && msg) {
            std::fprintf(stderr, "[FrameDAG TensorRT] %s\n", msg);
        }
    }
};

TrtLogger& logger()
{
    static TrtLogger l;
    return l;
}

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
    for (const char* k : {"precision", "cache_dir"}) {
        if (j.contains(k)) cfg[k] = j[k];
    }
    return cfg;
}

std::string buildCachePath(const std::string& dir,
                           const std::string& modelPath,
                           const std::string& precision,
                           int inputW,
                           int inputH,
                           int workspaceMb,
                           int deviceId)
{
    if (dir.empty()) return {};
    std::string key = modelPath + "|" + precision + "|" + std::to_string(inputW) + "x" +
                      std::to_string(inputH) + "|" + std::to_string(workspaceMb) + "|" +
                      std::to_string(deviceId) + "|TRT" + std::to_string(NV_TENSORRT_MAJOR);
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    char hex[24];
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(h));
    return (std::filesystem::path(dir) / (std::string("trt_") + hex + ".plan")).string();
}

bool readBinaryFile(const std::string& path, std::vector<char>& out)
{
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    const auto size = ifs.tellg();
    if (size <= 0) return false;
    out.resize(static_cast<size_t>(size));
    ifs.seekg(0, std::ios::beg);
    ifs.read(out.data(), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(ifs);
}

void writeBinaryFile(const std::string& path, const void* data, size_t size)
{
    try {
        std::filesystem::create_directories(std::filesystem::path(path).parent_path());
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (ofs) ofs.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    } catch (...) {
    }
}

std::vector<int64_t> dimsToVector(const nvinfer1::Dims& dims)
{
    std::vector<int64_t> out;
    if (dims.nbDims < 0) return out;
    out.reserve(static_cast<size_t>(dims.nbDims));
    for (int32_t i = 0; i < dims.nbDims; ++i) out.push_back(dims.d[i]);
    return out;
}

size_t dimsVolume(const nvinfer1::Dims& dims)
{
    if (dims.nbDims < 0) return 0;
    size_t v = 1;
    for (int32_t i = 0; i < dims.nbDims; ++i) {
        if (dims.d[i] <= 0) return 0;
        v *= static_cast<size_t>(dims.d[i]);
    }
    return v;
}

struct CompiledTrtEngine {
    std::unique_ptr<nvinfer1::IRuntime> runtime;
    std::unique_ptr<nvinfer1::ICudaEngine> engine;
    std::string inputName;
    std::string outputName;
    nvinfer1::Dims inputDims{};
    std::vector<int64_t> outputShape;
    int inputW = 0;
    int inputH = 0;
    size_t inputElements = 0;
    size_t outputElements = 0;
};

class EnginePool {
public:
    static EnginePool& instance()
    {
        static EnginePool pool;
        return pool;
    }

    std::shared_ptr<CompiledTrtEngine> acquire(const std::string& modelPath,
                                               const json& cfg,
                                               int requestedInputW,
                                               int requestedInputH,
                                               std::string& errorOut)
    {
        const std::string precision = toLower(cfg.value("precision", "fp32"));
        const std::string cacheDir = cfg.value("cache_dir", "");
        const int workspaceMb = cfg.value("workspace_mb", 1024);
        const int deviceId = cfg.value("device_id", 0);
        const std::string cachePath = buildCachePath(cacheDir, modelPath, precision,
                                                     requestedInputW, requestedInputH,
                                                     workspaceMb, deviceId);
        const std::string key = modelPath + "|" + precision + "|" +
                                std::to_string(requestedInputW) + "x" +
                                std::to_string(requestedInputH) + "|" +
                                std::to_string(workspaceMb) + "|" +
                                std::to_string(deviceId);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_engines.find(key);
            if (it != m_engines.end()) return it->second;
        }

        auto compiled = std::make_shared<CompiledTrtEngine>();
        try {
            cudaError_t ce = cudaSetDevice(deviceId);
            if (ce != cudaSuccess) {
                errorOut = std::string("cudaSetDevice failed: ") + cudaGetErrorString(ce);
                return nullptr;
            }
            compiled->runtime.reset(nvinfer1::createInferRuntime(logger()));
            if (!compiled->runtime) {
                errorOut = "TensorRT createInferRuntime failed";
                return nullptr;
            }

            bool loadedFromCache = false;
            if (!cachePath.empty() && std::filesystem::exists(cachePath)) {
                std::vector<char> cachedPlan;
                if (readBinaryFile(cachePath, cachedPlan)) {
                    compiled->engine.reset(compiled->runtime->deserializeCudaEngine(
                        cachedPlan.data(), cachedPlan.size()));
                    loadedFromCache = (compiled->engine != nullptr);
                }
            }

            if (!compiled->engine) {
                std::unique_ptr<nvinfer1::IBuilder> builder(
                    nvinfer1::createInferBuilder(logger()));
                if (!builder) {
                    errorOut = "TensorRT createInferBuilder failed";
                    return nullptr;
                }
                std::unique_ptr<nvinfer1::INetworkDefinition> network(
                    builder->createNetworkV2(0U));
                if (!network) {
                    errorOut = "TensorRT createNetworkV2 failed";
                    return nullptr;
                }
                std::unique_ptr<nvonnxparser::IParser> parser(
                    nvonnxparser::createParser(*network, logger()));
                if (!parser) {
                    errorOut = "TensorRT create ONNX parser failed";
                    return nullptr;
                }
                if (!parser->parseFromFile(modelPath.c_str(),
                                           static_cast<int>(nvinfer1::ILogger::Severity::kWARNING))) {
                    std::string detail;
                    for (int i = 0; i < parser->getNbErrors(); ++i) {
                        const auto* e = parser->getError(i);
                        if (e && e->desc()) {
                            if (!detail.empty()) detail += "; ";
                            detail += e->desc();
                        }
                    }
                    errorOut = "TensorRT ONNX parse failed: " +
                               (detail.empty() ? std::string("unknown error") : detail);
                    return nullptr;
                }

                auto* inputTensor = network->getInput(0);
                if (!inputTensor) {
                    errorOut = "TensorRT network has no input tensor";
                    return nullptr;
                }
                nvinfer1::Dims inDims = inputTensor->getDimensions();
                if (inDims.nbDims != 4) {
                    errorOut = "TensorRT requires a 4D NCHW input tensor";
                    return nullptr;
                }
                if (inDims.d[0] <= 0) inDims.d[0] = 1;
                if (inDims.d[1] <= 0) inDims.d[1] = 3;
                if (inDims.d[2] <= 0) inDims.d[2] = requestedInputH > 0 ? requestedInputH : 640;
                if (inDims.d[3] <= 0) inDims.d[3] = requestedInputW > 0 ? requestedInputW : 640;
                inputTensor->setDimensions(inDims);

                std::unique_ptr<nvinfer1::IBuilderConfig> config(builder->createBuilderConfig());
                if (!config) {
                    errorOut = "TensorRT createBuilderConfig failed";
                    return nullptr;
                }
                const size_t workspaceBytes =
                    static_cast<size_t>(std::max(1, workspaceMb)) * 1024ULL * 1024ULL;
                config->setMemoryPoolLimit(nvinfer1::MemoryPoolType::kWORKSPACE, workspaceBytes);
#if NV_TENSORRT_MAJOR < 11
                if (precision == "fp16") {
                    if (builder->platformHasFastFp16()) {
                        config->setFlag(nvinfer1::BuilderFlag::kFP16);
                    }
                }
#endif
                std::unique_ptr<nvinfer1::IHostMemory> plan(
                    builder->buildSerializedNetwork(*network, *config));
                if (!plan || plan->size() == 0) {
                    errorOut = "TensorRT buildSerializedNetwork failed";
                    return nullptr;
                }
                if (!cachePath.empty()) {
                    writeBinaryFile(cachePath, plan->data(), plan->size());
                }
                compiled->engine.reset(compiled->runtime->deserializeCudaEngine(
                    plan->data(), plan->size()));
                if (!compiled->engine) {
                    errorOut = "TensorRT deserializeCudaEngine failed";
                    return nullptr;
                }
            }
            (void)loadedFromCache;

            int32_t nbTensors = compiled->engine->getNbIOTensors();
            for (int32_t i = 0; i < nbTensors; ++i) {
                const char* name = compiled->engine->getIOTensorName(i);
                if (!name) continue;
                auto mode = compiled->engine->getTensorIOMode(name);
                if (mode == nvinfer1::TensorIOMode::kINPUT && compiled->inputName.empty()) {
                    compiled->inputName = name;
                } else if (mode == nvinfer1::TensorIOMode::kOUTPUT && compiled->outputName.empty()) {
                    compiled->outputName = name;
                }
            }
            if (compiled->inputName.empty() || compiled->outputName.empty()) {
                errorOut = "TensorRT engine missing input/output tensor";
                return nullptr;
            }
            if (compiled->engine->getTensorDataType(compiled->inputName.c_str()) !=
                    nvinfer1::DataType::kFLOAT ||
                compiled->engine->getTensorDataType(compiled->outputName.c_str()) !=
                    nvinfer1::DataType::kFLOAT) {
                errorOut = "TensorRT backend currently supports float32 I/O tensors only";
                return nullptr;
            }
            compiled->inputDims = compiled->engine->getTensorShape(compiled->inputName.c_str());
            if (compiled->inputDims.nbDims != 4 || compiled->inputDims.d[2] <= 0 ||
                compiled->inputDims.d[3] <= 0) {
                errorOut = "TensorRT engine produced unsupported input shape";
                return nullptr;
            }
            compiled->inputH = static_cast<int>(compiled->inputDims.d[2]);
            compiled->inputW = static_cast<int>(compiled->inputDims.d[3]);
            compiled->inputElements = dimsVolume(compiled->inputDims);

            nvinfer1::Dims outDims = compiled->engine->getTensorShape(compiled->outputName.c_str());
            compiled->outputShape = dimsToVector(outDims);
            compiled->outputElements = dimsVolume(outDims);
            bool outputDynamic = false;
            for (auto d : compiled->outputShape) {
                if (d <= 0) outputDynamic = true;
            }
            if (compiled->outputElements == 0 || outputDynamic) {
                errorOut = "TensorRT backend requires static output tensor shapes";
                return nullptr;
            }
        } catch (const std::exception& ex) {
            errorOut = std::string("TensorRT load failed: ") + ex.what();
            return nullptr;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_engines.find(key);
        if (it != m_engines.end()) return it->second;
        m_engines[key] = compiled;
        return compiled;
    }

private:
    EnginePool() = default;
    std::mutex m_mutex;
    std::unordered_map<std::string, std::shared_ptr<CompiledTrtEngine>> m_engines;
};

struct TrtSession {
    std::shared_ptr<CompiledTrtEngine> compiled;
    std::unique_ptr<nvinfer1::IExecutionContext> context;
    cudaStream_t stream = nullptr;
    void* inputDev = nullptr;
    void* outputDev = nullptr;

    ~TrtSession()
    {
        context.reset();
        if (inputDev) cudaFree(inputDev);
        if (outputDev) cudaFree(outputDev);
        if (stream) cudaStreamDestroy(stream);
    }

    bool prepare(const std::shared_ptr<CompiledTrtEngine>& engine, std::string& errorOut)
    {
        compiled = engine;
        context.reset(compiled->engine->createExecutionContext());
        if (!context) {
            errorOut = "TensorRT createExecutionContext failed";
            return false;
        }
        cudaError_t ce = cudaStreamCreate(&stream);
        if (ce != cudaSuccess) {
            errorOut = std::string("cudaStreamCreate failed: ") + cudaGetErrorString(ce);
            return false;
        }
        const nvinfer1::Dims inputShape = compiled->inputDims;
        if (!context->setInputShape(compiled->inputName.c_str(), inputShape)) {
            errorOut = "TensorRT setInputShape failed";
            return false;
        }
        nvinfer1::Dims actualOut = context->getTensorShape(compiled->outputName.c_str());
        if (dimsVolume(actualOut) != compiled->outputElements) {
            compiled->outputShape = dimsToVector(actualOut);
            compiled->outputElements = dimsVolume(actualOut);
        }
        if (compiled->outputElements == 0) {
            errorOut = "TensorRT output shape unresolved";
            return false;
        }
        ce = cudaMalloc(&inputDev, compiled->inputElements * sizeof(float));
        if (ce != cudaSuccess) {
            errorOut = std::string("cudaMalloc input failed: ") + cudaGetErrorString(ce);
            return false;
        }
        ce = cudaMalloc(&outputDev, compiled->outputElements * sizeof(float));
        if (ce != cudaSuccess) {
            errorOut = std::string("cudaMalloc output failed: ") + cudaGetErrorString(ce);
            return false;
        }
        if (!context->setTensorAddress(compiled->inputName.c_str(), inputDev) ||
            !context->setTensorAddress(compiled->outputName.c_str(), outputDev)) {
            errorOut = "TensorRT setTensorAddress failed";
            return false;
        }
        return true;
    }
};

// ---------- 1. trt.yolo_detect ----------
struct TrtYoloState {
    std::string modelPath;
    json runtimeConfig = json::object();
    int inputW = 640;
    int inputH = 640;
    float conf = 0.35f;
    float iou = 0.50f;
    std::vector<std::string> labels = {"object", "defect", "person"};
    std::string configSignature;
    std::shared_ptr<TrtSession> session;
    std::mutex runMutex;
};

void* yoloCreate() { return new TrtYoloState(); }
void yoloDestroy(void* p) { delete static_cast<TrtYoloState*>(p); }
int yoloConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    auto* st = static_cast<TrtYoloState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        const std::string prevPath = st->modelPath;
        const std::string prevSig = st->configSignature;
        st->modelPath = j.value("model_path", st->modelPath);
        st->runtimeConfig = extractRuntimeConfig(j);
        st->runtimeConfig["workspace_mb"] = j.value("workspace_mb", 1024);
        st->runtimeConfig["device_id"] = j.value("device_id", 0);
        st->inputW = j.value("input_width", st->inputW);
        st->inputH = j.value("input_height", st->inputH);
        st->conf = j.value("conf", st->conf);
        st->iou = j.value("iou", st->iou);
        st->labels = framedag_infer::parseLabels(j, st->labels);
        st->configSignature = st->runtimeConfig.dump();
        if (!st->modelPath.empty() &&
            (st->modelPath != prevPath || st->configSignature != prevSig || !st->session)) {
            std::string loadErr;
            auto engine = EnginePool::instance().acquire(
                st->modelPath, st->runtimeConfig, st->inputW, st->inputH, loadErr);
            if (!engine) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            auto session = std::make_shared<TrtSession>();
            if (!session->prepare(engine, loadErr)) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            st->inputW = engine->inputW;
            st->inputH = engine->inputH;
            st->session = std::move(session);
        }
    }
    return 0;
}

int yoloProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    auto* st = static_cast<TrtYoloState*>(p);
    if (!ctx || !ctx->image.data) {
        copyErr(err, errLen, "empty input image");
        return -1;
    }
    if (!st->session || !st->session->compiled) {
        copyErr(err, errLen, "trt.yolo_detect model not loaded (set model_path or model_id)");
        return -1;
    }
    cv::Mat src(ctx->image.height, ctx->image.width,
                ctx->image.channels == 1 ? CV_8UC1 : CV_8UC3,
                ctx->image.data, static_cast<size_t>(ctx->image.stride));
    cv::Mat bgr = src;
    if (src.channels() == 1) cv::cvtColor(src, bgr, cv::COLOR_GRAY2BGR);

    std::vector<float> inputData;
    float scale = 1.0f;
    int padX = 0, padY = 0;
    prepareLetterboxNchw(bgr, st->inputW, st->inputH, inputData, scale, padX, padY);
    auto& compiled = *st->session->compiled;
    inputData.resize(compiled.inputElements);
    std::vector<float> outputData(compiled.outputElements, 0.0f);

    std::lock_guard<std::mutex> lock(st->runMutex);
    cudaError_t ce = cudaMemcpyAsync(st->session->inputDev, inputData.data(),
                                     compiled.inputElements * sizeof(float),
                                     cudaMemcpyHostToDevice, st->session->stream);
    if (ce != cudaSuccess) {
        copyErr(err, errLen, std::string("cudaMemcpy input failed: ") + cudaGetErrorString(ce));
        return -1;
    }
    if (!st->session->context->enqueueV3(st->session->stream)) {
        copyErr(err, errLen, "TensorRT enqueueV3 failed");
        return -1;
    }
    ce = cudaMemcpyAsync(outputData.data(), st->session->outputDev,
                         compiled.outputElements * sizeof(float),
                         cudaMemcpyDeviceToHost, st->session->stream);
    if (ce != cudaSuccess) {
        copyErr(err, errLen, std::string("cudaMemcpy output failed: ") + cudaGetErrorString(ce));
        return -1;
    }
    ce = cudaStreamSynchronize(st->session->stream);
    if (ce != cudaSuccess) {
        copyErr(err, errLen, std::string("cudaStreamSynchronize failed: ") + cudaGetErrorString(ce));
        return -1;
    }

    json ann = parseAnnotations(ctx->annotations_json);
    appendYoloDetections(ann, outputData.data(), compiled.outputShape, st->labels, st->conf, st->iou,
                         bgr.cols, bgr.rows, scale, padX, padY,
                         "trt_" + std::to_string(ctx->frame_id));
    appendInferenceRun(ann, "trt.yolo_detect", "tensorrt", "cuda",
                       st->runtimeConfig.value("precision", "fp32"), "detection",
                       "", st->modelPath);
    ctx->out_annotations_json = dupCString(ann.dump());
    ctx->release_output = releaseOutput;
    return 0;
}

// ---------- 2. trt.classifier ----------
struct TrtClsState {
    std::string modelPath;
    json runtimeConfig = json::object();
    int inputW = 224;
    int inputH = 224;
    std::vector<std::string> labels = {"ok", "ng"};
    std::string configSignature;
    std::shared_ptr<TrtSession> session;
    std::mutex runMutex;
};

void* clsCreate() { return new TrtClsState(); }
void clsDestroy(void* p) { delete static_cast<TrtClsState*>(p); }
int clsConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    auto* st = static_cast<TrtClsState*>(p);
    auto j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
    if (!j.is_discarded() && j.is_object()) {
        st->modelPath = j.value("model_path", st->modelPath);
        st->runtimeConfig = extractRuntimeConfig(j);
        st->runtimeConfig["workspace_mb"] = j.value("workspace_mb", 1024);
        st->runtimeConfig["device_id"] = j.value("device_id", 0);
        st->labels = framedag_infer::parseLabels(j, st->labels);
        st->configSignature = st->runtimeConfig.dump();
        if (!st->modelPath.empty()) {
            std::string loadErr;
            auto engine = EnginePool::instance().acquire(
                st->modelPath, st->runtimeConfig, st->inputW, st->inputH, loadErr);
            if (!engine) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            auto session = std::make_shared<TrtSession>();
            if (!session->prepare(engine, loadErr)) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            st->inputW = engine->inputW;
            st->inputH = engine->inputH;
            st->session = std::move(session);
        }
    }
    return 0;
}

int clsProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    auto* st = static_cast<TrtClsState*>(p);
    if (!ctx || !ctx->image.data || !st->session || !st->session->compiled) {
        copyErr(err, errLen, "trt.classifier missing image or model");
        return -1;
    }
    cv::Mat src(ctx->image.height, ctx->image.width,
                ctx->image.channels == 1 ? CV_8UC1 : CV_8UC3,
                ctx->image.data, static_cast<size_t>(ctx->image.stride));
    cv::Mat bgr = src;
    if (src.channels() == 1) cv::cvtColor(src, bgr, cv::COLOR_GRAY2BGR);

    std::vector<float> inputData;
    float scale = 1.0f;
    int padX = 0, padY = 0;
    prepareLetterboxNchw(bgr, st->inputW, st->inputH, inputData, scale, padX, padY);
    auto& compiled = *st->session->compiled;
    inputData.resize(compiled.inputElements);
    std::vector<float> outputData(compiled.outputElements, 0.0f);

    std::lock_guard<std::mutex> lock(st->runMutex);
    cudaError_t ce = cudaMemcpyAsync(st->session->inputDev, inputData.data(),
                                     compiled.inputElements * sizeof(float),
                                     cudaMemcpyHostToDevice, st->session->stream);
    if (ce != cudaSuccess) {
        copyErr(err, errLen, std::string("cudaMemcpy input failed: ") + cudaGetErrorString(ce));
        return -1;
    }
    if (!st->session->context->enqueueV3(st->session->stream)) {
        copyErr(err, errLen, "TensorRT enqueueV3 failed");
        return -1;
    }
    ce = cudaMemcpyAsync(outputData.data(), st->session->outputDev,
                         compiled.outputElements * sizeof(float),
                         cudaMemcpyDeviceToHost, st->session->stream);
    if (ce != cudaSuccess) {
        copyErr(err, errLen, std::string("cudaMemcpy output failed: ") + cudaGetErrorString(ce));
        return -1;
    }
    ce = cudaStreamSynchronize(st->session->stream);
    if (ce != cudaSuccess) {
        copyErr(err, errLen, std::string("cudaStreamSynchronize failed: ") + cudaGetErrorString(ce));
        return -1;
    }

    json ann = parseAnnotations(ctx->annotations_json);
    appendTop1Classification(ann, outputData.data(), compiled.outputElements, st->labels);
    appendInferenceRun(ann, "trt.classifier", "tensorrt", "cuda",
                       st->runtimeConfig.value("precision", "fp32"), "classification",
                       "", st->modelPath);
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
    "precision": { "type": "string", "title": "TensorRT 精度", "enum": ["fp32", "fp16"], "default": "fp32" },
    "workspace_mb": { "type": "integer", "title": "Workspace (MB)", "default": 1024, "minimum": 64 },
    "device_id": { "type": "integer", "title": "CUDA 设备 ID", "default": 0, "minimum": 0 },
    "cache_dir": { "type": "string", "title": "Engine 缓存目录", "default": "" },
    "conf": { "type": "number", "title": "置信度阈值", "default": 0.35 },
    "iou": { "type": "number", "title": "NMS IoU 阈值", "default": 0.5 }
  }
})JSON";

static const char* kClsSchema = R"JSON({
  "type": "object",
  "properties": {
    "model_id": { "type": "string", "title": "模型 ID", "default": "" },
    "model_path": { "type": "string", "title": "ONNX 模型路径", "default": "" },
    "precision": { "type": "string", "title": "TensorRT 精度", "enum": ["fp32", "fp16"], "default": "fp32" },
    "workspace_mb": { "type": "integer", "title": "Workspace (MB)", "default": 1024, "minimum": 64 },
    "device_id": { "type": "integer", "title": "CUDA 设备 ID", "default": 0, "minimum": 0 },
    "cache_dir": { "type": "string", "title": "Engine 缓存目录", "default": "" }
  }
})JSON";

static const FrameDAGOperatorDescriptorV1 kOperators[] = {
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "trt.yolo_detect",
        "TensorRT 目标检测 (YOLO)",
        "ai_infer",
        "cpp",
        "NVIDIA TensorRT 通用目标检测（FP16/FP32、Engine 缓存、Letterbox + NMS）",
        kYoloSchema,
        kFrameIn, 1,
        kFrameOut, 1,
        yoloCreate, yoloConfigure, yoloConfigure, yoloProcess, yoloDestroy,
    },
    {
        FRAMEDAG_OPERATOR_ABI_VERSION,
        "trt.classifier",
        "TensorRT 图像分类",
        "ai_infer",
        "cpp",
        "NVIDIA TensorRT 图像分类与 OK/NG 质量判别",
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
