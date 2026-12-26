// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <grpcpp/grpcpp.h>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include "ControlPlaneConfig.h"
#include "ControlPlaneServer.h"
#include "Crypto.h"
#include "WorkerService.h"
#include "ZipWriter.h"
#include "test_support.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

using namespace framedag_test;
using namespace std::chrono_literals;

namespace {

struct HttpResp {
    int status = 0;
    std::string body;
    std::string setCookie;
};

HttpResp httpCall(uint16_t port,
                  http::verb method,
                  const std::string& target,
                  const std::string& body = "",
                  const std::string& bearer = "",
                  const std::string& cookie = "",
                  std::chrono::seconds timeout = 5s) {
    net::io_context ioc;
    tcp::resolver resolver(ioc);
    beast::tcp_stream stream(ioc);
    stream.expires_after(timeout);
    stream.connect(resolver.resolve("127.0.0.1", std::to_string(port)));

    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    req.set(http::field::content_type, "application/json");
    if (!bearer.empty()) req.set(http::field::authorization, "Bearer " + bearer);
    if (!cookie.empty()) req.set(http::field::cookie, cookie);
    req.body() = body;
    req.prepare_payload();
    stream.expires_after(timeout);
    http::write(stream, req);

    beast::flat_buffer buf;
    http::response<http::string_body> res;
    stream.expires_after(timeout);
    http::read(stream, buf, res);

    HttpResp out;
    out.status = static_cast<int>(res.result_int());
    out.body = res.body();
    if (res.find(http::field::set_cookie) != res.end()) {
        out.setCookie = std::string(res[http::field::set_cookie]);
    }
    boost::system::error_code ec;
    stream.socket().shutdown(tcp::socket::shutdown_both, ec);
    return out;
}


struct WsReadResult {
    bool ok = false;
    std::string body;
    std::string error;
};

WsReadResult wsReadOneFrame(uint16_t port, const std::string& target) {
    WsReadResult out;
    try {
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        beast::websocket::stream<beast::tcp_stream> ws(ioc);
        const auto endpoints = resolver.resolve("127.0.0.1", std::to_string(port));
        auto& lowest = beast::get_lowest_layer(ws);
        lowest.expires_after(std::chrono::seconds(5));
        lowest.connect(endpoints);
        lowest.expires_after(std::chrono::seconds(5));
        ws.handshake("127.0.0.1:" + std::to_string(port), target);
        lowest.expires_after(std::chrono::seconds(5));
        beast::flat_buffer buffer;
        ws.read(buffer);
        out.body = beast::buffers_to_string(buffer.data());
        out.ok = true;
        // Abort the socket instead of graceful WebSocket close: the server writes
        // continuous preview frames from a single-threaded accept loop and does not
        // read client close frames.
        boost::system::error_code ec;
        lowest.socket().shutdown(tcp::socket::shutdown_both, ec);
        lowest.socket().close(ec);
    } catch (const std::exception& ex) {
        out.error = ex.what();
    }
    return out;
}

} // namespace

TEST(ControlPlaneConfigTest, ArgsEnvironmentAndDefaults) {
    const std::vector<std::string> names = {
        "FRAMEDAG_DATA_DIR", "FRAMEDAG_ADMIN_PASSWORD", "FRAMEDAG_ADMIN_USER",
        "FRAMEDAG_OIDC_ISSUER", "FRAMEDAG_OIDC_CLIENT_ID", "FRAMEDAG_OIDC_CLIENT_SECRET",
        "FRAMEDAG_GB28181_PASSWORD", "FRAMEDAG_GB28181_SIP_ID",
    };
    EnvGuard guard(names);
    TempDir cfgBase("framedag_cfg_test");
    ASSERT_TRUE(cfgBase.valid());

    {
        const auto defaultDirPath = cfgBase.path() / "cfg_default";
        framedag_cp::ControlPlaneConfig cfg;
        cfg.dataDir = defaultDirPath.string();
        cfg.oidcClientId = "client-a";
        cfg.finalizeDefaults();
        EXPECT_EQ(cfg.dbPath, (defaultDirPath / "framedag.db").string());
        EXPECT_EQ(cfg.jwtKeyPath, (defaultDirPath / "jwt_ed25519.pem").string());
        EXPECT_EQ(cfg.credentialKeyPath, (defaultDirPath / "device_master.key").string());
        EXPECT_EQ(cfg.oidcAudience, "client-a");
    }

    const auto envDataDir = (cfgBase.path() / "cfg_env").string();
    guard.set("FRAMEDAG_DATA_DIR", envDataDir);
    guard.set("FRAMEDAG_ADMIN_PASSWORD", "env-password");
    guard.set("FRAMEDAG_ADMIN_USER", "env-admin");
    guard.set("FRAMEDAG_OIDC_ISSUER", "https://issuer.env");
    guard.set("FRAMEDAG_OIDC_CLIENT_ID", "env-client");
    guard.set("FRAMEDAG_OIDC_CLIENT_SECRET", "env-secret");
    guard.set("FRAMEDAG_GB28181_PASSWORD", "env-gb-password");
    guard.set("FRAMEDAG_GB28181_SIP_ID", "34020000002000009999");
    {
        framedag_cp::ControlPlaneConfig cfg;
        cfg.finalizeDefaults();
        EXPECT_EQ(cfg.dataDir, envDataDir);
        EXPECT_EQ(cfg.adminPassword, "env-password");
        EXPECT_EQ(cfg.adminUser, "env-admin");
        EXPECT_EQ(cfg.oidcIssuer, "https://issuer.env");
        EXPECT_EQ(cfg.oidcClientId, "env-client");
        EXPECT_EQ(cfg.oidcAudience, "env-client");
        EXPECT_EQ(cfg.oidcClientSecret, "env-secret");
        EXPECT_EQ(cfg.gb28181Password, "env-gb-password");
        EXPECT_EQ(cfg.gb28181SipId, "34020000002000009999");
        EXPECT_EQ(cfg.dbPath, (std::filesystem::path(envDataDir) / "framedag.db").string());
    }

    for (const auto& k : names) guard.unset(k);
    {
        const auto argsDirPath = cfgBase.path() / "args";
        const std::string argsDir = argsDirPath.string();
        const std::string argsDb = (argsDirPath / "custom.db").string();
        const std::string argsJwt = (argsDirPath / "jwt.pem").string();
        const std::string argsKey = (argsDirPath / "master.key").string();
        framedag_cp::ControlPlaneConfig cfg;
        std::vector<std::string> args = {
            "framedag_control_plane",
            "--host", "0.0.0.0", "--port", "4100",
            "--grpc-host", "127.0.0.2", "--grpc-port", "51081",
            "--data-dir", argsDir, "--db", argsDb,
            "--jwt-key", argsJwt,
            "--admin-user", "root", "--admin-password", "root-password",
            "--oidc-issuer", "https://issuer.args", "--oidc-audience", "aud-args",
            "--oidc-client-id", "client-args", "--oidc-client-secret", "secret-args",
            "--oidc-jwks-uri", "https://issuer.args/jwks", "--static-jwks", "{\"keys\":[]}",
            "--cookie-secure", "--credential-key", argsKey,
            "--gb28181-disable", "--gb28181-host", "0.0.0.0", "--gb28181-port", "15060",
            "--gb28181-sip-id", "34020000002000001111", "--gb28181-realm", "realm-args",
            "--gb28181-password", "gb-password", "--gb28181-auto-adopt",
        };
        std::vector<char*> argv;
        argv.reserve(args.size());
        for (auto& a : args) argv.push_back(a.data());
        std::string err;
        ASSERT_TRUE(cfg.applyArgs(static_cast<int>(argv.size()), argv.data(), err)) << err;
        EXPECT_EQ(cfg.httpHost, "0.0.0.0");
        EXPECT_EQ(cfg.httpPort, 4100);
        EXPECT_EQ(cfg.grpcHost, "127.0.0.2");
        EXPECT_EQ(cfg.grpcPort, 51081);
        EXPECT_EQ(cfg.dataDir, argsDir);
        EXPECT_EQ(cfg.dbPath, argsDb);
        EXPECT_EQ(cfg.jwtKeyPath, argsJwt);
        EXPECT_EQ(cfg.adminUser, "root");
        EXPECT_EQ(cfg.adminPassword, "root-password");
        EXPECT_EQ(cfg.oidcIssuer, "https://issuer.args");
        EXPECT_EQ(cfg.oidcAudience, "aud-args");
        EXPECT_EQ(cfg.oidcClientId, "client-args");
        EXPECT_EQ(cfg.oidcClientSecret, "secret-args");
        EXPECT_EQ(cfg.oidcJwksUri, "https://issuer.args/jwks");
        EXPECT_EQ(cfg.staticJwksJson, "{\"keys\":[]}");
        EXPECT_TRUE(cfg.cookieSecure);
        EXPECT_EQ(cfg.credentialKeyPath, argsKey);
        EXPECT_FALSE(cfg.gb28181Enabled);
        EXPECT_EQ(cfg.gb28181Host, "0.0.0.0");
        EXPECT_EQ(cfg.gb28181Port, 15060);
        EXPECT_TRUE(cfg.gb28181ExplicitPort);
        EXPECT_EQ(cfg.gb28181SipId, "34020000002000001111");
        EXPECT_EQ(cfg.gb28181Realm, "realm-args");
        EXPECT_EQ(cfg.gb28181Password, "gb-password");
        EXPECT_TRUE(cfg.gb28181AutoAdopt);
    }

    {
        framedag_cp::ControlPlaneConfig cfg;
        std::vector<std::string> missing = {"framedag_control_plane", "--host"};
        std::vector<char*> argv;
        for (auto& a : missing) argv.push_back(a.data());
        std::string err;
        EXPECT_FALSE(cfg.applyArgs(static_cast<int>(argv.size()), argv.data(), err));
        EXPECT_NE(err.find("Missing value"), std::string::npos);

        std::vector<std::string> unknown = {"framedag_control_plane", "--not-a-flag"};
        argv.clear();
        for (auto& a : unknown) argv.push_back(a.data());
        err.clear();
        EXPECT_FALSE(cfg.applyArgs(static_cast<int>(argv.size()), argv.data(), err));
        EXPECT_NE(err.find("Unknown argument"), std::string::npos);
    }
}

TEST(ControlPlaneIntegrationTest, EndToEndAuthModelsDagDeployHotUpdateAndExport) {
    TempDir tmpDir("framedag_cp_test");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t httpPort = cp.boundHttpPort();
    const uint16_t grpcPort = cp.boundGrpcPort();

    // Start real framedag_worker registering against control plane
    framedag_engine::WorkerConfig wcfg;
    wcfg.workerId = "test-worker-1";
    wcfg.grpcIp = "127.0.0.1";
    wcfg.grpcPort = 0;
    wcfg.pluginDir = FRAMEDAG_PLUGINS_DIR;
    wcfg.controlPlaneAddress = "127.0.0.1:" + std::to_string(grpcPort);
    std::unique_ptr<grpc::Server> wserver;
    framedag_engine::WorkerService wsvc(wcfg);
    std::vector<std::string> werr;
    ScopeExit workerGuard([&] {
        wsvc.shutdown();
        if (wserver) wserver->Shutdown();
    });
    ASSERT_TRUE(wsvc.init(werr));

    int workerPort = 0;
    grpc::ServerBuilder wb;
    wb.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    wb.SetMaxSendMessageSize(64 * 1024 * 1024);
    wb.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &workerPort);
    wb.RegisterService(&wsvc);
    wserver = wb.BuildAndStart();
    ASSERT_NE(wserver, nullptr);
    wsvc.startHeartbeatLoop(static_cast<uint16_t>(workerPort));

    // Wait for registration
    ASSERT_TRUE(pollFor(5s, [&] { return !cp.store().listWorkers().empty(); }, 50ms));
    ASSERT_FALSE(cp.store().listWorkers().empty());

    // 1. Health & unauthorized guard
    EXPECT_EQ(httpCall(httpPort, http::verb::get, "/health").status, 200);
    EXPECT_EQ(httpCall(httpPort, http::verb::get, "/v1/pipelines").status, 401);

    // 2. Login + HttpOnly refresh cookie rotation
    auto loginRes = httpCall(
        httpPort, http::verb::post, "/v1/auth/login",
        nlohmann::json({{"username", "admin"}, {"password", "test-password-123"}}).dump());
    ASSERT_EQ(loginRes.status, 200) << loginRes.body;
    auto loginJson = nlohmann::json::parse(loginRes.body);
    const std::string token = loginJson.value("accessToken", "");
    ASSERT_FALSE(token.empty());
    ASSERT_NE(loginRes.setCookie.find("framedag_refresh="), std::string::npos);

    const std::string cookiePair = loginRes.setCookie.substr(0, loginRes.setCookie.find(';'));
    auto refreshRes = httpCall(httpPort, http::verb::post, "/v1/auth/refresh", "{}", "", cookiePair);
    EXPECT_EQ(refreshRes.status, 200) << refreshRes.body;
    // Reusing old rotated refresh cookie must fail with 401
    EXPECT_EQ(httpCall(httpPort, http::verb::post, "/v1/auth/refresh", "{}", "", cookiePair).status,
              401);

    // 3. Prefixed Scoped API Key check (403 on unauthorized write)
    auto keyRes = httpCall(httpPort, http::verb::post, "/v1/api-keys",
                           nlohmann::json({{"name", "ro-key"},
                                           {"scopes", nlohmann::json::array({"pipelines:read"})}})
                               .dump(),
                           token);
    ASSERT_EQ(keyRes.status, 201) << keyRes.body;
    const std::string roKey = nlohmann::json::parse(keyRes.body).value("key", "");
    EXPECT_EQ(roKey.rfind("framedag_sk_", 0), 0u);
    EXPECT_EQ(httpCall(httpPort, http::verb::get, "/v1/pipelines", "", roKey).status, 200);
    EXPECT_EQ(httpCall(httpPort, http::verb::post, "/v1/models", "{}", roKey).status, 403);

    // 4. Operators & Seeded pipelines
    auto opsRes = httpCall(httpPort, http::verb::get, "/v1/operators", "", token);
    ASSERT_EQ(opsRes.status, 200);
    EXPECT_GE(nlohmann::json::parse(opsRes.body)["operators"].size(), 8u);

    auto pipesRes = httpCall(httpPort, http::verb::get, "/v1/pipelines", "", token);
    ASSERT_EQ(pipesRes.status, 200);
    EXPECT_GE(nlohmann::json::parse(pipesRes.body)["pipelines"].size(), 2u);

    // 6. Single-frame debug against seeded pipeline
    auto dbgRes = httpCall(httpPort, http::verb::post,
                           "/v1/pipelines/industrial-defect-demo/debug-frame", "{}", token);
    ASSERT_EQ(dbgRes.status, 200) << dbgRes.body;
    EXPECT_GE(nlohmann::json::parse(dbgRes.body)["nodes"].size(), 6u);

    // 7. Create & start deployment + hot-update node config
    auto depRes = httpCall(
        httpPort, http::verb::post, "/v1/deployments",
        nlohmann::json({{"pipelineId", "industrial-defect-demo"},
                        {"name", "E2E Line 1"},
                        {"autoStart", true}})
            .dump(),
        token);
    ASSERT_EQ(depRes.status, 201) << depRes.body;
    auto depJson = nlohmann::json::parse(depRes.body);
    const std::string depId = depJson.value("id", "");
    EXPECT_EQ(depJson.value("status", ""), "running");

    auto patchRes = httpCall(
        httpPort, http::verb::patch, "/v1/deployments/" + depId + "/nodes/zone",
        nlohmann::json({{"debounce_ms", 500},
                        {"zones",
                         nlohmann::json::array(
                             {{{"name", "roi_hot"},
                               {"points",
                                nlohmann::json::array({{0, 0}, {640, 0}, {640, 360}, {0, 360}})}}})}})
            .dump(),
        token);
    ASSERT_EQ(patchRes.status, 200) << patchRes.body;
    EXPECT_TRUE(nlohmann::json::parse(patchRes.body).value("liveUpdated", false));

    // Wait for events / hard examples from running test_pattern
    nlohmann::json eventList;
    const bool gotEvents = pollFor(8s, [&] {
        auto evRes = httpCall(httpPort, http::verb::get, "/v1/events?limit=10", "", token);
        if (evRes.status != 200) return false;
        eventList = nlohmann::json::parse(evRes.body, nullptr, false);
        return !eventList.is_discarded() && eventList.contains("events") &&
               !eventList["events"].empty();
    }, 100ms);
    ASSERT_TRUE(gotEvents) << "Timed out waiting for deployment events";
    ASSERT_TRUE(eventList.contains("events"));
    ASSERT_FALSE(eventList["events"].empty());

    // Worker stream overlay RPC delivers encoded preview frames for the live deployment.
    {
        auto workerStub = framedag::worker::FrameDAGWorkerService::NewStub(
            grpc::CreateChannel("127.0.0.1:" + std::to_string(workerPort),
                                grpc::InsecureChannelCredentials()));
        grpc::ClientContext octx;
        octx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(4));
        framedag::worker::OverlayFrameRequest oreq;
        oreq.set_deployment_id(depId);
        auto reader = workerStub->StreamOverlay(&octx, oreq);
        framedag::worker::OverlayFrame frame;
        bool gotOverlay = false;
        for (int i = 0; i < 5 && reader->Read(&frame); ++i) {
            if (frame.frame_id() > 0 && !frame.preview_jpeg().empty()) {
                gotOverlay = true;
                EXPECT_GT(frame.width(), 0);
                EXPECT_GT(frame.height(), 0);
                EXPECT_FALSE(frame.activation_state().empty());
                break;
            }
        }
        EXPECT_TRUE(gotOverlay);
        octx.TryCancel();
    }

    // WebSocket overlay endpoint pushes annotated preview frames for the deployment.
    auto wsOverlay = wsReadOneFrame(
        httpPort, "/v1/ws/deployments/" + depId + "/overlay?token=" + token);
    if (!wsOverlay.ok) {
        FAIL() << "websocket overlay failed: " << wsOverlay.error;
    }
    auto overlayJson = nlohmann::json::parse(wsOverlay.body);
    EXPECT_EQ(overlayJson.value("deploymentId", ""), depId);
    EXPECT_GT(overlayJson.value("frameId", 0), 0);
    EXPECT_FALSE(overlayJson.value("previewJpegBase64", "").empty());
    EXPECT_TRUE(overlayJson.contains("annotations"));
    EXPECT_TRUE(overlayJson.contains("nodeTimings"));
    EXPECT_FALSE(overlayJson.value("activationState", "").empty());
    auto wsMissingDep = wsReadOneFrame(
        httpPort, "/v1/ws/deployments/missing-deployment/overlay?token=" + token);
    EXPECT_FALSE(wsMissingDep.ok);

    const auto firstEvent = eventList["events"][0];
    const std::string eventId = firstEvent.value("id", "");
    ASSERT_FALSE(eventId.empty());
    if (firstEvent.value("hasSnapshot", false)) {
        auto snapRes = httpCall(
            httpPort, http::verb::get, "/v1/events/" + eventId + "/snapshot", "", token);
        EXPECT_EQ(snapRes.status, 200);
        EXPECT_GT(snapRes.body.size(), 10u);
    }
    auto feedbackRes = httpCall(
        httpPort, http::verb::post, "/v1/events/" + eventId + "/feedback",
        nlohmann::json({{"feedback", "add_hard_example"}}).dump(), token);
    ASSERT_EQ(feedbackRes.status, 200) << feedbackRes.body;
    EXPECT_EQ(nlohmann::json::parse(feedbackRes.body).value("feedback", ""), "add_hard_example");

    auto hxList = httpCall(httpPort, http::verb::get, "/v1/hard-examples?limit=20", "", token);
    ASSERT_EQ(hxList.status, 200);
    auto hxJson = nlohmann::json::parse(hxList.body);
    ASSERT_FALSE(hxJson["items"].empty());
    const std::string hxId = hxJson["items"][0].value("id", "");
    auto hxImage = httpCall(
        httpPort, http::verb::get, "/v1/hard-examples/" + hxId + "/image", "", token);
    EXPECT_EQ(hxImage.status, 200);
    EXPECT_GT(hxImage.body.size(), 10u);

    auto expYolo =
        httpCall(httpPort, http::verb::post, "/v1/hard-examples/export?format=yolo", "{}", token);
    ASSERT_EQ(expYolo.status, 200);
    ASSERT_GT(expYolo.body.size(), 20u);
    EXPECT_EQ(expYolo.body[0], 'P');
    EXPECT_EQ(expYolo.body[1], 'K');

    auto expCoco =
        httpCall(httpPort, http::verb::post, "/v1/hard-examples/export?format=coco", "{}", token);
    ASSERT_EQ(expCoco.status, 200);
    ASSERT_GT(expCoco.body.size(), 20u);
    EXPECT_EQ(expCoco.body[0], 'P');
    EXPECT_EQ(expCoco.body[1], 'K');

    // 8. Streams CRUD + Probe + URI credential masking
    auto strList = httpCall(httpPort, http::verb::get, "/v1/streams", "", token);
    ASSERT_EQ(strList.status, 200);
    EXPECT_GE(nlohmann::json::parse(strList.body)["streams"].size(), 2u);

    auto strCreate = httpCall(
        httpPort, http::verb::post, "/v1/streams",
        nlohmann::json({{"id", "cam-secret-1"},
                        {"name", "Secret RTSP Cam"},
                        {"protocol", "rtsp"},
                        {"uri", "rtsp://admin:superpass@10.0.0.99:554/stream1"},
                        {"lifecycleMode", "on_demand"}})
            .dump(),
        token);
    ASSERT_EQ(strCreate.status, 201) << strCreate.body;
    EXPECT_EQ(nlohmann::json::parse(strCreate.body).value("uri", ""),
              "rtsp://***:***@10.0.0.99:554/stream1");

    auto probeDemo = httpCall(httpPort, http::verb::post,
                              "/v1/streams/stream-conveyor-demo/probe", "{}", token);
    ASSERT_EQ(probeDemo.status, 200) << probeDemo.body;
    EXPECT_TRUE(nlohmann::json::parse(probeDemo.body).value("ok", false));

    // Start a bare synthetic stream and consume one WebSocket preview frame.
    auto streamStart = httpCall(httpPort, http::verb::post,
                                "/v1/streams/stream-conveyor-demo/start", "{}", token);
    ASSERT_EQ(streamStart.status, 200) << streamStart.body;
    auto wsStream = wsReadOneFrame(
        httpPort, "/v1/ws/streams/stream-conveyor-demo/preview?token=" + token);
    ASSERT_TRUE(wsStream.ok) << wsStream.error;
    auto wsStreamJson = nlohmann::json::parse(wsStream.body);
    EXPECT_EQ(wsStreamJson.value("streamId", ""), "stream-conveyor-demo");
    EXPECT_GT(wsStreamJson.value("frameId", 0), 0);
    EXPECT_FALSE(wsStreamJson.value("previewJpegBase64", "").empty());
    auto wsMissingStream = wsReadOneFrame(
        httpPort, "/v1/ws/streams/missing-stream/preview?token=" + token);
    EXPECT_FALSE(wsMissingStream.ok);
    auto wsNoToken = wsReadOneFrame(
        httpPort, "/v1/ws/streams/stream-conveyor-demo/preview");
    EXPECT_FALSE(wsNoToken.ok);
    EXPECT_EQ(httpCall(httpPort, http::verb::post,
                       "/v1/streams/stream-conveyor-demo/stop", "{}", token).status,
              200);

    // 9. Policies CRUD + Simulate + Trigger fire + Deployment Override
    auto polList = httpCall(httpPort, http::verb::get, "/v1/policies", "", token);
    ASSERT_EQ(polList.status, 200);
    EXPECT_GE(nlohmann::json::parse(polList.body)["policies"].size(), 2u);

    auto simRes = httpCall(
        httpPort, http::verb::post, "/v1/policies/pol-smart-guard/simulate",
        nlohmann::json({{"events", nlohmann::json::array({"plc.workpiece_arrived"})}}).dump(),
        token);
    ASSERT_EQ(simRes.status, 200) << simRes.body;
    EXPECT_EQ(nlohmann::json::parse(simRes.body).value("activationState", ""), "ACTIVE");

    auto bindRes = httpCall(
        httpPort, http::verb::patch, "/v1/deployments/" + depId + "/policy",
        nlohmann::json({{"policyId", "pol-smart-guard"}, {"streamId", "stream-conveyor-demo"}})
            .dump(),
        token);
    ASSERT_EQ(bindRes.status, 200) << bindRes.body;

    auto trgRes = httpCall(
        httpPort, http::verb::post, "/v1/triggers/fire",
        nlohmann::json({{"eventType", "plc.workpiece_arrived"},
                        {"source", "line-1"},
                        {"streamId", "stream-conveyor-demo"}})
            .dump(),
        token);
    ASSERT_EQ(trgRes.status, 200) << trgRes.body;
    EXPECT_GE(nlohmann::json::parse(trgRes.body)["matchedDeployments"].size(), 1u);

    auto ovRes = httpCall(
        httpPort, http::verb::post, "/v1/deployments/" + depId + "/override",
        nlohmann::json({{"mode", "suppress"}, {"durationSec", 60}}).dump(), token);
    ASSERT_EQ(ovRes.status, 200) << ovRes.body;
    EXPECT_EQ(nlohmann::json::parse(ovRes.body).value("activationState", ""), "MANUAL_SUPPRESSED");

    auto trgHist = httpCall(httpPort, http::verb::get, "/v1/triggers/history", "", token);
    ASSERT_EQ(trgHist.status, 200);
    EXPECT_GE(nlohmann::json::parse(trgHist.body)["triggers"].size(), 1u);

    // 10. Device Management CRUD + GB28181 info + Channel->Stream linkage + IP sync cascade
    auto gbInfo = httpCall(httpPort, http::verb::get, "/v1/devices/gb28181/info", "", token);
    ASSERT_EQ(gbInfo.status, 200) << gbInfo.body;
    EXPECT_TRUE(nlohmann::json::parse(gbInfo.body).contains("sipId"));

    auto devList = httpCall(httpPort, http::verb::get, "/v1/devices", "", token);
    ASSERT_EQ(devList.status, 200);
    EXPECT_GE(nlohmann::json::parse(devList.body)["devices"].size(), 2u);

    // Create a Hikvision device with encrypted credentials
    auto devCreate = httpCall(
        httpPort, http::verb::post, "/v1/devices",
        nlohmann::json({{"id", "dev-test-hik"},
                        {"name", "Test Hik Cam"},
                        {"protocol", "hik_sadp"},
                        {"vendor", "Hikvision"},
                        {"macAddress", "AA:11:22:33:44:55"},
                        {"serialNumber", "HIK-TEST-99"},
                        {"host", "192.168.10.20"},
                        {"port", 80},
                        {"rtspPort", 554},
                        {"auth", {{"username", "admin"}, {"password", "hiksecret99"}}}})
            .dump(),
        token);
    ASSERT_EQ(devCreate.status, 201) << devCreate.body;
    auto devJson = nlohmann::json::parse(devCreate.body);
    EXPECT_EQ(devJson.value("hasAuth", false), true);
    EXPECT_FALSE(devJson.contains("auth")); // never leak password
    ASSERT_GE(devJson["channels"].size(), 1u);
    const std::string chId = devJson["channels"][0].value("id", "");

    // Create stream from channel
    auto chStreamRes = httpCall(
        httpPort, http::verb::post,
        "/v1/devices/dev-test-hik/channels/" + chId + "/create-stream",
        nlohmann::json({{"profile", "sub"}}).dump(), token);
    ASSERT_EQ(chStreamRes.status, 201) << chStreamRes.body;
    auto chStream = nlohmann::json::parse(chStreamRes.body);
    EXPECT_EQ(chStream.value("deviceId", ""), "dev-test-hik");
    EXPECT_EQ(chStream.value("streamProfile", ""), "sub");
    EXPECT_EQ(chStream.value("uri", ""), "rtsp://192.168.10.20:554/Streaming/Channels/102");
    const std::string linkedSid = chStream.value("id", "");

    // Update device IP -> verify linked stream URI updates automatically
    auto devUpdate = httpCall(
        httpPort, http::verb::put, "/v1/devices/dev-test-hik",
        nlohmann::json({{"host", "192.168.10.88"}}).dump(), token);
    ASSERT_EQ(devUpdate.status, 200) << devUpdate.body;
    EXPECT_EQ(nlohmann::json::parse(devUpdate.body).value("syncedStreams", 0), 1);

    auto strAfter = httpCall(httpPort, http::verb::get, "/v1/streams/" + linkedSid, "", token);
    ASSERT_EQ(strAfter.status, 200);
    EXPECT_EQ(nlohmann::json::parse(strAfter.body).value("uri", ""),
              "rtsp://192.168.10.88:554/Streaming/Channels/102");

    // Batch adopt deduplicates existing device by MAC
    auto adoptRes = httpCall(
        httpPort, http::verb::post, "/v1/devices/batch-adopt",
        nlohmann::json({{"devices", nlohmann::json::array({{
                            {"protocol", "hik_sadp"},
                            {"macAddress", "aa-11-22-33-44-55"},
                            {"host", "192.168.10.88"},
                            {"port", 80},
                        }})},
                        {"createMainStream", false}})
            .dump(),
        token);
    ASSERT_EQ(adoptRes.status, 200) << adoptRes.body;
    EXPECT_EQ(nlohmann::json::parse(adoptRes.body)["adopted"][0].value("id", ""), "dev-test-hik");

    // Protected delete blocked when deployment running on linked device stream
    auto delBlocked = httpCall(httpPort, http::verb::delete_,
                               "/v1/devices/dev-hik-conveyor-01", "", token);
    EXPECT_EQ(delBlocked.status, 409);

    // Cascade delete cleans device and linked stream
    auto delOk = httpCall(httpPort, http::verb::delete_,
                          "/v1/devices/dev-test-hik?cascadeStreams=true", "", token);
    ASSERT_EQ(delOk.status, 200) << delOk.body;
    EXPECT_EQ(httpCall(httpPort, http::verb::get, "/v1/streams/" + linkedSid, "", token).status, 404);

    auto depListRes = httpCall(httpPort, http::verb::get, "/v1/deployments", "", token);
    ASSERT_EQ(depListRes.status, 200);
    auto depGetRes = httpCall(httpPort, http::verb::get, "/v1/deployments/" + depId, "", token);
    ASSERT_EQ(depGetRes.status, 200);
    auto depStopRes = httpCall(httpPort, http::verb::post, "/v1/deployments/" + depId + "/stop", "{}", token);
    ASSERT_EQ(depStopRes.status, 200) << depStopRes.body;
    EXPECT_EQ(nlohmann::json::parse(depStopRes.body).value("status", ""), "stopped");
    auto depStartRes = httpCall(httpPort, http::verb::post, "/v1/deployments/" + depId + "/start", "{}", token);
    ASSERT_EQ(depStartRes.status, 200) << depStartRes.body;
    EXPECT_EQ(nlohmann::json::parse(depStartRes.body).value("status", ""), "running");
    auto depStopRes2 = httpCall(httpPort, http::verb::post, "/v1/deployments/" + depId + "/stop", "{}", token);
    ASSERT_EQ(depStopRes2.status, 200) << depStopRes2.body;
    auto depDeleteRes = httpCall(httpPort, http::verb::delete_, "/v1/deployments/" + depId, "", token);
    ASSERT_EQ(depDeleteRes.status, 200) << depDeleteRes.body;
    EXPECT_EQ(httpCall(httpPort, http::verb::get, "/v1/deployments/" + depId, "", token).status, 404);
}

