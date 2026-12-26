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

bool ControlPlaneServer::handleEventRoutes(RequestContext& rc) {
    // Events (unified Event v1 query, analytics, export, artifacts & subscriptions)
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events") {
        if (!rc.requireScope("events:read")) return true;
        framedag_cp::EventQuery q;
        q.deploymentId = rc.query.count("deploymentId") ? rc.query["deploymentId"] : "";
        q.pipelineId = rc.query.count("pipelineId") ? rc.query["pipelineId"] : "";
        q.kind = rc.query.count("kind") ? rc.query["kind"] : "";
        q.eventType = rc.query.count("eventType") ? rc.query["eventType"]
                                               : (rc.query.count("event_type") ? rc.query["event_type"] : "");
        q.category = rc.query.count("category") ? rc.query["category"] : "";
        q.severity = rc.query.count("severity") ? rc.query["severity"] : "";
        q.sourceRuntime = rc.query.count("sourceRuntime") ? rc.query["sourceRuntime"]
                                                       : (rc.query.count("source_runtime") ? rc.query["source_runtime"] : "");
        q.sourceBackend = rc.query.count("sourceBackend") ? rc.query["sourceBackend"]
                                                       : (rc.query.count("source_backend") ? rc.query["source_backend"] : "");
        q.operatorType = rc.query.count("operatorType") ? rc.query["operatorType"]
                                                     : (rc.query.count("operator_type") ? rc.query["operator_type"] : "");
        q.nodeId = rc.query.count("nodeId") ? rc.query["nodeId"] : (rc.query.count("node_id") ? rc.query["node_id"] : "");
        q.streamId = rc.query.count("streamId") ? rc.query["streamId"] : (rc.query.count("stream_id") ? rc.query["stream_id"] : "");
        q.label = rc.query.count("label") ? rc.query["label"] : "";
        q.groupKey = rc.query.count("groupKey") ? rc.query["groupKey"] : (rc.query.count("group_key") ? rc.query["group_key"] : "");
        q.search = rc.query.count("search") ? rc.query["search"] : (rc.query.count("q") ? rc.query["q"] : "");
        q.order = rc.query.count("order") ? rc.query["order"] : "desc";
        int64_t limitVal = 100, offsetVal = 0, fromMsVal = 0, toMsVal = 0;
        if (!rc.queryInt("limit", 100, 1, 5000, limitVal) ||
            !rc.queryInt("offset", 0, 0, 100000000, offsetVal) ||
            !rc.queryInt("fromMs", 0, 0, std::numeric_limits<int64_t>::max(), fromMsVal) ||
            !rc.queryInt("toMs", 0, 0, std::numeric_limits<int64_t>::max(), toMsVal)) {
            return true;
        }
        double minConf = -1.0;
        double maxConf = -1.0;
        if (!rc.queryDouble("minConfidence", -1.0, minConf) ||
            !rc.queryDouble("maxConfidence", -1.0, maxConf)) {
            return true;
        }
        q.limit = static_cast<int>(limitVal);
        q.offset = static_cast<int>(offsetVal);
        q.minConfidence = minConf;
        q.maxConfidence = maxConf;
        q.fromMs = fromMsVal;
        q.toMs = toMsVal;
        int total = 0;
        auto events = m_store.listEvents(q, &total);
        rc.send(makeJsonResp(http::status::ok,
                          {{"events", events},
                           {"total", total},
                           {"count", events.size()},
                           {"limit", q.limit},
                           {"offset", q.offset}},
                          rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/stats") {
        if (!rc.requireScope("events:read")) return true;
        framedag_cp::EventQuery q;
        q.deploymentId = rc.query.count("deploymentId") ? rc.query["deploymentId"] : "";
        q.pipelineId = rc.query.count("pipelineId") ? rc.query["pipelineId"] : "";
        q.kind = rc.query.count("kind") ? rc.query["kind"] : "";
        q.eventType = rc.query.count("eventType") ? rc.query["eventType"] : "";
        q.category = rc.query.count("category") ? rc.query["category"] : "";
        q.severity = rc.query.count("severity") ? rc.query["severity"] : "";
        q.sourceRuntime = rc.query.count("sourceRuntime") ? rc.query["sourceRuntime"] : "";
        q.sourceBackend = rc.query.count("sourceBackend") ? rc.query["sourceBackend"] : "";
        q.operatorType = rc.query.count("operatorType") ? rc.query["operatorType"] : "";
        q.nodeId = rc.query.count("nodeId") ? rc.query["nodeId"] : "";
        q.streamId = rc.query.count("streamId") ? rc.query["streamId"] : "";
        q.label = rc.query.count("label") ? rc.query["label"] : "";
        q.search = rc.query.count("search") ? rc.query["search"] : "";
        int64_t bucketMs = 60000;
        if (!rc.queryInt("bucketMs", 60000, 1000, 86400000, bucketMs)) return true;
        auto stats = m_store.queryEventStats(q, bucketMs);
        rc.send(makeJsonResp(http::status::ok, stats, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/export") {
        if (!rc.requireScope("events:read")) return true;
        framedag_cp::EventQuery q;
        q.deploymentId = rc.query.count("deploymentId") ? rc.query["deploymentId"] : "";
        q.eventType = rc.query.count("eventType") ? rc.query["eventType"] : "";
        q.kind = rc.query.count("kind") ? rc.query["kind"] : "";
        q.severity = rc.query.count("severity") ? rc.query["severity"] : "";
        q.search = rc.query.count("search") ? rc.query["search"] : "";
        int64_t fromMsVal = 0, toMsVal = 0, limitVal = 1000;
        if (!rc.queryInt("fromMs", 0, 0, std::numeric_limits<int64_t>::max(), fromMsVal) ||
            !rc.queryInt("toMs", 0, 0, std::numeric_limits<int64_t>::max(), toMsVal) ||
            !rc.queryInt("limit", 1000, 1, 5000, limitVal)) {
            return true;
        }
        q.fromMs = fromMsVal;
        q.toMs = toMsVal;
        q.limit = static_cast<int>(limitVal);
        const std::string fmt = rc.query.count("format") ? rc.query["format"] : "jsonl";
        if (fmt == "json") {
            int total = 0;
            auto events = m_store.listEvents(q, &total);
            rc.send(makeJsonResp(http::status::ok,
                              {{"events", events}, {"total", total}, {"format", "json"}}, rc.cors));
            return true;
        }
        auto events = m_store.listEvents(q, nullptr);
        std::ostringstream oss;
        for (const auto& ev : events) oss << ev.dump() << "\n";
        rc.send(makeBinaryResp(http::status::ok, "application/x-ndjson", oss.str(), "", rc.cors));
        return true;
    }
    // Event webhook subscriptions CRUD + delivery history
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/subscriptions") {
        if (!rc.requireScope("events:read")) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"subscriptions", m_store.listEventSubscriptions(false)}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/events/subscriptions") {
        if (!rc.requireScope("events:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string url = body.value("url", "");
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
            rc.send(makeJsonResp(http::status::bad_request,
                              {{"error", "invalid_url"},
                               {"detail", "url must start with http:// or https://"}},
                              rc.cors));
            return true;
        }
        const std::string id = body.value("id", "sub_" + framedag_auth::randomHex(6));
        body["id"] = id;
        if (!m_store.insertEventSubscription(body)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                              {{"error", "insert_failed"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                               "event.subscription_create", id, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created,
                          *m_store.findEventSubscription(id, false), rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/deliveries") {
        if (!rc.requireScope("events:read")) return true;
        const std::string evId = rc.query.count("eventId") ? rc.query["eventId"] : "";
        const std::string epId = rc.query.count("endpointId") ? rc.query["endpointId"] : "";
        int64_t limit = 100;
        if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"deliveries",
                            m_store.listEventDeliveries(evId, epId, static_cast<int>(limit))}},
                          rc.cors));
        return true;
    }
    {
        static const std::regex subItemRe("^/v1/events/subscriptions/([^/]+)$");
        static const std::regex subDeliveriesRe("^/v1/events/subscriptions/([^/]+)/deliveries$");
        static const std::regex subTestRe("^/v1/events/subscriptions/([^/]+)/test$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, subItemRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto sub = m_store.findEventSubscription(m[1].str(), false);
            if (!sub) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *sub, rc.cors));
            return true;
        }
        if ((rc.req.method() == http::verb::put || rc.req.method() == http::verb::patch) &&
            std::regex_match(rc.path, m, subItemRe)) {
            if (!rc.requireScope("events:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            if (body.contains("url") && body["url"].is_string()) {
                const std::string url = body["url"].get<std::string>();
                if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
                    rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_url"}},
                                      rc.cors));
                    return true;
                }
            }
            if (!m_store.updateEventSubscription(m[1].str(), body)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "event.subscription_update", m[1].str(), "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok,
                              *m_store.findEventSubscription(m[1].str(), false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, subItemRe)) {
            if (!rc.requireScope("events:write")) return true;
            const bool ok = m_store.deleteEventSubscription(m[1].str());
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                              {{"ok", ok}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, subDeliveriesRe)) {
            if (!rc.requireScope("events:read")) return true;
            int64_t limit = 100;
            if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
            rc.send(makeJsonResp(http::status::ok,
                              {{"deliveries", m_store.listEventDeliveries(
                                                   "", m[1].str(), static_cast<int>(limit))}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, subTestRe)) {
            if (!rc.requireScope("events:write")) return true;
            auto sub = m_store.findEventSubscription(m[1].str(), true);
            if (!sub) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            const std::string testEvId = "ev_test_" + framedag_auth::randomHex(4);
            nlohmann::json testEvent = {
                {"id", testEvId},
                {"schemaVersion", "1.0"},
                {"eventType", "system.webhook_test"},
                {"category", "system"},
                {"kind", "system.webhook_test"},
                {"severity", "info"},
                {"label", "webhook_test"},
                {"subject", "webhook_test"},
                {"confidence", 1.0},
                {"deploymentId", ""},
                {"pipelineId", ""},
                {"workerId", ""},
                {"timestampMs", nowMs()},
                {"notify", true},
                {"hasSnapshot", false},
                {"artifacts", nlohmann::json::array()},
                {"tags", nlohmann::json::array({"test"})},
                {"payload", {{"message", "FrameDAG webhook test"}}},
                {"source", {{"runtime", "system"}, {"operatorType", "event_subscription_test"}}},
            };
            const std::string deliveryId = "dl_" + framedag_auth::randomHex(8);
            const nlohmann::json payload =
                framedag_cp::buildWebhookPayload(testEvent, deliveryId, 1, nowMs());
            auto res = framedag_cp::postEventWebhook(
                sub->value("url", ""), payload.dump(), sub->value("secret", ""),
                sub->value("headers", nlohmann::json::object()),
                sub->value("timeoutMs", 3000), testEvId, "system.webhook_test", deliveryId);
            if (!m_store.insertEventDelivery({
                    {"id", deliveryId},
                    {"eventId", testEvId},
                    {"endpointId", sub->value("id", "")},
                    {"eventType", "system.webhook_test"},
                    {"status", res.ok ? "delivered" : "failed"},
                    {"attempts", 1},
                    {"httpStatus", res.httpStatus},
                    {"responseBody", res.responseBody},
                    {"error", res.error},
                    {"createdAtMs", nowMs()},
                    {"deliveredAtMs", res.ok ? nowMs() : 0},
                })) {
                spdlog::warn("Failed to persist webhook test delivery {}", deliveryId);
            }
            rc.send(makeJsonResp(res.ok ? http::status::ok : http::status::bad_gateway,
                              {{"ok", res.ok},
                               {"httpStatus", res.httpStatus},
                               {"responseBody", res.responseBody},
                               {"error", res.error}},
                              rc.cors));
            return true;
        }
    }
    {
        static const std::regex evItemRe("^/v1/events/([^/]+)$");
        static const std::regex evSnapRe("^/v1/events/([^/]+)/snapshot$");
        static const std::regex evFbRe("^/v1/events/([^/]+)/feedback$");
        static const std::regex evArtifactRe("^/v1/events/([^/]+)/artifacts/([^/]+)$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, evItemRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}}, rc.cors));
                return true;
            }
            auto out = *ev;
            out.erase("snapshotPath");
            rc.send(makeJsonResp(http::status::ok, out, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, evItemRe)) {
            if (!rc.requireScope("events:write")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}}, rc.cors));
                return true;
            }
            const std::string sp = ev->value("snapshotPath", "");
            const bool ok = m_store.deleteEvent(m[1].str());
            if (ok && !sp.empty()) {
                std::error_code dec;
                if (!std::filesystem::remove(sp, dec) && dec) {
                    spdlog::warn("Failed to remove event snapshot {}: {}", sp, dec.message());
                }
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                              {{"ok", ok}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, evSnapRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev || ev->value("snapshotPath", "").empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "snapshot_not_found"}},
                                  rc.cors));
                return true;
            }
            auto bytes = readFileBytes(ev->value("snapshotPath", ""));
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "snapshot_missing"}},
                                  rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, evArtifactRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}}, rc.cors));
                return true;
            }
            const std::string kind = m[2].str();
            std::string artifactPath;
            std::string mime = "application/octet-stream";
            for (const auto& a : (*ev)["artifacts"]) {
                if (a.is_object() && a.value("kind", "") == kind) {
                    artifactPath = a.value("path", "");
                    if (!a.value("mimeType", "").empty()) mime = a.value("mimeType", "");
                    break;
                }
            }
            if (artifactPath.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "artifact_not_found"}},
                                  rc.cors));
                return true;
            }
            std::error_code pe;
            auto canon = std::filesystem::weakly_canonical(artifactPath, pe);
            auto rootAllows = [](const std::string& p, const std::string& root) {
                if (root.empty()) return false;
                if (p == root) return true;
                std::string prefix = root;
                if (prefix.back() != '/') prefix.push_back('/');
                return p.rfind(prefix, 0) == 0;
            };
            const std::string cp = pe ? artifactPath : canon.string();
            bool allowed = false;
            auto dataRoot = std::filesystem::weakly_canonical(m_cfg.dataDir, pe);
            if (!pe && rootAllows(cp, dataRoot.string())) allowed = true;
            if (!allowed && cp.rfind("/tmp/framedag_", 0) == 0) allowed = true;
            if (const char* envRoots = std::getenv("FRAMEDAG_ARTIFACT_ROOTS");
                !allowed && envRoots && *envRoots) {
                std::string roots = envRoots;
                size_t pos = 0;
                while (pos <= roots.size()) {
                    size_t sep = roots.find(':', pos);
                    std::string r = roots.substr(
                        pos, sep == std::string::npos ? std::string::npos : sep - pos);
                    if (!r.empty()) {
                        std::error_code re;
                        auto canonicalRoot = std::filesystem::weakly_canonical(r, re);
                        if (!re && rootAllows(cp, canonicalRoot.string())) {
                            allowed = true;
                            break;
                        }
                    }
                    if (sep == std::string::npos) break;
                    pos = sep + 1;
                }
            }
            if (!allowed) {
                rc.send(makeJsonResp(http::status::forbidden,
                                  {{"error", "artifact_outside_allowed_roots"}}, rc.cors));
                return true;
            }
            auto bytes = readFileBytes(cp);
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "artifact_missing"}},
                                  rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, mime, std::move(bytes), "", rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, evFbRe)) {
            if (!rc.requireScope("events:write")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}},
                                  rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string fb = body.value("feedback", "confirm");
            const bool addHard = (fb == "add_hard_example" || body.value("addHardExample", false));
            if (!m_store.updateEventFeedback(m[1].str(), fb, addHard)) {
                spdlog::warn("Failed to persist event feedback for {}", m[1].str());
            }
            if (addHard && !ev->value("snapshotPath", "").empty()) {
                const std::string hxId = "hx_" + framedag_auth::randomHex(6);
                const std::string dstPath =
                    (std::filesystem::path(m_cfg.dataDir) / "hard_examples" / (hxId + ".jpg"))
                        .string();
                std::error_code ec;
                if (!std::filesystem::copy_file(ev->value("snapshotPath", ""), dstPath,
                                                std::filesystem::copy_options::overwrite_existing,
                                                ec)) {
                    spdlog::warn("Failed to copy hard example snapshot to {}: {}", dstPath,
                                 ec.message());
                }
                if (!m_store.insertHardExample({
                        {"id", hxId},
                        {"eventId", m[1].str()},
                        {"pipelineId", ev->value("pipelineId", "")},
                        {"deploymentId", ev->value("deploymentId", "")},
                        {"label", ev->value("label", "unknown")},
                        {"confidence", ev->value("confidence", 0.0)},
                        {"imagePath", dstPath},
                        {"imageWidth", ev->value("imageWidth", 0)},
                        {"imageHeight", ev->value("imageHeight", 0)},
                        {"annotations", ev->value("payload", nlohmann::json::object())},
                        {"status", "curated"},
                        {"timestampMs", nowMs()},
                    })) {
                    spdlog::warn("Failed to persist hard example {}", hxId);
                }
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findEvent(m[1].str()), rc.cors));
            return true;
        }
    }
    return false;
}

