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

nlohmann::json ControlPlaneServer::framedagRequest(const std::string& method,
                                                   const std::string& path,
                                                   const nlohmann::json& body,
                                                   int& statusOut,
                                                   std::string& errorOut) const {
    return framedagRequestWithConfig(framedagConfigSnapshot(), method, path, body,
                                     statusOut, errorOut, true);
}

nlohmann::json ControlPlaneServer::framedagRequestWithConfig(
    const FramedagRuntimeConfig& cfg,
    const std::string& method,
    const std::string& path,
    const nlohmann::json& body,
    int& statusOut,
    std::string& errorOut,
    bool recordStatus) const {
    statusOut = 0;
    errorOut.clear();
    const auto failStatus = [&](bool reachable, const std::string& err) {
        if (recordStatus) setFramedagStatus(reachable, err);
    };
    const auto url = parseFrameDagUrl(cfg.managementUrl, path);
    if (!url.valid) {
        errorOut = cfg.managementUrl.empty()
                       ? "framedag management url not configured"
                       : "invalid framedag management url: " + cfg.managementUrl;
        failStatus(false, errorOut);
        return nlohmann::json::object();
    }
    try {
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        auto endpoints = resolver.resolve(url.host, url.port);
        http::verb verb = http::verb::get;
        if (method == "POST") verb = http::verb::post;
        else if (method == "DELETE") verb = http::verb::delete_;
        else if (method == "PUT") verb = http::verb::put;
        const auto timeout = std::chrono::milliseconds(
            std::clamp(cfg.requestTimeoutMs > 0 ? cfg.requestTimeoutMs : 10000, 500, 120000));
        http::request<http::string_body> req{verb, url.target, 11};
        req.set(http::field::host, url.host + ":" + url.port);
        req.set(http::field::accept, "application/json");
        if (!cfg.apiKey.empty()) {
            req.set(http::field::authorization, "Bearer " + cfg.apiKey);
        }
        if (verb != http::verb::get && verb != http::verb::delete_) {
            req.set(http::field::content_type, "application/json");
            req.body() = body.is_null() ? "{}" : body.dump();
            req.prepare_payload();
        }
        http::response<http::string_body> res;
        if (!url.tls) {
            beast::tcp_stream stream(ioc);
            stream.expires_after(timeout);
            stream.connect(endpoints);
            http::write(stream, req);
            beast::flat_buffer buf;
            stream.expires_after(timeout);
            http::read(stream, buf, res);
            boost::system::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        } else {
            boost::asio::ssl::context ctx(boost::asio::ssl::context::tls_client);
            ctx.set_default_verify_paths();
            beast::ssl_stream<beast::tcp_stream> stream(ioc, ctx);
            stream.set_verify_mode(boost::asio::ssl::verify_peer);
            stream.set_verify_callback(boost::asio::ssl::host_name_verification(url.host));
            if (!SSL_set_tlsext_host_name(stream.native_handle(), url.host.c_str())) {
                errorOut = "failed to set TLS SNI";
                failStatus(false, errorOut);
                return nlohmann::json::object();
            }
            beast::get_lowest_layer(stream).expires_after(timeout);
            beast::get_lowest_layer(stream).connect(endpoints);
            stream.handshake(boost::asio::ssl::stream_base::client);
            http::write(stream, req);
            beast::flat_buffer buf;
            beast::get_lowest_layer(stream).expires_after(timeout);
            http::read(stream, buf, res);
            boost::system::error_code ec;
            stream.shutdown(ec);
        }
        statusOut = static_cast<int>(res.result_int());
        auto parsed = nlohmann::json::parse(res.body(), nullptr, false);
        if (parsed.is_discarded()) {
            if (statusOut < 200 || statusOut >= 300) {
                errorOut = "framedag management HTTP " + std::to_string(statusOut) +
                           ": " + res.body();
                failStatus(true, errorOut);
            } else {
                failStatus(true, "");
            }
            return nlohmann::json{{"raw", res.body()}};
        }
        if (statusOut < 200 || statusOut >= 300) {
            errorOut = "framedag management HTTP " + std::to_string(statusOut) + ": " +
                       parsed.dump();
            failStatus(true, errorOut);
        } else {
            std::string version;
            if (parsed.is_object() && parsed.contains("version") && parsed["version"].is_string()) {
                version = parsed["version"].get<std::string>();
            }
            failStatus(true, "");
            if (!version.empty()) {
                std::lock_guard<std::mutex> lock(m_framedagStatusMutex);
                m_framedagStatus.version = version;
            }
        }
        return parsed;
    } catch (const std::exception& e) {
        errorOut = std::string("framedag management request failed: ") + e.what();
        failStatus(false, errorOut);
        return nlohmann::json::object();
    }
}

