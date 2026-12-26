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

bool AuthPrincipal::hasScope(const std::string& scope) const {
    if (!authenticated) return false;
    if (role == "admin") return true;
    for (const auto& s : scopes) {
        if (s == "*" || s == scope) return true;
    }
    return false;
}

ControlPlaneServer::ControlPlaneServer(ControlPlaneConfig cfg)
    : m_cfg(finalizeConfig(std::move(cfg))), m_store(m_cfg.dbPath) {}

ControlPlaneServer::~ControlPlaneServer() {
    stop();
}

bool ControlPlaneServer::start(std::string& errorOut) {
    m_cfg.finalizeDefaults();
    if (!m_cfg.validate(errorOut)) {
        return false;
    }
    std::error_code dirEc;
    for (const auto& dir : {m_cfg.dataDir,
                            (std::filesystem::path(m_cfg.dataDir) / "models").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "snapshots").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "hard_examples").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "datasets").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "training_jobs").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "packs").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "venvs").string(),
                            m_cfg.mediaStorageDir}) {
        std::filesystem::create_directories(dir, dirEc);
        if (dirEc) {
            errorOut = "Failed to create data directory " + dir + ": " + dirEc.message();
            return false;
        }
    }

    if (!m_store.init(m_cfg.adminUser, m_cfg.adminPassword, errorOut, m_cfg.credentialKeyPath)) {
        return false;
    }
    syncEnvPacks();
    loadFramedagRuntimeConfig();
    m_jwtKey = framedag_auth::Ed25519KeyPair::loadOrGenerate(m_cfg.jwtKeyPath);
    if (m_mediaUrlSecret.empty()) m_mediaUrlSecret = framedag_auth::randomHex(24);

    if (!m_cfg.oidcIssuer.empty() || !m_cfg.oidcJwksUri.empty() || !m_cfg.staticJwksJson.empty()) {
        framedag_auth::JwksClient::Options opts;
        opts.oidcIssuer = m_cfg.oidcIssuer;
        opts.jwksUri = m_cfg.oidcJwksUri;
        opts.staticJwksJson = m_cfg.staticJwksJson;
        opts.tlsVerify = m_cfg.oidcTlsVerify;
        m_oidcJwks = std::make_unique<framedag_auth::JwksClient>(opts);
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
        errorOut = "Failed to bind gRPC FrameDAGControlService on " + grpcAddr;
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

    // Start native C++20 GB/T 28181 SIP server
    if (m_cfg.gb28181Enabled) {
        Gb28181Config gbCfg;
        gbCfg.bindHost = m_cfg.gb28181Host;
        gbCfg.port = m_cfg.gb28181Port;
        gbCfg.sipId = m_cfg.gb28181SipId;
        gbCfg.realm = m_cfg.gb28181Realm;
        gbCfg.password = m_cfg.gb28181Password;
        gbCfg.keepaliveTimeoutSec = static_cast<int>(m_cfg.gb28181KeepaliveTimeout.count());
        m_gbServer = std::make_unique<Gb28181SipServer>(gbCfg);
        m_gbServer->setRegisterCallback([this](const Gb28181DeviceSession& sess) {
            auto existing = m_store.findDeviceByFingerprint("", "", sess.gbDeviceId, false);
            if (existing) {
                if (!m_store.updateDeviceStatus(existing->value("id", ""), "online",
                                                sess.lastRegisterMs)) {
                    spdlog::warn("Failed to persist GB28181 online status for {}", sess.gbDeviceId);
                }
                if (existing->value("host", "") != sess.remoteIp) {
                    if (!m_store.updateDevice(existing->value("id", ""),
                                              {{"host", sess.remoteIp},
                                               {"port", sess.remotePort}})) {
                        spdlog::warn("Failed to update GB28181 device endpoint for {}",
                                     sess.gbDeviceId);
                    }
                }
            } else if (m_cfg.gb28181AutoAdopt) {
                const std::string devId = "dev_gb_" + framedag_auth::randomHex(4);
                if (!m_store.insertDevice({
                        {"id", devId},
                        {"name", "GB Device " + sess.gbDeviceId},
                        {"protocol", "gb28181"},
                        {"vendor", "GB28181"},
                        {"model", "GB/T 28181"},
                        {"gbDeviceId", sess.gbDeviceId},
                        {"host", sess.remoteIp},
                        {"port", sess.remotePort},
                        {"rtspPort", 0},
                        {"status", "online"},
                        {"activated", true},
                        {"capabilities", {{"gb28181", true}, {"ptz", true}}},
                        {"lastSeenMs", sess.lastRegisterMs},
                    })) {
                    spdlog::warn("Failed to adopt GB28181 device {}", sess.gbDeviceId);
                }
            }
            if (m_gbServer) {
                std::string qerr;
                if (!m_gbServer->queryCatalog(sess.gbDeviceId, qerr)) {
                    spdlog::warn("Failed to query GB28181 catalog for {}: {}", sess.gbDeviceId,
                                 qerr);
                }
            }
        });
        m_gbServer->setCatalogCallback(
            [this](const std::string& gbId, const std::vector<Gb28181Channel>& chs) {
                auto dev = m_store.findDeviceByFingerprint("", "", gbId, false);
                if (!dev) return;
                nlohmann::json arr = nlohmann::json::array();
                int idx = 1;
                for (const auto& c : chs) {
                    arr.push_back({
                        {"channelNo", idx++},
                        {"externalId", c.deviceId},
                        {"name", c.name},
                        {"status", c.status},
                        {"ptzSupported", c.ptzSupported},
                        {"profiles", nlohmann::json::array({{
                            {"profile", "main"},
                            {"token", c.deviceId},
                            {"codec", "h264"},
                            {"width", 1920},
                            {"height", 1080},
                            {"fps", 25},
                            {"uri", "gb28181://" + gbId + "/" + c.deviceId},
                        }})},
                    });
                }
                if (!m_store.replaceDeviceChannels(dev->value("id", ""), arr)) {
                    spdlog::warn("Failed to replace GB28181 channels for {}", gbId);
                }
            });
        m_gbServer->setOfflineCallback([this](const std::string& gbId) {
            auto dev = m_store.findDeviceByFingerprint("", "", gbId, false);
            if (dev) handleDeviceOfflineCascade(dev->value("id", ""), "gb28181_offline");
        });

        std::string gbErr;
        if (!m_gbServer->start(gbErr)) {
            if (!m_cfg.gb28181ExplicitPort && m_cfg.gb28181Port != 0) {
                gbCfg.port = 0;
                m_gbServer = std::make_unique<Gb28181SipServer>(gbCfg);
                if (!m_gbServer->start(gbErr)) {
                    spdlog::warn("GB28181 SIP server disabled: {}", gbErr);
                    m_gbServer.reset();
                }
            } else {
                spdlog::warn("GB28181 SIP server failed to bind: {}", gbErr);
                m_gbServer.reset();
            }
        }
    }

    m_running.store(true);
    m_notifyThread = std::jthread([this](std::stop_token st) { notifyLoop(st); });
    m_clipThread = std::jthread([this](std::stop_token st) { clipLoop(st); });
    m_mediaCleanupThread = std::jthread([this](std::stop_token st) { mediaCleanupLoop(st); });
    m_acceptThread = std::jthread([this](std::stop_token st) { acceptLoop(st); });
    m_policyThread = std::jthread([this](std::stop_token st) { policyLoop(st); });
    m_framedagReconcileThread =
        std::jthread([this](std::stop_token st) { framedagReconcileLoop(st); });
    m_trainThread = std::jthread([this](std::stop_token st) { trainingMonitorLoop(st); });
    m_evalThread = std::jthread([this](std::stop_token st) { evaluationLoop(st); });

    spdlog::info("FrameDAGControlPlane HTTP/WS listening on http://{}:{}", m_cfg.httpHost,
                 m_boundHttpPort);
    spdlog::info("FrameDAGControlPlane gRPC listening on {}:{}", m_cfg.grpcHost, m_boundGrpcPort);
    return true;
}

