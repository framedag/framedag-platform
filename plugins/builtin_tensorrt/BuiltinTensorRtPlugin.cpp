// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <NvInfer.h>
#include <NvOnnxParser.h>
#include <cuda_runtime_api.h>
#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "InferenceCommon.h"
#include "framedag_operator.h"
#include "framedag_operator_cpp.h"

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

std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

class ScopedCudaDevice {
public:
    explicit ScopedCudaDevice(int deviceId) : target_(deviceId) {}
    ScopedCudaDevice(const ScopedCudaDevice&) = delete;
    ScopedCudaDevice& operator=(const ScopedCudaDevice&) = delete;

    ~ScopedCudaDevice()
    {
        if (switched_ && previous_ >= 0) {
            (void)cudaSetDevice(previous_);
        }
    }

    bool activate(std::string& errorOut)
    {
        int prev = -1;
        const cudaError_t ge = cudaGetDevice(&prev);
        previous_ = (ge == cudaSuccess) ? prev : -1;
        if (previous_ == target_) return true;
        const cudaError_t se = cudaSetDevice(target_);
        if (se != cudaSuccess) {
            errorOut = std::string("cudaSetDevice failed: ") + cudaGetErrorString(se);
            return false;
        }
        switched_ = (previous_ >= 0);
        return true;
    }

private:
    int target_ = 0;
    int previous_ = -1;
    bool switched_ = false;
};

template <typename T>
struct NvDeleter {
    int deviceId = 0;
    void operator()(T* ptr) const noexcept
    {
        if (!ptr) return;
        std::string ignored;
        ScopedCudaDevice guard(deviceId);
        (void)guard.activate(ignored);
        delete ptr;
    }
};

struct CudaStreamDeleter {
    int deviceId = 0;
    void operator()(cudaStream_t stream) const noexcept
    {
        if (!stream) return;
        std::string ignored;
        ScopedCudaDevice guard(deviceId);
        (void)guard.activate(ignored);
        (void)cudaStreamDestroy(stream);
    }
};

struct CudaBufferDeleter {
    int deviceId = 0;
    void operator()(void* ptr) const noexcept
    {
        if (!ptr) return;
        std::string ignored;
        ScopedCudaDevice guard(deviceId);
        (void)guard.activate(ignored);
        (void)cudaFree(ptr);
    }
};

using CudaStreamPtr =
    std::unique_ptr<std::remove_pointer_t<cudaStream_t>, CudaStreamDeleter>;
using CudaBufferPtr = std::unique_ptr<void, CudaBufferDeleter>;

bool readIntField(const json& j, const char* key, int minVal, int maxVal, int& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_number_integer() && !it->is_number_unsigned()) return false;
    const int64_t v = it->get<int64_t>();
    if (v < minVal || v > maxVal) return false;
    out = static_cast<int>(v);
    return true;
}

bool readNumberField(const json& j, const char* key, double minVal, double maxVal, double& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_number()) return false;
    const double v = it->get<double>();
    if (!std::isfinite(v) || v < minVal || v > maxVal) return false;
    out = v;
    return true;
}

bool readStringField(const json& j, const char* key, std::string& out)
{
    auto it = j.find(key);
    if (it == j.end()) return true;
    if (!it->is_string()) return false;
    out = it->get<std::string>();
    return true;
}

bool parseLabelsField(const json& j, std::vector<std::string>& out, std::string& err)
{
    if (!j.contains("labels")) return true;
    const auto& arr = j["labels"];
    if (!arr.is_array()) {
        err = "labels must be an array of strings";
        return false;
    }
    std::vector<std::string> labels;
    labels.reserve(arr.size());
    for (const auto& item : arr) {
        if (!item.is_string()) {
            err = "labels must be an array of strings";
            return false;
        }
        labels.push_back(item.get<std::string>());
    }
    out = std::move(labels);
    return true;
}

struct ParsedConfig {
    std::string modelPath;
    std::string modelId;
    std::string precision = "fp32";
    std::string cacheDir;
    json runtimeConfig = json::object();
    int workspaceMb = 1024;
    int deviceId = 0;
    int inputW = 0;
    int inputH = 0;
    float conf = 0.35f;
    float iou = 0.5f;
    std::vector<std::string> labels;
};

