// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

#include <grpcpp/grpcpp.h>

#include "platform_agent.grpc.pb.h"
#include "WorkerService.h"

namespace framedag_engine {

// Implements framedag's PlatformAgent service: MediaHub calls
// StartMediaSession with internal media endpoints, and this service feeds the
// corresponding MediaStreamHub stream via FramedagInternalStreamIn.
class PlatformAgentService final : public framedag::platform_agent::PlatformAgent::Service {
public:
    PlatformAgentService(WorkerService* worker, std::string workerId);
    ~PlatformAgentService() override;

    void shutdown();

    grpc::Status StartMediaSession(
        grpc::ServerContext* context,
        const framedag::platform_agent::StartMediaSessionRequest* request,
        framedag::platform_agent::MediaSessionInfo* response) override;

    grpc::Status StopMediaSession(
        grpc::ServerContext* context,
        const framedag::IdRequest* request,
        framedag::SimpleReply* response) override;

    grpc::Status GetMediaSession(
        grpc::ServerContext* context,
        const framedag::IdRequest* request,
        framedag::platform_agent::MediaSessionInfo* response) override;

    grpc::Status ListMediaSessions(
        grpc::ServerContext* context,
        const framedag::Empty* request,
        framedag::platform_agent::MediaSessionList* response) override;

private:
    struct Session {
        std::string id;
        std::string platformStreamId;
        std::string sessionId;
        std::string fromMediaStreamId;
        uint64_t generation = 0;
        bool hasAudio = false;
        bool hasVideo = false;
        std::shared_ptr<class FramedagInternalStreamIn> ingest;
    };

    void fillInfo(const Session& s, framedag::platform_agent::MediaSessionInfo* out) const;

    WorkerService* m_worker;
    std::string m_workerId;
    std::mutex m_mutex;
    std::unordered_map<std::string, Session> m_sessions;
    std::unordered_map<std::string, std::string> m_byPlatformStream;
};

} // namespace framedag_engine
