// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneServer.h"
#include "server/ControlPlaneInternal.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <poll.h>
#include <regex>
#include <set>
#include <spawn.h>
#include <sstream>
#include <stop_token>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>

#include <boost/asio/connect.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <openssl/hmac.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "Crypto.h"
#include "DagSpec.h"
#include "Event.h"
#include "EventNotifier.h"
#include "FramePacket.h"
#include "ZipWriter.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace framedag_cp {

using namespace cp_detail;

bool ControlPlaneServer::startStreamInternal(const nlohmann::json& streamDoc,
                                             std::string& errorOut) {
    const std::string sid = streamDoc.value("id", "");
    const std::string proto = streamDoc.value("protocol", "");
    const std::string workerId = resolveWorkerId(streamDoc.value("workerId", ""));
    auto waddr = resolveWorkerAddress(workerId);
    if (proto == "framedag") {
        return startFramedagStream(streamDoc, workerId, errorOut);
    }
    if (waddr.empty()) {
        errorOut = "no_worker_available";
        return false;
    }
    auto stub = getWorkerStub(waddr);

    if (proto == "gb28181") {
        if (!m_gbServer) {
            errorOut = "gb28181_server_disabled";
            return false;
        }
        const std::string devId = streamDoc.value("deviceId", "");
        auto dev = m_store.findDevice(devId, false);
        const std::string gbDevId = dev ? dev->value("gbDeviceId", "") : "";
        std::string chExt;
        if (auto ch = m_store.findDeviceChannel(devId, streamDoc.value("channelId", ""))) {
            chExt = ch->value("externalId", "");
        }
        if (gbDevId.empty()) {
            errorOut = "gb28181_device_missing";
            return false;
        }
        const uint32_t ssrc = static_cast<uint32_t>(
            std::chrono::steady_clock::now().time_since_epoch().count() & 0x0FFFFFFF);
        grpc::ClientContext rctx;
        setRpcDeadline(rctx, std::chrono::seconds(5));
        framedag::worker::Gb28181ReceiverRequest rreq;
        rreq.set_stream_id(sid);
        rreq.set_bind_ip("127.0.0.1");
        rreq.set_ssrc(ssrc);
        framedag::worker::Gb28181ReceiverReply rrep;
        auto rst = stub->OpenGb28181Receiver(&rctx, rreq, &rrep);
        if (!rst.ok() || !rrep.ok()) {
            errorOut = rst.ok() ? rrep.error() : rst.error_message();
            return false;
        }
        std::string callId;
        if (!m_gbServer->sendInvite(gbDevId, chExt, rrep.listen_ip(),
                                    static_cast<uint16_t>(rrep.listen_port()), ssrc, false,
                                    callId, errorOut)) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(m_gbMutex);
            m_streamGbCallIds[sid] = callId;
        }
        if (!m_store.updateStreamStatus(sid, "connecting", 0, 0, 0, 0, "mpeg-ps", "", 0)) {
            spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
        }
        return true;
    }

    grpc::ClientContext ctx;
    setRpcDeadline(ctx, std::chrono::seconds(5));
    framedag::worker::StreamConfigRequest sreq;
    fillStreamConfigProto(streamDoc, &sreq);
    framedag::common::StatusReply rep;
    auto st = stub->StartStream(&ctx, sreq, &rep);
    if (!st.ok() || !rep.ok()) {
        errorOut = st.ok() ? rep.message() : st.error_message();
        return false;
    }
    if (!m_store.updateStreamStatus(sid, "connecting", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    return true;
}

bool ControlPlaneServer::stopStreamInternal(const std::string& streamId, std::string& errorOut) {
    auto s = m_store.findStream(streamId, true);
    if (!s) {
        errorOut = "not_found";
        return false;
    }
    if (s->value("protocol", "") == "framedag") {
        return stopFramedagStream(*s, errorOut);
    }
    {
        std::string callId;
        {
            std::lock_guard<std::mutex> lock(m_gbMutex);
            if (auto it = m_streamGbCallIds.find(streamId); it != m_streamGbCallIds.end()) {
                callId = it->second;
                m_streamGbCallIds.erase(it);
            }
        }
        if (!callId.empty() && m_gbServer) {
            std::string berr;
            m_gbServer->sendBye(callId, berr);
        }
    }
    auto waddr = resolveWorkerAddress(s->value("workerId", ""));
    if (!waddr.empty()) {
        auto stub = getWorkerStub(waddr);
        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::seconds(3));
        framedag::worker::StreamIdRequest sr;
        sr.set_stream_id(streamId);
        framedag::common::StatusReply rep;
        stub->StopStream(&ctx, sr, &rep);
    }
    if (!m_store.updateStreamStatus(streamId, "stopped", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    return true;
}


bool ControlPlaneServer::handleStreamRoutes(RequestContext& rc) {
    // Streams Management
    if (rc.req.method() == http::verb::get && rc.path == "/v1/streams") {
        if (!rc.requireScope("streams:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"streams", m_store.listStreams(false)}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/framedag/local-video") {
        if (!rc.requireScope("streams:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }

        bool wantVideo = true;
        bool wantAudio = true;
        if (body.contains("tracks")) {
            if (!body["tracks"].is_object()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_tracks"}}, rc.cors));
                return true;
            }
            wantVideo = body["tracks"].value("video", true);
            wantAudio = body["tracks"].value("audio", true);
            if (!wantVideo && !wantAudio) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "tracks_required"}}, rc.cors));
                return true;
            }
        }

        std::string filename;
        if (body.contains("filename") && body["filename"].is_string()) {
            filename = body["filename"].get<std::string>();
        }
        std::string localPath;
        if (body.contains("localPath") && body["localPath"].is_string()) {
            localPath = body["localPath"].get<std::string>();
        }
        if (filename.empty() && !localPath.empty()) {
            filename = std::filesystem::path(localPath).filename().string();
        }
        if (filename.empty()) filename = "upload.webm";

        std::string contentBase64;
        std::string sourceUrl;
        if (body.contains("contentBase64") && body["contentBase64"].is_string() &&
            !body["contentBase64"].get<std::string>().empty()) {
            contentBase64 = body["contentBase64"].get<std::string>();
            if (contentBase64.starts_with("data:")) {
                const size_t comma = contentBase64.find(',');
                if (comma != std::string::npos) contentBase64 = contentBase64.substr(comma + 1);
            }
            auto decoded = framedag_auth::base64Decode(contentBase64);
            if (!decoded) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_base64"}}, rc.cors));
                return true;
            }
            if (decoded->empty()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "empty_video_content"}}, rc.cors));
                return true;
            }
            contentBase64 = framedag_auth::base64Encode(*decoded);
        } else if (!localPath.empty()) {
            const std::string bytes = readFileBytes(localPath);
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "empty_video_content"}}, rc.cors));
                return true;
            }
            contentBase64 = framedag_auth::base64Encode(bytes);
        } else if (body.contains("url") && body["url"].is_string() &&
                   !body["url"].get<std::string>().empty()) {
            sourceUrl = body["url"].get<std::string>();
        } else {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "missing_video_source"}}, rc.cors));
            return true;
        }

        {
            std::string cfgErr;
            if (!ensureFramedagConfigured(cfgErr)) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                     {{"error", "framedag_not_configured"},
                                      {"detail", cfgErr}}, rc.cors));
                return true;
            }
        }

        const std::string displayName =
            body.value("name", filename.empty() ? std::string("Local video") : filename);
        std::string sessionId = body.value("sessionId", "");
        bool createdSession = false;
        int edgeStatus = 0;
        std::string edgeErr;
        if (sessionId.empty()) {
            auto session = framedagRequest("POST", "/v1/sessions", {{"name", displayName}},
                                           edgeStatus, edgeErr);
            if (edgeStatus < 200 || edgeStatus >= 300 || !session.is_object()) {
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", "framedag_session_failed"},
                                      {"detail", edgeErr}}, rc.cors));
                return true;
            }
            sessionId = session.value("_id", session.value("id", ""));
            if (sessionId.empty()) {
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", "framedag_session_failed"},
                                      {"detail", "missing session id"}}, rc.cors));
                return true;
            }
            createdSession = true;
        }

        std::string mediaStreamId;
        nlohmann::json streamingIn = nlohmann::json::object();
        auto cleanupEdge = [&](bool deleteOwnedSession) {
            int st = 0;
            std::string err;
            if (!mediaStreamId.empty()) {
                framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId) +
                                             "/media-streams/" + urlEncodePath(mediaStreamId),
                                nlohmann::json::object(), st, err);
            }
            if (deleteOwnedSession && createdSession) {
                framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId),
                                nlohmann::json::object(), st, err);
            }
        };

        nlohmann::json sinBody = {
            {"transportProtocol", body.value("transportProtocol", "tcp")},
        };
        if (!contentBase64.empty()) {
            sinBody["contentBase64"] = contentBase64;
            sinBody["filename"] = filename;
        } else {
            sinBody["url"] = sourceUrl;
        }
        streamingIn = framedagRequest(
            "POST", "/v1/sessions/" + urlEncodePath(sessionId) + "/streaming-ins",
            sinBody, edgeStatus, edgeErr);
        if (edgeStatus < 200 || edgeStatus >= 300 || !streamingIn.is_object() ||
            streamingIn.value("id", "").empty()) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::bad_gateway,
                                 {{"error", "framedag_streaming_in_failed"},
                                  {"detail", edgeErr}}, rc.cors));
            return true;
        }
        mediaStreamId = streamingIn.value("id", "");

        const std::string workerId = resolveWorkerId(body.value("workerId", ""));
        if (workerId.empty()) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::service_unavailable,
                                 {{"error", "no_platform_agent_available"}}, rc.cors));
            return true;
        }

        std::string streamId = body.value("id", body.value("streamId", ""));
        if (streamId.empty()) streamId = "str_" + framedag_auth::randomHex(6);
        if (m_store.findStream(streamId, false)) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::conflict, {{"error", "stream_exists"}}, rc.cors));
            return true;
        }

        const std::string instanceId = body.value("instanceId", "default");
        nlohmann::json source = {
            {"type", "framedag"},
            {"instanceId", instanceId},
            {"sessionId", sessionId},
            {"mediaStreamId", mediaStreamId},
            {"tracks", {{"video", wantVideo}, {"audio", wantAudio}}},
        };
        if (body.contains("selector") && body["selector"].is_object()) {
            source["selector"] = body["selector"];
        }
        nlohmann::json framedagExtra = source;
        framedagExtra["managedStreamingIn"] = true;
        framedagExtra["ownedSession"] = createdSession;
        framedagExtra["uploadedFilename"] = filename;
        nlohmann::json extra = {{"framedag", framedagExtra}};
        nlohmann::json tags = nlohmann::json::array({"framedag", "local-video"});
        if (body.contains("tags") && body["tags"].is_array()) tags = body["tags"];
        nlohmann::json streamDoc = {
            {"id", streamId},
            {"name", displayName},
            {"description", body.value("description", "Local video imported via FrameDAG streaming-in")},
            {"protocol", "framedag"},
            {"uri", "framedag://" + instanceId + "/" + sessionId + "/" + mediaStreamId},
            {"ingestMode", "gateway"},
            {"lifecycleMode", body.value("lifecycleMode", "always_on")},
            {"idleTimeoutSec", body.value("idleTimeoutSec", 0)},
            {"preRollSec", body.value("preRollSec", 0)},
            {"tags", tags},
            {"workerId", workerId},
            {"source", source},
            {"extra", extra},
        };
        if (!m_store.insertStream(streamDoc)) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "store_failed"}}, rc.cors));
            return true;
        }

        if (body.value("autoStart", true)) {
            std::string startErr;
            if (!startFramedagStream(streamDoc, workerId, startErr)) {
                m_store.deleteStream(streamId);
                cleanupEdge(true);
                if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                            "framedag.local_video", streamId, "error")) {
                    spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
                }
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", "framedag_stream_start_failed"},
                                      {"detail", startErr}}, rc.cors));
                return true;
            }
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                    "framedag.local_video", streamId, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        nlohmann::json out = *m_store.findStream(streamId, false);
        rc.send(makeJsonResp(http::status::created,
                             {{"id", streamId},
                              {"stream", out},
                              {"sessionId", sessionId},
                              {"streamingInId", mediaStreamId},
                              {"mediaStreamId", mediaStreamId},
                              {"streamingIn", streamingIn},
                              {"createdSession", createdSession}},
                             rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/streams/ingest-hook") {
        if (!rc.requireScope("streams:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string action = body.value("action", "publish");
        const std::string sid = body.value("streamId", body.value("stream_id", ""));
        if (sid.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "missing_stream_id"}}, rc.cors));
            return true;
        }
        if (action == "publish" || action == "online") {
            if (!m_store.findStream(sid, false)) {
                if (!m_store.insertStream({
                    {"id", sid},
                    {"name", body.value("name", sid)},
                    {"protocol", body.value("protocol", "rtsp")},
                    {"uri", body.value("uri", "")},
                    {"ingestMode", "push"},
                    {"lifecycleMode", body.value("lifecycleMode", "always_on")},
                    {"tags", body.value("tags", nlohmann::json::array({"push"}))},
                })) {
                    spdlog::warn("Persistence operation failed: {}", "insertStream");
                }
            }
            if (!m_store.updateStreamStatus(sid, "online", body.value("fps", 0.0),
                                       body.value<int64_t>("bitrateKbps", 0),
                                       body.value("width", 0), body.value("height", 0),
                                       body.value("codec", ""), "", nowMs())) {
                spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
            }
        } else {
            if (!m_store.updateStreamStatus(sid, "offline", 0, 0, 0, 0, "", "push_disconnected", 0)) {
                spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
            }
        }
        rc.send(makeJsonResp(http::status::ok, {{"ok", true}, {"streamId", sid}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/streams") {
        if (!rc.requireScope("streams:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        body = normalizeFramedagStreamBody(body);
        const std::string sid = body.value("id", "str_" + framedag_auth::randomHex(6));
        body["id"] = sid;
        const std::string proto = body.value("protocol", "rtsp");
        if (!m_store.insertStream(body)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "stream_exists"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "stream.create", sid,
                               "ok", body.value("protocol", "rtsp"))) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created, *m_store.findStream(sid, false), rc.cors));
        return true;
    }
    {
        static const std::regex strRe("^/v1/streams/([^/]+)$");
        static const std::regex strProbeRe("^/v1/streams/([^/]+)/probe$");
        static const std::regex strActRe("^/v1/streams/([^/]+)/(start|stop)$");
        static const std::regex strSnapRe("^/v1/streams/([^/]+)/snapshot$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, strRe)) {
            if (!rc.requireScope("streams:read")) return true;
            auto s = m_store.findStream(m[1].str(), false);
            if (!s) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *s, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::put && std::regex_match(rc.path, m, strRe)) {
            if (!rc.requireScope("streams:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            nlohmann::json existingExtra = nlohmann::json::object();
            if (auto existing = m_store.findStream(m[1].str(), true)) {
                existingExtra = existing->value("extra", nlohmann::json::object());
            }
            body = normalizeFramedagStreamBody(body, existingExtra);
            if (!m_store.updateStream(m[1].str(), body)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "stream.update",
                                   m[1].str(), "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findStream(m[1].str(), false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, strRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string sid = m[1].str();
            auto s = m_store.findStream(sid, true);
            if (s) {
                if (s->value("protocol", "") == "framedag") {
                    std::string serr;
                    stopFramedagStream(*s, serr);
                    nlohmann::json extra = s->value("extra", nlohmann::json::object());
                    nlohmann::json f = extra.is_object()
                                           ? extra.value("framedag", nlohmann::json::object())
                                           : nlohmann::json::object();
                    if (f.is_object() && f.value("managedStreamingIn", false)) {
                        const std::string fsid = f.value("sessionId", "");
                        const std::string fmsid = f.value("mediaStreamId", "");
                        int st = 0;
                        std::string ferr;
                        if (!fsid.empty() && !fmsid.empty()) {
                            framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(fsid) +
                                                         "/media-streams/" + urlEncodePath(fmsid),
                                            nlohmann::json::object(), st, ferr);
                        }
                        if (!fsid.empty() && f.value("ownedSession", false)) {
                            framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(fsid),
                                            nlohmann::json::object(), st, ferr);
                        }
                    }
                } else {
                    auto waddr = resolveWorkerAddress(s->value("workerId", ""));
                    if (!waddr.empty()) {
                        auto stub = getWorkerStub(waddr);
                        grpc::ClientContext ctx;
                        setRpcDeadline(ctx, std::chrono::seconds(5));
                        framedag::worker::StreamIdRequest sr;
                        sr.set_stream_id(sid);
                        framedag::common::StatusReply rep;
                        stub->StopStream(&ctx, sr, &rep);
                    }
                }
            }
            const bool ok = m_store.deleteStream(sid);
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "stream.delete", sid,
                                   ok ? "ok" : "not_found")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, strProbeRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string sid = m[1].str();
            auto s = m_store.findStream(sid, true);
            if (!s) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            auto waddr = resolveWorkerAddress(s->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
            framedag::worker::ProbeStreamRequest preq;
            preq.set_stream_id(sid);
            preq.set_protocol(s->value("protocol", "test_pattern"));
            preq.set_uri(s->value("uri", ""));
            preq.set_auth_json(s->value("auth", nlohmann::json::object()).dump());
            preq.set_extra_json(s->value("extra", nlohmann::json::object()).dump());
            preq.set_timeout_ms(8000);
            framedag::worker::ProbeStreamReply prep;
            auto st = stub->ProbeStream(&ctx, preq, &prep);
            if (!st.ok() || !prep.ok()) {
                const std::string emsg = st.ok() ? prep.error() : st.error_message();
                if (!m_store.updateStreamStatus(sid, "error", 0, 0, 0, 0, "", emsg, 0)) {
                    spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
                }
                rc.send(makeJsonResp(http::status::bad_gateway,
                                  {{"ok", false}, {"error", "probe_failed"}, {"detail", emsg}},
                                  rc.cors));
                return true;
            }
            const auto& info = prep.info();
            if (!info.first_frame_jpeg().empty()) {
                const auto snapPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" /
                                       ("stream_" + sid + ".jpg"))
                                          .string();
                if (!writeFileBytes(snapPath, info.first_frame_jpeg().data(),
                                    info.first_frame_jpeg().size())) {
                    spdlog::warn("Failed to write stream probe snapshot {}", snapPath);
                }
            }
            nlohmann::json pinfo = {
                {"codec", info.codec()},
                {"width", info.width()},
                {"height", info.height()},
                {"fps", info.fps()},
                {"bitrateKbps", info.bitrate_kbps()},
                {"probedAtMs", nowMs()},
            };
            if (!m_store.updateStreamProbeInfo(sid, pinfo)) {
                spdlog::warn("Persistence operation failed: {}", "updateStreamProbeInfo");
            }
            rc.send(makeJsonResp(
                http::status::ok,
                {{"ok", true},
                 {"info", pinfo},
                 {"firstFrameJpegBase64", framedag_auth::base64Encode(info.first_frame_jpeg())},
                 {"stream", *m_store.findStream(sid, false)}},
                rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, strActRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string sid = m[1].str();
            const std::string act = m[2].str();
            auto s = m_store.findStream(sid, true);
            if (!s) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            std::string aerr;
            const bool ok = (act == "start") ? startStreamInternal(*s, aerr)
                                             : stopStreamInternal(sid, aerr);
            if (!ok) {
                const bool fdNotConfigured = aerr.rfind("framedag_not_configured", 0) == 0;
                rc.send(makeJsonResp(fdNotConfigured ? http::status::service_unavailable
                                                     : http::status::bad_gateway,
                                  fdNotConfigured
                                      ? nlohmann::json{{"error", "framedag_not_configured"},
                                                       {"detail", aerr}}
                                      : nlohmann::json{{"error", act + "_failed"},
                                                       {"detail", aerr}},
                                  rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findStream(sid, false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, strSnapRe)) {
            if (!rc.requireScope("streams:read")) return true;
            const auto snapPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" /
                                   ("stream_" + m[1].str() + ".jpg"))
                                      .string();
            auto bytes = readFileBytes(snapPath);
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "snapshot_not_found"}},
                                  rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", rc.cors));
            return true;
        }
    }
    return false;
}

bool ControlPlaneServer::handlePolicyTriggerRoutes(RequestContext& rc) {
    // Activation Policies
    if (rc.req.method() == http::verb::get && rc.path == "/v1/policies") {
        if (!rc.requireScope("policies:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"policies", m_store.listPolicies()}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/policies") {
        if (!rc.requireScope("policies:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string pid = body.value("id", "pol_" + framedag_auth::randomHex(6));
        body["id"] = pid;
        if (!m_store.insertPolicy(body)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "policy_exists"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "policy.create", pid,
                               "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created, *m_store.findPolicy(pid), rc.cors));
        return true;
    }
    {
        static const std::regex polRe("^/v1/policies/([^/]+)$");
        static const std::regex polSimRe("^/v1/policies/([^/]+)/simulate$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, polRe)) {
            if (!rc.requireScope("policies:read")) return true;
            auto p = m_store.findPolicy(m[1].str());
            if (!p) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *p, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::put && std::regex_match(rc.path, m, polRe)) {
            if (!rc.requireScope("policies:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            if (!m_store.updatePolicy(m[1].str(), body)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            // Re-evaluate all running deployments bound to this policy
            for (const auto& d : m_store.listDeployments()) {
                if (d.value("status", "") == "running" && d.value("policyId", "") == m[1].str()) {
                    reconcileDeployment(d, true);
                }
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "policy.update",
                                   m[1].str(), "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findPolicy(m[1].str()), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, polRe)) {
            if (!rc.requireScope("policies:write")) return true;
            const bool ok = m_store.deletePolicy(m[1].str());
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, polSimRe)) {
            if (!rc.requireScope("policies:read")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            nlohmann::json pol;
            if (body.contains("policy") && body["policy"].is_object()) {
                pol = body["policy"];
            } else {
                auto found = m_store.findPolicy(m[1].str());
                if (!found) {
                    rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                    return true;
                }
                pol = *found;
            }
            const int64_t ts = body.value<int64_t>("epochMs", nowMs());
            std::vector<std::string> evTypes;
            if (body.contains("events") && body["events"].is_array()) {
                for (const auto& e : body["events"]) {
                    if (e.is_string()) evTypes.push_back(e.get<std::string>());
                }
            }
            const bool simMotion = body.value("motion", false);
            auto res = PolicyEngine::simulate(pol, ts, evTypes, simMotion);
            rc.send(makeJsonResp(http::status::ok,
                              {{"activationState", res.activationState},
                               {"active", res.active},
                               {"targetFps", res.targetFps},
                               {"alertEnabled", res.alertEnabled},
                               {"reason", res.reason},
                               {"matchedRules", res.matchedRules}},
                              rc.cors));
            return true;
        }
    }

    // Deployment policy binding & manual override
    {
        static const std::regex depPolRe("^/v1/deployments/([^/]+)/policy$");
        static const std::regex depOvRe("^/v1/deployments/([^/]+)/override$");
        std::smatch m;
        if (rc.req.method() == http::verb::patch && std::regex_match(rc.path, m, depPolRe)) {
            if (!rc.requireScope("policies:write")) return true;
            const std::string depId = m[1].str();
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            if (!m_store.updateDeploymentPolicy(depId, body.value("policyId", ""),
                                                body.value("streamId", ""))) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
            rc.send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, depOvRe)) {
            if (!rc.requireScope("policies:write")) return true;
            const std::string depId = m[1].str();
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string mode = body.value("mode", "clear"); // force_on | suppress | clear
            const int durSec = body.value("durationSec", 1800);
            nlohmann::json ov = nlohmann::json::object();
            if (mode != "clear") {
                ov = {
                    {"mode", mode},
                    {"expires_at_ms", durSec > 0 ? nowMs() + static_cast<int64_t>(durSec) * 1000 : 0},
                    {"actor", rc.principal.subject},
                };
            }
            if (!m_store.updateDeploymentOverride(depId, ov)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "deployment.override", depId, "ok", mode)) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), rc.cors));
            return true;
        }
    }

    // External Trigger API & History
    if (rc.req.method() == http::verb::post && rc.path == "/v1/triggers/fire") {
        if (!rc.requireScope("triggers:fire")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        ExternalTriggerEvent ev;
        ev.eventType = body.value("eventType", body.value("event_type", "manual.trigger"));
        ev.source = body.value("source", "api");
        ev.streamId = body.value("streamId", body.value("stream_id", ""));
        ev.deploymentId = body.value("deploymentId", body.value("deployment_id", ""));
        ev.payload = body.value("payload", nlohmann::json::object());
        ev.timestampMs = nowMs();

        auto deps = m_store.listDeployments();
        nlohmann::json polMap = nlohmann::json::object();
        for (const auto& p : m_store.listPolicies()) polMap[p.value("id", "")] = p;
        auto matched = m_policyEngine.fireExternalTrigger(ev, deps, polMap, ev.timestampMs);
        for (const auto& depId : matched) {
            if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
        }
        const std::string trgId = "trg_" + framedag_auth::randomHex(6);
        if (!m_store.insertTriggerLog({
                {"id", trgId},
                {"eventType", ev.eventType},
                {"source", ev.source},
                {"streamId", ev.streamId},
                {"deploymentId", ev.deploymentId},
                {"payload", ev.payload},
                {"matchedDeployments", matched},
                {"timestampMs", ev.timestampMs},
            })) {
            spdlog::warn("Failed to persist trigger log {}", trgId);
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"ok", true},
                           {"id", trgId},
                           {"eventType", ev.eventType},
                           {"matchedDeployments", matched}},
                          rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/triggers/history") {
        if (!rc.requireScope("policies:read")) return true;
        int64_t limit = 100;
        if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"triggers", m_store.listTriggerLogs(static_cast<int>(limit))}},
                          rc.cors));
        return true;
    }
    return false;
}


} // namespace framedag_cp
