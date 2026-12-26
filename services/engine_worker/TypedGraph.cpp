// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraph.h"
#include "graph/TypedGraphInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <regex>
#include <set>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <variant>

#include <opencv2/imgproc.hpp>

#include "ImageBuffer.h"

namespace framedag_engine::typed_graph {

namespace {

using namespace detail;

struct DualHash {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 1099511628211ULL ^ 0x9e3779b97f4a7c15ULL;

    void mix(const void* data, size_t len)
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h1 ^= bytes[i];
            h1 *= 1099511628211ULL;
            h2 ^= static_cast<uint64_t>(bytes[i]) + (h1 >> 32);
            h2 *= 1099511628211ULL;
        }
    }

    void mixStr(std::string_view s)
    {
        const uint64_t sz = static_cast<uint64_t>(s.size());
        mix(&sz, sizeof(sz));
        if (!s.empty()) mix(s.data(), s.size());
    }

    std::string hex() const
    {
        char buf[33];
        std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                      static_cast<unsigned long long>(h1),
                      static_cast<unsigned long long>(h2));
        return std::string(buf, 32);
    }
};

void mixImageBuffer(DualHash& dh, const std::shared_ptr<const framedag_core::ImageBuffer>& img)
{
    if (!img || img->empty()) {
        dh.mixStr("<empty_img>");
        return;
    }
    const int32_t meta[4] = {img->width(), img->height(), static_cast<int32_t>(img->format()),
                             img->channels()};
    dh.mix(meta, sizeof(meta));
    const size_t rowBytes = static_cast<size_t>(img->width()) * static_cast<size_t>(img->channels());
    const uint8_t* base = img->data();
    if (!base) return;
    const size_t stride = img->stride();
    for (int y = 0; y < img->height(); ++y) {
        dh.mix(base + static_cast<size_t>(y) * stride, rowBytes);
    }
}

std::string computeFrameHash(const Frame& f)
{
    DualHash dh;
    dh.mixStr("Frame");
    mixImageBuffer(dh, f.image);
    dh.mixStr(f.annotations.dump());
    dh.mixStr(f.streamId);
    dh.mixStr(f.name);
    return dh.hex();
}

std::string computeValueHash(const Value& v)
{
    DualHash dh;
    if (const auto* f = std::get_if<Frame>(&v)) {
        dh.mixStr("Frame");
        mixImageBuffer(dh, f->image);
        dh.mixStr(f->annotations.dump());
    } else if (const auto* fb = std::get_if<FrameBatch>(&v)) {
        dh.mixStr("FrameBatch");
        const uint64_t n = fb->frames.size();
        dh.mix(&n, sizeof(n));
        for (const auto& f : fb->frames) {
            mixImageBuffer(dh, f.image);
            dh.mixStr(f.annotations.dump());
        }
    } else if (const auto* fl = std::get_if<FrameList>(&v)) {
        dh.mixStr("FrameList");
        const uint64_t n = fl->frames.size();
        dh.mix(&n, sizeof(n));
        for (const auto& f : fl->frames) {
            mixImageBuffer(dh, f.image);
            dh.mixStr(f.annotations.dump());
        }
    } else if (const auto* m = std::get_if<Mask>(&v)) {
        dh.mixStr("Mask");
        mixImageBuffer(dh, m->image);
    } else {
        dh.mixStr("Literal");
        dh.mixStr(valueToJson(v).dump());
    }
    return dh.hex();
}

struct MemoEntry {
    std::unordered_map<std::string, Value> outputs;
    std::optional<PluginNodeTrace> trace;
    uint64_t lastUsedSeq = 0;
};

struct EvalState {
    const Frame* external = nullptr;
    const std::vector<Frame>* externalFrames = nullptr;
    DebugMemoCache* memoCache = nullptr;
    std::unordered_map<std::string, std::unordered_map<std::string, Value>> values;
    std::unordered_map<std::string, std::string> nodeHashes;
    std::unordered_set<std::string> cachedNodes;
    std::unordered_map<std::string, int64_t> timings;
    std::unordered_map<std::string, std::string> errors;
    std::unordered_map<std::string, PluginNodeTrace> traces;
    std::set<std::string> inProgress;
};


} // namespace

struct DebugMemoCache::Impl {
    explicit Impl(size_t cap) : maxEntries(std::max<size_t>(1, cap)) {}

    mutable std::mutex mutex;
    size_t maxEntries = 64;
    uint64_t seq = 0;
    std::unordered_map<std::string, MemoEntry> entries;

    bool lookup(const std::string& key,
                std::unordered_map<std::string, Value>& outputsOut,
                std::optional<PluginNodeTrace>& traceOut)
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = entries.find(key);
        if (it == entries.end()) return false;
        it->second.lastUsedSeq = ++seq;
        outputsOut = it->second.outputs;
        traceOut = it->second.trace;
        return true;
    }

    void store(const std::string& key,
               const std::unordered_map<std::string, Value>& outputs,
               const std::optional<PluginNodeTrace>& trace)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (entries.size() >= maxEntries && !entries.contains(key)) {
            auto victim = entries.begin();
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if (it->second.lastUsedSeq < victim->second.lastUsedSeq) victim = it;
            }
            entries.erase(victim);
        }
        MemoEntry e;
        e.outputs = outputs;
        e.trace = trace;
        e.lastUsedSeq = ++seq;
        entries[key] = std::move(e);
    }
};

DebugMemoCache::DebugMemoCache(size_t maxEntries)
    : m_impl(std::make_unique<Impl>(maxEntries))
{
}

DebugMemoCache::~DebugMemoCache() = default;

void DebugMemoCache::clear()
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->entries.clear();
}

size_t DebugMemoCache::size() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->entries.size();
}

struct GraphRuntime::Impl {
    std::unordered_map<std::string, CompiledNode> nodes;
    std::vector<std::string> topoOrder;
    std::vector<std::string> roots;
    std::string customOperatorDir;
    mutable std::mutex execMutex;