ControlPlaneServer::FramedagRuntimeConfig
ControlPlaneServer::framedagConfigSnapshot() const {
    std::lock_guard<std::mutex> lock(m_framedagConfigMutex);
    return m_framedagConfig;
}

ControlPlaneServer::FramedagConnectionStatus
ControlPlaneServer::framedagStatusSnapshot() const {
    std::lock_guard<std::mutex> lock(m_framedagStatusMutex);
    return m_framedagStatus;
}

void ControlPlaneServer::setFramedagStatus(bool reachable, const std::string& errorOut,
                                           const std::string& version) const {
    std::lock_guard<std::mutex> lock(m_framedagStatusMutex);
    m_framedagStatus.reachable = reachable;
    m_framedagStatus.lastCheckAtMs = nowMs();
    m_framedagStatus.lastError = errorOut;
    if (!version.empty()) m_framedagStatus.version = version;
}

nlohmann::json ControlPlaneServer::framedagConfigJson() const {
    const auto cfg = framedagConfigSnapshot();
    const auto status = framedagStatusSnapshot();
    return {
        {"enabled", cfg.enabled},
        {"managementUrl", cfg.managementUrl},
        {"hasApiKey", !cfg.apiKey.empty()},
        {"apiKeyUpdatedAtMs", cfg.apiKeyUpdatedAtMs},
        {"requestTimeoutMs", cfg.requestTimeoutMs},
        {"updatedAtMs", cfg.updatedAtMs},
        {"updatedBy", cfg.updatedBy},
        {"status",
         {{"reachable", status.reachable},
          {"lastCheckAtMs", status.lastCheckAtMs},
          {"lastError", status.lastError},
          {"version", status.version}}},
    };
}

bool ControlPlaneServer::ensureFramedagConfigured(std::string& errorOut) const {
    const auto cfg = framedagConfigSnapshot();
    if (!cfg.enabled) {
        errorOut = "framedag integration is disabled";
        return false;
    }
    if (cfg.managementUrl.empty()) {
        errorOut = "framedag management url is not configured";
        return false;
    }
    return true;
}

nlohmann::json ControlPlaneServer::probeFramedagConnection(const FramedagRuntimeConfig& cfg,
                                                           std::string& errorOut,
                                                           bool recordStatus) {
    errorOut.clear();
    if (cfg.managementUrl.empty()) {
        errorOut = "framedag management url is required";
        return {{"ok", false}, {"error", "management_url_required"}, {"detail", errorOut}};
    }
    FramedagRuntimeConfig probeCfg = cfg;
    probeCfg.requestTimeoutMs = std::min(probeCfg.requestTimeoutMs > 0
                                             ? probeCfg.requestTimeoutMs
                                             : 5000,
                                         5000);
    int status = 0;
    std::string err;
    auto health = framedagRequestWithConfig(probeCfg, "GET", "/health",
                                            nlohmann::json::object(), status, err, false);
    if (status < 200 || status >= 300) {
        if (recordStatus) setFramedagStatus(false, err);
        errorOut = err.empty() ? "framedag health check failed" : err;
        return {{"ok", false}, {"error", "framedag_unavailable"}, {"detail", errorOut}};
    }
    auto sessions = framedagRequestWithConfig(probeCfg, "GET",
                                              "/v1/sessions?page=1&per_page=1",
                                              nlohmann::json::object(), status, err, false);
    if (status == 401 || status == 403) {
        if (recordStatus) setFramedagStatus(true, err);
        errorOut = err;
        return {{"ok", false}, {"error", "framedag_auth_failed"}, {"detail", errorOut}};
    }
    if (status < 200 || status >= 300) {
        if (recordStatus) setFramedagStatus(true, err);
        errorOut = err.empty() ? "framedag sessions check failed" : err;
        return {{"ok", false}, {"error", "framedag_unavailable"}, {"detail", errorOut}};
    }
    std::string version;
    if (health.is_object() && health.contains("version") && health["version"].is_string()) {
        version = health["version"].get<std::string>();
    }
    if (recordStatus) setFramedagStatus(true, "", version);
    return {{"ok", true},
            {"error", ""},
            {"detail", "reachable"},
            {"sessionsAccessible", true},
            {"version", version}};
}