TEST(ControlPlaneIntegrationTest, MultiStreamInputDeployment) {
    TempDir tmpDir("framedag_cp_multi");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t httpPort = cp.boundHttpPort();
    const uint16_t grpcPort = cp.boundGrpcPort();

    framedag_engine::WorkerConfig wcfg;
    wcfg.workerId = "test-worker-multi";
    wcfg.grpcIp = "127.0.0.1";
    wcfg.grpcPort = 0;
    wcfg.pluginDir = FRAMEDAG_PLUGINS_DIR;
    wcfg.controlPlaneAddress = "127.0.0.1:" + std::to_string(grpcPort);
    std::unique_ptr<grpc::Server> wserver;
    framedag_engine::WorkerService wsvc(wcfg);
    std::vector<std::string> werr;
    ScopeExit workerGuard([&] {
        wsvc.shutdown();
        if (wserver) wserver->Shutdown();
    });
    ASSERT_TRUE(wsvc.init(werr));

    int workerPort = 0;
    grpc::ServerBuilder wb;
    wb.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    wb.SetMaxSendMessageSize(64 * 1024 * 1024);
    wb.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &workerPort);
    wb.RegisterService(&wsvc);
    wserver = wb.BuildAndStart();
    ASSERT_NE(wserver, nullptr);
    wsvc.startHeartbeatLoop(static_cast<uint16_t>(workerPort));
    ASSERT_TRUE(pollFor(5s, [&] { return !cp.store().listWorkers().empty(); }, 50ms));

    auto loginRes = httpCall(
        httpPort, http::verb::post, "/v1/auth/login",
        nlohmann::json({{"username", "admin"}, {"password", "test-password-123"}}).dump());
    ASSERT_EQ(loginRes.status, 200) << loginRes.body;
    const std::string token =
        nlohmann::json::parse(loginRes.body).value("accessToken", "");
    ASSERT_FALSE(token.empty());

    // Multi-stream / multi-input deployment (barrier-synced MediaStreamHub inputs)
    nlohmann::json multiDag = {
        {"id", "multi-input-e2e"},
        {"execution_mode", "realtime_stream"},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"},
              {"type", "source.test_pattern"},
              {"inputs", {{"width", 640}, {"height", 360}}}},
             {{"id", "probe"},
              {"type", "python.sandbox_op"},
              {"inputs",
               {{"operator", "multi_input_probe_py"},
                {"timeout_ms", 5000},
                {"max_inputs", 2},
                {"params", {{"label", "two_stream_probe"}}}}}},
         })},
        {"edges", nlohmann::json::array({{{"from", "src:frames"}, {"to", "probe:frame"}}})},
    };
    auto multiDepRes = httpCall(
        httpPort, http::verb::post, "/v1/deployments",
        nlohmann::json({{"pipelineId", "python-sandbox-demo"},
                        {"name", "Multi Stream Probe"},
                        {"dag", multiDag},
                        {"inputs",
                         nlohmann::json::array({
                             {{"name", "front_cam"}, {"streamId", "stream-conveyor-demo"}},
                             {{"name", "rear_cam"}, {"streamId", "stream-entrance-demo"}},
                         })},
                        {"autoStart", true}})
            .dump(),
        token);
    ASSERT_EQ(multiDepRes.status, 201) << multiDepRes.body;
    auto multiDep = nlohmann::json::parse(multiDepRes.body);
    const std::string multiDepId = multiDep.value("id", "");
    EXPECT_EQ(multiDep.value("streamId", ""), "stream-conveyor-demo");
    ASSERT_TRUE(multiDep.contains("inputs"));
    ASSERT_EQ(multiDep["inputs"].size(), 2u);
    EXPECT_EQ(multiDep["inputs"][0].value("name", ""), "front_cam");
    EXPECT_EQ(multiDep["inputs"][0].value("streamId", ""), "stream-conveyor-demo");
    EXPECT_EQ(multiDep["inputs"][1].value("name", ""), "rear_cam");
    EXPECT_EQ(multiDep["inputs"][1].value("streamId", ""), "stream-entrance-demo");
    // Source node was rebased to managed_stream with both input bindings.
    bool foundManagedSource = false;
    for (const auto& n : multiDep["dag"]["nodes"]) {
        if (n.value("type", "") == "source.managed_stream") {
            foundManagedSource = true;
            const auto& cfgNode = n["inputs"];
            EXPECT_EQ(cfgNode.value("stream_id", ""), "stream-conveyor-demo");
            ASSERT_TRUE(cfgNode.contains("inputs"));
            ASSERT_EQ(cfgNode["inputs"].size(), 2u);
            EXPECT_EQ(cfgNode["inputs"][1].value("name", ""), "rear_cam");
            EXPECT_EQ(cfgNode["inputs"][1].value("stream_id", ""), "stream-entrance-demo");
        }
    }
    EXPECT_TRUE(foundManagedSource);

    nlohmann::json evList;
    const bool gotMultiEvent = pollFor(12s, [&] {
        auto evRes = httpCall(
            httpPort, http::verb::get,
            "/v1/events?eventType=algorithm.multi_input&deploymentId=" + multiDepId +
                "&limit=5",
            "", token);
        if (evRes.status != 200) return false;
        evList = nlohmann::json::parse(evRes.body, nullptr, false);
        return !evList.is_discarded() && evList.contains("events") &&
               !evList["events"].empty();
    }, 100ms);
    ASSERT_TRUE(gotMultiEvent)
        << "Timed out waiting for algorithm.multi_input from multi-stream deployment";
    ASSERT_TRUE(evList.contains("events"));
    ASSERT_FALSE(evList["events"].empty());
    const auto& mev = evList["events"][0];
    EXPECT_EQ(mev.value("eventType", ""), "algorithm.multi_input");
    EXPECT_EQ(mev.value("deploymentId", ""), multiDepId);
    EXPECT_EQ(mev.value("nodeId", ""), "probe");
    EXPECT_EQ(mev.value("streamId", ""), "stream-conveyor-demo");
    const auto payload = mev.value("payload", nlohmann::json::object());
    EXPECT_EQ(payload.value("input_count", 0), 2);
    EXPECT_EQ(payload.value("mode", ""), "multi_input");
    ASSERT_EQ(payload["inputs"].size(), 2u);
    EXPECT_EQ(payload["inputs"][0].value("name", ""), "front_cam");
    EXPECT_EQ(payload["inputs"][0].value("stream_id", ""), "stream-conveyor-demo");
    EXPECT_EQ(payload["inputs"][1].value("name", ""), "rear_cam");
    EXPECT_EQ(payload["inputs"][1].value("stream_id", ""), "stream-entrance-demo");

    auto stopMulti = httpCall(httpPort, http::verb::post,
                              "/v1/deployments/" + multiDepId + "/stop", "{}", token);
    EXPECT_EQ(stopMulti.status, 200) << stopMulti.body;
    auto startMulti = httpCall(httpPort, http::verb::post,
                               "/v1/deployments/" + multiDepId + "/start", "{}", token);
    EXPECT_EQ(startMulti.status, 200) << startMulti.body;
    EXPECT_EQ(nlohmann::json::parse(startMulti.body).value("status", ""), "running");
    auto delMulti = httpCall(httpPort, http::verb::delete_,
                             "/v1/deployments/" + multiDepId, "", token);
    EXPECT_EQ(delMulti.status, 200) << delMulti.body;
}

