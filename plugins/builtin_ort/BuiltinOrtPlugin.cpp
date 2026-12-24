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
#include <onnxruntime_cxx_api.h>
#include <opencv2/imgproc.hpp>

#include "InferenceCommon.h"
#include "OrtBackend.h"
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
using framedag_infer::parseBackendOptions;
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

struct ParsedConfig {
    std::string modelPath;
    std::string modelId;
    json runtimeConfig = json::object();
    int inputW = 0;
    int inputH = 0;
    float conf = 0.35f;
    float iou = 0.5f;
    std::vector<std::string> labels;
};

bool parseRuntimeConfig(const json& j, json& runtimeOut, std::string& err)
{
    std::string backend;
    std::string runtime;
    std::string device;
    std::string precision;
    std::string cacheDir;
    if (!readStringField(j, "backend", backend) ||
        !readStringField(j, "runtime", runtime) ||
        !readStringField(j, "device", device) ||
        !readStringField(j, "precision", precision) ||
        !readStringField(j, "cache_dir", cacheDir)) {
        err = "runtime config string fields must be strings";
        return false;
    }
    if (j.contains("precision")) {
        precision = toLower(precision);
        if (precision != "fp32" && precision != "fp16" && precision != "int8" &&
            precision != "auto") {
            err = "precision must be one of fp32, fp16, int8, auto";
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

    std::string requested;
    if (!backend.empty()) {
        requested = backend;
    } else {
        const std::string rt = runtime.empty() ? std::string("onnxruntime") : runtime;
        requested = (rt == "onnxruntime") ? (device.empty() ? std::string("cpu") : device) : rt;
    }
    std::string canonical;
    std::string provider;
    std::string normErr;
    if (!framedag_ort::normalizeBackend(requested, canonical, provider, normErr)) {
        err = normErr;
        return false;
    }

    json runtimeJson = json::object();
    if (j.contains("backend")) runtimeJson["backend"] = backend;
    if (j.contains("runtime")) runtimeJson["runtime"] = runtime;
    if (j.contains("device")) runtimeJson["device"] = device;
    runtimeJson["precision"] = precision;
    runtimeJson["cache_dir"] = cacheDir;
    runtimeJson["backend_options"] = std::move(options);
    runtimeOut = std::move(runtimeJson);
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
    if (!parseRuntimeConfig(j, out.runtimeConfig, err)) return false;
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

class ModelSessionPool {
public:
    static ModelSessionPool& instance()
    {
        static ModelSessionPool pool;
        return pool;
    }

    std::shared_ptr<CachedSession> acquire(const std::string& modelPath,
                                           const json& nodeConfig,
                                           int requestedW,
                                           int requestedH,
                                           std::string& errorOut,
                                           std::string& warningOut)
    {
        warningOut.clear();
        const json options = nodeConfig.contains("backend_options")
                                 ? parseBackendOptions(nodeConfig["backend_options"])
                                 : json::object();
        const std::string cacheDir =
            nodeConfig.contains("cache_dir") && nodeConfig["cache_dir"].is_string()
                ? nodeConfig["cache_dir"].get<std::string>()
                : std::string();
        const std::string precision =
            toLower(nodeConfig.contains("precision") && nodeConfig["precision"].is_string()
                        ? nodeConfig["precision"].get<std::string>()
                        : std::string("fp32"));
        const std::string key = modelPath + "|" +
                                framedag_ort::canonicalBackendFromConfig(nodeConfig) + "|" +
                                precision + "|" + options.dump() + "|" + cacheDir + "|" +
                                std::to_string(requestedW) + "x" + std::to_string(requestedH);

        std::shared_ptr<InFlight> flight;
        bool leader = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_sessions.find(key);
            if (it != m_sessions.end()) {
                it->second.lastUsed = ++m_clock;
                warningOut = it->second.session->warning;
                return it->second.session;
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
            warningOut = flight->warning;
            if (flight->result) return flight->result;
            errorOut = flight->error;
            return nullptr;
        }

        std::shared_ptr<CachedSession> result;
        std::string error;
        std::string warning;
        try {
            result = loadSession(modelPath, nodeConfig, error, warning);
        } catch (const std::exception& ex) {
            error = std::string("ONNX Runtime load failed: ") + ex.what();
            result.reset();
        } catch (...) {
            error = "ONNX Runtime load failed: unknown error";
            result.reset();
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_inflight.erase(key);
            if (result) {
                m_sessions[key] = Entry{result, ++m_clock};
                while (m_sessions.size() > kMaxCachedSessions) {
                    auto oldest = m_sessions.begin();
                    for (auto it = m_sessions.begin(); it != m_sessions.end(); ++it) {
                        if (it->second.lastUsed < oldest->second.lastUsed) oldest = it;
                    }
                    m_sessions.erase(oldest);
                }
            }
        }
        {
            std::lock_guard<std::mutex> fl(flight->mutex);
            flight->result = result;
            flight->error = error;
            flight->warning = warning;
            flight->done = true;
        }
        flight->cv.notify_all();

        warningOut = warning;
        if (!result) {
            errorOut = error;
            return nullptr;
        }
        return result;
    }

private:
    struct Entry {
        std::shared_ptr<CachedSession> session;
        uint64_t lastUsed = 0;
    };

    struct InFlight {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        std::shared_ptr<CachedSession> result;
        std::string error;
        std::string warning;
    };

    static constexpr size_t kMaxCachedSessions = 8;

    ModelSessionPool()
        : m_env(ORT_LOGGING_LEVEL_WARNING, "FrameDAGORT")
    {
    }

    std::shared_ptr<CachedSession> loadSession(const std::string& modelPath,
                                               const json& nodeConfig,
                                               std::string& errorOut,
                                               std::string& warningOut)
    {
        warningOut.clear();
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
                    cpuOpts.SetGraphOptimizationLevel(
                        GraphOptimizationLevel::ORT_ENABLE_ALL);
                    cs->session =
                        std::make_unique<Ort::Session>(m_env, modelPath.c_str(), cpuOpts);
                    cs->resolvedBackend = "cpu";
                    cs->warning = warningOut;
                } else {
                    throw;
                }
            }

            if (!cs->session || cs->session->GetInputCount() == 0 ||
                cs->session->GetOutputCount() == 0) {
                errorOut = "ONNX Runtime model must have at least one input and output";
                return nullptr;
            }
            Ort::AllocatorWithDefaultOptions alloc;
            auto inName = cs->session->GetInputNameAllocated(0, alloc);
            cs->inputName = inName.get() ? inName.get() : "";
            auto outName = cs->session->GetOutputNameAllocated(0, alloc);
            cs->outputName = outName.get() ? outName.get() : "";
            if (cs->inputName.empty() || cs->outputName.empty()) {
                errorOut = "ONNX Runtime model has empty input/output names";
                return nullptr;
            }

            const auto inTypeInfo = cs->session->GetInputTypeInfo(0);
            const auto inTensor = inTypeInfo.GetTensorTypeAndShapeInfo();
            if (inTensor.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                errorOut = "ONNX Runtime model input must be float32";
                return nullptr;
            }
            cs->inputShape = inTensor.GetShape();
            if (cs->inputShape.size() != 4) {
                errorOut = "ONNX Runtime model input must have rank 4 (NCHW)";
                return nullptr;
            }
            if (cs->inputShape[0] > 0 && cs->inputShape[0] != 1) {
                errorOut = "ONNX Runtime model input batch dimension must be 1";
                return nullptr;
            }
            if (cs->inputShape[1] > 0 && cs->inputShape[1] != 3) {
                errorOut = "ONNX Runtime model input channel dimension must be 3";
                return nullptr;
            }
            if (cs->inputShape[2] == 0 || cs->inputShape[3] == 0 ||
                cs->inputShape[2] < -1 || cs->inputShape[3] < -1) {
                errorOut = "ONNX Runtime model has invalid input spatial dimensions";
                return nullptr;
            }

            const auto outTypeInfo = cs->session->GetOutputTypeInfo(0);
            const auto outTensor = outTypeInfo.GetTensorTypeAndShapeInfo();
            if (outTensor.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                errorOut = "ONNX Runtime model output must be float32";
                return nullptr;
            }
            cs->outputShape = outTensor.GetShape();
            if (cs->outputShape.empty()) {
                errorOut = "ONNX Runtime model output shape is empty";
                return nullptr;
            }
            for (int64_t d : cs->outputShape) {
                if (d == 0 || d < -1) {
                    errorOut = "ONNX Runtime model has invalid output shape";
                    return nullptr;
                }
            }
            cs->warning = warningOut;
            return cs;
        } catch (const std::exception& ex) {
            errorOut = std::string("ONNX Runtime load failed: ") + ex.what();
            return nullptr;
        }
    }

    Ort::Env m_env;
    std::mutex m_mutex;
    uint64_t m_clock = 0;
    std::unordered_map<std::string, Entry> m_sessions;
    std::unordered_map<std::string, std::shared_ptr<InFlight>> m_inflight;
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
    std::mutex stateMutex;
};

