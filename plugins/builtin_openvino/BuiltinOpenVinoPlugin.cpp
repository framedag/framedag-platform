// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>
#include <openvino/openvino.hpp>

#include "InferenceCommon.h"
#include "framedag_operator.h"
#include "framedag_operator_cpp.h"

namespace {

using json = nlohmann::json;
using framedag_infer::appendInferenceRun;
using framedag_infer::appendTop1Classification;
using framedag_infer::appendYoloDetections;
using framedag_infer::backendOptionsToStrings;
using framedag_infer::copyErr;
using framedag_infer::dupCString;
using framedag_infer::parseAnnotations;
using framedag_infer::prepareLetterboxNchw;
using framedag_infer::releaseOutput;

std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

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

bool isSupportedDeviceName(std::string_view name)
{
    if (name.empty()) return true;
    const std::string lower = toLower(std::string(name));
    static constexpr std::array<std::string_view, 17> kExact = {
        "cpu", "gpu", "npu", "auto",
        "ov_cpu", "ov_gpu", "ov_npu", "ov_auto",
        "openvino_cpu", "openvino_gpu", "openvino_npu", "openvino_auto",
        "logical_cpu", "ov", "openvino",
        "gpu.0", "gpu.1",
    };
    if (std::find(kExact.begin(), kExact.end(), std::string_view(lower)) != kExact.end()) {
        return true;
    }
    return lower.find("cpu") != std::string::npos ||
           lower.find("gpu") != std::string::npos ||
           lower.find("npu") != std::string::npos;
}

std::string resolveDevice(const json& cfg)
{
    std::string dev = cfg.contains("device") && cfg["device"].is_string()
                          ? cfg["device"].get<std::string>()
                          : std::string();
    if (dev.empty()) {
        dev = cfg.contains("backend") && cfg["backend"].is_string()
                  ? cfg["backend"].get<std::string>()
                  : std::string("cpu");
    }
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

bool parseBackendOptionsJson(const json& value, json& out, std::string& err)
{
    if (value.is_object()) {
        out = value;
        return true;
    }
    if (value.is_string()) {
        auto parsed = json::parse(value.get<std::string>(), nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object()) {
            out = std::move(parsed);
            return true;
        }
    }
    err = "backend_options must be a JSON object or object-encoded string";
    return false;
}

struct RuntimeConfig {
    json runtimeJson = json::object();
};

bool parseRuntimeConfig(const json& j, RuntimeConfig& out, std::string& err)
{
    std::string device;
    std::string backend;
    std::string precision;
    bool hasPrecision = false;
    std::string cacheDir;

    if (!readStringField(j, "device", device) ||
        !readStringField(j, "backend", backend) ||
        !readStringField(j, "precision", precision) ||
        !readStringField(j, "cache_dir", cacheDir)) {
        err = "runtime config string fields must be strings";
        return false;
    }
    if (!device.empty() && !isSupportedDeviceName(device)) {
        err = "unsupported OpenVINO device: " + device;
        return false;
    }
    if (!backend.empty() && !isSupportedDeviceName(backend)) {
        err = "unsupported OpenVINO backend/device: " + backend;
        return false;
    }
    if (j.contains("precision")) hasPrecision = true;
    if (hasPrecision) {
        precision = toLower(precision);
        if (precision != "fp32" && precision != "fp16") {
            err = "OpenVINO precision must be fp32 or fp16";
            return false;
        }
    } else {
        precision = "fp32";
    }

    json options = json::object();
    const bool hasOpt1 = j.contains("backend_options");
    const bool hasOpt2 = j.contains("backendOptions");
    if (hasOpt1 && hasOpt2) {
        json o1;
        json o2;
        if (!parseBackendOptionsJson(j["backend_options"], o1, err) ||
            !parseBackendOptionsJson(j["backendOptions"], o2, err)) {
            return false;
        }
        if (o1 != o2) {
            err = "conflicting backend_options and backendOptions";
            return false;
        }
        options = std::move(o1);
    } else if (hasOpt1) {
        if (!parseBackendOptionsJson(j["backend_options"], options, err)) return false;
    } else if (hasOpt2) {
        if (!parseBackendOptionsJson(j["backendOptions"], options, err)) return false;
    }

    json runtime = json::object();
    if (j.contains("device")) runtime["device"] = device;
    if (j.contains("backend")) runtime["backend"] = backend;
    runtime["precision"] = precision;
    runtime["cache_dir"] = cacheDir;
    runtime["backend_options"] = std::move(options);
    out.runtimeJson = std::move(runtime);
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
    RuntimeConfig runtime;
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
        !readStringField(j, "model_id", out.modelId)) {
        err = "model_path/model_id must be strings";
        return false;
    }
    out.inputW = defaultW;
    out.inputH = defaultH;
    if (!readIntField(j, "input_width", 1, 16384, out.inputW) ||
        !readIntField(j, "input_height", 1, 16384, out.inputH)) {
        err = "input_width/input_height must be integers in [1, 16384]";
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
    if (!parseRuntimeConfig(j, out.runtime, err)) return false;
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

struct CachedCompiledModel {
    std::shared_ptr<ov::CompiledModel> compiled;
    int inputW = 0;
    int inputH = 0;
    bool inputFloat32 = true;
    bool outputFloat32 = true;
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
                                                 int requestedW,
                                                 int requestedH,
                                                 std::string& errorOut)
    {
        const std::string device = resolveDevice(cfg);
        const std::string precision =
            toLower(cfg.contains("precision") && cfg["precision"].is_string()
                        ? cfg["precision"].get<std::string>()
                        : std::string("fp32"));
        const json rawOptions =
            cfg.contains("backend_options")
                ? framedag_infer::parseBackendOptions(cfg["backend_options"])
                : json::object();
        const std::string cacheDir =
            cfg.contains("cache_dir") && cfg["cache_dir"].is_string()
                ? cfg["cache_dir"].get<std::string>()
                : std::string();
        const std::string key = modelPath + "|" + device + "|" + precision + "|" +
                                rawOptions.dump() + "|" + cacheDir + "|" +
                                std::to_string(requestedW) + "x" + std::to_string(requestedH);

        std::shared_ptr<InFlight> flight;
        bool leader = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_models.find(key);
            if (it != m_models.end()) {
                it->second.lastUsed = ++m_clock;
                return it->second.model;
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

        std::shared_ptr<CachedCompiledModel> result;
        std::string error;
        try {
            result = compileModel(modelPath, cfg, device, precision, rawOptions,
                                  cacheDir, requestedW, requestedH, error);
        } catch (const std::exception& ex) {
            error = std::string("OpenVINO load failed: ") + ex.what();
            result.reset();
        } catch (...) {
            error = "OpenVINO load failed: unknown error";
            result.reset();
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_inflight.erase(key);
            if (result) {
                m_models[key] = Entry{result, ++m_clock};
                while (m_models.size() > kMaxCachedModels) {
                    auto oldest = m_models.begin();
                    for (auto it = m_models.begin(); it != m_models.end(); ++it) {
                        if (it->second.lastUsed < oldest->second.lastUsed) oldest = it;
                    }
                    m_models.erase(oldest);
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
        std::shared_ptr<CachedCompiledModel> model;
        uint64_t lastUsed = 0;
    };

    struct InFlight {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        std::shared_ptr<CachedCompiledModel> result;
        std::string error;
    };

    static constexpr size_t kMaxCachedModels = 8;

    CompilePool() = default;

    static std::shared_ptr<CachedCompiledModel> compileModel(
        const std::string& modelPath,
        const json& cfg,
        const std::string& device,
        const std::string& precision,
        const json& rawOptions,
        const std::string& cacheDir,
        int requestedW,
        int requestedH,
        std::string& errorOut)
    {
        (void)cfg;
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
            if (!cacheDir.empty() && !ovOptions.count("CACHE_DIR")) {
                ovOptions["CACHE_DIR"] = cacheDir;
            }
            ov::Core core;
            auto model = core.read_model(modelPath);
            auto cached = std::make_shared<CachedCompiledModel>();
            cached->compiled = std::make_shared<ov::CompiledModel>(
                core.compile_model(model, device, ovOptions));
            if (!cached->compiled || cached->compiled->inputs().empty()) {
                errorOut = "OpenVINO model has no inputs";
                return nullptr;
            }
            if (cached->compiled->outputs().empty()) {
                errorOut = "OpenVINO model has no outputs";
                return nullptr;
            }
            const auto input = cached->compiled->input(0);
            if (input.get_element_type() != ov::element::f32) {
                errorOut = "OpenVINO only supports float32 model inputs";
                return nullptr;
            }
            const auto partial = input.get_partial_shape();
            if (!partial.rank().is_static() || partial.rank().get_length() != 4) {
                errorOut = "OpenVINO model input must have rank 4 (NCHW)";
                return nullptr;
            }
            if (partial[0].is_static() && partial[0].get_length() > 0 &&
                partial[0].get_length() != 1) {
                errorOut = "OpenVINO model input batch dimension must be 1";
                return nullptr;
            }
            if (partial[1].is_static() && partial[1].get_length() > 0 &&
                partial[1].get_length() != 3) {
                errorOut = "OpenVINO model input channel dimension must be 3";
                return nullptr;
            }
            if (partial[2].is_static() && partial[2].get_length() > 0) {
                cached->inputH = static_cast<int>(partial[2].get_length());
            }
            if (partial[3].is_static() && partial[3].get_length() > 0) {
                cached->inputW = static_cast<int>(partial[3].get_length());
            }
            const auto output = cached->compiled->output(0);
            if (output.get_element_type() != ov::element::f32) {
                errorOut = "OpenVINO only supports float32 model outputs";
                return nullptr;
            }
            cached->inputFloat32 = true;
            cached->outputFloat32 = true;
            (void)requestedW;
            (void)requestedH;
            return cached;
        } catch (const std::exception& ex) {
            errorOut = std::string("OpenVINO load failed: ") + ex.what();
            return nullptr;
        } catch (...) {
            errorOut = "OpenVINO load failed: unknown error";
            return nullptr;
        }
    }

    std::mutex m_mutex;
    uint64_t m_clock = 0;
    std::unordered_map<std::string, Entry> m_models;
    std::unordered_map<std::string, std::shared_ptr<InFlight>> m_inflight;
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

void* yoloCreate()
{
    try {
        return std::make_unique<OvYoloState>().release();
    } catch (...) {
        return nullptr;
    }
}

void yoloDestroy(void* p)
{
    try {
        delete static_cast<OvYoloState*>(p);
    } catch (...) {
    }
}

int yoloConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<OvYoloState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid ov.yolo_detect config JSON");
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
                                          : makeLoadSignature(cfg.modelPath, cfg.runtime.runtimeJson,
                                                              cfg.inputW, cfg.inputH);
        const bool needReload =
            !cfg.modelPath.empty() &&
            (cfg.modelPath != st->modelPath || signature != st->configSignature ||
             !st->compiled || !st->request);

        std::shared_ptr<CachedCompiledModel> newCompiled;
        std::unique_ptr<ov::InferRequest> newRequest;
        int effectiveW = cfg.inputW;
        int effectiveH = cfg.inputH;
        if (needReload) {
            std::string loadErr;
            newCompiled = CompilePool::instance().acquire(
                cfg.modelPath, cfg.runtime.runtimeJson, cfg.inputW, cfg.inputH, loadErr);
            if (!newCompiled) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (!newCompiled->inputFloat32 || !newCompiled->outputFloat32) {
                copyErr(err, errLen, "ov.yolo_detect only supports float32 model I/O");
                return -1;
            }
            if (newCompiled->inputW > 0) effectiveW = newCompiled->inputW;
            if (newCompiled->inputH > 0) effectiveH = newCompiled->inputH;
            if (effectiveW <= 0 || effectiveH <= 0) {
                copyErr(err, errLen, "invalid OpenVINO input dimensions");
                return -1;
            }
            try {
                newRequest = std::make_unique<ov::InferRequest>(
                    newCompiled->compiled->create_infer_request());
            } catch (const std::exception& ex) {
                copyErr(err, errLen,
                        std::string("OpenVINO create_infer_request failed: ") + ex.what());
                return -1;
            }
        }

        {
            std::lock_guard<std::mutex> lock(st->runMutex);
            st->modelPath = cfg.modelPath;
            st->runtimeConfig = cfg.runtime.runtimeJson;
            st->conf = cfg.conf;
            st->iou = cfg.iou;
            st->labels = std::move(cfg.labels);
            if (cfg.modelPath.empty()) {
                st->compiled.reset();
                st->request.reset();
                st->inputW = cfg.inputW;
                st->inputH = cfg.inputH;
                st->configSignature.clear();
            } else if (needReload) {
                st->compiled = std::move(newCompiled);
                st->request = std::move(newRequest);
                st->inputW = effectiveW;
                st->inputH = effectiveH;
                st->configSignature = signature;
            } else {
                st->configSignature = signature;
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("ov.yolo_detect configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "ov.yolo_detect configure failed: unknown error");
        return -1;
    }
}

int yoloProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<OvYoloState*>(p);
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

        std::string modelPath;
        json runtimeConfig;
        int inputW = 0;
        int inputH = 0;
        float conf = 0.0f;
        float iou = 0.0f;
        std::vector<std::string> labels;
        std::shared_ptr<CachedCompiledModel> compiledSnapshot;
        {
            std::lock_guard<std::mutex> lock(st->runMutex);
            if (!st->compiled || !st->request) {
                copyErr(err, errLen, "ov.yolo_detect model not loaded (set model_path or model_id)");
                return -1;
            }
            compiledSnapshot = st->compiled;
            modelPath = st->modelPath;
            runtimeConfig = st->runtimeConfig;
            inputW = st->inputW;
            inputH = st->inputH;
            conf = st->conf;
            iou = st->iou;
            labels = st->labels;
        }
        if (inputW <= 0 || inputH <= 0) {
            copyErr(err, errLen, "invalid OpenVINO input dimensions");
            return -1;
        }
        cv::Mat bgr = makeBgrMat(ctx->image);

        std::vector<float> inputData;
        float scale = 1.0f;
        int padX = 0;
        int padY = 0;
        prepareLetterboxNchw(bgr, inputW, inputH, inputData, scale, padX, padY);

        std::vector<int64_t> shapeOut;
        std::vector<float> outputCopy;
        {
            ov::Tensor inputTensor(
                ov::element::f32,
                ov::Shape{1, 3, static_cast<size_t>(inputH), static_cast<size_t>(inputW)});
            if (inputData.size() * sizeof(float) != inputTensor.get_byte_size()) {
                copyErr(err, errLen, "OpenVINO input tensor size mismatch");
                return -1;
            }
            std::copy(inputData.begin(), inputData.end(),
                      static_cast<float*>(inputTensor.data()));
            std::lock_guard<std::mutex> lock(st->runMutex);
            if (!st->request || st->compiled != compiledSnapshot) {
                copyErr(err, errLen, "ov.yolo_detect configuration changed during inference");
                return -1;
            }
            st->request->set_input_tensor(inputTensor);
            st->request->infer();
            const ov::Tensor output = st->request->get_output_tensor(0);
            if (output.get_element_type() != ov::element::f32) {
                copyErr(err, errLen, "OpenVINO output tensor is not float32");
                return -1;
            }
            const size_t total = output.get_size();
            if (total == 0 || !output.data()) {
                copyErr(err, errLen, "OpenVINO output tensor is empty");
                return -1;
            }
            for (size_t dim : output.get_shape()) {
                shapeOut.push_back(static_cast<int64_t>(dim));
            }
            const float* ptr = static_cast<const float*>(output.data());
            outputCopy.assign(ptr, ptr + total);
        }
        json ann = parseAnnotations(ctx->annotations_json);
        appendYoloDetections(ann, outputCopy.data(), shapeOut, labels, conf, iou,
                             bgr.cols, bgr.rows, scale, padX, padY,
                             "ov_" + std::to_string(ctx->frame_id));
        appendInferenceRun(ann, "ov.yolo_detect", "openvino", resolveDevice(runtimeConfig),
                           runtimeConfig.value("precision", "fp32"), "detection", "",
                           modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("OpenVINO run failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "OpenVINO run failed: unknown error");
        return -1;
    }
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

void* clsCreate()
{
    try {
        return std::make_unique<OvClsState>().release();
    } catch (...) {
        return nullptr;
    }
}

void clsDestroy(void* p)
{
    try {
        delete static_cast<OvClsState*>(p);
    } catch (...) {
    }
}

int clsConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<OvClsState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid ov.classifier config JSON");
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
                                          : makeLoadSignature(cfg.modelPath, cfg.runtime.runtimeJson,
                                                              cfg.inputW, cfg.inputH);
        const bool needReload =
            !cfg.modelPath.empty() &&
            (cfg.modelPath != st->modelPath || signature != st->configSignature ||
             !st->compiled || !st->request);

        std::shared_ptr<CachedCompiledModel> newCompiled;
        std::unique_ptr<ov::InferRequest> newRequest;
        int effectiveW = cfg.inputW;
        int effectiveH = cfg.inputH;
        if (needReload) {
            std::string loadErr;
            newCompiled = CompilePool::instance().acquire(
                cfg.modelPath, cfg.runtime.runtimeJson, cfg.inputW, cfg.inputH, loadErr);
            if (!newCompiled) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (!newCompiled->inputFloat32 || !newCompiled->outputFloat32) {
                copyErr(err, errLen, "ov.classifier only supports float32 model I/O");
                return -1;
            }
            if (newCompiled->inputW > 0) effectiveW = newCompiled->inputW;
            if (newCompiled->inputH > 0) effectiveH = newCompiled->inputH;
            if (effectiveW <= 0 || effectiveH <= 0) {
                copyErr(err, errLen, "invalid OpenVINO input dimensions");
                return -1;
            }
            try {
                newRequest = std::make_unique<ov::InferRequest>(
                    newCompiled->compiled->create_infer_request());
            } catch (const std::exception& ex) {
                copyErr(err, errLen,
                        std::string("OpenVINO create_infer_request failed: ") + ex.what());
                return -1;
            }
        }

        {
            std::lock_guard<std::mutex> lock(st->runMutex);
            st->modelPath = cfg.modelPath;
            st->runtimeConfig = cfg.runtime.runtimeJson;
            st->labels = std::move(cfg.labels);
            if (cfg.modelPath.empty()) {
                st->compiled.reset();
                st->request.reset();
                st->inputW = cfg.inputW;
                st->inputH = cfg.inputH;
                st->configSignature.clear();
            } else if (needReload) {
                st->compiled = std::move(newCompiled);
                st->request = std::move(newRequest);
                st->inputW = effectiveW;
                st->inputH = effectiveH;
                st->configSignature = signature;
            } else {
                st->configSignature = signature;
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("ov.classifier configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "ov.classifier configure failed: unknown error");
        return -1;
    }
}

int clsProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<OvClsState*>(p);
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
        std::string modelPath;
        json runtimeConfig;
        int inputW = 0;
        int inputH = 0;
        std::vector<std::string> labels;
        std::shared_ptr<CachedCompiledModel> compiledSnapshot;
        {
            std::lock_guard<std::mutex> lock(st->runMutex);
            if (!st->compiled || !st->request) {
                copyErr(err, errLen, "ov.classifier model not loaded (set model_path or model_id)");
                return -1;
            }
            compiledSnapshot = st->compiled;
            modelPath = st->modelPath;
            runtimeConfig = st->runtimeConfig;
            inputW = st->inputW;
            inputH = st->inputH;
            labels = st->labels;
        }
        if (inputW <= 0 || inputH <= 0) {
            copyErr(err, errLen, "invalid OpenVINO input dimensions");
            return -1;
        }
        cv::Mat bgr = makeBgrMat(ctx->image);

        std::vector<float> inputData;
        float scale = 1.0f;
        int px = 0;
        int py = 0;
        prepareLetterboxNchw(bgr, inputW, inputH, inputData, scale, px, py);

        std::vector<float> outputCopy;
        {
            ov::Tensor inputTensor(
                ov::element::f32,
                ov::Shape{1, 3, static_cast<size_t>(inputH), static_cast<size_t>(inputW)});
            if (inputData.size() * sizeof(float) != inputTensor.get_byte_size()) {
                copyErr(err, errLen, "OpenVINO input tensor size mismatch");
                return -1;
            }
            std::copy(inputData.begin(), inputData.end(),
                      static_cast<float*>(inputTensor.data()));
            std::lock_guard<std::mutex> lock(st->runMutex);
            if (!st->request || st->compiled != compiledSnapshot) {
                copyErr(err, errLen, "ov.classifier configuration changed during inference");
                return -1;
            }
            st->request->set_input_tensor(inputTensor);
            st->request->infer();
            const ov::Tensor output = st->request->get_output_tensor(0);
            if (output.get_element_type() != ov::element::f32) {
                copyErr(err, errLen, "OpenVINO output tensor is not float32");
                return -1;
            }
            const size_t total = output.get_size();
            if (total == 0 || !output.data()) {
                copyErr(err, errLen, "OpenVINO output tensor is empty");
                return -1;
            }
            const float* ptr = static_cast<const float*>(output.data());
            outputCopy.assign(ptr, ptr + total);
        }
        json ann = parseAnnotations(ctx->annotations_json);
        appendTop1Classification(ann, outputCopy.data(), outputCopy.size(), labels);
        appendInferenceRun(ann, "ov.classifier", "openvino", resolveDevice(runtimeConfig),
                           runtimeConfig.value("precision", "fp32"), "classification", "",
                           modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("OpenVINO run failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "OpenVINO run failed: unknown error");
        return -1;
    }
}

FRAMEDAG_TYPED_WRAPPER(yolo, yoloCreate, yoloConfigure, yoloProcess, yoloDestroy)
FRAMEDAG_TYPED_WRAPPER(cls, clsCreate, clsConfigure, clsProcess, clsDestroy)

static constexpr const char* kOvDevices = R"({"enum":["cpu","gpu","npu","auto"]})";
static constexpr const char* kOvPrecisions = R"({"enum":["fp32","fp16"]})";
static const FrameDAGNodePort kOvYoloIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("model_id", "String", "Model ID", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "ONNX Model Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("device", "Enum", "OpenVINO Device", "\"cpu\"", kOvDevices, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("precision", "Enum", "Inference Precision", "\"fp32\"", kOvPrecisions, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("backend_options", "Json", "OpenVINO Properties", "{}", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("cache_dir", "String", "Model Cache Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("input_width", "Int", "Input Width", "640", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("input_height", "Int", "Input Height", "640", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("labels", "Json", "Class Labels", R"(["object","defect","person"])", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("conf", "Float", "Confidence Threshold", "0.35", R"({"minimum":0.01,"maximum":0.99})", R"({"widget":"slider","step":0.01})"),
    FRAMEDAG_PORT_PARAM("iou", "Float", "NMS IoU Threshold", "0.5", R"({"minimum":0.05,"maximum":0.95})", R"({"widget":"slider","step":0.01})"),
};
static const FrameDAGNodePort kOvClsIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("model_id", "String", "Model ID", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "ONNX Model Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("device", "Enum", "OpenVINO Device", "\"cpu\"", kOvDevices, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("precision", "Enum", "Inference Precision", "\"fp32\"", kOvPrecisions, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("backend_options", "Json", "OpenVINO Properties", "{}", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("cache_dir", "String", "Model Cache Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("input_width", "Int", "Input Width", "224", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("input_height", "Int", "Input Height", "224", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("labels", "Json", "Class Labels", R"(["ok","ng"])", "{}", R"({"widget":"textarea"})"),
};
static const FrameDAGNodePort kFrameOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOperators[] = {
    {
        "ov.yolo_detect", "OpenVINO Object Detection (YOLO)", "ai_infer", "cpp",
        "Intel OpenVINO general object detection (CPU/iGPU/NPU, direct ONNX loading + Letterbox + NMS)", "none",
        kOvYoloIn, std::size(kOvYoloIn), kFrameOut, std::size(kFrameOut),
        yoloTypedCreate, yoloTypedConfigure, yoloTypedConfigure, yoloTypedProcess,
        yoloTypedDestroy, yoloTypedRelease,
    },
    {
        "ov.classifier", "OpenVINO Image Classification", "ai_infer", "cpp",
        "Intel OpenVINO image classification with OK/NG quality judgement", "none",
        kOvClsIn, std::size(kOvClsIn), kFrameOut, std::size(kFrameOut),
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
