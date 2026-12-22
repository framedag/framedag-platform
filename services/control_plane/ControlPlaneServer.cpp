// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneServer.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <spdlog/spdlog.h>

#include "Crypto.h"
#include "DagSpec.h"
#include "FramePacket.h"
#include "ZipWriter.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace vision_cp {

namespace {

const std::vector<std::string> kAllAdminScopes = {
    "pipelines:read",   "pipelines:write", "models:read",    "models:write",
    "streams:read",     "streams:write",   "policies:read",  "policies:write",
    "triggers:fire",    "deployments:read","deployments:write", "events:read",
    "events:write",     "datasets:export", "workers:read",   "keys:manage",
    "audit:read",
};

int64_t nowSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int val = 0;
            std::istringstream iss(s.substr(i + 1, 2));
            if (iss >> std::hex >> val) {
                out.push_back(static_cast<char>(val));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

std::unordered_map<std::string, std::string> parseQuery(const std::string& query) {
    std::unordered_map<std::string, std::string> out;
    size_t start = 0;
    while (start < query.size()) {
        size_t amp = query.find('&', start);
        std::string pair =
            query.substr(start, amp == std::string::npos ? std::string::npos : amp - start);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            out[urlDecode(pair.substr(0, eq))] = urlDecode(pair.substr(eq + 1));
        } else if (!pair.empty()) {
            out[urlDecode(pair)] = "";
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return out;
}

std::string extractCookie(const std::string& cookieHeader, const std::string& name) {
    size_t pos = 0;
    while (pos < cookieHeader.size()) {
        size_t semi = cookieHeader.find(';', pos);
        std::string item = cookieHeader.substr(
            pos, semi == std::string::npos ? std::string::npos : semi - pos);
        size_t start = item.find_first_not_of(" \t");
        if (start != std::string::npos) {
            item = item.substr(start);
            size_t eq = item.find('=');
            if (eq != std::string::npos && item.substr(0, eq) == name) {
                return item.substr(eq + 1);
            }
        }
        if (semi == std::string::npos) break;
        pos = semi + 1;
    }
    return {};
}

std::string readFileBytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool writeFileBytes(const std::string& path, const void* data, size_t size) {
    std::filesystem::path p(path);
    if (!p.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    return ofs.good();
}

nlohmann::json parseJsonSafe(const std::string& s, nlohmann::json fallback = nlohmann::json::object()) {
    if (s.empty()) return fallback;
    auto j = nlohmann::json::parse(s, nullptr, false);
    return j.is_discarded() ? std::move(fallback) : std::move(j);
}

http::response<http::string_body> makeJsonResp(http::status status,
                                               const nlohmann::json& body,
                                               const std::string& corsOrigin = "",
                                               const std::string& setCookie = "") {
    http::response<http::string_body> res{status, 11};
    res.set(http::field::content_type, "application/json; charset=utf-8");
    res.set(http::field::cache_control, "no-store");
    if (!corsOrigin.empty()) {
        res.set(http::field::access_control_allow_origin, corsOrigin);
        res.set(http::field::access_control_allow_credentials, "true");
        res.set(http::field::access_control_allow_headers, "Authorization, Content-Type");
        res.set(http::field::access_control_allow_methods, "GET, POST, PUT, PATCH, DELETE, OPTIONS");
    }
    if (!setCookie.empty()) {
        res.set(http::field::set_cookie, setCookie);
    }
    res.body() = body.dump();
    res.prepare_payload();
    return res;
}

http::response<http::string_body> makeBinaryResp(http::status status,
                                                 const std::string& contentType,
                                                 std::string data,
                                                 const std::string& disposition = "",
                                                 const std::string& corsOrigin = "") {
    http::response<http::string_body> res{status, 11};
    res.set(http::field::content_type, contentType);
    if (!disposition.empty()) {
        res.set(http::field::content_disposition, disposition);
    }
    if (!corsOrigin.empty()) {
        res.set(http::field::access_control_allow_origin, corsOrigin);
        res.set(http::field::access_control_allow_credentials, "true");
    }
    res.body() = std::move(data);
    res.prepare_payload();
    return res;
}

std::string buildCorsOrigin(const ControlPlaneConfig& cfg, const std::string& originHeader) {
    if (originHeader.empty()) return {};
    for (const auto& allowed : cfg.corsOrigins) {
        if (allowed == "*" || allowed == originHeader) {
            return originHeader;
        }
    }
    return {};
}

nlohmann::json operatorProtoToJson(const vision::common::OperatorDescriptor& op) {
    nlohmann::json ins = nlohmann::json::array();
    for (const auto& p : op.input_ports()) {
        ins.push_back({{"name", p.name()}, {"type", p.type()}});
    }
    nlohmann::json outs = nlohmann::json::array();
    for (const auto& p : op.output_ports()) {
        outs.push_back({{"name", p.name()}, {"type", p.type()}});
    }
    return {
        {"typeId", op.type_id()},
        {"displayName", op.display_name()},
        {"category", op.category()},
        {"runtime", op.runtime()},
        {"description", op.description()},
        {"configJsonSchema", parseJsonSafe(op.config_json_schema(), nlohmann::json::object())},
        {"inputPorts", std::move(ins)},
        {"outputPorts", std::move(outs)},
    };
}

} // namespace

bool AuthPrincipal::hasScope(const std::string& scope) const {
    if (!authenticated) return false;
    if (role == "admin") return true;
    for (const auto& s : scopes) {
        if (s == "*" || s == scope) return true;
    }
    return false;
}

ControlPlaneServer::ControlPlaneServer(ControlPlaneConfig cfg)
    : m_cfg(std::move(cfg)), m_store(m_cfg.dbPath) {}

ControlPlaneServer::~ControlPlaneServer() {
    stop();
}

bool ControlPlaneServer::start(std::string& errorOut) {
    m_cfg.finalizeDefaults();
    std::filesystem::create_directories(m_cfg.dataDir);
    std::filesystem::create_directories(std::filesystem::path(m_cfg.dataDir) / "models");
    std::filesystem::create_directories(std::filesystem::path(m_cfg.dataDir) / "snapshots");
    std::filesystem::create_directories(std::filesystem::path(m_cfg.dataDir) / "hard_examples");

    if (!m_store.init(m_cfg.adminUser, m_cfg.adminPassword, errorOut)) {
        return false;
    }

    m_jwtKey = vision_auth::Ed25519KeyPair::loadOrGenerate(m_cfg.jwtKeyPath);

    if (!m_cfg.oidcIssuer.empty() || !m_cfg.oidcJwksUri.empty() || !m_cfg.staticJwksJson.empty()) {
        vision_auth::JwksClient::Options opts;
        opts.oidcIssuer = m_cfg.oidcIssuer;
        opts.jwksUri = m_cfg.oidcJwksUri;
        opts.staticJwksJson = m_cfg.staticJwksJson;
        opts.tlsVerify = m_cfg.oidcTlsVerify;
        m_oidcJwks = std::make_unique<vision_auth::JwksClient>(opts);
    }

    // Start gRPC control service
    m_grpcImpl = std::make_unique<GrpcControlImpl>(this);
    const std::string grpcAddr = m_cfg.grpcHost + ":" + std::to_string(m_cfg.grpcPort);
    int selectedGrpcPort = 0;
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    builder.SetMaxSendMessageSize(64 * 1024 * 1024);
    builder.AddListeningPort(grpcAddr, grpc::InsecureServerCredentials(), &selectedGrpcPort);
    builder.RegisterService(m_grpcImpl.get());
    m_grpcServer = builder.BuildAndStart();
    if (!m_grpcServer || selectedGrpcPort <= 0) {
        errorOut = "Failed to bind gRPC VisionControlService on " + grpcAddr;
        return false;
    }
    m_boundGrpcPort = static_cast<uint16_t>(selectedGrpcPort);

    // Start HTTP/WS server
    try {
        m_ioc = std::make_unique<net::io_context>();
        auto addr = net::ip::make_address(m_cfg.httpHost);
        tcp::endpoint ep{addr, m_cfg.httpPort};
        m_acceptor = std::make_unique<tcp::acceptor>(*m_ioc);
        m_acceptor->open(ep.protocol());
        m_acceptor->set_option(net::socket_base::reuse_address(true));
        m_acceptor->bind(ep);
        m_acceptor->listen(net::socket_base::max_listen_connections);
        m_boundHttpPort = m_acceptor->local_endpoint().port();
    } catch (const std::exception& e) {
        errorOut = std::string("Failed to bind HTTP server: ") + e.what();
        m_grpcServer->Shutdown();
        m_grpcServer.reset();
        return false;
    }

    m_running.store(true);
    m_acceptThread = std::thread([this]() { acceptLoop(); });
    m_policyThread = std::thread([this]() { policyLoop(); });

    spdlog::info("VisionControlPlane HTTP/WS listening on http://{}:{}", m_cfg.httpHost,
                 m_boundHttpPort);
    spdlog::info("VisionControlPlane gRPC listening on {}:{}", m_cfg.grpcHost, m_boundGrpcPort);
    return true;
}

void ControlPlaneServer::stop() {
    if (!m_running.exchange(false)) return;
    if (m_policyThread.joinable()) {
        m_policyThread.join();
    }
    if (m_acceptor && m_boundHttpPort > 0) {
        try {
            net::io_context wakeIoc;
            tcp::socket wakeSock(wakeIoc);
            boost::system::error_code ec;
            auto wakeIp = (m_cfg.httpHost == "0.0.0.0" || m_cfg.httpHost.empty())
                              ? "127.0.0.1"
                              : m_cfg.httpHost;
            wakeSock.connect(tcp::endpoint(net::ip::make_address(wakeIp), m_boundHttpPort), ec);
            wakeSock.close(ec);
        } catch (...) {
        }
        boost::system::error_code ec;
        m_acceptor->close(ec);
    }
    if (m_acceptThread.joinable()) {
        m_acceptThread.join();
    }
    if (m_grpcServer) {
        m_grpcServer->Shutdown();
        m_grpcServer.reset();
    }
    m_acceptor.reset();
    m_ioc.reset();
}

void ControlPlaneServer::fillStreamConfigProto(const nlohmann::json& s,
                                               vision::worker::StreamConfigRequest* out) {
    if (!out) return;
    out->set_stream_id(s.value("id", ""));
    out->set_protocol(s.value("protocol", "test_pattern"));
    out->set_uri(s.value("uri", ""));
    out->set_auth_json(s.value("auth", nlohmann::json::object()).dump());
    out->set_ingest_mode(s.value("ingestMode", "pull"));
    out->set_lifecycle_mode(s.value("lifecycleMode", "on_demand"));
    out->set_idle_timeout_sec(s.value("idleTimeoutSec", 30));
    out->set_pre_roll_sec(s.value("preRollSec", 0));
    out->set_reconnect_json(s.value("reconnect", nlohmann::json::object()).dump());
    out->set_extra_json(s.value("extra", nlohmann::json::object()).dump());
}

void ControlPlaneServer::reconcileDeployment(const nlohmann::json& dep, bool forcePush) {
    if (dep.value("status", "") != "running") return;
    const std::string depId = dep.value("id", "");
    const std::string polId = dep.value("policyId", "");
    const std::string streamId = dep.value("streamId", "");
    nlohmann::json pol = nlohmann::json::object();
    if (!polId.empty()) {
        if (auto p = m_store.findPolicy(polId)) pol = *p;
    }

    bool streamOnline = true;
    if (!streamId.empty()) {
        if (auto s = m_store.findStream(streamId, false)) {
            const std::string st = s->value("status", "idle");
            streamOnline = (st != "offline" && st != "error");
        }
    }

    const auto eval = m_policyEngine.evaluate(
        depId, pol, streamOnline, dep.value("manualOverride", nlohmann::json::object()), nowMs());
    const std::string prevState = dep.value("activationState", "");
    const std::string prevReason = dep.value("activationReason", "");

    if (!forcePush && eval.activationState == prevState && eval.reason == prevReason &&
        !eval.flushPreRoll) {
        return;
    }

    m_store.updateDeploymentActivation(depId, eval.activationState, eval.reason);
    const std::string waddr = resolveWorkerAddress(dep.value("workerId", ""));
    if (waddr.empty()) return;

    auto stub = getWorkerStub(waddr);
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    vision::worker::ActivationUpdateRequest req;
    req.set_deployment_id(depId);
    req.set_active(eval.active);
    req.set_target_fps(eval.targetFps);
    req.set_alert_enabled(eval.alertEnabled);
    req.set_activation_state(eval.activationState);
    req.set_reason(eval.reason);
    req.set_flush_pre_roll(eval.flushPreRoll);
    req.set_motion_config_json(eval.motionConfig.dump());
    vision::common::StatusReply rep;
    stub->SetDeploymentActivation(&ctx, req, &rep);
}

void ControlPlaneServer::policyLoop() {
    while (m_running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        if (!m_running.load()) break;
        try {
            auto deps = m_store.listDeployments();
            for (const auto& d : deps) {
                if (d.value("status", "") == "running") {
                    reconcileDeployment(d, false);
                }
            }
        } catch (...) {
        }
    }
}

void ControlPlaneServer::acceptLoop() {
    while (m_running.load()) {
        tcp::socket socket(*m_ioc);
        boost::system::error_code ec;
        m_acceptor->accept(socket, ec);
        if (ec) {
            if (!m_running.load()) break;
            continue;
        }
        std::thread([this, s = std::move(socket)]() mutable {
            handleConnection(std::move(s));
        }).detach();
    }
}

std::shared_ptr<vision::worker::VisionWorkerService::Stub> ControlPlaneServer::getWorkerStub(
    const std::string& address) {
    std::lock_guard<std::mutex> lock(m_stubMutex);
    auto it = m_workerStubs.find(address);
    if (it != m_workerStubs.end()) return it->second;
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    args.SetMaxSendMessageSize(64 * 1024 * 1024);
    auto ch = grpc::CreateCustomChannel(address, grpc::InsecureChannelCredentials(), args);
    auto stub = vision::worker::VisionWorkerService::NewStub(ch);
    std::shared_ptr<vision::worker::VisionWorkerService::Stub> sp(std::move(stub));
    m_workerStubs[address] = sp;
    return sp;
}

std::string ControlPlaneServer::resolveWorkerAddress(const std::string& workerId) {
    std::optional<WorkerRecord> w;
    if (!workerId.empty()) {
        w = m_store.findWorker(workerId);
    }
    if (!w) {
        w = m_store.pickActiveWorker();
    }
    if (!w) return {};
    return w->host + ":" + std::to_string(w->grpcPort);
}

std::unordered_map<std::string, std::string> ControlPlaneServer::collectModelPaths() {
    std::unordered_map<std::string, std::string> mp;
    for (const auto& m : m_store.listModels()) {
        const std::string id = m.value("id", "");
        const std::string fp = m.value("filePath", "");
        if (!id.empty() && !fp.empty()) {
            mp[id] = fp;
        }
    }
    return mp;
}

AuthPrincipal ControlPlaneServer::authenticate(const std::string& authHeader,
                                               const std::string& queryToken) {
    AuthPrincipal p;
    std::string token = queryToken;
    if (token.empty() && authHeader.size() > 7 &&
        (authHeader.substr(0, 7) == "Bearer " || authHeader.substr(0, 7) == "bearer ")) {
        token = authHeader.substr(7);
    }
    if (token.empty()) return p;

    // 1. Prefixed scoped API Key (vis_sk_<id>.<secret>)
    if (vision_auth::isApiKeyFormat(token)) {
        auto parsed = vision_auth::parseApiKey(token);
        if (!parsed) return p;
        auto rec = m_store.findApiKeyById(parsed->id);
        if (!rec || rec->revoked) return p;
        if (rec->expiresAt > 0 && rec->expiresAt <= nowSec()) return p;
        const std::string gotHash = vision_auth::sha256Hex(parsed->secret);
        if (!vision_auth::constantTimeEquals(gotHash, rec->secretHash)) return p;
        m_store.touchApiKeyLastUsed(rec->id, nowSec());
        p.authenticated = true;
        p.subject = rec->prefix;
        p.actorType = "api_key";
        p.role = "service";
        p.scopes = rec->scopes;
        return p;
    }

    // 2. Local Ed25519 JWT
    {
        vision_auth::JwtVerifyOptions opts;
        opts.expectedIssuer = m_cfg.jwtIssuer;
        opts.expectedAudience = m_cfg.jwtAudience;
        opts.expectedType = "access";
        nlohmann::json payload;
        std::string err;
        if (vision_auth::verifyJwtWithJwk(token, m_jwtKey.toPublicJwk(), opts, payload, err)) {
            p.authenticated = true;
            p.subject = payload.value("username", payload.value("sub", "admin"));
            p.actorType = "user";
            p.role = payload.value("role", "admin");
            if (payload.contains("scopes") && payload["scopes"].is_array()) {
                for (const auto& s : payload["scopes"]) {
                    if (s.is_string()) p.scopes.push_back(s.get<std::string>());
                }
            }
            return p;
        }
    }

    // 3. External OIDC / JWKS Bearer JWT
    if (m_oidcJwks) {
        vision_auth::JwtVerifyOptions opts;
        opts.expectedIssuer = m_cfg.oidcIssuer;
        opts.expectedAudience = m_cfg.oidcAudience;
        nlohmann::json payload;
        std::string err;
        if (m_oidcJwks->verifyJwt(token, opts, payload, err)) {
            p.authenticated = true;
            p.subject = payload.value("preferred_username",
                                      payload.value("email", payload.value("sub", "oidc-user")));
            p.actorType = "oidc";
            p.role = "admin";
            p.scopes = kAllAdminScopes;
            return p;
        }
    }

    return p;
}

std::string ControlPlaneServer::issueAccessToken(const std::string& userId,
                                                 const std::string& username,
                                                 const std::string& role,
                                                 const std::vector<std::string>& scopes) {
    const int64_t now = nowSec();
    nlohmann::json payload = {
        {"iss", m_cfg.jwtIssuer},
        {"aud", m_cfg.jwtAudience},
        {"sub", userId},
        {"username", username},
        {"role", role},
        {"type", "access"},
        {"scopes", scopes},
        {"jti", vision_auth::randomHex(8)},
        {"iat", now},
        {"exp", now + m_cfg.accessTokenTtlSec},
    };
    return vision_auth::signJwtEd25519(payload, m_jwtKey);
}

std::string ControlPlaneServer::createRefreshCookie(const std::string& userId,
                                                    const std::string& familyId) {
    const std::string rawToken = vision_auth::randomBase64Url(32);
    RefreshSessionRecord rec;
    rec.id = "rt_" + vision_auth::randomHex(8);
    rec.userId = userId;
    rec.tokenHash = vision_auth::sha256Hex(rawToken);
    rec.familyId = familyId.empty() ? ("fam_" + vision_auth::randomHex(8)) : familyId;
    rec.revoked = false;
    rec.expiresAt = nowSec() + m_cfg.refreshTokenTtlSec;
    rec.createdAt = nowSec();
    m_store.insertRefreshSession(rec);
    return buildSetRefreshCookie(rawToken, m_cfg.refreshTokenTtlSec);
}

std::string ControlPlaneServer::buildSetRefreshCookie(const std::string& rawToken,
                                                      int maxAgeSec) const {
    std::ostringstream oss;
    oss << "vis_refresh=" << rawToken << "; Path=/v1/auth; HttpOnly; SameSite=Lax; Max-Age="
        << maxAgeSec;
    if (m_cfg.cookieSecure) oss << "; Secure";
    return oss.str();
}

void ControlPlaneServer::handleReportEvent(const vision::common::VisionEvent& ev) {
    m_eventsReceivedTotal.fetch_add(1, std::memory_order_relaxed);
    const std::string evId = ev.id().empty() ? ("ev_" + vision_auth::randomHex(6)) : ev.id();

    std::string snapshotPath;
    if (!ev.snapshot_jpeg().empty()) {
        snapshotPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" / (evId + ".jpg"))
                           .string();
        writeFileBytes(snapshotPath, ev.snapshot_jpeg().data(), ev.snapshot_jpeg().size());
    }

    auto payloadJson = parseJsonSafe(ev.payload_json(), nlohmann::json::object());
    const int64_t ts = ev.timestamp_ms() > 0 ? ev.timestamp_ms() : nowMs();

    m_store.insertEvent({
        {"id", evId},
        {"deploymentId", ev.deployment_id()},
        {"pipelineId", ev.pipeline_id()},
        {"workerId", ev.worker_id()},
        {"kind", ev.kind().empty() ? "custom" : ev.kind()},
        {"severity", ev.severity().empty() ? "warning" : ev.severity()},
        {"label", ev.label()},
        {"confidence", ev.confidence()},
        {"payload", payloadJson},
        {"snapshotPath", snapshotPath},
        {"imageWidth", ev.image_width()},
        {"imageHeight", ev.image_height()},
        {"isHardExample", ev.is_hard_example()},
        {"timestampMs", ts},
    });

    if (ev.is_hard_example() && !ev.snapshot_jpeg().empty()) {
        const std::string hxId = "hx_" + vision_auth::randomHex(6);
        const std::string imgPath =
            (std::filesystem::path(m_cfg.dataDir) / "hard_examples" / (hxId + ".jpg")).string();
        writeFileBytes(imgPath, ev.snapshot_jpeg().data(), ev.snapshot_jpeg().size());

        nlohmann::json anns = vision_core::FramePacket::makeEmptyAnnotations();
        if (payloadJson.contains("detections") && payloadJson["detections"].is_array()) {
            anns["detections"] = payloadJson["detections"];
        } else if (payloadJson.contains("detection") && payloadJson["detection"].is_object()) {
            anns["detections"].push_back(payloadJson["detection"]);
        } else if (payloadJson.contains("bbox")) {
            anns["detections"].push_back(payloadJson["bbox"]);
        }
        m_store.insertHardExample({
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
        });
    }
}

grpc::Status ControlPlaneServer::GrpcControlImpl::RegisterWorker(
    grpc::ServerContext* /*context*/,
    const vision::worker::WorkerInfo* request,
    vision::common::StatusReply* response) {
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

    m_owner->m_store.upsertWorker(w);
    spdlog::info("Worker registered: {} ({}:{}, {} ops)", w.id, w.host, w.grpcPort,
                 w.operators.size());
    response->set_ok(true);
    response->set_message("registered");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::Heartbeat(
    grpc::ServerContext* /*context*/,
    const vision::worker::HeartbeatRequest* request,
    vision::common::StatusReply* response) {
    const bool updated = m_owner->m_store.updateWorkerHeartbeat(
        request->worker_id(), request->cpu_load(), request->active_deployments(),
        request->total_fps(), request->uptime_sec(), nowMs());
    response->set_ok(updated);
    response->set_message(updated ? "ok" : "worker_not_registered");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::ReportEvent(
    grpc::ServerContext* /*context*/,
    const vision::common::VisionEvent* request,
    vision::common::StatusReply* response) {
    m_owner->handleReportEvent(*request);

    // Evaluate cross-stream visual cascade rules
    auto deps = m_owner->m_store.listDeployments();
    nlohmann::json polMap = nlohmann::json::object();
    for (const auto& p : m_owner->m_store.listPolicies()) {
        polMap[p.value("id", "")] = p;
    }
    auto woken = m_owner->m_policyEngine.onVisionEvent(
        request->deployment_id(), request->kind(), request->confidence(), deps, polMap, nowMs());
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
    const vision::common::StreamStatusEvent* request,
    vision::common::StatusReply* response) {
    const int64_t ts = request->timestamp_ms() > 0 ? request->timestamp_ms() : nowMs();
    m_owner->m_store.updateStreamStatus(
        request->stream_id(), request->status(), request->fps(), request->bitrate_kbps(),
        request->width(), request->height(), request->codec(), request->last_error(),
        request->status() == "online" ? ts : 0);
    response->set_ok(true);
    response->set_message("status_updated");
    return grpc::Status::OK;
}

void ControlPlaneServer::handleWsOverlay(tcp::socket socket,
                                         const std::string& deploymentId,
                                         const std::string& rawTarget,
                                         const std::string& authHeader,
                                         const std::string& /*cookieHeader*/) {
    std::string queryStr;
    if (auto qpos = rawTarget.find('?'); qpos != std::string::npos) {
        queryStr = rawTarget.substr(qpos + 1);
    }
    auto q = parseQuery(queryStr);
    auto principal = authenticate(authHeader, q.count("token") ? q["token"] : "");

    auto dep = m_store.findDeployment(deploymentId);
    if (!dep || !principal.authenticated || !principal.hasScope("deployments:read")) {
        return;
    }

    const std::string workerAddr = resolveWorkerAddress(dep->value("workerId", ""));
    if (workerAddr.empty()) return;

    m_wsClientsActive.fetch_add(1, std::memory_order_relaxed);
    struct ActiveGuard {
        std::atomic<uint64_t>& c;
        ~ActiveGuard() { c.fetch_sub(1, std::memory_order_relaxed); }
    } activeGuard{m_wsClientsActive};

    try {
        websocket::stream<tcp::socket> ws(std::move(socket));
        ws.accept();
        ws.text(true);

        auto stub = getWorkerStub(workerAddr);
        grpc::ClientContext ctx;
        vision::worker::OverlayFrameRequest req;
        req.set_deployment_id(deploymentId);
        auto reader = stub->StreamOverlay(&ctx, req);

        vision::worker::OverlayFrame frame;
        while (m_running.load() && reader->Read(&frame)) {
            nlohmann::json msg = {
                {"deploymentId", frame.deployment_id()},
                {"frameId", frame.frame_id()},
                {"timestampMs", frame.timestamp_ms()},
                {"width", frame.width()},
                {"height", frame.height()},
                {"fps", frame.fps()},
                {"droppedFrames", frame.dropped_frames()},
                {"previewJpegBase64", vision_auth::base64Encode(frame.preview_jpeg())},
                {"annotations", parseJsonSafe(frame.annotations_json(), nlohmann::json::object())},
                {"nodeTimings", parseJsonSafe(frame.node_timings_json(), nlohmann::json::array())},
            };
            boost::system::error_code ec;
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

void ControlPlaneServer::handleConnection(tcp::socket socket) {
    try {
        beast::flat_buffer buffer;
        http::request_parser<http::string_body> parser;
        parser.body_limit(64 * 1024 * 1024);

        boost::system::error_code ec;
        http::read(socket, buffer, parser, ec);
        if (ec) return;

        auto req = parser.release();
        m_httpRequestsTotal.fetch_add(1, std::memory_order_relaxed);

        const std::string rawTarget = std::string(req.target());
        std::string path = rawTarget;
        std::string queryStr;
        if (auto qpos = rawTarget.find('?'); qpos != std::string::npos) {
            path = rawTarget.substr(0, qpos);
            queryStr = rawTarget.substr(qpos + 1);
        }
        auto query = parseQuery(queryStr);
        const std::string origin = std::string(req[http::field::origin]);
        const std::string cors = buildCorsOrigin(m_cfg, origin);
        const std::string authHeader = std::string(req[http::field::authorization]);
        const std::string cookieHeader = std::string(req[http::field::cookie]);

        // Handle WebSocket upgrade: /v1/ws/deployments/:id/overlay
        if (websocket::is_upgrade(req)) {
            static const std::regex wsRe("^/v1/ws/deployments/([^/]+)/overlay$");
            std::smatch m;
            if (std::regex_match(path, m, wsRe)) {
                // Re-accept using Beast WebSocket handshake from the already-read request
                auto qtok = query.count("token") ? query["token"] : "";
                auto principal = authenticate(authHeader, qtok);
                auto dep = m_store.findDeployment(m[1].str());
                if (!principal.authenticated || !principal.hasScope("deployments:read") || !dep) {
                    auto r = makeJsonResp(http::status::unauthorized,
                                          {{"error", "unauthorized_or_not_found"}}, cors);
                    http::write(socket, r, ec);
                    return;
                }
                const std::string workerAddr = resolveWorkerAddress(dep->value("workerId", ""));
                if (workerAddr.empty()) {
                    auto r = makeJsonResp(http::status::service_unavailable,
                                          {{"error", "no_worker_available"}}, cors);
                    http::write(socket, r, ec);
                    return;
                }

                m_wsClientsActive.fetch_add(1, std::memory_order_relaxed);
                struct Guard {
                    std::atomic<uint64_t>& c;
                    ~Guard() { c.fetch_sub(1, std::memory_order_relaxed); }
                } g{m_wsClientsActive};

                websocket::stream<tcp::socket> ws(std::move(socket));
                ws.accept(req, ec);
                if (ec) return;
                ws.text(true);

                auto stub = getWorkerStub(workerAddr);
                grpc::ClientContext ctx;
                vision::worker::OverlayFrameRequest oreq;
                oreq.set_deployment_id(m[1].str());
                auto reader = stub->StreamOverlay(&ctx, oreq);
                vision::worker::OverlayFrame frame;
                while (m_running.load() && reader->Read(&frame)) {
                    nlohmann::json msg = {
                        {"deploymentId", frame.deployment_id()},
                        {"frameId", frame.frame_id()},
                        {"timestampMs", frame.timestamp_ms()},
                        {"width", frame.width()},
                        {"height", frame.height()},
                        {"fps", frame.fps()},
                        {"droppedFrames", frame.dropped_frames()},
                        {"previewJpegBase64", vision_auth::base64Encode(frame.preview_jpeg())},
                        {"annotations",
                         parseJsonSafe(frame.annotations_json(), nlohmann::json::object())},
                        {"nodeTimings",
                         parseJsonSafe(frame.node_timings_json(), nlohmann::json::object())},
                        {"activationState", frame.activation_state()},
                        {"activationReason", frame.activation_reason()},
                        {"alertEnabled", frame.alert_enabled()},
                    };
                    ws.write(net::buffer(msg.dump()), ec);
                    if (ec) {
                        ctx.TryCancel();
                        break;
                    }
                }
                ctx.TryCancel();
                ws.close(websocket::close_code::normal, ec);
                return;
            }

            static const std::regex wsStreamRe("^/v1/ws/streams/([^/]+)/preview$");
            if (std::regex_match(path, m, wsStreamRe)) {
                const std::string sid = m[1].str();
                auto qtok = query.count("token") ? query["token"] : "";
                auto principal = authenticate(authHeader, qtok);
                auto streamDoc = m_store.findStream(sid, true);
                if (!principal.authenticated || !principal.hasScope("streams:read") || !streamDoc) {
                    auto r = makeJsonResp(http::status::unauthorized,
                                          {{"error", "unauthorized_or_not_found"}}, cors);
                    http::write(socket, r, ec);
                    return;
                }
                auto waddr = resolveWorkerAddress(streamDoc->value("workerId", ""));
                if (waddr.empty()) {
                    auto r = makeJsonResp(http::status::service_unavailable,
                                          {{"error", "no_worker_available"}}, cors);
                    http::write(socket, r, ec);
                    return;
                }
                auto stub = getWorkerStub(waddr);
                // Ensure stream is started before previewing
                {
                    grpc::ClientContext sctx;
                    vision::worker::StreamConfigRequest sreq;
                    fillStreamConfigProto(*streamDoc, &sreq);
                    vision::common::StatusReply srep;
                    stub->StartStream(&sctx, sreq, &srep);
                }

                websocket::stream<tcp::socket> ws(std::move(socket));
                ws.accept(req, ec);
                if (ec) return;
                ws.text(true);

                grpc::ClientContext ctx;
                vision::worker::StreamIdRequest preq;
                preq.set_stream_id(sid);
                auto reader = stub->StreamPreview(&ctx, preq);
                vision::worker::OverlayFrame frame;
                while (m_running.load() && reader->Read(&frame)) {
                    nlohmann::json msg = {
                        {"streamId", sid},
                        {"frameId", frame.frame_id()},
                        {"timestampMs", frame.timestamp_ms()},
                        {"width", frame.width()},
                        {"height", frame.height()},
                        {"fps", frame.fps()},
                        {"previewJpegBase64", vision_auth::base64Encode(frame.preview_jpeg())},
                    };
                    ws.write(net::buffer(msg.dump()), ec);
                    if (ec) {
                        ctx.TryCancel();
                        break;
                    }
                }
                ctx.TryCancel();
                ws.close(websocket::close_code::normal, ec);
                return;
            }
        }

        auto send = [&](http::response<http::string_body> res) {
            res.keep_alive(false);
            http::write(socket, res, ec);
        };

        // CORS preflight
        if (req.method() == http::verb::options) {
            http::response<http::string_body> res{http::status::no_content, 11};
            if (!cors.empty()) {
                res.set(http::field::access_control_allow_origin, cors);
                res.set(http::field::access_control_allow_credentials, "true");
                res.set(http::field::access_control_allow_headers, "Authorization, Content-Type");
                res.set(http::field::access_control_allow_methods,
                        "GET, POST, PUT, PATCH, DELETE, OPTIONS");
            }
            res.prepare_payload();
            send(std::move(res));
            return;
        }

        // Public endpoints
        if (req.method() == http::verb::get && path == "/health") {
            send(makeJsonResp(http::status::ok,
                              {{"status", "ok"},
                               {"service", "vision_control_plane"},
                               {"stats", m_store.getStats()}},
                              cors));
            return;
        }

        if (req.method() == http::verb::get && path == "/metrics") {
            auto stats = m_store.getStats();
            std::ostringstream oss;
            oss << "# TYPE vision_http_requests_total counter\n"
                << "vision_http_requests_total " << m_httpRequestsTotal.load() << "\n"
                << "# TYPE vision_events_received_total counter\n"
                << "vision_events_received_total " << m_eventsReceivedTotal.load() << "\n"
                << "# TYPE vision_ws_clients_active gauge\n"
                << "vision_ws_clients_active " << m_wsClientsActive.load() << "\n"
                << "# TYPE vision_models_total gauge\n"
                << "vision_models_total " << stats.value("models", 0) << "\n"
                << "# TYPE vision_pipelines_total gauge\n"
                << "vision_pipelines_total " << stats.value("pipelines", 0) << "\n"
                << "# TYPE vision_deployments_active gauge\n"
                << "vision_deployments_active " << stats.value("activeDeployments", 0) << "\n"
                << "# TYPE vision_workers_total gauge\n"
                << "vision_workers_total " << stats.value("workers", 0) << "\n"
                << "# TYPE vision_hard_examples_total gauge\n"
                << "vision_hard_examples_total " << stats.value("hardExamples", 0) << "\n";
            for (const auto& w : m_store.listWorkers()) {
                oss << "vision_worker_fps{worker_id=\"" << w.id << "\"} " << w.totalFps << "\n";
            }
            send(makeBinaryResp(http::status::ok, "text/plain; version=0.0.4", oss.str(), "",
                                cors));
            return;
        }

        if (req.method() == http::verb::get && path == "/.well-known/jwks.json") {
            send(makeJsonResp(http::status::ok,
                              {{"keys", nlohmann::json::array({m_jwtKey.toPublicJwk()})}}, cors));
            return;
        }

        if (req.method() == http::verb::get && path == "/v1/auth/config") {
            nlohmann::json oidcCfg = {{"enabled", m_oidcJwks != nullptr && !m_cfg.oidcClientId.empty()}};
            if (!m_cfg.oidcIssuer.empty()) {
                oidcCfg["issuer"] = m_cfg.oidcIssuer;
                oidcCfg["clientId"] = m_cfg.oidcClientId;
                oidcCfg["redirectUri"] = m_cfg.oidcRedirectUri;
            }
            send(makeJsonResp(http::status::ok,
                              {{"passwordLogin", true},
                               {"apiKeyPrefix", "vis_sk_"},
                               {"availableScopes", kAllAdminScopes},
                               {"oidc", oidcCfg}},
                              cors));
            return;
        }

        if (req.method() == http::verb::post && path == "/v1/auth/login") {
            auto body = parseJsonSafe(req.body());
            const std::string username = body.value("username", "");
            const std::string password = body.value("password", "");
            auto user = m_store.findUserByUsername(username);
            if (!user || !vision_auth::verifyPasswordScrypt(password, user->passwordHash)) {
                m_store.appendAuditLog(username.empty() ? "unknown" : username, "user",
                                       "auth.login", "session", "denied", "invalid_credentials");
                send(makeJsonResp(http::status::unauthorized,
                                  {{"error", "invalid_credentials"}}, cors));
                return;
            }
            const std::string accessToken =
                issueAccessToken(user->id, user->username, user->role, kAllAdminScopes);
            const std::string cookie = createRefreshCookie(user->id);
            m_store.appendAuditLog(user->username, "user", "auth.login", "session", "ok");
            send(makeJsonResp(http::status::ok,
                              {{"accessToken", accessToken},
                               {"expiresIn", m_cfg.accessTokenTtlSec},
                               {"user",
                                {{"id", user->id},
                                 {"username", user->username},
                                 {"role", user->role},
                                 {"scopes", kAllAdminScopes}}}},
                              cors, cookie));
            return;
        }

        if (req.method() == http::verb::post && path == "/v1/auth/refresh") {
            const std::string rawTok = extractCookie(cookieHeader, "vis_refresh");
            if (rawTok.empty()) {
                send(makeJsonResp(http::status::unauthorized,
                                  {{"error", "missing_refresh_cookie"}}, cors));
                return;
            }
            const std::string hash = vision_auth::sha256Hex(rawTok);
            auto sess = m_store.findRefreshSessionByHash(hash);
            if (!sess) {
                send(makeJsonResp(http::status::unauthorized,
                                  {{"error", "invalid_refresh_token"}}, cors));
                return;
            }
            if (sess->revoked || sess->expiresAt <= nowSec()) {
                m_store.revokeRefreshFamily(sess->familyId);
                send(makeJsonResp(http::status::unauthorized,
                                  {{"error", "refresh_token_revoked_or_expired"}}, cors,
                                  buildSetRefreshCookie("", 0)));
                return;
            }
            auto user = m_store.findUserById(sess->userId);
            if (!user) {
                send(makeJsonResp(http::status::unauthorized, {{"error", "user_not_found"}}, cors));
                return;
            }
            m_store.revokeRefreshSession(sess->id);
            const std::string newCookie = createRefreshCookie(user->id, sess->familyId);
            const std::string accessToken =
                issueAccessToken(user->id, user->username, user->role, kAllAdminScopes);
            send(makeJsonResp(http::status::ok,
                              {{"accessToken", accessToken},
                               {"expiresIn", m_cfg.accessTokenTtlSec},
                               {"user",
                                {{"id", user->id},
                                 {"username", user->username},
                                 {"role", user->role},
                                 {"scopes", kAllAdminScopes}}}},
                              cors, newCookie));
            return;
        }

        if (req.method() == http::verb::post && path == "/v1/auth/logout") {
            const std::string rawTok = extractCookie(cookieHeader, "vis_refresh");
            if (!rawTok.empty()) {
                auto sess = m_store.findRefreshSessionByHash(vision_auth::sha256Hex(rawTok));
                if (sess) m_store.revokeRefreshFamily(sess->familyId);
            }
            send(makeJsonResp(http::status::ok, {{"ok", true}}, cors,
                              buildSetRefreshCookie("", 0)));
            return;
        }

        if (req.method() == http::verb::post && path == "/v1/auth/oidc/exchange") {
            if (!m_oidcJwks) {
                send(makeJsonResp(http::status::bad_request, {{"error", "oidc_not_configured"}},
                                  cors));
                return;
            }
            auto body = parseJsonSafe(req.body());
            const std::string code = body.value("code", "");
            const std::string codeVerifier = body.value("codeVerifier", "");
            const std::string redirectUri = body.value("redirectUri", m_cfg.oidcRedirectUri);
            std::string discErr;
            auto disc = m_oidcJwks->discovery(discErr);
            if (!disc || disc->tokenEndpoint.empty()) {
                send(makeJsonResp(http::status::bad_gateway,
                                  {{"error", "oidc_discovery_failed"}, {"detail", discErr}}, cors));
                return;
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
                vision_auth::httpPostFormJson(disc->tokenEndpoint, form, 4000, m_cfg.oidcTlsVerify);
            if (!tokRes.ok || !tokRes.body.contains("id_token")) {
                send(makeJsonResp(http::status::unauthorized,
                                  {{"error", "oidc_exchange_failed"}, {"detail", tokRes.error}},
                                  cors));
                return;
            }
            const std::string idToken = tokRes.body.value("id_token", "");
            vision_auth::JwtVerifyOptions vopts;
            vopts.expectedIssuer = m_cfg.oidcIssuer;
            vopts.expectedAudience = m_cfg.oidcClientId;
            nlohmann::json claims;
            std::string verr;
            if (!m_oidcJwks->verifyJwt(idToken, vopts, claims, verr)) {
                send(makeJsonResp(http::status::unauthorized,
                                  {{"error", "invalid_id_token"}, {"detail", verr}}, cors));
                return;
            }
            const std::string uname =
                claims.value("preferred_username", claims.value("email", claims.value("sub", "oidc")));
            const std::string uid = "oidc_" + vision_auth::sha256Hex(uname).substr(0, 12);
            m_store.upsertUser(uid, uname, "oidc-external", "admin");
            const std::string accessToken = issueAccessToken(uid, uname, "admin", kAllAdminScopes);
            const std::string cookie = createRefreshCookie(uid);
            m_store.appendAuditLog(uname, "oidc", "auth.oidc_login", "session", "ok");
            send(makeJsonResp(http::status::ok,
                              {{"accessToken", accessToken},
                               {"expiresIn", m_cfg.accessTokenTtlSec},
                               {"user",
                                {{"id", uid},
                                 {"username", uname},
                                 {"role", "admin"},
                                 {"scopes", kAllAdminScopes}}}},
                              cors, cookie));
            return;
        }

        // Everything below requires auth
        auto principal = authenticate(authHeader, query.count("token") ? query["token"] : "");
        if (!principal.authenticated) {
            send(makeJsonResp(http::status::unauthorized, {{"error", "unauthorized"}}, cors));
            return;
        }

        auto requireScope = [&](const std::string& scope) -> bool {
            if (!principal.hasScope(scope)) {
                send(makeJsonResp(http::status::forbidden,
                                  {{"error", "forbidden"}, {"requiredScope", scope}}, cors));
                return false;
            }
            return true;
        };

        if (req.method() == http::verb::get && path == "/v1/auth/me") {
            send(makeJsonResp(http::status::ok,
                              {{"subject", principal.subject},
                               {"actorType", principal.actorType},
                               {"role", principal.role},
                               {"scopes", principal.scopes}},
                              cors));
            return;
        }

        // API Keys
        if (req.method() == http::verb::get && path == "/v1/api-keys") {
            if (!requireScope("keys:manage")) return;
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
            send(makeJsonResp(http::status::ok, {{"keys", arr}}, cors));
            return;
        }
        if (req.method() == http::verb::post && path == "/v1/api-keys") {
            if (!requireScope("keys:manage")) return;
            auto body = parseJsonSafe(req.body());
            auto gen = vision_auth::generateApiKey();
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
            rec.createdBy = principal.subject;
            rec.createdAt = nowSec();
            m_store.insertApiKey(rec);
            m_store.appendAuditLog(principal.subject, principal.actorType, "api_key.create",
                                   rec.prefix, "ok");
            send(makeJsonResp(http::status::created,
                              {{"id", rec.id},
                               {"name", rec.name},
                               {"prefix", rec.prefix},
                               {"key", gen.fullKey},
                               {"scopes", rec.scopes},
                               {"expiresAt", rec.expiresAt}},
                              cors));
            return;
        }
        {
            static const std::regex keyDelRe("^/v1/api-keys/([^/]+)$");
            std::smatch m;
            if (req.method() == http::verb::delete_ && std::regex_match(path, m, keyDelRe)) {
                if (!requireScope("keys:manage")) return;
                const bool ok = m_store.revokeApiKey(m[1].str());
                m_store.appendAuditLog(principal.subject, principal.actorType, "api_key.revoke",
                                       m[1].str(), ok ? "ok" : "not_found");
                send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                                  {{"ok", ok}}, cors));
                return;
            }
        }

        if (req.method() == http::verb::get && path == "/v1/audit-logs") {
            if (!requireScope("audit:read")) return;
            const int limit = query.count("limit") ? std::stoi(query["limit"]) : 100;
            send(makeJsonResp(http::status::ok, {{"logs", m_store.listAuditLogs(limit)}}, cors));
            return;
        }

        // Workers & Operators
        if (req.method() == http::verb::get && path == "/v1/workers") {
            if (!requireScope("workers:read")) return;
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
            send(makeJsonResp(http::status::ok, {{"workers", arr}}, cors));
            return;
        }

        if (req.method() == http::verb::get && path == "/v1/operators") {
            if (!requireScope("pipelines:read")) return;
            nlohmann::json ops = nlohmann::json::array();
            std::unordered_map<std::string, bool> seen;
            for (const auto& w : m_store.listWorkers()) {
                if (w.operators.is_array()) {
                    for (const auto& op : w.operators) {
                        const std::string tid = op.value("typeId", "");
                        if (!tid.empty() && !seen.count(tid)) {
                            seen[tid] = true;
                            ops.push_back(op);
                        }
                    }
                }
            }
            send(makeJsonResp(http::status::ok, {{"operators", ops}}, cors));
            return;
        }

        if (req.method() == http::verb::get && path == "/v1/overview") {
            if (!requireScope("pipelines:read")) return;
            send(makeJsonResp(http::status::ok,
                              {{"stats", m_store.getStats()},
                               {"workers", m_store.listWorkers().size()}},
                              cors));
            return;
        }

        // Models
        if (req.method() == http::verb::get && path == "/v1/models") {
            if (!requireScope("models:read")) return;
            send(makeJsonResp(http::status::ok, {{"models", m_store.listModels()}}, cors));
            return;
        }
        if (req.method() == http::verb::post && path == "/v1/models") {
            if (!requireScope("models:write")) return;
            const std::string modelId = "mdl_" + vision_auth::randomHex(6);
            std::string name = "model.onnx";
            std::string version = "v1";
            std::string task = "detect";
            nlohmann::json labels = nlohmann::json::array();
            std::string rawBytes;

            const std::string ct = std::string(req[http::field::content_type]);
            if (ct.find("application/json") != std::string::npos) {
                auto body = parseJsonSafe(req.body());
                name = body.value("name", name);
                version = body.value("version", version);
                task = body.value("task", task);
                if (body.contains("labels") && body["labels"].is_array()) labels = body["labels"];
                const std::string b64 = body.value("contentBase64", "");
                if (!b64.empty()) {
                    auto decoded = vision_auth::base64Decode(b64);
                    if (!decoded) {
                        send(makeJsonResp(http::status::bad_request,
                                          {{"error", "invalid_base64"}}, cors));
                        return;
                    }
                    rawBytes = std::move(*decoded);
                } else if (body.contains("localPath") && body["localPath"].is_string()) {
                    rawBytes = readFileBytes(body["localPath"].get<std::string>());
                }
            } else {
                rawBytes = req.body();
                if (query.count("name")) name = query["name"];
                if (query.count("task")) task = query["task"];
            }

            if (rawBytes.empty()) {
                send(makeJsonResp(http::status::bad_request, {{"error", "empty_model_content"}},
                                  cors));
                return;
            }

            const std::string filePath =
                (std::filesystem::path(m_cfg.dataDir) / "models" / (modelId + ".onnx")).string();
            if (!writeFileBytes(filePath, rawBytes.data(), rawBytes.size())) {
                send(makeJsonResp(http::status::internal_server_error,
                                  {{"error", "failed_to_save_model"}}, cors));
                return;
            }
            const std::string sha = vision_auth::sha256Hex(rawBytes);
            nlohmann::json modelDoc = {
                {"id", modelId},
                {"name", name},
                {"version", version},
                {"task", task},
                {"framework", "onnx"},
                {"filePath", filePath},
                {"sha256", sha},
                {"sizeBytes", static_cast<int64_t>(rawBytes.size())},
                {"inputShapes", nlohmann::json::array()},
                {"outputShapes", nlohmann::json::array()},
                {"labels", labels},
                {"createdAt", nowMs()},
            };
            m_store.insertModel(modelDoc);
            m_store.appendAuditLog(principal.subject, principal.actorType, "model.upload", modelId,
                                   "ok", name);
            send(makeJsonResp(http::status::created, modelDoc, cors));
            return;
        }
        {
            static const std::regex mdlRe("^/v1/models/([^/]+)$");
            static const std::regex mdlBmRe("^/v1/models/([^/]+)/benchmark$");
            std::smatch m;
            if (req.method() == http::verb::get && std::regex_match(path, m, mdlRe)) {
                if (!requireScope("models:read")) return;
                auto mdl = m_store.findModel(m[1].str());
                if (!mdl) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                send(makeJsonResp(http::status::ok, *mdl, cors));
                return;
            }
            if (req.method() == http::verb::delete_ && std::regex_match(path, m, mdlRe)) {
                if (!requireScope("models:write")) return;
                auto mdl = m_store.findModel(m[1].str());
                if (mdl) {
                    std::error_code ec;
                    std::filesystem::remove(mdl->value("filePath", ""), ec);
                }
                const bool ok = m_store.deleteModel(m[1].str());
                send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                                  cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, mdlBmRe)) {
                if (!requireScope("models:write")) return;
                auto mdl = m_store.findModel(m[1].str());
                if (!mdl) {
                    send(makeJsonResp(http::status::not_found, {{"error", "model_not_found"}},
                                      cors));
                    return;
                }
                auto w = m_store.pickActiveWorker();
                if (!w) {
                    send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "no_worker_available"}}, cors));
                    return;
                }
                auto body = parseJsonSafe(req.body());
                auto stub = getWorkerStub(w->host + ":" + std::to_string(w->grpcPort));
                grpc::ClientContext ctx;
                vision::worker::BenchmarkModelRequest breq;
                breq.set_model_id(m[1].str());
                breq.set_model_path(mdl->value("filePath", ""));
                breq.set_backend(body.value("backend", "cpu"));
                breq.set_input_width(body.value("inputWidth", 64));
                breq.set_input_height(body.value("inputHeight", 64));
                breq.set_warmup_runs(body.value("warmupRuns", 3));
                breq.set_benchmark_runs(body.value("benchmarkRuns", 10));
                vision::worker::BenchmarkModelReply brep;
                auto status = stub->BenchmarkModel(&ctx, breq, &brep);
                if (!status.ok() || !brep.ok()) {
                    send(makeJsonResp(
                        http::status::bad_gateway,
                        {{"error", "benchmark_failed"},
                         {"detail", status.ok() ? brep.error() : status.error_message()}},
                        cors));
                    return;
                }
                nlohmann::json rec = {
                    {"id", "bm_" + vision_auth::randomHex(6)},
                    {"modelId", m[1].str()},
                    {"backend", brep.backend()},
                    {"workerId", w->id},
                    {"fps", brep.fps()},
                    {"p50Ms", brep.p50_ms()},
                    {"p95Ms", brep.p95_ms()},
                    {"p99Ms", brep.p99_ms()},
                    {"inputWidth", breq.input_width()},
                    {"inputHeight", breq.input_height()},
                    {"inputNames", parseJsonSafe(brep.input_names_json(), nlohmann::json::array())},
                    {"outputNames", parseJsonSafe(brep.output_names_json(), nlohmann::json::array())},
                    {"inputShapes", parseJsonSafe(brep.input_shapes_json(), nlohmann::json::array())},
                    {"outputShapes", parseJsonSafe(brep.output_shapes_json(), nlohmann::json::array())},
                    {"createdAt", nowMs()},
                };
                m_store.insertModelBenchmark(rec);
                send(makeJsonResp(http::status::ok, rec, cors));
                return;
            }
        }

        // Pipelines
        if (req.method() == http::verb::get && path == "/v1/pipelines") {
            if (!requireScope("pipelines:read")) return;
            send(makeJsonResp(http::status::ok, {{"pipelines", m_store.listPipelines()}}, cors));
            return;
        }
        if (req.method() == http::verb::post && path == "/v1/pipelines") {
            if (!requireScope("pipelines:write")) return;
            auto body = parseJsonSafe(req.body());
            const std::string id = body.value("id", "pipe_" + vision_auth::randomHex(6));
            auto dag = body.contains("dag") ? body["dag"] : body;
            vision_core::DagSpec parsed;
            std::string verr;
            if (!vision_core::DagSpec::parseAndValidate(dag, parsed, verr)) {
                send(makeJsonResp(http::status::bad_request,
                                  {{"error", "invalid_dag"}, {"detail", verr}}, cors));
                return;
            }
            nlohmann::json doc = {
                {"id", id},
                {"name", body.value("name", parsed.name.empty() ? id : parsed.name)},
                {"description", body.value("description", "")},
                {"dag", dag},
            };
            if (!m_store.insertPipeline(doc, body.value("note", "created"))) {
                send(makeJsonResp(http::status::conflict, {{"error", "pipeline_exists"}}, cors));
                return;
            }
            m_store.appendAuditLog(principal.subject, principal.actorType, "pipeline.create", id,
                                   "ok");
            send(makeJsonResp(http::status::created, *m_store.findPipeline(id), cors));
            return;
        }
        {
            static const std::regex pipeRe("^/v1/pipelines/([^/]+)$");
            static const std::regex pipeDbgRe("^/v1/pipelines/([^/]+)/debug-frame$");
            std::smatch m;
            if (req.method() == http::verb::get && std::regex_match(path, m, pipeRe)) {
                if (!requireScope("pipelines:read")) return;
                auto p = m_store.findPipeline(m[1].str());
                if (!p) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                send(makeJsonResp(http::status::ok, *p, cors));
                return;
            }
            if (req.method() == http::verb::put && std::regex_match(path, m, pipeRe)) {
                if (!requireScope("pipelines:write")) return;
                auto body = parseJsonSafe(req.body());
                auto existing = m_store.findPipeline(m[1].str());
                if (!existing) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                auto dag = body.contains("dag") ? body["dag"] : (*existing)["dag"];
                vision_core::DagSpec parsed;
                std::string verr;
                if (!vision_core::DagSpec::parseAndValidate(dag, parsed, verr)) {
                    send(makeJsonResp(http::status::bad_request,
                                      {{"error", "invalid_dag"}, {"detail", verr}}, cors));
                    return;
                }
                m_store.updatePipeline(
                    m[1].str(), body.value("name", existing->value("name", "")),
                    body.value("description", existing->value("description", "")), dag.dump(),
                    body.value("note", "updated"));
                m_store.appendAuditLog(principal.subject, principal.actorType, "pipeline.update",
                                       m[1].str(), "ok");
                send(makeJsonResp(http::status::ok, *m_store.findPipeline(m[1].str()), cors));
                return;
            }
            if (req.method() == http::verb::delete_ && std::regex_match(path, m, pipeRe)) {
                if (!requireScope("pipelines:write")) return;
                const bool ok = m_store.deletePipeline(m[1].str());
                send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                                  cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, pipeDbgRe)) {
                if (!requireScope("pipelines:read")) return;
                auto p = m_store.findPipeline(m[1].str());
                auto body = parseJsonSafe(req.body());
                if (!p && !body.contains("dag")) {
                    send(makeJsonResp(http::status::not_found, {{"error", "pipeline_not_found"}},
                                      cors));
                    return;
                }
                auto w = m_store.pickActiveWorker();
                if (!w) {
                    send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "no_worker_available"}}, cors));
                    return;
                }
                std::string imageBytes;
                if (body.contains("imageBase64") && body["imageBase64"].is_string()) {
                    auto dec = vision_auth::base64Decode(body["imageBase64"].get<std::string>());
                    if (dec) imageBytes = std::move(*dec);
                }
                const auto dagJson = body.contains("dag") ? body["dag"] : (*p)["dag"];
                auto stub = getWorkerStub(w->host + ":" + std::to_string(w->grpcPort));
                grpc::ClientContext ctx;
                vision::worker::DebugFrameRequest dreq;
                dreq.set_pipeline_json(dagJson.dump());
                if (!imageBytes.empty()) {
                    dreq.set_image_bytes(imageBytes.data(), imageBytes.size());
                }
                for (const auto& [mid, mp] : collectModelPaths()) {
                    (*dreq.mutable_model_paths())[mid] = mp;
                }
                vision::worker::DebugFrameReply drep;
                auto st = stub->DebugSingleFrame(&ctx, dreq, &drep);
                if (!st.ok() || !drep.ok()) {
                    send(makeJsonResp(
                        http::status::bad_gateway,
                        {{"error", "debug_frame_failed"},
                         {"detail", st.ok() ? drep.error() : st.error_message()}},
                        cors));
                    return;
                }
                nlohmann::json nodesArr = nlohmann::json::array();
                for (const auto& n : drep.nodes()) {
                    nodesArr.push_back({
                        {"nodeId", n.node_id()},
                        {"nodeType", n.node_type()},
                        {"durationUs", n.duration_us()},
                        {"previewJpegBase64", vision_auth::base64Encode(n.preview_jpeg())},
                        {"annotations",
                         parseJsonSafe(n.annotations_json(), nlohmann::json::object())},
                        {"error", n.error()},
                    });
                }
                send(makeJsonResp(
                    http::status::ok,
                    {{"ok", true},
                     {"totalDurationUs", drep.total_duration_us()},
                     {"imageWidth", drep.image_width()},
                     {"imageHeight", drep.image_height()},
                     {"nodes", std::move(nodesArr)},
                     {"finalAnnotations",
                      parseJsonSafe(drep.final_annotations_json(), nlohmann::json::object())}},
                    cors));
                return;
            }
        }

        // Deployments
        if (req.method() == http::verb::get && path == "/v1/deployments") {
            if (!requireScope("deployments:read")) return;
            send(makeJsonResp(http::status::ok, {{"deployments", m_store.listDeployments()}},
                              cors));
            return;
        }
        if (req.method() == http::verb::post && path == "/v1/deployments") {
            if (!requireScope("deployments:write")) return;
            auto body = parseJsonSafe(req.body());
            const std::string pipeId = body.value("pipelineId", "");
            auto pipe = m_store.findPipeline(pipeId);
            if (!pipe) {
                send(makeJsonResp(http::status::bad_request, {{"error", "pipeline_not_found"}},
                                  cors));
                return;
            }
            auto w = body.contains("workerId") && !body["workerId"].get<std::string>().empty()
                         ? m_store.findWorker(body["workerId"].get<std::string>())
                         : m_store.pickActiveWorker();
            if (!w) {
                send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, cors));
                return;
            }
            const std::string depId = body.value("id", "dep_" + vision_auth::randomHex(6));
            const std::string streamId = body.value("streamId", "");
            const std::string policyId = body.value("policyId", "");
            auto dag = body.contains("dag") ? body["dag"] : (*pipe)["dag"];
            if (!streamId.empty() && dag.contains("nodes") && dag["nodes"].is_array()) {
                for (auto& n : dag["nodes"]) {
                    if (n.value("type", "").rfind("source.", 0) == 0) {
                        n["type"] = "source.managed_stream";
                        n["config"] = {{"stream_id", streamId}};
                        break;
                    }
                }
            }
            nlohmann::json polDoc = nlohmann::json::object();
            if (!policyId.empty()) {
                if (auto p = m_store.findPolicy(policyId)) polDoc = *p;
            }
            const auto initEval = m_policyEngine.evaluate(
                depId, polDoc, true, nlohmann::json::object(), nowMs());

            nlohmann::json doc = {
                {"id", depId},
                {"name", body.value("name", pipe->value("name", depId))},
                {"pipelineId", pipeId},
                {"workerId", w->id},
                {"status", "stopped"},
                {"dag", dag},
                {"streamId", streamId},
                {"policyId", policyId},
                {"activationState", initEval.activationState},
                {"activationReason", initEval.reason},
            };
            m_store.insertDeployment(doc);
            if (body.value("autoStart", true)) {
                auto stub = getWorkerStub(w->host + ":" + std::to_string(w->grpcPort));
                grpc::ClientContext ctx;
                vision::worker::DeployRequest dreq;
                dreq.set_deployment_id(depId);
                dreq.set_pipeline_id(pipeId);
                dreq.set_pipeline_json(dag.dump());
                for (const auto& [mid, mp] : collectModelPaths()) {
                    (*dreq.mutable_model_paths())[mid] = mp;
                }
                if (!streamId.empty()) {
                    dreq.set_stream_id(streamId);
                    if (auto s = m_store.findStream(streamId, true)) {
                        fillStreamConfigProto(*s, dreq.mutable_stream_config());
                    }
                }
                auto* ia = dreq.mutable_initial_activation();
                ia->set_deployment_id(depId);
                ia->set_active(initEval.active);
                ia->set_target_fps(initEval.targetFps);
                ia->set_alert_enabled(initEval.alertEnabled);
                ia->set_activation_state(initEval.activationState);
                ia->set_reason(initEval.reason);
                ia->set_motion_config_json(initEval.motionConfig.dump());

                vision::common::StatusReply drep;
                auto st = stub->DeployPipeline(&ctx, dreq, &drep);
                if (st.ok() && drep.ok()) {
                    m_store.updateDeploymentStatus(depId, "running");
                } else {
                    m_store.updateDeploymentStatus(depId, "error");
                }
            }
            m_store.appendAuditLog(principal.subject, principal.actorType, "deployment.create",
                                   depId, "ok");
            send(makeJsonResp(http::status::created, *m_store.findDeployment(depId), cors));
            return;
        }
        {
            static const std::regex depRe("^/v1/deployments/([^/]+)$");
            static const std::regex depActRe("^/v1/deployments/([^/]+)/(start|stop)$");
            static const std::regex depPatchRe("^/v1/deployments/([^/]+)/nodes/([^/]+)$");
            std::smatch m;
            if (req.method() == http::verb::get && std::regex_match(path, m, depRe)) {
                if (!requireScope("deployments:read")) return;
                auto d = m_store.findDeployment(m[1].str());
                if (!d) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                send(makeJsonResp(http::status::ok, *d, cors));
                return;
            }
            if (req.method() == http::verb::delete_ && std::regex_match(path, m, depRe)) {
                if (!requireScope("deployments:write")) return;
                auto d = m_store.findDeployment(m[1].str());
                if (d) {
                    auto waddr = resolveWorkerAddress(d->value("workerId", ""));
                    if (!waddr.empty()) {
                        auto stub = getWorkerStub(waddr);
                        grpc::ClientContext ctx;
                        vision::worker::StopDeployRequest sreq;
                        sreq.set_deployment_id(m[1].str());
                        vision::common::StatusReply srep;
                        stub->StopPipeline(&ctx, sreq, &srep);
                    }
                }
                const bool ok = m_store.deleteDeployment(m[1].str());
                send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                                  cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, depActRe)) {
                if (!requireScope("deployments:write")) return;
                const std::string depId = m[1].str();
                const std::string act = m[2].str();
                auto d = m_store.findDeployment(depId);
                if (!d) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                auto waddr = resolveWorkerAddress(d->value("workerId", ""));
                if (waddr.empty()) {
                    send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "no_worker_available"}}, cors));
                    return;
                }
                auto stub = getWorkerStub(waddr);
                grpc::ClientContext ctx;
                vision::common::StatusReply rep;
                grpc::Status st;
                if (act == "start") {
                    vision::worker::DeployRequest dreq;
                    dreq.set_deployment_id(depId);
                    dreq.set_pipeline_id(d->value("pipelineId", ""));
                    dreq.set_pipeline_json((*d)["dag"].dump());
                    for (const auto& [mid, mp] : collectModelPaths()) {
                        (*dreq.mutable_model_paths())[mid] = mp;
                    }
                    st = stub->DeployPipeline(&ctx, dreq, &rep);
                    if (st.ok() && rep.ok()) m_store.updateDeploymentStatus(depId, "running");
                } else {
                    vision::worker::StopDeployRequest sreq;
                    sreq.set_deployment_id(depId);
                    st = stub->StopPipeline(&ctx, sreq, &rep);
                    if (st.ok()) m_store.updateDeploymentStatus(depId, "stopped");
                }
                m_store.appendAuditLog(principal.subject, principal.actorType,
                                       "deployment." + act, depId,
                                       (st.ok() && rep.ok()) ? "ok" : "error");
                if (!st.ok() || !rep.ok()) {
                    send(makeJsonResp(
                        http::status::bad_gateway,
                        {{"error", act + "_failed"},
                         {"detail", st.ok() ? rep.message() : st.error_message()}},
                        cors));
                    return;
                }
                send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), cors));
                return;
            }
            if (req.method() == http::verb::patch && std::regex_match(path, m, depPatchRe)) {
                if (!requireScope("deployments:write")) return;
                const std::string depId = m[1].str();
                const std::string nodeId = m[2].str();
                auto d = m_store.findDeployment(depId);
                if (!d) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                auto patch = parseJsonSafe(req.body());
                // Persist patched node config into deployment DAG
                auto dag = (*d)["dag"];
                if (dag.contains("nodes") && dag["nodes"].is_array()) {
                    for (auto& n : dag["nodes"]) {
                        if (n.value("id", "") == nodeId) {
                            if (!n.contains("config") || !n["config"].is_object()) {
                                n["config"] = nlohmann::json::object();
                            }
                            for (auto it = patch.begin(); it != patch.end(); ++it) {
                                n["config"][it.key()] = it.value();
                            }
                        }
                    }
                    m_store.updateDeploymentDag(depId, dag.dump());
                }
                // Forward live hot-update to worker if running
                bool liveUpdated = false;
                std::string detail;
                if (d->value("status", "") == "running") {
                    auto waddr = resolveWorkerAddress(d->value("workerId", ""));
                    if (!waddr.empty()) {
                        auto stub = getWorkerStub(waddr);
                        grpc::ClientContext ctx;
                        vision::worker::UpdateNodeConfigRequest ureq;
                        ureq.set_deployment_id(depId);
                        ureq.set_node_id(nodeId);
                        ureq.set_patch_json(patch.dump());
                        vision::common::StatusReply urep;
                        auto st = stub->UpdateNodeConfig(&ctx, ureq, &urep);
                        liveUpdated = st.ok() && urep.ok();
                        detail = st.ok() ? urep.message() : st.error_message();
                    }
                }
                m_store.appendAuditLog(principal.subject, principal.actorType,
                                       "deployment.node_patch", depId + "/" + nodeId, "ok");
                send(makeJsonResp(http::status::ok,
                                  {{"ok", true},
                                   {"liveUpdated", liveUpdated},
                                   {"detail", detail},
                                   {"deployment", *m_store.findDeployment(depId)}},
                                  cors));
                return;
            }
        }

        // Events
        if (req.method() == http::verb::get && path == "/v1/events") {
            if (!requireScope("events:read")) return;
            const std::string depId = query.count("deploymentId") ? query["deploymentId"] : "";
            const std::string kind = query.count("kind") ? query["kind"] : "";
            const int limit = query.count("limit") ? std::stoi(query["limit"]) : 100;
            send(makeJsonResp(http::status::ok,
                              {{"events", m_store.listEvents(depId, kind, limit)}}, cors));
            return;
        }
        {
            static const std::regex evSnapRe("^/v1/events/([^/]+)/snapshot$");
            static const std::regex evFbRe("^/v1/events/([^/]+)/feedback$");
            std::smatch m;
            if (req.method() == http::verb::get && std::regex_match(path, m, evSnapRe)) {
                if (!requireScope("events:read")) return;
                auto ev = m_store.findEvent(m[1].str());
                if (!ev || ev->value("snapshotPath", "").empty()) {
                    send(makeJsonResp(http::status::not_found, {{"error", "snapshot_not_found"}},
                                      cors));
                    return;
                }
                auto bytes = readFileBytes(ev->value("snapshotPath", ""));
                if (bytes.empty()) {
                    send(makeJsonResp(http::status::not_found, {{"error", "snapshot_missing"}},
                                      cors));
                    return;
                }
                send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, evFbRe)) {
                if (!requireScope("events:write")) return;
                auto ev = m_store.findEvent(m[1].str());
                if (!ev) {
                    send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}},
                                      cors));
                    return;
                }
                auto body = parseJsonSafe(req.body());
                const std::string fb = body.value("feedback", "confirm");
                const bool addHard = (fb == "add_hard_example" || body.value("addHardExample", false));
                m_store.updateEventFeedback(m[1].str(), fb, addHard);
                if (addHard && !ev->value("snapshotPath", "").empty()) {
                    const std::string hxId = "hx_" + vision_auth::randomHex(6);
                    const std::string dstPath =
                        (std::filesystem::path(m_cfg.dataDir) / "hard_examples" / (hxId + ".jpg"))
                            .string();
                    std::error_code ec;
                    std::filesystem::copy_file(ev->value("snapshotPath", ""), dstPath,
                                               std::filesystem::copy_options::overwrite_existing,
                                               ec);
                    m_store.insertHardExample({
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
                    });
                }
                send(makeJsonResp(http::status::ok, *m_store.findEvent(m[1].str()), cors));
                return;
            }
        }

        // Hard examples & dataset export
        if (req.method() == http::verb::get && path == "/v1/hard-examples") {
            if (!requireScope("events:read")) return;
            const std::string st = query.count("status") ? query["status"] : "";
            const int limit = query.count("limit") ? std::stoi(query["limit"]) : 200;
            send(makeJsonResp(http::status::ok,
                              {{"items", m_store.listHardExamples(st, limit)}}, cors));
            return;
        }
        {
            static const std::regex hxImgRe("^/v1/hard-examples/([^/]+)/image$");
            std::smatch m;
            if (req.method() == http::verb::get && std::regex_match(path, m, hxImgRe)) {
                if (!requireScope("events:read")) return;
                auto hx = m_store.findHardExample(m[1].str());
                if (!hx) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                auto bytes = readFileBytes(hx->value("imagePath", ""));
                if (bytes.empty()) {
                    send(makeJsonResp(http::status::not_found, {{"error", "image_missing"}}, cors));
                    return;
                }
                send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", cors));
                return;
            }
        }
        if (req.method() == http::verb::post && path == "/v1/hard-examples/export") {
            if (!requireScope("datasets:export")) return;
            const std::string fmt = query.count("format") ? query["format"] : "yolo";
            auto items = m_store.listHardExamples("", 500);
            vision_core::ZipWriter zip;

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
                    auto anns = vision_core::FramePacket::toCocoAnnotations(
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
                    const std::string txt = vision_core::FramePacket::toYoloTxt(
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
            m_store.appendAuditLog(principal.subject, principal.actorType, "dataset.export", fmt,
                                   "ok", std::to_string(items.size()) + " items");
            std::string body(reinterpret_cast<const char*>(zipBytes.data()), zipBytes.size());
            send(makeBinaryResp(http::status::ok, "application/zip", std::move(body),
                                "attachment; filename=\"visionflow_" + fmt + ".zip\"", cors));
            return;
        }

        // Streams Management
        if (req.method() == http::verb::get && path == "/v1/streams") {
            if (!requireScope("streams:read")) return;
            send(makeJsonResp(http::status::ok, {{"streams", m_store.listStreams(false)}}, cors));
            return;
        }
        if (req.method() == http::verb::post && path == "/v1/streams/ingest-hook") {
            if (!requireScope("streams:write")) return;
            auto body = parseJsonSafe(req.body());
            const std::string action = body.value("action", "publish");
            const std::string sid = body.value("streamId", body.value("stream_id", ""));
            if (sid.empty()) {
                send(makeJsonResp(http::status::bad_request, {{"error", "missing_stream_id"}}, cors));
                return;
            }
            if (action == "publish" || action == "online") {
                if (!m_store.findStream(sid, false)) {
                    m_store.insertStream({
                        {"id", sid},
                        {"name", body.value("name", sid)},
                        {"protocol", body.value("protocol", "rtsp")},
                        {"uri", body.value("uri", "")},
                        {"ingestMode", "push"},
                        {"lifecycleMode", body.value("lifecycleMode", "always_on")},
                        {"tags", body.value("tags", nlohmann::json::array({"push"}))},
                    });
                }
                m_store.updateStreamStatus(sid, "online", body.value("fps", 0.0),
                                           body.value<int64_t>("bitrateKbps", 0),
                                           body.value("width", 0), body.value("height", 0),
                                           body.value("codec", ""), "", nowMs());
            } else {
                m_store.updateStreamStatus(sid, "offline", 0, 0, 0, 0, "", "push_disconnected", 0);
            }
            send(makeJsonResp(http::status::ok, {{"ok", true}, {"streamId", sid}}, cors));
            return;
        }
        if (req.method() == http::verb::post && path == "/v1/streams") {
            if (!requireScope("streams:write")) return;
            auto body = parseJsonSafe(req.body());
            const std::string sid = body.value("id", "str_" + vision_auth::randomHex(6));
            body["id"] = sid;
            if (!m_store.insertStream(body)) {
                send(makeJsonResp(http::status::conflict, {{"error", "stream_exists"}}, cors));
                return;
            }
            m_store.appendAuditLog(principal.subject, principal.actorType, "stream.create", sid,
                                   "ok", body.value("protocol", "rtsp"));
            send(makeJsonResp(http::status::created, *m_store.findStream(sid, false), cors));
            return;
        }
        {
            static const std::regex strRe("^/v1/streams/([^/]+)$");
            static const std::regex strProbeRe("^/v1/streams/([^/]+)/probe$");
            static const std::regex strActRe("^/v1/streams/([^/]+)/(start|stop)$");
            static const std::regex strSnapRe("^/v1/streams/([^/]+)/snapshot$");
            std::smatch m;
            if (req.method() == http::verb::get && std::regex_match(path, m, strRe)) {
                if (!requireScope("streams:read")) return;
                auto s = m_store.findStream(m[1].str(), false);
                if (!s) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                send(makeJsonResp(http::status::ok, *s, cors));
                return;
            }
            if (req.method() == http::verb::put && std::regex_match(path, m, strRe)) {
                if (!requireScope("streams:write")) return;
                auto body = parseJsonSafe(req.body());
                if (!m_store.updateStream(m[1].str(), body)) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                m_store.appendAuditLog(principal.subject, principal.actorType, "stream.update",
                                       m[1].str(), "ok");
                send(makeJsonResp(http::status::ok, *m_store.findStream(m[1].str(), false), cors));
                return;
            }
            if (req.method() == http::verb::delete_ && std::regex_match(path, m, strRe)) {
                if (!requireScope("streams:write")) return;
                const std::string sid = m[1].str();
                auto s = m_store.findStream(sid, false);
                if (s) {
                    auto waddr = resolveWorkerAddress(s->value("workerId", ""));
                    if (!waddr.empty()) {
                        auto stub = getWorkerStub(waddr);
                        grpc::ClientContext ctx;
                        vision::worker::StreamIdRequest sr;
                        sr.set_stream_id(sid);
                        vision::common::StatusReply rep;
                        stub->StopStream(&ctx, sr, &rep);
                    }
                }
                const bool ok = m_store.deleteStream(sid);
                m_store.appendAuditLog(principal.subject, principal.actorType, "stream.delete", sid,
                                       ok ? "ok" : "not_found");
                send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                                  cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, strProbeRe)) {
                if (!requireScope("streams:write")) return;
                const std::string sid = m[1].str();
                auto s = m_store.findStream(sid, true);
                if (!s) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                auto waddr = resolveWorkerAddress(s->value("workerId", ""));
                if (waddr.empty()) {
                    send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "no_worker_available"}}, cors));
                    return;
                }
                auto stub = getWorkerStub(waddr);
                grpc::ClientContext ctx;
                ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
                vision::worker::ProbeStreamRequest preq;
                preq.set_stream_id(sid);
                preq.set_protocol(s->value("protocol", "test_pattern"));
                preq.set_uri(s->value("uri", ""));
                preq.set_auth_json(s->value("auth", nlohmann::json::object()).dump());
                preq.set_extra_json(s->value("extra", nlohmann::json::object()).dump());
                preq.set_timeout_ms(8000);
                vision::worker::ProbeStreamReply prep;
                auto st = stub->ProbeStream(&ctx, preq, &prep);
                if (!st.ok() || !prep.ok()) {
                    const std::string emsg = st.ok() ? prep.error() : st.error_message();
                    m_store.updateStreamStatus(sid, "error", 0, 0, 0, 0, "", emsg, 0);
                    send(makeJsonResp(http::status::bad_gateway,
                                      {{"ok", false}, {"error", "probe_failed"}, {"detail", emsg}},
                                      cors));
                    return;
                }
                const auto& info = prep.info();
                if (!info.first_frame_jpeg().empty()) {
                    const auto snapPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" /
                                           ("stream_" + sid + ".jpg"))
                                              .string();
                    writeFileBytes(snapPath, info.first_frame_jpeg().data(),
                                   info.first_frame_jpeg().size());
                }
                nlohmann::json pinfo = {
                    {"codec", info.codec()},
                    {"width", info.width()},
                    {"height", info.height()},
                    {"fps", info.fps()},
                    {"bitrateKbps", info.bitrate_kbps()},
                    {"probedAtMs", nowMs()},
                };
                m_store.updateStreamProbeInfo(sid, pinfo);
                send(makeJsonResp(
                    http::status::ok,
                    {{"ok", true},
                     {"info", pinfo},
                     {"firstFrameJpegBase64", vision_auth::base64Encode(info.first_frame_jpeg())},
                     {"stream", *m_store.findStream(sid, false)}},
                    cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, strActRe)) {
                if (!requireScope("streams:write")) return;
                const std::string sid = m[1].str();
                const std::string act = m[2].str();
                auto s = m_store.findStream(sid, true);
                if (!s) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                auto waddr = resolveWorkerAddress(s->value("workerId", ""));
                if (waddr.empty()) {
                    send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "no_worker_available"}}, cors));
                    return;
                }
                auto stub = getWorkerStub(waddr);
                grpc::ClientContext ctx;
                vision::common::StatusReply rep;
                grpc::Status st;
                if (act == "start") {
                    vision::worker::StreamConfigRequest sreq;
                    fillStreamConfigProto(*s, &sreq);
                    st = stub->StartStream(&ctx, sreq, &rep);
                    if (st.ok() && rep.ok()) {
                        m_store.updateStreamStatus(sid, "connecting", 0, 0, 0, 0, "", "", 0);
                    }
                } else {
                    vision::worker::StreamIdRequest sr;
                    sr.set_stream_id(sid);
                    st = stub->StopStream(&ctx, sr, &rep);
                    if (st.ok()) {
                        m_store.updateStreamStatus(sid, "stopped", 0, 0, 0, 0, "", "", 0);
                    }
                }
                if (!st.ok() || !rep.ok()) {
                    send(makeJsonResp(http::status::bad_gateway,
                                      {{"error", act + "_failed"},
                                       {"detail", st.ok() ? rep.message() : st.error_message()}},
                                      cors));
                    return;
                }
                send(makeJsonResp(http::status::ok, *m_store.findStream(sid, false), cors));
                return;
            }
            if (req.method() == http::verb::get && std::regex_match(path, m, strSnapRe)) {
                if (!requireScope("streams:read")) return;
                const auto snapPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" /
                                       ("stream_" + m[1].str() + ".jpg"))
                                          .string();
                auto bytes = readFileBytes(snapPath);
                if (bytes.empty()) {
                    send(makeJsonResp(http::status::not_found, {{"error", "snapshot_not_found"}},
                                      cors));
                    return;
                }
                send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", cors));
                return;
            }
        }

        // Activation Policies
        if (req.method() == http::verb::get && path == "/v1/policies") {
            if (!requireScope("policies:read")) return;
            send(makeJsonResp(http::status::ok, {{"policies", m_store.listPolicies()}}, cors));
            return;
        }
        if (req.method() == http::verb::post && path == "/v1/policies") {
            if (!requireScope("policies:write")) return;
            auto body = parseJsonSafe(req.body());
            const std::string pid = body.value("id", "pol_" + vision_auth::randomHex(6));
            body["id"] = pid;
            if (!m_store.insertPolicy(body)) {
                send(makeJsonResp(http::status::conflict, {{"error", "policy_exists"}}, cors));
                return;
            }
            m_store.appendAuditLog(principal.subject, principal.actorType, "policy.create", pid,
                                   "ok");
            send(makeJsonResp(http::status::created, *m_store.findPolicy(pid), cors));
            return;
        }
        {
            static const std::regex polRe("^/v1/policies/([^/]+)$");
            static const std::regex polSimRe("^/v1/policies/([^/]+)/simulate$");
            std::smatch m;
            if (req.method() == http::verb::get && std::regex_match(path, m, polRe)) {
                if (!requireScope("policies:read")) return;
                auto p = m_store.findPolicy(m[1].str());
                if (!p) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                send(makeJsonResp(http::status::ok, *p, cors));
                return;
            }
            if (req.method() == http::verb::put && std::regex_match(path, m, polRe)) {
                if (!requireScope("policies:write")) return;
                auto body = parseJsonSafe(req.body());
                if (!m_store.updatePolicy(m[1].str(), body)) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                // Re-evaluate all running deployments bound to this policy
                for (const auto& d : m_store.listDeployments()) {
                    if (d.value("status", "") == "running" && d.value("policyId", "") == m[1].str()) {
                        reconcileDeployment(d, true);
                    }
                }
                m_store.appendAuditLog(principal.subject, principal.actorType, "policy.update",
                                       m[1].str(), "ok");
                send(makeJsonResp(http::status::ok, *m_store.findPolicy(m[1].str()), cors));
                return;
            }
            if (req.method() == http::verb::delete_ && std::regex_match(path, m, polRe)) {
                if (!requireScope("policies:write")) return;
                const bool ok = m_store.deletePolicy(m[1].str());
                send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                                  cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, polSimRe)) {
                if (!requireScope("policies:read")) return;
                auto body = parseJsonSafe(req.body());
                nlohmann::json pol;
                if (body.contains("policy") && body["policy"].is_object()) {
                    pol = body["policy"];
                } else {
                    auto found = m_store.findPolicy(m[1].str());
                    if (!found) {
                        send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                        return;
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
                send(makeJsonResp(http::status::ok,
                                  {{"activationState", res.activationState},
                                   {"active", res.active},
                                   {"targetFps", res.targetFps},
                                   {"alertEnabled", res.alertEnabled},
                                   {"reason", res.reason},
                                   {"matchedRules", res.matchedRules}},
                                  cors));
                return;
            }
        }

        // Deployment policy binding & manual override
        {
            static const std::regex depPolRe("^/v1/deployments/([^/]+)/policy$");
            static const std::regex depOvRe("^/v1/deployments/([^/]+)/override$");
            std::smatch m;
            if (req.method() == http::verb::patch && std::regex_match(path, m, depPolRe)) {
                if (!requireScope("policies:write")) return;
                const std::string depId = m[1].str();
                auto body = parseJsonSafe(req.body());
                if (!m_store.updateDeploymentPolicy(depId, body.value("policyId", ""),
                                                    body.value("streamId", ""))) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
                send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), cors));
                return;
            }
            if (req.method() == http::verb::post && std::regex_match(path, m, depOvRe)) {
                if (!requireScope("policies:write")) return;
                const std::string depId = m[1].str();
                auto body = parseJsonSafe(req.body());
                const std::string mode = body.value("mode", "clear"); // force_on | suppress | clear
                const int durSec = body.value("durationSec", 1800);
                nlohmann::json ov = nlohmann::json::object();
                if (mode != "clear") {
                    ov = {
                        {"mode", mode},
                        {"expires_at_ms", durSec > 0 ? nowMs() + static_cast<int64_t>(durSec) * 1000 : 0},
                        {"actor", principal.subject},
                    };
                }
                if (!m_store.updateDeploymentOverride(depId, ov)) {
                    send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, cors));
                    return;
                }
                if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
                m_store.appendAuditLog(principal.subject, principal.actorType,
                                       "deployment.override", depId, "ok", mode);
                send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), cors));
                return;
            }
        }

        // External Trigger API & History
        if (req.method() == http::verb::post && path == "/v1/triggers/fire") {
            if (!requireScope("triggers:fire")) return;
            auto body = parseJsonSafe(req.body());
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
            const std::string trgId = "trg_" + vision_auth::randomHex(6);
            m_store.insertTriggerLog({
                {"id", trgId},
                {"eventType", ev.eventType},
                {"source", ev.source},
                {"streamId", ev.streamId},
                {"deploymentId", ev.deploymentId},
                {"payload", ev.payload},
                {"matchedDeployments", matched},
                {"timestampMs", ev.timestampMs},
            });
            send(makeJsonResp(http::status::ok,
                              {{"ok", true},
                               {"id", trgId},
                               {"eventType", ev.eventType},
                               {"matchedDeployments", matched}},
                              cors));
            return;
        }
        if (req.method() == http::verb::get && path == "/v1/triggers/history") {
            if (!requireScope("policies:read")) return;
            const int limit = query.count("limit") ? std::stoi(query["limit"]) : 100;
            send(makeJsonResp(http::status::ok, {{"triggers", m_store.listTriggerLogs(limit)}},
                              cors));
            return;
        }

        send(makeJsonResp(http::status::not_found, {{"error", "route_not_found"}, {"path", path}},
                          cors));
    } catch (const std::exception& e) {
        spdlog::error("HTTP request error: {}", e.what());
        try {
            auto r = makeJsonResp(http::status::internal_server_error,
                                  {{"error", "internal_error"}, {"detail", e.what()}});
            boost::system::error_code ec;
            http::write(socket, r, ec);
        } catch (...) {
        }
    }
}

} // namespace vision_cp