bool parseConfig(const json& j,
                 int defaultW,
                 int defaultH,
                 const std::vector<std::string>& defaultLabels,
                 bool withDetectorFields,
                 ParsedConfig& out,
                 std::string& err)
{
    if (!j.is_object()) {
        err = "config must be a JSON object";
        return false;
    }
    if (!readStringField(j, "model_path", out.modelPath) ||
        !readStringField(j, "model_id", out.modelId) ||
        !readStringField(j, "precision", out.precision) ||
        !readStringField(j, "cache_dir", out.cacheDir)) {
        err = "model_path/model_id/precision/cache_dir must be strings";
        return false;
    }
    out.precision = toLower(out.precision);
    if (out.precision.empty()) out.precision = "fp32";
    if (out.precision != "fp32" && out.precision != "fp16") {
        err = "TensorRT precision must be fp32 or fp16";
        return false;
    }
    out.inputW = defaultW;
    out.inputH = defaultH;
    if (!readIntField(j, "input_width", 1, 16384, out.inputW) ||
        !readIntField(j, "input_height", 1, 16384, out.inputH) ||
        !readIntField(j, "workspace_mb", 64, 1048576, out.workspaceMb) ||
        !readIntField(j, "device_id", 0, 1024, out.deviceId)) {
        err = "invalid TensorRT integer configuration field";
        return false;
    }
    out.labels = defaultLabels;
    if (!parseLabelsField(j, out.labels, err)) return false;
    if (withDetectorFields) {
        double conf = 0.35;
        double iou = 0.5;
        if (!readNumberField(j, "conf", 0.0, 1.0, conf) ||
            !readNumberField(j, "iou", 0.0, 1.0, iou)) {
            err = "conf/iou must be numbers in [0, 1]";
            return false;
        }
        out.conf = static_cast<float>(conf);
        out.iou = static_cast<float>(iou);
    }
    out.runtimeConfig = json::object();
    out.runtimeConfig["precision"] = out.precision;
    out.runtimeConfig["cache_dir"] = out.cacheDir;
    out.runtimeConfig["workspace_mb"] = out.workspaceMb;
    out.runtimeConfig["device_id"] = out.deviceId;
    return true;
}

std::string makeLoadSignature(const std::string& modelPath,
                              const json& runtimeConfig,
                              int requestedW,
                              int requestedH)
{
    return modelPath + "|" + runtimeConfig.dump() + "|" + std::to_string(requestedW) + "x" +
           std::to_string(requestedH);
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

cv::Mat makeBgrMat(const FrameDAGImageView& img)
{
    const int cvType = (img.channels == 1) ? CV_8UC1 : CV_8UC3;
    cv::Mat src(img.height, img.width, cvType, img.data, static_cast<size_t>(img.stride));
    cv::Mat bgr;
    if (src.channels() == 1) {
        cv::cvtColor(src, bgr, cv::COLOR_GRAY2BGR);
    } else if (img.format == FRAMEDAG_PIX_RGB8) {
        cv::cvtColor(src, bgr, cv::COLOR_RGB2BGR);
    } else {
        bgr = src;
    }
    return bgr;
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
    TrtLogger logger;
    int deviceId = 0;
    using RuntimePtr = std::unique_ptr<nvinfer1::IRuntime, NvDeleter<nvinfer1::IRuntime>>;
    using EnginePtr = std::unique_ptr<nvinfer1::ICudaEngine, NvDeleter<nvinfer1::ICudaEngine>>;
    RuntimePtr runtime;
    EnginePtr engine;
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
        const std::string precision =
            toLower(cfg.contains("precision") && cfg["precision"].is_string()
                        ? cfg["precision"].get<std::string>()
                        : std::string("fp32"));
        const std::string cacheDir =
            cfg.contains("cache_dir") && cfg["cache_dir"].is_string()
                ? cfg["cache_dir"].get<std::string>()
                : std::string();
        int workspaceMb = 1024;
        if (cfg.contains("workspace_mb") && cfg["workspace_mb"].is_number_integer()) {
            workspaceMb = cfg["workspace_mb"].get<int>();
        }
        int deviceId = 0;
        if (cfg.contains("device_id") && cfg["device_id"].is_number_integer()) {
            deviceId = cfg["device_id"].get<int>();
        }
        const std::string key = modelPath + "|" + precision + "|" +
                                std::to_string(requestedInputW) + "x" +
                                std::to_string(requestedInputH) + "|" +
                                std::to_string(workspaceMb) + "|" +
                                std::to_string(deviceId) + "|" + cacheDir;

        std::shared_ptr<InFlight> flight;
        bool leader = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_engines.find(key);
            if (it != m_engines.end()) {
                it->second.lastUsed = ++m_clock;
                return it->second.engine;
            }
            auto fit = m_inflight.find(key);
            if (fit != m_inflight.end()) {
                flight = fit->second;
            } else {
                flight = std::make_shared<InFlight>();
                m_inflight.emplace(key, flight);
                leader = true;
            }
        }

        if (!leader) {
            std::unique_lock<std::mutex> fl(flight->mutex);
            flight->cv.wait(fl, [&] { return flight->done; });
            if (flight->result) return flight->result;
            errorOut = flight->error;
            return nullptr;
        }

        std::shared_ptr<CompiledTrtEngine> result;
        std::string error;
        try {
            result = compileEngine(modelPath, precision, cacheDir, workspaceMb, deviceId,
                                   requestedInputW, requestedInputH, error);
        } catch (const std::exception& ex) {
            error = std::string("TensorRT load failed: ") + ex.what();
            result.reset();
        } catch (...) {
            error = "TensorRT load failed: unknown error";
            result.reset();
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_inflight.erase(key);
            if (result) {
                m_engines[key] = Entry{result, ++m_clock};
                while (m_engines.size() > kMaxCachedEngines) {
                    auto oldest = m_engines.begin();
                    for (auto it = m_engines.begin(); it != m_engines.end(); ++it) {
                        if (it->second.lastUsed < oldest->second.lastUsed) oldest = it;
                    }
                    m_engines.erase(oldest);
                }
            }
        }
        {
            std::lock_guard<std::mutex> fl(flight->mutex);
            flight->result = result;
            flight->error = error;
            flight->done = true;
        }
        flight->cv.notify_all();

        if (!result) {
            errorOut = error;
            return nullptr;
        }
        return result;
    }