void ControlPlaneServer::stop() {
    // P0 shutdown ordering: stop accepting new connections, wake/cancel and
    // join policy/notify and all connection worker threads BEFORE stopping and
    // destroying the GB28181 server (callbacks may access it during teardown).
    m_running.exchange(false);

    {
        std::lock_guard<std::mutex> lock(m_notifyMutex);
        m_notifyCv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        m_stopCv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(m_eventSubsMutex);
        for (auto& sub : m_eventSubscribers) {
            {
                std::lock_guard<std::mutex> sl(sub->mutex);
                sub->closed = true;
            }
            sub->cv.notify_all();
        }
    }

    if (m_acceptThread.joinable()) m_acceptThread.request_stop();
    if (m_policyThread.joinable()) m_policyThread.request_stop();
    if (m_framedagReconcileThread.joinable()) m_framedagReconcileThread.request_stop();
    m_framedagReconcileCv.notify_all();
    if (m_notifyThread.joinable()) m_notifyThread.request_stop();
    if (m_clipThread.joinable()) m_clipThread.request_stop();
    if (m_mediaCleanupThread.joinable()) m_mediaCleanupThread.request_stop();
    if (m_trainThread.joinable()) m_trainThread.request_stop();
    m_trainCv.notify_all();
    if (m_evalThread.joinable()) m_evalThread.request_stop();
    m_evalCv.notify_all();

    // Unblock the synchronous accept() call by connecting to ourselves.
    if (m_acceptor && m_boundHttpPort > 0) {
        try {
            net::io_context wakeIoc;
            tcp::socket wakeSock(wakeIoc);
            boost::system::error_code ec;
            const std::string wakeIp =
                (m_cfg.httpHost == "0.0.0.0" || m_cfg.httpHost.empty()) ? "127.0.0.1"
                                                                         : m_cfg.httpHost;
            wakeSock.connect(tcp::endpoint(net::ip::make_address(wakeIp), m_boundHttpPort), ec);
            wakeSock.close(ec);
        } catch (...) {
        }
    }
    if (m_acceptThread.joinable()) {
        m_acceptThread.join();
    }
    if (m_acceptor) {
        boost::system::error_code ec;
        m_acceptor->close(ec);
    }

    // Join policy/notify threads before touching shared resources.
    if (m_policyThread.joinable()) {
        m_policyThread.join();
    }
    if (m_framedagReconcileThread.joinable()) {
        m_framedagReconcileThread.join();
    }
    if (m_notifyThread.joinable()) {
        m_notifyThread.join();
    }
    if (m_clipThread.joinable()) {
        m_clipThread.join();
    }
    if (m_mediaCleanupThread.joinable()) {
        m_mediaCleanupThread.join();
    }
    if (m_trainThread.joinable()) {
        m_trainThread.join();
    }
    if (m_evalThread.joinable()) {
        m_evalThread.join();
    }

    // Cancel any gRPC server-streaming calls held by WebSocket workers.
    {
        std::lock_guard<std::mutex> lock(m_streamRpcMutex);
        for (auto* ctx : m_streamRpcContexts) {
            if (ctx) ctx->TryCancel();
        }
        m_streamRpcContexts.clear();
    }

    // Join all connection workers before destroying the GB28181 server.
    {
        std::vector<ConnectionWorker> workers;
        {
            std::scoped_lock lock(m_connMutex);
            workers.swap(m_connWorkers);
        }
        for (auto& worker : workers) {
            if (worker.thread.joinable()) {
                worker.thread.join();
            }
        }
    }

    // Safe now: all workers/callbacks have been joined.
    if (m_gbServer) {
        m_gbServer->stop();
        m_gbServer.reset();
    }
    if (m_grpcServer) {
        m_grpcServer->Shutdown();
        m_grpcServer.reset();
    }
    m_grpcImpl.reset();
    m_acceptor.reset();
    m_ioc.reset();
}