void* yoloCreate()
{
    try {
        return std::make_unique<YoloState>().release();
    } catch (...) {
        return nullptr;
    }
}

void yoloDestroy(void* p)
{
    try {
        delete static_cast<YoloState*>(p);
    } catch (...) {
    }
}

int yoloConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<YoloState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid ort.yolo_detect config JSON");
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

        std::shared_ptr<CachedSession> newSession;
        int effectiveW = cfg.inputW;
        int effectiveH = cfg.inputH;
        if (needReload) {
            std::string loadErr;
            std::string warning;
            newSession = ModelSessionPool::instance().acquire(
                cfg.modelPath, cfg.runtimeConfig, cfg.inputW, cfg.inputH, loadErr, warning);
            if (!newSession) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (newSession->inputShape.size() == 4) {
                if (newSession->inputShape[2] > 0) {
                    effectiveH = static_cast<int>(newSession->inputShape[2]);
                }
                if (newSession->inputShape[3] > 0) {
                    effectiveW = static_cast<int>(newSession->inputShape[3]);
                }
            }
            if (effectiveW <= 0 || effectiveH <= 0) {
                copyErr(err, errLen, "invalid ONNX Runtime input dimensions");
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
        copyErr(err, errLen, std::string("ort.yolo_detect configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "ort.yolo_detect configure failed: unknown error");
        return -1;
    }
}

int yoloProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<YoloState*>(p);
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

        std::shared_ptr<CachedSession> session;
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
        if (!session) {
            copyErr(err, errLen, "ort.yolo_detect model not loaded (set model_path or model_id)");
            return -1;
        }
        if (inputW <= 0 || inputH <= 0) {
            copyErr(err, errLen, "invalid ONNX Runtime input dimensions");
            return -1;
        }
        cv::Mat bgr = makeBgrMat(ctx->image);

        std::vector<float> inputData;
        float scale = 1.0f;
        int padX = 0;
        int padY = 0;
        prepareLetterboxNchw(bgr, inputW, inputH, inputData, scale, padX, padY);
        if (inputData.size() != static_cast<size_t>(3) * static_cast<size_t>(inputH) *
                                   static_cast<size_t>(inputW)) {
            copyErr(err, errLen, "input tensor size mismatch");
            return -1;
        }

        std::array<int64_t, 4> inShape = {1, 3, inputH, inputW};
        Ort::MemoryInfo memInfo =
            Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
            memInfo, inputData.data(), inputData.size(), inShape.data(), inShape.size());

        const char* inNames[] = {session->inputName.c_str()};
        const char* outNames[] = {session->outputName.c_str()};

        std::vector<Ort::Value> outputs;
        try {
            std::lock_guard<std::mutex> lock(session->runMutex);
            outputs = session->session->Run(
                Ort::RunOptions{nullptr}, inNames, &inputTensor, 1, outNames, 1);
        } catch (const std::exception& ex) {
            copyErr(err, errLen, std::string("ORT Run failed: ") + ex.what());
            return -1;
        }
        if (outputs.empty() || !outputs[0].IsTensor()) {
            copyErr(err, errLen, "ORT yolo_detect returned no tensor output");
            return -1;
        }
        auto& outTensor = outputs[0];
        const auto info = outTensor.GetTensorTypeAndShapeInfo();
        if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
            copyErr(err, errLen, "ORT yolo_detect output tensor is not float32");
            return -1;
        }
        const auto shape = info.GetShape();
        for (int64_t d : shape) {
            if (d <= 0) {
                copyErr(err, errLen, "ORT yolo_detect output shape is invalid");
                return -1;
            }
        }
        const size_t total = info.GetElementCount();
        if (total == 0 || shape.empty()) {
            copyErr(err, errLen, "ORT yolo_detect output tensor is empty");
            return -1;
        }
        const float* outPtr = outTensor.GetTensorData<float>();
        if (!outPtr) {
            copyErr(err, errLen, "ORT yolo_detect output data is null");
            return -1;
        }

        json ann = parseAnnotations(ctx->annotations_json);
        appendYoloDetections(ann, outPtr, shape, labels, conf, iou,
                             bgr.cols, bgr.rows, scale, padX, padY,
                             "ort_" + std::to_string(ctx->frame_id));
        const std::string precision =
            runtimeConfig.contains("precision") && runtimeConfig["precision"].is_string()
                ? runtimeConfig["precision"].get<std::string>()
                : std::string("fp32");
        appendInferenceRun(ann, "ort.yolo_detect", "onnxruntime", session->resolvedBackend,
                           precision, "detection", modelId, modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("ort.yolo_detect failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "ort.yolo_detect failed: unknown error");
        return -1;
    }
}

