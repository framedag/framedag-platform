// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CONTROL_PLANE_SERVER_H_
#define FRAMEDAG_CONTROL_PLANE_SERVER_H_

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <grpcpp/grpcpp.h>
#include <nlohmann/json.hpp>

#include "ControlPlaneConfig.h"
#include "Gb28181SipServer.h"
#include "JwksClient.h"
#include "Jwt.h"
#include "MetadataStore.h"
#include "PolicyEngine.h"
#include "framedag_worker.grpc.pb.h"

namespace framedag_cp {

struct AuthPrincipal {
    bool authenticated = false;
    std::string subject;
    std::string actorType; // user | oidc | api_key
    std::string role;
    std::vector<std::string> scopes;

    bool hasScope(const std::string& scope) const;
};

class ControlPlaneServer {
public:
    explicit ControlPlaneServer(ControlPlaneConfig cfg);
    ~ControlPlaneServer();

    bool start(std::string& errorOut);
    void stop();

    uint16_t boundHttpPort() const { return m_boundHttpPort; }
    uint16_t boundGrpcPort() const { return m_boundGrpcPort; }
    MetadataStore& store() { return m_store; }
    PolicyEngine& policyEngine() { return m_policyEngine; }
    Gb28181SipServer* gb28181Server() { return m_gbServer.get(); }

private:
    class GrpcControlImpl final : public framedag::worker::FrameDAGControlService::Service {
    public:
        explicit GrpcControlImpl(ControlPlaneServer* owner) : m_owner(owner) {}

        grpc::Status RegisterWorker(grpc::ServerContext* context,
                                    const framedag::worker::WorkerInfo* request,
                                    framedag::common::StatusReply* response) override;

        grpc::Status Heartbeat(grpc::ServerContext* context,
                               const framedag::worker::HeartbeatRequest* request,
                               framedag::common::StatusReply* response) override;

        grpc::Status ReportEvent(grpc::ServerContext* context,
                                 const framedag::common::FrameDAGEvent* request,
                                 framedag::common::StatusReply* response) override;

        grpc::Status ReportStreamStatus(grpc::ServerContext* context,
                                        const framedag::common::StreamStatusEvent* request,
                                        framedag::common::StatusReply* response) override;

    private:
        ControlPlaneServer* m_owner;
    };

    void acceptLoop();
    void policyLoop();
    void reconcileDeployment(const nlohmann::json& dep, bool forcePush = false);
    void fillStreamConfigProto(const nlohmann::json& s,
                               framedag::worker::StreamConfigRequest* out);
    void fillDeploymentInputsProto(const nlohmann::json& source,
                                   framedag::worker::DeployRequest* dreq);
    bool startStreamInternal(const nlohmann::json& streamWithSecrets, std::string& errorOut);
    bool stopStreamInternal(const std::string& streamId, std::string& errorOut);
    nlohmann::json annotateDiscoveredDevice(const nlohmann::json& dev);
    void handleDeviceOfflineCascade(const std::string& deviceId, const std::string& reason);
    void handleConnection(boost::asio::ip::tcp::socket socket);
    void handleWsOverlay(boost::asio::ip::tcp::socket socket,
                         const std::string& deploymentId,
                         const std::string& rawTarget,
                         const std::string& authHeader,
                         const std::string& cookieHeader);

    std::shared_ptr<framedag::worker::FrameDAGWorkerService::Stub> getWorkerStub(
        const std::string& address);
    std::string resolveWorkerAddress(const std::string& workerId);
    std::unordered_map<std::string, std::string> collectModelPaths();

    AuthPrincipal authenticate(const std::string& authHeader,
                               const std::string& queryToken = "");
    std::string issueAccessToken(const std::string& userId,
                                 const std::string& username,
                                 const std::string& role,
                                 const std::vector<std::string>& scopes);
    std::string createRefreshCookie(const std::string& userId, const std::string& familyId = "");
    std::string buildSetRefreshCookie(const std::string& rawToken, int maxAgeSec) const;

    void handleReportEvent(const framedag::common::FrameDAGEvent& ev);
    void notifyLoop();
    void broadcastEvent(const nlohmann::json& event);
    void enqueueNotification(const nlohmann::json& event);

    struct EventWsSubscriber {
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<nlohmann::json> queue;
        bool closed = false;
        std::string deploymentId;
        std::string eventType;
        std::string category;
        std::string minSeverity;
    };

    ControlPlaneConfig m_cfg;
    MetadataStore m_store;
    PolicyEngine m_policyEngine;
    std::unique_ptr<Gb28181SipServer> m_gbServer;
    framedag_auth::Ed25519KeyPair m_jwtKey;
    std::unique_ptr<framedag_auth::JwksClient> m_oidcJwks;

    std::unique_ptr<boost::asio::io_context> m_ioc;
    std::unique_ptr<boost::asio::ip::tcp::acceptor> m_acceptor;
    std::atomic<bool> m_running{false};
    std::thread m_acceptThread;
    std::thread m_policyThread;
    struct ConnectionWorker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex m_connMutex;
    std::vector<ConnectionWorker> m_connWorkers;
    uint16_t m_boundHttpPort = 0;

    std::unique_ptr<GrpcControlImpl> m_grpcImpl;
    std::unique_ptr<grpc::Server> m_grpcServer;
    uint16_t m_boundGrpcPort = 0;

    std::mutex m_stubMutex;
    std::unordered_map<std::string, std::shared_ptr<framedag::worker::FrameDAGWorkerService::Stub>>
        m_workerStubs;

    std::mutex m_gbMutex;
    std::unordered_map<std::string, std::string> m_streamGbCallIds; // streamId -> callId

    std::mutex m_scanMutex;
    std::unordered_map<std::string, nlohmann::json> m_scanSessions; // scanId -> session json

    std::atomic<uint64_t> m_httpRequestsTotal{0};
    std::atomic<uint64_t> m_eventsReceivedTotal{0};
    std::atomic<uint64_t> m_eventsNotifiedTotal{0};
    std::atomic<uint64_t> m_wsClientsActive{0};

    // Asynchronous webhook delivery queue
    std::mutex m_notifyMutex;
    std::condition_variable m_notifyCv;
    std::deque<nlohmann::json> m_notifyQueue;
    std::thread m_notifyThread;

    // Live WebSocket event subscribers
    std::mutex m_eventSubsMutex;
    std::vector<std::shared_ptr<EventWsSubscriber>> m_eventSubscribers;
};

} // namespace framedag_cp

#endif // FRAMEDAG_CONTROL_PLANE_SERVER_H_
