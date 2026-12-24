// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "DagSpec.h"
#include "FramePacket.h"
#include "PluginLoader.h"
#include "TypedGraph.h"
#include "stream/MotionDetector.h"
#include "stream/StreamHub.h"
#include "stream/StreamTypes.h"
#include "framedag_worker.pb.h"

namespace framedag_engine {

struct EventPolicySettings {
    bool autoEmit = true;
    bool includeSnapshot = true;
    bool stateChangeOnly = false;
    bool notify = true;
    double minConfidence = 0.0;
    int64_t minIntervalMs = 1000;
    int maxPayloadItems = 50;
    std::string severity = "info";
    std::string label;
    std::vector<std::string> types; // empty = all derived event types
};

struct EventThrottleState {
    int64_t lastEmitMs = 0;
    std::string lastSignature;
};

// RAII owner for a plugin operator instance. Destroy ordering is tied to the
// NodeInstance lifetime even when init() fails midway through configure().
class PluginOperatorHandle {
public:
    PluginOperatorHandle() = default;
    PluginOperatorHandle(const FrameDAGOperatorDescriptorV1* d, void* h)
        : desc(d), handle(h) {}
    ~PluginOperatorHandle() { reset(); }

    PluginOperatorHandle(const PluginOperatorHandle&) = delete;
    PluginOperatorHandle& operator=(const PluginOperatorHandle&) = delete;

    PluginOperatorHandle(PluginOperatorHandle&& other) noexcept
        : desc(other.desc), handle(other.handle) {
        other.desc = nullptr;
        other.handle = nullptr;
    }
    PluginOperatorHandle& operator=(PluginOperatorHandle&& other) noexcept {
        if (this != &other) {
            reset();
            desc = other.desc;
            handle = other.handle;
            other.desc = nullptr;
            other.handle = nullptr;
        }
        return *this;
    }

    void reset() {
        if (desc && handle && desc->destroy) {
            desc->destroy(handle);
        }
        handle = nullptr;
        desc = nullptr;
    }

    const FrameDAGOperatorDescriptorV1* desc = nullptr;
    void* handle = nullptr;
};

struct NodeInstance {
    std::string id;
    std::string type;
    PluginOperatorHandle op;
    nlohmann::json config;
    EventPolicySettings eventPolicy;
    std::unordered_map<std::string, EventThrottleState> eventThrottle;
    std::mutex mutex;
};

struct OverlaySnapshot {
    uint64_t frameId = 0;
    int64_t timestampMs = 0;
    int width = 0;
    int height = 0;
    double fps = 0.0;
    uint64_t droppedFrames = 0;
    std::vector<uint8_t> jpeg;
    std::string annotationsJson;
    std::string nodeTimingsJson;
    std::string activationState = "ACTIVE";
    std::string activationReason = "always_active";
    bool alertEnabled = true;
    std::vector<framedag::common::FrameDAGEvent> events;
};

using EventCallback = std::function<void(const framedag::common::FrameDAGEvent&)>;

struct StreamBinding {
    std::string name;       // logical input name passed to multi-input operators
    std::string streamId;   // StreamHub stream id (and subscription key)
    bool hasAutoStart = false;
    StreamConfig autoStartCfg;
};

class DagExecutor {
public:
    DagExecutor(std::string deploymentId,
                std::string pipelineId,
                std::string workerId,
                framedag_core::PluginLoader* plugins,
                EventCallback onEvent = {});
    ~DagExecutor();

    void bindStream(StreamHub* hub,
                    const std::string& streamId,
                    const StreamConfig* autoStartCfg = nullptr);
    // Bind multiple StreamHub streams as named inputs. The source loop emits
    // barrier-synchronized multi-input FramePackets (latest frame from each
    // input once all inputs have produced a frame).
    void bindStreams(StreamHub* hub, const std::vector<StreamBinding>& bindings);

    bool init(const std::string& pipelineJson,
              const std::unordered_map<std::string, std::string>& modelPaths,
              std::string& errorOut);
    bool start(std::string& errorOut);
    void stop();

