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

void ControlPlaneServer::handleReportEvent(const framedag::common::FrameDAGEvent& ev) {
    m_eventsReceivedTotal.fetch_add(1, std::memory_order_relaxed);
    const std::string evId = ev.id().empty() ? ("ev_" + framedag_auth::randomHex(6)) : ev.id();

    std::string snapshotPath;
    if (!ev.snapshot_jpeg().empty()) {
        snapshotPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" / (evId + ".jpg"))
                           .string();
        if (!writeFileBytes(snapshotPath, ev.snapshot_jpeg().data(), ev.snapshot_jpeg().size())) {
            spdlog::warn("Failed to write event snapshot {}", snapshotPath);
            snapshotPath.clear();
        }
    }

    auto payloadJson = parseJsonSafe(ev.payload_json(), nlohmann::json::object());
    const int64_t ts = ev.timestamp_ms() > 0 ? ev.timestamp_ms() : nowMs();
    const std::string kind = ev.kind().empty() ? "custom" : ev.kind();
    std::string eventType = ev.event_type();
    if (eventType.empty()) {
        eventType = framedag_core::canonicalEventTypeFromKind(kind);
    }
    std::string category = ev.category();
    if (category.empty()) category = framedag_core::inferEventCategory(eventType);
    const std::string severity =
        framedag_core::normalizeEventSeverity(ev.severity(), "warning");

    nlohmann::json tags = parseJsonSafe(ev.tags_json(), nlohmann::json::array());
    if (!tags.is_array()) tags = nlohmann::json::array();
    nlohmann::json artifacts = nlohmann::json::array();
    for (const auto& a : ev.artifacts()) {
        nlohmann::json aj = {
            {"kind", a.kind()},
            {"path", a.path()},
            {"mimeType", a.mime_type()},
            {"sizeBytes", a.size_bytes()},
        };
        if (!a.sha256().empty()) aj["sha256"] = a.sha256();
        auto meta = parseJsonSafe(a.metadata_json(), nlohmann::json::object());
        if (meta.is_object() && !meta.empty()) aj["metadata"] = meta;
        artifacts.push_back(std::move(aj));
    }
    if (!snapshotPath.empty()) {
        bool hasSnapshotArtifact = false;
        for (const auto& a : artifacts) {
            if (a.is_object() && a.value("kind", "") == "snapshot") hasSnapshotArtifact = true;
        }
        if (!hasSnapshotArtifact) {
            std::error_code ec;
            const int64_t size = std::filesystem::exists(snapshotPath, ec)
                                     ? static_cast<int64_t>(
                                           std::filesystem::file_size(snapshotPath, ec))
                                     : 0;
            artifacts.push_back({
                {"kind", "snapshot"},
                {"path", snapshotPath},
                {"mimeType", "image/jpeg"},
                {"sizeBytes", size},
            });
        }
    }

    const std::string subject = ev.subject().empty() ? ev.label() : ev.subject();
    nlohmann::json source = {
        {"runtime", ev.source_runtime()},
        {"backend", ev.source_backend()},
        {"precision", ev.source_precision()},
        {"operatorType", ev.operator_type()},
        {"nodeId", ev.node_id()},
        {"modelId", ev.model_id()},
    };
    nlohmann::json eventJson = {
        {"id", evId},
        {"schemaVersion", ev.schema_version().empty() ? "1.0" : ev.schema_version()},
        {"eventType", eventType},
        {"category", category},
        {"kind", kind},
        {"severity", severity},
        {"label", ev.label()},
        {"subject", subject},
        {"confidence", ev.confidence()},
        {"objectCount", ev.object_count()},
        {"value", ev.value()},
        {"unit", ev.unit()},
        {"groupKey", ev.group_key()},
        {"deploymentId", ev.deployment_id()},
        {"pipelineId", ev.pipeline_id()},
        {"pipelineVersion", ev.pipeline_version()},
        {"workerId", ev.worker_id()},
        {"frameId", ev.frame_id()},
        {"streamId", ev.stream_id()},
        {"nodeId", ev.node_id()},
        {"traceId", ev.trace_id()},
        {"timestampMs", ts},
        {"durationUs", ev.duration_us()},
        {"notify", ev.notify()},
        {"isHardExample", ev.is_hard_example()},
        {"imageWidth", ev.image_width()},
        {"imageHeight", ev.image_height()},
        {"source", source},
        {"sourceRuntime", ev.source_runtime()},
        {"sourceBackend", ev.source_backend()},
        {"sourcePrecision", ev.source_precision()},
        {"operatorType", ev.operator_type()},
        {"modelId", ev.model_id()},
        {"tags", tags},
        {"artifacts", artifacts},
        {"hasArtifacts", !artifacts.empty()},
        {"payload", payloadJson},
        {"snapshotPath", snapshotPath},
        {"hasSnapshot", !snapshotPath.empty()},
        {"feedback", ""},
    };
    if (!m_store.insertEvent(eventJson)) {
        spdlog::error("Failed to persist event {}", evId);
    }
    processEventLinkage(eventJson);

    if (ev.is_hard_example() && !ev.snapshot_jpeg().empty()) {
        const std::string hxId = "hx_" + framedag_auth::randomHex(6);
        const std::string imgPath =
            (std::filesystem::path(m_cfg.dataDir) / "hard_examples" / (hxId + ".jpg")).string();
        if (!writeFileBytes(imgPath, ev.snapshot_jpeg().data(), ev.snapshot_jpeg().size())) {
            spdlog::warn("Failed to write hard example image {}", imgPath);
        }

        nlohmann::json anns = framedag_core::FramePacket::makeEmptyAnnotations();
        if (payloadJson.contains("detections") && payloadJson["detections"].is_array()) {
            anns["detections"] = payloadJson["detections"];
        } else if (payloadJson.contains("detection") && payloadJson["detection"].is_object()) {
            anns["detections"].push_back(payloadJson["detection"]);
        } else if (payloadJson.contains("bbox")) {
            anns["detections"].push_back(payloadJson["bbox"]);
        }
        if (!m_store.insertHardExample({
                {"id", hxId},
                {"eventId", evId},
                {"pipelineId", ev.pipeline_id()},
                {"deploymentId", ev.deployment_id()},
                {"label", ev.label().empty() ? "unknown" : ev.label()},
                {"confidence", ev.confidence()},
                {"imagePath", imgPath},
                {"imageWidth", ev.image_width()},
                {"imageHeight", ev.image_height()},
                {"annotations", anns},
                {"status", "pending"},
                {"timestampMs", ts},
            })) {
            spdlog::warn("Failed to persist hard example {}", hxId);
        }
    }

    // External consumers never see local snapshot paths; hasSnapshot/snapshotUrl
    // are provided instead.
    nlohmann::json eventPublic = eventJson;
    eventPublic.erase("snapshotPath");
    broadcastEvent(eventPublic);
    if (ev.notify()) {
        enqueueNotification(eventPublic);
    }
}

