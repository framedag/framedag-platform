// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_ENGINE_WORKER_SERVICE_H_
#define FRAMEDAG_ENGINE_WORKER_SERVICE_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>

#include <grpcpp/grpcpp.h>

#include "DagExecutor.h"
#include "PluginLoader.h"
#include "stream/StreamHub.h"
#include "framedag_worker.grpc.pb.h"

namespace framedag_engine {

struct WorkerConfig {
    std::string workerId = "worker-1";
    std::string grpcIp = "127.0.0.1";
    uint16_t grpcPort = 50080;
    std::string controlPlaneAddress;
    std::string pluginDir;
};

class WorkerService final : public framedag::worker::FrameDAGWorkerService::Service {
public:
    explicit WorkerService(WorkerConfig cfg);
    ~WorkerService() override;

    bool init(std::vector<std::string>& pluginErrorsOut);
    void startHeartbeatLoop(uint16_t boundPort);
    void shutdown();

    framedag_core::PluginLoader* plugins() { return &m_plugins; }
    StreamHub* streamHub() { return &m_streamHub; }

    grpc::Status ListOperators(
        grpc::ServerContext* context,
        const framedag::common::Empty* request,
        framedag::worker::ListOperatorsReply* response) override;

    grpc::Status DeployPipeline(
        grpc::ServerContext* context,
        const framedag::worker::DeployRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status StopPipeline(
        grpc::ServerContext* context,
        const framedag::worker::StopDeployRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status UpdateNodeConfig(
        grpc::ServerContext* context,
        const framedag::worker::UpdateNodeConfigRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status DebugSingleFrame(
        grpc::ServerContext* context,
        const framedag::worker::DebugFrameRequest* request,
        framedag::worker::DebugFrameReply* response) override;

    grpc::Status BenchmarkModel(
        grpc::ServerContext* context,
        const framedag::worker::BenchmarkModelRequest* request,
        framedag::worker::BenchmarkModelReply* response) override;

    grpc::Status StreamOverlay(
        grpc::ServerContext* context,
        const framedag::worker::OverlayFrameRequest* request,
        grpc::ServerWriter<framedag::worker::OverlayFrame>* writer) override;

    grpc::Status ProbeStream(
        grpc::ServerContext* context,
        const framedag::worker::ProbeStreamRequest* request,
        framedag::worker::ProbeStreamReply* response) override;

    grpc::Status StartStream(
        grpc::ServerContext* context,
        const framedag::worker::StreamConfigRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status StopStream(
        grpc::ServerContext* context,
        const framedag::worker::StreamIdRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status StreamPreview(
        grpc::ServerContext* context,
        const framedag::worker::StreamIdRequest* request,
        grpc::ServerWriter<framedag::worker::OverlayFrame>* writer) override;

    grpc::Status SetDeploymentActivation(
        grpc::ServerContext* context,
        const framedag::worker::ActivationUpdateRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status ScanDevices(
        grpc::ServerContext* context,
        const framedag::worker::ScanDevicesRequest* request,
        grpc::ServerWriter<framedag::common::DiscoveredDevice>* writer) override;

    grpc::Status ProbeDevice(
        grpc::ServerContext* context,
        const framedag::worker::ProbeDeviceRequest* request,
        framedag::worker::ProbeDeviceReply* response) override;

    grpc::Status ControlDevicePtz(
        grpc::ServerContext* context,
        const framedag::worker::PtzControlRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status DeviceMaintenance(
        grpc::ServerContext* context,
        const framedag::worker::DeviceMaintenanceRequest* request,
        framedag::common::StatusReply* response) override;

    grpc::Status OpenGb28181Receiver(
        grpc::ServerContext* context,
        const framedag::worker::Gb28181ReceiverRequest* request,
        framedag::worker::Gb28181ReceiverReply* response) override;

private:
    void fillOperators(google::protobuf::RepeatedPtrField<framedag::common::OperatorDescriptor>* out) const;
    void reportEventAsync(const framedag::common::FrameDAGEvent& ev);
    void eventSenderLoop(std::stop_token stop);
    void reportStreamStatusAsync(const StreamStatusUpdate& st);
    void heartbeatLoop(std::stop_token st);
    std::shared_ptr<framedag::worker::FrameDAGControlService::Stub> controlStub() const;
    bool hasControlStub() const;

    WorkerConfig m_config;
    framedag_core::PluginLoader m_plugins;
    StreamHub m_streamHub;
    std::chrono::steady_clock::time_point m_startTime;
    uint16_t m_boundPort = 0;

    std::atomic<bool> m_running{true};
    std::mutex m_hbMutex;
    std::condition_variable m_hbCv;
    std::jthread m_hbThread;

    // Asynchronous event/status reporting queues keep ingest/frame loops non-blocking.
    std::mutex m_eventMutex;
    std::condition_variable m_eventCv;
    std::deque<framedag::common::FrameDAGEvent> m_eventQueue;
    std::deque<framedag::common::StreamStatusEvent> m_statusQueue;
    std::jthread m_eventThread;

    mutable std::mutex m_ctrlMutex;
    std::shared_ptr<framedag::worker::FrameDAGControlService::Stub> m_ctrlStub;

    std::mutex m_deployMutex;
    std::unordered_map<std::string, std::shared_ptr<DagExecutor>> m_deployments;
};

} // namespace framedag_engine

#endif // FRAMEDAG_ENGINE_WORKER_SERVICE_H_
