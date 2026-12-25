// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "TorchModels.h"
#include "test_support.h"

using namespace framedag_test;

TEST(LibTorchWorkflowTest, TrainSaveLoadAndClassify) {
    TempDir dir("framedag_torch_test");
    ASSERT_TRUE(dir.valid());
    const std::filesystem::path root(dir.path());
    const std::filesystem::path dataDir = root / "data";
    std::filesystem::create_directories(dataDir);

    std::vector<framedag_torch::DatasetSample> samples;
    std::vector<int> expectedLabels;
    for (int label = 0; label < 2; ++label) {
        for (int i = 0; i < 12; ++i) {
            cv::Mat img(32, 32, CV_8UC3, cv::Scalar(20, 20, 20));
            if (label == 0) {
                cv::rectangle(img, cv::Rect(2, 2, 28, 28), cv::Scalar(40, 40, 220), -1);
            } else {
                cv::rectangle(img, cv::Rect(2, 2, 28, 28), cv::Scalar(220, 40, 40), -1);
                cv::circle(img, cv::Point(16, 16), 6, cv::Scalar(20, 20, 20), -1);
            }
            const auto path = dataDir / ("s_" + std::to_string(label) + "_" + std::to_string(i) + ".png");
            ASSERT_TRUE(cv::imwrite(path.string(), img));
            samples.push_back({path.string(), label});
            expectedLabels.push_back(label);
        }
    }
    const std::vector<std::string> labels = {"red_class", "blue_class"};
    framedag_torch::TrainConfig cfg;
    cfg.inputSize = 16;
    cfg.epochs = 8;
    cfg.batchSize = 8;
    cfg.learningRate = 5e-3;
    cfg.weightDecay = 1e-4;
    cfg.valRatio = 0.25;
    cfg.seed = 42;
    cfg.allowCuda = false;

    const auto outDir = (root / "model").string();
    std::atomic<int> progressCalls{0};
    auto result = framedag_torch::trainClassifier(
        samples, labels, cfg, outDir,
        [&](const framedag_torch::TrainProgress& p) {
            EXPECT_GT(p.epoch, 0);
            EXPECT_LE(p.epoch, cfg.epochs);
            EXPECT_TRUE(std::isfinite(p.trainLoss));
            ++progressCalls;
        },
        nullptr);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_GT(progressCalls.load(), 0);
    EXPECT_GE(result.valAccuracy, 0.8);
    EXPECT_TRUE(std::filesystem::exists(result.modelPath));
    EXPECT_TRUE(std::filesystem::exists(result.manifestPath));
    EXPECT_TRUE(std::filesystem::exists(root / "model" / "metrics.json"));

    std::ifstream mf(result.manifestPath);
    nlohmann::json manifest;
    mf >> manifest;
    EXPECT_EQ(manifest.value("architecture", ""), "small_cnn_classifier");
    EXPECT_EQ(manifest.value("numClasses", 0), 2);

    std::string err;
    auto model = framedag_torch::ClassifierModel::load(
        result.modelPath, manifest.value("architecture", ""),
        manifest.value("inputSize", 0), manifest.value("numClasses", 0),
        labels, err, "cpu");
    ASSERT_NE(model, nullptr) << err;

    for (int i = 0; i < 4; ++i) {
        cv::Mat img = cv::imread(samples[i * 5].imagePath, cv::IMREAD_COLOR);
        ASSERT_FALSE(img.empty());
        framedag_torch::ClassifierPrediction pred;
        ASSERT_TRUE(model->predict(img, pred, err)) << err;
        EXPECT_EQ(pred.scores.size(), 2u);
        const float sum = pred.scores[0] + pred.scores[1];
        EXPECT_NEAR(sum, 1.0f, 1e-4f);
        EXPECT_EQ(pred.classId, expectedLabels[i * 5]);
        EXPECT_GT(pred.confidence, 0.5f);
    }

    framedag_torch::TrainResult missing = framedag_torch::trainClassifier(
        {{"/nonexistent/a.png", 0}, {"/nonexistent/b.png", 1}},
        labels, cfg, (root / "bad").string(), nullptr, nullptr);
    EXPECT_FALSE(missing.ok);
    EXPECT_FALSE(missing.error.empty());
}


