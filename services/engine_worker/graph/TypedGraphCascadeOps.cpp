// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraphInternal.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <sstream>
#include <thread>
#include <unordered_set>

#include <opencv2/imgproc.hpp>

namespace framedag_engine::typed_graph::detail {

bool execValueMath(const std::unordered_map<std::string, Value>& in,
                   std::unordered_map<std::string, Value>& out,
                   std::string& err)
{
    double a = 0, b = 0, c = 0;
    std::string op = "add";
    if (!getDouble(in, "a", a) || !getDouble(in, "b", b) || !getDouble(in, "c", c) ||
        !getString(in, "op", op)) {
        err = "value.math requires numeric a,b,c and enum op";
        return false;
    }
    double r = 0.0;
    if (op == "add") r = a + b;
    else if (op == "sub") r = a - b;
    else if (op == "mul") r = a * b;
    else if (op == "div") {
        if (std::abs(b) < 1e-15) {
            err = "division by zero in value.math";
            return false;
        }
        r = a / b;
    } else if (op == "min") r = std::min(a, b);
    else if (op == "max") r = std::max(a, b);
    else if (op == "pow") r = std::pow(a, b);
    else if (op == "clamp") r = std::min(std::max(a, std::min(b, c)), std::max(b, c));
    else {
        err = "unknown value.math op '" + op + "'";
        return false;
    }
    if (!isFinite(r)) {
        err = "value.math result is not finite";
        return false;
    }
    out["value"] = r;
    return true;
}


bool executeBuiltin(const std::string& type,
                    const std::unordered_map<std::string, Value>& in,
                    std::unordered_map<std::string, Value>& out,
                    std::string& err)
{
    if (type == "image.exposure") return execExposure(in, out, err);
    if (type == "image.grayscale") return execGrayscale(in, out, err);
    if (type == "image.channel_extract") return execChannelExtract(in, out, err);
    if (type == "image.convert") return execConvert(in, out, err);
    if (type == "image.resize") return execResize(in, out, err);
    if (type == "image.rotate") return execRotate(in, out, err);
    if (type == "image.crop") return execCrop(in, out, err);
    if (type == "image.flip") return execFlip(in, out, err);
    if (type == "mask.rect") return execMaskRect(in, out, err);
    if (type == "mask.ellipse") return execMaskEllipse(in, out, err);
    if (type == "mask.polygon") return execMaskPolygon(in, out, err);
    if (type == "mask.threshold") return execMaskThreshold(in, out, err);
    if (type == "mask.invert") return execMaskInvert(in, out, err);
    if (type == "mask.combine") return execMaskCombine(in, out, err);
    if (type == "mask.feather") return execMaskFeather(in, out, err);
    if (type == "mask.apply") return execMaskApply(in, out, err);
    if (type == "mask.composite") return execMaskComposite(in, out, err);
    if (type == "image.gaussian_blur") return execGaussianBlur(in, out, err);
    if (type == "image.threshold") return execThreshold(in, out, err);
    if (type == "image.clahe") return execClahe(in, out, err);
    if (type == "image.morphology") return execMorphology(in, out, err);
    if (type == "image.lut") return execLut(in, out, err);
    if (type == "image.affine") return execAffine(in, out, err);
    if (type == "image.size") {
        Frame f;
        if (!getFrame(in, "frame", f)) {
            err = "image.size requires Frame input 'frame'";
            return false;
        }
        out["width"] = static_cast<int64_t>(f.image->width());
        out["height"] = static_cast<int64_t>(f.image->height());
        return true;
    }
    if (type == "value.number") {
        auto it = in.find("value");
        if (it == in.end() || !std::holds_alternative<double>(it->second)) {
            err = "value.number requires Float literal/input 'value'";
            return false;
        }
        out["value"] = std::get<double>(it->second);
        return true;
    }
    if (type == "value.int") {
        auto it = in.find("value");
        if (it == in.end() || !std::holds_alternative<int64_t>(it->second)) {
            err = "value.int requires Int literal/input 'value'";
            return false;
        }
        out["value"] = std::get<int64_t>(it->second);
        return true;
    }
    if (type == "value.bool") {
        auto it = in.find("value");
        if (it == in.end() || !std::holds_alternative<bool>(it->second)) {
            err = "value.bool requires Bool literal/input 'value'";
            return false;
        }
        out["value"] = std::get<bool>(it->second);
        return true;
    }
    if (type == "value.color") {
        Color c;
        if (!getColor(in, "value", c)) {
            err = "value.color requires Color literal/input 'value'";
            return false;
        }
        out["value"] = c;
        return true;
    }
    if (type == "value.math") return execValueMath(in, out, err);
    if (type == "value.compare") {
        double a = 0, b = 0;
        std::string op = "gt";
        if (!getDouble(in, "a", a) || !getDouble(in, "b", b) || !getString(in, "op", op)) {
            err = "value.compare requires numeric a,b and enum op";
            return false;
        }
        bool r = false;
        if (op == "gt") r = a > b;
        else if (op == "ge") r = a >= b;
        else if (op == "lt") r = a < b;
        else if (op == "le") r = a <= b;
        else if (op == "eq") r = std::abs(a - b) < 1e-12;
        else if (op == "ne") r = std::abs(a - b) >= 1e-12;
        else {
            err = "unknown value.compare op '" + op + "'";
            return false;
        }
        out["value"] = r;
        return true;
    }
    if (type == "value.switch") {
        bool cond = false;
        double t = 0, f = 0;
        if (!getBool(in, "condition", cond) || !getDouble(in, "if_true", t) ||
            !getDouble(in, "if_false", f)) {
            err = "value.switch requires bool condition and numeric if_true/if_false";
            return false;
        }
        out["value"] = cond ? t : f;
        return true;
    }

    auto parseLabelFilter = [](const std::string& raw) -> std::unordered_set<std::string> {
        std::unordered_set<std::string> labels;
        size_t pos = 0;
        while (pos <= raw.size()) {
            const size_t comma = raw.find(',', pos);
            const size_t end = (comma == std::string::npos) ? raw.size() : comma;
            std::string item = raw.substr(pos, end - pos);
            while (!item.empty() && std::isspace(static_cast<unsigned char>(item.front()))) item.erase(item.begin());
            while (!item.empty() && std::isspace(static_cast<unsigned char>(item.back()))) item.pop_back();
            if (!item.empty()) labels.insert(item);
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return labels;
    };

    auto readDetectionsInput = [&](const std::unordered_map<std::string, Value>& inputs,
                                   const Frame& frame) -> json {
        auto dit = inputs.find("detections");
        if (dit != inputs.end()) {
            if (const auto* vd = std::get_if<VisualData>(&dit->second)) {
                if (vd->items.is_array()) return vd->items;
            } else if (const auto* jv = std::get_if<json>(&dit->second)) {
                if (jv->is_array()) return *jv;
            }
        }
        if (frame.annotations.is_object() && frame.annotations.contains("detections") &&
            frame.annotations["detections"].is_array()) {
            return frame.annotations["detections"];
        }
        return json::array();
    };

    auto detScore = [](const json& det) -> double {
        if (!det.is_object()) return 0.0;
        if (det.contains("score") && det["score"].is_number()) return det["score"].get<double>();
        if (det.contains("confidence") && det["confidence"].is_number()) return det["confidence"].get<double>();
        return 1.0;
    };

    auto detMatches = [&](const json& det, double minScore,
                          const std::unordered_set<std::string>& allowed) -> bool {
        if (!det.is_object()) return false;
        if (detScore(det) < minScore) return false;
        if (!allowed.empty()) {
            const std::string lbl = det.value("label", det.value("class_name", std::string()));
            if (!allowed.contains(lbl)) return false;
        }
        return true;
    };

    if (type == "vision.extract_detections") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        double minScore = 0.0;
        std::string labelStr;
        getDouble(in, "min_score", minScore);
        getString(in, "filter_labels", labelStr);
        const auto allowed = parseLabelFilter(labelStr);
        const json raw = readDetectionsInput(in, f);
        json filtered = json::array();
        for (const auto& det : raw) {
            if (detMatches(det, minScore, allowed)) filtered.push_back(det);
        }
        out["detections"] = VisualData{ValueType::Detections, filtered, f.space};
        out["frame"] = std::move(f);
        return true;
    }

    if (type == "vision.filter_detections") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        double minScore = 0.25;
        std::string labelStr;
        int64_t maxDet = 100;
        getDouble(in, "min_score", minScore);
        getString(in, "filter_labels", labelStr);
        getInt(in, "max_detections", maxDet);
        const size_t limit = static_cast<size_t>(std::clamp<int64_t>(maxDet, 1, 10000));
        const auto allowed = parseLabelFilter(labelStr);
        const json raw = readDetectionsInput(in, f);
        json filtered = json::array();
        for (const auto& det : raw) {
            if (!detMatches(det, minScore, allowed)) continue;
            filtered.push_back(det);
            if (filtered.size() >= limit) break;
        }
        Frame outFrame = f;
        if (!outFrame.annotations.is_object()) outFrame.annotations = json::object();
        outFrame.annotations["detections"] = filtered;
        out["detections"] = VisualData{ValueType::Detections, filtered, f.space};
        out["frame"] = std::move(outFrame);
        return true;
    }