    ~Impl()
    {
        if (!customOperatorDir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(customOperatorDir, ec);
        }
    }

    bool evalNode(const std::string& id, EvalState& state, std::string& err)
    {
        auto vit = state.values.find(id);
        if (vit != state.values.end()) return true;
        auto it = nodes.find(id);
        if (it == nodes.end()) {
            err = "unknown node '" + id + "'";
            return false;
        }
        CompiledNode& node = it->second;
        if (!state.inProgress.insert(id).second) {
            err = "cycle detected at node '" + id + "'";
            return false;
        }
        const auto t0 = std::chrono::steady_clock::now();

        auto fail = [&](std::string message) {
            state.inProgress.erase(id);
            state.errors[id] = message;
            state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
            err = "node '" + id + "' (" + node.desc.typeId + "): " + message;
            return false;
        };

        if (node.source) {
            if (!state.external) return fail("source node has no external frame");
            state.values[id]["frame"] = *state.external;
            FrameList list;
            if (state.externalFrames && !state.externalFrames->empty()) {
                list.frames = *state.externalFrames;
            } else {
                list.frames.push_back(*state.external);
            }
            state.values[id]["frames"] = std::move(list);
            if (state.memoCache) {
                state.nodeHashes[id] = computeFrameHash(*state.external);
            }
            state.inProgress.erase(id);
            state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                    std::chrono::steady_clock::now() - t0)
                                    .count();
            return true;
        }

        std::unordered_map<std::string, Value> inputs;
        std::map<std::string, std::string> inputKeyParts;
        for (const auto& portSpec : node.desc.inputs) {
            auto eit = node.incoming.find(portSpec.name);
            const bool hasIncoming = eit != node.incoming.end() && !eit->second.empty();
            if (hasIncoming) {
                auto fetchValue = [&](const IncomingEdge& edge, Value& v, std::string& hashOut) -> bool {
                    std::string upErr;
                    if (!evalNode(edge.node, state, upErr)) {
                        fail("upstream dependency failed: " + upErr);
                        return false;
                    }
                    auto upNodeIt = nodes.find(edge.node);
                    if (upNodeIt == nodes.end()) {
                        fail("missing upstream node");
                        return false;
                    }
                    const PortSpec* upPort = nullptr;
                    for (const auto& p : upNodeIt->second.desc.outputs) {
                        if (p.name == edge.port) {
                            upPort = &p;
                            break;
                        }
                    }
                    if (!upPort) {
                        fail("missing upstream output port '" + edge.port + "'");
                        return false;
                    }
                    auto uv = state.values.find(edge.node);
                    if (uv == state.values.end()) {
                        fail("upstream produced no values");
                        return false;
                    }
                    auto vIt = uv->second.find(edge.port);
                    if (vIt == uv->second.end()) {
                        fail("upstream output '" + edge.node + ":" + edge.port +
                             "' is unavailable (optional input not connected)");
                        return false;
                    }
                    v = vIt->second;
                    if (state.memoCache) {
                        auto hit = state.nodeHashes.find(edge.node);
                        hashOut = (hit != state.nodeHashes.end() ? hit->second : computeValueHash(v)) +
                                  ":" + edge.port;
                    }
                    if (upPort->type != portSpec.type) {
                        if (upPort->type == ValueType::Int &&
                            portSpec.type == ValueType::Float) {
                            const auto* iv = std::get_if<int64_t>(&v);
                            if (!iv) {
                                fail("expected Int upstream value for widening");
                                return false;
                            }
                            v = static_cast<double>(*iv);
                        } else if (upPort->type == ValueType::Frame &&
                                   portSpec.type == ValueType::FrameBatch) {
                            if (std::holds_alternative<FrameBatch>(v)) {
                                // Already widened by upstream implicit batch mapping.
                            } else if (const auto* fv = std::get_if<Frame>(&v)) {
                                FrameBatch fb;
                                fb.parentSpace = fv->space;
                                fb.frames.push_back(*fv);
                                v = std::move(fb);
                            } else {
                                fail("expected Frame or FrameBatch upstream value for FrameBatch widening");
                                return false;
                            }
                        } else if (upPort->type == ValueType::FrameBatch &&
                                   portSpec.type == ValueType::Frame) {
                            // Keep as FrameBatch for implicit batch mapping below.
                        } else {
                            fail("internal type mismatch on port '" + portSpec.name + "'");
                            return false;
                        }
                    }
                    return true;
                };
                if (portSpec.variadic && portSpec.type == ValueType::Frame) {
                    FrameList list;
                    std::string combinedHash;
                    for (const auto& edge : eit->second) {
                        Value v;
                        std::string eh;
                        if (!fetchValue(edge, v, eh)) return false;
                        if (state.memoCache) combinedHash += eh + ",";
                        if (const auto* f = std::get_if<Frame>(&v)) {
                            list.frames.push_back(*f);
                        } else if (const auto* fl = std::get_if<FrameList>(&v)) {
                            list.frames.insert(list.frames.end(), fl->frames.begin(),
                                               fl->frames.end());
                        } else if (const auto* fb = std::get_if<FrameBatch>(&v)) {
                            if (eit->second.size() == 1) {
                                inputs[portSpec.name] = *fb;
                                list.frames.clear();
                                if (state.memoCache) inputKeyParts[portSpec.name] = combinedHash;
                                break;
                            }
                            list.frames.insert(list.frames.end(), fb->frames.begin(),
                                               fb->frames.end());
                        } else {
                            return fail("variadic Frame input '" + portSpec.name +
                                        "' received a non-Frame value");
                        }
                    }
                    if (!inputs.contains(portSpec.name)) {
                        inputs[portSpec.name] = std::move(list);
                        if (state.memoCache) inputKeyParts[portSpec.name] = std::move(combinedHash);
                    }
                } else {
                    Value v;
                    std::string eh;
                    if (!fetchValue(eit->second.front(), v, eh)) return false;
                    inputs[portSpec.name] = std::move(v);
                    if (state.memoCache) inputKeyParts[portSpec.name] = std::move(eh);
                }
            } else {
                auto lit = node.literals.find(portSpec.name);
                if (lit != node.literals.end()) {
                    inputs[portSpec.name] = lit->second;
                    if (state.memoCache) inputKeyParts[portSpec.name] = "L:" + computeValueHash(lit->second);
                } else if (portSpec.required) {
                    return fail("required input '" + portSpec.name + "' is not connected");
                }
            }
        }

