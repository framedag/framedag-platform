#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <grpcpp/grpcpp.h>
#include <thread>
#include <cstdlib>
#include <optional>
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

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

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
                  const std::string& cookie = "") {
    net::io_context ioc;
    tcp::resolver resolver(ioc);
    beast::tcp_stream stream(ioc);
    stream.connect(resolver.resolve("127.0.0.1", std::to_string(port)));

    http::request<http::string_body> req{method, target, 11};
    req.set(http::field::host, "127.0.0.1");
    req.set(http::field::content_type, "application/json");
    if (!bearer.empty()) req.set(http::field::authorization, "Bearer " + bearer);
    if (!cookie.empty()) req.set(http::field::cookie, cookie);
    req.body() = body;
    req.prepare_payload();
    http::write(stream, req);

    beast::flat_buffer buf;
    http::response<http::string_body> res;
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

std::string readBytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

} // namespace

TEST(ControlPlaneConfigTest, ArgsEnvironmentAndDefaults) {
    const std::vector<std::string> names = {
        "FRAMEDAG_DATA_DIR", "FRAMEDAG_ADMIN_PASSWORD", "FRAMEDAG_ADMIN_USER",
        "FRAMEDAG_OIDC_ISSUER", "FRAMEDAG_OIDC_CLIENT_ID", "FRAMEDAG_OIDC_CLIENT_SECRET",
        "FRAMEDAG_GB28181_PASSWORD", "FRAMEDAG_GB28181_SIP_ID",
    };
    struct EnvGuard {
        std::vector<std::pair<std::string, std::optional<std::string>>> saved;
        explicit EnvGuard(const std::vector<std::string>& keys) {
            for (const auto& k : keys) {
                if (const char* v = std::getenv(k.c_str())) saved.emplace_back(k, std::string(v));
                else saved.emplace_back(k, std::nullopt);
                unsetenv(k.c_str());
            }
        }
        ~EnvGuard() {
            for (const auto& [k, v] : saved) {
                if (v) setenv(k.c_str(), v->c_str(), 1);
                else unsetenv(k.c_str());
            }
        }
    } guard(names);

    {
        framedag_cp::ControlPlaneConfig cfg;
        cfg.dataDir = "/tmp/framedag_cfg_default";
        cfg.oidcClientId = "client-a";
        cfg.finalizeDefaults();
        EXPECT_EQ(cfg.dbPath, "/tmp/framedag_cfg_default/framedag.db");
        EXPECT_EQ(cfg.jwtKeyPath, "/tmp/framedag_cfg_default/jwt_ed25519.pem");
        EXPECT_EQ(cfg.credentialKeyPath, "/tmp/framedag_cfg_default/device_master.key");
        EXPECT_EQ(cfg.oidcAudience, "client-a");
    }

    setenv("FRAMEDAG_DATA_DIR", "/tmp/framedag_cfg_env", 1);
    setenv("FRAMEDAG_ADMIN_PASSWORD", "env-password", 1);
    setenv("FRAMEDAG_ADMIN_USER", "env-admin", 1);
    setenv("FRAMEDAG_OIDC_ISSUER", "https://issuer.env", 1);
    setenv("FRAMEDAG_OIDC_CLIENT_ID", "env-client", 1);
    setenv("FRAMEDAG_OIDC_CLIENT_SECRET", "env-secret", 1);
    setenv("FRAMEDAG_GB28181_PASSWORD", "env-gb-password", 1);
    setenv("FRAMEDAG_GB28181_SIP_ID", "34020000002000009999", 1);
    {
        framedag_cp::ControlPlaneConfig cfg;
        cfg.finalizeDefaults();
        EXPECT_EQ(cfg.dataDir, "/tmp/framedag_cfg_env");
        EXPECT_EQ(cfg.adminPassword, "env-password");
        EXPECT_EQ(cfg.adminUser, "env-admin");
        EXPECT_EQ(cfg.oidcIssuer, "https://issuer.env");
        EXPECT_EQ(cfg.oidcClientId, "env-client");
        EXPECT_EQ(cfg.oidcAudience, "env-client");
        EXPECT_EQ(cfg.oidcClientSecret, "env-secret");
        EXPECT_EQ(cfg.gb28181Password, "env-gb-password");
        EXPECT_EQ(cfg.gb28181SipId, "34020000002000009999");
        EXPECT_EQ(cfg.dbPath, "/tmp/framedag_cfg_env/framedag.db");
    }

    for (const auto& k : names) unsetenv(k.c_str());
    {
        framedag_cp::ControlPlaneConfig cfg;
        std::vector<std::string> args = {
            "framedag_control_plane",
            "--host", "0.0.0.0", "--port", "4100",
            "--grpc-host", "127.0.0.2", "--grpc-port", "51081",
            "--data-dir", "/tmp/framedag_args", "--db", "/tmp/framedag_args/custom.db",
            "--jwt-key", "/tmp/framedag_args/jwt.pem",
            "--admin-user", "root", "--admin-password", "root-password",
            "--oidc-issuer", "https://issuer.args", "--oidc-audience", "aud-args",
            "--oidc-client-id", "client-args", "--oidc-client-secret", "secret-args",
            "--oidc-jwks-uri", "https://issuer.args/jwks", "--static-jwks", "{\"keys\":[]}",
            "--cookie-secure", "--credential-key", "/tmp/framedag_args/master.key",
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
        EXPECT_EQ(cfg.dataDir, "/tmp/framedag_args");
        EXPECT_EQ(cfg.dbPath, "/tmp/framedag_args/custom.db");
        EXPECT_EQ(cfg.jwtKeyPath, "/tmp/framedag_args/jwt.pem");
        EXPECT_EQ(cfg.adminUser, "root");
        EXPECT_EQ(cfg.adminPassword, "root-password");
        EXPECT_EQ(cfg.oidcIssuer, "https://issuer.args");
        EXPECT_EQ(cfg.oidcAudience, "aud-args");
        EXPECT_EQ(cfg.oidcClientId, "client-args");
        EXPECT_EQ(cfg.oidcClientSecret, "secret-args");
        EXPECT_EQ(cfg.oidcJwksUri, "https://issuer.args/jwks");
        EXPECT_EQ(cfg.staticJwksJson, "{\"keys\":[]}");
        EXPECT_TRUE(cfg.cookieSecure);
        EXPECT_EQ(cfg.credentialKeyPath, "/tmp/framedag_args/master.key");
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
    const auto tmpDir =
        std::filesystem::temp_directory_path() / ("framedag_cp_test_" + framedag_auth::randomHex(4));
    std::filesystem::create_directories(tmpDir);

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
    framedag_engine::WorkerService wsvc(wcfg);
    std::vector<std::string> werr;
    ASSERT_TRUE(wsvc.init(werr));

    int workerPort = 0;
    grpc::ServerBuilder wb;
    wb.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    wb.SetMaxSendMessageSize(64 * 1024 * 1024);
    wb.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &workerPort);
    wb.RegisterService(&wsvc);
    auto wserver = wb.BuildAndStart();
    ASSERT_NE(wserver, nullptr);
    wsvc.startHeartbeatLoop(static_cast<uint16_t>(workerPort));

    struct CleanupGuard {
        framedag_engine::WorkerService& wsvc;
        grpc::Server* wserver;
        framedag_cp::ControlPlaneServer& cp;
        std::filesystem::path tmpDir;
        ~CleanupGuard() {
            wsvc.shutdown();
            if (wserver) wserver->Shutdown();
            cp.stop();
            std::error_code ec;
            std::filesystem::remove_all(tmpDir, ec);
        }
    } cleanup{wsvc, wserver.get(), cp, tmpDir};

    // Wait for registration
    for (int i = 0; i < 30; ++i) {
        if (!cp.store().listWorkers().empty()) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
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

    // 5. Upload ONNX model + Benchmark
    const std::string modelBytes =
        readBytes(std::string(FRAMEDAG_TEST_MODELS_DIR) + "/test_yolo.onnx");
    auto mdlRes = httpCall(
        httpPort, http::verb::post, "/v1/models",
        nlohmann::json({{"name", "test_yolo.onnx"},
                        {"task", "detect"},
                        {"runtime", "onnxruntime"},
                        {"device", "cpu"},
                        {"precision", "fp32"},
                        {"backendOptions", {{"intra_op_num_threads", 2}}},
                        {"contentBase64", framedag_auth::base64Encode(modelBytes)}})
            .dump(),
        token);
    ASSERT_EQ(mdlRes.status, 201) << mdlRes.body;
    auto mdlJson = nlohmann::json::parse(mdlRes.body);
    const std::string modelId = mdlJson.value("id", "");
    EXPECT_EQ(mdlJson.value("runtime", ""), "onnxruntime");
    EXPECT_EQ(mdlJson.value("device", ""), "cpu");
    EXPECT_EQ(mdlJson.value("precision", ""), "fp32");
    EXPECT_EQ(mdlJson.value("backendOptions", nlohmann::json::object()).value("intra_op_num_threads", 0), 2);
    EXPECT_FALSE(mdlJson.value("cacheKey", "").empty());

    auto bmRes = httpCall(httpPort, http::verb::post, "/v1/models/" + modelId + "/benchmark",
                          nlohmann::json({{"inputWidth", 64},
                                          {"inputHeight", 64},
                                          {"warmupRuns", 2},
                                          {"benchmarkRuns", 5}})
                              .dump(),
                          token);
    ASSERT_EQ(bmRes.status, 200) << bmRes.body;
    auto bmJson = nlohmann::json::parse(bmRes.body);
    EXPECT_GT(bmJson.value("fps", 0.0), 0.0);
    EXPECT_EQ(bmJson.value("backend", ""), "cpu");

    // Model metadata is injected into DAG nodes that reference model_id.
    {
        nlohmann::json modelDag = {
            {"id", "custom-model-debug"},
            {"execution_mode", "strict_deterministic"},
            {"nodes",
             nlohmann::json::array({
                 {{"id", "yolo"},
                  {"type", "ort.yolo_detect"},
                  {"config",
                   {{"model_id", modelId}, {"input_width", 64}, {"input_height", 64}, {"conf", 0.25}}}},
             })},
            {"edges", nlohmann::json::array()},
        };
        auto dbgModelRes = httpCall(
            httpPort, http::verb::post, "/v1/pipelines/custom-model-debug/debug-frame",
            nlohmann::json({{"dag", modelDag}}).dump(), token);
        ASSERT_EQ(dbgModelRes.status, 200) << dbgModelRes.body;
        auto dbgModelJson = nlohmann::json::parse(dbgModelRes.body);
        EXPECT_TRUE(dbgModelJson.value("ok", false));
        EXPECT_GE(dbgModelJson["nodes"].size(), 1u);
        auto ann = dbgModelJson.value("finalAnnotations", nlohmann::json::object());
        EXPECT_TRUE(ann.is_object());
        EXPECT_TRUE(ann.contains("detections"));
        EXPECT_TRUE(ann["detections"].is_array());
    }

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

    // Wait briefly for events / hard examples from running test_pattern
    nlohmann::json eventList;
    for (int attempt = 0; attempt < 40; ++attempt) {
        auto evRes = httpCall(httpPort, http::verb::get, "/v1/events?limit=10", "", token);
        if (evRes.status == 200) {
            eventList = nlohmann::json::parse(evRes.body);
            if (!eventList["events"].empty()) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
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
    wsvc.shutdown();
    wserver->Shutdown();
    cp.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
}

TEST(ControlPlaneIntegrationTest, ApiValidationScopesCrudAndNoWorkerPaths) {
    const auto tmpDir =
        std::filesystem::temp_directory_path() / ("framedag_cp_api_" + framedag_auth::randomHex(4));
    std::filesystem::create_directories(tmpDir);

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
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t port = cp.boundHttpPort();
    struct Cleanup {
        framedag_cp::ControlPlaneServer& cp;
        std::filesystem::path dir;
        ~Cleanup() {
            cp.stop();
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } cleanup{cp, tmpDir};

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
                       {{"name", "bad-rt"}, {"contentBase64", "AAAA"}, {"runtime", "bogus"}},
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