TEST(ControlPlaneIntegrationTest, ApiValidationScopesCrudAndNoWorkerPaths) {
    TempDir tmpDir("framedag_cp_api");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.gb28181Enabled = false;
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();

    auto call = [&](http::verb method, const std::string& target, const std::string& body = "",
                    const std::string& bearer = "", const std::string& cookie = "") {
        return httpCall(port, method, target, body, bearer, cookie);
    };
    auto jsonBody = [&](http::verb method, const std::string& target, const nlohmann::json& body,
                        const std::string& bearer = "") {
        return call(method, target, body.dump(), bearer);
    };

    // Public endpoints, unauth guard, CORS preflight and not-found route.
    EXPECT_EQ(call(http::verb::get, "/health").status, 200);
    EXPECT_EQ(call(http::verb::get, "/metrics").status, 200);
    auto jwks = call(http::verb::get, "/.well-known/jwks.json");
    ASSERT_EQ(jwks.status, 200);
    EXPECT_TRUE(nlohmann::json::parse(jwks.body).contains("keys"));
    auto authCfg = call(http::verb::get, "/v1/auth/config");
    ASSERT_EQ(authCfg.status, 200);
    EXPECT_FALSE(nlohmann::json::parse(authCfg.body)["oidc"].value("enabled", true));
    EXPECT_EQ(call(http::verb::get, "/v1/pipelines").status, 401);
    EXPECT_EQ(call(http::verb::options, "/v1/pipelines").status, 204);
    EXPECT_EQ(call(http::verb::get, "/v1/pipelines", "", "not-a-token").status, 401);

    // Auth login/refresh/logout and query-token authentication.
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/auth/login",
                       {{"username", "admin"}, {"password", "wrong"}}).status,
              401);
    auto loginRes = jsonBody(http::verb::post, "/v1/auth/login",
                             {{"username", "admin"}, {"password", "test-password-123"}});
    ASSERT_EQ(loginRes.status, 200) << loginRes.body;
    const std::string token = nlohmann::json::parse(loginRes.body).value("accessToken", "");
    ASSERT_FALSE(token.empty());
    ASSERT_NE(loginRes.setCookie.find("framedag_refresh="), std::string::npos);
    const std::string cookie1 = loginRes.setCookie.substr(0, loginRes.setCookie.find(';'));

    EXPECT_EQ(call(http::verb::get, "/v1/auth/me", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/auth/me?token=" + token).status, 200);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/auth/refresh", nlohmann::json::object()).status, 401);
    auto badRefresh = call(http::verb::post, "/v1/auth/refresh", "{}", "", "framedag_refresh=dead");
    EXPECT_EQ(badRefresh.status, 401);
    auto refreshRes = call(http::verb::post, "/v1/auth/refresh", "{}", "", cookie1);
    ASSERT_EQ(refreshRes.status, 200) << refreshRes.body;
    const std::string cookie2 = refreshRes.setCookie.substr(0, refreshRes.setCookie.find(';'));
    EXPECT_EQ(call(http::verb::post, "/v1/auth/refresh", "{}", "", cookie1).status, 401);
    EXPECT_EQ(call(http::verb::post, "/v1/auth/logout", "{}", "", cookie2).status, 200);
    EXPECT_EQ(call(http::verb::post, "/v1/auth/refresh", "{}", "", cookie2).status, 401);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/auth/oidc/exchange", nlohmann::json::object()).status,
              400);

    // API key scope enforcement, listing and deletion.
    auto roKeyRes = jsonBody(http::verb::post, "/v1/api-keys",
                             {{"name", "readonly"}, {"scopes", nlohmann::json::array({"pipelines:read"})}},
                             token);
    ASSERT_EQ(roKeyRes.status, 201) << roKeyRes.body;
    auto roKeyJson = nlohmann::json::parse(roKeyRes.body);
    const std::string roKey = roKeyJson.value("key", "");
    const std::string roKeyId = roKeyJson.value("id", "");
    ASSERT_FALSE(roKey.empty());
    auto defaultKeyRes = jsonBody(http::verb::post, "/v1/api-keys", {{"name", "default-key"}}, token);
    EXPECT_EQ(defaultKeyRes.status, 201) << defaultKeyRes.body;

    EXPECT_EQ(call(http::verb::get, "/v1/api-keys", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/pipelines", "", roKey).status, 200);
    EXPECT_EQ(call(http::verb::post, "/v1/pipelines", "{}", roKey).status, 403);
    EXPECT_EQ(call(http::verb::get, "/v1/models", "", roKey).status, 403);
    EXPECT_EQ(call(http::verb::get, "/v1/events", "", roKey).status, 403);
    EXPECT_EQ(call(http::verb::get, "/v1/streams", "", roKey).status, 403);
    EXPECT_EQ(call(http::verb::get, "/v1/devices", "", roKey).status, 403);
    EXPECT_EQ(call(http::verb::post, "/v1/triggers/fire", "{}", roKey).status, 403);
    EXPECT_EQ(call(http::verb::delete_, "/v1/api-keys/" + roKeyId, "", roKey).status, 403);
    EXPECT_EQ(call(http::verb::delete_, "/v1/api-keys/" + roKeyId, "", token).status, 200);
    EXPECT_EQ(call(http::verb::delete_, "/v1/api-keys/missing-key", "", token).status, 404);
    EXPECT_EQ(call(http::verb::get, "/v1/pipelines", "", roKey).status, 401);
    EXPECT_EQ(call(http::verb::get, "/v1/audit-logs?limit=5", "", token).status, 200);

    // Read-only overview endpoints without a worker.
    EXPECT_EQ(call(http::verb::get, "/v1/workers", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/operators", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/overview", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/models", "", token).status, 200);

    // Model validation, store, benchmark no-worker path and deletion.
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/models",
                       {{"name", "bad"}, {"contentBase64", "@@@"}}, token).status,
              400);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/models", nlohmann::json::object(), token).status, 400);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/models",
                       {{"name", "bad-rt"}, {"contentBase64", "AAAA"}, {"runtime", "bad runtime"}},
                       token).status, 400);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/models",
                       {{"name", "bad-prec"}, {"contentBase64", "AAAA"}, {"precision", "int3"}},
                       token).status, 400);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/models",
                       {{"name", "bad-dev"}, {"contentBase64", "AAAA"}, {"device", "../x"}},
                       token).status, 400);
    auto mdlRes = jsonBody(http::verb::post, "/v1/models",
                           {{"name", "tiny.onnx"}, {"task", "detect"},
                            {"runtime", "openvino"}, {"device", "gpu"},
                            {"precision", "fp16"},
                            {"backendOptions", nlohmann::json::object({{"num_streams", 1}})},
                            {"labels", nlohmann::json::array({"x"})},
                            {"contentBase64", "AAAA"}},
                           token);
    ASSERT_EQ(mdlRes.status, 201) << mdlRes.body;
    auto tinyJson = nlohmann::json::parse(mdlRes.body);
    const std::string modelId = tinyJson.value("id", "");
    EXPECT_EQ(tinyJson.value("runtime", ""), "openvino");
    EXPECT_EQ(tinyJson.value("device", ""), "gpu");
    EXPECT_EQ(tinyJson.value("precision", ""), "fp16");
    EXPECT_EQ(tinyJson.value("backendOptions", nlohmann::json::object()).value("num_streams", 0), 1);
    EXPECT_EQ(call(http::verb::get, "/v1/models/" + modelId, "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/models/missing", "", token).status, 404);
    EXPECT_EQ(call(http::verb::post, "/v1/models/missing/benchmark", "{}", token).status, 404);
    EXPECT_EQ(call(http::verb::post, "/v1/models/" + modelId + "/benchmark", "{}", token).status,
              503);
    EXPECT_EQ(call(http::verb::delete_, "/v1/models/" + modelId, "", token).status, 200);
    EXPECT_EQ(call(http::verb::delete_, "/v1/models/" + modelId, "", token).status, 404);
    EXPECT_EQ(call(http::verb::get, "/v1/models/" + modelId, "", token).status, 404);

    // Pipeline CRUD, validation and debug no-worker path.
    auto pipeList = call(http::verb::get, "/v1/pipelines", "", token);
    ASSERT_EQ(pipeList.status, 200);
    EXPECT_GE(nlohmann::json::parse(pipeList.body)["pipelines"].size(), 2u);
    EXPECT_EQ(call(http::verb::get, "/v1/pipelines/missing", "", token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/pipelines",
                       {{"id", "pipe-bad"},
                        {"dag", {{"nodes", nlohmann::json::array()}, {"edges", nlohmann::json::array()}}}},
                       token).status,
              400);
    nlohmann::json validDag = {
        {"nodes", nlohmann::json::array({
                      {{"id", "src"}, {"type", "source.test_pattern"}},
                      {{"id", "sink"}, {"type", "sink.whip_preview"}},
                  })},
        {"edges", nlohmann::json::array({{{"from", "src"}, {"to", "sink"}}})},
    };
    auto pipeCreate = jsonBody(http::verb::post, "/v1/pipelines",
                               {{"id", "pipe-crud"}, {"name", "CRUD Pipe"},
                                {"description", "d"}, {"dag", validDag}},
                               token);
    ASSERT_EQ(pipeCreate.status, 201) << pipeCreate.body;
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/pipelines",
                       {{"id", "pipe-crud"}, {"dag", validDag}}, token).status,
              409);
    EXPECT_EQ(call(http::verb::get, "/v1/pipelines/pipe-crud", "", token).status, 200);
    EXPECT_EQ(jsonBody(http::verb::put, "/v1/pipelines/missing", {{"name", "x"}}, token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::put, "/v1/pipelines/pipe-crud",
                       {{"name", "bad"}, {"dag", {{"nodes", nlohmann::json::array()}}}}, token).status,
              400);
    auto pipeUpdate = jsonBody(http::verb::put, "/v1/pipelines/pipe-crud",
                               {{"name", "CRUD Pipe Updated"}, {"description", "d2"},
                                {"dag", validDag}, {"note", "test update"}},
                               token);
    ASSERT_EQ(pipeUpdate.status, 200) << pipeUpdate.body;
    EXPECT_EQ(nlohmann::json::parse(pipeUpdate.body).value("name", ""), "CRUD Pipe Updated");
    EXPECT_EQ(call(http::verb::post, "/v1/pipelines/pipe-crud/debug-frame", "{}", token).status, 503);
    EXPECT_EQ(call(http::verb::post, "/v1/pipelines/missing/debug-frame", "{}", token).status, 404);
    EXPECT_EQ(call(http::verb::delete_, "/v1/pipelines/pipe-crud", "", token).status, 200);
    EXPECT_EQ(call(http::verb::delete_, "/v1/pipelines/pipe-crud", "", token).status, 404);

    // Deployments validation/error paths.
    EXPECT_EQ(call(http::verb::get, "/v1/deployments", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/deployments/missing", "", token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/deployments", {{"pipelineId", "missing"}}, token).status,
              400);
    EXPECT_EQ(call(http::verb::delete_, "/v1/deployments/missing", "", token).status, 404);
    EXPECT_EQ(call(http::verb::post, "/v1/deployments/missing/start", "{}", token).status, 404);
    EXPECT_EQ(call(http::verb::post, "/v1/deployments/missing/stop", "{}", token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::patch, "/v1/deployments/missing/nodes/src", {{"a", 1}}, token).status,
              404);
    EXPECT_EQ(jsonBody(http::verb::patch, "/v1/deployments/missing/policy",
                       {{"policyId", "pol-smart-guard"}}, token).status,
              404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/deployments/missing/override",
                       {{"mode", "clear"}}, token).status,
              404);

    // Events, hard examples and dataset export empty paths.
    auto eventsRes = call(http::verb::get, "/v1/events?limit=5", "", token);
    EXPECT_EQ(eventsRes.status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/events/missing/snapshot", "", token).status, 404);
    EXPECT_EQ(call(http::verb::post, "/v1/events/missing/feedback", "{}", token).status, 404);
    EXPECT_EQ(call(http::verb::get, "/v1/hard-examples?status=curated&limit=5", "", token).status,
              200);
    EXPECT_EQ(call(http::verb::get, "/v1/hard-examples/missing/image", "", token).status, 404);
    auto expCoco = call(http::verb::post, "/v1/hard-examples/export?format=coco", "{}", token);
    EXPECT_EQ(expCoco.status, 200);
    auto expYolo = call(http::verb::post, "/v1/hard-examples/export?format=yolo", "{}", token);
    EXPECT_EQ(expYolo.status, 200);
    ASSERT_GE(expCoco.body.size(), 2u);
    ASSERT_GE(expYolo.body.size(), 2u);
    EXPECT_EQ(expCoco.body[0], 'P');
    EXPECT_EQ(expCoco.body[1], 'K');

    // Stream CRUD, ingest hook, no-worker control paths and snapshot.
    EXPECT_EQ(call(http::verb::get, "/v1/streams", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/streams/missing", "", token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::put, "/v1/streams/missing", {{"name", "x"}}, token).status, 404);
    EXPECT_EQ(call(http::verb::delete_, "/v1/streams/missing", "", token).status, 404);
    auto strCreate = jsonBody(http::verb::post, "/v1/streams",
                              {{"id", "str-crud"}, {"name", "CRUD Stream"},
                               {"protocol", "test_pattern"}, {"uri", "synth://crud"}},
                              token);
    ASSERT_EQ(strCreate.status, 201) << strCreate.body;
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/streams",
                       {{"id", "str-crud"}, {"protocol", "test_pattern"}}, token).status,
              409);
    auto strUpdate = jsonBody(http::verb::put, "/v1/streams/str-crud",
                              {{"name", "CRUD Stream Updated"}}, token);
    ASSERT_EQ(strUpdate.status, 200) << strUpdate.body;
    EXPECT_EQ(nlohmann::json::parse(strUpdate.body).value("name", ""), "CRUD Stream Updated");
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/streams/ingest-hook", nlohmann::json::object(), token).status,
              400);
    auto hookPub = jsonBody(http::verb::post, "/v1/streams/ingest-hook",
                            {{"action", "publish"}, {"streamId", "str-hook"},
                             {"name", "Hook Stream"}, {"uri", "rtsp://127.0.0.1/hook"},
                             {"fps", 12.5}, {"width", 640}, {"height", 360}, {"codec", "h264"}},
                            token);
    ASSERT_EQ(hookPub.status, 200) << hookPub.body;
    EXPECT_EQ(call(http::verb::get, "/v1/streams/str-hook", "", token).status, 200);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/streams/ingest-hook",
                       {{"action", "offline"}, {"streamId", "str-hook"}}, token).status,
              200);
    EXPECT_EQ(call(http::verb::post, "/v1/streams/missing/probe", "{}", token).status, 404);
    EXPECT_EQ(call(http::verb::post, "/v1/streams/str-crud/probe", "{}", token).status, 503);
    EXPECT_EQ(call(http::verb::post, "/v1/streams/str-crud/start", "{}", token).status, 502);
    EXPECT_EQ(call(http::verb::post, "/v1/streams/str-crud/stop", "{}", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/streams/str-crud/snapshot", "", token).status, 404);
    std::filesystem::create_directories(tmpDir / "snapshots");
    {
        std::ofstream ofs(tmpDir / "snapshots" / "stream_str-crud.jpg", std::ios::binary);
        ofs << "jpeg-bytes";
    }
    EXPECT_EQ(call(http::verb::get, "/v1/streams/str-crud/snapshot", "", token).status, 200);
    EXPECT_EQ(call(http::verb::delete_, "/v1/streams/str-crud", "", token).status, 200);
    EXPECT_EQ(call(http::verb::delete_, "/v1/streams/str-crud", "", token).status, 404);

    // Policies CRUD, simulate and trigger history.
    EXPECT_EQ(call(http::verb::get, "/v1/policies", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/policies/missing", "", token).status, 404);
    auto polCreate = jsonBody(http::verb::post, "/v1/policies",
                              {{"id", "pol-crud"}, {"name", "CRUD Policy"},
                               {"description", "d"}, {"timezone", "UTC"},
                               {"action_mode", "compute_gate"}, {"active_fps", 10},
                               {"standby_fps", 2}, {"logic", "ANY"},
                               {"rules", nlohmann::json::array({{{"event", "test.event"}, {"action", "activate"}}})}},
                              token);
    ASSERT_EQ(polCreate.status, 201) << polCreate.body;
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/policies",
                       {{"id", "pol-crud"}, {"name", "dup"}}, token).status,
              409);
    EXPECT_EQ(jsonBody(http::verb::put, "/v1/policies/missing", {{"name", "x"}}, token).status, 404);
    auto polUpdate = jsonBody(http::verb::put, "/v1/policies/pol-crud",
                              {{"name", "CRUD Policy Updated"}, {"active_fps", 12}}, token);
    ASSERT_EQ(polUpdate.status, 200) << polUpdate.body;
    EXPECT_EQ(nlohmann::json::parse(polUpdate.body).value("name", ""), "CRUD Policy Updated");
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/policies/pol-crud/simulate",
                       {{"events", nlohmann::json::array({"test.event"})}}, token).status,
              200);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/policies/pol-crud/simulate",
                       {{"policy", {{"action_mode", "compute_gate"}, {"active_fps", 15}, {"rules", nlohmann::json::array()}}},
                        {"events", nlohmann::json::array()}},
                       token).status,
              200);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/policies/missing/simulate", nlohmann::json::object(), token).status,
              404);
    EXPECT_EQ(call(http::verb::delete_, "/v1/policies/pol-crud", "", token).status, 200);
    EXPECT_EQ(call(http::verb::delete_, "/v1/policies/pol-crud", "", token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/triggers/fire",
                       {{"eventType", "manual.test"}, {"source", "test"},
                        {"streamId", "stream-conveyor-demo"}},
                       token).status,
              200);
    EXPECT_EQ(call(http::verb::get, "/v1/triggers/history?limit=5", "", token).status, 200);

    // Device validation, CRUD, batch-adopt, PTZ/maintenance/sync no-worker paths.
    EXPECT_EQ(call(http::verb::get, "/v1/devices/gb28181/info", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/devices", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/devices?protocol=onvif", "", token).status, 200);
    EXPECT_EQ(call(http::verb::get, "/v1/devices/missing", "", token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::put, "/v1/devices/missing", {{"name", "x"}}, token).status, 404);
    EXPECT_EQ(call(http::verb::delete_, "/v1/devices/missing", "", token).status, 404);
    EXPECT_EQ(call(http::verb::get, "/v1/devices/scan/scan-missing", "", token).status, 404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/scan", {{"workerId", "missing"}}, token).status,
              503);

    auto devCreate = jsonBody(http::verb::post, "/v1/devices",
                              {{"id", "dev-crud"}, {"name", "No Worker Cam"},
                               {"protocol", "onvif"}, {"host", "10.1.2.3"},
                               {"port", 80}, {"rtspPort", 554}},
                              token);
    ASSERT_EQ(devCreate.status, 201) << devCreate.body;
    auto devJson = nlohmann::json::parse(devCreate.body);
    ASSERT_FALSE(devJson["channels"].empty());
    const std::string channelId = devJson["channels"][0].value("id", "");
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices",
                       {{"id", "dev-crud"}, {"protocol", "onvif"}, {"host", "10.1.2.3"}}, token).status,
              409);
    auto devGet = call(http::verb::get, "/v1/devices/dev-crud", "", token);
    ASSERT_EQ(devGet.status, 200);
    auto devUpdate = jsonBody(http::verb::put, "/v1/devices/dev-crud",
                              {{"name", "Updated Cam"}, {"host", "10.1.2.4"}}, token);
    ASSERT_EQ(devUpdate.status, 200) << devUpdate.body;
    EXPECT_EQ(nlohmann::json::parse(devUpdate.body).value("name", ""), "Updated Cam");

    EXPECT_EQ(jsonBody(http::verb::post,
                       "/v1/devices/dev-crud/channels/" + channelId + "/create-stream",
                       {{"profile", "main"}}, token).status,
              201);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/missing/channels/x/create-stream",
                       {{"profile", "main"}}, token).status,
              404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/dev-crud/sync-channels", nlohmann::json::object(), token).status,
              503);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/missing/sync-channels", nlohmann::json::object(), token).status,
              404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/missing/ptz", nlohmann::json::object(), token).status,
              404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/dev-crud/ptz", {{"action", "stop"}}, token).status,
              503);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/missing/maintenance", nlohmann::json::object(), token).status,
              404);
    EXPECT_EQ(jsonBody(http::verb::post, "/v1/devices/dev-crud/maintenance", nlohmann::json::object(), token).status,
              503);
    EXPECT_EQ(call(http::verb::delete_, "/v1/devices/dev-crud?cascadeStreams=true", "", token).status,
              200);

    auto adoptRes = jsonBody(http::verb::post, "/v1/devices/batch-adopt",
                             {{"devices", nlohmann::json::array({
                                  {{"protocol", "dahua_dhip"}, {"macAddress", "AA:BB:CC:DD:EE:01"},
                                   {"host", "10.9.9.9"}, {"port", 80}, {"rtspPort", 554}}})},
                              {"createMainStream", true}},
                             token);
    ASSERT_EQ(adoptRes.status, 200) << adoptRes.body;
    auto adopted = nlohmann::json::parse(adoptRes.body);
    ASSERT_EQ(adopted["adopted"].size(), 1u);
    const std::string adoptedId = adopted["adopted"][0].value("id", "");
    ASSERT_FALSE(adoptedId.empty());
    EXPECT_EQ(call(http::verb::delete_, "/v1/devices/" + adoptedId + "?cascadeStreams=true", "", token).status,
              200);
}

