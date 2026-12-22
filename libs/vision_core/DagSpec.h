// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_CORE_DAG_SPEC_H_
#define VISION_CORE_DAG_SPEC_H_

#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace vision_core {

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
    std::vector<DagNodeSpec> nodes;
    std::vector<DagEdgeSpec> edges;

    // Populated by validateAndSort():
    std::vector<std::string> topoOrder;
    std::unordered_map<std::string, std::vector<std::string>> predecessors;

    static bool parseAndValidate(const std::string& jsonStr,
                                 DagSpec& outSpec,
                                 std::string& errorOut);
    static bool parseAndValidate(const nlohmann::json& j,
                                 DagSpec& outSpec,
                                 std::string& errorOut);

    const DagNodeSpec* findNode(const std::string& nodeId) const;
};

} // namespace vision_core

#endif // VISION_CORE_DAG_SPEC_H_
