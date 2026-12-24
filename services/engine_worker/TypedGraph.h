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
    Mask,
    Float,
    Int,
    Bool,
    String,
    Enum,
    Color,
    Transform2D,
};

const char* typeName(ValueType type);

struct PortSpec {
    std::string name;
    std::string label;
    ValueType type = ValueType::Frame;
    bool required = false;
    bool literal = false;       // literal value accepted when unconnected
    nlohmann::json defaultValue; // null => no default
    nlohmann::json valueSchema = nlohmann::json::object();
    nlohmann::json ui = nlohmann::json::object();
};

struct NodeDescriptor {
    std::string typeId;
    std::string version = "1.0.0";
    std::string displayName;
    std::string category;
    std::string runtime = "cpp";
    std::string description;
    std::string spatialEffect = "none"; // none | transform | opaque
    bool legacy = false;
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
    std::string error;
    std::vector<uint8_t> previewJpeg;
    std::string annotationsJson;
    std::vector<DebugPortResult> ports;
};

// Pull-based typed graph runtime used for pipeline schema_version "2.0".
// Existing v1 operators are bridged as Frame -> Frame legacy nodes.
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

    bool updateNodeConfig(const std::string& nodeId,
                          const std::string& patchJson,
                          std::string& errorOut);

    bool isCompiled() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace framedag_engine::typed_graph