// ---------- 2. ort.classifier ----------
struct ClsState {
    std::string modelPath;
    std::string modelId;
    json runtimeConfig = json::object();
    int inputW = 224;
    int inputH = 224;
    std::vector<std::string> labels = {"ok", "ng"};
    std::string configSignature;
    std::shared_ptr<CachedSession> session;
    std::mutex stateMutex;
};

void* clsCreate()
{
    try {
        return std::make_unique<ClsState>().release();
    } catch (...) {
        return nullptr;
    }
}

void clsDestroy(void* p)
{
    try {
        delete static_cast<ClsState*>(p);
    } catch (...) {
    }
}

int clsConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ClsState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid ort.classifier config JSON");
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

        std::shared_ptr<CachedSession> newSession;
        int effectiveW = cfg.inputW;
        int effectiveH = cfg.inputH;
        if (needReload) {
            std::string loadErr;
            std::string warning;
            newSession = ModelSessionPool::instance().acquire(
                cfg.modelPath, cfg.runtimeConfig, cfg.inputW, cfg.inputH, loadErr, warning);
            if (!newSession) {
                copyErr(err, errLen, loadErr);
                return -1;
            }
            if (newSession->inputShape.size() == 4) {
                if (newSession->inputShape[2] > 0) {
                    effectiveH = static_cast<int>(newSession->inputShape[2]);
                }
                if (newSession->inputShape[3] > 0) {
                    effectiveW = static_cast<int>(newSession->inputShape[3]);
                }
            }
            if (effectiveW <= 0 || effectiveH <= 0) {
                copyErr(err, errLen, "invalid ONNX Runtime input dimensions");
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
        copyErr(err, errLen, std::string("ort.classifier configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "ort.classifier configure failed: unknown error");
        return -1;
    }
}

int clsProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<ClsState*>(p);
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

        std::shared_ptr<CachedSession> session;
        std::string modelPath;
        json runtimeConfig;
        int inputW = 0;
        int inputH = 0;
        std::vector<std::string> labels;
        {
            std::lock_guard<std::mutex> lock(st->stateMutex);
            session = st->session;
            modelPath = st->modelPath;
            runtimeConfig = st->runtimeConfig;
            inputW = st->inputW;
            inputH = st->inputH;
            labels = st->labels;
        }
        if (!session) {
            copyErr(err, errLen, "ort.classifier model not loaded (set model_path or model_id)");
            return -1;
        }
        if (inputW <= 0 || inputH <= 0) {
            copyErr(err, errLen, "invalid ONNX Runtime input dimensions");
            return -1;
        }
        cv::Mat bgr = makeBgrMat(ctx->image);

        std::vector<float> inputData;
        float scale = 1.0f;
        int px = 0;
        int py = 0;
        prepareLetterboxNchw(bgr, inputW, inputH, inputData, scale, px, py);
        if (inputData.size() != static_cast<size_t>(3) * static_cast<size_t>(inputH) *
                                   static_cast<size_t>(inputW)) {
            copyErr(err, errLen, "input tensor size mismatch");
            return -1;
        }

        std::array<int64_t, 4> inShape = {1, 3, inputH, inputW};
        Ort::MemoryInfo memInfo =
            Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
            memInfo, inputData.data(), inputData.size(), inShape.data(), inShape.size());
        const char* inNames[] = {session->inputName.c_str()};
        const char* outNames[] = {session->outputName.c_str()};

        std::vector<Ort::Value> outputs;
        try {
            std::lock_guard<std::mutex> lock(session->runMutex);
            outputs = session->session->Run(
                Ort::RunOptions{nullptr}, inNames, &inputTensor, 1, outNames, 1);
        } catch (const std::exception& ex) {
            copyErr(err, errLen, ex.what());
            return -1;
        }
        if (outputs.empty() || !outputs[0].IsTensor()) {
            copyErr(err, errLen, "ORT classifier returned no tensor output");
            return -1;
        }
        const auto info = outputs[0].GetTensorTypeAndShapeInfo();
        if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
            copyErr(err, errLen, "ORT classifier output tensor is not float32");
            return -1;
        }
        const size_t total = info.GetElementCount();
        if (total == 0) {
            copyErr(err, errLen, "ORT classifier output tensor is empty");
            return -1;
        }
        const auto shape = info.GetShape();
        if (shape.empty()) {
            copyErr(err, errLen, "ORT classifier output shape is invalid");
            return -1;
        }
        for (int64_t d : shape) {
            if (d <= 0) {
                copyErr(err, errLen, "ORT classifier output shape is invalid");
                return -1;
            }
        }
        const float* data = outputs[0].GetTensorData<float>();
        if (!data) {
            copyErr(err, errLen, "ORT classifier output data is null");
            return -1;
        }

        json ann = parseAnnotations(ctx->annotations_json);
        appendTop1Classification(ann, data, total, labels);
        const std::string precision =
            runtimeConfig.contains("precision") && runtimeConfig["precision"].is_string()
                ? runtimeConfig["precision"].get<std::string>()
                : std::string("fp32");
        appendInferenceRun(ann, "ort.classifier", "onnxruntime", session->resolvedBackend,
                           precision, "classification",
                           modelPath.empty() ? std::string() : modelPath, modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("ort.classifier failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "ort.classifier failed: unknown error");
        return -1;
    }
}

