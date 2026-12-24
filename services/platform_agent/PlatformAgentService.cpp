// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "PlatformAgentService.h"

#include <chrono>
#include <utility>

#include "FramedagInternalStreamIn.h"

namespace framedag_engine {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

IngestSourceEndpoint fromProto(const framedag::platform_agent::InternalSource& src,
                               const std::string& fallbackId) {
    IngestSourceEndpoint out;
    out.id = src.id().empty() ? fallbackId : src.id();
    out.ip = src.ip();
    out.port = src.port();
    out.useTls = src.usetls();
    out.tlsCaFile = src.tlscafile();
    return out;
}

} // namespace

PlatformAgentService::PlatformAgentService(WorkerService* worker, std::string workerId)
    : m_worker(worker), m_workerId(std::move(workerId)) {}

PlatformAgentService::~PlatformAgentService() {
    shutdown();
}

void PlatformAgentService::shutdown() {
    std::unordered_map<std::string, Session> sessions;
    {
        std::scoped_lock lock(m_mutex);
        sessions.swap(m_sessions);
        m_byPlatformStream.clear();
    }
    for (auto& [id, s] : sessions) {
        if (m_worker && m_worker->mediaStreamHub() && !s.platformStreamId.empty()) {
            m_worker->mediaStreamHub()->stopStream(s.platformStreamId);
        }
        if (s.ingest) s.ingest->stop();
    }
}

void PlatformAgentService::fillInfo(const Session& s,
                                    framedag::platform_agent::MediaSessionInfo* out) const {
    out->set_id(s.id);
    out->set_platform_stream_id(s.platformStreamId);
    out->set_session_id(s.sessionId);
    out->set_from_media_stream_id(s.fromMediaStreamId);
    out->set_hasaudio(s.hasAudio);
    out->set_hasvideo(s.hasVideo);
    out->set_workerid(m_workerId);
    out->set_timestampms(nowMs());
    if (s.ingest) {
        out->set_videoframes(s.ingest->decodedVideoFrames());
        out->set_audioframes(s.ingest->decodedAudioFrames());
        std::string st = s.ingest->status();
        if (st == "idle") st = "connecting";
        out->set_status(st);
        const std::string err = s.ingest->lastError();
        if (!err.empty()) out->set_lasterror(err);
        // Refresh audio/video existence based on configured tracks; snapshot keeps status live.
    } else {
        out->set_status("connecting");
    }
}