void ControlPlaneServer::loadFramedagRuntimeConfig() {
    FramedagRuntimeConfig cfg;
    auto row = m_store.getSetting("framedag.integration");
    if (row && row->is_object()) {
        cfg.enabled = row->value("enabled", false);
        cfg.managementUrl = row->value("managementUrl", "");
        cfg.requestTimeoutMs = std::clamp(row->value("requestTimeoutMs", 10000), 500, 120000);
        cfg.updatedAtMs = row->value("updatedAtMs", int64_t{0});
        cfg.updatedBy = row->value("updatedBy", "");
        cfg.apiKeyUpdatedAtMs = row->value("apiKeyUpdatedAtMs", int64_t{0});
        const std::string encrypted = row->value("apiKeyEncrypted", "");
        if (!encrypted.empty()) {
            if (!m_store.vault().decrypt(encrypted, cfg.apiKey)) {
                spdlog::warn("Failed to decrypt runtime FrameDAG API key; clearing in memory");
                cfg.apiKey.clear();
            }
        }
    } else {
        cfg.enabled = !m_cfg.framedagManagementUrl.empty();
        cfg.managementUrl = m_cfg.framedagManagementUrl;
        cfg.apiKey = m_cfg.framedagApiKey;
        cfg.apiKeyUpdatedAtMs = cfg.apiKey.empty() ? 0 : nowMs();
        cfg.updatedAtMs = nowMs();
        cfg.updatedBy = "startup";
    }
    while (!cfg.managementUrl.empty() && cfg.managementUrl.back() == '/') {
        cfg.managementUrl.pop_back();
    }
    {
        std::lock_guard<std::mutex> lock(m_framedagConfigMutex);
        m_framedagConfig = cfg;
    }
    spdlog::info("FrameDAG runtime integration: enabled={} managementUrl={} hasApiKey={}",
                 cfg.enabled, cfg.managementUrl.empty() ? "<unset>" : cfg.managementUrl,
                 !cfg.apiKey.empty());
}

bool ControlPlaneServer::persistFramedagRuntimeConfig(const FramedagRuntimeConfig& cfg,
                                                      std::string& errorOut) {
    nlohmann::json row = {
        {"enabled", cfg.enabled},
        {"managementUrl", cfg.managementUrl},
        {"apiKeyEncrypted", ""},
        {"apiKeyUpdatedAtMs", cfg.apiKeyUpdatedAtMs},
        {"requestTimeoutMs", cfg.requestTimeoutMs},
        {"updatedAtMs", cfg.updatedAtMs},
        {"updatedBy", cfg.updatedBy},
    };
    if (!cfg.apiKey.empty()) {
        auto encrypted = m_store.vault().encrypt(cfg.apiKey);
        if (!encrypted) {
            errorOut = "failed to encrypt framedag api key";
            return false;
        }
        row["apiKeyEncrypted"] = *encrypted;
    }
    if (!m_store.setSetting("framedag.integration", row, cfg.updatedBy)) {
        errorOut = "failed to persist framedag integration config";
        return false;
    }
    return true;
}

void ControlPlaneServer::clearFramedagSubscriptions(
    bool deleteRemote, const FramedagRuntimeConfig* cfgForDelete) {
    std::unordered_map<std::string, FramedagSubscription> old;
    {
        std::lock_guard<std::mutex> lock(m_framedagMutex);
        old.swap(m_framedagSubs);
    }
    if (!deleteRemote || !cfgForDelete || cfgForDelete->managementUrl.empty()) return;
    for (const auto& [sid, sub] : old) {
        if (sub.sessionId.empty() || sub.subId.empty()) continue;
        int status = 0;
        std::string err;
        framedagRequestWithConfig(*cfgForDelete, "DELETE",
                                  "/v1/sessions/" + urlEncodePath(sub.sessionId) +
                                      "/platform-sources/" + urlEncodePath(sub.subId),
                                  nlohmann::json::object(), status, err, false);
        if (status < 200 || status >= 300) {
            spdlog::warn("Failed to clean old FrameDAG subscription {} for stream {}: {}",
                         sub.subId, sid, err);
        }
    }
}

