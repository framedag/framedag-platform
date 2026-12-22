// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_ENGINE_DAG_EXECUTOR_H_
#define VISION_ENGINE_DAG_EXECUTOR_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "DagSpec.h"
#include "FramePacket.h"
#include "PluginLoader.h"
#include "stream/MotionDetector.h"
#include "stream/StreamHub.h"
#include "stream/StreamTypes.h"
#include "vision_worker.pb.h"

namespace vision_engine {

struct NodeInstance {
    std::string id;
    std::string type;
    const VisionOperatorDescriptorV1* desc = nullptr;
    void* handle = nullptr;
    nlohmann::json config;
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
};

using EventCallback = std::function<void(const vision::common::VisionEvent&)>;

class DagExecutor {
public:
    DagExecutor(std::string deploymentId,
                std::string pipelineId,
                std::string workerId,
                vision_core::PluginLoader* plugins,
                EventCallback onEvent = {});
    ~DagExecutor();

    void bindStream(StreamHub* hub,
                    const std::string& streamId,
                    const StreamConfig* autoStartCfg = nullptr);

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
    double currentFps() const { return m_fps.load(std::memory_order_acquire); }
    uint64_t executedFrames() const { return m_executedFrames.load(std::memory_order_acquire); }

    static bool debugSingleFrame(const std::string& pipelineJson,
                                 const uint8_t* imageBytes,
                                 size_t imageSize,
                                 const std::unordered_map<std::string, std::string>& modelPaths,
                                 vision_core::PluginLoader* plugins,
                                 vision::worker::DebugFrameReply& replyOut);

private:
    static bool isVirtualSourceOrSink(const std::string& type);
    void sourceLoop();
    void processLoop();
    void executePacket(vision_core::FramePacket& pkt,
                       std::vector<vision::common::NodeDebugOutput>* debugOut,
                       std::vector<vision::common::VisionEvent>* eventsOut);

    std::string m_deploymentId;
    std::string m_pipelineId;
    std::string m_workerId;
    vision_core::PluginLoader* m_plugins;
    EventCallback m_onEvent;

    StreamHub* m_streamHub = nullptr;
    std::string m_streamId;
    bool m_hasAutoStartCfg = false;
    StreamConfig m_autoStartCfg;
    std::shared_ptr<StreamSubscriber> m_subscriber;

    vision_core::DagSpec m_spec;
    std::unordered_map<std::string, std::unique_ptr<NodeInstance>> m_nodes;
    std::string m_sourceType = "source.test_pattern";
    nlohmann::json m_sourceConfig = nlohmann::json::object();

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

    std::thread m_sourceThread;
    std::thread m_processThread;

    // Bounded queue (realtime_stream -> drop_oldest, strict_deterministic -> block_and_preserve)
    std::mutex m_qMutex;
    std::condition_variable m_qNotEmpty;
    std::condition_variable m_qNotFull;
    std::deque<vision_core::FramePacket> m_queue;

    mutable std::mutex m_snapMutex;
    OverlaySnapshot m_latest;
};

} // namespace vision_engine

#endif // VISION_ENGINE_DAG_EXECUTOR_H_
