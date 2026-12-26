// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "DagSpec.h"
#include "FramePacket.h"
#include "PluginLoader.h"

namespace framedag_engine::typed_graph {

// Typed image graph value/socket types.
enum class ValueType {
    Frame,
    FrameBatch,
    Mask,
    Detections,
    Classifications,
    Keypoints,
    Polygons,
    EventList,
    Float,
    Int,
    Bool,
    String,
    Enum,
    Color,
    Transform2D,
    Json,
};

const char* typeName(ValueType type);

struct PortSpec {
    std::string name;
    std::string label;
    ValueType type = ValueType::Frame;
    bool required = false;
    bool literal = false;       // literal value accepted when unconnected
    bool variadic = false;      // multiple incoming edges / Frame list
    nlohmann::json defaultValue; // null => no default
    nlohmann::json valueSchema = nlohmann::json::object();
    nlohmann::json ui = nlohmann::json::object();
};

struct NodeDescriptor {
    std::string typeId;
    std::string displayName;
    std::string category;
    std::string runtime = "cpp";
    std::string description;
    std::string spatialEffect = "none"; // none | transform | opaque
    bool plugin = false;
    std::vector<PortSpec> inputs;
    std::vector<PortSpec> outputs;
};

// Built-in typed image nodes (stable descriptor list used by the worker
// capability registry and the graph compiler).
const std::vector<NodeDescriptor>& builtInDescriptors();
const NodeDescriptor* findBuiltInDescriptor(std::string_view typeId);
const NodeDescriptor* findDescriptorForPortLookup(std::string_view typeId);

struct DebugPortResult {
    std::string port;
    std::string type;
    std::vector<uint8_t> previewJpeg;
    std::string summaryJson;
};

struct DebugNodeResult {
    std::string nodeId;
    std::string nodeType;
    int64_t durationUs = 0;
    bool cached = false;
    std::string error;
    std::vector<uint8_t> previewJpeg;
    std::string annotationsJson;
    std::vector<DebugPortResult> ports;
};

struct PluginNodeTrace {
    std::string nodeId;
    std::string nodeType;
    nlohmann::json config;
    nlohmann::json beforeAnnotations;
    nlohmann::json afterAnnotations;
    std::shared_ptr<const framedag_core::ImageBuffer> image;
    int64_t frameId = 0;
    int64_t timestampNs = 0;
    std::string streamId;
    int64_t durationUs = 0;
};

// Node-level memoization cache used exclusively by single-frame debugging.
// Live streaming execution never passes a memo cache.
class DebugMemoCache {
public:
    explicit DebugMemoCache(size_t maxEntries = 64);
    ~DebugMemoCache();
    DebugMemoCache(const DebugMemoCache&) = delete;
    DebugMemoCache& operator=(const DebugMemoCache&) = delete;

    void clear();
    size_t size() const;

    struct Impl;
    Impl* impl() noexcept { return m_impl.get(); }

private:
    std::unique_ptr<Impl> m_impl;
};

// Pull-based typed graph runtime. Existing C++/Python plugin operators are
// bridged as Frame -> Frame plugin nodes.
class GraphRuntime {
public:
    GraphRuntime();
    ~GraphRuntime();
    GraphRuntime(const GraphRuntime&) = delete;
    GraphRuntime& operator=(const GraphRuntime&) = delete;

    bool compile(const nlohmann::json& dag,
                 const std::unordered_map<std::string, std::string>& modelPaths,
                 framedag_core::PluginLoader* plugins,
                 std::string& errorOut);

    // Executes one frame. On success updates packet image/annotations and
    // writes node timings. On failure leaves the packet untouched.
    bool execute(framedag_core::FramePacket& packet,
                 std::vector<DebugNodeResult>* debugOut,
                 std::string& errorOut);
    bool execute(framedag_core::FramePacket& packet,
                 std::vector<DebugNodeResult>* debugOut,
                 std::vector<PluginNodeTrace>* pluginTracesOut,
                 std::string& errorOut);
    bool execute(framedag_core::FramePacket& packet,
                 std::vector<DebugNodeResult>* debugOut,
                 std::vector<PluginNodeTrace>* pluginTracesOut,
                 DebugMemoCache* memoCache,
                 std::string& errorOut);

    bool updateNodeConfig(const std::string& nodeId,
                          const std::string& patchJson,
                          std::string& errorOut);

    bool isCompiled() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace framedag_engine::typed_graph