void ControlPlaneServer::policyLoop(std::stop_token stopToken) {
    while (m_running.load(std::memory_order_acquire) && !stopToken.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(m_stopMutex);
            m_stopCv.wait_for(lock, std::chrono::seconds(1), [&] {
                return !m_running.load(std::memory_order_acquire) || stopToken.stop_requested();
            });
        }
        if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) break;
        try {
            auto deps = m_store.listDeployments();
            for (const auto& d : deps) {
                if (d.value("status", "") == "running") {
                    reconcileDeployment(d, false);
                }
            }
        } catch (const std::exception& e) {
            spdlog::warn("Policy loop iteration failed: {}", e.what());
        }
    }
}

void ControlPlaneServer::acceptLoop(std::stop_token stopToken) {
    constexpr size_t kMaxConnections = 512;
    while (m_running.load(std::memory_order_acquire) && !stopToken.stop_requested()) {
        tcp::socket socket(*m_ioc);
        boost::system::error_code ec;
        m_acceptor->accept(socket, ec);
        if (ec) {
            if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) break;
            continue;
        }
        if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) {
            socket.close(ec);
            break;
        }
        // Bound blocking request reads so stop() cannot wait indefinitely on idle clients.
        timeval readTimeout{15, 0};
        ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &readTimeout,
                     sizeof(readTimeout));

        auto done = std::make_shared<std::atomic<bool>>(false);
        std::vector<std::jthread> finished;
        {
            std::scoped_lock lock(m_connMutex);
            for (auto it = m_connWorkers.begin(); it != m_connWorkers.end();) {
                if (it->done && it->done->load(std::memory_order_acquire)) {
                    finished.push_back(std::move(it->thread));
                    it = m_connWorkers.erase(it);
                } else {
                    ++it;
                }
            }
            if (m_connWorkers.size() >= kMaxConnections) {
                spdlog::warn("Connection limit reached ({}); rejecting new HTTP connection",
                             kMaxConnections);
                socket.close(ec);
                continue;
            }
            ConnectionWorker worker;
            worker.done = done;
            worker.thread = std::jthread(
                [this, s = std::move(socket), done](std::stop_token) mutable {
                    handleConnection(std::move(s));
                    done->store(true, std::memory_order_release);
                });
            m_connWorkers.push_back(std::move(worker));
        }
        // jthread destructors join finished worker threads outside the lock.
    }
}

