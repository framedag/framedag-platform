// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "OrtBackend.h"

#include <algorithm>
#include <cctype>
#include <unordered_map>

#include "InferenceCommon.h"

namespace framedag_ort {

namespace {

std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool isProviderAvailable(const std::vector<std::string>& providers, const std::string& name)
{
    return std::find(providers.begin(), providers.end(), name) != providers.end();
}

std::string precisionSuffix(std::string& backend)
{
    for (const auto& p : {std::string("fp32"), std::string("fp16"), std::string("int8")}) {
        const std::string suffix = "_" + p;
        if (backend.size() > suffix.size() &&
            backend.compare(backend.size() - suffix.size(), suffix.size(), suffix) == 0) {
            backend.erase(backend.size() - suffix.size());
            return p;
        }
    }
    return {};
}

} // namespace

bool normalizeBackend(const std::string& backend,
                      std::string& canonicalOut,
                      std::string& providerNameOut,
                      std::string& errorOut)
{
    std::string b = toLower(backend);
    const auto ltrim = b.find_first_not_of(" \t\r\n");
    if (ltrim == std::string::npos) {
        canonicalOut = "cpu";
        providerNameOut.clear();
        return true;
    }
    const auto rtrim = b.find_last_not_of(" \t\r\n");
    b = b.substr(ltrim, rtrim - ltrim + 1);
    precisionSuffix(b);
    if (b.empty() || b == "cpu" || b == "ort_cpu" || b == "onnxruntime" ||
        b == "onnxruntime_cpu" || b == "onnx_cpu") {
        canonicalOut = "cpu";
        providerNameOut.clear();
        return true;
    }
    if (b == "cuda" || b == "ort_cuda" || b == "onnxruntime_cuda" || b == "onnx_cuda") {
        canonicalOut = "cuda";
        providerNameOut = "CUDAExecutionProvider";
        return true;
    }
    if (b == "tensorrt" || b == "trt" || b == "ort_tensorrt" ||
        b == "onnxruntime_tensorrt" || b == "onnx_tensorrt") {
        canonicalOut = "tensorrt";
        providerNameOut = "TensorrtExecutionProvider";
        return true;
    }
    if (b == "openvino" || b == "ov" || b == "ort_openvino" ||
        b == "onnxruntime_openvino" || b == "onnx_openvino") {
        canonicalOut = "openvino";
        providerNameOut = "OpenVINOExecutionProvider";
        return true;
    }
    if (b == "directml" || b == "dml" || b == "onnxruntime_directml" ||
        b == "onnx_directml") {
        canonicalOut = "directml";
        providerNameOut = "DmlExecutionProvider";
        return true;
    }
    if (b == "rocm" || b == "ort_rocm" || b == "onnxruntime_rocm") {
        canonicalOut = "rocm";
        providerNameOut = "ROCMExecutionProvider";
        return true;
    }
    if (b == "coreml" || b == "ort_coreml" || b == "onnxruntime_coreml") {
        canonicalOut = "coreml";
        providerNameOut = "CoreMLExecutionProvider";
        return true;
    }
    errorOut = "Unsupported inference backend: " + backend +
               " (supported: cpu, cuda, tensorrt, openvino, directml, rocm, coreml)";
    return false;
}

std::string canonicalBackendFromConfig(const nlohmann::json& nodeConfig)
{
    std::string backend;
    if (nodeConfig.is_object()) {
        backend = nodeConfig.value("backend", "");
        if (backend.empty()) {
            const std::string runtime = nodeConfig.value("runtime", "onnxruntime");
            const std::string device = nodeConfig.value("device", "cpu");
            if (runtime.empty() || runtime == "onnxruntime") backend = device;
            else backend = runtime;
        }
    }
    std::string tmp = toLower(backend);
    precisionSuffix(tmp);
    std::string canonical;
    std::string provider;
    std::string err;
    if (!normalizeBackend(tmp, canonical, provider, err)) return toLower(backend);
    return canonical;
}

std::vector<std::string> availableProviders()
{
    return Ort::GetAvailableProviders();
}

bool configureSessionOptions(Ort::SessionOptions& opts,
                             const nlohmann::json& nodeConfig,
                             std::string& resolvedBackendOut,
                             std::string& warningOut,
                             std::string& errorOut)
{
    warningOut.clear();
    errorOut.clear();
    resolvedBackendOut = "cpu";

    std::string requested;
    std::string precision;
    nlohmann::json backendOptions = nlohmann::json::object();
    if (nodeConfig.is_object()) {
        requested = nodeConfig.value("backend", "");
        if (requested.empty()) {
            const std::string runtime = nodeConfig.value("runtime", "onnxruntime");
            const std::string device = nodeConfig.value("device", "cpu");
            if (runtime.empty() || runtime == "onnxruntime") requested = device;
            else requested = runtime;
        }
        precision = nodeConfig.value("precision", "");
        if (nodeConfig.contains("backend_options")) {
            backendOptions = framedag_infer::parseBackendOptions(nodeConfig["backend_options"]);
        }
        if (nodeConfig.contains("backendOptions")) {
            backendOptions = framedag_infer::parseBackendOptions(nodeConfig["backendOptions"]);
        }
    }

    std::string normalized = toLower(requested);
    const std::string suffixPrecision = precisionSuffix(normalized);
    if (precision.empty()) precision = suffixPrecision;
    if (precision.empty()) precision = "fp32";

    std::string canonical;
    std::string providerName;
    std::string normErr;
    if (!normalizeBackend(normalized, canonical, providerName, normErr)) {
        errorOut = normErr;
        return false;
    }

    auto options = framedag_infer::backendOptionsToStrings(backendOptions);
    if (canonical == "tensorrt") {
        if (precision == "fp16" && !options.count("trt_fp16_enable")) {
            options["trt_fp16_enable"] = "1";
        } else if (precision == "int8" && !options.count("trt_int8_enable")) {
            options["trt_int8_enable"] = "1";
        }
        if (nodeConfig.is_object() && nodeConfig.contains("cache_dir") &&
            nodeConfig["cache_dir"].is_string() && !nodeConfig["cache_dir"].get<std::string>().empty()) {
            if (!options.count("trt_engine_cache_enable")) options["trt_engine_cache_enable"] = "1";
            if (!options.count("trt_engine_cache_path")) {
                options["trt_engine_cache_path"] = nodeConfig["cache_dir"].get<std::string>();
            }
        }
    } else if (canonical == "openvino") {
        if (!options.count("INFERENCE_PRECISION_HINT")) {
            if (precision == "fp16") options["INFERENCE_PRECISION_HINT"] = "f16";
            else if (precision == "fp32") options["INFERENCE_PRECISION_HINT"] = "f32";
        }
    }

    if (providerName.empty()) {
        resolvedBackendOut = "cpu";
        return true;
    }

    const auto providers = availableProviders();
    if (!isProviderAvailable(providers, providerName)) {
        warningOut = "ONNX Runtime execution provider " + providerName +
                     " is not available in this build; falling back to CPU";
        resolvedBackendOut = "cpu";
        return true;
    }

    try {
        if (canonical == "cuda") {
            Ort::CUDAProviderOptions providerOptions;
            providerOptions.Update(options);
            opts.AppendExecutionProvider_CUDA_V2(*providerOptions);
        } else if (canonical == "tensorrt") {
            Ort::TensorRTProviderOptions providerOptions;
            providerOptions.Update(options);
            opts.AppendExecutionProvider_TensorRT_V2(*providerOptions);
        } else if (canonical == "openvino") {
            opts.AppendExecutionProvider_OpenVINO_V2(options);
        } else if (canonical == "rocm") {
            OrtROCMProviderOptions rocmOptions{};
            auto it = options.find("device_id");
            if (it != options.end()) {
                try {
                    rocmOptions.device_id = std::stoi(it->second);
                } catch (...) {
                }
            }
            opts.AppendExecutionProvider_ROCM(rocmOptions);
        } else {
            opts.AppendExecutionProvider(providerName, options);
        }
        resolvedBackendOut = canonical;
        return true;
    } catch (const std::exception& ex) {
        warningOut = "Failed to initialize ONNX Runtime execution provider " + providerName +
                     " (" + ex.what() + "); falling back to CPU";
        resolvedBackendOut = "cpu";
        return true;
    }
}

} // namespace framedag_ort
