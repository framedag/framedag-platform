// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "DagSpec.h"

#include <algorithm>
#include <queue>
#include <unordered_set>

namespace framedag_core {

namespace {

using json = nlohmann::json;

struct Endpoint {
    std::string node;
    std::string port = "frame";
};

Endpoint splitEndpoint(std::string_view ep)
{
    const size_t colon = ep.find(':');
    if (colon == std::string_view::npos) {
        return {std::string(ep), "frame"};
    }
    std::string port(ep.substr(colon + 1));
    if (port.empty()) port = "frame";
    return {std::string(ep.substr(0, colon)), std::move(port)};
}

bool readString(const json& obj,
                const char* key,
                std::string& out,
                std::string& errorOut,
                bool required = false)
{
    if (!obj.contains(key)) {
        if (required) {
            errorOut = std::string("missing required field '") + key + "'";
            return false;
        }
        return true;
    }
    if (!obj[key].is_string()) {
        errorOut = std::string("field '") + key + "' must be a string";
        return false;
    }
    out = obj[key].get<std::string>();
    return true;
}

bool readInt(const json& obj,
             const char* key,
             int& out,
             std::string& errorOut)
{
    if (!obj.contains(key)) return true;
    if (!obj[key].is_number_integer()) {
        errorOut = std::string("field '") + key + "' must be an integer";
        return false;
    }
    const auto v = obj[key].get<int64_t>();
    if (v < 1 || v > 256) {
        out = static_cast<int>(std::clamp<int64_t>(v, 1, 256));
    } else {
        out = static_cast<int>(v);
    }
    return true;
}

} // namespace

const DagNodeSpec* DagSpec::findNode(const std::string& nodeId) const
{
    if (!nodeIndex.empty()) {
        auto it = nodeIndex.find(nodeId);
        if (it == nodeIndex.end() || it->second >= nodes.size()) return nullptr;
        return &nodes[it->second];
    }
    for (const auto& n : nodes) {
        if (n.id == nodeId) return &n;
    }
    return nullptr;
}

bool DagSpec::parseAndValidate(std::string_view jsonStr,
                               DagSpec& outSpec,
                               std::string& errorOut)
{
    auto parsed = json::parse(jsonStr.begin(), jsonStr.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        errorOut = "Invalid DAG JSON object";
        return false;
    }
    return parseAndValidate(parsed, outSpec, errorOut);
}

bool DagSpec::parseAndValidate(const json& j, DagSpec& outSpec, std::string& errorOut)
{
    DagSpec spec;
    if (!readString(j, "schema_version", spec.schemaVersion, errorOut) ||
        !readString(j, "id", spec.id, errorOut) ||
        !readString(j, "name", spec.name, errorOut) ||
        !readString(j, "execution_mode", spec.executionMode, errorOut) ||
        !readString(j, "version", spec.version, errorOut)) {
        return false;
    }
    if (spec.schemaVersion.empty()) spec.schemaVersion = "1.0";
    if (spec.executionMode.empty()) spec.executionMode = "realtime_stream";
    if (spec.executionMode != "realtime_stream" && spec.executionMode != "strict_deterministic") {
        errorOut = "execution_mode must be 'realtime_stream' or 'strict_deterministic'";
        return false;
    }
    if (j.contains("event_policy")) {
        if (!j["event_policy"].is_object()) {
            errorOut = "field 'event_policy' must be an object";
            return false;
        }
        spec.eventPolicy = j["event_policy"];
    } else if (j.contains("eventPolicy")) {
        if (!j["eventPolicy"].is_object()) {
            errorOut = "field 'eventPolicy' must be an object";
            return false;
        }
        spec.eventPolicy = j["eventPolicy"];
    }
    if (!readInt(j, "queue_capacity", spec.queueCapacity, errorOut)) {
        return false;
    }

    if (!j.contains("nodes") || !j["nodes"].is_array() || j["nodes"].empty()) {
        errorOut = "DAG must contain a non-empty 'nodes' array";
        return false;
    }

    std::unordered_map<std::string, size_t> nodeIndex;
    for (const auto& nj : j["nodes"]) {
        if (!nj.is_object()) {
            errorOut = "Each node must be an object";
            return false;
        }
        DagNodeSpec node;
        if (!readString(nj, "id", node.id, errorOut, true) ||
            !readString(nj, "type", node.type, errorOut, true) ||
            !readString(nj, "version", node.version, errorOut)) {
            return false;
        }
        if (node.id.empty() || node.type.empty()) {
            errorOut = "Each node requires non-empty 'id' and 'type'";
            return false;
        }
        if (nodeIndex.contains(node.id)) {
            errorOut = "Duplicate node id: " + node.id;
            return false;
        }
        if (nj.contains("config") && !nj["config"].is_null()) {
            if (!nj["config"].is_object()) {
                errorOut = "Node '" + node.id + "' config must be an object";
                return false;
            }
            node.config = nj["config"];
        }
        if (nj.contains("inputs") && !nj["inputs"].is_null()) {
            if (!nj["inputs"].is_object()) {
                errorOut = "Node '" + node.id + "' inputs must be an object";
                return false;
            }
            node.inputs = nj["inputs"];
        }
        nodeIndex[node.id] = spec.nodes.size();
        spec.nodes.push_back(std::move(node));
    }

    std::vector<int> indegree(spec.nodes.size(), 0);
    std::vector<std::vector<size_t>> adjacency(spec.nodes.size());
    spec.predecessors.reserve(spec.nodes.size());
    for (const auto& n : spec.nodes) {
        spec.predecessors[n.id] = {};
    }

    if (j.contains("edges")) {
        if (!j["edges"].is_array()) {
            errorOut = "field 'edges' must be an array";
            return false;
        }
        for (const auto& ej : j["edges"]) {
            if (!ej.is_object()) {
                errorOut = "Each edge must be an object";
                return false;
            }
            std::string fromStr;
            std::string toStr;
            if (!readString(ej, "from", fromStr, errorOut, true) ||
                !readString(ej, "to", toStr, errorOut, true)) {
                return false;
            }
            DagEdgeSpec edge;
            auto from = splitEndpoint(fromStr);
            auto to = splitEndpoint(toStr);
            edge.fromNode = std::move(from.node);
            edge.fromPort = std::move(from.port);
            edge.toNode = std::move(to.node);
            edge.toPort = std::move(to.port);

            auto fromIt = nodeIndex.find(edge.fromNode);
            if (fromIt == nodeIndex.end()) {
                errorOut = "Edge references unknown source node: " + edge.fromNode;
                return false;
            }
            auto toIt = nodeIndex.find(edge.toNode);
            if (toIt == nodeIndex.end()) {
                errorOut = "Edge references unknown target node: " + edge.toNode;
                return false;
            }
            if (edge.fromNode == edge.toNode) {
                errorOut = "Self-loop detected on node: " + edge.fromNode;
                return false;
            }
            adjacency[fromIt->second].push_back(toIt->second);
            spec.predecessors[edge.toNode].push_back(edge.fromNode);
            indegree[toIt->second] += 1;
            spec.edges.push_back(std::move(edge));
        }
    }

    // Kahn's algorithm for cycle detection & deterministic topological sort.
    std::queue<size_t> q;
    for (size_t i = 0; i < spec.nodes.size(); ++i) {
        if (indegree[i] == 0) q.push(i);
    }
    while (!q.empty()) {
        const size_t cur = q.front();
        q.pop();
        spec.topoOrder.push_back(spec.nodes[cur].id);
        for (size_t nxt : adjacency[cur]) {
            if (--indegree[nxt] == 0) q.push(nxt);
        }
    }

    if (spec.topoOrder.size() != spec.nodes.size()) {
        errorOut = "DAG contains a cycle";
        return false;
    }

    spec.nodeIndex = std::move(nodeIndex);
    outSpec = std::move(spec);
    return true;
}

} // namespace framedag_core