TEST(ControlPlaneIntegrationTest, EventEnvelopeQueryAnalyticsWebhookAndWs) {
    TempDir tmpDir("framedag_event_test");
    ASSERT_TRUE(tmpDir.valid());
    {
        std::ofstream ofs(tmpDir / "mask.png", std::ios::binary);
        ofs << "mask-png-bytes";
    }

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t httpPort = cp.boundHttpPort();
    const uint16_t grpcPort = cp.boundGrpcPort();

    // Minimal local webhook receiver (accepts multiple posts).
    struct CapturedHook {
        std::string target;
        std::string body;
        std::string signature;
        std::string eventId;
        std::string eventType;
    };
    std::mutex hookMu;
    std::condition_variable hookCv;
    std::vector<CapturedHook> hooks;
    LoopbackHttpServer hookServer([&](const HttpRequestView& req) -> HttpResponseSpec {
        CapturedHook cap;
        cap.target = req.target;
        cap.body = req.body;
        cap.signature = req.header("X-FrameDAG-Signature");
        cap.eventId = req.header("X-FrameDAG-Event-Id");
        cap.eventType = req.header("X-FrameDAG-Event-Type");
        {
            std::lock_guard<std::mutex> l(hookMu);
            hooks.push_back(std::move(cap));
        }
        hookCv.notify_all();
        return makeJsonResponse(200, R"({"received":true})");
    });
    ASSERT_TRUE(hookServer.valid());
    const uint16_t hookPort = hookServer.port();

    auto loginRes = httpCall(
        httpPort, http::verb::post, "/v1/auth/login",
        nlohmann::json({{"username", "admin"}, {"password", "test-password-123"}}).dump());
    ASSERT_EQ(loginRes.status, 200) << loginRes.body;
    const std::string token =
        nlohmann::json::parse(loginRes.body).value("accessToken", "");
    ASSERT_FALSE(token.empty());

    // Subscribe webhook endpoint (secret must not leak in API responses).
    auto subRes = httpCall(
        httpPort, http::verb::post, "/v1/events/subscriptions",
        nlohmann::json({
            {"id", "sub_hook"},
            {"name", "test-hook"},
            {"url", "http://127.0.0.1:" + std::to_string(hookPort) + "/hook"},
            {"secret", "s3cret"},
            {"eventTypes", nlohmann::json::array({"inference.*"})},
            {"categories", nlohmann::json::array({"inference"})},
            {"minSeverity", "warning"},
            {"timeoutMs", 2000},
            {"maxAttempts", 1},
        }).dump(),
        token);
    ASSERT_EQ(subRes.status, 201) << subRes.body;
    auto subJson = nlohmann::json::parse(subRes.body);
    EXPECT_EQ(subJson.value("id", ""), "sub_hook");
    EXPECT_TRUE(subJson.value("hasSecret", false));
    EXPECT_FALSE(subJson.contains("secret"));
    auto subsRes = httpCall(httpPort, http::verb::get, "/v1/events/subscriptions", "", token);
    ASSERT_EQ(subsRes.status, 200);
    EXPECT_EQ(nlohmann::json::parse(subsRes.body)["subscriptions"].size(), 1u);

    // Live WebSocket event stream subscriber (reads hello + two events).
    std::mutex wsMu;
    std::condition_variable wsCv;
    bool wsReady = false;
    std::vector<nlohmann::json> wsEvents;
    std::string wsError;
    std::jthread wsThread([&] {
        try {
            net::io_context ioc;
            tcp::resolver resolver(ioc);
            beast::websocket::stream<beast::tcp_stream> ws(ioc);
            auto& lowest = beast::get_lowest_layer(ws);
            lowest.expires_after(6s);
            lowest.connect(resolver.resolve("127.0.0.1", std::to_string(httpPort)));
            ws.handshake("127.0.0.1:" + std::to_string(httpPort),
                         "/v1/ws/events?token=" + token + "&minSeverity=info");
            beast::flat_buffer buf;
            lowest.expires_after(6s);
            ws.read(buf);
            auto hello = nlohmann::json::parse(beast::buffers_to_string(buf.data()));
            {
                std::lock_guard<std::mutex> l(wsMu);
                if (hello.value("type", "") != "subscribed") wsError = "bad hello";
                wsReady = true;
            }
            wsCv.notify_all();
            for (int i = 0; i < 2; ++i) {
                buf.consume(buf.size());
                lowest.expires_after(6s);
                ws.read(buf);
                auto msg = nlohmann::json::parse(beast::buffers_to_string(buf.data()));
                if (msg.value("type", "") == "event") {
                    {
                        std::lock_guard<std::mutex> l(wsMu);
                        wsEvents.push_back(msg["event"]);
                    }
                    wsCv.notify_all();
                } else {
                    --i;
                }
            }
            boost::system::error_code ec;
            lowest.socket().shutdown(tcp::socket::shutdown_both, ec);
            lowest.socket().close(ec);
        } catch (const std::exception& ex) {
            {
                std::lock_guard<std::mutex> l(wsMu);
                wsError = ex.what();
                wsReady = true;
            }
            wsCv.notify_all();
        }
    });
    {
        std::unique_lock<std::mutex> l(wsMu);
        ASSERT_TRUE(wsCv.wait_for(l, std::chrono::seconds(3), [&] { return wsReady; }));
        ASSERT_TRUE(wsError.empty()) << wsError;
    }

    auto ctrlStub = framedag::worker::FrameDAGControlService::NewStub(
        grpc::CreateChannel("127.0.0.1:" + std::to_string(grpcPort),
                            grpc::InsecureChannelCredentials()));

    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const std::string maskPath = (tmpDir / "mask.png").string();
    const std::string snapshotText = "snapshot-jpeg-bytes";
    {
        grpc::ClientContext ctx;
        framedag::common::FrameDAGEvent ev;
        ev.set_id("ev_test_1");
        ev.set_deployment_id("dep-1");
        ev.set_pipeline_id("pipeline-1");
        ev.set_worker_id("worker-1");
        ev.set_kind("object_detected");
        ev.set_severity("warning");
        ev.set_label("defect");
        ev.set_confidence(0.87f);
        ev.set_payload_json(nlohmann::json({
            {"detections", {{{"label", "defect"}, {"score", 0.87},
                             {"bbox", {1, 2, 30, 40}}, {"track_id", 3}}}},
        }).dump());
        ev.set_snapshot_jpeg(snapshotText);
        ev.set_timestamp_ms(now);
        ev.set_image_width(640);
        ev.set_image_height(480);
        ev.set_schema_version("1.0");
        ev.set_event_type("inference.detection");
        ev.set_category("inference");
        ev.set_source_runtime("onnxruntime");
        ev.set_source_backend("cpu");
        ev.set_source_precision("fp32");
        ev.set_operator_type("ort.yolo_detect");
        ev.set_node_id("yolo");
        ev.set_pipeline_version("3");
        ev.set_frame_id(42);
        ev.set_stream_id("stream-1");
        ev.set_group_key("yolo:inference.detection:defect");
        ev.set_subject("defect");
        ev.set_object_count(2);
        ev.set_value(0.87);
        ev.set_unit("score");
        ev.set_tags_json(nlohmann::json::array({"defect", "onnxruntime"}).dump());
        auto* art = ev.add_artifacts();
        art->set_kind("mask");
        art->set_path(maskPath);
        art->set_mime_type("image/png");
        art->set_size_bytes(14);
        ev.set_model_id("mdl-1");
        ev.set_duration_us(12345);
        ev.set_trace_id("tr-1");
        ev.set_notify(true);
        framedag::common::StatusReply rep;
        ASSERT_TRUE(ctrlStub->ReportEvent(&ctx, ev, &rep).ok());
        ASSERT_TRUE(rep.ok()) << rep.message();
    }
    {
        grpc::ClientContext ctx;
        framedag::common::FrameDAGEvent ev;
        ev.set_id("ev_test_2");
        ev.set_deployment_id("dep-1");
        ev.set_pipeline_id("pipeline-1");
        ev.set_worker_id("worker-1");
        ev.set_kind("zone_intrusion");
        ev.set_severity("critical");
        ev.set_label("person");
        ev.set_confidence(0.95f);
        ev.set_payload_json(nlohmann::json({{"eventPayload", {{"zone", "gate"}}}}).dump());
        ev.set_timestamp_ms(now + 5);
        ev.set_schema_version("1.0");
        ev.set_event_type("rule.zone_intrusion");
        ev.set_category("rule");
        ev.set_source_runtime("rule");
        ev.set_operator_type("rule.polygon_zone");
        ev.set_node_id("zone");
        ev.set_object_count(1);
        ev.set_notify(true);
        framedag::common::StatusReply rep;
        ASSERT_TRUE(ctrlStub->ReportEvent(&ctx, ev, &rep).ok());
        ASSERT_TRUE(rep.ok()) << rep.message();
    }

    // Webhook delivery: only inference.detection matches; signed payload verified.
    {
        std::unique_lock<std::mutex> l(hookMu);
        ASSERT_TRUE(waitForCv(hookCv, l, 4s, [&] { return !hooks.empty(); }));
        EXPECT_FALSE(hookCv.wait_for(l, 250ms, [&] { return hooks.size() > 1; }))
            << "Unexpected extra webhook delivery";
        ASSERT_EQ(hooks.size(), 1u);
        const auto& cap = hooks[0];
        EXPECT_EQ(cap.target, "/hook");
        EXPECT_EQ(cap.eventId, "ev_test_1");
        EXPECT_EQ(cap.eventType, "inference.detection");
        auto body = nlohmann::json::parse(cap.body);
        EXPECT_EQ(body.value("schemaVersion", ""), "1.0");
        EXPECT_EQ(body["delivery"].value("attempt", 0), 1);
        EXPECT_EQ(body["event"].value("id", ""), "ev_test_1");
        EXPECT_EQ(body["event"].value("eventType", ""), "inference.detection");
        EXPECT_EQ(body["event"]["source"].value("runtime", ""), "onnxruntime");
        EXPECT_EQ(body["event"]["payload"]["detections"][0].value("label", ""), "defect");
        EXPECT_TRUE(body["event"].contains("snapshotUrl"));
        static constexpr char kHex[] = "0123456789abcdef";
        const std::string rawSig = framedag_auth::hmacSha256Raw("s3cret", cap.body);
        std::string hexSig;
        for (unsigned char c : rawSig) {
            hexSig.push_back(kHex[c >> 4]);
            hexSig.push_back(kHex[c & 0x0f]);
        }
        EXPECT_EQ(cap.signature, "sha256=" + hexSig);
    }

    // WebSocket stream received both events in order.
    {
        std::unique_lock<std::mutex> l(wsMu);
        ASSERT_TRUE(wsCv.wait_for(l, std::chrono::seconds(4), [&] {
            return wsEvents.size() >= 2;
        }));
        ASSERT_GE(wsEvents.size(), 2u);
        EXPECT_EQ(wsEvents[0].value("id", ""), "ev_test_1");
        EXPECT_EQ(wsEvents[1].value("id", ""), "ev_test_2");
    }
    if (wsThread.joinable()) wsThread.join();

    // Filtered query + pagination + detail.
    auto listRes = httpCall(
        httpPort, http::verb::get,
        "/v1/events?deploymentId=dep-1&eventType=inference.detection&nodeId=yolo"
        "&severity=warning&minConfidence=0.5&search=defect&limit=10",
        "", token);
    ASSERT_EQ(listRes.status, 200) << listRes.body;
    auto listJson = nlohmann::json::parse(listRes.body);
    EXPECT_EQ(listJson.value("total", 0), 1);
    ASSERT_EQ(listJson["events"].size(), 1u);
    const auto& ev = listJson["events"][0];
    EXPECT_EQ(ev.value("id", ""), "ev_test_1");
    EXPECT_EQ(ev.value("eventType", ""), "inference.detection");
    EXPECT_EQ(ev.value("category", ""), "inference");
    EXPECT_EQ(ev.value("sourceRuntime", ""), "onnxruntime");
    EXPECT_EQ(ev.value("sourceBackend", ""), "cpu");
    EXPECT_EQ(ev.value("operatorType", ""), "ort.yolo_detect");
    EXPECT_EQ(ev.value("nodeId", ""), "yolo");
    EXPECT_EQ(ev.value("pipelineVersion", ""), "3");
    EXPECT_EQ(ev.value("frameId", 0), 42);
    EXPECT_EQ(ev.value("streamId", ""), "stream-1");
    EXPECT_EQ(ev.value("groupKey", ""), "yolo:inference.detection:defect");
    EXPECT_EQ(ev.value("subject", ""), "defect");
    EXPECT_EQ(ev.value("objectCount", 0), 2);
    EXPECT_DOUBLE_EQ(ev.value("value", 0.0), 0.87);
    EXPECT_EQ(ev.value("unit", ""), "score");
    EXPECT_EQ(ev.value("modelId", ""), "mdl-1");
    EXPECT_EQ(ev.value("durationUs", 0), 12345);
    EXPECT_EQ(ev.value("traceId", ""), "tr-1");
    EXPECT_TRUE(ev.value("notify", false));
    EXPECT_TRUE(ev.value("hasSnapshot", false));
    EXPECT_TRUE(ev.value("hasArtifacts", false));
    ASSERT_TRUE(ev.contains("artifacts"));
    EXPECT_GE(ev["artifacts"].size(), 1u);
    EXPECT_FALSE(ev.contains("snapshotPath"));
    EXPECT_TRUE(ev.contains("source"));
    EXPECT_EQ(ev["source"].value("runtime", ""), "onnxruntime");

    auto pageRes = httpCall(httpPort, http::verb::get,
                            "/v1/events?deploymentId=dep-1&limit=1&offset=1", "", token);
    ASSERT_EQ(pageRes.status, 200);
    auto pageJson = nlohmann::json::parse(pageRes.body);
    EXPECT_EQ(pageJson.value("total", 0), 2);
    EXPECT_EQ(pageJson["events"].size(), 1u);
    EXPECT_EQ(pageJson["events"][0].value("id", ""), "ev_test_1");

    auto detailRes = httpCall(httpPort, http::verb::get, "/v1/events/ev_test_1", "", token);
    ASSERT_EQ(detailRes.status, 200) << detailRes.body;
    EXPECT_EQ(nlohmann::json::parse(detailRes.body).value("eventType", ""),
              "inference.detection");
    EXPECT_EQ(httpCall(httpPort, http::verb::get, "/v1/events/missing", "", token).status, 404);

    // Analytics/statistics endpoint.
    auto statsRes = httpCall(
        httpPort, http::verb::get,
        "/v1/events/stats?deploymentId=dep-1&bucketMs=60000", "", token);
    ASSERT_EQ(statsRes.status, 200) << statsRes.body;
    auto stats = nlohmann::json::parse(statsRes.body);
    EXPECT_EQ(stats.value("total", 0), 2);
    EXPECT_GT(stats["confidence"].value("avg", 0.0), 0.8);
    bool foundType = false;
    for (const auto& row : stats["byEventType"]) {
        if (row.value("eventType", "") == "inference.detection") {
            foundType = true;
            EXPECT_EQ(row.value("count", 0), 1);
        }
    }
    EXPECT_TRUE(foundType);
    bool foundSource = false;
    for (const auto& row : stats["bySource"]) {
        if (row.value("runtime", "") == "onnxruntime" &&
            row.value("backend", "") == "cpu") {
            foundSource = true;
        }
    }
    EXPECT_TRUE(foundSource);
    bool foundNode = false;
    for (const auto& row : stats["byNode"]) {
        if (row.value("nodeId", "") == "yolo") {
            foundNode = true;
            EXPECT_GT(row.value("avgDurationUs", 0.0), 1000.0);
        }
    }
    EXPECT_TRUE(foundNode);
    EXPECT_FALSE(stats["timeline"].empty());

    // Export (JSONL) + snapshot + artifact serving.
    auto exportRes = httpCall(
        httpPort, http::verb::get,
        "/v1/events/export?deploymentId=dep-1&format=jsonl", "", token);
    ASSERT_EQ(exportRes.status, 200) << exportRes.body;
    std::vector<std::string> lines;
    {
        std::istringstream iss(exportRes.body);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty()) lines.push_back(line);
        }
    }
    ASSERT_GE(lines.size(), 2u);
    EXPECT_EQ(nlohmann::json::parse(lines[0]).value("id", ""), "ev_test_2");
    auto snapRes = httpCall(httpPort, http::verb::get, "/v1/events/ev_test_1/snapshot", "", token);
    ASSERT_EQ(snapRes.status, 200);
    EXPECT_EQ(snapRes.body, snapshotText);
    auto artRes = httpCall(httpPort, http::verb::get,
                           "/v1/events/ev_test_1/artifacts/mask", "", token);
    ASSERT_EQ(artRes.status, 200) << artRes.body;
    EXPECT_EQ(artRes.body, "mask-png-bytes");
    EXPECT_EQ(httpCall(httpPort, http::verb::get,
                       "/v1/events/ev_test_1/artifacts/missing", "", token).status,
              404);

    // Delivery history endpoints (async worker may still be writing -> poll).
    nlohmann::json deliveries;
    const bool gotDelivery = pollFor(5s, [&] {
        auto delRes = httpCall(
            httpPort, http::verb::get,
            "/v1/events/deliveries?eventId=ev_test_1", "", token);
        if (delRes.status != 200) return false;
        deliveries = nlohmann::json::parse(delRes.body, nullptr, false);
        return !deliveries.is_discarded() && deliveries.contains("deliveries") &&
               !deliveries["deliveries"].empty() &&
               deliveries["deliveries"][0].value("status", "") == "delivered";
    }, 50ms);
    ASSERT_TRUE(gotDelivery) << "Timed out waiting for webhook delivery history";
    ASSERT_FALSE(deliveries["deliveries"].empty());
    const auto& dl = deliveries["deliveries"][0];
    EXPECT_EQ(dl.value("status", ""), "delivered");
    EXPECT_EQ(dl.value("attempts", 0), 1);
    EXPECT_EQ(dl.value("httpStatus", 0), 200);
    EXPECT_EQ(dl.value("endpointId", ""), "sub_hook");
    auto subDelRes = httpCall(httpPort, http::verb::get,
                              "/v1/events/subscriptions/sub_hook/deliveries", "", token);
    ASSERT_EQ(subDelRes.status, 200);
    EXPECT_FALSE(nlohmann::json::parse(subDelRes.body)["deliveries"].empty());

    // Subscription test endpoint delivers a synthetic event.
    auto testHookRes = httpCall(httpPort, http::verb::post,
                                "/v1/events/subscriptions/sub_hook/test", "{}", token);
    ASSERT_EQ(testHookRes.status, 200) << testHookRes.body;
    EXPECT_TRUE(nlohmann::json::parse(testHookRes.body).value("ok", false));

    // Update + delete subscription.
    auto patchSubRes = httpCall(
        httpPort, http::verb::patch, "/v1/events/subscriptions/sub_hook",
        nlohmann::json({{"enabled", false}, {"name", "disabled-hook"}}).dump(), token);
    ASSERT_EQ(patchSubRes.status, 200) << patchSubRes.body;
    EXPECT_FALSE(nlohmann::json::parse(patchSubRes.body).value("enabled", true));
    EXPECT_EQ(httpCall(httpPort, http::verb::delete_,
                       "/v1/events/subscriptions/sub_hook", "", token).status, 200);
    EXPECT_EQ(httpCall(httpPort, http::verb::get,
                       "/v1/events/subscriptions/sub_hook", "", token).status, 404);

    // Delete event.
    EXPECT_EQ(httpCall(httpPort, http::verb::delete_, "/v1/events/ev_test_2", "", token).status,
              200);
    EXPECT_EQ(httpCall(httpPort, http::verb::get, "/v1/events/ev_test_2", "", token).status, 404);
}

TEST(ControlPlaneIntegrationTest, MediaAssetsCatalogApi) {
    TempDir tmpDir("framedag_media_assets_test");
    ASSERT_TRUE(tmpDir.valid());
    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();
    EXPECT_FALSE(cfg.mediaStorageDir.empty());

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto recRes = httpCall(
        port, http::verb::post, "/v1/recordings",
        nlohmann::json({{"name", "front-door"},
                        {"sessionId", "sess_1"},
                        {"streamId", "str_cam"},
                        {"mode", "always_on"},
                        {"status", "recording"},
                        {"segmentDurationSec", 2},
                        {"startedAtMs", 1000}})
            .dump(),
        token);
    ASSERT_EQ(recRes.status, 201) << recRes.body;
    const auto recJson = nlohmann::json::parse(recRes.body);
    const std::string recId = recJson.value("id", "");
    ASSERT_FALSE(recId.empty());
    EXPECT_EQ(recJson.value("segmentDurationSec", 0), 2);

    auto segRes = httpCall(
        port, http::verb::post, "/v1/recordings/" + recId + "/segments",
        nlohmann::json({{"segments",
                         nlohmann::json::array({
                             {{"seq", 0}, {"filePath", "/media/seg0.m4s"}, {"startMs", 0},
                              {"durationMs", 2000}, {"sizeBytes", 100}},
                             {{"seq", 1}, {"filePath", "/media/seg1.m4s"}, {"startMs", 2000},
                              {"durationMs", 2000}, {"sizeBytes", 120}},
                         })}})
            .dump(),
        token);
    ASSERT_EQ(segRes.status, 200) << segRes.body;
    EXPECT_EQ(nlohmann::json::parse(segRes.body).value("count", 0), 2);

    auto stopRes = httpCall(port, http::verb::post,
                            "/v1/recordings/" + recId + "/stop", "{}", token);
    ASSERT_EQ(stopRes.status, 200) << stopRes.body;
    EXPECT_EQ(nlohmann::json::parse(stopRes.body).value("status", ""), "stopped");

    auto assetRes = httpCall(
        port, http::verb::post, "/v1/assets",
        nlohmann::json({{"kind", "recording"},
                        {"recordingId", recId},
                        {"name", "front-door-archive"},
                        {"durationMs", 4000},
                        {"playlistPath", "/media/index.m3u8"},
                        {"width", 1920},
                        {"height", 1080}})
            .dump(),
        token);
    ASSERT_EQ(assetRes.status, 201) << assetRes.body;
    const std::string assetId =
        nlohmann::json::parse(assetRes.body).value("id", "");
    ASSERT_FALSE(assetId.empty());

    auto mkRes = httpCall(
        port, http::verb::post, "/v1/assets/" + assetId + "/events",
        nlohmann::json({{"eventType", "person.detected"}, {"severity", "warning"},
                        {"assetTimeMs", 1500}, {"wallclockMs", 2500},
                        {"label", "person"}, {"payload", {{"confidence", 0.92}}}})
            .dump(),
        token);
    ASSERT_EQ(mkRes.status, 200) << mkRes.body;
    const std::string markerId = nlohmann::json::parse(mkRes.body).value("id", "");
    ASSERT_FALSE(markerId.empty());

    auto assetGet = httpCall(port, http::verb::get, "/v1/assets/" + assetId, "", token);
    ASSERT_EQ(assetGet.status, 200) << assetGet.body;
    const auto assetJson = nlohmann::json::parse(assetGet.body);
    EXPECT_EQ(assetJson["segments"].size(), 2u);
    EXPECT_EQ(assetJson["events"].size(), 1u);

    auto evGet = httpCall(port, http::verb::get,
                          "/v1/assets/" + assetId + "/events", "", token);
    ASSERT_EQ(evGet.status, 200) << evGet.body;
    EXPECT_EQ(nlohmann::json::parse(evGet.body)["events"][0].value("eventType", ""),
              "person.detected");

    auto playGet = httpCall(port, http::verb::get,
                            "/v1/assets/" + assetId + "/playback", "", token);
    ASSERT_EQ(playGet.status, 200) << playGet.body;
    EXPECT_TRUE(nlohmann::json::parse(playGet.body)["playback"].value("ready", false));

    auto clipRes = httpCall(
        port, http::verb::post, "/v1/assets/" + assetId + "/clips",
        nlohmann::json({{"startMs", 1000}, {"endMs", 3000}, {"preRollMs", 500},
                        {"reason", "person.detected"}})
            .dump(),
        token);
    ASSERT_EQ(clipRes.status, 201) << clipRes.body;
    const std::string clipId = nlohmann::json::parse(clipRes.body).value("id", "");
    ASSERT_FALSE(clipId.empty());
    auto clipGet = httpCall(port, http::verb::get, "/v1/clips/" + clipId, "", token);
    ASSERT_EQ(clipGet.status, 200) << clipGet.body;
    EXPECT_EQ(nlohmann::json::parse(clipGet.body).value("status", ""), "pending");

    auto listRes = httpCall(port, http::verb::get,
                            "/v1/assets?search=front-door", "", token);
    ASSERT_EQ(listRes.status, 200) << listRes.body;
    EXPECT_EQ(nlohmann::json::parse(listRes.body)["assets"].size(), 1u);

    auto keyRes = httpCall(
        port, http::verb::post, "/v1/api-keys",
        nlohmann::json({{"name", "media-ro"},
                        {"scopes", nlohmann::json::array({"media:read"})}})
            .dump(),
        token);
    ASSERT_EQ(keyRes.status, 201) << keyRes.body;
    const std::string roKey = nlohmann::json::parse(keyRes.body).value("key", "");
    EXPECT_EQ(httpCall(port, http::verb::get, "/v1/assets", "", roKey).status, 200);
    EXPECT_EQ(httpCall(port, http::verb::post, "/v1/assets", "{}", roKey).status, 403);

    EXPECT_EQ(httpCall(port, http::verb::delete_, "/v1/assets/" + assetId, "", token).status, 200);
    EXPECT_EQ(httpCall(port, http::verb::get, "/v1/assets/" + assetId, "", token).status, 404);
    EXPECT_EQ(httpCall(port, http::verb::delete_, "/v1/recordings/" + recId, "", token).status, 200);
    EXPECT_EQ(httpCall(port, http::verb::get, "/v1/recordings/" + recId, "", token).status, 404);
}

TEST(ControlPlaneIntegrationTest, MediaRecordingCompletionAndPlayback) {
    TempDir tmpDir("framedag_media_playback_test");
    ASSERT_TRUE(tmpDir.valid());
    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();
    const std::filesystem::path mediaDir = cfg.mediaStorageDir;
    const std::filesystem::path recDir = mediaDir / "recordings" / "rec_test";
    std::filesystem::create_directories(recDir);
    const std::filesystem::path playlist = recDir / "index.m3u8";
    const std::filesystem::path metadataPath = recDir / "metadata.json";
    {
        std::ofstream(playlist) << "#EXTM3U\n#EXT-X-VERSION:7\n"
                                << "#EXT-X-TARGETDURATION:4\n#EXTINF:4.0,\n"
                                << "segment_00000.m4s\n#EXT-X-ENDLIST\n";
        std::ofstream(recDir / "init.mp4") << "init";
        std::ofstream(recDir / "segment_00000.m4s") << "segment-bytes";
        std::ofstream(metadataPath)
            << R"({"id":"rec_test","container":"hls","startedAtMs":1000,"stoppedAtMs":5000,"durationMs":4000,"codecVideo":"h264","codecAudio":"opus","width":640,"height":480,"segments":[{"index":0,"file":"segment_00000.m4s","startMs":0,"durationMs":4000}]})";
    }

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto recRes = httpCall(
        port, http::verb::post, "/v1/recordings",
        nlohmann::json({{"id", "rec_test"}, {"name", "demo"}, {"sessionId", "sess"},
                        {"streamId", "str"}, {"status", "recording"},
                        {"playlistPath", playlist.string()},
                        {"metadataPath", metadataPath.string()},
                        {"startedAtMs", 1000}})
            .dump(),
        token);
    ASSERT_EQ(recRes.status, 201) << recRes.body;

    auto completeRes = httpCall(port, http::verb::post,
                                "/v1/recordings/rec_test/complete", "{}", token);
    ASSERT_EQ(completeRes.status, 200) << completeRes.body;
    const auto completeJson = nlohmann::json::parse(completeRes.body);
    EXPECT_EQ(completeJson["recording"].value("status", ""), "stopped");
    EXPECT_EQ(completeJson["recording"].value("durationMs", 0), 4000);
    EXPECT_EQ(completeJson["segments"].size(), 1u);
    const std::string assetId = completeJson["asset"].value("id", "");
    ASSERT_FALSE(assetId.empty());
    EXPECT_EQ(completeJson["asset"].value("status", ""), "ready");
    EXPECT_EQ(completeJson["asset"].value("codecVideo", ""), "h264");

    auto playRes = httpCall(port, http::verb::get,
                            "/v1/assets/" + assetId + "/playback", "", token);
    ASSERT_EQ(playRes.status, 200) << playRes.body;
    const auto playJson = nlohmann::json::parse(playRes.body);
    ASSERT_TRUE(playJson["playback"].value("ready", false));
    const std::string playlistUrl = playJson["playback"].value("playlistUrl", "");
    const std::string baseUrl = playJson["playback"].value("baseUrl", "");
    ASSERT_NE(playlistUrl.rfind("/v1/media/", 0), std::string::npos);
    auto fileRes = httpCall(port, http::verb::get, playlistUrl);
    ASSERT_EQ(fileRes.status, 200) << fileRes.body;
    EXPECT_NE(fileRes.body.find("#EXTM3U"), std::string::npos);
    auto segRes = httpCall(port, http::verb::get, baseUrl + "segment_00000.m4s");
    ASSERT_EQ(segRes.status, 200);
    EXPECT_EQ(segRes.body, "segment-bytes");
    auto badRes = httpCall(port, http::verb::get,
                           "/v1/media/" + assetId + "/bad-token/index.m3u8");
    EXPECT_EQ(badRes.status, 401);
    auto eventsRes = httpCall(port, http::verb::get,
                              "/v1/assets/" + assetId + "/events", "", token);
    ASSERT_EQ(eventsRes.status, 200);
}