void ControlPlaneServer::notifyFramedagReconcile() {
    m_framedagReconcileWake.store(true, std::memory_order_release);
    m_framedagReconcileCv.notify_all();
}

bool ControlPlaneServer::resolveFramedagSource(const nlohmann::json& src,
                                               std::string& sessionIdOut,
                                               std::string& fromMediaStreamOut,
                                               bool& wantVideoOut,
                                               bool& wantAudioOut,
                                               std::string& errorOut) const {
    fromMediaStreamOut.clear();
    if (!src.is_object() || src.empty()) {
        errorOut = "missing framedag source configuration";
        return false;
    }
    sessionIdOut = src.value("sessionId", "");
    if (sessionIdOut.empty()) {
        errorOut = "framedag source sessionId is required";
        return false;
    }
    fromMediaStreamOut = src.value("mediaStreamId", src.value("media_stream_id", ""));
    if (fromMediaStreamOut.empty() && src.contains("selector") && src["selector"].is_object()) {
        const auto& sel = src["selector"];
        fromMediaStreamOut = sel.value("mediaStreamId", sel.value("media_stream_id", ""));
        if (fromMediaStreamOut.empty()) {
            int status = 0;
            std::string err;
            auto streams = framedagRequest(
                "GET", "/v1/sessions/" + urlEncodePath(sessionIdOut) + "/media-streams",
                nlohmann::json::object(), status, err);
            if (status < 200 || status >= 300 || !streams.is_array()) {
                errorOut = err.empty() ? "failed to list framedag session media streams" : err;
                return false;
            }
            const std::string kind = sel.value("kind", "owner");
            const std::string wanted = sel.value("owner", sel.value("participantId",
                                      sel.value("user", "")));
            for (const auto& st : streams) {
                if (!st.is_object()) continue;
                const std::string type = st.value("type", "");
                if (kind != "mixed" && type == "mixed") continue;
                const auto& info = st.value("info", nlohmann::json::object());
                if (!wanted.empty() && kind != "mixed") {
                    const std::string owner = info.value("owner", info.value("user", ""));
                    if (owner != wanted) continue;
                }
                bool hasVideo = false, hasAudio = false;
                for (const auto& tr : st.value("media", nlohmann::json::object())
                                          .value("tracks", nlohmann::json::array())) {
                    if (tr.value("type", "") == "video") hasVideo = true;
                    if (tr.value("type", "") == "audio") hasAudio = true;
                }
                if (!hasVideo && !hasAudio) continue;
                fromMediaStreamOut = st.value("id", "");
                if (!fromMediaStreamOut.empty()) break;
            }
            if (fromMediaStreamOut.empty()) {
                errorOut = "no matching framedag stream for selector";
                return false;
            }
        }
    }
    if (fromMediaStreamOut.empty()) {
        errorOut = "framedag source mediaStreamId/selector is required";
        return false;
    }
    nlohmann::json tracks = src.value("tracks", nlohmann::json::object());
    wantVideoOut = tracks.value("video", true);
    wantAudioOut = tracks.value("audio", true);
    if (!wantVideoOut && !wantAudioOut) {
        errorOut = "framedag source must enable video or audio";
        return false;
    }
    return true;
}