        std::string memoKey;
        const bool memoEligible =
            state.memoCache && !node.sink && node.desc.typeId != "flow.async_trigger";
        if (memoEligible) {
            DualHash kh;
            kh.mixStr(node.desc.typeId);
            kh.mixStr(node.rawInputs.dump());
            for (const auto& [pname, phash] : inputKeyParts) {
                kh.mixStr(pname);
                kh.mixStr(phash);
            }
            memoKey = kh.hex();
            std::unordered_map<std::string, Value> cachedOutputs;
            std::optional<PluginNodeTrace> cachedTrace;
            if (state.memoCache->impl()->lookup(memoKey, cachedOutputs, cachedTrace)) {
                state.values[id] = std::move(cachedOutputs);
                if (cachedTrace.has_value()) {
                    PluginNodeTrace tr = *cachedTrace;
                    tr.nodeId = id;
                    state.traces[id] = std::move(tr);
                }
                state.nodeHashes[id] = memoKey;
                state.cachedNodes.insert(id);
                state.inProgress.erase(id);
                state.timings[id] = std::chrono::duration_cast<std::chrono::microseconds>(
                                        std::chrono::steady_clock::now() - t0)
                                        .count();
                return true;
            }
        }

        std::string batchInputPort;
        for (const auto& portSpec : node.desc.inputs) {
            if (portSpec.type != ValueType::Frame) continue;
            auto iit = inputs.find(portSpec.name);
            if (iit != inputs.end() && std::holds_alternative<FrameBatch>(iit->second)) {
                batchInputPort = portSpec.name;
                break;
            }
        }