    if (type == "vision.crop_by_detections") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        double padding = 0.1;
        double minScore = 0.0;
        std::string labelStr;
        int64_t maxCrops = 32;
        int64_t minSize = 4;
        getDouble(in, "padding", padding);
        getDouble(in, "min_score", minScore);
        getString(in, "filter_labels", labelStr);
        getInt(in, "max_crops", maxCrops);
        getInt(in, "min_size", minSize);
        padding = std::clamp(padding, 0.0, 2.0);
        const size_t limit = static_cast<size_t>(std::clamp<int64_t>(maxCrops, 1, 256));
        const int minPx = static_cast<int>(std::clamp<int64_t>(minSize, 1, 4096));
        const auto allowed = parseLabelFilter(labelStr);
        const json raw = readDetectionsInput(in, f);

        FrameBatch batch;
        batch.parentSpace = f.space;
        const int imgW = src.cols;
        const int imgH = src.rows;
        for (size_t idx = 0; idx < raw.size() && batch.frames.size() < limit; ++idx) {
            const auto& det = raw[idx];
            if (!detMatches(det, minScore, allowed)) continue;
            if (!det.contains("bbox") || !det["bbox"].is_array() || det["bbox"].size() != 4) continue;
            const auto& b = det["bbox"];
            if (!b[0].is_number() || !b[1].is_number() || !b[2].is_number() || !b[3].is_number()) continue;
            const double b0 = b[0].get<double>();
            const double b1 = b[1].get<double>();
            const double b2 = b[2].get<double>();
            const double b3 = b[3].get<double>();
            // Treat explicit bbox_format == "xyxy" or annotations where b2/b3 are right/bottom corners.
            const std::string bfmt = det.value("bbox_format", std::string());
            const bool isXyxy = (bfmt == "xyxy");
            const double x = b0;
            const double y = b1;
            const double w = isXyxy ? (b2 - b0) : b2;
            const double h = isXyxy ? (b3 - b1) : b3;
            if (w <= 0.0 || h <= 0.0) continue;
            const double padX = w * padding;
            const double padY = h * padding;
            const int x0 = std::clamp(static_cast<int>(std::floor(x - padX)), 0, std::max(0, imgW - 1));
            const int y0 = std::clamp(static_cast<int>(std::floor(y - padY)), 0, std::max(0, imgH - 1));
            const int x1 = std::clamp(static_cast<int>(std::ceil(x + w + padX)), x0 + 1, imgW);
            const int y1 = std::clamp(static_cast<int>(std::ceil(y + h + padY)), y0 + 1, imgH);
            const int cw = x1 - x0;
            const int ch = y1 - y0;
            if (cw < minPx || ch < minPx) continue;

            cv::Mat roi = src(cv::Rect(x0, y0, cw, ch)).clone();
            auto buf = framedag_core::ImageBuffer::fromCvMatCopy(roi, fmt);
            if (buf.empty()) continue;

            Transform2D inv;
            inv.a = 1.0;
            inv.b = 0.0;
            inv.tx = static_cast<double>(x0);
            inv.c = 0.0;
            inv.d = 1.0;
            inv.ty = static_cast<double>(y0);

            CropItemMeta meta;
            meta.detIndex = static_cast<int>(idx);
            meta.detId = det.value("id", std::to_string(idx));
            meta.parentLabel = det.value("label", std::string());
            meta.inverseTransform = inv;
            meta.bboxIsXyxy = isXyxy;

            Frame crop;
            crop.image = std::make_shared<framedag_core::ImageBuffer>(std::move(buf));
            crop.space = makeSpace(cw, ch);
            crop.frameId = f.frameId;
            crop.timestampNs = f.timestampNs;
            crop.streamId = f.streamId;
            crop.name = "crop_" + std::to_string(idx);
            crop.annotations = json{
                {"detections", json::array()},
                {"events", json::array()},
                {"crop_meta",
                 {{"det_index", meta.detIndex},
                  {"det_id", meta.detId},
                  {"parent_label", meta.parentLabel},
                  {"bbox_is_xyxy", meta.bboxIsXyxy},
                  {"offset", json::array({x0, y0})},
                  {"size", json::array({cw, ch})}}},
            };
            batch.frames.push_back(std::move(crop));
            batch.meta.push_back(std::move(meta));
        }