TEST(ControlPlaneIntegrationTest, MediaEventLinkageAndClipWorker) {
    TempDir tmpDir("framedag_media_event_link_test");
    ASSERT_TRUE(tmpDir.valid());
    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();
    const std::filesystem::path recDir =
        std::filesystem::path(cfg.mediaStorageDir) / "recordings" / "rec_event";
    std::filesystem::create_directories(recDir);
    const std::filesystem::path playlist = recDir / "index.m3u8";
    const std::filesystem::path metadataPath = recDir / "metadata.json";
    {
        std::ofstream(playlist) << "#EXTM3U\n#EXTINF:2.0,\nsegment_00000.m4s\n"
                                << "#EXTINF:2.0,\nsegment_00001.m4s\n#EXT-X-ENDLIST\n";
        std::ofstream(recDir / "init.mp4") << "init";
        std::ofstream(recDir / "segment_00000.m4s") << "seg0";
        std::ofstream(recDir / "segment_00001.m4s") << "seg1";
        std::ofstream(metadataPath)
            << R"({"id":"rec_event","startedAtMs":10000,"stoppedAtMs":14000,"durationMs":4000,"segments":[{"index":0,"file":"segment_00000.m4s","startMs":0,"durationMs":2000},{"index":1,"file":"segment_00001.m4s","startMs":2000,"durationMs":2000}]})";
    }
    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto recRes = httpCall(
        port, http::verb::post, "/v1/recordings",
        nlohmann::json({{"id", "rec_event"}, {"name", "cam"}, {"sessionId", "sess"},
                        {"streamId", "str_link"}, {"status", "recording"},
                        {"playlistPath", playlist.string()},
                        {"metadataPath", metadataPath.string()},
                        {"startedAtMs", 10000}})
            .dump(),
        token);
    ASSERT_EQ(recRes.status, 201) << recRes.body;
    auto completeRes = httpCall(port, http::verb::post,
                                "/v1/recordings/rec_event/complete", "{}", token);
    ASSERT_EQ(completeRes.status, 200) << completeRes.body;
    const auto completeJson = nlohmann::json::parse(completeRes.body);
    const std::string assetId = completeJson["asset"].value("id", "");
    ASSERT_FALSE(assetId.empty());

    ASSERT_TRUE(cp.store().insertPolicy({
        {"id", "pol_media"}, {"name", "media action"}, {"logic", "ANY"},
        {"rules", nlohmann::json::array({{{"id", "clip-person"}, {"type", "media_action"},
                                          {"event_types", {"inference.person"}},
                                          {"actions", {"clip"}},
                                          {"pre_roll_sec", 1}, {"post_roll_sec", 1}}})}}));
    ASSERT_TRUE(cp.store().insertDeployment({
        {"id", "dep_media"}, {"name", "dep"}, {"pipelineId", "pipe"},
        {"workerId", "w1"}, {"status", "running"}, {"streamId", "str_link"},
        {"policyId", "pol_media"}, {"dag", nlohmann::json::object()}}));

    auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(cp.boundGrpcPort()),
                                       grpc::InsecureChannelCredentials());
    auto stub = framedag::worker::FrameDAGControlService::NewStub(channel);
    {
        grpc::ClientContext ctx;
        framedag::common::FrameDAGEvent ev;
        ev.set_id("ev_link_1");
        ev.set_stream_id("str_link");
        ev.set_kind("inference");
        ev.set_event_type("inference.person");
        ev.set_severity("warning");
        ev.set_label("person");
        ev.set_timestamp_ms(12000);
        ev.set_payload_json("{}");
        framedag::common::StatusReply rep;
        ASSERT_TRUE(stub->ReportEvent(&ctx, ev, &rep).ok());
    }

    ASSERT_TRUE(pollFor(3s, [&] {
        auto r = httpCall(port, http::verb::get, "/v1/assets/" + assetId + "/events", "", token);
        if (r.status != 200) return false;
        return nlohmann::json::parse(r.body)["events"].size() >= 1;
    }, 100ms));
    auto evRes = httpCall(port, http::verb::get, "/v1/assets/" + assetId + "/events", "", token);
    const auto marker = nlohmann::json::parse(evRes.body)["events"][0];
    EXPECT_EQ(marker.value("eventType", ""), "inference.person");
    EXPECT_EQ(marker.value("assetTimeMs", int64_t{0}), 2000);

    nlohmann::json readyJob;
    ASSERT_TRUE(pollFor(5s, [&] {
        auto r = httpCall(port, http::verb::get, "/v1/clips?recordingId=rec_event", "", token);
        if (r.status != 200) return false;
        auto clips = nlohmann::json::parse(r.body)["clips"];
        if (!clips.is_array() || clips.empty()) return false;
        if (clips[0].value("status", "") != "ready") return false;
        readyJob = clips[0];
        return true;
    }, 100ms));

    const std::string clipAssetId = readyJob.value("outputAssetId", "");
    ASSERT_FALSE(clipAssetId.empty());
    auto clipAssetRes = httpCall(port, http::verb::get, "/v1/assets/" + clipAssetId, "", token);
    ASSERT_EQ(clipAssetRes.status, 200) << clipAssetRes.body;
    const auto clipAsset = nlohmann::json::parse(clipAssetRes.body);
    EXPECT_EQ(clipAsset.value("kind", ""), "clip");
    EXPECT_EQ(clipAsset.value("status", ""), "ready");
    EXPECT_EQ(clipAsset["segments"].size(), 2u);
    EXPECT_GT(clipAsset.value("durationMs", int64_t{0}), 0);
    auto srcAssetRes = httpCall(port, http::verb::get, "/v1/assets/" + assetId, "", token);
    EXPECT_EQ(nlohmann::json::parse(srcAssetRes.body)["segments"].size(), 2u);
    auto clipPlay = httpCall(port, http::verb::get,
                             "/v1/assets/" + clipAssetId + "/playback", "", token);
    ASSERT_EQ(clipPlay.status, 200);
    const auto playJson = nlohmann::json::parse(clipPlay.body);
    EXPECT_TRUE(playJson["playback"].value("ready", false));
    auto clipFile = httpCall(port, http::verb::get,
                             playJson["playback"].value("playlistUrl", ""));
    ASSERT_EQ(clipFile.status, 200) << clipFile.body;
    EXPECT_NE(clipFile.body.find("#EXT-X-MAP"), std::string::npos);
}

TEST(ControlPlaneIntegrationTest, MediaRetentionCleanup) {
    TempDir tmpDir("framedag_media_retention_test");
    ASSERT_TRUE(tmpDir.valid());
    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();
    const std::filesystem::path recDir =
        std::filesystem::path(cfg.mediaStorageDir) / "recordings" / "rec_exp";
    std::filesystem::create_directories(recDir);
    const std::string playlist = (recDir / "index.m3u8").string();
    std::ofstream(playlist) << "#EXTM3U\n";
    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");
    auto recRes = httpCall(
        port, http::verb::post, "/v1/recordings",
        nlohmann::json({{"id", "rec_exp"}, {"name", "expired"}, {"status", "stopped"},
                        {"playlistPath", playlist}, {"retentionSec", 1},
                        {"createdAtMs", 1000}, {"stoppedAtMs", 2000}})
            .dump(),
        token);
    ASSERT_EQ(recRes.status, 201) << recRes.body;
    auto assetRes = httpCall(
        port, http::verb::post, "/v1/assets",
        nlohmann::json({{"id", "asset_exp"}, {"recordingId", "rec_exp"},
                        {"playlistPath", playlist}})
            .dump(),
        token);
    ASSERT_EQ(assetRes.status, 201) << assetRes.body;
    auto cleanup = httpCall(port, http::verb::post, "/v1/media/cleanup", "{}", token);
    ASSERT_EQ(cleanup.status, 200) << cleanup.body;
    EXPECT_GE(nlohmann::json::parse(cleanup.body).value("removed", 0), 1);
    EXPECT_EQ(httpCall(port, http::verb::get, "/v1/recordings/rec_exp", "", token).status, 404);
    EXPECT_EQ(httpCall(port, http::verb::get, "/v1/assets/asset_exp", "", token).status, 404);
    EXPECT_FALSE(std::filesystem::exists(recDir));
}
TEST(ControlPlaneIntegrationTest, FramedagLocalVideoImportProxyAndCleanup) {
    TempDir tmpDir("framedag_cp_local_video");
    ASSERT_TRUE(tmpDir.valid());

    struct CapturedEdgeRequest {
        std::string method;
        std::string target;
        std::string body;
        std::string auth;
    };
    std::mutex edgeMu;
    std::vector<CapturedEdgeRequest> edgeRequests;
    std::atomic<bool> failStreamingIn{false};
    std::atomic<int> sessionCreateCount{0};

    LoopbackHttpServer edgeServer([&](const HttpRequestView& req) -> HttpResponseSpec {
        {
            std::lock_guard<std::mutex> lock(edgeMu);
            edgeRequests.push_back({req.method, req.target, req.body, req.header("Authorization")});
        }
        if (req.method == "POST" && req.target == "/v1/sessions") {
            sessionCreateCount.fetch_add(1);
            return makeJsonResponse(200, R"({"_id":"sess_mock_1","name":"mock"})");
        }
        if (req.method == "POST" && req.target.find("/streaming-ins") != std::string::npos) {
            if (failStreamingIn.load()) {
                return makeJsonResponse(500, R"({"error":"mock streaming failure"})");
            }
            return makeJsonResponse(
                200,
                R"({"id":"sin_mock_1","type":"forward","info":{"type":"streaming"},"media":{"tracks":[]}})");
        }
        if (req.method == "POST" && req.target.find("/platform-sources") != std::string::npos) {
            return makeJsonResponse(201, R"({"id":"sub_mock_1"})");
        }
        if (req.method == "GET" && req.target.find("/platform-sources") != std::string::npos) {
            return makeJsonResponse(200, "[]");
        }
        if (req.method == "DELETE" && req.target.find("/media-streams/") != std::string::npos) {
            return makeTextResponse(200, "MediaStream deleted");
        }
        if (req.method == "DELETE" && req.target.rfind("/v1/sessions/", 0) == 0) {
            return makeTextResponse(200, "MediaSession deleted");
        }
        return makeJsonResponse(404, R"({"error":"not_found"})");
    });
    ASSERT_TRUE(edgeServer.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.framedagManagementUrl = edgeServer.baseUrl();
    cfg.framedagApiKey = "test-edge-key";
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();

    framedag_cp::WorkerRecord worker;
    worker.id = "platform-1";
    worker.host = "127.0.0.1";
    worker.grpcPort = 0;
    ASSERT_TRUE(cp.store().upsertWorker(worker));

    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");
    ASSERT_FALSE(token.empty());

    // 1. Upload bytes through Platform -> FrameDAG session + streaming-in + platform-source.
    const std::string fakeVideo = "fake-webm-video-bytes-0123456789";
    auto importRes = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"id", "str_fd_local"},
                        {"name", "Local Demo Clip"},
                        {"filename", "demo.webm"},
                        {"contentBase64", framedag_auth::base64Encode(fakeVideo)},
                        {"workerId", "platform-1"}})
            .dump(),
        token);
    ASSERT_EQ(importRes.status, 201) << importRes.body;
    auto imported = nlohmann::json::parse(importRes.body);
    EXPECT_EQ(imported.value("id", ""), "str_fd_local");
    EXPECT_EQ(imported.value("sessionId", ""), "sess_mock_1");
    EXPECT_EQ(imported.value("streamingInId", ""), "sin_mock_1");
    EXPECT_TRUE(imported.value("createdSession", false));
    ASSERT_TRUE(imported.contains("stream"));
    EXPECT_EQ(imported["stream"].value("protocol", ""), "framedag");
    EXPECT_EQ(imported["stream"].value("uri", ""),
              "framedag://default/sess_mock_1/sin_mock_1");
    ASSERT_TRUE(imported["stream"].contains("source"));
    EXPECT_EQ(imported["stream"]["source"].value("mediaStreamId", ""), "sin_mock_1");
    EXPECT_TRUE(imported["stream"]["source"]["tracks"].value("video", false));
    EXPECT_TRUE(imported["stream"]["source"]["tracks"].value("audio", false));
    ASSERT_TRUE(imported["stream"].contains("extra"));
    EXPECT_TRUE(imported["stream"]["extra"]["framedag"].value("managedStreamingIn", false));

    {
        std::lock_guard<std::mutex> lock(edgeMu);
        bool sawSession = false;
        bool sawStreamingIn = false;
        bool sawPlatformSource = false;
        for (const auto& r : edgeRequests) {
            EXPECT_EQ(r.auth, "Bearer test-edge-key");
            if (r.method == "POST" && r.target == "/v1/sessions") {
                sawSession = true;
                auto body = nlohmann::json::parse(r.body);
                EXPECT_EQ(body.value("name", ""), "Local Demo Clip");
            }
            if (r.method == "POST" && r.target == "/v1/sessions/sess_mock_1/streaming-ins") {
                sawStreamingIn = true;
                auto body = nlohmann::json::parse(r.body);
                EXPECT_EQ(body.value("filename", ""), "demo.webm");
                EXPECT_EQ(body.value("transportProtocol", ""), "tcp");
                auto decoded = framedag_auth::base64Decode(body.value("contentBase64", ""));
                ASSERT_TRUE(decoded.has_value());
                EXPECT_EQ(*decoded, fakeVideo);
            }
            if (r.method == "POST" && r.target == "/v1/sessions/sess_mock_1/platform-sources") {
                sawPlatformSource = true;
                auto body = nlohmann::json::parse(r.body);
                EXPECT_EQ(body.value("targetAgentId", ""), "platform-1");
                EXPECT_EQ(body.value("media", nlohmann::json::object())
                              .value("video", nlohmann::json::object())
                              .value("from", ""),
                          "sin_mock_1");
                EXPECT_EQ(body.value("media", nlohmann::json::object())
                              .value("audio", nlohmann::json::object())
                              .value("from", ""),
                          "sin_mock_1");
            }
        }
        EXPECT_TRUE(sawSession);
        EXPECT_TRUE(sawStreamingIn);
        EXPECT_TRUE(sawPlatformSource);
    }

    // 2. Explicit sessionId + url path bypasses session creation.
    auto urlRes = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"id", "str_fd_url"},
                        {"sessionId", "sess_mock_1"},
                        {"url", "/shared/videos/sample.webm"},
                        {"workerId", "platform-1"}})
            .dump(),
        token);
    ASSERT_EQ(urlRes.status, 201) << urlRes.body;
    auto urlImported = nlohmann::json::parse(urlRes.body);
    EXPECT_FALSE(urlImported.value("createdSession", true));
    EXPECT_EQ(sessionCreateCount.load(), 1);
    {
        std::lock_guard<std::mutex> lock(edgeMu);
        bool sawUrlStreamingIn = false;
        for (const auto& r : edgeRequests) {
            if (r.method == "POST" && r.target == "/v1/sessions/sess_mock_1/streaming-ins") {
                auto body = nlohmann::json::parse(r.body);
                if (body.value("url", "") == "/shared/videos/sample.webm") {
                    sawUrlStreamingIn = true;
                    EXPECT_FALSE(body.contains("contentBase64"));
                }
            }
        }
        EXPECT_TRUE(sawUrlStreamingIn);
    }

    // 3. Validation errors.
    auto missing = httpCall(port, http::verb::post, "/v1/framedag/local-video", "{}", token);
    EXPECT_EQ(missing.status, 400) << missing.body;
    EXPECT_EQ(nlohmann::json::parse(missing.body).value("error", ""), "missing_video_source");
    auto tracks = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"url", "/tmp/a.webm"},
                        {"tracks", {{"video", false}, {"audio", false}}}})
            .dump(),
        token);
    EXPECT_EQ(tracks.status, 400) << tracks.body;
    EXPECT_EQ(nlohmann::json::parse(tracks.body).value("error", ""), "tracks_required");
    auto badB64 = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"filename", "x.webm"}, {"contentBase64", "***not-base64***"}}).dump(),
        token);
    EXPECT_EQ(badB64.status, 400) << badB64.body;
    EXPECT_EQ(nlohmann::json::parse(badB64.body).value("error", ""), "invalid_base64");

    // 4. Failed streaming-in cleans up a platform-created session.
    failStreamingIn.store(true);
    auto failed = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"filename", "bad.webm"}, {"contentBase64", framedag_auth::base64Encode("x")},
                        {"workerId", "platform-1"}})
            .dump(),
        token);
    EXPECT_EQ(failed.status, 502) << failed.body;
    EXPECT_EQ(nlohmann::json::parse(failed.body).value("error", ""),
              "framedag_streaming_in_failed");
    failStreamingIn.store(false);
    {
        std::lock_guard<std::mutex> lock(edgeMu);
        bool sawRollbackDelete = false;
        bool sawFailedStreamCreate = false;
        for (const auto& r : edgeRequests) {
            if (r.method == "POST" && r.target == "/v1/sessions") {
                if (nlohmann::json::parse(r.body).value("name", "") == "bad.webm") {
                    sawFailedStreamCreate = true;
                }
            }
            if (r.method == "DELETE" && r.target.rfind("/v1/sessions/", 0) == 0) {
                sawRollbackDelete = true;
            }
        }
        EXPECT_TRUE(sawFailedStreamCreate);
        EXPECT_TRUE(sawRollbackDelete);
    }

    // 5. Deleting an imported stream stops subscriptions, media stream and owned session.
    auto delRes = httpCall(port, http::verb::delete_, "/v1/streams/str_fd_local", "", token);
    ASSERT_EQ(delRes.status, 200) << delRes.body;
    {
        std::lock_guard<std::mutex> lock(edgeMu);
        bool sawDeleteMedia = false;
        int sessionDeletes = 0;
        for (const auto& r : edgeRequests) {
            if (r.method == "DELETE" &&
                r.target == "/v1/sessions/sess_mock_1/media-streams/sin_mock_1") {
                sawDeleteMedia = true;
            }
            if (r.method == "DELETE" && r.target == "/v1/sessions/sess_mock_1") {
                ++sessionDeletes;
            }
        }
        EXPECT_TRUE(sawDeleteMedia);
        EXPECT_GE(sessionDeletes, 1);
    }
}