std::shared_ptr<framedag::worker::FrameDAGWorkerService::Stub> ControlPlaneServer::getWorkerStub(
    const std::string& address) {
    std::lock_guard<std::mutex> lock(m_stubMutex);
    auto it = m_workerStubs.find(address);
    if (it != m_workerStubs.end()) return it->second;
    constexpr size_t kMaxCachedStubs = 128;
    while (m_workerStubs.size() >= kMaxCachedStubs && !m_workerStubOrder.empty()) {
        std::string victim = std::move(m_workerStubOrder.front());
        m_workerStubOrder.pop_front();
        m_workerStubs.erase(victim);
    }
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    args.SetMaxSendMessageSize(64 * 1024 * 1024);
    auto ch = grpc::CreateCustomChannel(address, grpc::InsecureChannelCredentials(), args);
    auto stub = framedag::worker::FrameDAGWorkerService::NewStub(ch);
    std::shared_ptr<framedag::worker::FrameDAGWorkerService::Stub> sp(std::move(stub));
    m_workerStubs[address] = sp;
    m_workerStubOrder.push_back(address);
    return sp;
}

bool ControlPlaneServer::resolveDeploymentWorkerId(
    const nlohmann::json& request,
    const std::vector<std::pair<std::string, std::string>>& inputDefs,
    std::string& workerIdOut,
    std::string& errorOut) {
    const std::string explicitWorker = request.value("workerId", "");
    std::set<std::string> boundWorkers;
    for (const auto& [_, sid] : inputDefs) {
        auto s = m_store.findStream(sid, false);
        if (!s) continue;
        const std::string sw = s->value("workerId", "");
        if (!sw.empty()) boundWorkers.insert(sw);
    }
    if (boundWorkers.size() > 1) {
        std::string list;
        for (const auto& w : boundWorkers) {
            if (!list.empty()) list += ", ";
            list += w;
        }
        errorOut = "mixed_worker_inputs: all input streams must be hosted by the same worker (" +
                   list + ")";
        return false;
    }
    std::string target = explicitWorker;
    if (target.empty() && !boundWorkers.empty()) target = *boundWorkers.begin();
    if (!target.empty() && !boundWorkers.empty() && *boundWorkers.begin() != target) {
        errorOut = "mixed_worker_inputs: deployment worker " + target +
                   " does not match input stream worker " + *boundWorkers.begin();
        return false;
    }
    if (target.empty()) {
        if (auto w = m_store.pickActiveWorker()) target = w->id;
    }
    if (target.empty() || !m_store.findWorker(target)) {
        errorOut = "no_worker_available";
        return false;
    }
    workerIdOut = target;
    return true;
}

