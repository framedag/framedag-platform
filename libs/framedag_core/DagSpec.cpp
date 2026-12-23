// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "DagSpec.h"

#include <queue>
#include <unordered_set>

namespace framedag_core {

namespace {

using json = nlohmann::json;

void splitEndpoint(const std::string& ep, std::string& nodeOut, std::string& portOut)
{
    const size_t colon = ep.find(':');
    if (colon == std::string::npos) {
        nodeOut = ep;
        portOut = "frame";
    } else {
        nodeOut = ep.substr(0, colon);
        portOut = ep.substr(colon + 1);
        if (portOut.empty()) portOut = "frame";
    }
}

} // namespace

const DagNodeSpec* DagSpec::findNode(const std::string& nodeId) const
{
    for (const auto& n : nodes) {
        if (n.id == nodeId) return &n;
    }
    return nullptr;
}

bool DagSpec::parseAndValidate(const std::string& jsonStr,
                               DagSpec& outSpec,
                               std::string& errorOut)
{
    auto parsed = json::parse(jsonStr, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        errorOut = "Invalid DAG JSON object";
        return false;
    }
    return parseAndValidate(parsed, outSpec, errorOut);
}

bool DagSpec::parseAndValidate(const json& j, DagSpec& outSpec, std::string& errorOut)
{
    DagSpec spec;
    spec.schemaVersion = j.value("schema_version", "1.0");
    spec.id = j.value("id", "");
    spec.name = j.value("name", "");
    spec.executionMode = j.value("execution_mode", "realtime_stream");
    if (spec.executionMode != "realtime_stream" && spec.executionMode != "strict_deterministic") {
        errorOut = "execution_mode must be 'realtime_stream' or 'strict_deterministic'";
        return false;
    }
    spec.version = j.value("version", "");
    if (j.contains("event_policy") && j["event_policy"].is_object()) {
        spec.eventPolicy = j["event_policy"];
    } else if (j.contains("eventPolicy") && j["eventPolicy"].is_object()) {
        spec.eventPolicy = j["eventPolicy"];
    }
    spec.queueCapacity = j.value("queue_capacity", 4);
    if (spec.queueCapacity < 1) spec.queueCapacity = 1;
    if (spec.queueCapacity > 256) spec.queueCapacity = 256;

    if (!j.contains("nodes") || !j["nodes"].is_array() || j["nodes"].empty()) {
        errorOut = "DAG must contain a non-empty 'nodes' array";
        return false;
    }

    std::unordered_set<std::string> nodeIds;
    for (const auto& nj : j["nodes"]) {
        if (!nj.is_object()) {
            errorOut = "Each node must be an object";
            return false;
        }
        DagNodeSpec node;
        node.id = nj.value("id", "");
        node.type = nj.value("type", "");
        if (node.id.empty() || node.type.empty()) {
            errorOut = "Each node requires non-empty 'id' and 'type'";
            return false;
        }
        if (!nodeIds.insert(node.id).second) {
            errorOut = "Duplicate node id: " + node.id;
            return false;
        }
        if (nj.contains("config") && nj["config"].is_object()) {
            node.config = nj["config"];
        }
        spec.nodes.push_back(std::move(node));
    }

    std::unordered_map<std::string, int> indegree;
    std::unordered_map<std::string, std::vector<std::string>> adj;
    for (const auto& n : spec.nodes) {
        indegree[n.id] = 0;
        spec.predecessors[n.id] = {};
    }

    if (j.contains("edges") && j["edges"].is_array()) {
        for (const auto& ej : j["edges"]) {
            if (!ej.is_object()) {
                errorOut = "Each edge must be an object";
                return false;
            }
            DagEdgeSpec edge;
            splitEndpoint(ej.value("from", ""), edge.fromNode, edge.fromPort);
            splitEndpoint(ej.value("to", ""), edge.toNode, edge.toPort);
            if (!nodeIds.count(edge.fromNode)) {
                errorOut = "Edge references unknown source node: " + edge.fromNode;
                return false;
            }
            if (!nodeIds.count(edge.toNode)) {
                errorOut = "Edge references unknown target node: " + edge.toNode;
                return false;
            }
            if (edge.fromNode == edge.toNode) {
                errorOut = "Self-loop detected on node: " + edge.fromNode;
                return false;
            }
            adj[edge.fromNode].push_back(edge.toNode);
            spec.predecessors[edge.toNode].push_back(edge.fromNode);
            indegree[edge.toNode] += 1;
            spec.edges.push_back(std::move(edge));
        }
    }

    // Kahn's algorithm for cycle detection & deterministic topological sort
    std::queue<std::string> q;
    for (const auto& n : spec.nodes) {
        if (indegree[n.id] == 0) {
            q.push(n.id);
        }
    }
    while (!q.empty()) {
        const std::string cur = q.front();
        q.pop();
        spec.topoOrder.push_back(cur);
        for (const auto& nxt : adj[cur]) {
            if (--indegree[nxt] == 0) {
                q.push(nxt);
            }
        }
    }

    if (spec.topoOrder.size() != spec.nodes.size()) {
        errorOut = "DAG contains a cycle";
        return false;
    }

    outSpec = std::move(spec);
    return true;
}

} // namespace framedag_core
