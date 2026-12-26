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

bool ControlPlaneServer::handlePublicRoutes(RequestContext& rc) {
    // CORS preflight
    if (rc.req.method() == http::verb::options) {
        http::response<http::string_body> res{http::status::no_content, 11};
        if (!rc.cors.empty()) {
            res.set(http::field::access_control_allow_origin, rc.cors);
            res.set(http::field::access_control_allow_credentials, "true");
            res.set(http::field::access_control_allow_headers, "Authorization, Content-Type");
            res.set(http::field::access_control_allow_methods,
                    "GET, POST, PUT, PATCH, DELETE, OPTIONS");
        }
        res.prepare_payload();
        rc.send(std::move(res));
        return true;
    }

    // Signed media file serving (playlist, segments, init, thumbnails)
    if (rc.req.method() == http::verb::get) {
        static const std::regex mediaRe("^/v1/media/([^/]+)/([^/]+)/(.+)$");
        std::smatch mm;
        if (std::regex_match(rc.path, mm, mediaRe)) {
            const std::string assetId = mm[1].str();
            const std::string token = mm[2].str();
            const std::string rel = urlDecode(mm[3].str());
            if (!verifyMediaToken(assetId, token)) {
                rc.send(makeJsonResp(http::status::unauthorized,
                                     {{"error", "invalid_media_token"}}, rc.cors));
                return true;
            }
            auto asset = m_store.findMediaAsset(assetId);
            const std::string playlistPath =
                asset ? asset->value("playlistPath", "") : std::string();
            if (!asset || playlistPath.empty()) {
                rc.send(makeJsonResp(http::status::not_found,
                                     {{"error", "asset_not_found"}}, rc.cors));
                return true;
            }
            const std::filesystem::path root =
                std::filesystem::path(playlistPath).parent_path();
            std::error_code ec;
            const auto canonRoot = std::filesystem::weakly_canonical(root, ec);
            const auto target = std::filesystem::weakly_canonical(root / rel, ec);
            const std::string rootStr = canonRoot.string();
            const std::string targetStr = target.string();
            const bool safe = targetStr.rfind(rootStr + "/", 0) == 0;
            if (!safe || !std::filesystem::is_regular_file(target, ec)) {
                rc.send(makeJsonResp(http::status::not_found,
                                     {{"error", "media_file_not_found"}}, rc.cors));
                return true;
            }
            std::ifstream in(target, std::ios::binary);
            std::string bytes((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
            const std::string ext = target.extension().string();
            std::string ct = "application/octet-stream";
            if (ext == ".m3u8") ct = "application/vnd.apple.mpegurl";
            else if (ext == ".mp4" || ext == ".m4s") ct = "video/mp4";
            else if (ext == ".jpg" || ext == ".jpeg") ct = "image/jpeg";
            else if (ext == ".webp") ct = "image/webp";
            rc.send(makeBinaryResp(http::status::ok, ct, std::move(bytes), "", rc.cors));
            return true;
        }
    }

    // Public endpoints
    if (rc.req.method() == http::verb::get && rc.path == "/health") {
        rc.send(makeJsonResp(http::status::ok,
                          {{"status", "ok"},
                           {"service", "framedag_control_plane"},
                           {"stats", m_store.getStats()}},
                          rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/metrics") {
        auto stats = m_store.getStats();
        std::ostringstream oss;
        oss << "# TYPE framedag_http_requests_total counter\n"
            << "framedag_http_requests_total " << m_httpRequestsTotal.load() << "\n"
            << "# TYPE framedag_events_received_total counter\n"
            << "framedag_events_received_total " << m_eventsReceivedTotal.load() << "\n"
            << "# TYPE framedag_events_notified_total counter\n"
            << "framedag_events_notified_total " << m_eventsNotifiedTotal.load() << "\n"
            << "# TYPE framedag_ws_clients_active gauge\n"
            << "framedag_ws_clients_active " << m_wsClientsActive.load() << "\n"
            << "# TYPE framedag_models_total gauge\n"
            << "framedag_models_total " << stats.value("models", 0) << "\n"
            << "# TYPE framedag_pipelines_total gauge\n"
            << "framedag_pipelines_total " << stats.value("pipelines", 0) << "\n"
            << "# TYPE framedag_deployments_active gauge\n"
            << "framedag_deployments_active " << stats.value("activeDeployments", 0) << "\n"
            << "# TYPE framedag_workers_total gauge\n"
            << "framedag_workers_total " << stats.value("workers", 0) << "\n"
            << "# TYPE framedag_hard_examples_total gauge\n"
            << "framedag_hard_examples_total " << stats.value("hardExamples", 0) << "\n"
            << "# TYPE framedag_media_recordings_total gauge\n"
            << "framedag_media_recordings_total " << stats.value("mediaRecordings", 0) << "\n"
            << "# TYPE framedag_media_assets_total gauge\n"
            << "framedag_media_assets_total " << stats.value("mediaAssets", 0) << "\n"
            << "# TYPE framedag_media_clips_total gauge\n"
            << "framedag_media_clips_total " << stats.value("mediaClips", 0) << "\n";
        for (const auto& w : m_store.listWorkers()) {
            oss << "framedag_worker_fps{worker_id=\"" << w.id << "\"} " << w.totalFps << "\n";
        }
        rc.send(makeBinaryResp(http::status::ok, "text/plain; version=0.0.4", oss.str(), "",
                            rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/.well-known/jwks.json") {
        rc.send(makeJsonResp(http::status::ok,
                          {{"keys", nlohmann::json::array({m_jwtKey.toPublicJwk()})}}, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/auth/config") {
        nlohmann::json oidcCfg = {{"enabled", m_oidcJwks != nullptr && !m_cfg.oidcClientId.empty()}};
        if (!m_cfg.oidcIssuer.empty()) {
            oidcCfg["issuer"] = m_cfg.oidcIssuer;
            oidcCfg["clientId"] = m_cfg.oidcClientId;
            oidcCfg["redirectUri"] = m_cfg.oidcRedirectUri;
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"passwordLogin", true},
                           {"apiKeyPrefix", "framedag_sk_"},
                           {"availableScopes", allAdminScopes()},
                           {"oidc", oidcCfg}},
                          rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/login") {
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string username = body.value("username", "");
        const std::string password = body.value("password", "");
        auto user = m_store.findUserByUsername(username);
        if (!user || !framedag_auth::verifyPasswordScrypt(password, user->passwordHash)) {
            if (!m_store.appendAuditLog(username.empty() ? "unknown" : username, "user",
                                   "auth.login", "session", "denied", "invalid_credentials")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "invalid_credentials"}}, rc.cors));
            return true;
        }
        const std::string accessToken =
            issueAccessToken(user->id, user->username, user->role, allAdminScopes());
        const std::string cookie = createRefreshCookie(user->id);
        if (!m_store.appendAuditLog(user->username, "user", "auth.login", "session", "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"accessToken", accessToken},
                           {"expiresIn", m_cfg.accessTokenTtl.count()},
                           {"user",
                            {{"id", user->id},
                             {"username", user->username},
                             {"role", user->role},
                             {"scopes", allAdminScopes()}}}},
                          rc.cors, cookie));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/refresh") {
        const std::string rawTok = extractCookie(rc.cookieHeader, "framedag_refresh");
        if (rawTok.empty()) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "missing_refresh_cookie"}}, rc.cors));
            return true;
        }
        const std::string hash = framedag_auth::sha256Hex(rawTok);
        auto sess = m_store.findRefreshSessionByHash(hash);
        if (!sess) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "invalid_refresh_token"}}, rc.cors));
            return true;
        }
        if (sess->revoked || sess->expiresAt <= nowSec()) {
            if (!m_store.revokeRefreshFamily(sess->familyId)) {
                spdlog::warn("Persistence operation failed: {}", "revokeRefreshFamily");
            }
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "refresh_token_revoked_or_expired"}}, rc.cors,
                              buildSetRefreshCookie("", 0)));
            return true;
        }
        auto user = m_store.findUserById(sess->userId);
        if (!user) {
            rc.send(makeJsonResp(http::status::unauthorized, {{"error", "user_not_found"}}, rc.cors));
            return true;
        }
        if (!m_store.revokeRefreshSession(sess->id)) {
            spdlog::warn("Persistence operation failed: {}", "revokeRefreshSession");
        }
        const std::string newCookie = createRefreshCookie(user->id, sess->familyId);
        const std::string accessToken =
            issueAccessToken(user->id, user->username, user->role, allAdminScopes());
        rc.send(makeJsonResp(http::status::ok,
                          {{"accessToken", accessToken},
                           {"expiresIn", m_cfg.accessTokenTtl.count()},
                           {"user",
                            {{"id", user->id},
                             {"username", user->username},
                             {"role", user->role},
                             {"scopes", allAdminScopes()}}}},
                          rc.cors, newCookie));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/logout") {
        const std::string rawTok = extractCookie(rc.cookieHeader, "framedag_refresh");
        if (!rawTok.empty()) {
            auto sess = m_store.findRefreshSessionByHash(framedag_auth::sha256Hex(rawTok));
            if (sess) m_store.revokeRefreshFamily(sess->familyId);
        }
        rc.send(makeJsonResp(http::status::ok, {{"ok", true}}, rc.cors,
                          buildSetRefreshCookie("", 0)));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/oidc/exchange") {
        if (!m_oidcJwks) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "oidc_not_configured"}},
                              rc.cors));
            return true;
        }
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string code = body.value("code", "");
        const std::string codeVerifier = body.value("codeVerifier", "");
        const std::string redirectUri = body.value("redirectUri", m_cfg.oidcRedirectUri);
        std::string discErr;
        auto disc = m_oidcJwks->discovery(discErr);
        if (!disc || disc->tokenEndpoint.empty()) {
            rc.send(makeJsonResp(http::status::bad_gateway,
                              {{"error", "oidc_discovery_failed"}, {"detail", discErr}}, rc.cors));
            return true;
        }
        std::vector<std::pair<std::string, std::string>> form = {
            {"grant_type", "authorization_code"},
            {"code", code},
            {"client_id", m_cfg.oidcClientId},
            {"redirect_uri", redirectUri},
        };
        if (!codeVerifier.empty()) form.emplace_back("code_verifier", codeVerifier);
        if (!m_cfg.oidcClientSecret.empty())
            form.emplace_back("client_secret", m_cfg.oidcClientSecret);
        auto tokRes =
            framedag_auth::httpPostFormJson(disc->tokenEndpoint, form, 4000, m_cfg.oidcTlsVerify);
        if (!tokRes.ok || !tokRes.body.contains("id_token")) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "oidc_exchange_failed"}, {"detail", tokRes.error}},
                              rc.cors));
            return true;
        }
        const std::string idToken = tokRes.body.value("id_token", "");
        framedag_auth::JwtVerifyOptions vopts;
        vopts.expectedIssuer = m_cfg.oidcIssuer;
        vopts.expectedAudience = m_cfg.oidcClientId;
        nlohmann::json claims;
        std::string verr;
        if (!m_oidcJwks->verifyJwt(idToken, vopts, claims, verr)) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "invalid_id_token"}, {"detail", verr}}, rc.cors));
            return true;
        }
        const std::string uname =
            claims.value("preferred_username", claims.value("email", claims.value("sub", "oidc")));
        const std::string uid = "oidc_" + framedag_auth::sha256Hex(uname).substr(0, 12);
        if (!m_store.upsertUser(uid, uname, "oidc-external", "admin")) {
            spdlog::warn("Persistence operation failed: {}", "upsertUser");
        }
        const std::string accessToken = issueAccessToken(uid, uname, "admin", allAdminScopes());
        const std::string cookie = createRefreshCookie(uid);
        if (!m_store.appendAuditLog(uname, "oidc", "auth.oidc_login", "session", "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"accessToken", accessToken},
                           {"expiresIn", m_cfg.accessTokenTtl.count()},
                           {"user",
                            {{"id", uid},
                             {"username", uname},
                             {"role", "admin"},
                             {"scopes", allAdminScopes()}}}},
                          rc.cors, cookie));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleAccountAdminRoutes(RequestContext& rc) {
    if (rc.req.method() == http::verb::get && rc.path == "/v1/auth/me") {
        rc.send(makeJsonResp(http::status::ok,
                          {{"subject", rc.principal.subject},
                           {"actorType", rc.principal.actorType},
                           {"role", rc.principal.role},
                           {"scopes", rc.principal.scopes}},
                          rc.cors));
        return true;
    }

    // API Keys
    if (rc.req.method() == http::verb::get && rc.path == "/v1/api-keys") {
        if (!rc.requireScope("keys:manage")) return true;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& k : m_store.listApiKeys()) {
            arr.push_back({
                {"id", k.id},
                {"name", k.name},
                {"prefix", k.prefix},
                {"scopes", k.scopes},
                {"expiresAt", k.expiresAt},
                {"revoked", k.revoked},
                {"lastUsedAt", k.lastUsedAt},
                {"createdBy", k.createdBy},
                {"createdAt", k.createdAt},
            });
        }
        rc.send(makeJsonResp(http::status::ok, {{"keys", arr}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/api-keys") {
        if (!rc.requireScope("keys:manage")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        auto gen = framedag_auth::generateApiKey();
        ApiKeyRecord rec;
        rec.id = gen.id;
        rec.name = body.value("name", "api-key");
        rec.prefix = gen.prefix;
        rec.secretHash = gen.secretHash;
        if (body.contains("scopes") && body["scopes"].is_array()) {
            for (const auto& s : body["scopes"]) {
                if (s.is_string()) rec.scopes.push_back(s.get<std::string>());
            }
        } else {
            rec.scopes = {"pipelines:read", "models:read", "events:read"};
        }
        const int ttlDays = body.value("expiresInDays", 0);
        rec.expiresAt = ttlDays > 0 ? (nowSec() + static_cast<int64_t>(ttlDays) * 86400) : 0;
        rec.createdBy = rc.principal.subject;
        rec.createdAt = nowSec();
        if (!m_store.insertApiKey(rec)) {
            spdlog::warn("Persistence operation failed: {}", "insertApiKey");
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "api_key.create",
                               rec.prefix, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created,
                          {{"id", rec.id},
                           {"name", rec.name},
                           {"prefix", rec.prefix},
                           {"key", gen.fullKey},
                           {"scopes", rec.scopes},
                           {"expiresAt", rec.expiresAt}},
                          rc.cors));
        return true;
    }
    {
        static const std::regex keyDelRe("^/v1/api-keys/([^/]+)$");
        std::smatch m;
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, keyDelRe)) {
            if (!rc.requireScope("keys:manage")) return true;
            const bool ok = m_store.revokeApiKey(m[1].str());
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "api_key.revoke",
                                   m[1].str(), ok ? "ok" : "not_found")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                              {{"ok", ok}}, rc.cors));
            return true;
        }
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/audit-logs") {
        if (!rc.requireScope("audit:read")) return true;
        int64_t limit = 100;
        if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok, {{"logs", m_store.listAuditLogs(static_cast<int>(limit))}}, rc.cors));
        return true;
    }

    // Workers & Operators
    if (rc.req.method() == http::verb::get && rc.path == "/v1/workers") {
        if (!rc.requireScope("workers:read")) return true;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& w : m_store.listWorkers()) {
            arr.push_back({
                {"id", w.id},
                {"host", w.host},
                {"grpcPort", w.grpcPort},
                {"cpuCores", w.cpuCores},
                {"memoryTotalMb", w.memoryTotalMb},
                {"gpuInfo", w.gpuInfo},
                {"backends", w.backends},
                {"operatorCount", w.operators.size()},
                {"cpuLoad", w.cpuLoad},
                {"activeDeployments", w.activeDeployments},
                {"totalFps", w.totalFps},
                {"uptimeSec", w.uptimeSec},
                {"status", w.status},
                {"lastSeenMs", w.lastSeenMs},
            });
        }
        rc.send(makeJsonResp(http::status::ok, {{"workers", arr}}, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/operators") {
        if (!rc.requireScope("pipelines:read")) return true;
        nlohmann::json ops = nlohmann::json::array();
        std::unordered_map<std::string, size_t> indexByTypeId;
        auto markModelSelectPorts = [](nlohmann::json& op, const std::string& taskHint) {
            if (!op.is_object() || !op.contains("inputPorts") || !op["inputPorts"].is_array()) {
                return;
            }
            for (auto& port : op["inputPorts"]) {
                if (!port.is_object()) continue;
                const std::string pname = port.value("name", "");
                if (pname == "model_id" || pname == "model") {
                    nlohmann::json ui = (port.contains("ui") && port["ui"].is_object())
                                            ? port["ui"]
                                            : nlohmann::json::object();
                    if (!ui.contains("widget")) ui["widget"] = "model_select";
                    if (!taskHint.empty() && !ui.contains("task")) ui["task"] = taskHint;
                    port["ui"] = std::move(ui);
                }
            }
        };
        for (const auto& w : m_store.listWorkers()) {
            if (w.operators.is_array()) {
                for (const auto& op : w.operators) {
                    const std::string tid = op.value("typeId", "");
                    if (!tid.empty() && !indexByTypeId.count(tid)) {
                        nlohmann::json copy = op;
                        markModelSelectPorts(copy, "");
                        indexByTypeId[tid] = ops.size();
                        ops.push_back(std::move(copy));
                    }
                }
            }
        }
        for (const auto& pack : m_store.listPacks()) {
            if (!pack.is_object() || !pack.value("enabled", true)) continue;
            const auto manifest = pack.value("manifest", nlohmann::json::object());
            if (!manifest.contains("operators") || !manifest["operators"].is_array()) continue;
            const std::string packId = pack.value("id", "");
            const std::string packName = pack.value("name", packId);
            const std::string packVersion = pack.value("version", "");
            for (const auto& op : manifest["operators"]) {
                if (!op.is_object()) continue;
                const std::string opId = op.value("id", "");
                if (opId.empty()) continue;
                const std::string opTask = op.value("task", "");
                auto idxIt = indexByTypeId.find(opId);
                if (idxIt != indexByTypeId.end()) {
                    auto& existing = ops[idxIt->second];
                    existing["packId"] = packId;
                    existing["packName"] = packName;
                    existing["packVersion"] = packVersion;
                    if (!opTask.empty()) existing["task"] = opTask;
                    markModelSelectPorts(existing, opTask);
                } else if (!op.value("entry", "").empty() ||
                           (op.contains("implementations") && op["implementations"].is_array() &&
                            !op["implementations"].empty())) {
                    nlohmann::json desc = buildPackOperatorDescriptor(pack, op);
                    indexByTypeId[opId] = ops.size();
                    ops.push_back(std::move(desc));
                }
            }
        }
        const nlohmann::json executionProfiles = nlohmann::json::array({
            {{"id", "auto_best"}, {"label", "Auto Best"}, {"description", "Selects the highest-priority backend available on the target worker matching the model format."}},
            {{"id", "nvidia_trt_fp16"}, {"label", "TensorRT FP16"}, {"description", "Prefers TensorRT native plugins and engine artifacts."}},
            {{"id", "intel_ov"}, {"label", "OpenVINO"}, {"description", "Prefers OpenVINO native plugins and IR/ONNX artifacts."}},
            {{"id", "cpu_ort"}, {"label", "ONNX Runtime (CPU)"}, {"description", "Prefers ONNX Runtime native plugins."}},
            {{"id", "python_debug"}, {"label", "Python Sandbox"}, {"description", "Prefers Python operator implementations for rapid prototyping and debugging."}},
        });
        rc.send(makeJsonResp(http::status::ok,
                             {{"operators", ops}, {"executionProfiles", executionProfiles}},
                             rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/overview") {
        if (!rc.requireScope("pipelines:read")) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"stats", m_store.getStats()},
                           {"workers", m_store.listWorkers().size()}},
                          rc.cors));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleSettingsRoutes(RequestContext& rc) {
    if (rc.req.method() == http::verb::get && rc.path == "/v1/settings/framedag") {
        if (!rc.requireScope("settings:manage")) return true;
        rc.send(makeJsonResp(http::status::ok, framedagConfigJson(), rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::put && rc.path == "/v1/settings/framedag") {
        if (!rc.requireScope("settings:manage")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }
        if (body.contains("enabled") && !body["enabled"].is_boolean()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_enabled"}}, rc.cors));
            return true;
        }
        if (body.contains("managementUrl") && !body["managementUrl"].is_string()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_management_url"}}, rc.cors));
            return true;
        }
        if (body.contains("apiKey") && !body["apiKey"].is_string()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_api_key"}}, rc.cors));
            return true;
        }
        if (body.contains("clearApiKey") && !body["clearApiKey"].is_boolean()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_clear_api_key"}},
                                 rc.cors));
            return true;
        }
        auto trim = [](std::string v) {
            const auto begin = v.find_first_not_of(" \t\r\n");
            if (begin == std::string::npos) return std::string();
            const auto end = v.find_last_not_of(" \t\r\n");
            return v.substr(begin, end - begin + 1);
        };
        const auto oldCfg = framedagConfigSnapshot();
        FramedagRuntimeConfig cfg = oldCfg;
        if (body.contains("enabled")) cfg.enabled = body["enabled"].get<bool>();
        if (body.contains("managementUrl")) cfg.managementUrl = trim(body["managementUrl"].get<std::string>());
        while (cfg.managementUrl.size() > 8 && cfg.managementUrl.back() == '/') {
            cfg.managementUrl.pop_back();
        }
        if (!cfg.managementUrl.empty() &&
            !parseFrameDagUrl(cfg.managementUrl, "/health").valid) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_management_url"}}, rc.cors));
            return true;
        }
        if (cfg.enabled && cfg.managementUrl.empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "management_url_required"}}, rc.cors));
            return true;
        }
        bool keyChanged = false;
        if (body.contains("clearApiKey") && body["clearApiKey"].get<bool>()) {
            if (!cfg.apiKey.empty()) keyChanged = true;
            cfg.apiKey.clear();
        }
        if (body.contains("apiKey") && !body["apiKey"].get<std::string>().empty()) {
            cfg.apiKey = body["apiKey"].get<std::string>();
            keyChanged = true;
        }
        if (body.contains("requestTimeoutMs")) {
            if (!body["requestTimeoutMs"].is_number_integer()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_request_timeout"}}, rc.cors));
                return true;
            }
            const int64_t timeout = body["requestTimeoutMs"].get<int64_t>();
            if (timeout < 500 || timeout > 120000) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_request_timeout"}}, rc.cors));
                return true;
            }
            cfg.requestTimeoutMs = static_cast<int>(timeout);
        }
        cfg.updatedAtMs = nowMs();
        cfg.updatedBy = rc.principal.subject;
        if (keyChanged) cfg.apiKeyUpdatedAtMs = cfg.updatedAtMs;
        std::string persistErr;
        if (!persistFramedagRuntimeConfig(cfg, persistErr)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}, {"detail", persistErr}}, rc.cors));
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(m_framedagConfigMutex);
            m_framedagConfig = cfg;
        }
        const bool endpointChanged =
            oldCfg.managementUrl != cfg.managementUrl || oldCfg.apiKey != cfg.apiKey;
        if (endpointChanged) {
            clearFramedagSubscriptions(true, &oldCfg);
        } else if (!oldCfg.enabled && cfg.enabled) {
            clearFramedagSubscriptions(false, nullptr);
        }
        if (cfg.enabled) notifyFramedagReconcile();
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                    "settings.framedag.update", "framedag.integration", "ok",
                                    std::string("enabled=") + (cfg.enabled ? "true" : "false") +
                                        " url=" + cfg.managementUrl)) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::ok, framedagConfigJson(), rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/framedag/test-connection") {
        if (!rc.requireScope("settings:manage")) return true;
        nlohmann::json body = nlohmann::json::object();
        if (!rc.req.body().empty()) {
            if (!rc.parseBody(body)) return true;
            if (!body.is_object()) {
                rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}},
                                     rc.cors));
                return true;
            }
        }
        auto trim = [](std::string v) {
            const auto begin = v.find_first_not_of(" \t\r\n");
            if (begin == std::string::npos) return std::string();
            const auto end = v.find_last_not_of(" \t\r\n");
            return v.substr(begin, end - begin + 1);
        };
        bool custom = false;
        FramedagRuntimeConfig cfg = framedagConfigSnapshot();
        if (body.contains("managementUrl")) {
            if (!body["managementUrl"].is_string()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_management_url"}}, rc.cors));
                return true;
            }
            cfg.managementUrl = trim(body["managementUrl"].get<std::string>());
            while (cfg.managementUrl.size() > 8 && cfg.managementUrl.back() == '/') {
                cfg.managementUrl.pop_back();
            }
            custom = true;
        }
        if (body.contains("apiKey")) {
            if (!body["apiKey"].is_string()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_api_key"}}, rc.cors));
                return true;
            }
            if (!body["apiKey"].get<std::string>().empty()) {
                cfg.apiKey = body["apiKey"].get<std::string>();
                custom = true;
            }
        }
        if (cfg.managementUrl.empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "management_url_required"}}, rc.cors));
            return true;
        }
        if (!parseFrameDagUrl(cfg.managementUrl, "/health").valid) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_management_url"}}, rc.cors));
            return true;
        }
        std::string err;
        auto result = probeFramedagConnection(cfg, err, !custom);
        rc.send(makeJsonResp(http::status::ok, result, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/framedag/sessions") {
        if (!rc.requireScope("streams:read")) return true;
        std::string cfgErr;
        if (!ensureFramedagConfigured(cfgErr)) {
            rc.send(makeJsonResp(http::status::service_unavailable,
                                 {{"error", "framedag_not_configured"}, {"detail", cfgErr}},
                                 rc.cors));
            return true;
        }
        int status = 0;
        std::string err;
        auto result = framedagRequest("GET", "/v1/sessions?page=1&per_page=100",
                                      nlohmann::json::object(), status, err);
        if (status < 200 || status >= 300) {
            const auto errCode = (status == 401 || status == 403) ? "framedag_auth_failed"
                                                                  : "framedag_unavailable";
            rc.send(makeJsonResp(http::status::bad_gateway,
                                 {{"error", errCode}, {"detail", err}}, rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok,
                             {{"sessions", result.is_array() ? result : nlohmann::json::array()}},
                             rc.cors));
        return true;
    }

    {
        static const std::regex fdsMediaRe("^/v1/framedag/sessions/([^/]+)/media-streams$");
        std::smatch fm;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, fm, fdsMediaRe)) {
            if (!rc.requireScope("streams:read")) return true;
            std::string cfgErr;
            if (!ensureFramedagConfigured(cfgErr)) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                     {{"error", "framedag_not_configured"}, {"detail", cfgErr}},
                                     rc.cors));
                return true;
            }
            const std::string sessionId = fm[1].str();
            int status = 0;
            std::string err;
            auto result = framedagRequest(
                "GET", "/v1/sessions/" + urlEncodePath(sessionId) + "/media-streams",
                nlohmann::json::object(), status, err);
            if (status < 200 || status >= 300) {
                if (status == 404) {
                    rc.send(makeJsonResp(http::status::not_found,
                                         {{"error", "framedag_source_not_found"},
                                          {"detail", err}},
                                         rc.cors));
                    return true;
                }
                const auto errCode = (status == 401 || status == 403)
                                         ? "framedag_auth_failed"
                                         : "framedag_unavailable";
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", errCode}, {"detail", err}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(
                http::status::ok,
                {{"mediaStreams", result.is_array() ? result : nlohmann::json::array()}},
                rc.cors));
            return true;
        }
    }

    return false;
}


} // namespace framedag_cp