void ControlPlaneServer::reconcileFramedagStreams() {
    const auto cfg = framedagConfigSnapshot();
    if (!cfg.enabled || cfg.managementUrl.empty()) return;
    auto streams = m_store.listStreams(true);
    if (!streams.is_array()) return;
    for (const auto& s : streams) {
        if (!s.is_object()) continue;
        if (s.value("protocol", "") != "framedag") continue;
        const std::string sid = s.value("id", "");
        const std::string status = s.value("status", "");
        if (sid.empty() || (status != "connecting" && status != "online" &&
                            status != "reconnecting" && status != "offline")) {
            continue;
        }
        nlohmann::json src = s.value("source", nlohmann::json::object());
        if (!src.is_object() || src.empty()) {
            auto extra = s.value("extra", nlohmann::json::object());
            if (extra.is_object()) src = extra.value("framedag", nlohmann::json::object());
        }
        std::string sessionId;
        std::string fromMediaStream;
        bool wantVideo = true, wantAudio = true;
        std::string err;
        if (!resolveFramedagSource(src, sessionId, fromMediaStream, wantVideo, wantAudio, err)) {
            continue;
        }
        // Worker liveness / placement recovery.
        std::string workerId = s.value("workerId", "");
        auto w = workerId.empty() ? std::nullopt : m_store.findWorker(workerId);
        if (!w || w->status != "online") {
            auto alt = resolveWorkerId("");
            if (!alt.empty() && alt != workerId) {
                workerId = alt;
                m_store.updateStream(sid, nlohmann::json{{"workerId", workerId}});
            } else if (workerId.empty()) {
                continue;
            }
        }
        int httpStatus = 0;
        std::string httpErr;
        auto subs = framedagRequest("GET", "/v1/sessions/" + urlEncodePath(sessionId) +
                                             "/platform-sources",
                                    nlohmann::json::object(), httpStatus, httpErr);
        if (httpStatus < 200 || httpStatus >= 300) {
            continue; // framedag management/agent unavailable; retry next tick
        }
        const nlohmann::json* existing = nullptr;
        if (subs.is_array()) {
            for (const auto& item : subs) {
                if (item.is_object() && item.value("platformStreamId", "") == sid) {
                    existing = &item;
                    break;
                }
            }
        }
        if (existing) {
            const std::string subId = existing->value("id", "");
            const std::string subFrom = existing->value("fromMediaStreamId", "");
            const std::string subAgent = existing->value("agentId", "");
            {
                std::scoped_lock lock(m_framedagMutex);
                m_framedagSubs[sid] = FramedagSubscription{sessionId, subId};
            }
            const int64_t lastFrame = s.value("lastFrameMs", int64_t{0});
            const bool staleFrames = status == "online" && lastFrame > 0 &&
                                     (nowMs() - lastFrame) > 10000;
            if (subFrom == fromMediaStream && (subAgent.empty() || subAgent == workerId) &&
                !staleFrames) {
                continue;
            }
            // Source drift (publisher reconnect/selector change), stale agent
            // session, or agent moved.
            spdlog::info("Reconciling framedag stream {}: from={} -> {}, agent={} -> {}",
                         sid, subFrom, fromMediaStream, subAgent, workerId);
            framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId) +
                                          "/platform-sources/" + urlEncodePath(subId),
                            nlohmann::json::object(), httpStatus, httpErr);
            {
                std::scoped_lock lock(m_framedagMutex);
                m_framedagSubs.erase(sid);
            }
        }
        std::string startErr;
        if (!startFramedagStream(s, workerId, startErr)) {
            spdlog::warn("FrameDAG reconcile start failed for {}: {}", sid, startErr);
        }
    }
}

void ControlPlaneServer::framedagReconcileLoop(std::stop_token stopToken) {
    while (m_running.load(std::memory_order_acquire) && !stopToken.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(m_framedagReconcileMutex);
            m_framedagReconcileCv.wait_for(lock, std::chrono::seconds(2), [&] {
                return !m_running.load(std::memory_order_acquire) ||
                       stopToken.stop_requested() ||
                       m_framedagReconcileWake.load(std::memory_order_acquire);
            });
            m_framedagReconcileWake.store(false, std::memory_order_release);
        }
        if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) break;
        try {
            reconcileFramedagStreams();
        } catch (const std::exception& e) {
            spdlog::warn("FrameDAG reconcile loop error: {}", e.what());
        }
    }
}

