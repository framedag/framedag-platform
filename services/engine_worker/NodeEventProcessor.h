// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "Event.h"
#include "FramePacket.h"

namespace framedag_engine {

struct NodeInstance;

struct NodeEventContext {
    std::string deploymentId;
    std::string pipelineId;
    std::string pipelineVersion;
    std::string workerId;
    int64_t packetTs = 0;
    bool alertsOn = true;
};

struct PendingFrameEvent {
    framedag_core::EventEnvelope env;
    bool includeSnapshot = true;
};

// Processes annotations produced by one plugin operator: explicit events and
// derived Event outputs (detection/classification/measurement/...). Appends
// new canonical events to pkt.annotations["events"] and queues outbound events.
void processPluginNodeEvents(NodeInstance& ni,
                             const std::string& nodeId,
                             const std::string& nodeType,
                             const nlohmann::json& beforeAnnotations,
                             framedag_core::FramePacket& pkt,
                             std::vector<PendingFrameEvent>& pending,
                             bool& explicitHadHardExample,
                             int64_t durationUs,
                             const NodeEventContext& ctx);

// Emits system.hard_example when hard_example is set and no explicit event
// covered it for the current frame.
void emitHardExampleFallback(framedag_core::FramePacket& pkt,
                             std::vector<PendingFrameEvent>& pending,
                             bool& explicitHadHardExample,
                             const NodeEventContext& ctx);

} // namespace framedag_engine