TEST(ControlPlaneIntegrationTest, FramedagRuntimeConfigLifecycleAndPersistence) {
    TempDir tmpDir("framedag_cp_rt_config");
    ASSERT_TRUE(tmpDir.valid());

    struct EdgeReq {
        std::string method;
        std::string target;
        std::string body;
        std::string auth;
    };
    std::mutex mu;
    std::vector<EdgeReq> reqs;
    std::atomic<int> subCreateCount{0};
    std::atomic<int> mediaCreateCount{0};
    LoopbackHttpServer edge([&](const HttpRequestView& req) -> HttpResponseSpec {
        {
            std::lock_guard<std::mutex> lock(mu);
            reqs.push_back({req.method, req.target, req.body, req.header("Authorization")});
        }
        if (req.target == "/health") {
            return makeJsonResponse(200, R"({"status":"ok","version":"mock-edge-1"})");
        }
        if (req.method == "GET" && req.target == "/v1/sessions?page=1&per_page=1") {
            if (req.header("Authorization") != "Bearer key1" &&
                req.header("Authorization") != "Bearer key2") {
                return makeJsonResponse(401, R"({"error":"unauthorized"})");
            }
            return makeJsonResponse(200, "[]");
        }
        if (req.method == "GET" && req.target == "/v1/sessions?page=1&per_page=100") {
            return makeJsonResponse(200, R"([{"_id":"sess_rt_1","name":"rt"}])");
        }
        if (req.method == "POST" && req.target == "/v1/sessions") {
            return makeJsonResponse(200, R"({"_id":"sess_rt_1","name":"rt"})");
        }
        if (req.method == "GET" && req.target == "/v1/sessions/sess_rt_1/media-streams") {
            return makeJsonResponse(
                200,
                R"([{"id":"sin_rt_1","type":"forward","info":{"type":"streaming"},"media":{"tracks":[]}}])");
        }
        if (req.method == "POST" && req.target == "/v1/sessions/sess_rt_1/streaming-ins") {
            mediaCreateCount.fetch_add(1);
            return makeJsonResponse(200, R"({"id":"sin_rt_1","type":"forward"})");
        }
        if (req.method == "GET" && req.target == "/v1/sessions/sess_rt_1/platform-sources") {
            return makeJsonResponse(200, "[]");
        }
        if (req.method == "POST" && req.target == "/v1/sessions/sess_rt_1/platform-sources") {
            subCreateCount.fetch_add(1);
            return makeJsonResponse(201, R"({"id":"sub_rt_1"})");
        }
        if (req.method == "DELETE" && req.target.find("/platform-sources/") != std::string::npos) {
            return makeTextResponse(200, "MediaSubscription deleted");
        }
        if (req.method == "DELETE" && req.target.find("/media-streams/") != std::string::npos) {
            return makeTextResponse(200, "MediaStream deleted");
        }
        if (req.method == "DELETE" && req.target.rfind("/v1/sessions/", 0) == 0) {
            return makeTextResponse(200, "MediaSession deleted");
        }
        return makeJsonResponse(404, R"({"error":"not_found"})");
    });
    ASSERT_TRUE(edge.valid());

    auto makeCfg = [&]() {
        framedag_cp::ControlPlaneConfig cfg;
        cfg.httpHost = "127.0.0.1";
        cfg.httpPort = 0;
        cfg.grpcHost = "127.0.0.1";
        cfg.grpcPort = 0;
        cfg.dataDir = tmpDir.string();
        cfg.adminUser = "admin";
        cfg.adminPassword = "test-password-123";
        cfg.finalizeDefaults();
        return cfg;
    };

    framedag_cp::ControlPlaneServer cp(makeCfg());
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    uint16_t port = cp.boundHttpPort();
    framedag_cp::WorkerRecord worker;
    worker.id = "platform-1";
    worker.host = "127.0.0.1";
    worker.grpcPort = 0;
    ASSERT_TRUE(cp.store().upsertWorker(worker));

    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    // Default disabled; local protocol remains createable.
    auto cfgRes = httpCall(port, http::verb::get, "/v1/settings/framedag", "", token);
    ASSERT_EQ(cfgRes.status, 200) << cfgRes.body;
    auto cfgJson = nlohmann::json::parse(cfgRes.body);
    EXPECT_FALSE(cfgJson.value("enabled", true));
    EXPECT_EQ(cfgJson.value("managementUrl", "x"), "");
    EXPECT_FALSE(cfgJson.value("hasApiKey", true));
    auto localRes = httpCall(
        port, http::verb::post, "/v1/streams",
        nlohmann::json({{"id", "str_local"}, {"name", "local"}, {"protocol", "file"},
                        {"uri", "/tmp/local.mp4"}, {"workerId", "platform-1"}})
            .dump(),
        token);
    ASSERT_EQ(localRes.status, 201) << localRes.body;
    auto disSessions = httpCall(port, http::verb::get, "/v1/framedag/sessions", "", token);
    EXPECT_EQ(disSessions.status, 503) << disSessions.body;
    EXPECT_EQ(nlohmann::json::parse(disSessions.body).value("error", ""),
              "framedag_not_configured");
    auto disImport = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"filename", "x.webm"}, {"contentBase64", framedag_auth::base64Encode("x")}})
            .dump(),
        token);
    EXPECT_EQ(disImport.status, 503) << disImport.body;
    EXPECT_EQ(nlohmann::json::parse(disImport.body).value("error", ""),
              "framedag_not_configured");

    // Invalid config rejected.
    auto badCfg = httpCall(port, http::verb::put, "/v1/settings/framedag",
                           nlohmann::json({{"enabled", true}, {"managementUrl", ""}}).dump(),
                           token);
    EXPECT_EQ(badCfg.status, 400) << badCfg.body;
    auto badUrl = httpCall(port, http::verb::put, "/v1/settings/framedag",
                           nlohmann::json({{"enabled", true},
                                           {"managementUrl", "ftp://bad"}})
                               .dump(),
                           token);
    EXPECT_EQ(badUrl.status, 400) << badUrl.body;

    // Enable at runtime with URL and API key.
    auto putCfg = httpCall(
        port, http::verb::put, "/v1/settings/framedag",
        nlohmann::json({{"enabled", true},
                        {"managementUrl", edge.baseUrl()},
                        {"apiKey", "key1"}})
            .dump(),
        token);
    ASSERT_EQ(putCfg.status, 200) << putCfg.body;
    auto putJson = nlohmann::json::parse(putCfg.body);
    EXPECT_TRUE(putJson.value("enabled", false));
    EXPECT_TRUE(putJson.value("hasApiKey", false));
    EXPECT_FALSE(putJson.contains("apiKey"));

    // API key encrypted at rest, never plaintext in DB row.
    auto stored = cp.store().getSetting("framedag.integration");
    ASSERT_TRUE(stored.has_value());
    const std::string enc = stored->value("apiKeyEncrypted", "");
    EXPECT_TRUE(enc.rfind("enc:v1:", 0) == 0) << enc;
    EXPECT_EQ(stored->dump().find("key1"), std::string::npos);

    // Discovery proxies use configured Edge URL/key.
    auto discSessions = httpCall(port, http::verb::get, "/v1/framedag/sessions", "", token);
    ASSERT_EQ(discSessions.status, 200) << discSessions.body;
    EXPECT_EQ(nlohmann::json::parse(discSessions.body)["sessions"].size(), 1u);
    auto discStreams = httpCall(
        port, http::verb::get, "/v1/framedag/sessions/sess_rt_1/media-streams", "", token);
    ASSERT_EQ(discStreams.status, 200) << discStreams.body;
    EXPECT_EQ(nlohmann::json::parse(discStreams.body)["mediaStreams"].size(), 1u);

    // Test connection.
    auto testConn = httpCall(port, http::verb::post, "/v1/framedag/test-connection", "{}", token);
    ASSERT_EQ(testConn.status, 200) << testConn.body;
    EXPECT_TRUE(nlohmann::json::parse(testConn.body).value("ok", false));
    auto testBad = httpCall(
        port, http::verb::post, "/v1/framedag/test-connection",
        nlohmann::json({{"managementUrl", "http://127.0.0.1:1"}}).dump(), token);
    ASSERT_EQ(testBad.status, 200) << testBad.body;
    EXPECT_FALSE(nlohmann::json::parse(testBad.body).value("ok", true));

    // Import local video now works and reconciles subscription.
    const std::string fake = "runtime-fake-video";
    auto imp = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"id", "str_rt"}, {"filename", "rt.webm"},
                        {"contentBase64", framedag_auth::base64Encode(fake)},
                        {"workerId", "platform-1"}})
            .dump(),
        token);
    ASSERT_EQ(imp.status, 201) << imp.body;
    ASSERT_TRUE(pollFor(3s, [&] { return subCreateCount.load() >= 1; }, 50ms));
    EXPECT_EQ(mediaCreateCount.load(), 1);

    // Update API key: old subscription best-effort deleted, new key used for reconcile.
    auto putKey2 = httpCall(
        port, http::verb::put, "/v1/settings/framedag",
        nlohmann::json({{"apiKey", "key2"}}).dump(), token);
    ASSERT_EQ(putKey2.status, 200) << putKey2.body;
    ASSERT_TRUE(pollFor(4s, [&] {
        std::lock_guard<std::mutex> lock(mu);
        bool sawDeleteOld = false;
        bool sawKey2Post = false;
        for (const auto& r : reqs) {
            if (r.method == "DELETE" && r.target.find("/platform-sources/") != std::string::npos &&
                r.auth == "Bearer key1") {
                sawDeleteOld = true;
            }
            if (r.method == "POST" && r.target.find("/platform-sources") != std::string::npos &&
                r.auth == "Bearer key2") {
                sawKey2Post = true;
            }
        }
        return sawDeleteOld && sawKey2Post;
    }, 100ms));

    // Disable at runtime: new FrameDAG calls fail, local stream remains.
    auto disableRes = httpCall(port, http::verb::put, "/v1/settings/framedag",
                               nlohmann::json({{"enabled", false}}).dump(), token);
    ASSERT_EQ(disableRes.status, 200) << disableRes.body;
    EXPECT_FALSE(nlohmann::json::parse(disableRes.body).value("enabled", true));
    auto disImport2 = httpCall(
        port, http::verb::post, "/v1/framedag/local-video",
        nlohmann::json({{"filename", "x.webm"}, {"contentBase64", framedag_auth::base64Encode("x")}})
            .dump(),
        token);
    EXPECT_EQ(disImport2.status, 503) << disImport2.body;
    auto localGet = httpCall(port, http::verb::get, "/v1/streams/str_local", "", token);
    EXPECT_EQ(localGet.status, 200) << localGet.body;
    const int beforeReenable = subCreateCount.load();
    std::this_thread::sleep_for(2300ms);
    EXPECT_EQ(subCreateCount.load(), beforeReenable);

    // Re-enable: existing framedag stream reconciles again.
    auto enableRes = httpCall(port, http::verb::put, "/v1/settings/framedag",
                              nlohmann::json({{"enabled", true}}).dump(), token);
    ASSERT_EQ(enableRes.status, 200) << enableRes.body;
    ASSERT_TRUE(pollFor(4s, [&] { return subCreateCount.load() > beforeReenable; }, 100ms));

    // Persistence across control-plane restart.
    cp.stop();
    framedag_cp::ControlPlaneServer cp2(makeCfg());
    ScopeExit cp2Guard([&] { cp2.stop(); });
    ASSERT_TRUE(cp2.start(err)) << err;
    port = cp2.boundHttpPort();
    auto login2 = httpCall(port, http::verb::post, "/v1/auth/login",
                           nlohmann::json({{"username", "admin"},
                                           {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login2.status, 200) << login2.body;
    token = nlohmann::json::parse(login2.body).value("accessToken", "");
    auto persisted = httpCall(port, http::verb::get, "/v1/settings/framedag", "", token);
    ASSERT_EQ(persisted.status, 200) << persisted.body;
    auto pj = nlohmann::json::parse(persisted.body);
    EXPECT_TRUE(pj.value("enabled", false));
    EXPECT_EQ(pj.value("managementUrl", ""), edge.baseUrl());
    EXPECT_TRUE(pj.value("hasApiKey", false));
}

TEST(ControlPlaneIntegrationTest, AlgorithmDevelopmentVersionsAndModelLifecycle) {
    TempDir tmpDir("framedag_cp_algo_dev");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.gb28181Enabled = false;
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();

    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto postJson = [&](const std::string& path, const nlohmann::json& body) {
        return httpCall(port, http::verb::post, path, body.dump(), token);
    };
    auto putJson = [&](const std::string& path, const nlohmann::json& body) {
        return httpCall(port, http::verb::put, path, body.dump(), token);
    };
    auto getJson = [&](const std::string& path) {
        return httpCall(port, http::verb::get, path, "", token);
    };

    // Dataset v1 is frozen automatically; draft versions can append samples and
    // import hard examples, then freeze before training.
    const std::string img = framedag_auth::base64Encode("fake-image-bytes");
    auto dsRes = postJson("/v1/datasets",
                          {{"id", "ds_algo_test"},
                           {"name", "Algo Test DS"},
                           {"labels", nlohmann::json::array({"red", "blue"})},
                           {"samples", nlohmann::json::array({
                                           {{"label", "red"}, {"imageBase64", img}},
                                           {{"label", "blue"}, {"imageBase64", img}},
                                       })}});
    ASSERT_EQ(dsRes.status, 201) << dsRes.body;
    auto dsJson = nlohmann::json::parse(dsRes.body);
    EXPECT_EQ(dsJson.value("latestVersion", 0), 1);
    EXPECT_EQ(dsJson.value("versionCount", 0), 1);

    auto versRes = getJson("/v1/datasets/ds_algo_test/versions");
    ASSERT_EQ(versRes.status, 200) << versRes.body;
    auto versJson = nlohmann::json::parse(versRes.body);
    ASSERT_EQ(versJson["versions"].size(), 1u);
    EXPECT_EQ(versJson["versions"][0].value("status", ""), "frozen");
    EXPECT_EQ(versJson["versions"][0].value("sampleCount", 0), 2);
    const std::string v1Id = versJson["versions"][0].value("id", "");
    ASSERT_FALSE(v1Id.empty());

    auto draftRes = postJson("/v1/datasets/ds_algo_test/versions",
                             {{"copyFromVersionId", v1Id}, {"note", "test draft"}});
    ASSERT_EQ(draftRes.status, 201) << draftRes.body;
    auto draftJson = nlohmann::json::parse(draftRes.body);
    EXPECT_EQ(draftJson.value("status", ""), "draft");
    EXPECT_EQ(draftJson.value("version", 0), 2);
    EXPECT_EQ(draftJson.value("sampleCount", 0), 2);
    const std::string v2Id = draftJson.value("id", "");
    ASSERT_FALSE(v2Id.empty());

    auto addSampleRes = postJson("/v1/datasets/ds_algo_test/versions/" + v2Id + "/samples",
                                 {{"samples", nlohmann::json::array({
                                                  {{"label", "red"}, {"imageBase64", img}},
                                              })}});
    ASSERT_EQ(addSampleRes.status, 200) << addSampleRes.body;
    EXPECT_EQ(nlohmann::json::parse(addSampleRes.body).value("sampleCount", 0), 3);

    const std::string hxPath = (tmpDir.path() / "hx.jpg").string();
    {
        std::ofstream ofs(hxPath, std::ios::binary);
        ofs << "fake-hard-example-image";
    }
    ASSERT_TRUE(cp.store().insertHardExample({
        {"id", "hx_algo_test"},
        {"eventId", "ev_test"},
        {"pipelineId", "pipe"},
        {"deploymentId", "dep"},
        {"label", "red"},
        {"confidence", 0.4},
        {"imagePath", hxPath},
        {"imageWidth", 64},
        {"imageHeight", 64},
        {"status", "pending"},
        {"createdAtMs", 1700000000000LL},
    }));
    auto importRes = postJson("/v1/datasets/ds_algo_test/versions/" + v2Id + "/import-events",
                              {{"hardExampleIds", nlohmann::json::array({"hx_algo_test"})},
                               {"label", "blue"}});
    ASSERT_EQ(importRes.status, 200) << importRes.body;
    auto importJson = nlohmann::json::parse(importRes.body);
    EXPECT_EQ(importJson.value("imported", 0), 1);
    EXPECT_EQ(importJson["version"].value("sampleCount", 0), 4);

    // Draft version is rejected for training; frozen version is accepted and bound.
    auto draftJob = postJson("/v1/training-jobs",
                             {{"name", "draft job"},
                              {"datasetId", "ds_algo_test"},
                              {"datasetVersionId", v2Id}});
    ASSERT_EQ(draftJob.status, 400) << draftJob.body;
    EXPECT_EQ(nlohmann::json::parse(draftJob.body).value("error", ""),
              "dataset_version_not_frozen");

    auto freezeRes = postJson("/v1/datasets/ds_algo_test/versions/" + v2Id + "/freeze", {});
    ASSERT_EQ(freezeRes.status, 200) << freezeRes.body;
    auto frozenJson = nlohmann::json::parse(freezeRes.body);
    EXPECT_EQ(frozenJson.value("status", ""), "frozen");
    EXPECT_EQ(frozenJson.value("sampleCount", 0), 4);
    EXPECT_FALSE(frozenJson.value("manifestSha256", "").empty());

    auto dsAfter = nlohmann::json::parse(getJson("/v1/datasets/ds_algo_test").body);
    EXPECT_EQ(dsAfter.value("latestVersion", 0), 2);
    EXPECT_EQ(dsAfter.value("sampleCount", 0), 4);

    auto jobRes = postJson("/v1/training-jobs",
                           {{"name", "bound job"},
                            {"experimentId", "exp-a"},
                            {"datasetId", "ds_algo_test"},
                            {"datasetVersionId", v2Id},
                            {"config", {{"epochs", 1}, {"inputSize", 8}, {"batchSize", 2}}}});
    ASSERT_EQ(jobRes.status, 201) << jobRes.body;
    auto jobJson = nlohmann::json::parse(jobRes.body);
    EXPECT_EQ(jobJson.value("datasetId", ""), "ds_algo_test");
    EXPECT_EQ(jobJson.value("datasetVersionId", ""), v2Id);
    EXPECT_EQ(jobJson.value("experimentId", ""), "exp-a");
    const std::string trainingJobId = jobJson.value("id", "");
    auto artifactsRes = getJson("/v1/training-jobs/" + trainingJobId + "/artifacts");
    ASSERT_EQ(artifactsRes.status, 200) << artifactsRes.body;
    auto artifactsJson = nlohmann::json::parse(artifactsRes.body);
    bool hasJobFile = false;
    for (const auto& a : artifactsJson["artifacts"]) {
        if (a.value("name", "") == "job.json") hasJobFile = true;
    }
    EXPECT_TRUE(hasJobFile) << artifactsRes.body;
    auto expsRes = getJson("/v1/training-experiments");
    ASSERT_EQ(expsRes.status, 200) << expsRes.body;
    auto expsJson = nlohmann::json::parse(expsRes.body);
    bool hasExpA = false;
    for (const auto& e : expsJson["experiments"]) {
        if (e.value("id", "") == "exp-a" && e.value("runCount", 0) >= 1) hasExpA = true;
    }
    EXPECT_TRUE(hasExpA) << expsRes.body;

    // Model versions, stage transitions and lineage.
    auto up1 = postJson("/v1/models",
                        {{"name", "algo-classifier"},
                         {"task", "classification"},
                         {"runtime", "libtorch"},
                         {"framework", "libtorch"},
                         {"device", "cpu"},
                         {"precision", "fp32"},
                         {"contentBase64", framedag_auth::base64Encode("weights-1")}});
    ASSERT_EQ(up1.status, 201) << up1.body;
    auto m1 = nlohmann::json::parse(up1.body);
    EXPECT_EQ(m1.value("familyId", ""), "algo-classifier");
    EXPECT_EQ(m1.value("versionSeq", 0), 1);
    EXPECT_EQ(m1.value("stage", ""), "production");
    const std::string m1Id = m1.value("id", "");

    auto up2 = postJson("/v1/models",
                        {{"name", "algo-classifier"},
                         {"task", "classification"},
                         {"runtime", "libtorch"},
                         {"framework", "libtorch"},
                         {"device", "cpu"},
                         {"precision", "fp32"},
                         {"contentBase64", framedag_auth::base64Encode("weights-2")}});
    ASSERT_EQ(up2.status, 201) << up2.body;
    auto m2 = nlohmann::json::parse(up2.body);
    EXPECT_EQ(m2.value("versionSeq", 0), 2);
    const std::string m2Id = m2.value("id", "");

    auto stageRes = postJson("/v1/models/" + m2Id + "/stage", {{"stage", "validated"}});
    ASSERT_EQ(stageRes.status, 200) << stageRes.body;
    EXPECT_EQ(nlohmann::json::parse(stageRes.body).value("stage", ""), "validated");
    auto promoteRes = postJson("/v1/models/" + m2Id + "/stage", {{"stage", "production"}});
    ASSERT_EQ(promoteRes.status, 200) << promoteRes.body;
    EXPECT_EQ(nlohmann::json::parse(promoteRes.body).value("stage", ""), "production");
    auto m1AfterPromote = nlohmann::json::parse(getJson("/v1/models/" + m1Id).body);
    EXPECT_EQ(m1AfterPromote.value("stage", ""), "validated");

    auto rollbackRes = postJson("/v1/models/" + m1Id + "/rollback", {{"reason", "test rollback"}});
    ASSERT_EQ(rollbackRes.status, 200) << rollbackRes.body;
    EXPECT_EQ(nlohmann::json::parse(rollbackRes.body).value("stage", ""), "production");
    auto m2AfterRollback = nlohmann::json::parse(getJson("/v1/models/" + m2Id).body);
    EXPECT_EQ(m2AfterRollback.value("stage", ""), "validated");

    auto lineageRes = getJson("/v1/models/" + m1Id + "/lineage");
    ASSERT_EQ(lineageRes.status, 200) << lineageRes.body;
    auto lineage = nlohmann::json::parse(lineageRes.body);
    EXPECT_EQ(lineage["model"].value("stage", ""), "production");
    ASSERT_EQ(lineage["versions"].size(), 2u);

    // Pipeline versions list/detail.
    nlohmann::json validDag = {
        {"nodes", nlohmann::json::array({
                      {{"id", "src"}, {"type", "source.test_pattern"}},
                      {{"id", "sink"}, {"type", "sink.whip_preview"}},
                  })},
        {"edges", nlohmann::json::array({{{"from", "src"}, {"to", "sink"}}})},
    };
    auto pipeCreate = postJson("/v1/pipelines",
                               {{"id", "pipe_versions_test"}, {"name", "Versions Pipe"},
                                {"dag", validDag}});
    ASSERT_EQ(pipeCreate.status, 201) << pipeCreate.body;
    auto pipeUpdate = putJson("/v1/pipelines/pipe_versions_test",
                              {{"name", "Versions Pipe"}, {"dag", validDag},
                               {"note", "second version"}});
    ASSERT_EQ(pipeUpdate.status, 200) << pipeUpdate.body;
    auto pipeVers = getJson("/v1/pipelines/pipe_versions_test/versions");
    ASSERT_EQ(pipeVers.status, 200) << pipeVers.body;
    auto pipeVersJson = nlohmann::json::parse(pipeVers.body);
    ASSERT_EQ(pipeVersJson["versions"].size(), 2u);
    const std::string pvId = pipeVersJson["versions"][0].value("id", "");
    auto pvDetail = getJson("/v1/pipelines/pipe_versions_test/versions/" + pvId);
    ASSERT_EQ(pvDetail.status, 200) << pvDetail.body;
    EXPECT_EQ(nlohmann::json::parse(pvDetail.body).value("version", 0), 2);

    // Evaluation API validation and no-worker failure path.
    auto badEval = postJson("/v1/evaluations",
                            {{"pipelineId", "pipe_versions_test"},
                             {"pipelineVersionId", "pv_missing"},
                             {"datasetId", "ds_algo_test"}});
    ASSERT_EQ(badEval.status, 400) << badEval.body;
    EXPECT_EQ(nlohmann::json::parse(badEval.body).value("error", ""),
              "pipeline_version_not_found");

    auto evalRes = postJson("/v1/evaluations",
                            {{"pipelineId", "pipe_versions_test"},
                             {"pipelineVersionId", pvId},
                             {"datasetId", "ds_algo_test"},
                             {"datasetVersionId", v2Id}});
    ASSERT_EQ(evalRes.status, 201) << evalRes.body;
    const std::string evalId = nlohmann::json::parse(evalRes.body).value("id", "");
    ASSERT_FALSE(evalId.empty());
    auto evalList = getJson("/v1/evaluations");
    ASSERT_EQ(evalList.status, 200) << evalList.body;
    EXPECT_GE(nlohmann::json::parse(evalList.body)["evaluations"].size(), 1u);

    nlohmann::json evalDoc;
    ASSERT_TRUE(pollFor(4s, [&] {
        auto r = getJson("/v1/evaluations/" + evalId);
        if (r.status != 200) return false;
        evalDoc = nlohmann::json::parse(r.body, nullptr, false);
        if (evalDoc.is_discarded()) return false;
        const std::string st = evalDoc.value("status", "");
        return st == "failed" || st == "succeeded" || st == "cancelled";
    }, 100ms)) << "evaluation did not finish";
    EXPECT_EQ(evalDoc.value("status", ""), "failed");
    EXPECT_EQ(evalDoc.value("error", ""), "no_worker_available");

    // Failed evaluation samples can be imported into a new dataset draft.
    ASSERT_TRUE(cp.store().upsertEvaluation({
        {"id", "eval_samples_test"},
        {"name", "samples test"},
        {"targetType", "pipeline_version"},
        {"targetId", pvId},
        {"pipelineId", "pipe_versions_test"},
        {"pipelineVersionId", pvId},
        {"datasetId", "ds_algo_test"},
        {"datasetVersionId", v2Id},
        {"status", "succeeded"},
        {"samples", nlohmann::json::array({
                        {{"sampleId", "s_0"},
                         {"label", "red"},
                         {"prediction", "blue"},
                         {"correct", false},
                         {"imagePath", hxPath}},
                    })},
        {"createdAt", 1700000000000LL},
    }));
    auto v3Res = postJson("/v1/datasets/ds_algo_test/versions",
                          {{"copyFromVersionId", v2Id}, {"note", "from eval"}});
    ASSERT_EQ(v3Res.status, 201) << v3Res.body;
    const std::string v3Id = nlohmann::json::parse(v3Res.body).value("id", "");
    auto evalImportRes = postJson(
        "/v1/datasets/ds_algo_test/versions/" + v3Id + "/import-events",
        {{"evaluationId", "eval_samples_test"},
         {"sampleIds", nlohmann::json::array({"s_0"})}});
    ASSERT_EQ(evalImportRes.status, 200) << evalImportRes.body;
    auto evalImportJson = nlohmann::json::parse(evalImportRes.body);
    EXPECT_EQ(evalImportJson.value("imported", 0), 1);
    EXPECT_EQ(evalImportJson["version"].value("sampleCount", 0), 5);
}

TEST(ControlPlaneIntegrationTest, CustomTrainingAlgorithmLifecycle) {
    TempDir tmpDir("framedag_cp_custom_algo");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.gb28181Enabled = false;
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");
    auto postJson = [&](const std::string& path, const nlohmann::json& body) {
        return httpCall(port, http::verb::post, path, body.dump(), token);
    };
    auto getJson = [&](const std::string& path) {
        return httpCall(port, http::verb::get, path, "", token);
    };

    const std::string source = R"PY(
import os
def train(dataset, config, ctx):
    steps = int(config.get("steps", 2))
    for i in range(1, steps + 1):
        ctx.report_progress(epoch=i, total_epochs=steps, train_loss=1.0 / i,
                            val_accuracy=i / steps)
        ctx.log(f"custom step {i}/{steps}")
    model_path = ctx.path("custom-model.txt")
    with open(model_path, "w", encoding="utf-8") as f:
        f.write("custom-model:" + str(steps))
    return {
        "metrics": {"valAccuracy": 1.0, "customMetric": 42, "steps": steps},
        "model": {
            "modelPath": model_path,
            "labels": dataset.get("labels", []),
            "inputSize": 8,
            "device": "cpu",
        },
    }
)PY";

    auto badAlg = postJson("/v1/training-algorithms",
                           {{"id", "bad-schema"}, {"name", "Bad"},
                            {"source", source},
                            {"configSchema", nlohmann::json::array({{{"key", "x"}, {"type", "unknown"}}})}});
    ASSERT_EQ(badAlg.status, 400) << badAlg.body;

    auto algRes = postJson(
        "/v1/training-algorithms",
        {{"id", "toy-linear"},
         {"name", "Toy Linear Trainer"},
         {"description", "test custom python algorithm"},
         {"task", "classification"},
         {"version", "v1"},
         {"source", source},
         {"configSchema",
          nlohmann::json::array({
              {{"key", "steps"}, {"label", "Steps"}, {"type", "int"}, {"default", 3},
               {"min", 1}, {"max", 100}},
          })}});
    ASSERT_EQ(algRes.status, 201) << algRes.body;
    auto algJson = nlohmann::json::parse(algRes.body);
    EXPECT_EQ(algJson.value("runtime", ""), "python_algorithm");
    EXPECT_EQ(algJson.value("framework", ""), "python");
    auto algList = getJson("/v1/training-algorithms");
    ASSERT_EQ(algList.status, 200) << algList.body;
    auto algListJson = nlohmann::json::parse(algList.body);
    EXPECT_GE(algListJson["algorithms"].size(), 1u);

    const std::string img = framedag_auth::base64Encode("fake-image-bytes");
    auto dsRes = postJson("/v1/datasets",
                          {{"id", "ds_custom_algo"},
                           {"name", "Custom Algo DS"},
                           {"labels", nlohmann::json::array({"red", "blue"})},
                           {"samples", nlohmann::json::array({
                                           {{"label", "red"}, {"imageBase64", img}},
                                           {{"label", "blue"}, {"imageBase64", img}},
                                       })}});
    ASSERT_EQ(dsRes.status, 201) << dsRes.body;
    const std::string v1Id =
        nlohmann::json::parse(dsRes.body).value("latestVersionId", "");
    ASSERT_FALSE(v1Id.empty());

    auto jobRes = postJson("/v1/training-jobs",
                           {{"name", "custom job"},
                            {"datasetId", "ds_custom_algo"},
                            {"datasetVersionId", v1Id},
                            {"algorithmId", "toy-linear"},
                            {"modelName", "custom-model"},
                            {"config", nlohmann::json::object()}});
    ASSERT_EQ(jobRes.status, 201) << jobRes.body;
    auto jobJson = nlohmann::json::parse(jobRes.body);
    EXPECT_EQ(jobJson.value("algorithmId", ""), "toy-linear");
    EXPECT_EQ(jobJson.value("trainerRuntime", ""), "python_algorithm");
    EXPECT_EQ(jobJson["config"].value("steps", 0), 3);
    const std::string jobId = jobJson.value("id", "");

    nlohmann::json finished;
    ASSERT_TRUE(pollFor(12s, [&] {
        auto r = getJson("/v1/training-jobs/" + jobId);
        if (r.status != 200) return false;
        finished = nlohmann::json::parse(r.body, nullptr, false);
        if (finished.is_discarded()) return false;
        const std::string st = finished.value("status", "");
        return st == "succeeded" || st == "failed" || st == "cancelled";
    }, 100ms)) << "custom training job did not finish";
    ASSERT_EQ(finished.value("status", ""), "succeeded") << finished.dump();
    const std::string modelId = finished.value("modelId", "");
    ASSERT_FALSE(modelId.empty());
    EXPECT_DOUBLE_EQ(finished["metrics"].value("customMetric", 0.0), 42.0);

    auto modelRes = getJson("/v1/models/" + modelId);
    ASSERT_EQ(modelRes.status, 200) << modelRes.body;
    auto modelJson = nlohmann::json::parse(modelRes.body);
    EXPECT_EQ(modelJson.value("runtime", ""), "python_algorithm");
    EXPECT_EQ(modelJson.value("framework", ""), "python");
    EXPECT_EQ(modelJson.value("task", ""), "classification");
    EXPECT_EQ(modelJson.value("stage", ""), "candidate");
    EXPECT_EQ(modelJson.value("trainingJobId", ""), jobId);
    EXPECT_EQ(modelJson["backendOptions"].value("algorithmId", ""), "toy-linear");

    auto lineages = getJson("/v1/models/" + modelId + "/lineage");
    ASSERT_EQ(lineages.status, 200) << lineages.body;
    auto lineageJson = nlohmann::json::parse(lineages.body);
    EXPECT_EQ(lineageJson["trainingJob"].value("algorithmId", ""), "toy-linear");
}

TEST(ControlPlaneIntegrationTest, MixedWorkerDeploymentRejected) {
    TempDir tmpDir("framedag_cp_mixed_worker");
    ASSERT_TRUE(tmpDir.valid());
    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();
    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    framedag_cp::WorkerRecord w1;
    w1.id = "worker-a";
    w1.host = "127.0.0.1";
    w1.grpcPort = 0;
    framedag_cp::WorkerRecord w2 = w1;
    w2.id = "worker-b";
    ASSERT_TRUE(cp.store().upsertWorker(w1));
    ASSERT_TRUE(cp.store().upsertWorker(w2));

    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto s1 = httpCall(port, http::verb::post, "/v1/streams",
                       nlohmann::json({{"id", "str_local_a"}, {"name", "local"},
                                       {"protocol", "file"}, {"uri", "/tmp/a.mp4"},
                                       {"workerId", "worker-a"}})
                           .dump(),
                       token);
    ASSERT_EQ(s1.status, 201) << s1.body;
    auto s2 = httpCall(
        port, http::verb::post, "/v1/streams",
        nlohmann::json({{"id", "str_fd_b"}, {"name", "fd"},
                        {"protocol", "framedag"}, {"workerId", "worker-b"},
                        {"source", {{"type", "framedag"},
                                    {"sessionId", "sess_x"},
                                    {"mediaStreamId", "sin_x"}}}})
            .dump(),
        token);
    ASSERT_EQ(s2.status, 201) << s2.body;

    auto dep = httpCall(
        port, http::verb::post, "/v1/deployments",
        nlohmann::json({{"pipelineId", "python-sandbox-demo"},
                        {"name", "mixed"},
                        {"autoStart", false},
                        {"inputs", nlohmann::json::array({
                                       {{"name", "local"}, {"streamId", "str_local_a"}},
                                       {{"name", "fd"}, {"streamId", "str_fd_b"}},
                                   })}})
            .dump(),
        token);
    ASSERT_EQ(dep.status, 409) << dep.body;
    EXPECT_EQ(nlohmann::json::parse(dep.body).value("error", ""), "mixed_worker_inputs");

    auto dep2 = httpCall(
        port, http::verb::post, "/v1/deployments",
        nlohmann::json({{"pipelineId", "python-sandbox-demo"},
                        {"name", "mismatch"},
                        {"autoStart", false},
                        {"workerId", "worker-b"},
                        {"streamId", "str_local_a"}})
            .dump(),
        token);
    ASSERT_EQ(dep2.status, 409) << dep2.body;
    EXPECT_EQ(nlohmann::json::parse(dep2.body).value("error", ""), "mixed_worker_inputs");

    // Mixed local + framedag inputs on the same worker are accepted.
    auto s3 = httpCall(
        port, http::verb::post, "/v1/streams",
        nlohmann::json({{"id", "str_fd_a"}, {"name", "fd-a"},
                        {"protocol", "framedag"}, {"workerId", "worker-a"},
                        {"source", {{"type", "framedag"},
                                    {"sessionId", "sess_x"},
                                    {"mediaStreamId", "sin_a"}}}})
            .dump(),
        token);
    ASSERT_EQ(s3.status, 201) << s3.body;
    auto depOk = httpCall(
        port, http::verb::post, "/v1/deployments",
        nlohmann::json({{"pipelineId", "python-sandbox-demo"},
                        {"name", "mixed-ok"},
                        {"autoStart", false},
                        {"inputs", nlohmann::json::array({
                                       {{"name", "local"}, {"streamId", "str_local_a"}},
                                       {{"name", "fd"}, {"streamId", "str_fd_a"}},
                                   })}})
            .dump(),
        token);
    ASSERT_EQ(depOk.status, 201) << depOk.body;
    EXPECT_EQ(nlohmann::json::parse(depOk.body)["inputs"].size(), 2u);
}

TEST(ControlPlaneIntegrationTest, PackRegistryAndMultiTaskTrainingLifecycle) {
    TempDir tmpDir("framedag_cp_pack_detect");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.gb28181Enabled = false;
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();

    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto postJson = [&](const std::string& path, const nlohmann::json& body,
                        std::chrono::seconds timeout = 15s) {
        return httpCall(port, http::verb::post, path, body.dump(), token, "", timeout);
    };
    auto getReq = [&](const std::string& path, std::chrono::seconds timeout = 10s) {
        return httpCall(port, http::verb::get, path, "", token, "", timeout);
    };
    auto patchJson = [&](const std::string& path, const nlohmann::json& body) {
        return httpCall(port, http::verb::patch, path, body.dump(), token);
    };
    auto deleteReq = [&](const std::string& path) {
        return httpCall(port, http::verb::delete_, path, "", token);
    };

    // Build a temporary multi-file Python detection pack on disk.
    const std::filesystem::path packDir = std::filesystem::path(tmpDir.string()) / "src_detect_pack";
    std::filesystem::create_directories(packDir / "src");
    auto writeText = [](const std::filesystem::path& p, const std::string& text) {
        std::ofstream ofs(p);
        ASSERT_TRUE(ofs.good()) << p;
        ofs << text;
    };

    const nlohmann::json manifest = {
        {"schema", "framedag.pack"},
        {"id", "test.detect-pack"},
        {"name", "Test Detection Pack"},
        {"version", "0.1.0"},
        {"description", "Multi-file detection pack for integration testing"},
        {"license", "Apache-2.0"},
        {"runtimeEnv", {{"python", {{"requirements", "requirements.txt"}}}}},
        {"recipes",
         nlohmann::json::array({{
             {"id", "detect_demo"},
             {"name", "Demo Detector"},
             {"task", "detection"},
             {"datasetFormats", nlohmann::json::array({"yolo"})},
             {"entry", "src/train.py:train"},
             {"runtime", "python_pack"},
             {"framework", "python"},
             {"primaryMetric",
              {{"key", "val_mAP50"}, {"label", "mAP@50"}, {"direction", "max"}}},
             {"configSchema",
              nlohmann::json::array({
                  {{"key", "epochs"}, {"label", "Epochs"}, {"type", "int"}, {"default", 2},
                   {"min", 1}, {"max", 20}},
              })},
             {"exporters", nlohmann::json::array({"bundle_export"})},
         }})},
        {"exporters",
         nlohmann::json::array({{
             {"id", "bundle_export"},
             {"name", "Bundle Exporter"},
             {"fromFormat", "json"},
             {"toFormat", "bundle"},
             {"entry", "src/export.py:export"},
             {"emitsContract", true},
         }})},
    };
    writeText(packDir / "framedag-pack.json", manifest.dump(2));
    writeText(packDir / "requirements.txt", "# Offline-safe empty requirements\n");
    writeText(packDir / "src" / "helpers.py", R"PY(
def count_boxes(samples):
    total = 0
    for s in samples:
        total += len(s.get("annotations") or [])
    return total
)PY");
    writeText(packDir / "src" / "train.py", R"PY(
import json
import helpers
from framedag_sdk.training import DatasetView, build_model_result

def train(dataset, config, ctx):
    ds = DatasetView.from_dict(dataset)
    epochs = int(config.get("epochs", 2))
    box_count = helpers.count_boxes(dataset.get("samples", []))
    for ep in range(1, epochs + 1):
        loss = round(1.0 / (ep + 0.5), 4)
        map50 = round(0.5 + 0.2 * ep / max(1, epochs), 4)
        ctx.log_metrics(epoch=ep, totalEpochs=epochs, train_loss=loss, val_mAP50=map50)
        ctx.log(f"epoch {ep}/{epochs} loss={loss} mAP50={map50}")
    model_path = ctx.path("detector.json")
    with open(model_path, "w", encoding="utf-8") as handle:
        json.dump({
            "task": "detection",
            "labels": list(ds.labels),
            "sampleCount": len(ds.samples),
            "boxCount": box_count,
        }, handle, indent=2)
    ctx.save_checkpoint(model_path, epoch=epochs, metrics=dict(ctx.metrics), is_best=True)
    return build_model_result(
        model_path=model_path,
        task="detection",
        labels=list(ds.labels),
        metrics=dict(ctx.metrics),
        format="json",
        input_shapes=[[1, 3, 64, 64]],
        output_shapes=[[1, max(1, len(ds.labels)) + 4]],
    )
)PY");
    writeText(packDir / "src" / "export.py", R"PY(
import json
from pathlib import Path

def export(model, dataset, config, ctx):
    out_path = Path(ctx.path("exported.bundle"))
    out_path.write_text(json.dumps({
        "task": model.get("task"),
        "labels": model.get("labels", []),
        "source": Path(model["modelPath"]).name,
    }), encoding="utf-8")
    return {
        "path": str(out_path),
        "format": "bundle",
        "precision": "fp32",
        "preprocessContract": {
            "colorSpace": "RGB",
            "resizeMode": "letterbox",
            "inputSize": [64, 64],
            "normalize": {"scale": 1.0 / 255.0, "mean": [0.0, 0.0, 0.0], "std": [1.0, 1.0, 1.0]},
        },
    }
)PY");

    // 1. Install pack with uv env sync.
    auto installRes = postJson(
        "/v1/packs/install",
        {{"localPath", packDir.string()}, {"syncEnv", true}},
        30s);
    ASSERT_EQ(installRes.status, 201) << installRes.body;
    auto packJson = nlohmann::json::parse(installRes.body);
    EXPECT_EQ(packJson.value("id", ""), "test.detect-pack");
    EXPECT_EQ(packJson.value("envStatus", ""), "ready") << installRes.body;
    EXPECT_FALSE(packJson.value("envHash", "").empty());
    EXPECT_FALSE(packJson.value("envPython", "").empty());

    // 2. Verify listing and recipe discovery.
    auto packsList = getReq("/v1/packs");
    ASSERT_EQ(packsList.status, 200) << packsList.body;
    const auto packsListJson = nlohmann::json::parse(packsList.body);
    bool foundPack = false;
    for (const auto& p : packsListJson["packs"]) {
        if (p.value("id", "") == "test.detect-pack") foundPack = true;
    }
    EXPECT_TRUE(foundPack);

    auto recipesRes = getReq("/v1/packs/recipes");
    ASSERT_EQ(recipesRes.status, 200) << recipesRes.body;
    const auto recipesJson = nlohmann::json::parse(recipesRes.body);
    nlohmann::json detectRecipe;
    for (const auto& r : recipesJson["recipes"]) {
        if (r.value("packId", "") == "test.detect-pack" &&
            r.value("id", "") == "detect_demo") {
            detectRecipe = r;
            break;
        }
    }
    ASSERT_FALSE(detectRecipe.is_null()) << recipesRes.body;
    EXPECT_EQ(detectRecipe.value("task", ""), "detection");
    ASSERT_EQ(detectRecipe["exporterDetails"].size(), 1u);

    // 3. Import a minimal valid YOLO ZIP archive.
    static const uint8_t kTinyPng[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
        0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00, 0x0c, 0x49, 0x44, 0x41, 0x54, 0x78,
        0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0xc9, 0xfe, 0x92,
        0xef, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    framedag_core::ZipWriter zw;
    zw.addText("data.yaml", "names:\n  - person\n  - helmet\n");
    zw.addFile("images/train/img1.png", kTinyPng, sizeof(kTinyPng));
    zw.addText("labels/train/img1.txt", "0 0.5 0.5 0.4 0.4\n");
    zw.addFile("images/val/img2.png", kTinyPng, sizeof(kTinyPng));
    zw.addText("labels/val/img2.txt", "1 0.3 0.4 0.2 0.2\n");
    const auto zipBytes = zw.finalize();
    ASSERT_FALSE(zipBytes.empty());
    const std::string zipB64 = framedag_auth::base64Encode(
        std::string_view(reinterpret_cast<const char*>(zipBytes.data()), zipBytes.size()));

    auto importRes = postJson(
        "/v1/datasets/import-archive",
        {{"name", "YOLO Detect DS"}, {"archiveBase64", zipB64}},
        15s);
    ASSERT_EQ(importRes.status, 201) << importRes.body;
    auto importJson = nlohmann::json::parse(importRes.body);
    const std::string dsId = importJson.value("id", "");
    const std::string verId = importJson.value("latestVersionId", "");
    ASSERT_FALSE(dsId.empty());
    ASSERT_FALSE(verId.empty());
    EXPECT_EQ(importJson.value("task", ""), "detection");
    EXPECT_EQ(importJson["labels"], nlohmann::json::array({"person", "helmet"}));
    EXPECT_EQ(importJson["stats"].value("total", 0), 2);
    EXPECT_EQ(importJson["stats"].value("annotationCount", 0), 2);

    // 4. Verify authenticated sample image preview returns PNG bytes.
    auto verRes = getReq("/v1/datasets/" + dsId + "/versions/" + verId);
    ASSERT_EQ(verRes.status, 200) << verRes.body;
    auto verJson = nlohmann::json::parse(verRes.body);
    ASSERT_EQ(verJson["samples"].size(), 2u);
    const std::string sampleId = verJson["samples"][0].value("id", "");
    ASSERT_FALSE(sampleId.empty());
    auto imgRes = getReq("/v1/datasets/" + dsId + "/versions/" + verId + "/samples/" + sampleId + "/image");
    ASSERT_EQ(imgRes.status, 200);
    ASSERT_GE(imgRes.body.size(), 8u);
    EXPECT_EQ(static_cast<unsigned char>(imgRes.body[0]), 0x89u);
    EXPECT_EQ(imgRes.body.substr(1, 3), "PNG");

    // 5. Launch pack-recipe detection training job.
    auto jobRes = postJson("/v1/training-jobs",
                           {{"name", "detect job"},
                            {"datasetId", dsId},
                            {"datasetVersionId", verId},
                            {"packId", "test.detect-pack"},
                            {"recipeId", "detect_demo"},
                            {"config", {{"epochs", 2}}}});
    ASSERT_EQ(jobRes.status, 201) << jobRes.body;
    auto jobJson = nlohmann::json::parse(jobRes.body);
    EXPECT_EQ(jobJson.value("task", ""), "detection");
    EXPECT_EQ(jobJson.value("packId", ""), "test.detect-pack");
    EXPECT_EQ(jobJson.value("recipeId", ""), "detect_demo");
    const std::string jobId = jobJson.value("id", "");

    nlohmann::json finished;
    ASSERT_TRUE(pollFor(20s, [&] {
        auto r = getReq("/v1/training-jobs/" + jobId);
        if (r.status != 200) return false;
        finished = nlohmann::json::parse(r.body, nullptr, false);
        if (finished.is_discarded()) return false;
        const std::string st = finished.value("status", "");
        return st == "succeeded" || st == "failed" || st == "cancelled";
    }, 100ms)) << "pack detection training job did not finish";
    ASSERT_EQ(finished.value("status", ""), "succeeded") << finished.dump();
    EXPECT_GE(finished["checkpoints"].size(), 1u);
    const std::string modelId = finished.value("modelId", "");
    ASSERT_FALSE(modelId.empty());

    // 6. Verify metrics history curve endpoint.
    auto histRes = getReq("/v1/training-jobs/" + jobId + "/metrics-history");
    ASSERT_EQ(histRes.status, 200) << histRes.body;
    auto histJson = nlohmann::json::parse(histRes.body);
    ASSERT_GE(histJson["history"].size(), 2u);
    EXPECT_TRUE(histJson["history"][0]["metrics"].contains("val_mAP50"));

    // 7. Verify model metadata, multi-format artifacts, and preprocessContract.
    auto modelRes = getReq("/v1/models/" + modelId);
    ASSERT_EQ(modelRes.status, 200) << modelRes.body;
    auto modelJson = nlohmann::json::parse(modelRes.body);
    EXPECT_EQ(modelJson.value("task", ""), "detection");
    EXPECT_EQ(modelJson.value("packId", ""), "test.detect-pack");
    EXPECT_EQ(modelJson.value("recipeId", ""), "detect_demo");
    ASSERT_GE(modelJson["artifacts"].size(), 2u);
    EXPECT_EQ(modelJson["preprocessContract"].value("colorSpace", ""), "RGB");

    // 8. Disable/enable toggle and delete pack.
    auto disableRes = patchJson("/v1/packs/test.detect-pack", {{"enabled", false}});
    ASSERT_EQ(disableRes.status, 200) << disableRes.body;
    EXPECT_FALSE(nlohmann::json::parse(disableRes.body).value("enabled", true));
    auto recipesAfterDisable = getReq("/v1/packs/recipes");
    ASSERT_EQ(recipesAfterDisable.status, 200);
    const auto recipesAfterDisableJson = nlohmann::json::parse(recipesAfterDisable.body);
    for (const auto& r : recipesAfterDisableJson["recipes"]) {
        EXPECT_NE(r.value("packId", ""), "test.detect-pack");
    }
    auto enableRes = patchJson("/v1/packs/test.detect-pack", {{"enabled", true}});
    ASSERT_EQ(enableRes.status, 200) << enableRes.body;
    EXPECT_TRUE(nlohmann::json::parse(enableRes.body).value("enabled", false));

    auto delRes = deleteReq("/v1/packs/test.detect-pack");
    ASSERT_EQ(delRes.status, 200) << delRes.body;
    EXPECT_TRUE(nlohmann::json::parse(delRes.body).value("ok", false));
}

TEST(ControlPlaneIntegrationTest, PackFirstClassOperatorTrainToInferenceDebugLoop) {
    TempDir tmpDir("framedag_cp_pack_infer_e2e");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.gb28181Enabled = false;
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t httpPort = cp.boundHttpPort();
    const uint16_t grpcPort = cp.boundGrpcPort();

    framedag_engine::WorkerConfig wcfg;
    wcfg.workerId = "test-worker-pack-infer";
    wcfg.grpcIp = "127.0.0.1";
    wcfg.grpcPort = 0;
    wcfg.pluginDir = FRAMEDAG_PLUGINS_DIR;
    wcfg.controlPlaneAddress = "127.0.0.1:" + std::to_string(grpcPort);
    std::unique_ptr<grpc::Server> wserver;
    framedag_engine::WorkerService wsvc(wcfg);
    std::vector<std::string> werr;
    ScopeExit workerGuard([&] {
        wsvc.shutdown();
        if (wserver) wserver->Shutdown();
    });
    ASSERT_TRUE(wsvc.init(werr)) << (werr.empty() ? "" : werr.front());

    int workerPort = 0;
    grpc::ServerBuilder wb;
    wb.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    wb.SetMaxSendMessageSize(64 * 1024 * 1024);
    wb.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &workerPort);
    wb.RegisterService(&wsvc);
    wserver = wb.BuildAndStart();
    ASSERT_NE(wserver, nullptr);
    wsvc.startHeartbeatLoop(static_cast<uint16_t>(workerPort));
    ASSERT_TRUE(pollFor(5s, [&] { return !cp.store().listWorkers().empty(); }, 50ms));

    auto login = httpCall(httpPort, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto postJson = [&](const std::string& path, const nlohmann::json& body,
                        std::chrono::seconds timeout = 30s) {
        return httpCall(httpPort, http::verb::post, path, body.dump(), token, "", timeout);
    };
    auto getReq = [&](const std::string& path, std::chrono::seconds timeout = 15s) {
        return httpCall(httpPort, http::verb::get, path, "", token, "", timeout);
    };

    const std::filesystem::path packDir = std::filesystem::path(tmpDir.string()) / "e2e_det_pack";
    std::filesystem::create_directories(packDir / "src");
    auto writeText = [](const std::filesystem::path& p, const std::string& text) {
        std::ofstream ofs(p);
        ASSERT_TRUE(ofs.good()) << p;
        ofs << text;
    };

    const nlohmann::json manifest = {
        {"schema", "framedag.pack"},
        {"id", "test.e2e-infer-pack"},
        {"name", "E2E Train-to-Infer Pack"},
        {"version", "0.1.0"},
        {"description", "Full train to BaseOperator inference debug loop pack"},
        {"license", "Apache-2.0"},
        {"runtimeEnv", {{"python", {{"requirements", "requirements.txt"},
                                    {"systemSitePackages", true}}}}},
        {"recipes",
         nlohmann::json::array({{
             {"id", "det_recipe"},
             {"name", "Demo Detector Recipe"},
             {"task", "detection"},
             {"datasetFormats", nlohmann::json::array({"yolo"})},
             {"entry", "src/train.py:train"},
             {"runtime", "python_pack"},
             {"framework", "python"},
             {"exporters", nlohmann::json::array({"bundle_export"})},
         }})},
        {"exporters",
         nlohmann::json::array({{
             {"id", "bundle_export"},
             {"name", "Bundle Exporter"},
             {"fromFormat", "json"},
             {"toFormat", "bundle"},
             {"entry", "src/export.py:export"},
             {"emitsContract", true},
         }})},
        {"operators",
         nlohmann::json::array({{
             {"id", "demo_e2e_detect_py"},
             {"entry", "src/infer.py:DemoDetector"},
             {"name", "Demo E2E Detector"},
             {"description", "First-class pack detector operator"},
             {"category", "ai_infer"},
             {"task", "detection"},
             {"params",
              nlohmann::json::array({
                  {{"name", "model_id"}, {"type", "ModelRef"}, {"label", "Model"},
                   {"task", "detection"}, {"packId", "test.e2e-infer-pack"}, {"required", true}},
                  {{"name", "conf"}, {"type", "Float"}, {"label", "Confidence"},
                   {"default", 0.35}, {"min", 0.05}, {"max", 0.95}, {"hotPatch", true}},
              })},
             {"modelBinding",
              {{"runtime", "python"},
               {"framework", "python"},
               {"inputs",
                {{"model_path", "$artifact.bundle"},
                 {"preprocess_contract", "$preprocessContract"},
                 {"labels", "$labels"}}}}},
         }})},
    };
    writeText(packDir / "framedag-pack.json", manifest.dump(2));
    writeText(packDir / "requirements.txt", "# empty\n");
    writeText(packDir / "src" / "common.py", R"PY(
DEFAULT_BOX = [0.5, 0.5, 0.4, 0.4]
)PY");
    writeText(packDir / "src" / "train.py", R"PY(
import json
from framedag_sdk.training import DatasetView, build_model_result

def train(dataset, config, ctx):
    ds = DatasetView.from_dict(dataset)
    ctx.log_metrics(epoch=1, totalEpochs=1, train_loss=0.25, val_mAP50=0.82)
    out = ctx.path("model.json")
    with open(out, "w", encoding="utf-8") as f:
        json.dump({"labels": list(ds.labels), "task": "detection"}, f)
    return build_model_result(
        model_path=out,
        task="detection",
        labels=list(ds.labels),
        metrics=dict(ctx.metrics),
        format="json",
    )
)PY");
    writeText(packDir / "src" / "export.py", R"PY(
import json
from pathlib import Path
import common

def export(model, dataset, config, ctx):
    out_path = Path(ctx.path("detector.bundle"))
    labels = list(model.get("labels") or ["object"])
    priors = {lbl: common.DEFAULT_BOX for lbl in labels}
    out_path.write_text(json.dumps({"labels": labels, "priors": priors}), encoding="utf-8")
    return {
        "path": str(out_path),
        "format": "bundle",
        "precision": "fp32",
        "preprocessContract": {
            "colorSpace": "RGB",
            "resizeMode": "letterbox",
            "inputSize": [64, 64],
        },
    }
)PY");
    writeText(packDir / "src" / "infer.py", R"PY(
import json
from pathlib import Path
from framedag_sdk import BaseOperator, FrameView, ModelRef, OperatorContext, Param, operator, with_image

@operator("demo_e2e_detect_py", display_name="Demo E2E Detector", category="ai_infer", task="detection")
class DemoDetector(BaseOperator):
    model_id: ModelRef = Param(type="ModelRef", task="detection", pack_id="test.e2e-infer-pack", required=True)
    conf: float = Param(type="Float", default=0.35, min=0.05, max=0.95, hot_patch=True)

    def __init__(self):
        super().__init__()
        self._labels = []
        self._priors = {}
        self._color_space = ""
        self._loaded = False

    def setup(self, ctx: OperatorContext) -> None:
        self._color_space = str(ctx.preprocess_contract.get("colorSpace", ""))
        self._labels = list(ctx.model_labels)
        bundle = ctx.artifact_path("bundle") or ctx.model_path
        if bundle and Path(bundle).is_file():
            data = json.loads(Path(bundle).read_text(encoding="utf-8"))
            self._labels = list(data.get("labels") or self._labels)
            self._priors = dict(data.get("priors") or {})
            self._loaded = True

    def process(self, frame: FrameView):
        h, w = frame.array.shape[:2]
        dets = []
        for idx, lbl in enumerate(self._labels):
            box = self._priors.get(lbl)
            if isinstance(box, list) and len(box) == 4:
                cx, cy, bw, bh = box
                dets.append({
                    "class_id": idx,
                    "label": lbl,
                    "score": round(max(float(self.conf), 0.75), 3),
                    "bbox": [round((cx - bw / 2) * w, 1), round((cy - bh / 2) * h, 1), round(bw * w, 1), round(bh * h, 1)],
                })
        ann = dict(frame.annotations) if isinstance(frame.annotations, dict) else {}
        ann["detections"] = dets
        ann["bundle_loaded"] = self._loaded
        ann["preprocess_color_space"] = self._color_space
        return with_image(ann, frame.array, "BGR8")
)PY");

    // 1. Install pack.
    auto installRes = postJson("/v1/packs/install",
                               {{"localPath", packDir.string()}, {"syncEnv", true}}, 30s);
    ASSERT_EQ(installRes.status, 201) << installRes.body;

    // 2. Verify GET /v1/operators exposes demo_e2e_detect_py as a first-class pack operator.
    auto opsRes = getReq("/v1/operators");
    ASSERT_EQ(opsRes.status, 200) << opsRes.body;
    const auto opsJson = nlohmann::json::parse(opsRes.body);
    nlohmann::json foundOp;
    for (const auto& op : opsJson["operators"]) {
        if (op.value("typeId", "") == "demo_e2e_detect_py") {
            foundOp = op;
            break;
        }
    }
    ASSERT_FALSE(foundOp.is_null()) << opsRes.body;
    EXPECT_EQ(foundOp.value("packId", ""), "test.e2e-infer-pack");
    EXPECT_EQ(foundOp.value("task", ""), "detection");
    EXPECT_EQ(foundOp.value("category", ""), "ai_infer");
    bool foundModelSelect = false;
    for (const auto& port : foundOp["inputPorts"]) {
        if (port.value("name", "") == "model_id") {
            foundModelSelect =
                port.contains("ui") && port["ui"].value("widget", "") == "model_select";
        }
    }
    EXPECT_TRUE(foundModelSelect) << foundOp.dump();

    // 3. Import YOLO dataset ZIP and train a model.
    static const uint8_t kTinyPng[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
        0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00, 0x0c, 0x49, 0x44, 0x41, 0x54, 0x78,
        0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0x00, 0x00, 0x03, 0x01, 0x01, 0x00, 0xc9, 0xfe, 0x92,
        0xef, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    framedag_core::ZipWriter zw;
    zw.addText("data.yaml", "names:\n  - helmet\n");
    zw.addFile("images/train/img1.png", kTinyPng, sizeof(kTinyPng));
    zw.addText("labels/train/img1.txt", "0 0.5 0.5 0.4 0.4\n");
    const auto zipBytes = zw.finalize();
    const std::string zipB64 = framedag_auth::base64Encode(
        std::string_view(reinterpret_cast<const char*>(zipBytes.data()), zipBytes.size()));
    auto importRes = postJson("/v1/datasets/import-archive",
                              {{"name", "E2E Infer DS"}, {"archiveBase64", zipB64}}, 15s);
    ASSERT_EQ(importRes.status, 201) << importRes.body;
    const auto importJson = nlohmann::json::parse(importRes.body);
    const std::string dsId = importJson.value("id", "");
    const std::string verId = importJson.value("latestVersionId", "");

    auto jobRes = postJson("/v1/training-jobs",
                           {{"name", "e2e det job"},
                            {"datasetId", dsId},
                            {"datasetVersionId", verId},
                            {"packId", "test.e2e-infer-pack"},
                            {"recipeId", "det_recipe"},
                            {"config", {{"epochs", 1}}}});
    ASSERT_EQ(jobRes.status, 201) << jobRes.body;
    const std::string jobId = nlohmann::json::parse(jobRes.body).value("id", "");
    nlohmann::json finished;
    ASSERT_TRUE(pollFor(20s, [&] {
        auto r = getReq("/v1/training-jobs/" + jobId);
        if (r.status != 200) return false;
        finished = nlohmann::json::parse(r.body, nullptr, false);
        if (finished.is_discarded()) return false;
        const std::string st = finished.value("status", "");
        return st == "succeeded" || st == "failed" || st == "cancelled";
    }, 100ms)) << "training job timed out";
    ASSERT_EQ(finished.value("status", ""), "succeeded") << finished.dump();
    const std::string modelId = finished.value("modelId", "");
    ASSERT_FALSE(modelId.empty());

    // 4. Create pipeline referencing demo_e2e_detect_py directly.
    const nlohmann::json dag = {
        {"version", "1"},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"},
              {"type", "source.test_pattern"},
              {"inputs", {{"width", 160}, {"height", 120}}}},
             {{"id", "det"},
              {"type", "demo_e2e_detect_py"},
              {"inputs", {{"model_id", modelId}, {"conf", 0.4}}}},
             {{"id", "sink"},
              {"type", "sink.event"},
              {"inputs", nlohmann::json::object()}},
         })},
        {"edges",
         nlohmann::json::array({
             {{"from", "src:frame"}, {"to", "det:frame"}},
             {{"from", "det:frame"}, {"to", "sink:frame"}},
         })},
    };
    auto pipeRes = postJson("/v1/pipelines",
                            {{"id", "e2e-pack-infer"},
                             {"name", "E2E Pack Infer"},
                             {"dag", dag}});
    ASSERT_EQ(pipeRes.status, 201) << pipeRes.body;

    // 5. Execute debug-frame and verify logical nodeType restoration + bundle/contract injection.
    auto dbgRes = postJson("/v1/pipelines/e2e-pack-infer/debug-frame",
                           {{"workerId", "test-worker-pack-infer"}}, 30s);
    ASSERT_EQ(dbgRes.status, 200) << dbgRes.body;
    const auto dbgJson = nlohmann::json::parse(dbgRes.body);
    ASSERT_TRUE(dbgJson.value("ok", false)) << dbgRes.body;
    nlohmann::json detNode;
    for (const auto& n : dbgJson["nodes"]) {
        if (n.value("nodeId", "") == "det") {
            detNode = n;
            break;
        }
    }
    ASSERT_FALSE(detNode.is_null()) << dbgRes.body;
    EXPECT_EQ(detNode.value("nodeType", ""), "demo_e2e_detect_py");
    EXPECT_FALSE(detNode.value("previewJpegBase64", "").empty());
    ASSERT_TRUE(detNode.contains("annotations"));
    const auto& ann = detNode["annotations"];
    EXPECT_TRUE(ann.value("bundle_loaded", false)) << ann.dump();
    EXPECT_EQ(ann.value("preprocess_color_space", ""), "RGB") << ann.dump();
    ASSERT_TRUE(ann.contains("detections") && ann["detections"].is_array());
    ASSERT_GE(ann["detections"].size(), 1u) << ann.dump();
    EXPECT_EQ(ann["detections"][0].value("label", ""), "helmet");
}

