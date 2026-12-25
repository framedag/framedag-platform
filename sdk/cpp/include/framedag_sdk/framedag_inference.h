// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include <framedag_sdk/framedag_operator.h>

namespace framedag_sdk::inference {

void copyErr(char* errBuf, size_t len, std::string_view msg);
char* dupCString(std::string_view s);
void releaseOutput(FrameDAGFrameContext* ctx);
[[nodiscard]] bool validateImageView(const FrameDAGImageView& image,
                                     std::string* errorOut = nullptr);

nlohmann::json parseAnnotations(const char* jsonStr);
nlohmann::json parseBackendOptions(const nlohmann::json& value);
std::unordered_map<std::string, std::string> backendOptionsToStrings(
    const nlohmann::json& options);
std::vector<std::string> parseLabels(const nlohmann::json& config,
                                     const std::vector<std::string>& defaults);

void prepareLetterboxNchw(const cv::Mat& srcBgr,
                          int targetW,
                          int targetH,
                          std::vector<float>& nchwOut,
                          float& scaleOut,
                          int& padXOut,
                          int& padYOut);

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
                          const std::string& idPrefix);

void appendTop1Classification(nlohmann::json& ann,
                              const float* data,
                              size_t total,
                              const std::vector<std::string>& labels);
void appendTop1Classification(nlohmann::json& ann,
                              std::span<const float> data,
                              const std::vector<std::string>& labels);

// Records structured inference provenance (runtime/backend/precision/operator/
// model/task) in annotations["inference_runs"] so the engine can build
// canonical Event v1 envelopes with accurate source attribution.
void appendInferenceRun(nlohmann::json& ann,
                        const std::string& operatorType,
                        const std::string& runtime,
                        const std::string& backend,
                        const std::string& precision,
                        const std::string& task,
                        const std::string& modelId = "",
                        const std::string& modelPath = "");

// Builds the canonical JSON payload returned by framedag_benchmark_model():
// real per-run latencies in milliseconds -> fps mean/percentiles plus tensor
// metadata. Plugins perform the actual model executions; this helper only
// summarizes the samples and keeps the response schema consistent.
nlohmann::json buildBenchmarkResult(const std::string& backend,
                                    const std::string& resolvedBackend,
                                    std::vector<double> latenciesMs,
                                    int warmupRuns,
                                    const nlohmann::json& inputNames,
                                    const nlohmann::json& outputNames,
                                    const nlohmann::json& inputShapes,
                                    const nlohmann::json& outputShapes);

} // namespace framedag_sdk::inference