        out["crops"] = std::move(batch);
        out["detections"] = VisualData{ValueType::Detections, raw, f.space};
        out["frame"] = std::move(f);
        return true;
    }

    if (type == "vision.merge_attributes") {
        Frame f;
        cv::Mat src;
        FrameDAGPixelFormat fmt;
        if (!unpackFrame(in, "frame", f, src, fmt, err)) return false;
        auto bit = in.find("batch");
        if (bit == in.end()) {
            err = "vision.merge_attributes requires FrameBatch input 'batch'";
            return false;
        }
        FrameBatch batch;
        if (const auto* fb = std::get_if<FrameBatch>(&bit->second)) {
            batch = *fb;
        } else if (const auto* sf = std::get_if<Frame>(&bit->second)) {
            batch.frames.push_back(*sf);
            batch.parentSpace = sf->space;
        } else {
            err = "vision.merge_attributes input 'batch' is not a FrameBatch";
            return false;
        }

        std::string attrKey = "sub_attributes";
        bool mergeSubDets = true;
        bool replaceLabel = false;
        getString(in, "attribute_key", attrKey);
        if (attrKey.empty()) attrKey = "sub_attributes";
        getBool(in, "merge_sub_detections", mergeSubDets);
        getBool(in, "replace_label", replaceLabel);

        json dets = readDetectionsInput(in, f);
        if (!dets.is_array()) dets = json::array();
        Frame outFrame = f;
        if (!outFrame.annotations.is_object()) outFrame.annotations = json::object();
        if (!outFrame.annotations.contains("events") || !outFrame.annotations["events"].is_array()) {
            outFrame.annotations["events"] = json::array();
        }
        json allSubDets = json::array();

        for (size_t i = 0; i < batch.frames.size(); ++i) {
            const auto& crop = batch.frames[i];
            if (!crop.annotations.is_object()) continue;
            const bool hasMeta = i < batch.meta.size();
            const CropItemMeta meta = hasMeta ? batch.meta[i] : CropItemMeta{};
            const int detIdx = hasMeta ? meta.detIndex : static_cast<int>(i);
            const bool hasParentDet = detIdx >= 0 && static_cast<size_t>(detIdx) < dets.size() &&
                                      dets[static_cast<size_t>(detIdx)].is_object();

            json attr = json::object();
            if (crop.annotations.contains("classifications") && crop.annotations["classifications"].is_array()) {
                attr["classifications"] = crop.annotations["classifications"];
            }
            if (crop.annotations.contains("classification")) {
                attr["classification"] = crop.annotations["classification"];
            }
            if (crop.annotations.contains("attributes") && crop.annotations["attributes"].is_object()) {
                attr["attributes"] = crop.annotations["attributes"];
            }
            if (crop.annotations.contains("label") && crop.annotations["label"].is_string()) {
                attr["label"] = crop.annotations["label"];
            }
            if (crop.annotations.contains("score") && crop.annotations["score"].is_number()) {
                attr["score"] = crop.annotations["score"];
            }
            if (hasParentDet && !attr.empty()) {
                auto& pdet = dets[static_cast<size_t>(detIdx)];
                pdet[attrKey] = attr;
                if (replaceLabel && attr.contains("label") && attr["label"].is_string()) {
                    pdet["label"] = attr["label"];
                }
            }

            if (mergeSubDets && crop.annotations.contains("detections") &&
                crop.annotations["detections"].is_array()) {
                json mappedSubs = json::array();
                for (auto sub : crop.annotations["detections"]) {
                    if (!sub.is_object()) continue;
                    if (sub.contains("bbox") && sub["bbox"].is_array() && sub["bbox"].size() == 4) {
                        const auto& b = sub["bbox"];
                        if (b[0].is_number() && b[1].is_number() && b[2].is_number() && b[3].is_number()) {
                            const bool subXyxy = (sub.value("bbox_format", std::string()) == "xyxy");
                            if (subXyxy) {
                                transformBBox(sub, meta.inverseTransform);
                            } else {
                                sub["bbox"] = json::array({
                                    b[0].get<double>() + meta.inverseTransform.tx,
                                    b[1].get<double>() + meta.inverseTransform.ty,
                                    b[2].get<double>(),
                                    b[3].get<double>(),
                                });
                            }
                        }
                    }
                    sub["parent_det_index"] = detIdx;
                    if (!meta.detId.empty()) sub["parent_det_id"] = meta.detId;
                    mappedSubs.push_back(sub);
                    allSubDets.push_back(std::move(sub));
                }
                if (hasParentDet && !mappedSubs.empty()) {
                    dets[static_cast<size_t>(detIdx)]["sub_detections"] = mappedSubs;
                }
            }

            if (crop.annotations.contains("events") && crop.annotations["events"].is_array()) {
                for (const auto& ev : crop.annotations["events"]) {
                    outFrame.annotations["events"].push_back(ev);
                }
            }
        }

        outFrame.annotations["detections"] = dets;
        if (!allSubDets.empty()) {
            outFrame.annotations["sub_detections"] = allSubDets;
        }
        out["detections"] = VisualData{ValueType::Detections, dets, outFrame.space};
        out["frame"] = std::move(outFrame);
        return true;
    }

    err = "no built-in executor for node type '" + type + "'";
    return false;
}