grpc::Status PlatformAgentService::StartMediaSession(
    grpc::ServerContext* /*context*/,
    const framedag::platform_agent::StartMediaSessionRequest* request,
    framedag::platform_agent::MediaSessionInfo* response) {
    if (request->id().empty() && request->platform_stream_id().empty()) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "id or platform_stream_id is required");
    }
    const std::string subId = request->id().empty() ? request->platform_stream_id() : request->id();
    const std::string streamId = request->platform_stream_id().empty()
                                     ? subId
                                     : request->platform_stream_id();
    const bool enableVideo = request->enablevideo();
    const bool enableAudio = request->enableaudio();
    if (!enableVideo && !enableAudio) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            "at least one of audio/video must be enabled");
    }
    if (enableVideo && (!request->has_videosource() || request->videosource().ip().empty()) &&
        enableAudio && (!request->has_audiosource() || request->audiosource().ip().empty())) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "media source endpoint missing");
    }

    std::string oldPlatformStream;
    {
        std::scoped_lock lock(m_mutex);
        if (auto it = m_sessions.find(subId); it != m_sessions.end()) {
            if (it->second.generation >= request->generation() &&
                it->second.platformStreamId == streamId) {
                fillInfo(it->second, response);
                return grpc::Status::OK;
            }
            oldPlatformStream = it->second.platformStreamId;
            auto old = std::move(it->second);
            m_sessions.erase(it);
            if (!oldPlatformStream.empty()) {
                auto bit = m_byPlatformStream.find(oldPlatformStream);
                if (bit != m_byPlatformStream.end() && bit->second == subId) {
                    m_byPlatformStream.erase(bit);
                }
            }
            (void)old;
        }
        if (auto pit = m_byPlatformStream.find(streamId); pit != m_byPlatformStream.end()) {
            auto oit = m_sessions.find(pit->second);
            if (oit != m_sessions.end() && oit->second.generation > request->generation()) {
                return grpc::Status(grpc::StatusCode::ALREADY_EXISTS,
                                    "newer media session generation is active");
            }
            oldPlatformStream = streamId;
        }
    }
    if (!oldPlatformStream.empty()) {
        m_worker->mediaStreamHub()->stopStream(oldPlatformStream);
    }

    StreamConfig cfg;
    cfg.streamId = streamId;
    cfg.protocol = "framedag";
    cfg.ingestMode = "gateway";
    cfg.lifecycleMode = "always_on"; // lifetime is owned by the framedag subscription
    cfg.idleTimeoutSec = 0;
    cfg.extra = {
        {"framedag", nlohmann::json{{"subId", subId},
                                    {"sessionId", request->session_id()},
                                    {"fromMediaStreamId", request->from_media_stream_id()},
                                    {"generation", request->generation()}}}};

    IngestSourceEndpoint audioEp;
    IngestSourceEndpoint videoEp;
    if (request->has_audiosource()) audioEp = fromProto(request->audiosource(), request->from_media_stream_id());
    if (request->has_videosource()) videoEp = fromProto(request->videosource(), request->from_media_stream_id());
    auto ingest = std::make_shared<FramedagInternalStreamIn>(
        cfg, audioEp, videoEp, enableAudio, enableVideo);

    std::string err;
    if (!m_worker->mediaStreamHub()->startStreamWithIngest(cfg, ingest, err)) {
        return grpc::Status(grpc::StatusCode::INTERNAL, err);
    }

    Session session;
    session.id = subId;
    session.platformStreamId = streamId;
    session.sessionId = request->session_id();
    session.fromMediaStreamId = request->from_media_stream_id();
    session.generation = request->generation();
    session.hasAudio = enableAudio;
    session.hasVideo = enableVideo;
    session.ingest = ingest;
    {
        std::scoped_lock lock(m_mutex);
        m_sessions[subId] = std::move(session);
        m_byPlatformStream[streamId] = subId;
        fillInfo(m_sessions[subId], response);
    }
    return grpc::Status::OK;
}

grpc::Status PlatformAgentService::StopMediaSession(
    grpc::ServerContext* /*context*/,
    const framedag::IdRequest* request,
    framedag::SimpleReply* response) {
    Session stopped;
    bool found = false;
    {
        std::scoped_lock lock(m_mutex);
        auto it = m_sessions.find(request->id());
        if (it != m_sessions.end()) {
            stopped = std::move(it->second);
            m_sessions.erase(it);
            auto bit = m_byPlatformStream.find(stopped.platformStreamId);
            if (bit != m_byPlatformStream.end() && bit->second == request->id()) {
                m_byPlatformStream.erase(bit);
            }
            found = true;
        }
    }
    if (found) {
        if (!stopped.platformStreamId.empty()) {
            m_worker->mediaStreamHub()->stopStream(stopped.platformStreamId);
        }
        if (stopped.ingest) stopped.ingest->stop();
    }
    response->set_message(found ? "stopped" : "not_found");
    return grpc::Status::OK;
}

grpc::Status PlatformAgentService::GetMediaSession(
    grpc::ServerContext* /*context*/,
    const framedag::IdRequest* request,
    framedag::platform_agent::MediaSessionInfo* response) {
    std::scoped_lock lock(m_mutex);
    auto it = m_sessions.find(request->id());
    if (it == m_sessions.end()) {
        return grpc::Status(grpc::StatusCode::NOT_FOUND, "media session not found");
    }
    fillInfo(it->second, response);
    return grpc::Status::OK;
}

grpc::Status PlatformAgentService::ListMediaSessions(
    grpc::ServerContext* /*context*/,
    const framedag::Empty* /*request*/,
    framedag::platform_agent::MediaSessionList* response) {
    std::scoped_lock lock(m_mutex);
    for (const auto& [_, s] : m_sessions) {
        fillInfo(s, response->add_sessions());
    }
    return grpc::Status::OK;
}

} // namespace framedag_engine
