// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>

#include "InferenceCommon.h"
#include "TorchModels.h"
#include "framedag_operator.h"
#include "framedag_operator_cpp.h"

namespace {

using json = nlohmann::json;

void copyErr(char* errBuf, size_t len, std::string_view msg)
{
    if (!errBuf || len == 0) return;
    const size_t n = std::min(len - 1, msg.size());
    std::memcpy(errBuf, msg.data(), n);
    errBuf[n] = '\0';
}

char* dupCString(std::string_view s)
{
    auto p = std::make_unique<char[]>(s.size() + 1);
    std::memcpy(p.get(), s.data(), s.size());
    p[s.size()] = '\0';
    return p.release();
}

void releaseOutput(FrameDAGFrameContext* ctx)
{
    if (!ctx) return;
    delete[] ctx->out_annotations_json;
    ctx->out_annotations_json = nullptr;
}

struct TorchClassifierState {
    std::string modelId;
    std::string modelPath;
    std::string architecture = "small_cnn_classifier";
    int inputSize = 32;
    int numClasses = 2;
    std::vector<std::string> labels;
    std::string device = "auto";
    std::shared_ptr<framedag_torch::ClassifierModel> model;
    std::mutex mutex;
};

void* torchCreate()
{
    try {
        return new TorchClassifierState();
    } catch (...) {
        return nullptr;
    }
}

void torchDestroy(void* p)
{
    try {
        delete static_cast<TorchClassifierState*>(p);
    } catch (...) {
    }
}

int torchConfigure(void* p, const char* cfgStr, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<TorchClassifierState*>(p);
        if (!st) {
            copyErr(err, errLen, "null operator state");
            return -1;
        }
        const json j = cfgStr ? json::parse(cfgStr, nullptr, false) : json::object();
        if (j.is_discarded() || !j.is_object()) {
            copyErr(err, errLen, "invalid torch.classifier config JSON");
            return -1;
        }
        std::lock_guard<std::mutex> lock(st->mutex);
        st->modelId = j.value("model_id", std::string());
        st->modelPath = j.value("model_path", std::string());
        st->architecture = j.value("architecture", std::string("small_cnn_classifier"));
        st->inputSize = j.value("input_size", 32);
        st->numClasses = j.value("num_classes", 2);
        st->device = j.value("device", std::string("auto"));
        st->labels.clear();
        if (j.contains("labels") && j["labels"].is_array()) {
            for (const auto& l : j["labels"]) {
                if (l.is_string()) st->labels.push_back(l.get<std::string>());
            }
        }
        st->model.reset();
        if (st->modelPath.empty()) {
            copyErr(err, errLen, "torch.classifier requires model_path (or model_id resolved by control plane)");
            return -1;
        }
        if (st->numClasses <= 0) st->numClasses = static_cast<int>(st->labels.size());
        if (st->numClasses <= 0) st->numClasses = 2;
        if (static_cast<int>(st->labels.size()) < st->numClasses) {
            for (int i = static_cast<int>(st->labels.size()); i < st->numClasses; ++i) {
                st->labels.push_back("class_" + std::to_string(i));
            }
        }
        std::string lerr;
        auto model = framedag_torch::ClassifierModel::load(
            st->modelPath, st->architecture, st->inputSize, st->numClasses, st->labels, lerr,
            st->device);
        if (!model) {
            copyErr(err, errLen, lerr);
            return -1;
        }
        st->model = std::move(model);
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("torch.classifier configure failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "torch.classifier configure failed: unknown error");
        return -1;
    }
}

int torchProcess(void* p, FrameDAGFrameContext* ctx, char* err, size_t errLen)
{
    try {
        auto* st = static_cast<TorchClassifierState*>(p);
        if (!st || !ctx) {
            copyErr(err, errLen, "null operator state or context");
            return -1;
        }
        if (!ctx->image.data || ctx->image.width <= 0 || ctx->image.height <= 0) {
            copyErr(err, errLen, "torch.classifier received an empty image");
            return -1;
        }
        if (ctx->image.format != FRAMEDAG_PIX_BGR8 && ctx->image.format != FRAMEDAG_PIX_RGB8 &&
            ctx->image.format != FRAMEDAG_PIX_GRAY8) {
            copyErr(err, errLen, "torch.classifier requires BGR8/RGB8/GRAY8 input; insert image.convert first");
            return -1;
        }
        const int ch = ctx->image.channels;
        if (ctx->image.stride < ctx->image.width * ch) {
            copyErr(err, errLen, "torch.classifier invalid input stride");
            return -1;
        }
        cv::Mat raw(ctx->image.height, ctx->image.width, ch == 1 ? CV_8UC1 : CV_8UC3,
                    ctx->image.data, static_cast<size_t>(ctx->image.stride));
        cv::Mat bgr;
        if (ctx->image.format == FRAMEDAG_PIX_RGB8 && ch == 3) {
            cv::cvtColor(raw, bgr, cv::COLOR_RGB2BGR);
        } else if (ch == 1) {
            cv::cvtColor(raw, bgr, cv::COLOR_GRAY2BGR);
        } else {
            bgr = raw;
        }
        std::lock_guard<std::mutex> lock(st->mutex);
        if (!st->model) {
            copyErr(err, errLen, "torch.classifier model is not loaded");
            return -1;
        }
        framedag_torch::ClassifierPrediction pred;
        std::string perr;
        if (!st->model->predict(bgr, pred, perr)) {
            copyErr(err, errLen, perr);
            return -1;
        }
        json ann = (ctx->annotations_json && *ctx->annotations_json)
                       ? json::parse(ctx->annotations_json, nullptr, false)
                       : json::object();
        if (ann.is_discarded() || !ann.is_object()) ann = json::object();
        if (!ann.contains("classifications") || !ann["classifications"].is_array()) {
            ann["classifications"] = json::array();
        }
        const std::string label = pred.classId < static_cast<int>(st->labels.size())
                                      ? st->labels[static_cast<size_t>(pred.classId)]
                                      : ("class_" + std::to_string(pred.classId));
        ann["classifications"].push_back(json{{"class_id", pred.classId},
                                              {"label", label},
                                              {"score", pred.confidence}});
        framedag_infer::appendInferenceRun(
            ann, "torch.classifier", "libtorch", st->model->backend(), "fp32",
            "classification", st->modelId, st->modelPath);
        ctx->out_annotations_json = dupCString(ann.dump());
        ctx->release_output = releaseOutput;
        return 0;
    } catch (const std::exception& ex) {
        copyErr(err, errLen, std::string("torch.classifier failed: ") + ex.what());
        return -1;
    } catch (...) {
        copyErr(err, errLen, "torch.classifier failed: unknown error");
        return -1;
    }
}

FRAMEDAG_TYPED_WRAPPER(torch_cls, torchCreate, torchConfigure, torchProcess, torchDestroy)

static const FrameDAGNodePort kTorchClsIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("model_id", "String", "Model ID", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("model_path", "String", "LibTorch Model Path", "\"\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("architecture", "String", "Model Architecture", "\"small_cnn_classifier\"", "{}", "{}"),
    FRAMEDAG_PORT_PARAM("input_size", "Int", "Input Size", "32", R"({"minimum":8,"maximum":1024})", "{}"),
    FRAMEDAG_PORT_PARAM("num_classes", "Int", "Num Classes", "2", R"({"minimum":2,"maximum":10000})", "{}"),
    FRAMEDAG_PORT_PARAM("labels", "Json", "Class Labels", "[]", "{}", R"({"widget":"textarea"})"),
    FRAMEDAG_PORT_PARAM("device", "Enum", "Inference Device", "\"auto\"", R"({"enum":["auto","cpu","cuda"]})", R"({"widget":"select"})"),
};
static const FrameDAGNodePort kFrameOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOperators[] = {
    {
        "torch.classifier", "LibTorch Image Classification", "ai_infer", "cpp",
        "Native LibTorch C++ classifier / TorchScript classification inference", "none",
        kTorchClsIn, std::size(kTorchClsIn), kFrameOut, std::size(kFrameOut),
        torch_clsTypedCreate, torch_clsTypedConfigure, torch_clsTypedConfigure,
        torch_clsTypedProcess, torch_clsTypedDestroy, torch_clsTypedRelease,
    },
};

} // namespace

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGNodeDescriptor* framedag_register_operators(
    size_t* out_count)
{
    if (out_count) *out_count = std::size(kOperators);
    return kOperators;
}
