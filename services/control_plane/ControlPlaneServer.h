// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <sys/types.h>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/http.hpp>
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

using QueryMap = std::unordered_map<std::string, std::string>;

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

    struct FramedagRuntimeConfig {
        bool enabled = false;
        std::string managementUrl;
        std::string apiKey;
        int requestTimeoutMs = 10000;
        int64_t updatedAtMs = 0;
        std::string updatedBy;
        int64_t apiKeyUpdatedAtMs = 0;
    };
    struct FramedagConnectionStatus {
        bool reachable = false;
        int64_t lastCheckAtMs = 0;
        std::string lastError;
        std::string version;
    };

    void acceptLoop(std::stop_token stopToken);
    void policyLoop(std::stop_token stopToken);
    void trainingMonitorLoop(std::stop_token stopToken);
    void evaluationLoop(std::stop_token stopToken);
    void runEvaluation(const std::string& evalId);
    std::string trainerBinaryPath(const std::string& requestedRuntime = {});
    void syncEnvPacks();
    bool syncPackEnvironment(const std::string& packId,
                             bool force,
                             nlohmann::json& packOut,
                             std::string& errorOut);
    bool startTrainingProcess(const nlohmann::json& job, pid_t& pidOut, std::string& errorOut);
    void reconcileDeployment(const nlohmann::json& dep, bool forcePush = false);
    void fillStreamConfigProto(const nlohmann::json& s,
                               framedag::worker::StreamConfigRequest* out);
    void fillDeploymentInputsProto(const nlohmann::json& source,
                                   framedag::worker::DeployRequest* dreq);
    bool startStreamInternal(const nlohmann::json& streamWithSecrets, std::string& errorOut);
    bool stopStreamInternal(const std::string& streamId, std::string& errorOut);
    bool startFramedagStream(const nlohmann::json& streamWithSecrets,
                             const std::string& workerId,
                             std::string& errorOut);
    bool stopFramedagStream(const nlohmann::json& streamDoc, std::string& errorOut);
    bool resolveFramedagSource(const nlohmann::json& src,
                               std::string& sessionIdOut,
                               std::string& fromMediaStreamOut,
                               bool& wantVideoOut,
                               bool& wantAudioOut,
                               std::string& errorOut) const;
    void reconcileFramedagStreams();
    void framedagReconcileLoop(std::stop_token stopToken);
    nlohmann::json framedagRequest(const std::string& method,
                                   const std::string& path,
                                   const nlohmann::json& body,
                                   int& statusOut,
                                   std::string& errorOut) const;
    nlohmann::json framedagRequestWithConfig(const FramedagRuntimeConfig& cfg,
                                             const std::string& method,
                                             const std::string& path,
                                             const nlohmann::json& body,
                                             int& statusOut,
                                             std::string& errorOut,
                                             bool recordStatus = true) const;
    FramedagRuntimeConfig framedagConfigSnapshot() const;
    FramedagConnectionStatus framedagStatusSnapshot() const;
    void setFramedagStatus(bool reachable, const std::string& errorOut,
                           const std::string& version = "") const;
    nlohmann::json framedagConfigJson() const;
    bool ensureFramedagConfigured(std::string& errorOut) const;
    nlohmann::json probeFramedagConnection(const FramedagRuntimeConfig& cfg,
                                           std::string& errorOut,
                                           bool recordStatus = true);
    void loadFramedagRuntimeConfig();
    bool persistFramedagRuntimeConfig(const FramedagRuntimeConfig& cfg,
                                      std::string& errorOut);
    void clearFramedagSubscriptions(bool deleteRemote,
                                    const FramedagRuntimeConfig* cfgForDelete);
    void notifyFramedagReconcile();
    std::string resolveWorkerId(const std::string& requestedWorkerId);
    bool resolveDeploymentWorkerId(
        const nlohmann::json& request,
        const std::vector<std::pair<std::string, std::string>>& inputDefs,
        std::string& workerIdOut,
        std::string& errorOut);
    nlohmann::json annotateDiscoveredDevice(const nlohmann::json& dev);
    void handleDeviceOfflineCascade(const std::string& deviceId, const std::string& reason);
    void handleConnection(boost::asio::ip::tcp::socket socket);
    struct RequestContext;
    bool handlePublicRoutes(RequestContext& rc);
    bool handleAccountAdminRoutes(RequestContext& rc);
    bool handleSettingsRoutes(RequestContext& rc);
    bool handlePackRoutes(RequestContext& rc);
    bool handleModelRoutes(RequestContext& rc);
    bool handlePipelineRoutes(RequestContext& rc);
    bool handleDatasetRoutes(RequestContext& rc);
    bool handleEvaluationRoutes(RequestContext& rc);
    bool handleTrainingAlgorithmRoutes(RequestContext& rc);
    bool handleTrainingRoutes(RequestContext& rc);
    bool handleDeploymentRoutes(RequestContext& rc);
    bool handleEventRoutes(RequestContext& rc);
    bool handleHardExampleExportRoutes(RequestContext& rc);
    bool handleStreamRoutes(RequestContext& rc);
    bool handleMediaAssetRoutes(RequestContext& rc);
    bool startFramedagRecording(const std::string& recId,
                                const nlohmann::json& source,
                                const std::string& playlistPath,
                                nlohmann::json& recOut,
                                std::string& errorOut);
    bool ingestRecordingMetadata(const std::string& recId,
                                 const nlohmann::json& metadata,
                                 nlohmann::json& recOut,
                                 nlohmann::json& assetOut,
                                 std::string& errorOut);
    std::string makeMediaToken(const std::string& assetId, int64_t expiresAtMs) const;
    bool verifyMediaToken(const std::string& assetId, const std::string& token) const;
    bool handlePolicyTriggerRoutes(RequestContext& rc);
    bool handleDeviceRoutes(RequestContext& rc);

    void handleWsEventsUpgrade(boost::asio::ip::tcp::socket socket,
                               boost::beast::http::request<boost::beast::http::string_body>& req,
                               const QueryMap& query,
                               const std::string& authHeader,
                               const std::string& cors);
    void handleWsOverlayUpgrade(boost::asio::ip::tcp::socket socket,
                                boost::beast::http::request<boost::beast::http::string_body>& req,
                                const std::string& deploymentId,
                                const QueryMap& query,
                                const std::string& authHeader,
                                const std::string& cors);
    void handleWsStreamPreviewUpgrade(
        boost::asio::ip::tcp::socket socket,
        boost::beast::http::request<boost::beast::http::string_body>& req,
        const std::string& streamId,
        const QueryMap& query,
        const std::string& authHeader,
        const std::string& cors);

    std::shared_ptr<framedag::worker::FrameDAGWorkerService::Stub> getWorkerStub(
        const std::string& address);
    std::string resolveWorkerAddress(const std::string& workerId);
    std::unordered_map<std::string, std::string> collectModelPaths();

    mutable std::mutex m_framedagMutex;
    struct FramedagSubscription {
        std::string sessionId;
        std::string subId;
    };
    std::unordered_map<std::string, FramedagSubscription> m_framedagSubs;
    mutable std::mutex m_framedagConfigMutex;
    FramedagRuntimeConfig m_framedagConfig;
    mutable std::mutex m_framedagStatusMutex;
    mutable FramedagConnectionStatus m_framedagStatus;
    std::mutex m_framedagReconcileMutex;
    std::condition_variable m_framedagReconcileCv;
    std::atomic<bool> m_framedagReconcileWake{false};

    AuthPrincipal authenticate(const std::string& authHeader,
                               const std::string& queryToken = "");
    std::string issueAccessToken(const std::string& userId,
                                 const std::string& username,
                                 const std::string& role,
                                 const std::vector<std::string>& scopes);
    std::string createRefreshCookie(const std::string& userId, const std::string& familyId = "");
    std::string buildSetRefreshCookie(const std::string& rawToken, int maxAgeSec) const;

    void handleReportEvent(const framedag::common::FrameDAGEvent& ev);
    void processEventLinkage(const nlohmann::json& eventJson);
    void clipLoop(std::stop_token stopToken);
    bool processClipJob(const nlohmann::json& job);
    int cleanupExpiredMedia();
    void mediaCleanupLoop(std::stop_token stopToken);
    void notifyLoop(std::stop_token stopToken);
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
    std::string m_mediaUrlSecret;
    framedag_auth::Ed25519KeyPair m_jwtKey;
    std::unique_ptr<framedag_auth::JwksClient> m_oidcJwks;

    std::unique_ptr<boost::asio::io_context> m_ioc;
    std::unique_ptr<boost::asio::ip::tcp::acceptor> m_acceptor;
    std::atomic<bool> m_running{false};
    std::jthread m_acceptThread;
    std::jthread m_policyThread;
    std::jthread m_framedagReconcileThread;
    struct ConnectionWorker {
        std::jthread thread;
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
    std::deque<std::string> m_workerStubOrder;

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
    std::jthread m_notifyThread;
    std::jthread m_clipThread;
    std::jthread m_mediaCleanupThread;

    // Training job process manager (dedicated trainer subprocesses)
    std::mutex m_trainMutex;
    std::condition_variable m_trainCv;
    std::jthread m_trainThread;
    std::unordered_map<std::string, pid_t> m_trainPids;
    std::unordered_set<std::string> m_trainCancelRequested;

    // Evaluation job manager (pipeline replay against dataset versions)
    std::mutex m_evalMutex;
    std::condition_variable m_evalCv;
    std::jthread m_evalThread;
    std::unordered_set<std::string> m_evalCancelRequested;

    // Loop stop notification (policy/notify/accept)
    std::mutex m_stopMutex;
    std::condition_variable m_stopCv;

    // Active streaming gRPC contexts (overlay/preview) cancelled during stop.
    std::mutex m_streamRpcMutex;
    std::unordered_set<grpc::ClientContext*> m_streamRpcContexts;

    // Live WebSocket event subscribers
    std::mutex m_eventSubsMutex;
    std::vector<std::shared_ptr<EventWsSubscriber>> m_eventSubscribers;
};

} // namespace framedag_cp