void ControlPlaneServer::enqueueNotification(const nlohmann::json& event) {
    {
        std::lock_guard<std::mutex> lock(m_notifyMutex);
        constexpr size_t kMaxNotifyQueue = 4096;
        while (m_notifyQueue.size() >= kMaxNotifyQueue) {
            m_notifyQueue.pop_front();
        }
        m_notifyQueue.push_back(event);
    }
    m_notifyCv.notify_one();
}

void ControlPlaneServer::broadcastEvent(const nlohmann::json& event) {
    std::lock_guard<std::mutex> lock(m_eventSubsMutex);
    for (const auto& sub : m_eventSubscribers) {
        bool matched = false;
        {
            std::lock_guard<std::mutex> sl(sub->mutex);
            if (sub->closed) continue;
            if (!sub->deploymentId.empty() &&
                event.value("deploymentId", "") != sub->deploymentId) {
                continue;
            }
            if (!sub->eventType.empty() &&
                !PolicyEngine::wildcardMatch(sub->eventType, event.value("eventType", "")) &&
                !PolicyEngine::wildcardMatch(sub->eventType, event.value("kind", ""))) {
                continue;
            }
            if (!sub->category.empty() &&
                !PolicyEngine::wildcardMatch(sub->category, event.value("category", ""))) {
                continue;
            }
            if (!sub->minSeverity.empty() &&
                framedag_core::severityRank(event.value("severity", "info")) <
                    framedag_core::severityRank(sub->minSeverity)) {
                continue;
            }
            constexpr size_t kMaxSubQueue = 256;
            while (sub->queue.size() >= kMaxSubQueue) sub->queue.pop_front();
            sub->queue.push_back(event);
            matched = true;
        }
        if (matched) sub->cv.notify_one();
    }
}