        std::unordered_map<std::string, Value> outputs;
        std::string nodeErr;
        bool ok = false;
        bool wasPlugin = false;
        Frame pluginBefore;
        Frame pluginAfter;
        bool hasPluginFrames = false;
        try {
            if (!batchInputPort.empty() && !node.sink) {
                const FrameBatch inBatch = std::get<FrameBatch>(inputs[batchInputPort]);
                FrameBatch outBatch;
                outBatch.parentSpace = inBatch.parentSpace;
                outBatch.meta = inBatch.meta;
                ok = true;
                for (size_t bi = 0; bi < inBatch.frames.size() && ok; ++bi) {
                    auto itemInputs = inputs;
                    itemInputs[batchInputPort] = inBatch.frames[bi];
                    std::unordered_map<std::string, Value> itemOutputs;
                    std::string itemErr;
                    if (node.builtin) {
                        ok = executeBuiltin(node.desc.typeId, itemInputs, itemOutputs, itemErr);
                    } else if (node.plugin) {
                        ok = executePluginNode(node, itemInputs, itemOutputs, itemErr);
                    } else {
                        ok = false;
                        itemErr = "unsupported node execution kind for batch mapping";
                    }
                    if (!ok) {
                        nodeErr = "batch item " + std::to_string(bi) + ": " + itemErr;
                        break;
                    }
                    bool foundFrame = false;
                    auto fit = itemOutputs.find("frame");
                    if (fit != itemOutputs.end()) {
                        if (const auto* f = std::get_if<Frame>(&fit->second)) {
                            outBatch.frames.push_back(*f);
                            foundFrame = true;
                        }
                    }
                    if (!foundFrame) {
                        for (const auto& [_, ov] : itemOutputs) {
                            if (const auto* f = std::get_if<Frame>(&ov)) {
                                outBatch.frames.push_back(*f);
                                foundFrame = true;
                                break;
                            }
                        }
                    }
                    if (!foundFrame) {
                        outBatch.frames.push_back(inBatch.frames[bi]);
                    }
                }
                if (ok) {
                    outputs["frame"] = std::move(outBatch);
                }
            } else if (node.sink) {
                // Virtual sink: pass through Frame.
                auto fit = inputs.find("frame");
                if (fit == inputs.end() || !std::holds_alternative<Frame>(fit->second)) {
                    return fail("sink requires Frame input 'frame'");
                }
                outputs["frame"] = fit->second;
                ok = true;
            } else if (node.desc.typeId == "flow.async_trigger") {
                ok = executeAsyncTrigger(node, inputs, outputs, nodeErr);
            } else if (node.builtin) {
                ok = executeBuiltin(node.desc.typeId, inputs, outputs, nodeErr);
            } else if (node.plugin) {
                wasPlugin = true;
                const Frame* before = firstFrameInput(inputs);
                if (before) {
                    pluginBefore = *before;
                    hasPluginFrames = true;
                }
                ok = executePluginNode(node, inputs, outputs, nodeErr);
                if (ok && hasPluginFrames) {
                    auto fit = outputs.find("frame");
                    if (fit != outputs.end()) {
                        if (const auto* f = std::get_if<Frame>(&fit->second)) pluginAfter = *f;
                    }
                }
            } else {
                return fail("unsupported node execution kind");
            }
        } catch (const std::exception& ex) {
            ok = false;
            nodeErr = std::string("exception: ") + ex.what();
        } catch (...) {
            ok = false;
            nodeErr = "unknown exception";
        }
        state.inProgress.erase(id);
        const int64_t durUs =
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();
        state.timings[id] = durUs;
        if (!ok) {
            if (nodeErr.empty()) nodeErr = "node execution failed";
            state.errors[id] = nodeErr;
            err = "node '" + id + "' (" + node.desc.typeId + "): " + nodeErr;
            return false;
        }
        {
            std::shared_ptr<const framedag_core::AudioFrame> audioFromInput;
            for (const auto& [_, v] : inputs) {
                if (const auto* f = std::get_if<Frame>(&v)) {
                    if (f->audio) { audioFromInput = f->audio; break; }
                } else if (const auto* fl = std::get_if<FrameList>(&v)) {
                    for (const auto& ff : fl->frames) {
                        if (ff.audio) { audioFromInput = ff.audio; break; }
                    }
                    if (audioFromInput) break;
                }
            }
            if (audioFromInput) {
                for (auto& [_, ov] : outputs) {
                    if (auto* f = std::get_if<Frame>(&ov)) {
                        if (!f->audio) f->audio = audioFromInput;
                    } else if (auto* fl = std::get_if<FrameList>(&ov)) {
                        for (auto& ff : fl->frames) {
                            if (!ff.audio) ff.audio = audioFromInput;
                        }
                    }
                }
            }
        }
        std::optional<PluginNodeTrace> savedTrace;
        if (wasPlugin && hasPluginFrames) {
            PluginNodeTrace tr;
            tr.nodeId = id;
            tr.nodeType = node.desc.typeId;
            for (const auto& p : node.desc.inputs) {
                if (p.type == ValueType::Frame || p.type == ValueType::FrameBatch ||
                    p.type == ValueType::Mask) {
                    continue;
                }
                auto it = inputs.find(p.name);
                if (it == inputs.end()) continue;
                json vj = valueToJson(it->second);
                if (!vj.is_null()) tr.config[p.name] = std::move(vj);
            }
            tr.beforeAnnotations = pluginBefore.annotations;
            tr.afterAnnotations = pluginAfter.annotations;
            tr.image = pluginAfter.image ? pluginAfter.image : pluginBefore.image;
            for (const char* key : {"event_policy", "eventPolicy", "emit_events"}) {
                if (node.rawInputs.contains(key)) tr.config[key] = node.rawInputs[key];
            }
            tr.frameId = pluginAfter.frameId;
            tr.timestampNs = pluginAfter.timestampNs;
            tr.streamId = pluginAfter.streamId;
            tr.durationUs = durUs;
            savedTrace = tr;
            state.traces[id] = std::move(tr);
        }
        if (state.memoCache && !memoKey.empty()) {
            state.memoCache->impl()->store(memoKey, outputs, savedTrace);
            state.nodeHashes[id] = std::move(memoKey);
        }
        state.values[id] = std::move(outputs);
        return true;
    }

    void fillDebug(const EvalState& state, std::vector<DebugNodeResult>& out) const
    {
        for (const auto& id : topoOrder) {
            auto tit = state.timings.find(id);
            auto eit = state.errors.find(id);
            if (tit == state.timings.end() && eit == state.errors.end()) continue;
            auto nit = nodes.find(id);
            if (nit == nodes.end()) continue;
            const CompiledNode& node = nit->second;
            DebugNodeResult r;
            r.nodeId = id;
            r.nodeType = node.desc.typeId;
            r.durationUs = tit == state.timings.end() ? 0 : tit->second;
            r.cached = state.cachedNodes.contains(id);
            if (eit != state.errors.end()) r.error = eit->second;
            auto vit = state.values.find(id);
            if (vit != state.values.end()) {
                for (const auto& outPortSpec : node.desc.outputs) {
                    auto vIt = vit->second.find(outPortSpec.name);
                    if (vIt == vit->second.end()) continue;
                    DebugPortResult pr;
                    pr.port = outPortSpec.name;
                    pr.type = typeName(outPortSpec.type);
                    const Value& v = vIt->second;
                    if (const auto* f = std::get_if<Frame>(&v)) {
                        pr.previewJpeg = f->image ? f->image->encodeJpeg(78) : std::vector<uint8_t>{};
                        pr.summaryJson = json{{"kind", "Frame"},
                                              {"width", f->image ? f->image->width() : 0},
                                              {"height", f->image ? f->image->height() : 0},
                                              {"pixelFormat",
                                               f->image ? pixelFormatName(f->image->format())
                                                        : ""},
                                              {"spaceId", f->space ? f->space->id : 0}}
                                               .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                            r.annotationsJson = f->annotations.dump();
                        }
                    } else if (const auto* fb = std::get_if<FrameBatch>(&v)) {
                        if (!fb->frames.empty() && fb->frames[0].image) {
                            pr.previewJpeg = fb->frames[0].image->encodeJpeg(78);
                        }
                        pr.summaryJson = json{{"kind", "FrameBatch"},
                                              {"count", fb->frames.size()}}
                                             .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                            if (!fb->frames.empty()) {
                                r.annotationsJson = fb->frames[0].annotations.dump();
                            }
                        }
                    } else if (const auto* fl = std::get_if<FrameList>(&v)) {
                        if (!fl->frames.empty() && fl->frames[0].image) {
                            pr.previewJpeg = fl->frames[0].image->encodeJpeg(78);
                        } else {
                            pr.previewJpeg = {};
                        }
                        json names = json::array();
                        for (const auto& f : fl->frames) names.push_back(f.name);
                        pr.summaryJson = json{{"kind", "FrameList"}, {"count", fl->frames.size()},
                                              {"names", names}}
                                             .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                            if (!fl->frames.empty()) {
                                r.annotationsJson = fl->frames[0].annotations.dump();
                            }
                        }
                    } else if (const auto* m = std::get_if<Mask>(&v)) {
                        pr.previewJpeg = m->image ? m->image->encodeJpeg(78)
                                                  : std::vector<uint8_t>{};
                        pr.summaryJson = json{{"kind", "Mask"},
                                              {"width", m->image ? m->image->width() : 0},
                                              {"height", m->image ? m->image->height() : 0},
                                              {"spaceId", m->space ? m->space->id : 0}}
                                               .dump();
                        if (r.previewJpeg.empty() && !pr.previewJpeg.empty()) {
                            r.previewJpeg = pr.previewJpeg;
                        }
                    } else if (const auto* vd = std::get_if<VisualData>(&v)) {
                        json preview = json::array();
                        if (vd->items.is_array()) {
                            for (size_t k = 0; k < vd->items.size() && k < 20; ++k) {
                                preview.push_back(vd->items[k]);
                            }
                        }
                        pr.summaryJson = json{{"kind", typeName(vd->kind)},
                                              {"count", vd->items.is_array() ? vd->items.size() : 0},
                                              {"items", std::move(preview)}}
                                             .dump();
                    } else if (const auto* d = std::get_if<double>(&v)) {
                        pr.summaryJson = json{{"kind", "Float"}, {"value", *d}}.dump();
                    } else if (const auto* i = std::get_if<int64_t>(&v)) {
                        pr.summaryJson = json{{"kind", "Int"}, {"value", *i}}.dump();
                    } else if (const auto* b = std::get_if<bool>(&v)) {
                        pr.summaryJson = json{{"kind", "Bool"}, {"value", *b}}.dump();
                    } else if (const auto* s = std::get_if<std::string>(&v)) {
                        pr.summaryJson = json{{"kind", "String"}, {"value", *s}}.dump();
                    } else if (const auto* jv = std::get_if<json>(&v)) {
                        pr.summaryJson = json{{"kind", "Json"}, {"value", *jv}}.dump();
                    } else if (const auto* c = std::get_if<Color>(&v)) {
                        pr.summaryJson = json{{"kind", "Color"}, {"value", colorToJson(*c)}}.dump();
                    } else if (const auto* t = std::get_if<Transform2D>(&v)) {
                        pr.summaryJson = json{{"kind", "Transform2D"},
                                              {"value", transformToJson(*t)}}
                                               .dump();
                    }
                    r.ports.push_back(std::move(pr));
                }
            }
            out.push_back(std::move(r));
        }
    }
};


