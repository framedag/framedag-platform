// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_ENGINE_WORKER_SERVICE_H_
#define VISION_ENGINE_WORKER_SERVICE_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include <grpcpp/grpcpp.h>

#include "DagExecutor.h"
#include "PluginLoader.h"
#include "vision_worker.grpc.pb.h"

namespace vision_engine {

struct WorkerConfig {
    std::string workerId = "worker-1";
    std::string grpcIp = "127.0.0.1";
    uint16_t grpcPort = 50080;
    std::string controlPlaneAddress;
    std::string pluginDir;
};

class WorkerService final : public vision::worker::VisionWorkerService::Service {
public:
    explicit WorkerService(WorkerConfig cfg);
    ~WorkerService() override;

    bool init(std::vector<std::string>& pluginErrorsOut);
    void startHeartbeatLoop(uint16_t boundPort);
    void shutdown();

    vision_core::PluginLoader* plugins() { return &m_plugins; }

    grpc::Status ListOperators(
        grpc::ServerContext* context,
        const vision::common::Empty* request,
        vision::worker::ListOperatorsReply* response) override;

    grpc::Status DeployPipeline(
        grpc::ServerContext* context,
        const vision::worker::DeployRequest* request,
        vision::common::StatusReply* response) override;

    grpc::Status StopPipeline(
        grpc::ServerContext* context,
        const vision::worker::StopDeployRequest* request,
        vision::common::StatusReply* response) override;

    grpc::Status UpdateNodeConfig(
        grpc::ServerContext* context,
        const vision::worker::UpdateNodeConfigRequest* request,
        vision::common::StatusReply* response) override;

    grpc::Status DebugSingleFrame(
        grpc::ServerContext* context,
        const vision::worker::DebugFrameRequest* request,
        vision::worker::DebugFrameReply* response) override;

    grpc::Status BenchmarkModel(
        grpc::ServerContext* context,
        const vision::worker::BenchmarkModelRequest* request,
        vision::worker::BenchmarkModelReply* response) override;

    grpc::Status StreamOverlay(
        grpc::ServerContext* context,
        const vision::worker::OverlayFrameRequest* request,
        grpc::ServerWriter<vision::worker::OverlayFrame>* writer) override;

private:
    void fillOperators(google::protobuf::RepeatedPtrField<vision::common::OperatorDescriptor>* out) const;
    void reportEventAsync(const vision::common::VisionEvent& ev);

    WorkerConfig m_config;
    vision_core::PluginLoader m_plugins;
    std::chrono::steady_clock::time_point m_startTime;
    uint16_t m_boundPort = 0;

    std::atomic<bool> m_running{true};
    std::thread m_hbThread;

    std::mutex m_ctrlMutex;
    std::unique_ptr<vision::worker::VisionControlService::Stub> m_ctrlStub;

    std::mutex m_deployMutex;
    std::unordered_map<std::string, std::shared_ptr<DagExecutor>> m_deployments;
};

} // namespace vision_engine

#endif // VISION_ENGINE_WORKER_SERVICE_H_