bool ControlPlaneServer::startFramedagStream(const nlohmann::json& streamDoc,
                                             const std::string& workerId,
                                             std::string& errorOut) {
    if (!ensureFramedagConfigured(errorOut)) {
        errorOut = "framedag_not_configured: " + errorOut;
        return false;
    }
    const std::string sid = streamDoc.value("id", "");
    nlohmann::json extra = streamDoc.value("extra", nlohmann::json::object());
    nlohmann::json src = streamDoc.value("source", nlohmann::json::object());
    if (!src.is_object() || src.empty()) {
        src = extra.is_object() ? extra.value("framedag", nlohmann::json::object())
                                : nlohmann::json::object();
    }
    if (!src.is_object() || src.empty()) {
        errorOut = "missing framedag source configuration";
        return false;
    }
    if (workerId.empty()) {
        errorOut = "no_platform_agent_available";
        return false;
    }
    std::string sessionId;
    std::string fromMediaStream;
    bool wantVideo = true;
    bool wantAudio = true;
    if (!resolveFramedagSource(src, sessionId, fromMediaStream, wantVideo, wantAudio, errorOut)) {
        return false;
    }
    nlohmann::json media = nlohmann::json::object();
    if (wantVideo) media["video"] = {{"from", fromMediaStream}};
    if (wantAudio) media["audio"] = {{"from", fromMediaStream}};
    nlohmann::json options = src.value("options", nlohmann::json::object());
    options["tracks"] = {{"video", wantVideo}, {"audio", wantAudio}};
    const uint64_t generation = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    nlohmann::json body = {
        {"id", sid},
        {"platformStreamId", sid},
        {"media", media},
        {"targetAgentId", workerId},
        {"generation", generation},
        {"options", options},
    };
    int status = 0;
    std::string err;
    auto resp = framedagRequest("POST", "/v1/sessions/" + urlEncodePath(sessionId) + "/platform-sources",
                                body, status, err);
    if (status < 200 || status >= 300) {
        errorOut = err.empty() ? "framedag platform source creation failed" : err;
        return false;
    }
    const std::string subId = resp.value("id", "");
    if (subId.empty()) {
        errorOut = "framedag platform source response missing id";
        return false;
    }
    {
        std::scoped_lock lock(m_framedagMutex);
        m_framedagSubs[sid] = FramedagSubscription{sessionId, subId};
    }
    m_store.updateStream(sid, nlohmann::json{{"workerId", workerId}});
    if (!m_store.updateStreamStatus(sid, "connecting", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    spdlog::info("FrameDAG platform source started: stream={} session={} sub={} agent={} from={}",
                 sid, sessionId, subId, workerId, fromMediaStream);
    return true;
}

bool ControlPlaneServer::stopFramedagStream(const nlohmann::json& streamDoc,
                                            std::string& errorOut) {
    const std::string sid = streamDoc.value("id", "");
    std::string sessionId;
    std::string subId;
    {
        std::scoped_lock lock(m_framedagMutex);
        auto it = m_framedagSubs.find(sid);
        if (it != m_framedagSubs.end()) {
            sessionId = it->second.sessionId;
            subId = it->second.subId;
            m_framedagSubs.erase(it);
        }
    }
    if (sessionId.empty()) {
        auto extra = streamDoc.value("extra", nlohmann::json::object());
        if (extra.is_object() && extra.contains("framedag") && extra["framedag"].is_object()) {
            sessionId = extra["framedag"].value("sessionId", "");
        }
    }
    if (sessionId.empty()) {
        errorOut = "framedag source sessionId is required to stop subscription";
        return false;
    }
    if (subId.empty()) {
        int status = 0;
        std::string err;
        auto list = framedagRequest("GET", "/v1/sessions/" + urlEncodePath(sessionId) +
                                               "/platform-sources",
                                    nlohmann::json::object(), status, err);
        if (status >= 200 && status < 300 && list.is_array()) {
            for (const auto& item : list) {
                if (item.value("platformStreamId", "") == sid) {
                    subId = item.value("id", "");
                    break;
                }
            }
        }
    }
    if (!subId.empty()) {
        int status = 0;
        std::string err;
        framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId) +
                                      "/platform-sources/" + urlEncodePath(subId),
                        nlohmann::json::object(), status, err);
        if (status < 200 || status >= 300) {
            spdlog::warn("FrameDAG platform source delete failed: stream={} sub={} err={}",
                         sid, subId, err);
        }
    }
    // Ensure local MediaStreamHub session is also cleaned even if framedag call raced.
    const std::string waddr = resolveWorkerAddress(streamDoc.value("workerId", ""));
    if (!waddr.empty()) {
        auto stub = getWorkerStub(waddr);
        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::seconds(3));
        framedag::worker::StreamIdRequest sr;
        sr.set_stream_id(sid);
        framedag::common::StatusReply rep;
        stub->StopStream(&ctx, sr, &rep);
    }
    if (!m_store.updateStreamStatus(sid, "stopped", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    return true;
}


} // namespace framedag_cp