bool executeAsyncTrigger(CompiledNode& node,
                         const std::unordered_map<std::string, Value>& inputs,
                         std::unordered_map<std::string, Value>& outputs,
                         std::string& err)
{
    Frame frame;
    if (!getFrame(inputs, "frame", frame) || !frame.image) {
        err = "flow.async_trigger requires valid Frame input 'frame'";
        return false;
    }
    if (!node.asyncState) {
        node.asyncState = std::make_shared<AsyncTriggerState>();
    }

    VisualData inDet{ValueType::Detections, json::array(), {}};
    if (auto dit = inputs.find("detections"); dit != inputs.end()) {
        if (const auto* vd = std::get_if<VisualData>(&dit->second)) {
            inDet = *vd;
        }
    } else if (frame.annotations.is_object() && frame.annotations.contains("detections") &&
               frame.annotations["detections"].is_array()) {
        inDet.items = frame.annotations["detections"];
    }

    std::string condition = "interval";
    getString(inputs, "trigger_condition", condition);
    int64_t rawMinInterval = 1000;
    getInt(inputs, "min_interval_ms", rawMinInterval);
    const int64_t minIntervalMs = std::max<int64_t>(0, rawMinInterval);
    int64_t rawTtl = 5000;
    getInt(inputs, "ttl_ms", rawTtl);
    const int64_t ttlMs = std::max<int64_t>(0, rawTtl);
    int64_t rawSimDelay = 0;
    getInt(inputs, "simulate_delay_ms", rawSimDelay);
    const int64_t simDelayMs = std::clamp<int64_t>(rawSimDelay, 0, 60000);
    std::string targetOp;
    getString(inputs, "target_op", targetOp);

    const int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();

    VisualData outDet{ValueType::Detections, json::array(), {}};
    std::string status = "idle";
    bool shouldTrigger = false;
    std::thread oldWorker;

    {
        std::lock_guard<std::mutex> lock(node.asyncState->mutex);
        const bool hasCompleted = node.asyncState->lastCompleteMs > 0;
        const bool cacheValid =
            hasCompleted && (ttlMs == 0 || (nowMs - node.asyncState->lastCompleteMs <= ttlMs));
        if (cacheValid) {
            outDet = node.asyncState->cachedDetections;
        }

        const bool intervalElapsed =
            (node.asyncState->lastTriggerMs == 0) ||
            (nowMs - node.asyncState->lastTriggerMs >= minIntervalMs);
        if (!node.asyncState->inFlight && intervalElapsed) {
            if (condition == "on_detections") {
                shouldTrigger = inDet.items.is_array() && !inDet.items.empty();
            } else {
                shouldTrigger = true;
            }
        }

        if (shouldTrigger) {
            if (node.asyncState->worker.joinable()) {
                oldWorker = std::move(node.asyncState->worker);
            }
            node.asyncState->inFlight = true;
            node.asyncState->lastTriggerMs = nowMs;
            status = "triggered";
        } else if (node.asyncState->inFlight) {
            status = cacheValid ? "cached" : "in_flight";
        } else if (cacheValid) {
            status = "cached";
        } else if (hasCompleted) {
            status = "stale";
        } else {
            status = "idle";
        }
    }

    if (oldWorker.joinable()) {
        oldWorker.join();
    }

    if (shouldTrigger) {
        // Deep-copy frame pixels & annotations for background slow-path execution.
        Frame bgFrame = frame;
        if (frame.image && packedFormat(frame.image->format())) {
            cv::Mat cloned = frameMat(frame).clone();
            bgFrame.image = std::make_shared<framedag_core::ImageBuffer>(
                framedag_core::ImageBuffer::fromCvMatCopy(cloned, frame.image->format()));
        }
        auto state = node.asyncState;
        std::lock_guard<std::mutex> lock(state->mutex);
        state->worker = std::thread([state, bgFrame = std::move(bgFrame), inDet = std::move(inDet),
                                     simDelayMs, targetOp]() mutable {
            if (simDelayMs > 0) {
                int64_t slept = 0;
                while (slept < simDelayMs) {
                    {
                        std::lock_guard<std::mutex> lk(state->mutex);
                        if (state->stopping) return;
                    }
                    const int64_t step = std::min<int64_t>(10, simDelayMs - slept);
                    std::this_thread::sleep_for(std::chrono::milliseconds(step));
                    slept += step;
                }
            }

            VisualData resultDet{ValueType::Detections, json::array(), {}};
            if (!targetOp.empty()) {
                std::unordered_map<std::string, Value> bgIn;
                bgIn["frame"] = bgFrame;
                bgIn["detections"] = inDet;
                std::unordered_map<std::string, Value> bgOut;
                std::string bgErr;
                if (executeBuiltin(targetOp, bgIn, bgOut, bgErr)) {
                    auto dit = bgOut.find("detections");
                    if (dit != bgOut.end()) {
                        if (const auto* vd = std::get_if<VisualData>(&dit->second)) {
                            resultDet = *vd;
                        }
                    } else if (auto fit = bgOut.find("frame"); fit != bgOut.end()) {
                        if (const auto* rf = std::get_if<Frame>(&fit->second)) {
                            if (rf->annotations.is_object() && rf->annotations.contains("detections")) {
                                resultDet.items = rf->annotations["detections"];
                            }
                        }
                    }
                }
            } else {
                resultDet = inDet;
                if (resultDet.items.is_array()) {
                    for (auto& item : resultDet.items) {
                        if (item.is_object()) {
                            item["async_processed"] = true;
                        }
                    }
                }
            }

            const int64_t doneMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count();
            std::lock_guard<std::mutex> lk(state->mutex);
            state->cachedDetections = std::move(resultDet);
            state->lastCompleteMs = doneMs;
            state->inFlight = false;
        });
    }

    outputs["frame"] = std::move(frame);
    outputs["detections"] = std::move(outDet);
    outputs["status"] = status;
    return true;
}


} // namespace framedag_engine::typed_graph::detail