std::string ControlPlaneServer::resolveWorkerId(const std::string& requestedWorkerId) {
    if (!requestedWorkerId.empty()) {
        if (auto w = m_store.findWorker(requestedWorkerId)) return w->id;
    }
    if (auto w = m_store.pickActiveWorker()) return w->id;
    return {};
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

    // 1. Prefixed scoped API Key (framedag_sk_<id>.<secret>)
    if (framedag_auth::isApiKeyFormat(token)) {
        auto parsed = framedag_auth::parseApiKey(token);
        if (!parsed) return p;
        auto rec = m_store.findApiKeyById(parsed->id);
        if (!rec || rec->revoked) return p;
        if (rec->expiresAt > 0 && rec->expiresAt <= nowSec()) return p;
        const std::string gotHash = framedag_auth::sha256Hex(parsed->secret);
        if (!framedag_auth::constantTimeEquals(gotHash, rec->secretHash)) return p;
        if (!m_store.touchApiKeyLastUsed(rec->id, nowSec())) {
            spdlog::warn("Persistence operation failed: {}", "touchApiKeyLastUsed");
        }
        p.authenticated = true;
        p.subject = rec->prefix;
        p.actorType = "api_key";
        p.role = "service";
        p.scopes = rec->scopes;
        return p;
    }

    // 2. Local Ed25519 JWT
    {
        framedag_auth::JwtVerifyOptions opts;
        opts.expectedIssuer = m_cfg.jwtIssuer;
        opts.expectedAudience = m_cfg.jwtAudience;
        opts.expectedType = "access";
        nlohmann::json payload;
        std::string err;
        if (framedag_auth::verifyJwtWithJwk(token, m_jwtKey.toPublicJwk(), opts, payload, err)) {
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
        framedag_auth::JwtVerifyOptions opts;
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
            p.scopes = allAdminScopes();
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
        {"jti", framedag_auth::randomHex(8)},
        {"iat", now},
        {"exp", now + m_cfg.accessTokenTtl.count()},
    };
    return framedag_auth::signJwtEd25519(payload, m_jwtKey);
}

std::string ControlPlaneServer::createRefreshCookie(const std::string& userId,
                                                    const std::string& familyId) {
    const std::string rawToken = framedag_auth::randomBase64Url(32);
    RefreshSessionRecord rec;
    rec.id = "rt_" + framedag_auth::randomHex(8);
    rec.userId = userId;
    rec.tokenHash = framedag_auth::sha256Hex(rawToken);
    rec.familyId = familyId.empty() ? ("fam_" + framedag_auth::randomHex(8)) : familyId;
    rec.revoked = false;
    rec.expiresAt = nowSec() + m_cfg.refreshTokenTtl.count();
    rec.createdAt = nowSec();
    if (!m_store.insertRefreshSession(rec)) {
        spdlog::warn("Persistence operation failed: {}", "insertRefreshSession");
    }
    return buildSetRefreshCookie(rawToken, static_cast<int>(m_cfg.refreshTokenTtl.count()));
}

std::string ControlPlaneServer::buildSetRefreshCookie(const std::string& rawToken,
                                                      int maxAgeSec) const {
    std::ostringstream oss;
    oss << "framedag_refresh=" << rawToken << "; Path=/v1/auth; HttpOnly; SameSite=Lax; Max-Age="
        << maxAgeSec;
    if (m_cfg.cookieSecure) oss << "; Secure";
    return oss.str();
}


void ControlPlaneServer::RequestContext::send(http::response<http::string_body> res) {
    res.keep_alive(false);
    boost::system::error_code ec;
    http::write(socket, res, ec);
}

bool ControlPlaneServer::RequestContext::parseBody(nlohmann::json& out) {
    if (req.body().empty()) {
        out = nlohmann::json::object();
        return true;
    }
    auto parsed = nlohmann::json::parse(req.body(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, cors));
        return false;
    }
    out = std::move(parsed);
    return true;
}

bool ControlPlaneServer::RequestContext::queryInt(std::string_view key, int64_t fallback,
                                                  int64_t minVal, int64_t maxVal,
                                                  int64_t& out) {
    const auto it = query.find(std::string(key));
    if (it == query.end()) {
        out = fallback;
        return true;
    }
    int64_t value = 0;
    const std::string& text = it->second;
    const auto [ptr, errc] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (errc != std::errc{} || ptr != text.data() + text.size()) {
        send(makeJsonResp(http::status::bad_request,
                          {{"error", "invalid_query_param"}, {"param", std::string(key)}}, cors));
        return false;
    }
    out = std::clamp(value, minVal, maxVal);
    return true;
}