TEST(ControlPlaneIntegrationTest, MultiBackendExecutionProfileRoutingAndDebugCache) {
    TempDir tmpDir("framedag_cp_m3_routing");
    ASSERT_TRUE(tmpDir.valid());

    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.gb28181Enabled = false;
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t httpPort = cp.boundHttpPort();
    const uint16_t grpcPort = cp.boundGrpcPort();

    framedag_engine::WorkerConfig wcfg;
    wcfg.workerId = "test-worker-m3-routing";
    wcfg.grpcIp = "127.0.0.1";
    wcfg.grpcPort = 0;
    wcfg.pluginDir = FRAMEDAG_PLUGINS_DIR;
    wcfg.controlPlaneAddress = "127.0.0.1:" + std::to_string(grpcPort);
    std::unique_ptr<grpc::Server> wserver;
    framedag_engine::WorkerService wsvc(wcfg);
    std::vector<std::string> werr;
    ScopeExit workerGuard([&] {
        wsvc.shutdown();
        if (wserver) wserver->Shutdown();
    });
    ASSERT_TRUE(wsvc.init(werr)) << (werr.empty() ? "" : werr.front());

    int workerPort = 0;
    grpc::ServerBuilder wb;
    wb.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    wb.SetMaxSendMessageSize(64 * 1024 * 1024);
    wb.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &workerPort);
    wb.RegisterService(&wsvc);
    wserver = wb.BuildAndStart();
    ASSERT_NE(wserver, nullptr);
    wsvc.startHeartbeatLoop(static_cast<uint16_t>(workerPort));
    ASSERT_TRUE(pollFor(5s, [&] { return !cp.store().listWorkers().empty(); }, 50ms));

    auto login = httpCall(httpPort, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "test-password-123"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    auto postJson = [&](const std::string& path, const nlohmann::json& body,
                        std::chrono::seconds timeout = 30s) {
        return httpCall(httpPort, http::verb::post, path, body.dump(), token, "", timeout);
    };
    auto getReq = [&](const std::string& path) {
        return httpCall(httpPort, http::verb::get, path, "", token);
    };

    // Pack declaring a single logical operator backed by both native_plugin (image.grayscale)
    // and Python fallback (src/infer.py:DualFallbackOp).
    const std::filesystem::path packDir = std::filesystem::path(tmpDir.string()) / "dual_backend_pack";
    std::filesystem::create_directories(packDir / "src");
    auto writeText = [](const std::filesystem::path& p, const std::string& text) {
        std::ofstream ofs(p);
        ASSERT_TRUE(ofs.good()) << p;
        ofs << text;
    };

    const nlohmann::json manifest = {
        {"schema", "framedag.pack"},
        {"id", "test.dual-backend"},
        {"name", "Dual Backend Routing Pack"},
        {"version", "0.1.0"},
        {"description", "Tests multi-backend executionProfile routing"},
        {"license", "Apache-2.0"},
        {"operators",
         nlohmann::json::array({{
             {"id", "dual_preprocess_op"},
             {"name", "Dual Preprocess"},
             {"description", "Routes to native grayscale or Python fallback"},
             {"category", "ai_infer"},
             {"implementations",
              nlohmann::json::array({
                  {{"backend", "cpp_native"},
                   {"kind", "native_plugin"},
                   {"symbol", "image.grayscale"},
                   {"profiles", nlohmann::json::array({"auto_best"})},
                   {"priority", 90}},
                  {{"backend", "python"},
                   {"kind", "python"},
                   {"entry", "src/infer.py:DualFallbackOp"},
                   {"profiles", nlohmann::json::array({"python_debug", "python"})},
                   {"priority", 40}},
              })},
         }})},
    };
    writeText(packDir / "framedag-pack.json", manifest.dump(2));
    writeText(packDir / "src" / "infer.py", R"PY(
from framedag_sdk import BaseOperator, FrameView, operator, with_image

@operator("dual_preprocess_op", display_name="Dual Preprocess", category="ai_infer")
class DualFallbackOp(BaseOperator):
    def process(self, frame: FrameView):
        ann = dict(frame.annotations) if isinstance(frame.annotations, dict) else {}
        ann["used_python_fallback"] = True
        return with_image(ann, frame.array, "BGR8")
)PY");

    auto installRes = postJson("/v1/packs/install",
                               {{"localPath", packDir.string()}, {"syncEnv", false}}, 15s);
    ASSERT_EQ(installRes.status, 201) << installRes.body;

    // GET /v1/operators must expose executionProfiles and the dual-backend operator.
    auto opsRes = getReq("/v1/operators");
    ASSERT_EQ(opsRes.status, 200) << opsRes.body;
    const auto opsJson = nlohmann::json::parse(opsRes.body);
    EXPECT_TRUE(opsJson.contains("executionProfiles") && opsJson["executionProfiles"].is_array());
    bool foundDual = false;
    for (const auto& op : opsJson["operators"]) {
        if (op.value("typeId", "") == "dual_preprocess_op") {
            foundDual = op.contains("implementations") && op["implementations"].size() == 2u;
        }
    }
    EXPECT_TRUE(foundDual) << opsRes.body;

    auto makeDag = [](double minScore) {
        return nlohmann::json{
            {"version", "1"},
            {"nodes",
             nlohmann::json::array({
                 {{"id", "src"}, {"type", "source.test_pattern"},
                  {"inputs", {{"width", 64}, {"height", 48}}}},
                 {{"id", "op"}, {"type", "dual_preprocess_op"},
                  {"inputs", nlohmann::json::object()}},
                 {{"id", "filt"}, {"type", "vision.filter_detections"},
                  {"inputs", {{"min_score", minScore}}}},
                 {{"id", "sink"}, {"type", "sink.event"},
                  {"inputs", nlohmann::json::object()}},
             })},
            {"edges",
             nlohmann::json::array({
                 {{"from", "src:frame"}, {"to", "op:frame"}},
                 {{"from", "op:frame"}, {"to", "filt:frame"}},
                 {{"from", "filt:frame"}, {"to", "sink:frame"}},
             })},
        };
    };

    auto pipeRes = postJson("/v1/pipelines",
                            {{"id", "m3-dual-pipe"},
                             {"name", "M3 Dual Pipe"},
                             {"dag", makeDag(0.3)}});
    ASSERT_EQ(pipeRes.status, 201) << pipeRes.body;

    // 1. auto_best -> routes to native image.grayscale
    auto dbgAuto1 = postJson("/v1/pipelines/m3-dual-pipe/debug-frame",
                             {{"workerId", "test-worker-m3-routing"},
                              {"executionProfile", "auto_best"},
                              {"dag", makeDag(0.3)}}, 30s);
    ASSERT_EQ(dbgAuto1.status, 200) << dbgAuto1.body;
    const auto autoJson1 = nlohmann::json::parse(dbgAuto1.body);
    ASSERT_TRUE(autoJson1.value("ok", false));
    ASSERT_EQ(autoJson1["resolvedRoutes"].size(), 1u);
    EXPECT_EQ(autoJson1["resolvedRoutes"][0].value("logicalType", ""), "dual_preprocess_op");
    EXPECT_EQ(autoJson1["resolvedRoutes"][0].value("resolvedType", ""), "image.grayscale");
    EXPECT_EQ(autoJson1["resolvedRoutes"][0].value("backend", ""), "cpp_native");

    // 2. Second debug-frame with changed downstream min_score -> upstream 'op' hits cache
    auto dbgAuto2 = postJson("/v1/pipelines/m3-dual-pipe/debug-frame",
                             {{"workerId", "test-worker-m3-routing"},
                              {"executionProfile", "auto_best"},
                              {"dag", makeDag(0.8)}}, 30s);
    ASSERT_EQ(dbgAuto2.status, 200) << dbgAuto2.body;
    const auto autoJson2 = nlohmann::json::parse(dbgAuto2.body);
    ASSERT_TRUE(autoJson2.value("ok", false));
    EXPECT_GE(autoJson2.value("cacheHits", 0), 1) << dbgAuto2.body;
    bool opCached = false;
    bool filtCached = true;
    for (const auto& n : autoJson2["nodes"]) {
        if (n.value("nodeId", "") == "op") opCached = n.value("cached", false);
        if (n.value("nodeId", "") == "filt") filtCached = n.value("cached", false);
    }
    EXPECT_TRUE(opCached) << dbgAuto2.body;
    EXPECT_FALSE(filtCached) << dbgAuto2.body;

    // 3. python_debug -> routes to Python fallback operator
    auto dbgPy = postJson("/v1/pipelines/m3-dual-pipe/debug-frame",
                          {{"workerId", "test-worker-m3-routing"},
                           {"executionProfile", "python_debug"},
                           {"dag", makeDag(0.3)}}, 30s);
    ASSERT_EQ(dbgPy.status, 200) << dbgPy.body;
    const auto pyJson = nlohmann::json::parse(dbgPy.body);
    ASSERT_TRUE(pyJson.value("ok", false));
    ASSERT_EQ(pyJson["resolvedRoutes"].size(), 1u);
    EXPECT_EQ(pyJson["resolvedRoutes"][0].value("resolvedType", ""), "python.custom_op");
    EXPECT_EQ(pyJson["resolvedRoutes"][0].value("backend", ""), "python");
    bool sawPythonFlag = false;
    for (const auto& n : pyJson["nodes"]) {
        if (n.value("nodeId", "") == "op") {
            EXPECT_EQ(n.value("nodeType", ""), "dual_preprocess_op");
            sawPythonFlag = n["annotations"].value("used_python_fallback", false);
        }
    }
    EXPECT_TRUE(sawPythonFlag) << dbgPy.body;
}

