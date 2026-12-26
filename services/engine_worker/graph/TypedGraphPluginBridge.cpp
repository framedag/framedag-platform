// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraphInternal.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <filesystem>

namespace framedag_engine::typed_graph::detail {

json buildLiteralConfig(const CompiledNode& node)
{
    json cfg = json::object();
    for (const auto& p : node.desc.inputs) {
        if (p.type == ValueType::Frame || p.type == ValueType::FrameBatch ||
            p.type == ValueType::Mask || p.type == ValueType::Transform2D ||
            p.type == ValueType::Detections || p.type == ValueType::Classifications ||
            p.type == ValueType::Keypoints || p.type == ValueType::Polygons ||
            p.type == ValueType::EventList) {
            continue;
        }
        auto it = node.literals.find(p.name);
        if (it == node.literals.end()) continue;
        json v = valueToJson(it->second);
        if (!v.is_null()) cfg[p.name] = std::move(v);
    }
    return cfg;
}

void resolvePluginModelPath(CompiledNode& node,
                            const std::unordered_map<std::string, std::string>& modelPaths)
{
    if (!node.plugin) return;
    auto idIt = node.literals.find("model_id");
    if (idIt == node.literals.end()) return;
    const auto* mid = std::get_if<std::string>(&idIt->second);
    if (!mid || mid->empty()) return;
    bool hasModelPathPort = false;
    bool modelPathConnected = node.incoming.contains("model_path") &&
                              !node.incoming["model_path"].empty();
    for (const auto& p : node.desc.inputs) {
        if (p.name == "model_path") hasModelPathPort = true;
    }
    if (!hasModelPathPort || modelPathConnected) return;
    auto mp = modelPaths.find(*mid);
    if (mp == modelPaths.end() || mp->second.empty()) return;
    auto litIt = node.literals.find("model_path");
    const auto* curPath =
        litIt == node.literals.end() ? nullptr : std::get_if<std::string>(&litIt->second);
    if (!curPath || curPath->empty()) {
        node.literals["model_path"] = mp->second;
    }
}

bool copyPluginImage(const FrameDAGImageView& view,
                     std::shared_ptr<const framedag_core::ImageBuffer>& out,
                     std::string& err)
{
    if (!view.data || view.width <= 0 || view.height <= 0) {
        err = "plugin returned invalid output image dimensions";
        return false;
    }
    if (!packedFormat(view.format)) {
        err = "plugin returned unsupported output pixel format";
        return false;
    }
    const int expectedCh = framedag_core::ImageBuffer::channelsForFormat(view.format);
    const int64_t rowBytes64 = static_cast<int64_t>(view.width) * expectedCh;
    if (view.channels != expectedCh || view.stride < rowBytes64 || rowBytes64 <= 0 ||
        view.stride > (1 << 30) || view.width > 16384 || view.height > 16384) {
        err = "plugin returned invalid output image layout";
        return false;
    }
    auto copied = framedag_core::ImageBuffer::allocateCpu(view.width, view.height, view.format);
    if (copied.empty()) {
        err = "failed to allocate plugin output image";
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(rowBytes64);
    for (int y = 0; y < view.height; ++y) {
        std::memcpy(copied.data() + static_cast<size_t>(y) * copied.stride(),
                    view.data + static_cast<size_t>(y) * view.stride, rowBytes);
    }
    out = std::make_shared<framedag_core::ImageBuffer>(std::move(copied));
    return true;
}

const Frame* firstFrameInput(const std::unordered_map<std::string, Value>& inputs)
{
    for (const auto& [_, v] : inputs) {
        if (const auto* f = std::get_if<Frame>(&v)) return f;
        if (const auto* fl = std::get_if<FrameList>(&v)) {
            if (!fl->frames.empty()) return &fl->frames.front();
        }
    }
    return nullptr;
}

bool executePluginNode(CompiledNode& node,
                       const std::unordered_map<std::string, Value>& inputs,
                       std::unordered_map<std::string, Value>& outputs,
                       std::string& err)
{
    if (!node.pluginOp || !node.pluginOp->desc || !node.pluginOp->desc->process) {
        err = "plugin operator is not initialized";
        return false;
    }
    PluginOperator* op = node.pluginOp.get();
    const FrameDAGNodeDescriptor* desc = op->desc;

    std::vector<FrameDAGValue> inVals(node.desc.inputs.size());
    std::deque<std::string> annStore;
    std::deque<std::string> strStore;
    std::deque<FrameDAGAudioView> audioStore;
    std::vector<std::vector<FrameDAGFrameInput>> frameLists(node.desc.inputs.size());
    auto appendAudioView = [&](const std::shared_ptr<const framedag_core::AudioFrame>& audio) {
        const FrameDAGAudioView* view = nullptr;
        if (audio && !audio->pcm.empty()) {
            FrameDAGAudioView av{};
            av.data = audio->pcm.data();
            av.sample_count = audio->pcm.size();
            av.sample_rate = audio->sampleRate;
            av.channels = audio->channels;
            av.samples_per_channel = audio->samplesPerChannel();
            av.timestamp_ns = audio->timestampNs;
            av.discontinuity = audio->discontinuity ? 1 : 0;
            audioStore.push_back(av);
            view = &audioStore.back();
        }
        return view;
    };
    for (size_t i = 0; i < node.desc.inputs.size(); ++i) {
        const PortSpec& p = node.desc.inputs[i];
        auto it = inputs.find(p.name);
        if (it == inputs.end()) {
            err = "missing input '" + p.name + "'";
            return false;
        }
        const Value& v = it->second;
        FrameDAGValue& fv = inVals[i];
        switch (p.type) {
            case ValueType::Frame: {
                fv.type = FRAMEDAG_VALUE_FRAME;
                if (const auto* fl = std::get_if<FrameList>(&v)) {
                    auto& list = frameLists[i];
                    list.reserve(fl->frames.size());
                    for (const auto& f : fl->frames) {
                        if (!f.image || f.image->empty()) continue;
                        annStore.push_back(f.annotations.is_object() ? f.annotations.dump() : "{}");
                        FrameDAGFrameInput fi{};
                        fi.name = f.name.empty() ? p.name.c_str() : f.name.c_str();
                        fi.stream_id = f.streamId.c_str();
                        fi.frame_id = static_cast<uint64_t>(std::max<int64_t>(0, f.frameId));
                        fi.timestamp_ns = f.timestampNs;
                        fi.image = f.image->view();
                        fi.annotations_json = annStore.back().c_str();
                        list.push_back(fi);
                        if (!fv.audio) fv.audio = appendAudioView(f.audio);
                    }
                    fv.frames = list.data();
                    fv.frame_count = list.size();
                    if (!list.empty()) {
                        fv.image = list.front().image;
                        fv.annotations_json = list.front().annotations_json;
                        fv.frame_id = list.front().frame_id;
                        fv.timestamp_ns = list.front().timestamp_ns;
                        fv.stream_id = list.front().stream_id;
                    }
                } else if (const auto* f = std::get_if<Frame>(&v)) {
                    if (!f->image || f->image->empty()) {
                        err = "input '" + p.name + "' has an empty Frame";
                        return false;
                    }
                    annStore.push_back(f->annotations.is_object() ? f->annotations.dump() : "{}");
                    fv.image = f->image->view();
                    fv.annotations_json = annStore.back().c_str();
                    fv.audio = appendAudioView(f->audio);
                    fv.frame_id = static_cast<uint64_t>(std::max<int64_t>(0, f->frameId));
                    fv.timestamp_ns = f->timestampNs;
                    fv.stream_id = f->streamId.c_str();
                } else {
                    err = "input '" + p.name + "' is not a Frame";
                    return false;
                }
                break;
            }
            case ValueType::Mask: {
                const auto* m = std::get_if<Mask>(&v);
                if (!m || !m->image || m->image->empty()) {
                    err = "input '" + p.name + "' is not a Mask";
                    return false;
                }
                fv.type = FRAMEDAG_VALUE_MASK;
                fv.image = m->image->view();
                break;
            }
            case ValueType::Float:
                fv.type = FRAMEDAG_VALUE_FLOAT;
                if (const auto* d = std::get_if<double>(&v)) fv.float_value = *d;
                else if (const auto* iv = std::get_if<int64_t>(&v)) fv.float_value = static_cast<double>(*iv);
                else { err = "input '" + p.name + "' is not a Float"; return false; }
                break;
            case ValueType::Int:
                fv.type = FRAMEDAG_VALUE_INT;
                if (const auto* iv = std::get_if<int64_t>(&v)) fv.int_value = *iv;
                else { err = "input '" + p.name + "' is not an Int"; return false; }
                break;
            case ValueType::Bool:
                fv.type = FRAMEDAG_VALUE_BOOL;
                if (const auto* b = std::get_if<bool>(&v)) fv.bool_value = *b ? 1 : 0;
                else { err = "input '" + p.name + "' is not a Bool"; return false; }
                break;
            case ValueType::String:
            case ValueType::Enum:
                fv.type = FRAMEDAG_VALUE_STRING;
                if (const auto* sv = std::get_if<std::string>(&v)) {
                    fv.string_value = sv->c_str();
                } else {
                    err = "input '" + p.name + "' is not a String";
                    return false;
                }
                break;
            case ValueType::Json:
                fv.type = FRAMEDAG_VALUE_JSON;
                if (const auto* jv = std::get_if<json>(&v)) {
                    strStore.push_back(jv->dump());
                    fv.string_value = strStore.back().c_str();
                } else {
                    err = "input '" + p.name + "' is not Json";
                    return false;
                }
                break;
            case ValueType::Color: {
                const auto* c = std::get_if<Color>(&v);
                if (!c) { err = "input '" + p.name + "' is not a Color"; return false; }
                fv.type = FRAMEDAG_VALUE_COLOR;
                fv.color[0] = c->r;
                fv.color[1] = c->g;
                fv.color[2] = c->b;
                fv.color[3] = c->a;
                break;
            }
            case ValueType::Transform2D: {
                const auto* t = std::get_if<Transform2D>(&v);
                if (!t) { err = "input '" + p.name + "' is not Transform2D"; return false; }
                fv.type = FRAMEDAG_VALUE_TRANSFORM2D;
                fv.transform[0] = t->a;
                fv.transform[1] = t->b;
                fv.transform[2] = t->tx;
                fv.transform[3] = t->c;
                fv.transform[4] = t->d;
                fv.transform[5] = t->ty;
                break;
            }
            case ValueType::FrameBatch: {
                const auto* fb = std::get_if<FrameBatch>(&v);
                if (!fb) { err = "input '" + p.name + "' is not a FrameBatch"; return false; }
                fv.type = FRAMEDAG_VALUE_FRAME;
                auto& list = frameLists[i];
                list.reserve(fb->frames.size());
                for (const auto& f : fb->frames) {
                    if (!f.image || f.image->empty()) continue;
                    annStore.push_back(f.annotations.is_object() ? f.annotations.dump() : "{}");
                    FrameDAGFrameInput fi{};
                    fi.name = f.name.empty() ? p.name.c_str() : f.name.c_str();
                    fi.stream_id = f.streamId.c_str();
                    fi.frame_id = static_cast<uint64_t>(std::max<int64_t>(0, f.frameId));
                    fi.timestamp_ns = f.timestampNs;
                    fi.image = f.image->view();
                    fi.annotations_json = annStore.back().c_str();
                    list.push_back(fi);
                }
                fv.frames = list.data();
                fv.frame_count = list.size();
                if (!list.empty()) {
                    fv.image = list.front().image;
                    fv.annotations_json = list.front().annotations_json;
                    fv.frame_id = list.front().frame_id;
                    fv.timestamp_ns = list.front().timestamp_ns;
                    fv.stream_id = list.front().stream_id;
                }
                break;
            }
            case ValueType::Detections:
            case ValueType::Classifications:
            case ValueType::Keypoints:
            case ValueType::Polygons:
            case ValueType::EventList: {
                fv.type = FRAMEDAG_VALUE_JSON;
                if (const auto* vd = std::get_if<VisualData>(&v)) {
                    strStore.push_back(vd->items.dump());
                } else if (const auto* jv = std::get_if<json>(&v)) {
                    strStore.push_back(jv->dump());
                } else {
                    strStore.push_back("[]");
                }
                fv.string_value = strStore.back().c_str();
                break;
            }
        }
    }

    std::vector<FrameDAGValue> outVals(node.desc.outputs.size());
    char errBuf[512] = {};
    int rc = 0;
    {
        std::lock_guard<std::mutex> lock(op->mutex);
        try {
            rc = desc->process(op->handle, inVals.data(), inVals.size(),
                               outVals.data(), outVals.size(), errBuf, sizeof(errBuf));
        } catch (const std::exception& ex) {
            rc = -1;
            std::snprintf(errBuf, sizeof(errBuf), "plugin exception: %s", ex.what());
        } catch (...) {
            rc = -1;
            std::snprintf(errBuf, sizeof(errBuf), "plugin exception: unknown");
        }
    }
    if (rc != 0) {
        if (desc->release_outputs) desc->release_outputs(outVals.data(), outVals.size());
        err = errBuf[0] ? std::string(errBuf) : "plugin operator failed";
        return false;
    }

    const Frame* primary = firstFrameInput(inputs);
    bool ok = true;
    for (size_t i = 0; i < node.desc.outputs.size() && ok; ++i) {
        const PortSpec& spec = node.desc.outputs[i];
        const FrameDAGValue& ov = outVals[i];
        switch (spec.type) {
            case ValueType::Frame: {
                if (!primary || !primary->image || primary->image->empty()) {
                    err = "plugin Frame output '" + spec.name + "' requires a Frame input";
                    ok = false;
                    break;
                }
                Frame out = *primary;
                if (ov.image.data) {
                    std::shared_ptr<const framedag_core::ImageBuffer> img;
                    if (!copyPluginImage(ov.image, img, err)) {
                        ok = false;
                        break;
                    }
                    out.image = img;
                    if (!primary->space || img->width() != primary->space->width ||
                        img->height() != primary->space->height) {
                        out.space = makeSpace(img->width(), img->height());
                    }
                }
                if (ov.annotations_json) {
                    auto parsed = json::parse(ov.annotations_json, nullptr, false);
                    if (!parsed.is_discarded() && parsed.is_object()) {
                        out.annotations = std::move(parsed);
                    }
                }
                outputs[spec.name] = std::move(out);
                break;
            }
            case ValueType::Mask: {
                if (!ov.image.data) {
                    err = "plugin Mask output '" + spec.name + "' has no image";
                    ok = false;
                    break;
                }
                std::shared_ptr<const framedag_core::ImageBuffer> img;
                if (!copyPluginImage(ov.image, img, err)) {
                    ok = false;
                    break;
                }
                Mask m;
                m.image = img;
                if (primary && primary->space && primary->space->width == img->width() &&
                    primary->space->height == img->height()) {
                    m.space = primary->space;
                } else {
                    m.space = makeSpace(img->width(), img->height());
                }
                outputs[spec.name] = std::move(m);
                break;
            }
            case ValueType::Float: outputs[spec.name] = ov.float_value; break;
            case ValueType::Int: outputs[spec.name] = ov.int_value; break;
            case ValueType::Bool: outputs[spec.name] = ov.bool_value != 0; break;
            case ValueType::String:
            case ValueType::Enum:
                outputs[spec.name] = ov.string_value ? std::string(ov.string_value) : std::string();
                break;
            case ValueType::Json: {
                auto parsed = ov.string_value
                                  ? json::parse(ov.string_value, nullptr, false)
                                  : json();
                if (parsed.is_discarded()) {
                    err = "plugin returned invalid JSON on output '" + spec.name + "'";
                    ok = false;
                    break;
                }
                outputs[spec.name] = std::move(parsed);
                break;
            }
            case ValueType::Color: {
                Color c;
                c.r = static_cast<uint8_t>(std::clamp(std::lround(ov.color[0]), 0L, 255L));
                c.g = static_cast<uint8_t>(std::clamp(std::lround(ov.color[1]), 0L, 255L));
                c.b = static_cast<uint8_t>(std::clamp(std::lround(ov.color[2]), 0L, 255L));
                c.a = std::clamp(ov.color[3], 0.0, 1.0);
                outputs[spec.name] = c;
                break;
            }
            case ValueType::Transform2D: {
                Transform2D t;
                t.a = ov.transform[0];
                t.b = ov.transform[1];
                t.tx = ov.transform[2];
                t.c = ov.transform[3];
                t.d = ov.transform[4];
                t.ty = ov.transform[5];
                outputs[spec.name] = t;
                break;
            }
            case ValueType::FrameBatch: {
                FrameBatch fb;
                if (primary) {
                    fb.frames.push_back(*primary);
                    fb.parentSpace = primary->space;
                }
                outputs[spec.name] = std::move(fb);
                break;
            }
            case ValueType::Detections:
            case ValueType::Classifications:
            case ValueType::Keypoints:
            case ValueType::Polygons:
            case ValueType::EventList: {
                json parsed = ov.string_value
                                  ? json::parse(ov.string_value, nullptr, false)
                                  : json::array();
                if (parsed.is_discarded() || !parsed.is_array()) parsed = json::array();
                outputs[spec.name] = VisualData{spec.type, std::move(parsed), primary ? primary->space : nullptr};
                break;
            }
        }
    }
    if (desc->release_outputs) desc->release_outputs(outVals.data(), outVals.size());
    return ok;
}


} // namespace framedag_engine::typed_graph::detail
