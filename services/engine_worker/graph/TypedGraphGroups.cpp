// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "TypedGraphInternal.h"

#include <algorithm>
#include <set>

namespace framedag_engine::typed_graph::detail {


// ---------------------------------------------------------------------------
// Node group expansion
//
// A group is a reusable subgraph stored in DAG.top_level.groups:
//   "groups": {
//     "crop_gray": {
//       "name": "Crop & Grayscale",
//       "inputs":  [{"name":"frame","type":"Frame","required":true,"target":"crop:frame"}],
//       "outputs": [{"name":"frame","type":"Frame","source":"gray:frame"}],
//       "nodes": [...], "edges": [...]
//     }
//   }
// Instances use type "group.<name>". Groups are flattened at compile time;
// nested groups are supported and recursive definitions are rejected.
// ---------------------------------------------------------------------------

struct GroupEndpoint {
    std::string node;
    std::string port;
};

struct GroupNodeIface {
    bool isGroup = false;
    std::string flatNode;
    std::unordered_map<std::string, GroupEndpoint> inputs;
    std::unordered_map<std::string, GroupEndpoint> outputs;
};

struct FlatGraph {
    std::vector<json> nodes;
    std::vector<json> edges;
    std::unordered_map<std::string, size_t> nodeIndex;
};

bool splitRef(const std::string& ref, std::string& node, std::string& port)
{
    const size_t colon = ref.find(':');
    if (colon == std::string::npos) {
        node = ref;
        port = "frame";
        return !node.empty();
    }
    node = ref.substr(0, colon);
    port = ref.substr(colon + 1);
    return !node.empty() && !port.empty();
}

bool addFlatNode(FlatGraph& g, json node, std::string& err)
{
    if (!node.is_object() || !node.contains("id") || !node["id"].is_string()) {
        err = "flattened node is missing string id";
        return false;
    }
    const std::string id = node["id"].get<std::string>();
    if (g.nodeIndex.contains(id)) {
        err = "duplicate flattened node id '" + id + "' (check group/node ids)";
        return false;
    }
    g.nodeIndex[id] = g.nodes.size();
    g.nodes.push_back(std::move(node));
    return true;
}

bool applyGroupLiteral(FlatGraph& g,
                       const GroupEndpoint& target,
                       const json& value,
                       std::string& err)
{
    auto it = g.nodeIndex.find(target.node);
    if (it == g.nodeIndex.end()) {
        err = "group input target node '" + target.node + "' not found";
        return false;
    }
    json& node = g.nodes[it->second];
    if (!node.contains("inputs") || !node["inputs"].is_object()) {
        node["inputs"] = json::object();
    }
    node["inputs"][target.port] = value;
    return true;
}

bool resolveLocalEndpoint(const std::unordered_map<std::string, GroupNodeIface>& localIfaces,
                          const std::string& nodeId,
                          const std::string& port,
                          bool inputSide,
                          GroupEndpoint& out,
                          std::string& err)
{
    auto it = localIfaces.find(nodeId);
    if (it == localIfaces.end()) {
        err = "group references unknown internal node '" + nodeId + "'";
        return false;
    }
    const GroupNodeIface& iface = it->second;
    if (!iface.isGroup) {
        out.node = iface.flatNode;
        out.port = port;
        return true;
    }
    const auto& map = inputSide ? iface.inputs : iface.outputs;
    auto pit = map.find(port);
    if (pit == map.end()) {
        err = std::string("group ") + (inputSide ? "input" : "output") +
              " port '" + port + "' is not exposed by nested group";
        return false;
    }
    out = pit->second;
    return true;
}

bool expandGraphBody(const json& nodes,
                     const json& edges,
                     const std::string& prefix,
                     const json& groups,
                     std::vector<std::string> activeGroups,
                     FlatGraph& out,
                     std::unordered_map<std::string, GroupNodeIface>& localIfaces,
                     std::string& err);

bool expandGroupInstance(const std::string& groupName,
                         const std::string& prefix,
                         const json& groups,
                         std::vector<std::string> activeGroups,
                         FlatGraph& out,
                         GroupNodeIface& iface,
                         std::string& err)
{
    if (!groups.is_object() || !groups.contains(groupName) || !groups[groupName].is_object()) {
        err = "node group '" + groupName + "' is not defined";
        return false;
    }
    if (std::find(activeGroups.begin(), activeGroups.end(), groupName) != activeGroups.end()) {
        err = "recursive node group definition detected: " + groupName;
        return false;
    }
    if (activeGroups.size() > 16) {
        err = "node group nesting too deep";
        return false;
    }
    activeGroups.push_back(groupName);
    const json& def = groups[groupName];
    const json defNodes = def.contains("nodes") && def["nodes"].is_array()
                              ? def["nodes"]
                              : json::array();
    const json defEdges = def.contains("edges") && def["edges"].is_array()
                              ? def["edges"]
                              : json::array();
    std::unordered_map<std::string, GroupNodeIface> innerIfaces;
    if (!expandGraphBody(defNodes, defEdges, prefix, groups, activeGroups, out,
                         innerIfaces, err)) {
        return false;
    }

    iface.isGroup = true;
    iface.flatNode.clear();
    iface.inputs.clear();
    iface.outputs.clear();

    const json defInputs = def.contains("inputs") && def["inputs"].is_array()
                               ? def["inputs"]
                               : json::array();
    for (const auto& in : defInputs) {
        if (!in.is_object() || !in.contains("name") || !in["name"].is_string() ||
            !in.contains("target") || !in["target"].is_string()) {
            err = "node group '" + groupName + "' input needs string name and target";
            return false;
        }
        const std::string name = in["name"].get<std::string>();
        std::string targetNode, targetPort;
        if (!splitRef(in["target"].get<std::string>(), targetNode, targetPort)) {
            err = "node group '" + groupName + "' input '" + name + "' has invalid target";
            return false;
        }
        GroupEndpoint ep;
        if (!resolveLocalEndpoint(innerIfaces, targetNode, targetPort, true, ep, err)) {
            err = "node group '" + groupName + "' input '" + name + "': " + err;
            return false;
        }
        if (iface.inputs.contains(name)) {
            err = "node group '" + groupName + "' has duplicate input '" + name + "'";
            return false;
        }
        iface.inputs[name] = std::move(ep);
    }

    const json defOutputs = def.contains("outputs") && def["outputs"].is_array()
                                ? def["outputs"]
                                : json::array();
    for (const auto& outp : defOutputs) {
        if (!outp.is_object() || !outp.contains("name") || !outp["name"].is_string() ||
            !outp.contains("source") || !outp["source"].is_string()) {
            err = "node group '" + groupName + "' output needs string name and source";
            return false;
        }
        const std::string name = outp["name"].get<std::string>();
        std::string srcNode, srcPort;
        if (!splitRef(outp["source"].get<std::string>(), srcNode, srcPort)) {
            err = "node group '" + groupName + "' output '" + name + "' has invalid source";
            return false;
        }
        GroupEndpoint ep;
        if (!resolveLocalEndpoint(innerIfaces, srcNode, srcPort, false, ep, err)) {
            err = "node group '" + groupName + "' output '" + name + "': " + err;
            return false;
        }
        if (iface.outputs.contains(name)) {
            err = "node group '" + groupName + "' has duplicate output '" + name + "'";
            return false;
        }
        iface.outputs[name] = std::move(ep);
    }
    return true;
}

bool expandGraphBody(const json& nodes,
                     const json& edges,
                     const std::string& prefix,
                     const json& groups,
                     std::vector<std::string> activeGroups,
                     FlatGraph& out,
                     std::unordered_map<std::string, GroupNodeIface>& localIfaces,
                     std::string& err)
{
    if (!nodes.is_array()) {
        err = "graph nodes must be an array";
        return false;
    }
    for (const auto& node : nodes) {
        if (!node.is_object() || !node.contains("id") || !node["id"].is_string() ||
            !node.contains("type") || !node["type"].is_string()) {
            err = "every node needs string id and type";
            return false;
        }
        const std::string localId = node["id"].get<std::string>();
        const std::string type = node["type"].get<std::string>();
        if (localIfaces.contains(localId)) {
            err = "duplicate node id in group: " + localId;
            return false;
        }
        if (type.rfind("group.", 0) == 0) {
            const std::string groupName = type.substr(6);
            GroupNodeIface iface;
            if (!expandGroupInstance(groupName, prefix + localId + "/", groups,
                                     activeGroups, out, iface, err)) {
                return false;
            }
            if (node.contains("inputs")) {
                if (!node["inputs"].is_object()) {
                    err = "group node '" + localId + "' inputs must be an object";
                    return false;
                }
                for (const auto& [key, value] : node["inputs"].items()) {
                    auto pit = iface.inputs.find(key);
                    if (pit == iface.inputs.end()) {
                        err = "group node '" + localId + "' has unknown input '" + key + "'";
                        return false;
                    }
                    if (!applyGroupLiteral(out, pit->second, value, err)) return false;
                }
            }
            localIfaces[localId] = std::move(iface);
        } else {
            json flatNode = node;
            const std::string flatId = prefix + localId;
            flatNode["id"] = flatId;
            if (!addFlatNode(out, std::move(flatNode), err)) return false;
            GroupNodeIface iface;
            iface.isGroup = false;
            iface.flatNode = flatId;
            localIfaces[localId] = std::move(iface);
        }
    }

    if (!edges.is_null()) {
        if (!edges.is_array()) {
            err = "graph edges must be an array";
            return false;
        }
        for (const auto& edge : edges) {
            if (!edge.is_object() || !edge.contains("from") || !edge["from"].is_string() ||
                !edge.contains("to") || !edge["to"].is_string()) {
                err = "every edge needs string from and to";
                return false;
            }
            std::string fromNode, fromPort, toNode, toPort;
            if (!splitRef(edge["from"].get<std::string>(), fromNode, fromPort) ||
                !splitRef(edge["to"].get<std::string>(), toNode, toPort)) {
                err = "invalid edge endpoint";
                return false;
            }
            GroupEndpoint src, dst;
            if (!resolveLocalEndpoint(localIfaces, fromNode, fromPort, false, src, err) ||
                !resolveLocalEndpoint(localIfaces, toNode, toPort, true, dst, err)) {
                return false;
            }
            out.edges.push_back(json{{"from", src.node + ":" + src.port},
                                     {"to", dst.node + ":" + dst.port}});
        }
    }
    return true;
}

bool expandGroupsToDag(const json& dag, json& flatDag, std::string& err)
{
    if (!dag.is_object()) {
        err = "DAG must be an object";
        return false;
    }
    if (!dag.contains("groups") || dag["groups"].is_null() ||
        (dag["groups"].is_object() && dag["groups"].empty())) {
        flatDag = dag;
        return true;
    }
    if (!dag["groups"].is_object()) {
        err = "field 'groups' must be an object";
        return false;
    }
    FlatGraph flat;
    std::unordered_map<std::string, GroupNodeIface> topIfaces;
    const json topEdges = dag.contains("edges") ? dag["edges"] : json::array();
    if (!expandGraphBody(dag["nodes"], topEdges, "", dag["groups"], {}, flat, topIfaces, err)) {
        return false;
    }
    flatDag = dag;
    flatDag["nodes"] = std::move(flat.nodes);
    flatDag["edges"] = std::move(flat.edges);
    flatDag.erase("groups");
    return true;
}


} // namespace framedag_engine::typed_graph::detail
