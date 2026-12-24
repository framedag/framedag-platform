// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

namespace framedag_torch {

struct ClassifierPrediction {
    int classId = -1;
    float confidence = 0.0f;
    std::vector<float> scores;
};

// Native C++ LibTorch classifier or TorchScript classifier loaded from disk.
class ClassifierModel {
public:
    ClassifierModel();
    ~ClassifierModel();
    ClassifierModel(const ClassifierModel&) = delete;
    ClassifierModel& operator=(const ClassifierModel&) = delete;

    // architecture == "torchscript" loads a scripted module; otherwise loads
    // the registered native architecture + torch::save state.
    static std::shared_ptr<ClassifierModel> load(const std::string& modelPath,
                                                 const std::string& architecture,
                                                 int inputSize,
                                                 int numClasses,
                                                 const std::vector<std::string>& labels,
                                                 std::string& errorOut,
                                                 const std::string& device = "auto");

    bool predict(const cv::Mat& bgr,
                 ClassifierPrediction& out,
                 std::string& errorOut) const;

    const std::vector<std::string>& labels() const;
    int inputSize() const;
    int numClasses() const;
    std::string architecture() const;
    bool isCuda() const;
    std::string backend() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

struct DatasetSample {
    std::string imagePath;
    int label = 0;
};

struct TrainConfig {
    std::string architecture = "small_cnn_classifier";
    int inputSize = 32;
    int epochs = 8;
    int batchSize = 16;
    double learningRate = 1e-3;
    double weightDecay = 1e-4;
    double valRatio = 0.2;
    int seed = 42;
    bool allowCuda = false;
};

struct TrainProgress {
    int epoch = 0;
    int totalEpochs = 0;
    int step = 0;
    int totalSteps = 0;
    double trainLoss = 0.0;
    double valLoss = 0.0;
    double valAccuracy = 0.0;
};

struct TrainResult {
    bool ok = false;
    std::string error;
    std::string modelPath;
    std::string manifestPath;
    double valAccuracy = 0.0;
    double trainLoss = 0.0;
    nlohmann::json metrics = nlohmann::json::object();
};

using ProgressCallback = std::function<void(const TrainProgress&)>;

// Trains a small CNN classifier with LibTorch on the given samples and writes
// model.pt / model-manifest.json / metrics.json to outputDir.
TrainResult trainClassifier(const std::vector<DatasetSample>& samples,
                            const std::vector<std::string>& labels,
                            const TrainConfig& cfg,
                            const std::string& outputDir,
                            ProgressCallback progress,
                            const std::atomic<bool>* cancelFlag);

bool cudaAvailable();
std::string backendDescription();

} // namespace framedag_torch
