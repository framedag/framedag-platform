// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CORE_DAG_SPEC_H_
#define FRAMEDAG_CORE_DAG_SPEC_H_

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace framedag_core {

struct DagNodeSpec {
    std::string id;
    std::string type;
    nlohmann::json config = nlohmann::json::object();
};

struct DagEdgeSpec {
    std::string fromNode;
    std::string fromPort = "frame";
    std::string toNode;
    std::string toPort = "frame";
};

struct DagSpec {
    std::string schemaVersion = "1.0";
    std::string id;
    std::string name;
    std::string executionMode = "realtime_stream"; // realtime_stream | strict_deterministic
    int queueCapacity = 4;
    std::string version;
    nlohmann::json eventPolicy = nlohmann::json::object();
    std::vector<DagNodeSpec> nodes;
    std::vector<DagEdgeSpec> edges;

    // Populated by validateAndSort():
    std::vector<std::string> topoOrder;
    std::unordered_map<std::string, std::vector<std::string>> predecessors;
    std::unordered_map<std::string, std::size_t> nodeIndex;

    [[nodiscard]] static bool parseAndValidate(std::string_view jsonStr,
                                               DagSpec& outSpec,
                                               std::string& errorOut);
    [[nodiscard]] static bool parseAndValidate(const nlohmann::json& j,
                                               DagSpec& outSpec,
                                               std::string& errorOut);

    const DagNodeSpec* findNode(const std::string& nodeId) const;
};

} // namespace framedag_core

#endif // FRAMEDAG_CORE_DAG_SPEC_H_
