// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TorchModels.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <random>
#include <sstream>
#include <thread>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <torch/script.h>
#include <torch/nn.h>
#include <torch/optim.h>
#include <torch/serialize.h>
#include <torch/torch.h>

namespace framedag_torch {

namespace {

constexpr double kMean = 0.5;
constexpr double kStd = 0.5;

struct SmallCnnClassifierImpl : torch::nn::Module {
    explicit SmallCnnClassifierImpl(int numClasses, int inputSize = 32)
        : conv1(torch::nn::Conv2dOptions(3, 16, 3).padding(1)),
          conv2(torch::nn::Conv2dOptions(16, 32, 3).padding(1)),
          conv3(torch::nn::Conv2dOptions(32, 64, 3).padding(1)),
          fc(64 * 2 * 2, numClasses) {
        (void)inputSize;
        register_module("conv1", conv1);
        register_module("conv2", conv2);
        register_module("conv3", conv3);
        register_module("fc", fc);
    }

    torch::Tensor forward(torch::Tensor x) {
        x = torch::relu(conv1->forward(x));
        x = torch::max_pool2d(x, 2);
        x = torch::relu(conv2->forward(x));
        x = torch::max_pool2d(x, 2);
        x = torch::relu(conv3->forward(x));
        x = torch::adaptive_avg_pool2d(x, {2, 2});
        x = x.flatten(1);
        return fc->forward(x);
    }

    torch::nn::Conv2d conv1{nullptr};
    torch::nn::Conv2d conv2{nullptr};
    torch::nn::Conv2d conv3{nullptr};
    torch::nn::Linear fc{nullptr};
};

TORCH_MODULE(SmallCnnClassifier);

bool readEncodedFile(const std::string& path, std::vector<uint8_t>& bytes)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    ifs.seekg(0, std::ios::end);
    const auto size = ifs.tellg();
    if (size <= 0 || size > 128 * 1024 * 1024) return false;
    ifs.seekg(0, std::ios::beg);
    bytes.resize(static_cast<size_t>(size));
    ifs.read(reinterpret_cast<char*>(bytes.data()), size);
    return static_cast<bool>(ifs);
}

bool loadBgrImage(const std::string& path, cv::Mat& out, std::string& err)
{
    std::vector<uint8_t> bytes;
    if (!readEncodedFile(path, bytes)) {
        err = "cannot read image file: " + path;
        return false;
    }
    out = cv::imdecode(bytes, cv::IMREAD_COLOR);
    if (out.empty()) {
        err = "cannot decode image file: " + path;
        return false;
    }
    return true;
}

torch::Tensor preprocessBgr(const cv::Mat& bgr, int inputSize, torch::Device device)
{
    cv::Mat resized;
    cv::resize(bgr, resized, cv::Size(inputSize, inputSize), 0, 0, cv::INTER_LINEAR);
    cv::Mat rgb;
    if (resized.channels() == 1) cv::cvtColor(resized, rgb, cv::COLOR_GRAY2RGB);
    else cv::cvtColor(resized, rgb, cv::COLOR_BGR2RGB);
    rgb.convertTo(rgb, CV_32FC3, 1.0 / 255.0);
    // HWC -> CHW and normalize.
    std::vector<torch::Tensor> channels;
    channels.reserve(3);
    for (int c = 0; c < 3; ++c) {
        cv::Mat plane(rgb.rows, rgb.cols, CV_32FC1);
        for (int y = 0; y < rgb.rows; ++y) {
            const cv::Vec3f* src = rgb.ptr<cv::Vec3f>(y);
            float* dst = plane.ptr<float>(y);
            for (int x = 0; x < rgb.cols; ++x) dst[x] = (src[x][c] - static_cast<float>(kMean)) /
                                                        static_cast<float>(kStd);
        }
        cv::Mat cont = plane.isContinuous() ? plane : plane.clone();
        auto t = torch::from_blob(cont.data, {rgb.rows, rgb.cols}, torch::kFloat32).clone();
        channels.push_back(t);
    }
    return torch::stack(channels).unsqueeze(0).to(device);
}

bool fileExistsNonEmpty(const std::string& path)
{
    std::error_code ec;
    return std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > 0;
}

std::vector<float> softmaxVec(torch::Tensor logits)
{
    auto probs = torch::softmax(logits.detach().cpu().to(torch::kFloat32), -1);
    auto flat = probs.flatten().contiguous();
    const auto* ptr = flat.data_ptr<float>();
    return std::vector<float>(ptr, ptr + flat.numel());
}

} // namespace