bool ControlPlaneServer::RequestContext::queryDouble(std::string_view key, double fallback,
                                                     double& out) {
    const auto it = query.find(std::string(key));
    if (it == query.end()) {
        out = fallback;
        return true;
    }
    double value = 0.0;
    const std::string& text = it->second;
    const auto [ptr, errc] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (errc != std::errc{} || ptr != text.data() + text.size()) {
        send(makeJsonResp(http::status::bad_request,
                          {{"error", "invalid_query_param"}, {"param", std::string(key)}}, cors));
        return false;
    }
    out = value;
    return true;
}

bool ControlPlaneServer::RequestContext::requireScope(const std::string& scope) {
    if (!principal.hasScope(scope)) {
        send(makeJsonResp(http::status::forbidden,
                          {{"error", "forbidden"}, {"requiredScope", scope}}, cors));
        return false;
    }
    return true;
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

        // Handle WebSocket upgrade (query token is allowed for WS only).
        if (websocket::is_upgrade(req)) {
            static const std::regex wsEventsRe("^/v1/ws/events$");
            if (std::regex_match(path, wsEventsRe)) {
                handleWsEventsUpgrade(std::move(socket), req, query, authHeader, cors);
                return;
            }
            static const std::regex wsRe("^/v1/ws/deployments/([^/]+)/overlay$");
            std::smatch m;
            if (std::regex_match(path, m, wsRe)) {
                handleWsOverlayUpgrade(std::move(socket), req, m[1].str(), query, authHeader, cors);
                return;
            }
            static const std::regex wsStreamRe("^/v1/ws/streams/([^/]+)/preview$");
            if (std::regex_match(path, m, wsStreamRe)) {
                handleWsStreamPreviewUpgrade(std::move(socket), req, m[1].str(), query, authHeader,
                                             cors);
                return;
            }
        }

        RequestContext ctx{
            .req = req,
            .socket = socket,
            .path = path,
            .query = query,
            .cors = cors,
            .cookieHeader = cookieHeader,
            .principal = AuthPrincipal{},
        };

        if (handlePublicRoutes(ctx)) return;

        // Everything below requires auth
        // Query-string bearer tokens are rejected on normal routes; only the
        // WebSocket handshake paths (handled above) and /v1/auth/me (compat)
        // accept ?token=. Prefer Authorization: Bearer.
        ctx.principal = authenticate(
            authHeader, path == "/v1/auth/me" ? queryValue(query, "token") : "");
        if (!ctx.principal.authenticated) {
            ctx.send(makeJsonResp(http::status::unauthorized, {{"error", "unauthorized"}}, cors));
            return;
        }

        if (handleAccountAdminRoutes(ctx)) return;
        if (handleSettingsRoutes(ctx)) return;
        if (handlePackRoutes(ctx)) return;
        if (handleModelRoutes(ctx)) return;
        if (handlePipelineRoutes(ctx)) return;
        if (handleDatasetRoutes(ctx)) return;
        if (handleEvaluationRoutes(ctx)) return;
        if (handleTrainingAlgorithmRoutes(ctx)) return;
        if (handleTrainingRoutes(ctx)) return;
        if (handleDeploymentRoutes(ctx)) return;
        if (handleEventRoutes(ctx)) return;
        if (handleHardExampleExportRoutes(ctx)) return;
        if (handleStreamRoutes(ctx)) return;
        if (handleMediaAssetRoutes(ctx)) return;
        if (handlePolicyTriggerRoutes(ctx)) return;
        if (handleDeviceRoutes(ctx)) return;

        ctx.send(makeJsonResp(http::status::not_found,
                              {{"error", "route_not_found"}, {"path", ctx.path}}, ctx.cors));
    } catch (const nlohmann::json::exception& e) {
        spdlog::warn("HTTP JSON validation error: {}", e.what());
        try {
            auto r = makeJsonResp(http::status::bad_request,
                                  {{"error", "invalid_json"}, {"detail", e.what()}});
            boost::system::error_code ec;
            http::write(socket, r, ec);
        } catch (...) {
        }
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



} // namespace framedag_cp