const char* typeName(ValueType type)
{
    switch (type) {
        case ValueType::Frame: return "Frame";
        case ValueType::FrameBatch: return "FrameBatch";
        case ValueType::Mask: return "Mask";
        case ValueType::Detections: return "Detections";
        case ValueType::Classifications: return "Classifications";
        case ValueType::Keypoints: return "Keypoints";
        case ValueType::Polygons: return "Polygons";
        case ValueType::EventList: return "EventList";
        case ValueType::Float: return "Float";
        case ValueType::Int: return "Int";
        case ValueType::Bool: return "Bool";
        case ValueType::String: return "String";
        case ValueType::Enum: return "Enum";
        case ValueType::Color: return "Color";
        case ValueType::Transform2D: return "Transform2D";
        case ValueType::Json: return "Json";
    }
    return "Unknown";
}

const std::vector<NodeDescriptor>& builtInDescriptors()
{
    static const std::vector<NodeDescriptor> descs = buildDescriptors();
    return descs;
}

const NodeDescriptor* findBuiltInDescriptor(std::string_view typeId)
{
    for (const auto& d : builtInDescriptors()) {
        if (d.typeId == typeId) return &d;
    }
    return nullptr;
}

const NodeDescriptor* findDescriptorForPortLookup(std::string_view typeId)
{
    return findBuiltInDescriptor(typeId);
}



GraphRuntime::GraphRuntime() : m_impl(std::make_unique<Impl>()) {}
GraphRuntime::~GraphRuntime() = default;

bool GraphRuntime::isCompiled() const noexcept
{
    return m_impl && !m_impl->nodes.empty();
}