TEST(LibTorchWorkflowTest, CudaTrainingAndInferencePathWhenAvailable) {
    if (!framedag_torch::cudaAvailable()) {
        GTEST_SKIP() << "CUDA is not available for LibTorch";
    }
    TempDir dir("framedag_torch_cuda_test");
    ASSERT_TRUE(dir.valid());
    const std::filesystem::path root(dir.path());
    const std::filesystem::path dataDir = root / "data";
    std::filesystem::create_directories(dataDir);

    std::vector<framedag_torch::DatasetSample> samples;
    std::vector<int> expectedLabels;
    for (int label = 0; label < 2; ++label) {
        for (int i = 0; i < 12; ++i) {
            cv::Mat img(32, 32, CV_8UC3, cv::Scalar(20, 20, 20));
            if (label == 0) {
                cv::rectangle(img, cv::Rect(2, 2, 28, 28), cv::Scalar(40, 40, 220), -1);
            } else {
                cv::rectangle(img, cv::Rect(2, 2, 28, 28), cv::Scalar(220, 40, 40), -1);
                cv::circle(img, cv::Point(16, 16), 6, cv::Scalar(20, 20, 20), -1);
            }
            const auto path = dataDir / ("cuda_" + std::to_string(label) + "_" + std::to_string(i) + ".png");
            ASSERT_TRUE(cv::imwrite(path.string(), img));
            samples.push_back({path.string(), label});
            expectedLabels.push_back(label);
        }
    }
    const std::vector<std::string> labels = {"red_class", "blue_class"};
    framedag_torch::TrainConfig cfg;
    cfg.inputSize = 16;
    cfg.epochs = 6;
    cfg.batchSize = 8;
    cfg.learningRate = 5e-3;
    cfg.weightDecay = 1e-4;
    cfg.valRatio = 0.25;
    cfg.seed = 7;
    cfg.allowCuda = true;
    const auto outDir = (root / "cuda_model").string();
    auto result = framedag_torch::trainClassifier(samples, labels, cfg, outDir, nullptr, nullptr);
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_EQ(result.metrics.value("device", ""), "cuda");
    EXPECT_GE(result.valAccuracy, 0.8);

    std::ifstream mf(result.manifestPath);
    nlohmann::json manifest;
    mf >> manifest;
    EXPECT_EQ(manifest.value("device", ""), "cuda");

    std::string err;
    auto gpuModel = framedag_torch::ClassifierModel::load(
        result.modelPath, manifest.value("architecture", ""),
        manifest.value("inputSize", 0), manifest.value("numClasses", 0),
        labels, err, "cuda");
    ASSERT_NE(gpuModel, nullptr) << err;
    EXPECT_TRUE(gpuModel->isCuda());
    EXPECT_EQ(gpuModel->backend(), "libtorch_cuda");

    // CPU reference model with the same weights must agree with the CUDA model.
    auto cpuModel = framedag_torch::ClassifierModel::load(
        result.modelPath, manifest.value("architecture", ""),
        manifest.value("inputSize", 0), manifest.value("numClasses", 0),
        labels, err, "cpu");
    ASSERT_NE(cpuModel, nullptr) << err;
    EXPECT_FALSE(cpuModel->isCuda());

    for (int idx : {0, 5, 12, 17}) {
        cv::Mat img = cv::imread(samples[static_cast<size_t>(idx)].imagePath, cv::IMREAD_COLOR);
        ASSERT_FALSE(img.empty());
        framedag_torch::ClassifierPrediction gpuPred, cpuPred;
        ASSERT_TRUE(gpuModel->predict(img, gpuPred, err)) << err;
        ASSERT_TRUE(cpuModel->predict(img, cpuPred, err)) << err;
        EXPECT_EQ(gpuPred.classId, expectedLabels[static_cast<size_t>(idx)]);
        EXPECT_EQ(gpuPred.classId, cpuPred.classId);
        ASSERT_EQ(gpuPred.scores.size(), 2u);
        ASSERT_EQ(cpuPred.scores.size(), 2u);
        for (size_t c = 0; c < 2; ++c) {
            EXPECT_NEAR(gpuPred.scores[c], cpuPred.scores[c], 1e-3f);
        }
    }
}
