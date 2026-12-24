// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "TorchModels.h"

using json = nlohmann::json;

namespace {

std::atomic<bool> g_cancel{false};

void onSignal(int)
{
    g_cancel.store(true);
}

void writeJsonAtomic(const std::filesystem::path& path, const nlohmann::json& j)
{
    const auto tmp = path.string() + ".tmp";
    {
        std::ofstream ofs(tmp);
        ofs << j.dump(2);
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
}

void appendLog(const std::filesystem::path& path, const std::string& line)
{
    std::ofstream ofs(path, std::ios::app);
    ofs << line << "\n";
}

} // namespace

int main(int argc, char** argv)
{
    std::signal(SIGTERM, onSignal);
    std::signal(SIGINT, onSignal);
    std::string jobFile;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--job-file" && i + 1 < argc) {
            jobFile = argv[++i];
        } else if (arg == "--help") {
            std::cout << "Usage: " << argv[0] << " --job-file <job.json>\n";
            return 0;
        }
    }
    if (jobFile.empty()) {
        std::cerr << "Missing --job-file\n";
        return 2;
    }
    std::ifstream ifs(jobFile);
    if (!ifs) {
        std::cerr << "Cannot open job file: " << jobFile << "\n";
        return 2;
    }
    nlohmann::json job;
    try {
        ifs >> job;
    } catch (const std::exception& ex) {
        std::cerr << "Invalid job JSON: " << ex.what() << "\n";
        return 2;
    }
    const std::string outputDir = job.value("outputDir", "");
    if (outputDir.empty()) {
        std::cerr << "Job file missing outputDir\n";
        return 2;
    }
    std::error_code ec;
    std::filesystem::create_directories(outputDir, ec);
    const std::filesystem::path outPath(outputDir);
    const auto progressPath = outPath / "progress.json";
    const auto resultPath = outPath / "result.json";
    const auto logPath = outPath / "log.txt";
    auto finishFailure = [&](const std::string& error, bool cancelled) {
        nlohmann::json result = {{"ok", false}, {"error", error}, {"cancelled", cancelled}};
        writeJsonAtomic(resultPath, result);
        appendLog(logPath, "FAILED: " + error);
        return cancelled ? 3 : 1;
    };

    try {
        const auto& dataset = job.value("dataset", nlohmann::json::object());
        std::vector<std::string> labels;
        if (dataset.contains("labels") && dataset["labels"].is_array()) {
            for (const auto& l : dataset["labels"]) {
                if (l.is_string()) labels.push_back(l.get<std::string>());
            }
        }
        std::vector<framedag_torch::DatasetSample> samples;
        if (dataset.contains("samples") && dataset["samples"].is_array()) {
            for (const auto& s : dataset["samples"]) {
                if (!s.is_object()) continue;
                framedag_torch::DatasetSample ds;
                ds.imagePath = s.value("imagePath", s.value("image_path", ""));
                if (ds.imagePath.empty()) continue;
                if (s.contains("label") && s["label"].is_number_integer()) {
                    ds.label = s["label"].get<int>();
                } else {
                    const std::string lbl = s.value("label", "");
                    auto it = std::find(labels.begin(), labels.end(), lbl);
                    if (it == labels.end()) {
                        ds.label = 0;
                    } else {
                        ds.label = static_cast<int>(it - labels.begin());
                    }
                }
                samples.push_back(std::move(ds));
            }
        }

        framedag_torch::TrainConfig cfg;
        auto applyConfig = [&](const nlohmann::json& c) {
            if (!c.is_object()) return;
            cfg.architecture = c.value("architecture", cfg.architecture);
            cfg.inputSize = c.value("inputSize", c.value("input_size", cfg.inputSize));
            cfg.epochs = c.value("epochs", cfg.epochs);
            cfg.batchSize = c.value("batchSize", c.value("batch_size", cfg.batchSize));
            cfg.learningRate = c.value("learningRate", c.value("learning_rate", cfg.learningRate));
            cfg.weightDecay = c.value("weightDecay", c.value("weight_decay", cfg.weightDecay));
            cfg.valRatio = c.value("valRatio", c.value("val_ratio", cfg.valRatio));
            cfg.seed = c.value("seed", cfg.seed);
            const std::string device = c.value("device", std::string("auto"));
            cfg.allowCuda = (device == "cuda" || device == "auto");
        };
        applyConfig(job.value("config", nlohmann::json::object()));

        // Optional stage-level training workflow: extract stage parameters from
        // the latest typed DAG representation.
        std::string workflowModelName;
        if (job.contains("workflow") && job["workflow"].is_object()) {
            const auto& wf = job["workflow"];
            const auto& nodes = wf.value("nodes", nlohmann::json::array());
            for (const auto& n : nodes) {
                if (!n.is_object()) continue;
                const std::string type = n.value("type", "");
                const json inputs = n.value("inputs", nlohmann::json::object());
                if (type == "torch.classifier") {
                    cfg.architecture = inputs.value("architecture", cfg.architecture);
                    cfg.inputSize = inputs.value("input_size", inputs.value("inputSize", cfg.inputSize));
                } else if (type == "torch.adamw") {
                    cfg.learningRate = inputs.value("lr", inputs.value("learning_rate", cfg.learningRate));
                    cfg.weightDecay = inputs.value("weight_decay", cfg.weightDecay);
                } else if (type == "dataset.split") {
                    cfg.valRatio = inputs.value("val_ratio", cfg.valRatio);
                    cfg.seed = inputs.value("seed", cfg.seed);
                } else if (type == "train.fit") {
                    cfg.epochs = inputs.value("epochs", cfg.epochs);
                    cfg.batchSize = inputs.value("batch_size", inputs.value("batchSize", cfg.batchSize));
                    if (inputs.contains("seed")) cfg.seed = inputs.value("seed", cfg.seed);
                    if (inputs.contains("device")) {
                        const std::string d = inputs.value("device", "cpu");
                        cfg.allowCuda = (d == "cuda" || d == "auto");
                    }
                } else if (type == "model.register") {
                    workflowModelName = inputs.value("name", std::string());
                }
            }
        }

        appendLog(logPath, "training started: epochs=" + std::to_string(cfg.epochs) +
                               " inputSize=" + std::to_string(cfg.inputSize) +
                               " samples=" + std::to_string(samples.size()));
        writeJsonAtomic(progressPath, {{"status", "running"}, {"epoch", 0},
                                       {"totalEpochs", cfg.epochs}, {"trainLoss", 0},
                                       {"valLoss", 0}, {"valAccuracy", 0}});

        auto lastWrite = std::chrono::steady_clock::now();
        auto result = framedag_torch::trainClassifier(
            samples, labels, cfg, outputDir,
            [&](const framedag_torch::TrainProgress& p) {
                const auto now = std::chrono::steady_clock::now();
                const bool epochDone = p.step == p.totalSteps;
                if (!epochDone && now - lastWrite < std::chrono::milliseconds(200)) return;
                lastWrite = now;
                writeJsonAtomic(progressPath,
                                {{"status", "running"},
                                 {"epoch", p.epoch},
                                 {"totalEpochs", p.totalEpochs},
                                 {"step", p.step},
                                 {"totalSteps", p.totalSteps},
                                 {"trainLoss", p.trainLoss},
                                 {"valLoss", p.valLoss},
                                 {"valAccuracy", p.valAccuracy}});
                appendLog(logPath, "epoch " + std::to_string(p.epoch) + "/" +
                                       std::to_string(p.totalEpochs) + " step " +
                                       std::to_string(p.step) + " loss=" +
                                       std::to_string(p.trainLoss));
            },
            &g_cancel);
        if (!result.ok) {
            return finishFailure(result.error, result.error == "cancelled");
        }
        const std::string modelName = job.value("modelName", workflowModelName);
        nlohmann::json out = {
            {"ok", true},
            {"modelPath", result.modelPath},
            {"manifestPath", result.manifestPath},
            {"metrics", result.metrics},
            {"model", {
                {"name", modelName.empty() ? std::string("trained-classifier") : modelName},
                {"architecture", cfg.architecture},
                {"inputSize", cfg.inputSize},
                {"numClasses", labels.size()},
                {"labels", labels},
                {"task", "classification"},
                {"runtime", "libtorch"},
                {"framework", "libtorch"},
                {"precision", "fp32"},
                {"device", result.metrics.value("device", "cpu")},
                {"modelPath", result.modelPath},
                {"manifestPath", result.manifestPath},
            }},
        };
        writeJsonAtomic(resultPath, out);
        writeJsonAtomic(progressPath,
                        {{"status", "succeeded"},
                         {"epoch", cfg.epochs},
                         {"totalEpochs", cfg.epochs},
                         {"trainLoss", result.trainLoss},
                         {"valAccuracy", result.valAccuracy}});
        appendLog(logPath, "training finished: valAccuracy=" + std::to_string(result.valAccuracy));
        return 0;
    } catch (const std::exception& ex) {
        return finishFailure(std::string("trainer exception: ") + ex.what(), false);
    } catch (...) {
        return finishFailure("trainer exception: unknown", false);
    }
}