void ControlPlaneServer::notifyLoop(std::stop_token stopToken) {
    const auto stopping = [&] {
        return stopToken.stop_requested() || !m_running.load(std::memory_order_acquire);
    };
    while (!stopping()) {
        nlohmann::json event;
        {
            std::unique_lock<std::mutex> lock(m_notifyMutex);
            m_notifyCv.wait(lock, [&] { return stopping() || !m_notifyQueue.empty(); });
            if (stopping()) break;
            if (m_notifyQueue.empty()) continue;
            event = std::move(m_notifyQueue.front());
            m_notifyQueue.pop_front();
        }
        const nlohmann::json subs = m_store.listEventSubscriptions(true);
        if (!subs.is_array()) continue;
        for (const auto& sub : subs) {
            if (stopping()) break;
            if (!eventSubscriptionMatches(sub, event)) continue;
            const std::string endpointId = sub.value("id", "");
            const std::string url = sub.value("url", "");
            const std::string secret = sub.value("secret", "");
            const nlohmann::json headers = sub.value("headers", nlohmann::json::object());
            const int timeoutMs = jInt(sub, "timeoutMs", 3000);
            const int maxAttempts = std::max(1, jInt(sub, "maxAttempts", 3));
            const std::string deliveryId = "dl_" + framedag_auth::randomHex(8);
            const int64_t createdAt = nowMs();
            if (!m_store.insertEventDelivery({
                    {"id", deliveryId},
                    {"eventId", event.value("id", "")},
                    {"endpointId", endpointId},
                    {"eventType", event.value("eventType", "")},
                    {"status", "pending"},
                    {"attempts", 0},
                    {"httpStatus", 0},
                    {"responseBody", ""},
                    {"error", ""},
                    {"createdAtMs", createdAt},
                    {"deliveredAtMs", 0},
                })) {
                spdlog::warn("Failed to persist event delivery {} for endpoint {}", deliveryId,
                             endpointId);
            }
            WebhookPostResult lastRes;
            int attempt = 0;
            for (attempt = 1; attempt <= maxAttempts; ++attempt) {
                if (stopping()) break;
                const nlohmann::json payload =
                    buildWebhookPayload(event, deliveryId, attempt, nowMs());
                lastRes = postEventWebhook(url, payload.dump(), secret, headers, timeoutMs,
                                           event.value("id", ""), event.value("eventType", ""),
                                           deliveryId, [this] {
                                               return !m_running.load(std::memory_order_acquire);
                                           });
                if (!m_store.updateEventDelivery(deliveryId, lastRes.ok ? "delivered" : "failed",
                                                 attempt, lastRes.httpStatus, lastRes.responseBody,
                                                 lastRes.error, lastRes.ok ? nowMs() : 0)) {
                    spdlog::warn("Failed to persist event delivery update {}", deliveryId);
                }
                if (lastRes.ok) break;
                if (attempt < maxAttempts) {
                    for (int i = 0; i < attempt * 2 && !stopping(); ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
            }
            if (lastRes.ok) m_eventsNotifiedTotal.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

grpc::Status ControlPlaneServer::GrpcControlImpl::RegisterWorker(
    grpc::ServerContext* /*context*/,
    const framedag::worker::WorkerInfo* request,
    framedag::common::StatusReply* response) {
    WorkerRecord w;
    w.id = request->worker_id();
    w.host = request->host().empty() ? "127.0.0.1" : request->host();
    w.grpcPort = request->grpc_port();
    w.cpuCores = request->cpu_cores();
    w.memoryTotalMb = request->memory_total_mb();
    w.gpuInfo = request->gpu_info();
    w.backends = nlohmann::json::array();
    for (const auto& b : request->backends()) w.backends.push_back(b);
    w.operators = nlohmann::json::array();
    for (const auto& op : request->operators()) w.operators.push_back(operatorProtoToJson(op));
    w.cpuLoad = request->cpu_load();
    w.activeDeployments = request->active_deployments();
    w.uptimeSec = request->uptime_sec();
    w.status = "online";
    w.lastSeenMs = nowMs();

    const bool persisted = m_owner->m_store.upsertWorker(w);
    if (persisted) {
        spdlog::info("Worker registered: {} ({}:{}, {} ops)", w.id, w.host, w.grpcPort,
                     w.operators.size());
    } else {
        spdlog::error("Failed to persist worker registration for {}", w.id);
    }
    response->set_ok(persisted);
    response->set_message(persisted ? "registered" : "persist_failed");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::Heartbeat(
    grpc::ServerContext* /*context*/,
    const framedag::worker::HeartbeatRequest* request,
    framedag::common::StatusReply* response) {
    const bool updated = m_owner->m_store.updateWorkerHeartbeat(
        request->worker_id(), request->cpu_load(), request->active_deployments(),
        request->total_fps(), request->uptime_sec(), nowMs());
    response->set_ok(updated);
    response->set_message(updated ? "ok" : "worker_not_registered");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::ReportEvent(
    grpc::ServerContext* /*context*/,
    const framedag::common::FrameDAGEvent* request,
    framedag::common::StatusReply* response) {
    m_owner->handleReportEvent(*request);

    // Evaluate cross-stream visual cascade rules
    auto deps = m_owner->m_store.listDeployments();
    nlohmann::json polMap = nlohmann::json::object();
    for (const auto& p : m_owner->m_store.listPolicies()) {
        polMap[p.value("id", "")] = p;
    }
    auto woken = m_owner->m_policyEngine.onFrameDAGEvent(
        request->deployment_id(), request->kind(), request->confidence(), deps, polMap, nowMs(),
        request->event_type());
    for (const auto& depId : woken) {
        if (auto d = m_owner->m_store.findDeployment(depId)) {
            m_owner->reconcileDeployment(*d, true);
        }
    }

    response->set_ok(true);
    response->set_message("event_recorded");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::ReportStreamStatus(
    grpc::ServerContext* /*context*/,
    const framedag::common::StreamStatusEvent* request,
    framedag::common::StatusReply* response) {
    const int64_t ts = request->timestamp_ms() > 0 ? request->timestamp_ms() : nowMs();
    const bool updated = m_owner->m_store.updateStreamStatus(
        request->stream_id(), request->status(), request->fps(), request->bitrate_kbps(),
        request->width(), request->height(), request->codec(), request->last_error(),
        request->status() == "online" ? ts : 0);
    if (!updated) {
        spdlog::warn("Stream status update ignored for unknown stream {}", request->stream_id());
    }
    response->set_ok(true);
    response->set_message("status_updated");
    return grpc::Status::OK;
}

void ControlPlaneServer::handleWsEventsUpgrade(tcp::socket socket,
                                               http::request<http::string_body>& req,
                                               const QueryMap& query,
                                               const std::string& authHeader,
                                               const std::string& cors) {
    boost::system::error_code ec;
    auto principal = authenticate(authHeader, queryValue(query, "token"));
    if (!principal.authenticated || !principal.hasScope("events:read")) {
        auto r = makeJsonResp(http::status::unauthorized, {{"error", "unauthorized"}}, cors);
        http::write(socket, r, ec);
        return;
    }
    auto sub = std::make_shared<EventWsSubscriber>();
    sub->deploymentId = queryValue(query, "deploymentId");
    sub->eventType = queryValue(query, "eventType");
    sub->category = queryValue(query, "category");
    sub->minSeverity = queryValue(query, "minSeverity", "info");
    {
        std::lock_guard<std::mutex> lock(m_eventSubsMutex);
        m_eventSubscribers.push_back(sub);
    }
    struct UnsubGuard {
        ControlPlaneServer* self;
        std::shared_ptr<EventWsSubscriber> sub;
        ~UnsubGuard() {
            std::lock_guard<std::mutex> lock(self->m_eventSubsMutex);
            auto& v = self->m_eventSubscribers;
            v.erase(std::remove(v.begin(), v.end(), sub), v.end());
        }
    } unsubGuard{this, sub};

    m_wsClientsActive.fetch_add(1, std::memory_order_relaxed);
    struct ActiveGuard {
        std::atomic<uint64_t>& c;
        ~ActiveGuard() { c.fetch_sub(1, std::memory_order_relaxed); }
    } activeGuard{m_wsClientsActive};

    try {
        websocket::stream<tcp::socket> ws(std::move(socket));
        ws.accept(req, ec);
        if (ec) return;
        ws.text(true);
        const nlohmann::json hello = {
            {"type", "subscribed"},
            {"filters",
             {{"deploymentId", sub->deploymentId},
              {"eventType", sub->eventType},
              {"category", sub->category},
              {"minSeverity", sub->minSeverity}}},
        };
        ws.write(net::buffer(hello.dump()), ec);
        while (m_running.load(std::memory_order_acquire) && !ec) {
            nlohmann::json ev;
            {
                std::unique_lock<std::mutex> sl(sub->mutex);
                sub->cv.wait_for(sl, std::chrono::milliseconds(250), [&] {
                    return sub->closed || !m_running.load(std::memory_order_acquire) ||
                           !sub->queue.empty();
                });
                if (sub->closed || !m_running.load(std::memory_order_acquire)) {
                    break;
                }
                if (sub->queue.empty()) continue;
                ev = std::move(sub->queue.front());
                sub->queue.pop_front();
            }
            const nlohmann::json msg = {{"type", "event"}, {"event", ev}};
            ws.write(net::buffer(msg.dump()), ec);
        }
        boost::system::error_code cec;
        ws.close(websocket::close_code::normal, cec);
    } catch (const std::exception&) {
        // Client closed connection
    }
}

void ControlPlaneServer::handleWsOverlayUpgrade(tcp::socket socket,
                                                http::request<http::string_body>& req,
                                                const std::string& deploymentId,
                                                const QueryMap& query,
                                                const std::string& authHeader,
                                                const std::string& cors) {
    boost::system::error_code ec;
    auto principal = authenticate(authHeader, queryValue(query, "token"));
    auto dep = m_store.findDeployment(deploymentId);
    if (!principal.authenticated || !principal.hasScope("deployments:read") || !dep) {
        auto r = makeJsonResp(http::status::unauthorized, {{"error", "unauthorized_or_not_found"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }
    const std::string workerAddr = resolveWorkerAddress(dep->value("workerId", ""));
    if (workerAddr.empty()) {
        auto r = makeJsonResp(http::status::service_unavailable, {{"error", "no_worker_available"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }

    m_wsClientsActive.fetch_add(1, std::memory_order_relaxed);
    struct Guard {
        std::atomic<uint64_t>& c;
        ~Guard() { c.fetch_sub(1, std::memory_order_relaxed); }
    } g{m_wsClientsActive};

    try {
        websocket::stream<tcp::socket> ws(std::move(socket));
        ws.accept(req, ec);
        if (ec) return;
        ws.text(true);

        auto stub = getWorkerStub(workerAddr);
        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::hours(24));
        {
            std::lock_guard<std::mutex> lock(m_streamRpcMutex);
            m_streamRpcContexts.insert(&ctx);
        }
        struct RpcGuard {
            ControlPlaneServer* self;
            grpc::ClientContext* ctx;
            ~RpcGuard() {
                std::lock_guard<std::mutex> lock(self->m_streamRpcMutex);
                self->m_streamRpcContexts.erase(ctx);
            }
        } rpcGuard{this, &ctx};

        framedag::worker::OverlayFrameRequest oreq;
        oreq.set_deployment_id(deploymentId);
        auto reader = stub->StreamOverlay(&ctx, oreq);
        framedag::worker::OverlayFrame frame;
        while (m_running.load(std::memory_order_acquire) && reader->Read(&frame)) {
            nlohmann::json frameEvents = nlohmann::json::array();
            for (const auto& e : frame.events()) {
                frameEvents.push_back(protoEventToPublicJson(e));
            }
            nlohmann::json msg = {
                {"deploymentId", frame.deployment_id()},
                {"frameId", frame.frame_id()},
                {"timestampMs", frame.timestamp_ms()},
                {"width", frame.width()},
                {"height", frame.height()},
                {"fps", frame.fps()},
                {"droppedFrames", frame.dropped_frames()},
                {"previewJpegBase64", framedag_auth::base64Encode(frame.preview_jpeg())},
                {"annotations", parseJsonSafe(frame.annotations_json(), nlohmann::json::object())},
                {"nodeTimings", parseJsonSafe(frame.node_timings_json(), nlohmann::json::object())},
                {"activationState", frame.activation_state()},
                {"activationReason", frame.activation_reason()},
                {"alertEnabled", frame.alert_enabled()},
                {"events", std::move(frameEvents)},
            };
            ws.write(net::buffer(msg.dump()), ec);
            if (ec) {
                ctx.TryCancel();
                break;
            }
        }
        ctx.TryCancel();
        boost::system::error_code cec;
        ws.close(websocket::close_code::normal, cec);
    } catch (const std::exception&) {
        // Client closed connection
    }
}

void ControlPlaneServer::handleWsStreamPreviewUpgrade(tcp::socket socket,
                                                      http::request<http::string_body>& req,
                                                      const std::string& streamId,
                                                      const QueryMap& query,
                                                      const std::string& authHeader,
                                                      const std::string& cors) {
    boost::system::error_code ec;
    auto principal = authenticate(authHeader, queryValue(query, "token"));
    auto streamDoc = m_store.findStream(streamId, true);
    if (!principal.authenticated || !principal.hasScope("streams:read") || !streamDoc) {
        auto r = makeJsonResp(http::status::unauthorized, {{"error", "unauthorized_or_not_found"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }
    auto waddr = resolveWorkerAddress(streamDoc->value("workerId", ""));
    if (waddr.empty()) {
        auto r = makeJsonResp(http::status::service_unavailable, {{"error", "no_worker_available"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }
    auto stub = getWorkerStub(waddr);
    // Ensure stream is started before previewing
    {
        grpc::ClientContext sctx;
        setRpcDeadline(sctx, std::chrono::seconds(5));
        framedag::worker::StreamConfigRequest sreq;
        fillStreamConfigProto(*streamDoc, &sreq);
        framedag::common::StatusReply srep;
        stub->StartStream(&sctx, sreq, &srep);
    }

    try {
        websocket::stream<tcp::socket> ws(std::move(socket));
        ws.accept(req, ec);
        if (ec) return;
        ws.text(true);

        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::hours(24));
        {
            std::lock_guard<std::mutex> lock(m_streamRpcMutex);
            m_streamRpcContexts.insert(&ctx);
        }
        struct RpcGuard {
            ControlPlaneServer* self;
            grpc::ClientContext* ctx;
            ~RpcGuard() {
                std::lock_guard<std::mutex> lock(self->m_streamRpcMutex);
                self->m_streamRpcContexts.erase(ctx);
            }
        } rpcGuard{this, &ctx};

        framedag::worker::StreamIdRequest preq;
        preq.set_stream_id(streamId);
        auto reader = stub->StreamPreview(&ctx, preq);
        framedag::worker::OverlayFrame frame;
        while (m_running.load(std::memory_order_acquire) && reader->Read(&frame)) {
            nlohmann::json msg = {
                {"streamId", streamId},
                {"frameId", frame.frame_id()},
                {"timestampMs", frame.timestamp_ms()},
                {"width", frame.width()},
                {"height", frame.height()},
                {"fps", frame.fps()},
                {"previewJpegBase64", framedag_auth::base64Encode(frame.preview_jpeg())},
            };
            ws.write(net::buffer(msg.dump()), ec);
            if (ec) {
                ctx.TryCancel();
                break;
            }
        }
        ctx.TryCancel();
        ws.close(websocket::close_code::normal, ec);
    } catch (const std::exception&) {
        // Client closed connection
    }
}


} // namespace framedag_cp