bool GraphRuntime::compile(const json& dag,
                           const std::unordered_map<std::string, std::string>& modelPaths,
                           framedag_core::PluginLoader* plugins,
                           std::string& errorOut)
{
    auto nextOwner = std::make_unique<Impl>();
    Impl& next = *nextOwner;
    json flattened;
    if (!expandGroupsToDag(dag, flattened, errorOut)) {
        return false;
    }
    framedag_core::DagSpec spec;
    if (!framedag_core::DagSpec::parseAndValidate(flattened, spec, errorOut)) {
        return false;
    }

    // Materialize bundled Python custom operators to a private directory so
    // python.custom_op nodes can load them without any external file sync.
    std::unordered_map<std::string, std::string> bundledCustomOps;
    if (flattened.contains("custom_operators") && flattened["custom_operators"].is_array()) {
        const auto baseDir = std::filesystem::temp_directory_path();
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto dir = baseDir / ("framedag_custom_ops_" + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            errorOut = "failed to create custom operator directory: " + ec.message();
            return false;
        }
        nextOwner->customOperatorDir = dir.string();
        size_t fileIdx = 0;
        for (const auto& item : flattened["custom_operators"]) {
            if (!item.is_object() || !item.contains("name") || !item["name"].is_string() ||
                !item.contains("source") || !item["source"].is_string()) {
                errorOut = "custom_operators entries require string name and source";
                return false;
            }
            const std::string name = item["name"].get<std::string>();
            if (name.empty() || !std::regex_match(name, std::regex("^[A-Za-z_][A-Za-z0-9_.-]{0,63}$"))) {
                errorOut = "invalid custom operator name '" + name + "'";
                return false;
            }
            const auto file = dir / ("custom_op_" + std::to_string(fileIdx++) + ".py");
            std::ofstream ofs(file, std::ios::binary);
            if (!ofs) {
                errorOut = "failed to write custom operator file";
                return false;
            }
            ofs << item["source"].get<std::string>();
            ofs.close();
            if (!ofs) {
                errorOut = "failed to write custom operator file";
                return false;
            }
            bundledCustomOps[name] = item["source"].get<std::string>();
        }
    }

    for (const auto& n : spec.nodes) {
        CompiledNode cn;
        cn.id = n.id;
        cn.rawInputs = n.inputs.is_object() ? n.inputs : json::object();
        if (!bundledCustomOps.empty() && n.type.rfind("python.", 0) == 0 &&
            cn.rawInputs.contains("operator") && cn.rawInputs["operator"].is_string()) {
            const std::string opName = cn.rawInputs["operator"].get<std::string>();
            if (bundledCustomOps.contains(opName)) {
                cn.rawInputs["operator_dir"] = nextOwner->customOperatorDir;
            }
        }

        if (const auto* d = findBuiltInDescriptor(n.type)) {
            cn.desc = *d;
            cn.builtin = true;
            if (n.type.starts_with("source.")) cn.source = true;
            if (n.type == "sink.whip_preview" || n.type == "sink.event") {
                cn.sink = true;
                cn.root = true;
            }
        } else {
            const FrameDAGNodeDescriptor* pd =
                plugins ? plugins->findOperator(n.type) : nullptr;
            if (!pd) {
                errorOut = "unknown node type '" + n.type + "' (node '" + n.id + "')";
                return false;
            }
            if (!descriptorFromPlugin(pd, cn.desc, errorOut)) return false;
            cn.desc.typeId = n.type;
            cn.plugin = true;
            if (n.type.starts_with("sink.")) cn.root = true;
            auto op = std::make_unique<PluginOperator>();
            op->desc = pd;
            op->handle = pd->create ? pd->create(pd) : nullptr;
            if (!op->handle) {
                errorOut = "failed to instantiate plugin operator '" + n.type + "'";
                return false;
            }
            cn.pluginOp = std::move(op);
        }
        next.nodes[cn.id] = std::move(cn);
    }

    // Pre-parse edges (node existence is validated by DagSpec).
    std::vector<std::tuple<std::string, std::string, std::string, std::string>> edgeList;
    for (const auto& e : spec.edges) {
        auto fromIt = next.nodes.find(e.fromNode);
        auto toIt = next.nodes.find(e.toNode);
        if (fromIt == next.nodes.end() || toIt == next.nodes.end()) {
            errorOut = "edge references unknown node";
            return false;
        }
        std::string fromPort = e.fromPort;
        std::string toPort = e.toPort;
        // DagSpec defaults omitted ports to "frame"; for typed nodes with a
        // different first port name we allow the default only when "frame"
        // exists, otherwise fall back to the first declared port.
        bool fromHas = false;
        for (const auto& p : fromIt->second.desc.outputs) {
            if (p.name == fromPort) fromHas = true;
        }
        if (!fromHas && fromIt->second.desc.outputs.size() == 1) {
            fromPort = fromIt->second.desc.outputs.front().name;
        }
        bool toHas = false;
        for (const auto& p : toIt->second.desc.inputs) {
            if (p.name == toPort) toHas = true;
        }
        if (!toHas && toIt->second.desc.inputs.size() == 1) {
            toPort = toIt->second.desc.inputs.front().name;
        }
        if (!fromHas) {
            bool exists = false;
            for (const auto& p : fromIt->second.desc.outputs) {
                if (p.name == fromPort) exists = true;
            }
            if (!exists) {
                errorOut = "edge from node '" + e.fromNode + "' references unknown output port '" +
                           e.fromPort + "'";
                return false;
            }
        }
        if (!toHas) {
            bool exists = false;
            for (const auto& p : toIt->second.desc.inputs) {
                if (p.name == toPort) exists = true;
            }
            if (!exists) {
                errorOut = "edge to node '" + e.toNode + "' references unknown input port '" +
                           e.toPort + "'";
                return false;
            }
        }
        edgeList.emplace_back(e.fromNode, fromPort, e.toNode, toPort);
    }

    // Resolve incoming edges and type-check.
    for (const auto& [fromNode, fromPort, toNode, toPort] : edgeList) {
        auto& target = next.nodes[toNode];
        const auto& source = next.nodes[fromNode];
        const PortSpec* srcPort = nullptr;
        const PortSpec* dstPort = nullptr;
        for (const auto& p : source.desc.outputs) {
            if (p.name == fromPort) srcPort = &p;
        }
        for (const auto& p : target.desc.inputs) {
            if (p.name == toPort) dstPort = &p;
        }
        if (!srcPort || !dstPort) {
            errorOut = "internal port resolution error";
            return false;
        }
        const bool hasExisting = target.incoming.contains(toPort) &&
                                 !target.incoming[toPort].empty();
        if (hasExisting && !dstPort->variadic) {
            errorOut = "input port '" + toNode + ":" + toPort +
                       "' has more than one incoming edge";
            return false;
        }
        if (!canWiden(srcPort->type, dstPort->type)) {
            errorOut = "type mismatch: " + fromNode + ":" + fromPort + " (" + typeName(srcPort->type) +
                       ") cannot connect to " + toNode + ":" + toPort + " (" +
                       typeName(dstPort->type) + ")";
            return false;
        }
        if (dstPort->variadic && srcPort->type != ValueType::Frame &&
            srcPort->type != ValueType::FrameBatch) {
            errorOut = "variadic input '" + toNode + ":" + toPort +
                       "' currently supports Frame/FrameBatch values only";
            return false;
        }
        if (srcPort->variadic && !dstPort->variadic) {
            errorOut = "variadic output " + fromNode + ":" + fromPort +
                       " requires a variadic Frame input";
            return false;
        }
        target.incoming[toPort].push_back(IncomingEdge{fromNode, fromPort});
    }

    // Resolve literals / defaults / required inputs.
    for (auto& [id, node] : next.nodes) {
        std::unordered_set<std::string> inputNames;
        for (const auto& p : node.desc.inputs) inputNames.insert(p.name);
        for (const auto& [key, val] : node.rawInputs.items()) {
            if (node.plugin &&
                (key == "event_policy" || key == "eventPolicy" || key == "emit_events")) {
                continue;
            }
            if (!inputNames.contains(key)) {
                errorOut = "node '" + id + "' (" + node.desc.typeId + ") has unknown input '" +
                           key + "'";
                return false;
            }
        }
        for (const auto& p : node.desc.inputs) {
            if (node.incoming.contains(p.name) && !node.incoming[p.name].empty()) {
                if (node.rawInputs.contains(p.name)) {
                    errorOut = "node '" + id + "' input '" + p.name +
                               "' cannot have both an edge and a literal value";
                    return false;
                }
                continue;
            }
            Value v;
            std::string lerr;
            if (node.rawInputs.contains(p.name)) {
                if (!p.literal) {
                    errorOut = "node '" + id + "' input '" + p.name + "' is not a literal input";
                    return false;
                }
                if (!literalToValue(p, node.rawInputs[p.name], v, lerr)) {
                    errorOut = "node '" + id + "': " + lerr;
                    return false;
                }
                node.literals[p.name] = std::move(v);
            } else if (!p.defaultValue.is_null()) {
                if (!literalToValue(p, p.defaultValue, v, lerr)) {
                    errorOut = "node '" + id + "' default for '" + p.name + "': " + lerr;
                    return false;
                }
                node.literals[p.name] = std::move(v);
            } else if (p.required) {
                errorOut = "node '" + id + "' missing required input '" + p.name + "'";
                return false;
            }
        }
    }
    if (!errorOut.empty()) return false;

    // Plugin instances are configured from their literal/default input values.
    // Dynamic input edges are applied by the adapter when process() sees them.
    for (auto& [id, node] : next.nodes) {
        if (!node.plugin) continue;
        resolvePluginModelPath(node, modelPaths);
        const json cfg = buildLiteralConfig(node);
        const std::string cfgStr = cfg.dump();
        auto* pd = node.pluginOp ? node.pluginOp->desc : nullptr;
        if (pd && pd->configure) {
            char errBuf[512] = {};
            if (pd->configure(node.pluginOp->handle, cfgStr.c_str(), errBuf, sizeof(errBuf)) != 0) {
                errorOut = "failed to configure node '" + id + "' (" + node.desc.typeId + "): " +
                           (errBuf[0] ? std::string(errBuf) : "unknown error");
                return false;
            }
        }
    }

    // Roots: explicit sink.* nodes if present, otherwise graph leaves.
    // Keep topological order so primary output selection is deterministic.
    for (const auto& id : spec.topoOrder) {
        auto nit = next.nodes.find(id);
        if (nit != next.nodes.end() &&
            (nit->second.sink || nit->second.desc.typeId.starts_with("sink."))) {
            next.roots.push_back(id);
        }
    }
    if (next.roots.empty()) {
        std::unordered_set<std::string> hasOutgoing;
        for (const auto& [f, fp, t, tp] : edgeList) hasOutgoing.insert(f);
        for (const auto& id : spec.topoOrder) {
            if (!hasOutgoing.contains(id)) next.roots.push_back(id);
        }
    }
    if (next.roots.empty()) {
        errorOut = "graph has no active output/sink node";
        return false;
    }
    next.topoOrder = spec.topoOrder;

    m_impl = std::move(nextOwner);
    return true;
}