private:
    struct Entry {
        std::shared_ptr<CompiledTrtEngine> engine;
        uint64_t lastUsed = 0;
    };

    struct InFlight {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        std::shared_ptr<CompiledTrtEngine> result;
        std::string error;
    };

    static constexpr size_t kMaxCachedEngines = 8;

    EnginePool() = default;

    static std::shared_ptr<CompiledTrtEngine> compileEngine(
        const std::string& modelPath,
        const std::string& precision,
        const std::string& cacheDir,
        int workspaceMb,
        int deviceId,
        int requestedInputW,
        int requestedInputH,
        std::string& errorOut)
    {
        try {
            auto compiled = std::make_shared<CompiledTrtEngine>();
            compiled->deviceId = deviceId;
            ScopedCudaDevice cudaGuard(deviceId);
            if (!cudaGuard.activate(errorOut)) return nullptr;

            const std::string cachePath = buildCachePath(
                cacheDir, modelPath, precision, requestedInputW, requestedInputH,
                workspaceMb, deviceId);

            nvinfer1::IRuntime* rawRuntime =
                nvinfer1::createInferRuntime(compiled->logger);
            if (!rawRuntime) {
                errorOut = "TensorRT createInferRuntime failed";
                return nullptr;
            }
            compiled->runtime =
                CompiledTrtEngine::RuntimePtr(rawRuntime, NvDeleter<nvinfer1::IRuntime>{deviceId});

            if (!cachePath.empty() && std::filesystem::exists(cachePath)) {
                std::vector<char> cachedPlan;
                if (readBinaryFile(cachePath, cachedPlan)) {
                    auto* rawEngine = compiled->runtime->deserializeCudaEngine(
                        cachedPlan.data(), cachedPlan.size());
                    if (rawEngine) {
                        compiled->engine = CompiledTrtEngine::EnginePtr(
                            rawEngine, NvDeleter<nvinfer1::ICudaEngine>{deviceId});
                    }
                }
            }

            if (!compiled->engine) {
                std::unique_ptr<nvinfer1::IBuilder> builder(
                    nvinfer1::createInferBuilder(compiled->logger));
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
                    nvonnxparser::createParser(*network, compiled->logger));
                if (!parser) {
                    errorOut = "TensorRT create ONNX parser failed";
                    return nullptr;
                }
                if (!parser->parseFromFile(
                        modelPath.c_str(),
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
                if (inDims.d[0] > 0 && inDims.d[0] != 1) {
                    errorOut = "TensorRT input batch dimension must be 1";
                    return nullptr;
                }
                if (inDims.d[1] > 0 && inDims.d[1] != 3) {
                    errorOut = "TensorRT input channel dimension must be 3";
                    return nullptr;
                }
                if (inDims.d[0] <= 0) inDims.d[0] = 1;
                if (inDims.d[1] <= 0) inDims.d[1] = 3;
                if (inDims.d[2] <= 0) {
                    inDims.d[2] = requestedInputH > 0 ? requestedInputH : 640;
                }
                if (inDims.d[3] <= 0) {
                    inDims.d[3] = requestedInputW > 0 ? requestedInputW : 640;
                }
                if (inDims.d[2] <= 0 || inDims.d[3] <= 0) {
                    errorOut = "TensorRT input spatial dimensions must be positive";
                    return nullptr;
                }
                inputTensor->setDimensions(inDims);

                std::unique_ptr<nvinfer1::IBuilderConfig> config(builder->createBuilderConfig());
                if (!config) {
                    errorOut = "TensorRT createBuilderConfig failed";
                    return nullptr;
                }
                const size_t workspaceBytes =
                    static_cast<size_t>(std::max(1, workspaceMb)) * 1024ULL * 1024ULL;
                config->setMemoryPoolLimit(nvinfer1::MemoryPoolType::kWORKSPACE,
                                           workspaceBytes);
#if NV_TENSORRT_MAJOR < 11
                if (precision == "fp16") {
                    if (builder->platformHasFastFp16()) {
                        config->setFlag(nvinfer1::BuilderFlag::kFP16);
                    } else {
                        compiled->logger.log(
                            nvinfer1::ILogger::Severity::kWARNING,
                            "precision=fp16 requested but platform does not support fast "
                            "FP16; building an FP32 engine");
                    }
                }
#else
                (void)builder;
                if (precision == "fp16") {
                    compiled->logger.log(
                        nvinfer1::ILogger::Severity::kWARNING,
                        "TensorRT 11+ does not expose the legacy FP16 builder flag; "
                        "precision=fp16 cannot be forced and engine precision follows the "
                        "ONNX network definition");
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
                auto* rawEngine = compiled->runtime->deserializeCudaEngine(
                    plan->data(), plan->size());
                if (!rawEngine) {
                    errorOut = "TensorRT deserializeCudaEngine failed";
                    return nullptr;
                }
                compiled->engine = CompiledTrtEngine::EnginePtr(
                    rawEngine, NvDeleter<nvinfer1::ICudaEngine>{deviceId});
            }

            const int32_t nbTensors = compiled->engine->getNbIOTensors();
            for (int32_t i = 0; i < nbTensors; ++i) {
                const char* name = compiled->engine->getIOTensorName(i);
                if (!name) continue;
                auto mode = compiled->engine->getTensorIOMode(name);
                if (mode == nvinfer1::TensorIOMode::kINPUT && compiled->inputName.empty()) {
                    compiled->inputName = name;
                } else if (mode == nvinfer1::TensorIOMode::kOUTPUT &&
                           compiled->outputName.empty()) {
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
            compiled->inputDims =
                compiled->engine->getTensorShape(compiled->inputName.c_str());
            if (compiled->inputDims.nbDims != 4 || compiled->inputDims.d[0] != 1 ||
                compiled->inputDims.d[1] != 3 || compiled->inputDims.d[2] <= 0 ||
                compiled->inputDims.d[3] <= 0) {
                errorOut = "TensorRT engine produced unsupported input shape (expected [1,3,H,W])";
                return nullptr;
            }
            compiled->inputH = static_cast<int>(compiled->inputDims.d[2]);
            compiled->inputW = static_cast<int>(compiled->inputDims.d[3]);
            compiled->inputElements = dimsVolume(compiled->inputDims);
            const size_t expectedInput =
                3ULL * static_cast<size_t>(compiled->inputH) *
                static_cast<size_t>(compiled->inputW);
            if (compiled->inputElements == 0 ||
                compiled->inputElements != expectedInput) {
                errorOut = "TensorRT engine input element count is invalid";
                return nullptr;
            }

            nvinfer1::Dims outDims =
                compiled->engine->getTensorShape(compiled->outputName.c_str());
            compiled->outputShape = dimsToVector(outDims);
            compiled->outputElements = dimsVolume(outDims);
            bool outputDynamic = false;
            for (auto d : compiled->outputShape) {
                if (d <= 0) outputDynamic = true;
            }
            if (compiled->outputShape.empty() || compiled->outputElements == 0 ||
                outputDynamic) {
                errorOut = "TensorRT backend requires static output tensor shapes";
                return nullptr;
            }
            return compiled;
        } catch (const std::exception& ex) {
            errorOut = std::string("TensorRT load failed: ") + ex.what();
            return nullptr;
        } catch (...) {
            errorOut = "TensorRT load failed: unknown error";
            return nullptr;
        }
    }

    std::mutex m_mutex;
    uint64_t m_clock = 0;
    std::unordered_map<std::string, Entry> m_engines;
    std::unordered_map<std::string, std::shared_ptr<InFlight>> m_inflight;
};

struct TrtSession {
    using ContextPtr =
        std::unique_ptr<nvinfer1::IExecutionContext, NvDeleter<nvinfer1::IExecutionContext>>;

    std::shared_ptr<CompiledTrtEngine> compiled;
    ContextPtr context;
    CudaStreamPtr stream;
    CudaBufferPtr inputDev;
    CudaBufferPtr outputDev;
    int deviceId = 0;
    nvinfer1::Dims outputDims{};
    std::vector<int64_t> outputShape;
    size_t outputElements = 0;

    ~TrtSession() { reset(); }

    void reset() noexcept
    {
        context.reset();
        inputDev.reset();
        outputDev.reset();
        stream.reset();
        compiled.reset();
        deviceId = 0;
        outputDims = nvinfer1::Dims{};
        outputShape.clear();
        outputElements = 0;
    }

    bool prepare(const std::shared_ptr<CompiledTrtEngine>& engine, std::string& errorOut)
    {
        reset();
        if (!engine || !engine->engine) {
            errorOut = "TensorRT engine is null";
            return false;
        }
        compiled = engine;
        deviceId = engine->deviceId;
        ScopedCudaDevice guard(deviceId);
        if (!guard.activate(errorOut)) {
            reset();
            return false;
        }

        nvinfer1::IExecutionContext* rawContext =
            compiled->engine->createExecutionContext();
        if (!rawContext) {
            errorOut = "TensorRT createExecutionContext failed";
            reset();
            return false;
        }
        context = ContextPtr(rawContext,
                             NvDeleter<nvinfer1::IExecutionContext>{deviceId});
        if (!context->setInputShape(compiled->inputName.c_str(), compiled->inputDims)) {
            errorOut = "TensorRT setInputShape failed";
            reset();
            return false;
        }
        outputDims = context->getTensorShape(compiled->outputName.c_str());
        outputShape = dimsToVector(outputDims);
        outputElements = dimsVolume(outputDims);
        if (outputShape.empty() || outputElements == 0) {
            errorOut = "TensorRT output shape unresolved";
            reset();
            return false;
        }

        cudaStream_t rawStream = nullptr;
        cudaError_t ce = cudaStreamCreate(&rawStream);
        if (ce != cudaSuccess || !rawStream) {
            errorOut = std::string("cudaStreamCreate failed: ") + cudaGetErrorString(ce);
            reset();
            return false;
        }
        stream = CudaStreamPtr(rawStream, CudaStreamDeleter{deviceId});

        if (compiled->inputElements == 0 || compiled->outputElements == 0) {
            errorOut = "TensorRT I/O element count is invalid";
            reset();
            return false;
        }
        void* rawInput = nullptr;
        ce = cudaMalloc(&rawInput, compiled->inputElements * sizeof(float));
        if (ce != cudaSuccess || !rawInput) {
            errorOut = std::string("cudaMalloc input failed: ") + cudaGetErrorString(ce);
            reset();
            return false;
        }
        inputDev = CudaBufferPtr(rawInput, CudaBufferDeleter{deviceId});

        void* rawOutput = nullptr;
        ce = cudaMalloc(&rawOutput, compiled->outputElements * sizeof(float));
        if (ce != cudaSuccess || !rawOutput) {
            errorOut = std::string("cudaMalloc output failed: ") + cudaGetErrorString(ce);
            reset();
            return false;
        }
        outputDev = CudaBufferPtr(rawOutput, CudaBufferDeleter{deviceId});

        if (!context->setTensorAddress(compiled->inputName.c_str(), inputDev.get()) ||
            !context->setTensorAddress(compiled->outputName.c_str(), outputDev.get())) {
            errorOut = "TensorRT setTensorAddress failed";
            reset();
            return false;
        }
        return true;
    }
};

// ---------- 1. trt.yolo_detect ----------
struct TrtYoloState {
    std::string modelPath;
    std::string modelId;
    json runtimeConfig = json::object();
    int inputW = 640;
    int inputH = 640;
    float conf = 0.35f;
    float iou = 0.50f;
    std::vector<std::string> labels = {"object", "defect", "person"};
    std::string configSignature;
    std::shared_ptr<TrtSession> session;
    std::mutex stateMutex;
    std::mutex runMutex;
};

void* yoloCreate()
{
    try {
        return std::make_unique<TrtYoloState>().release();
    } catch (...) {
        return nullptr;
    }
}

void yoloDestroy(void* p)
{
    try {
        delete static_cast<TrtYoloState*>(p);
    } catch (...) {
    }
}

int yoloConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<TrtYoloState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid trt.yolo_detect config JSON");
            return -1;
        }
        ParsedConfig cfg;
        std::string perr;
        if (!parseConfig(j, 640, 640, {"object", "defect", "person"}, true, cfg, perr)) {
            copyErr(err, errLen, perr);
            return -1;
        }
        const std::string signature = cfg.modelPath.empty()
                                          ? std::string()
                                          : makeLoadSignature(cfg.modelPath, cfg.runtimeConfig,
                                                              cfg.inputW, cfg.inputH);
        std::string oldPath;
        std::string oldSig;
        bool hadSession = false;
        {
            std::lock_guard<std::mutex> lock(st->stateMutex);
            oldPath = st->modelPath;
            oldSig = st->configSignature;
            hadSession = static_cast<bool>(st->session);
        }
        const bool needReload =
            !cfg.modelPath.empty() &&
            (cfg.modelPath != oldPath || signature != oldSig || !hadSession);

        std::shared_ptr<TrtSession> newSession;
        int effectiveW = cfg.inputW;
        int effectiveH = cfg.inputH;
        if (needReload) {
            std::string loadErr;
            auto engine = EnginePool::instance().acquire(
                cfg.modelPath, cfg.runtimeConfig, cfg.inputW, cfg.inputH, loadErr);
            if (!engine) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            newSession = std::make_shared<TrtSession>();
            if (!newSession->prepare(engine, loadErr)) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            effectiveW = engine->inputW;
            effectiveH = engine->inputH;
            if (effectiveW <= 0 || effectiveH <= 0) {
                copyErr(err, errLen, "invalid TensorRT input dimensions");
                return -1;
            }
        }

        {
            std::lock_guard<std::mutex> lock(st->stateMutex);
            st->modelPath = cfg.modelPath;
            st->modelId = cfg.modelId;
            st->runtimeConfig = cfg.runtimeConfig;
            st->conf = cfg.conf;
            st->iou = cfg.iou;
            st->labels = std::move(cfg.labels);
            if (cfg.modelPath.empty()) {
                st->session.reset();
                st->inputW = cfg.inputW;
                st->inputH = cfg.inputH;
                st->configSignature.clear();
            } else if (needReload) {
                st->session = std::move(newSession);
                st->inputW = effectiveW;
                st->inputH = effectiveH;
                st->configSignature = signature;
            } else {
                st->configSignature = signature;
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("trt.yolo_detect configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "trt.yolo_detect configure failed: unknown error");
        return -1;
    }
}

int yoloProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<TrtYoloState*>(p);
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
        std::shared_ptr<TrtSession> session;
        std::string modelId;
        std::string modelPath;
        json runtimeConfig;
        int inputW = 0;
        int inputH = 0;
        float conf = 0.0f;
        float iou = 0.0f;
        std::vector<std::string> labels;
        {
            std::lock_guard<std::mutex> lock(st->stateMutex);
            session = st->session;
            modelId = st->modelId;
            modelPath = st->modelPath;
            runtimeConfig = st->runtimeConfig;
            inputW = st->inputW;
            inputH = st->inputH;
            conf = st->conf;
            iou = st->iou;
            labels = st->labels;
        }
        if (!session || !session->compiled || !session->context || !session->inputDev ||
            !session->outputDev || !session->stream) {
            copyErr(err, errLen, "trt.yolo_detect model not loaded (set model_path or model_id)");
            return -1;
        }
        if (inputW <= 0 || inputH <= 0) {
            copyErr(err, errLen, "invalid TensorRT input dimensions");
            return -1;
        }
        cv::Mat bgr = makeBgrMat(ctx->image);

        std::vector<float> inputData;
        float scale = 1.0f;
        int padX = 0;
        int padY = 0;
        prepareLetterboxNchw(bgr, inputW, inputH, inputData, scale, padX, padY);
        const auto& compiled = *session->compiled;
        if (inputData.size() != compiled.inputElements) {
            copyErr(err, errLen, "TensorRT input tensor size mismatch");
            return -1;
        }
        if (session->outputElements == 0 || session->outputShape.empty()) {
            copyErr(err, errLen, "TensorRT output tensor is empty");
            return -1;
        }
        std::vector<float> outputData(session->outputElements, 0.0f);

        {
            std::lock_guard<std::mutex> lock(st->runMutex);
            ScopedCudaDevice guard(session->deviceId);
            if (!guard.activate(verr)) {
                copyErr(err, errLen, verr);
                return -1;
            }
            cudaError_t ce = cudaMemcpyAsync(
                session->inputDev.get(), inputData.data(),
                compiled.inputElements * sizeof(float), cudaMemcpyHostToDevice,
                session->stream.get());
            if (ce != cudaSuccess) {
                copyErr(err, errLen,
                        std::string("cudaMemcpy input failed: ") + cudaGetErrorString(ce));
                return -1;
            }
            if (!session->context->enqueueV3(session->stream.get())) {
                copyErr(err, errLen, "TensorRT enqueueV3 failed");
                return -1;
            }
            ce = cudaMemcpyAsync(outputData.data(), session->outputDev.get(),
                                 session->outputElements * sizeof(float),
                                 cudaMemcpyDeviceToHost, session->stream.get());
            if (ce != cudaSuccess) {
                copyErr(err, errLen,
                        std::string("cudaMemcpy output failed: ") + cudaGetErrorString(ce));
                return -1;
            }
            ce = cudaStreamSynchronize(session->stream.get());
            if (ce != cudaSuccess) {
                copyErr(err, errLen,
                        std::string("cudaStreamSynchronize failed: ") +
                            cudaGetErrorString(ce));
                return -1;
            }
        }

        json ann = parseAnnotations(ctx->annotations_json);
        appendYoloDetections(ann, outputData.data(), session->outputShape, labels, conf, iou,
                             bgr.cols, bgr.rows, scale, padX, padY,
                             "trt_" + std::to_string(ctx->frame_id));
        appendInferenceRun(ann, "trt.yolo_detect", "tensorrt", "cuda",
                           runtimeConfig.value("precision", "fp32"), "detection", modelId,
                           modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("trt.yolo_detect failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "trt.yolo_detect failed: unknown error");
        return -1;
    }
}

// ---------- 2. trt.classifier ----------
struct TrtClsState {
    std::string modelPath;
    std::string modelId;
    json runtimeConfig = json::object();
    int inputW = 224;
    int inputH = 224;
    std::vector<std::string> labels = {"ok", "ng"};
    std::string configSignature;
    std::shared_ptr<TrtSession> session;
    std::mutex stateMutex;
    std::mutex runMutex;
};

void* clsCreate()
{
    try {
        return std::make_unique<TrtClsState>().release();
    } catch (...) {
        return nullptr;
    }
}

void clsDestroy(void* p)
{
    try {
        delete static_cast<TrtClsState*>(p);
    } catch (...) {
    }
}

int clsConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<TrtClsState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid trt.classifier config JSON");
            return -1;
        }
        ParsedConfig cfg;
        std::string perr;
        if (!parseConfig(j, 224, 224, {"ok", "ng"}, false, cfg, perr)) {
            copyErr(err, errLen, perr);
            return -1;
        }
        const std::string signature = cfg.modelPath.empty()
                                          ? std::string()
                                          : makeLoadSignature(cfg.modelPath, cfg.runtimeConfig,
                                                              cfg.inputW, cfg.inputH);
        std::string oldPath;
        std::string oldSig;
        bool hadSession = false;
        {
            std::lock_guard<std::mutex> lock(st->stateMutex);
            oldPath = st->modelPath;
            oldSig = st->configSignature;
            hadSession = static_cast<bool>(st->session);
        }
        const bool needReload =
            !cfg.modelPath.empty() &&
            (cfg.modelPath != oldPath || signature != oldSig || !hadSession);

        std::shared_ptr<TrtSession> newSession;
        int effectiveW = cfg.inputW;
        int effectiveH = cfg.inputH;
        if (needReload) {
            std::string loadErr;
            auto engine = EnginePool::instance().acquire(
                cfg.modelPath, cfg.runtimeConfig, cfg.inputW, cfg.inputH, loadErr);
            if (!engine) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            newSession = std::make_shared<TrtSession>();
            if (!newSession->prepare(engine, loadErr)) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            effectiveW = engine->inputW;
            effectiveH = engine->inputH;
            if (effectiveW <= 0 || effectiveH <= 0) {
                copyErr(err, errLen, "invalid TensorRT input dimensions");
                return -1;
            }
        }

        {
            std::lock_guard<std::mutex> lock(st->stateMutex);
            st->modelPath = cfg.modelPath;
            st->modelId = cfg.modelId;
            st->runtimeConfig = cfg.runtimeConfig;
            st->labels = std::move(cfg.labels);
            if (cfg.modelPath.empty()) {
                st->session.reset();
                st->inputW = cfg.inputW;
                st->inputH = cfg.inputH;
                st->configSignature.clear();
            } else if (needReload) {
                st->session = std::move(newSession);
                st->inputW = effectiveW;
                st->inputH = effectiveH;
                st->configSignature = signature;
            } else {
                st->configSignature = signature;
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("trt.classifier configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "trt.classifier configure failed: unknown error");
        return -1;
    }
}

int clsProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<TrtClsState*>(p);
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
        std::shared_ptr<TrtSession> session;
        std::string modelId;
        std::string modelPath;
        json runtimeConfig;
        int inputW = 0;
        int inputH = 0;
        std::vector<std::string> labels;
        {
            std::lock_guard<std::mutex> lock(st->stateMutex);
            session = st->session;
            modelId = st->modelId;
            modelPath = st->modelPath;
            runtimeConfig = st->runtimeConfig;
            inputW = st->inputW;
            inputH = st->inputH;
            labels = st->labels;
        }
        if (!session || !session->compiled || !session->context || !session->inputDev ||
            !session->outputDev || !session->stream) {
            copyErr(err, errLen, "trt.classifier model not loaded (set model_path or model_id)");
            return -1;
        }
        if (inputW <= 0 || inputH <= 0) {
            copyErr(err, errLen, "invalid TensorRT input dimensions");
            return -1;
        }
        cv::Mat bgr = makeBgrMat(ctx->image);

        std::vector<float> inputData;
        float scale = 1.0f;
        int padX = 0;
        int padY = 0;
        prepareLetterboxNchw(bgr, inputW, inputH, inputData, scale, padX, padY);
        const auto& compiled = *session->compiled;
        if (inputData.size() != compiled.inputElements) {
            copyErr(err, errLen, "TensorRT input tensor size mismatch");
            return -1;
        }
        if (session->outputElements == 0 || session->outputShape.empty()) {
            copyErr(err, errLen, "TensorRT output tensor is empty");
            return -1;
        }
        std::vector<float> outputData(session->outputElements, 0.0f);

        {
            std::lock_guard<std::mutex> lock(st->runMutex);
            ScopedCudaDevice guard(session->deviceId);
            if (!guard.activate(verr)) {
                copyErr(err, errLen, verr);
                return -1;
            }
            cudaError_t ce = cudaMemcpyAsync(
                session->inputDev.get(), inputData.data(),
                compiled.inputElements * sizeof(float), cudaMemcpyHostToDevice,
                session->stream.get());
            if (ce != cudaSuccess) {
                copyErr(err, errLen,
                        std::string("cudaMemcpy input failed: ") + cudaGetErrorString(ce));
                return -1;
            }
            if (!session->context->enqueueV3(session->stream.get())) {
                copyErr(err, errLen, "TensorRT enqueueV3 failed");
                return -1;
            }
            ce = cudaMemcpyAsync(outputData.data(), session->outputDev.get(),
                                 session->outputElements * sizeof(float),
                                 cudaMemcpyDeviceToHost, session->stream.get());
            if (ce != cudaSuccess) {
                copyErr(err, errLen,
                        std::string("cudaMemcpy output failed: ") + cudaGetErrorString(ce));
                return -1;
            }
            ce = cudaStreamSynchronize(session->stream.get());
            if (ce != cudaSuccess) {
                copyErr(err, errLen,
                        std::string("cudaStreamSynchronize failed: ") +
                            cudaGetErrorString(ce));
                return -1;
            }
        }

        json ann = parseAnnotations(ctx->annotations_json);
        appendTop1Classification(ann, outputData.data(), outputData.size(), labels);
        appendInferenceRun(ann, "trt.classifier", "tensorrt", "cuda",
                           runtimeConfig.value("precision", "fp32"), "classification",
                           modelId, modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("trt.classifier failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "trt.classifier failed: unknown error");
        return -1;
    }
}

FRAMEDAG_TYPED_WRAPPER(yolo, yoloCreate, yoloConfigure, yoloProcess, yoloDestroy)
FRAMEDAG_TYPED_WRAPPER(cls, clsCreate, clsConfigure, clsProcess, clsDestroy)

static constexpr const char* kTrtPrecisions = R"({"enum":["fp32","fp16"]})";
static const FrameDAGNodePort kTrtYoloIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("model_id", "String", "Model ID", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "ONNX Model Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("precision", "Enum", "TensorRT Precision", "\"fp32\"", kTrtPrecisions, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("workspace_mb", "Int", "Workspace (MB)", "1024", R"({"minimum":64})", "{}"),
    FRAMEDAG_PORT_PARAM("device_id", "Int", "CUDA Device ID", "0", R"({"minimum":0})", "{}"),
    FRAMEDAG_PORT_PARAM("cache_dir", "String", "Engine Cache Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("input_width", "Int", "Input Width", "640", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("input_height", "Int", "Input Height", "640", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("labels", "Json", "Class Labels", R"(["object","defect","person"])", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("conf", "Float", "Confidence Threshold", "0.35", R"({"minimum":0.01,"maximum":0.99})", R"({"widget":"slider","step":0.01})"),
    FRAMEDAG_PORT_PARAM("iou", "Float", "NMS IoU Threshold", "0.5", R"({"minimum":0.05,"maximum":0.95})", R"({"widget":"slider","step":0.01})"),
};
static const FrameDAGNodePort kTrtClsIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("model_id", "String", "Model ID", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "ONNX Model Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("precision", "Enum", "TensorRT Precision", "\"fp32\"", kTrtPrecisions, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("workspace_mb", "Int", "Workspace (MB)", "1024", R"({"minimum":64})", "{}"),
    FRAMEDAG_PORT_PARAM("device_id", "Int", "CUDA Device ID", "0", R"({"minimum":0})", "{}"),
    FRAMEDAG_PORT_PARAM("cache_dir", "String", "Engine Cache Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("input_width", "Int", "Input Width", "224", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("input_height", "Int", "Input Height", "224", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("labels", "Json", "Class Labels", R"(["ok","ng"])", "{}", R"({"widget":"textarea"})"),
};
static const FrameDAGNodePort kFrameOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOperators[] = {
    {
        "trt.yolo_detect", "TensorRT Object Detection (YOLO)", "ai_infer", "cpp",
        "NVIDIA TensorRT general object detection (FP16/FP32, engine caching, Letterbox + NMS)", "none",
        kTrtYoloIn, std::size(kTrtYoloIn), kFrameOut, std::size(kFrameOut),
        yoloTypedCreate, yoloTypedConfigure, yoloTypedConfigure, yoloTypedProcess,
        yoloTypedDestroy, yoloTypedRelease,
    },
    {
        "trt.classifier", "TensorRT Image Classification", "ai_infer", "cpp",
        "NVIDIA TensorRT image classification with OK/NG quality judgement", "none",
        kTrtClsIn, std::size(kTrtClsIn), kFrameOut, std::size(kFrameOut),
        clsTypedCreate, clsTypedConfigure, clsTypedConfigure, clsTypedProcess,
        clsTypedDestroy, clsTypedRelease,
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