FRAMEDAG_TYPED_WRAPPER(yolo, yoloCreate, yoloConfigure, yoloProcess, yoloDestroy)
FRAMEDAG_TYPED_WRAPPER(cls, clsCreate, clsConfigure, clsProcess, clsDestroy)

static constexpr const char* kOrtYoloBackends =
    R"({"enum":["cpu","cuda","tensorrt","openvino","directml","rocm","onnxruntime_cpu","onnxruntime_cuda","onnxruntime_tensorrt","onnxruntime_openvino"]})";
static constexpr const char* kOrtPrecisions = R"({"enum":["fp32","fp16","int8","auto"]})";
static const FrameDAGNodePort kOrtYoloIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("model_id", "String", "Model ID", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "ONNX Model Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("backend", "Enum", "Inference Backend", "\"cpu\"", kOrtYoloBackends, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("precision", "Enum", "Inference Precision", "\"fp32\"", kOrtPrecisions, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("backend_options", "Json", "Backend Options", "{}", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("cache_dir", "String", "Engine Cache Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("input_width", "Int", "Input Width", "640", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("input_height", "Int", "Input Height", "640", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("labels", "Json", "Class Labels", R"(["object","defect","person"])", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("conf", "Float", "Confidence Threshold", "0.35", R"({"minimum":0.01,"maximum":0.99})", R"({"widget":"slider","step":0.01})"),
    FRAMEDAG_PORT_PARAM("iou", "Float", "NMS IoU Threshold", "0.5", R"({"minimum":0.05,"maximum":0.95})", R"({"widget":"slider","step":0.01})"),
};
static const FrameDAGNodePort kOrtClsIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("model_id", "String", "Model ID", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "ONNX Model Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("backend", "Enum", "Inference Backend", "\"cpu\"", kOrtYoloBackends, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("precision", "Enum", "Inference Precision", "\"fp32\"", kOrtPrecisions, R"({"widget":"select"})"),
    FRAMEDAG_PORT_PARAM("backend_options", "Json", "Backend Options", "{}", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("cache_dir", "String", "Engine Cache Directory", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("input_width", "Int", "Input Width", "224", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("input_height", "Int", "Input Height", "224", R"({"minimum":1,"maximum":16384})", "{}"),
    FRAMEDAG_PORT_PARAM("labels", "Json", "Class Labels", R"(["ok","ng"])", "{}", R"({"widget":"textarea"})"),
};
static const FrameDAGNodePort kFrameOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOperators[] = {
    {
        "ort.yolo_detect", "ONNX Object Detection (YOLO)", "ai_infer", "cpp",
        "ONNX Runtime general object detection (supports YOLOv8/11 [1,4+C,N] and [1,N,6] + Letterbox + NMS)", "none",
        kOrtYoloIn, std::size(kOrtYoloIn), kFrameOut, std::size(kFrameOut),
        yoloTypedCreate, yoloTypedConfigure, yoloTypedConfigure, yoloTypedProcess,
        yoloTypedDestroy, yoloTypedRelease,
    },
    {
        "ort.classifier", "ONNX Image Classification", "ai_infer", "cpp",
        "ONNX Runtime image classification with OK/NG quality judgement", "none",
        kOrtClsIn, std::size(kOrtClsIn), kFrameOut, std::size(kFrameOut),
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