    bool updateNodeConfig(const std::string& nodeId,
                          const std::string& patchJson,
                          std::string& errorOut);

    void setActivation(const ActivationUpdate& upd);

    OverlaySnapshot latestSnapshot() const;
    std::shared_ptr<const OverlaySnapshot> latestSnapshotShared() const;
    bool latestSnapshotIfNewer(uint64_t sinceFrameId,
                               std::shared_ptr<const OverlaySnapshot>& out) const;
    double currentFps() const { return m_fps.load(std::memory_order_acquire); }
    uint64_t executedFrames() const { return m_executedFrames.load(std::memory_order_acquire); }

    static bool debugSingleFrame(const std::string& pipelineJson,
                                 const uint8_t* imageBytes,
                                 size_t imageSize,
                                 const std::unordered_map<std::string, std::string>& modelPaths,
                                 framedag_core::PluginLoader* plugins,
                                 framedag::worker::DebugFrameReply& replyOut);

private:
    static bool isVirtualSourceOrSink(const std::string& type);
    void sourceLoop(std::stop_token st);
    void processLoop(std::stop_token st);
    void executePacket(framedag_core::FramePacket& pkt,
                       std::vector<framedag::common::NodeDebugOutput>* debugOut,
                       std::vector<framedag::common::FrameDAGEvent>* eventsOut);
    void executeTypedPacket(framedag_core::FramePacket& pkt,
                            std::vector<framedag::common::NodeDebugOutput>* debugOut,
                            std::vector<framedag::common::FrameDAGEvent>* eventsOut);

    std::string m_deploymentId;
    std::string m_pipelineId;
    std::string m_workerId;
    framedag_core::PluginLoader* m_plugins;
    EventCallback m_onEvent;

    struct BoundStream {
        std::string name;
        std::string streamId;
        bool hasAutoStart = false;
        StreamConfig autoStartCfg;
        std::shared_ptr<StreamSubscriber> subscriber;
    };

    // m_bindingMutex guards all stream binding/source configuration fields
    // against concurrent access from gRPC activation/config threads.
    mutable std::mutex m_bindingMutex;
    StreamHub* m_streamHub = nullptr;
    std::string m_streamId;
    bool m_hasAutoStartCfg = false;
    StreamConfig m_autoStartCfg;
    std::vector<BoundStream> m_streamInputs;
    void ensureStreamBindingsFromSourceConfig();
    bool enqueuePacket(framedag_core::FramePacket&& pkt, bool dropOldest);
    void flushPreRollToQueue();

    framedag_core::DagSpec m_spec;
    std::unique_ptr<typed_graph::GraphRuntime> m_typedGraph;
    std::string m_lastTypedError;
    std::unordered_map<std::string, std::unique_ptr<NodeInstance>> m_nodes;
    std::string m_sourceType = "source.test_pattern";
    nlohmann::json m_sourceConfig = nlohmann::json::object();
    EventPolicySettings m_pipelineEventPolicy;
    std::string m_pipelineVersion;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_active{true};
    std::atomic<bool> m_alertEnabled{true};
    std::atomic<int> m_targetFps{15};
    std::atomic<double> m_fps{0.0};
    std::atomic<uint64_t> m_droppedFrames{0};
    std::atomic<uint64_t> m_executedFrames{0};

    mutable std::mutex m_actMutex;
    std::string m_activationState = "ACTIVE";
    std::string m_activationReason = "always_active";
    MotionDetector m_motionDetector;

    std::jthread m_sourceThread;
    std::jthread m_processThread;

    // Bounded queue (realtime_stream -> drop_oldest, strict_deterministic -> block_and_preserve)
    std::mutex m_qMutex;
    std::condition_variable m_qNotEmpty;
    std::condition_variable m_qNotFull;
    std::deque<framedag_core::FramePacket> m_queue;
    bool m_flushPreRollRequested = false; // guarded by m_qMutex

    mutable std::mutex m_snapMutex;
    std::shared_ptr<const OverlaySnapshot> m_latest;
};

} // namespace framedag_engine