TEST(ControlPlaneIntegrationTest, HardExampleAutoCollectAndFromDebugLoop) {
    TempDir tmp;
    framedag_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmp.path().string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "secret-password";
    cfg.gb28181Enabled = false;
    cfg.finalizeDefaults();

    framedag_cp::ControlPlaneServer cp(cfg);
    ScopeExit cpGuard([&] { cp.stop(); });
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    auto login = httpCall(port, http::verb::post, "/v1/auth/login",
                          nlohmann::json({{"username", "admin"},
                                          {"password", "secret-password"}}).dump());
    ASSERT_EQ(login.status, 200) << login.body;
    const std::string token = nlohmann::json::parse(login.body).value("accessToken", "");

    // 1. Create a detection dataset
    cv::Mat sampleImg(32, 32, CV_8UC3, cv::Scalar(20, 40, 60));
    std::vector<uchar> jpgBytes;
    ASSERT_TRUE(cv::imencode(".jpg", sampleImg, jpgBytes));
    const std::string imgB64 = framedag_auth::base64Encode(
        std::string(reinterpret_cast<const char*>(jpgBytes.data()), jpgBytes.size()));
    auto dsRes = httpCall(
        port, http::verb::post, "/v1/datasets",
        nlohmann::json({{"name", "hx-loop-ds"},
                        {"task", "detection"},
                        {"labels", {"person"}},
                        {"samples", {{{"label", "person"}, {"imageBase64", imgB64}}}}})
            .dump(),
        token);
    ASSERT_EQ(dsRes.status, 201) << dsRes.body;
    const std::string dsId = nlohmann::json::parse(dsRes.body).value("id", "");
    ASSERT_FALSE(dsId.empty());

    // 2. Push a debug frame + predicted detections via /v1/hard-examples/from-debug
    auto dbgFeedbackRes = httpCall(
        port, http::verb::post, "/v1/hard-examples/from-debug",
        nlohmann::json({
            {"datasetId", dsId},
            {"imageBase64", imgB64},
            {"label", "defect"},
            {"annotations", {{{"label", "defect"}, {"score", 0.42}, {"bbox", {2, 2, 10, 10}}}}},
            {"width", 32},
            {"height", 32},
        }).dump(),
        token);
    ASSERT_EQ(dbgFeedbackRes.status, 201) << dbgFeedbackRes.body;
    const auto dbgJson = nlohmann::json::parse(dbgFeedbackRes.body);
    EXPECT_EQ(dbgJson.value("imported", 0), 1);
    const std::string draftVerId = dbgJson.value("versionId", "");
    ASSERT_FALSE(draftVerId.empty());

    // 3. Seed a pending hard example on disk and run /v1/hard-examples/auto-collect
    const std::filesystem::path hxDir = tmp.path() / "hard_examples";
    std::filesystem::create_directories(hxDir);
    const std::filesystem::path hxImg = hxDir / "hx_pending_1.jpg";
    {
        std::ofstream ofs(hxImg, std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(jpgBytes.data()),
                  static_cast<std::streamsize>(jpgBytes.size()));
    }
    ASSERT_TRUE(cp.store().insertHardExample({
        {"id", "hx_pending_1"},
        {"eventId", ""},
        {"pipelineId", "pipe_1"},
        {"deploymentId", ""},
        {"label", "person"},
        {"confidence", 0.38},
        {"imagePath", hxImg.string()},
        {"imageWidth", 32},
        {"imageHeight", 32},
        {"annotations", nlohmann::json::array({{{"label", "person"}, {"score", 0.38}, {"bbox", {4, 4, 12, 12}}}})},
        {"status", "pending"},
        {"createdAt", 1000},
    }));

    auto autoRes = httpCall(
        port, http::verb::post, "/v1/hard-examples/auto-collect",
        nlohmann::json({{"datasetId", dsId}, {"versionId", draftVerId}, {"autoLabel", true}}).dump(),
        token);
    ASSERT_EQ(autoRes.status, 200) << autoRes.body;
    const auto autoJson = nlohmann::json::parse(autoRes.body);
    EXPECT_EQ(autoJson.value("imported", 0), 1);
    EXPECT_EQ(autoJson["version"].value("sampleCount", 0), 2);
}