bool ControlPlaneServer::handleHardExampleExportRoutes(RequestContext& rc) {
    // Hard examples & dataset export
    if (rc.req.method() == http::verb::get && rc.path == "/v1/hard-examples") {
        if (!rc.requireScope("events:read")) return true;
        const std::string st = rc.query.count("status") ? rc.query["status"] : "";
        int64_t limit = 200;
        if (!rc.queryInt("limit", 200, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"items", m_store.listHardExamples(st, static_cast<int>(limit))}},
                          rc.cors));
        return true;
    }
    {
        static const std::regex hxImgRe("^/v1/hard-examples/([^/]+)/image$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, hxImgRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto hx = m_store.findHardExample(m[1].str());
            if (!hx) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            auto bytes = readFileBytes(hx->value("imagePath", ""));
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "image_missing"}}, rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", rc.cors));
            return true;
        }
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/hard-examples/export") {
        if (!rc.requireScope("datasets:export")) return true;
        const std::string fmt = rc.query.count("format") ? rc.query["format"] : "yolo";
        auto items = m_store.listHardExamples("", 500);
        framedag_core::ZipWriter zip;

        if (fmt == "coco") {
            nlohmann::json images = nlohmann::json::array();
            nlohmann::json annotations = nlohmann::json::array();
            std::unordered_map<std::string, int> catMap;
            nlohmann::json categories = nlohmann::json::array();
            int imgId = 1;
            int annId = 1;
            for (const auto& item : items) {
                auto full = m_store.findHardExample(item.value("id", ""));
                if (!full) continue;
                const std::string imgBytes = readFileBytes(full->value("imagePath", ""));
                if (imgBytes.empty()) continue;
                const std::string fname = item.value("id", "") + ".jpg";
                zip.addFile("images/" + fname,
                            reinterpret_cast<const uint8_t*>(imgBytes.data()), imgBytes.size());
                const int w = full->value("imageWidth", 640);
                const int h = full->value("imageHeight", 360);
                images.push_back(
                    {{"id", imgId}, {"file_name", fname}, {"width", w}, {"height", h}});
                auto anns = framedag_core::FramePacket::toCocoAnnotations(
                    imgId, (*full)["annotations"], w, h, annId);
                for (auto& a : anns) {
                    const std::string lbl = full->value("label", "object");
                    if (!catMap.count(lbl)) {
                        int cid = static_cast<int>(catMap.size()) + 1;
                        catMap[lbl] = cid;
                        categories.push_back({{"id", cid}, {"name", lbl}});
                    }
                    a["category_id"] = catMap[lbl];
                    annotations.push_back(std::move(a));
                }
                ++imgId;
            }
            if (categories.empty()) {
                categories.push_back({{"id", 1}, {"name", "object"}});
            }
            nlohmann::json coco = {
                {"images", images},
                {"annotations", annotations},
                {"categories", categories},
            };
            zip.addText("annotations/instances.json", coco.dump(2));
        } else {
            std::vector<std::string> classes;
            std::unordered_map<std::string, int> clsIdx;
            for (const auto& item : items) {
                auto full = m_store.findHardExample(item.value("id", ""));
                if (!full) continue;
                const std::string imgBytes = readFileBytes(full->value("imagePath", ""));
                if (imgBytes.empty()) continue;
                const std::string id = item.value("id", "");
                const std::string lbl = full->value("label", "object");
                if (!clsIdx.count(lbl)) {
                    clsIdx[lbl] = static_cast<int>(classes.size());
                    classes.push_back(lbl);
                }
                zip.addFile("images/train/" + id + ".jpg",
                            reinterpret_cast<const uint8_t*>(imgBytes.data()), imgBytes.size());
                const std::string txt = framedag_core::FramePacket::toYoloTxt(
                    (*full)["annotations"], full->value("imageWidth", 640),
                    full->value("imageHeight", 360));
                zip.addText("labels/train/" + id + ".txt", txt);
            }
            std::ostringstream yaml;
            yaml << "path: .\ntrain: images/train\nval: images/train\nnames:\n";
            for (size_t i = 0; i < classes.size(); ++i) {
                yaml << "  " << i << ": " << classes[i] << "\n";
            }
            zip.addText("data.yaml", yaml.str());
        }

        auto zipBytes = zip.finalize();
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "dataset.export", fmt,
                               "ok", std::to_string(items.size()) + " items")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        std::string body(reinterpret_cast<const char*>(zipBytes.data()), zipBytes.size());
        rc.send(makeBinaryResp(http::status::ok, "application/zip", std::move(body),
                            "attachment; filename=\"framedag_" + fmt + ".zip\"", rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/hard-examples/auto-collect") {
        if (!rc.requireScope("datasets:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }
        const std::string datasetId = body.value("datasetId", "");
        if (datasetId.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "dataset_id_required"}},
                                 rc.cors));
            return true;
        }
        auto ds = m_store.findDataset(datasetId);
        if (!ds) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "dataset_not_found"}},
                                 rc.cors));
            return true;
        }

        const std::string reqVersionId = body.value("versionId", "");
        nlohmann::json version;
        if (!reqVersionId.empty()) {
            auto v = m_store.findDatasetVersion(reqVersionId, true);
            if (!v || v->value("datasetId", "") != datasetId) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "version_not_found"}},
                                     rc.cors));
                return true;
            }
            if (v->value("status", "") != "draft") {
                rc.send(makeJsonResp(http::status::conflict, {{"error", "version_frozen"}},
                                     rc.cors));
                return true;
            }
            version = *v;
        } else {
            auto existingVers = m_store.listDatasetVersions(datasetId);
            int maxVer = 0;
            bool foundDraft = false;
            for (const auto& ev : existingVers) {
                if (!ev.is_object()) continue;
                maxVer = std::max(maxVer, ev.value("version", 0));
                if (!foundDraft && ev.value("status", "") == "draft") {
                    auto full = m_store.findDatasetVersion(ev.value("id", ""), true);
                    if (full) {
                        version = *full;
                        foundDraft = true;
                    }
                }
            }
            if (!foundDraft) {
                version = nlohmann::json({
                    {"id", "dsv_" + framedag_auth::randomHex(12)},
                    {"datasetId", datasetId},
                    {"version", maxVer + 1},
                    {"status", "draft"},
                    {"task", ds->value("task", "detection")},
                    {"labels", ds->value("labels", nlohmann::json::array())},
                    {"samples", nlohmann::json::array()},
                    {"source", "hard_example_loop"},
                    {"note", "Auto-collected hard examples"},
                    {"createdAt", nowMs()},
                });
            }
        }

        const std::string versionId = version.value("id", "");
        const std::filesystem::path samplesDir = std::filesystem::absolute(
            std::filesystem::path(m_cfg.dataDir) / "datasets" / datasetId / versionId / "samples");
        std::error_code ec;
        std::filesystem::create_directories(samplesDir, ec);
        if (ec) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "dataset_dir_failed"}}, rc.cors));
            return true;
        }

        nlohmann::json labels = version.value("labels", nlohmann::json::array());
        nlohmann::json samples = version.value("samples", nlohmann::json::array());
        std::unordered_set<std::string> labelSet;
        for (const auto& l : labels) {
            if (l.is_string()) labelSet.insert(l.get<std::string>());
        }

        std::unordered_set<std::string> filterIds;
        if (body.contains("hardExampleIds") && body["hardExampleIds"].is_array()) {
            for (const auto& idv : body["hardExampleIds"]) {
                if (idv.is_string()) filterIds.insert(idv.get<std::string>());
            }
        }
        const bool autoLabel = body.value("autoLabel", true);
        const std::string statusFilter =
            body.value("status", filterIds.empty() ? "pending" : "");
        const bool hasMinConf = body.contains("minConfidence") && body["minConfidence"].is_number();
        const bool hasMaxConf = body.contains("maxConfidence") && body["maxConfidence"].is_number();
        const double minConf = hasMinConf ? body["minConfidence"].get<double>() : 0.0;
        const double maxConf = hasMaxConf ? body["maxConfidence"].get<double>() : 1.0;

        auto allHx = m_store.listHardExamples(statusFilter, 500);
        int imported = 0;
        int skipped = 0;
        for (const auto& item : allHx) {
            if (!item.is_object()) continue;
            const std::string hxId = item.value("id", "");
            if (!filterIds.empty() && !filterIds.count(hxId)) continue;
            const double conf = item.value("confidence", 0.5);
            if (hasMinConf && conf < minConf) continue;
            if (hasMaxConf && conf > maxConf) continue;
            auto full = m_store.findHardExample(hxId);
            if (!full) {
                ++skipped;
                continue;
            }
            const std::string bytes = readFileBytes(full->value("imagePath", ""));
            if (bytes.empty()) {
                ++skipped;
                continue;
            }
            const size_t idx = samples.size();
            const auto dst = samplesDir / ("sample_" + std::to_string(idx) + ".img");
            if (!writeFileBytes(dst.string(), bytes.data(), bytes.size())) {
                ++skipped;
                continue;
            }
            std::string lbl = autoLabel ? full->value("label", "") : "unlabeled";
            if (lbl.empty() && autoLabel && full->contains("annotations") &&
                full->at("annotations").is_array() && !full->at("annotations").empty() &&
                full->at("annotations")[0].is_object()) {
                lbl = full->at("annotations")[0].value("label", "");
            }
            if (lbl.empty()) {
                lbl = labels.empty() ? "hard_example" : labels[0].get<std::string>();
            }
            if (!labelSet.count(lbl)) {
                labelSet.insert(lbl);
                labels.push_back(lbl);
            }
            nlohmann::json sampleDoc = {
                {"id", "s_" + std::to_string(idx)},
                {"imagePath", dst.string()},
                {"label", lbl},
                {"sourceType", "hard_example"},
                {"sourceId", hxId},
                {"autoLabeled", autoLabel},
                {"confidence", conf},
            };
            if (full->contains("annotations") && full->at("annotations").is_array()) {
                sampleDoc["annotations"] = full->at("annotations");
            }
            if (full->contains("imageWidth")) sampleDoc["width"] = (*full)["imageWidth"];
            if (full->contains("imageHeight")) sampleDoc["height"] = (*full)["imageHeight"];
            samples.push_back(std::move(sampleDoc));
            m_store.updateHardExampleStatus(hxId, "imported");
            ++imported;
        }

        version["labels"] = labels;
        version["samples"] = samples;
        if (!m_store.upsertDatasetVersion(version)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        auto saved = m_store.findDatasetVersion(versionId, false);
        rc.send(makeJsonResp(http::status::ok,
                             {{"datasetId", datasetId},
                              {"versionId", versionId},
                              {"imported", imported},
                              {"skipped", skipped},
                              {"version", saved ? *saved : version}},
                             rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/hard-examples/from-debug") {
        if (!rc.requireScope("datasets:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }
        const std::string datasetId = body.value("datasetId", "");
        const std::string b64 = body.value("imageBase64", "");
        if (datasetId.empty() || b64.empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "dataset_and_image_required"}}, rc.cors));
            return true;
        }
        auto ds = m_store.findDataset(datasetId);
        if (!ds) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "dataset_not_found"}},
                                 rc.cors));
            return true;
        }
        auto decoded = framedag_auth::base64Decode(b64);
        if (!decoded || decoded->empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_base64"}},
                                 rc.cors));
            return true;
        }

        // Find or create draft dataset version
        nlohmann::json version;
        int maxVer = 0;
        bool foundDraft = false;
        for (const auto& ev : m_store.listDatasetVersions(datasetId)) {
            if (!ev.is_object()) continue;
            maxVer = std::max(maxVer, ev.value("version", 0));
            if (!foundDraft && ev.value("status", "") == "draft") {
                auto full = m_store.findDatasetVersion(ev.value("id", ""), true);
                if (full) {
                    version = *full;
                    foundDraft = true;
                }
            }
        }
        if (!foundDraft) {
            version = nlohmann::json({
                {"id", "dsv_" + framedag_auth::randomHex(12)},
                {"datasetId", datasetId},
                {"version", maxVer + 1},
                {"status", "draft"},
                {"task", ds->value("task", "detection")},
                {"labels", ds->value("labels", nlohmann::json::array())},
                {"samples", nlohmann::json::array()},
                {"source", "debug_feedback"},
                {"note", "Collected from Step Debug"},
                {"createdAt", nowMs()},
            });
        }

        const std::string versionId = version.value("id", "");
        const std::filesystem::path samplesDir = std::filesystem::absolute(
            std::filesystem::path(m_cfg.dataDir) / "datasets" / datasetId / versionId / "samples");
        const std::filesystem::path hxDir =
            std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "hard_examples");
        std::error_code ec;
        std::filesystem::create_directories(samplesDir, ec);
        std::filesystem::create_directories(hxDir, ec);

        const std::string hxId = "hx_" + framedag_auth::randomHex(12);
        const std::filesystem::path hxImg = hxDir / (hxId + ".jpg");
        writeFileBytes(hxImg.string(), decoded->data(), decoded->size());

        nlohmann::json labels = version.value("labels", nlohmann::json::array());
        nlohmann::json samples = version.value("samples", nlohmann::json::array());
        std::string lbl = body.value("label", "");
        nlohmann::json anns = body.contains("annotations") && body["annotations"].is_array()
                                  ? body["annotations"]
                                  : nlohmann::json::array();
        if (lbl.empty() && !anns.empty() && anns[0].is_object()) {
            lbl = anns[0].value("label", "");
        }
        if (lbl.empty()) {
            lbl = labels.empty() ? "hard_example" : labels[0].get<std::string>();
        }
        bool hasLbl = false;
        for (const auto& l : labels) {
            if (l.is_string() && l.get<std::string>() == lbl) hasLbl = true;
        }
        if (!hasLbl) labels.push_back(lbl);

        const size_t idx = samples.size();
        const auto dst = samplesDir / ("sample_" + std::to_string(idx) + ".img");
        if (!writeFileBytes(dst.string(), decoded->data(), decoded->size())) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "write_sample_failed"}}, rc.cors));
            return true;
        }

        m_store.insertHardExample({
            {"id", hxId},
            {"eventId", ""},
            {"pipelineId", body.value("pipelineId", "")},
            {"deploymentId", ""},
            {"label", lbl},
            {"confidence", body.value("confidence", 0.5)},
            {"imagePath", hxImg.string()},
            {"imageWidth", body.value("width", 640)},
            {"imageHeight", body.value("height", 360)},
            {"annotations", anns},
            {"status", "imported"},
            {"createdAt", nowMs()},
        });

        samples.push_back({
            {"id", "s_" + std::to_string(idx)},
            {"imagePath", dst.string()},
            {"label", lbl},
            {"annotations", anns},
            {"sourceType", "debug_feedback"},
            {"sourceId", hxId},
            {"autoLabeled", true},
        });
        version["labels"] = labels;
        version["samples"] = samples;
        if (!m_store.upsertDatasetVersion(version)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        auto saved = m_store.findDatasetVersion(versionId, false);
        rc.send(makeJsonResp(http::status::created,
                             {{"hardExampleId", hxId},
                              {"datasetId", datasetId},
                              {"versionId", versionId},
                              {"imported", 1},
                              {"version", saved ? *saved : version}},
                             rc.cors));
        return true;
    }
    return false;
}


} // namespace framedag_cp