bool GraphRuntime::execute(framedag_core::FramePacket& packet,
                           std::vector<DebugNodeResult>* debugOut,
                           std::string& errorOut)
{
    return execute(packet, debugOut, nullptr, nullptr, errorOut);
}

bool GraphRuntime::execute(framedag_core::FramePacket& packet,
                           std::vector<DebugNodeResult>* debugOut,
                           std::vector<PluginNodeTrace>* pluginTracesOut,
                           std::string& errorOut)
{
    return execute(packet, debugOut, pluginTracesOut, nullptr, errorOut);
}

bool GraphRuntime::execute(framedag_core::FramePacket& packet,
                           std::vector<DebugNodeResult>* debugOut,
                           std::vector<PluginNodeTrace>* pluginTracesOut,
                           DebugMemoCache* memoCache,
                           std::string& errorOut)
{
    std::lock_guard<std::mutex> lock(m_impl->execMutex);
    if (m_impl->nodes.empty()) {
        errorOut = "graph runtime is not compiled";
        return false;
    }
    std::vector<Frame> externalFrames;
    auto addExternal = [&](const framedag_core::ImageBuffer& image,
                           const json& annotations,
                           const std::string& name,
                           const std::string& streamId,
                           uint64_t frameId,
                           int64_t timestampNs,
                           std::shared_ptr<const framedag_core::AudioFrame> audio) {
        Frame f;
        f.image = std::make_shared<framedag_core::ImageBuffer>(image);
        f.annotations = annotations.is_object() ? annotations : json::object();
        f.space = makeSpace(f.image->width(), f.image->height());
        f.name = name.empty() ? "frame" : name;
        f.streamId = streamId;
        f.frameId = static_cast<int64_t>(frameId);
        f.timestampNs = timestampNs;
        f.audio = std::move(audio);
        externalFrames.push_back(std::move(f));
    };
    if (packet.inputs.empty()) {
        addExternal(packet.image, packet.annotations, "frame", packet.streamId,
                    packet.frameId, packet.timestampNs, packet.audio);
    } else {
        for (size_t i = 0; i < packet.inputs.size(); ++i) {
            const auto& fi = packet.inputs[i];
            addExternal(fi.image, fi.annotations, fi.name,
                        fi.streamId.empty() ? packet.streamId : fi.streamId,
                        fi.frameId > 0 ? fi.frameId : packet.frameId,
                        fi.timestampNs != 0 ? fi.timestampNs : packet.timestampNs,
                        i == 0 ? packet.audio
                               : std::shared_ptr<const framedag_core::AudioFrame>());
        }
    }
    if (externalFrames.empty() || !externalFrames.front().image ||
        externalFrames.front().image->empty()) {
        errorOut = "graph input frame is empty";
        return false;
    }

    EvalState state;
    state.external = &externalFrames.front();
    state.externalFrames = &externalFrames;
    state.memoCache = memoCache;
    for (const auto& root : m_impl->roots) {
        std::string e;
        if (!m_impl->evalNode(root, state, e)) {
            errorOut = e;
            if (debugOut) {
                debugOut->clear();
                m_impl->fillDebug(state, *debugOut);
            }
            return false;
        }
    }

    // Select the primary Frame output: last root Frame, else last evaluated
    // node in reverse topological order with a Frame output.
    std::optional<Frame> primary;
    for (auto it = m_impl->roots.rbegin(); it != m_impl->roots.rend(); ++it) {
        auto vit = state.values.find(*it);
        if (vit == state.values.end()) continue;
        for (const auto& p : m_impl->nodes[*it].desc.outputs) {
            if (p.type != ValueType::Frame) continue;
            auto v = vit->second.find(p.name);
            if (v != vit->second.end() && std::holds_alternative<Frame>(v->second)) {
                primary = std::get<Frame>(v->second);
                break;
            }
        }
        if (primary) break;
    }
    if (!primary) {
        for (auto it = m_impl->topoOrder.rbegin(); it != m_impl->topoOrder.rend(); ++it) {
            auto vit = state.values.find(*it);
            if (vit == state.values.end()) continue;
            for (const auto& p : m_impl->nodes[*it].desc.outputs) {
                if (p.type != ValueType::Frame) continue;
                auto v = vit->second.find(p.name);
                if (v != vit->second.end() && std::holds_alternative<Frame>(v->second)) {
                    primary = std::get<Frame>(v->second);
                    break;
                }
            }
            if (primary) break;
        }
    }
    if (!primary || !primary->image || primary->image->empty()) {
        errorOut = "graph produced no Frame output";
        if (debugOut) {
            debugOut->clear();
            m_impl->fillDebug(state, *debugOut);
        }
        return false;
    }

    json timings = json::object();
    for (const auto& id : m_impl->topoOrder) {
        auto t = state.timings.find(id);
        if (t != state.timings.end()) timings[id] = t->second;
    }
    packet.image = *primary->image;
    packet.annotations = primary->annotations;
    if (!packet.annotations.is_object()) packet.annotations = json::object();
    packet.annotations["node_timings_us"] = timings;
    if (!packet.inputs.empty()) {
        packet.inputs[0].image = packet.image;
        packet.inputs[0].annotations = packet.annotations;
    }
    if (debugOut) {
        debugOut->clear();
        m_impl->fillDebug(state, *debugOut);
    }
    if (pluginTracesOut) {
        pluginTracesOut->clear();
        for (const auto& id : m_impl->topoOrder) {
            auto it = state.traces.find(id);
            if (it != state.traces.end()) pluginTracesOut->push_back(it->second);
        }
    }
    return true;
}