struct ClassifierModel::Impl {
    std::string architecture;
    int inputSize = 32;
    int numClasses = 0;
    std::vector<std::string> labels;
    torch::Device device{torch::kCPU};
    SmallCnnClassifier native = nullptr;
    std::shared_ptr<torch::jit::Module> scripted;
};

ClassifierModel::ClassifierModel() : m_impl(std::make_unique<Impl>()) {}
ClassifierModel::~ClassifierModel() = default;

std::shared_ptr<ClassifierModel> ClassifierModel::load(
    const std::string& modelPath,
    const std::string& architecture,
    int inputSize,
    int numClasses,
    const std::vector<std::string>& labels,
    std::string& errorOut,
    const std::string& device)
{
    try {
        if (!fileExistsNonEmpty(modelPath)) {
            errorOut = "model file does not exist: " + modelPath;
            return nullptr;
        }
        auto model = std::make_shared<ClassifierModel>();
        model->m_impl->architecture = architecture.empty() ? "small_cnn_classifier" : architecture;
        model->m_impl->inputSize = inputSize > 0 ? inputSize : 32;
        model->m_impl->numClasses = numClasses;
        model->m_impl->labels = labels;
        std::string requestedDevice = device;
        std::transform(requestedDevice.begin(), requestedDevice.end(), requestedDevice.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (requestedDevice.empty()) requestedDevice = "auto";
        bool useCuda = false;
        if (requestedDevice == "cuda") {
            if (!torch::cuda::is_available()) {
                errorOut = "CUDA inference requested but CUDA is not available";
                return nullptr;
            }
            useCuda = true;
        } else if (requestedDevice == "auto") {
            useCuda = torch::cuda::is_available();
        } else if (requestedDevice != "cpu") {
            errorOut = "invalid device '" + device + "' (expected auto/cpu/cuda)";
            return nullptr;
        }
        model->m_impl->device = torch::Device(useCuda ? torch::kCUDA : torch::kCPU);
        if (model->m_impl->architecture == "torchscript") {
            auto module = torch::jit::load(modelPath);
            module.to(model->m_impl->device);
            module.eval();
            model->m_impl->scripted = std::make_shared<torch::jit::Module>(std::move(module));
        } else if (model->m_impl->architecture == "small_cnn_classifier") {
            if (model->m_impl->numClasses <= 0) {
                errorOut = "native classifier requires numClasses > 0";
                return nullptr;
            }
            SmallCnnClassifier net(model->m_impl->numClasses, model->m_impl->inputSize);
            torch::load(net, modelPath);
            net->to(model->m_impl->device);
            net->eval();
            model->m_impl->native = net;
        } else {
            errorOut = "unknown LibTorch classifier architecture: " + architecture;
            return nullptr;
        }
        return model;
    } catch (const std::exception& ex) {
        errorOut = std::string("failed to load LibTorch model: ") + ex.what();
        return nullptr;
    } catch (...) {
        errorOut = "failed to load LibTorch model: unknown error";
        return nullptr;
    }
}

bool ClassifierModel::predict(const cv::Mat& bgr,
                              ClassifierPrediction& out,
                              std::string& errorOut) const
{
    try {
        if (bgr.empty()) {
            errorOut = "empty input image";
            return false;
        }
        torch::NoGradGuard noGrad;
        auto input = preprocessBgr(bgr, m_impl->inputSize, m_impl->device);
        torch::Tensor logits;
        if (m_impl->scripted) {
            std::vector<torch::jit::IValue> inputs{input};
            auto result = m_impl->scripted->forward(inputs);
            if (result.isTensor()) logits = result.toTensor();
            else if (result.isTuple()) logits = result.toTuple()->elements()[0].toTensor();
            else if (result.isList()) logits = result.toList().get(0).toTensor();
            else {
                errorOut = "TorchScript classifier output is not a tensor";
                return false;
            }
        } else if (m_impl->native) {
            logits = m_impl->native->forward(input);
        } else {
            errorOut = "model is not loaded";
            return false;
        }
        out.scores = softmaxVec(logits);
        if (out.scores.empty()) {
            errorOut = "classifier returned empty output";
            return false;
        }
        const auto maxIt = std::max_element(out.scores.begin(), out.scores.end());
        out.classId = static_cast<int>(maxIt - out.scores.begin());
        out.confidence = *maxIt;
        return true;
    } catch (const std::exception& ex) {
        errorOut = std::string("LibTorch classification failed: ") + ex.what();
        return false;
    } catch (...) {
        errorOut = "LibTorch classification failed: unknown error";
        return false;
    }
}

const std::vector<std::string>& ClassifierModel::labels() const { return m_impl->labels; }
int ClassifierModel::inputSize() const { return m_impl->inputSize; }
int ClassifierModel::numClasses() const { return m_impl->numClasses; }
std::string ClassifierModel::architecture() const { return m_impl->architecture; }
bool ClassifierModel::isCuda() const { return m_impl->device.is_cuda(); }
std::string ClassifierModel::backend() const {
    return m_impl->device.is_cuda() ? "libtorch_cuda" : "libtorch_cpu";
}

TrainResult trainClassifier(const std::vector<DatasetSample>& samples,
                            const std::vector<std::string>& labels,
                            const TrainConfig& cfg,
                            const std::string& outputDir,
                            ProgressCallback progress,
                            const std::atomic<bool>* cancelFlag)
{
    TrainResult result;
    try {
        if (samples.size() < 2) {
            result.error = "training requires at least 2 samples";
            return result;
        }
        if (labels.size() < 2) {
            result.error = "training requires at least 2 labels";
            return result;
        }
        if (cfg.inputSize < 8 || cfg.inputSize > 1024) {
            result.error = "inputSize out of range";
            return result;
        }
        if (cfg.epochs < 1 || cfg.batchSize < 1) {
            result.error = "epochs/batchSize must be positive";
            return result;
        }
        for (const auto& s : samples) {
            if (s.label < 0 || s.label >= static_cast<int>(labels.size())) {
                result.error = "sample label out of range";
                return result;
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(outputDir, ec);
        if (ec) {
            result.error = "failed to create output directory: " + ec.message();
            return result;
        }

        const bool useCuda = cfg.allowCuda && torch::cuda::is_available();
        torch::Device device(useCuda ? torch::kCUDA : torch::kCPU);
        torch::manual_seed(static_cast<uint64_t>(cfg.seed));

        std::vector<size_t> order(samples.size());
        std::iota(order.begin(), order.end(), 0);
        std::mt19937 rng(static_cast<uint32_t>(cfg.seed));
        std::shuffle(order.begin(), order.end(), rng);
        size_t valCount = static_cast<size_t>(std::floor(samples.size() * cfg.valRatio));
        if (cfg.valRatio > 0.0 && valCount == 0 && samples.size() >= 4) valCount = 1;
        if (valCount >= samples.size()) valCount = samples.size() > 1 ? samples.size() - 1 : 0;
        std::vector<size_t> trainIndices(order.begin() + static_cast<long>(valCount), order.end());
        std::vector<size_t> valIndices(order.begin(), order.begin() + static_cast<long>(valCount));
        if (trainIndices.empty()) {
            result.error = "training split is empty";
            return result;
        }

        SmallCnnClassifier model(static_cast<int>(labels.size()), cfg.inputSize);
        model->to(device);
        model->train();
        torch::optim::AdamW optimizer(model->parameters(),
                                      torch::optim::AdamWOptions(cfg.learningRate)
                                          .weight_decay(cfg.weightDecay));
        torch::nn::CrossEntropyLoss criterion;

        nlohmann::json history = nlohmann::json::array();
        double lastTrainLoss = 0.0;
        double lastValLoss = 0.0;
        double lastValAcc = 0.0;
        const int totalSteps =
            static_cast<int>((trainIndices.size() + cfg.batchSize - 1) / cfg.batchSize);

        auto evalSet = [&](const std::vector<size_t>& set, double& lossOut,
                           double& accOut) -> bool {
            if (set.empty()) {
                lossOut = 0.0;
                accOut = 0.0;
                return true;
            }
            model->eval();
            torch::NoGradGuard noGrad;
            double totalLoss = 0.0;
            int64_t correct = 0;
            int64_t total = 0;
            for (size_t start = 0; start < set.size(); start += static_cast<size_t>(cfg.batchSize)) {
                const size_t end = std::min(set.size(), start + static_cast<size_t>(cfg.batchSize));
                std::vector<torch::Tensor> images;
                std::vector<int64_t> targets;
                for (size_t i = start; i < end; ++i) {
                    cv::Mat bgr;
                    std::string ierr;
                    if (!loadBgrImage(samples[set[i]].imagePath, bgr, ierr)) {
                        result.error = ierr;
                        return false;
                    }
                    images.push_back(preprocessBgr(bgr, cfg.inputSize, device).squeeze(0));
                    targets.push_back(samples[set[i]].label);
                }
                auto batch = torch::stack(images).to(device);
                auto target = torch::tensor(targets, torch::TensorOptions().dtype(torch::kLong))
                                  .to(device);
                auto logits = model->forward(batch);
                auto loss = criterion(logits, target);
                totalLoss += loss.item<double>() * static_cast<double>(end - start);
                auto pred = logits.argmax(1);
                correct += pred.eq(target).sum().item<int64_t>();
                total += static_cast<int64_t>(end - start);
            }
            lossOut = totalLoss / static_cast<double>(set.size());
            accOut = total > 0 ? static_cast<double>(correct) / static_cast<double>(total) : 0.0;
            return true;
        };

        for (int epoch = 1; epoch <= cfg.epochs; ++epoch) {
            if (cancelFlag && cancelFlag->load()) {
                result.error = "cancelled";
                return result;
            }
            model->train();
            std::shuffle(trainIndices.begin(), trainIndices.end(), rng);
            double epochLoss = 0.0;
            int step = 0;
            for (size_t start = 0; start < trainIndices.size();
                 start += static_cast<size_t>(cfg.batchSize)) {
                if (cancelFlag && cancelFlag->load()) {
                    result.error = "cancelled";
                    return result;
                }
                const size_t end = std::min(trainIndices.size(),
                                            start + static_cast<size_t>(cfg.batchSize));
                std::vector<torch::Tensor> images;
                std::vector<int64_t> targets;
                for (size_t i = start; i < end; ++i) {
                    cv::Mat bgr;
                    std::string ierr;
                    if (!loadBgrImage(samples[trainIndices[i]].imagePath, bgr, ierr)) {
                        result.error = ierr;
                        return result;
                    }
                    images.push_back(preprocessBgr(bgr, cfg.inputSize, device).squeeze(0));
                    targets.push_back(samples[trainIndices[i]].label);
                }
                auto batch = torch::stack(images).to(device);
                auto target = torch::tensor(targets, torch::TensorOptions().dtype(torch::kLong))
                                  .to(device);
                optimizer.zero_grad();
                auto logits = model->forward(batch);
                auto loss = criterion(logits, target);
                loss.backward();
                optimizer.step();
                const double batchLoss = loss.item<double>();
                epochLoss += batchLoss * static_cast<double>(end - start);
                ++step;
                if (progress) {
                    TrainProgress p;
                    p.epoch = epoch;
                    p.totalEpochs = cfg.epochs;
                    p.step = step;
                    p.totalSteps = totalSteps;
                    p.trainLoss = batchLoss;
                    p.valLoss = lastValLoss;
                    p.valAccuracy = lastValAcc;
                    progress(p);
                }
            }
            lastTrainLoss = epochLoss / static_cast<double>(trainIndices.size());
            double valLoss = 0.0;
            double valAcc = 0.0;
            if (!evalSet(valIndices, valLoss, valAcc)) return result;
            lastValLoss = valLoss;
            lastValAcc = valAcc;
            history.push_back({{"epoch", epoch},
                               {"trainLoss", lastTrainLoss},
                               {"valLoss", lastValLoss},
                               {"valAccuracy", lastValAcc}});
            if (progress) {
                TrainProgress p;
                p.epoch = epoch;
                p.totalEpochs = cfg.epochs;
                p.step = totalSteps;
                p.totalSteps = totalSteps;
                p.trainLoss = lastTrainLoss;
                p.valLoss = lastValLoss;
                p.valAccuracy = lastValAcc;
                progress(p);
            }
        }

        model->eval();
        const std::string modelPath = (std::filesystem::path(outputDir) / "model.pt").string();
        const std::string manifestPath =
            (std::filesystem::path(outputDir) / "model-manifest.json").string();
        const std::string metricsPath =
            (std::filesystem::path(outputDir) / "metrics.json").string();
        torch::save(model, modelPath);

        nlohmann::json manifest = {
            {"architecture", cfg.architecture.empty() ? "small_cnn_classifier" : cfg.architecture},
            {"runtime", "libtorch"},
            {"framework", "libtorch"},
            {"task", "classification"},
            {"inputSize", cfg.inputSize},
            {"numClasses", labels.size()},
            {"labels", labels},
            {"inputShape", {1, 3, cfg.inputSize, cfg.inputSize}},
            {"outputShape", {1, static_cast<int>(labels.size())}},
            {"normalization", {{"mean", {kMean, kMean, kMean}}, {"std", {kStd, kStd, kStd}}}},
            {"device", useCuda ? "cuda" : "cpu"},
            {"epochs", cfg.epochs},
            {"batchSize", cfg.batchSize},
            {"seed", cfg.seed},
        };
        nlohmann::json metrics = {
            {"epochs", cfg.epochs},
            {"trainLoss", lastTrainLoss},
            {"valLoss", lastValLoss},
            {"valAccuracy", lastValAcc},
            {"history", history},
            {"device", useCuda ? "cuda" : "cpu"},
        };
        {
            std::ofstream mf(manifestPath);
            mf << manifest.dump(2);
        }
        {
            std::ofstream mt(metricsPath);
            mt << metrics.dump(2);
        }

        result.ok = true;
        result.modelPath = modelPath;
        result.manifestPath = manifestPath;
        result.valAccuracy = lastValAcc;
        result.trainLoss = lastTrainLoss;
        result.metrics = std::move(metrics);
        return result;
    } catch (const std::exception& ex) {
        result.error = std::string("LibTorch training failed: ") + ex.what();
        return result;
    } catch (...) {
        result.error = "LibTorch training failed: unknown error";
        return result;
    }
}

bool cudaAvailable()
{
    try {
        return torch::cuda::is_available();
    } catch (...) {
        return false;
    }
}

std::string backendDescription()
{
    return cudaAvailable() ? "libtorch_cuda" : "libtorch_cpu";
}

} // namespace framedag_torch