bool GraphRuntime::updateNodeConfig(const std::string& nodeId,
                                    const std::string& patchJson,
                                    std::string& errorOut)
{
    std::lock_guard<std::mutex> lock(m_impl->execMutex);
    auto it = m_impl->nodes.find(nodeId);
    if (it == m_impl->nodes.end()) {
        errorOut = "Node not found: " + nodeId;
        return false;
    }
    auto patch = json::parse(patchJson, nullptr, false);
    if (patch.is_discarded() || !patch.is_object()) {
        errorOut = "Invalid patch JSON";
        return false;
    }
    CompiledNode& node = it->second;
    // Validate all patched inputs first.
    std::unordered_map<std::string, Value> updates;
    for (const auto& [key, value] : patch.items()) {
        const PortSpec* portSpec = nullptr;
        for (const auto& p : node.desc.inputs) {
            if (p.name == key) portSpec = &p;
        }
        if (!portSpec) {
            errorOut = "Unknown input '" + key + "' on node '" + nodeId + "'";
            return false;
        }
        if (node.incoming.contains(key) && !node.incoming[key].empty()) {
            errorOut = "Input '" + key + "' is connected by an edge and cannot be hot-updated";
            return false;
        }
        if (!portSpec->literal) {
            errorOut = "Input '" + key + "' is not a literal input";
            return false;
        }
        Value v;
        std::string lerr;
        if (!literalToValue(*portSpec, value, v, lerr)) {
            errorOut = lerr;
            return false;
        }
        updates[key] = std::move(v);
    }
    if (updates.empty()) return true;

    auto oldLiterals = node.literals;
    for (auto& [k, v] : updates) node.literals[k] = v;

    if (node.plugin) {
        if (!node.pluginOp || !node.pluginOp->desc) {
            node.literals = std::move(oldLiterals);
            errorOut = "Plugin node is not initialized";
            return false;
        }
        const json cfg = buildLiteralConfig(node);
        const std::string cfgStr = cfg.dump();
        char errBuf[512] = {};
        const auto* desc = node.pluginOp->desc;
        int rc = -1;
        if (desc->hot_update) {
            rc = desc->hot_update(node.pluginOp->handle, cfgStr.c_str(), errBuf, sizeof(errBuf));
        } else if (desc->configure) {
            rc = desc->configure(node.pluginOp->handle, cfgStr.c_str(), errBuf, sizeof(errBuf));
        }
        if (rc != 0) {
            node.literals = std::move(oldLiterals);
            errorOut = errBuf[0] ? std::string(errBuf) : "hot_update failed";
            return false;
        }
        return true;
    }
    return true;
}

} // namespace framedag_engine::typed_graph
