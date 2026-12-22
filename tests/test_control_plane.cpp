#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <grpcpp/grpcpp.h>
#include <thread>

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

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

std::string readBytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

} // namespace

TEST(ControlPlaneIntegrationTest, EndToEndAuthModelsDagDeployHotUpdateAndExport) {
    const auto tmpDir =
        std::filesystem::temp_directory_path() / ("vision_cp_test_" + vision_auth::randomHex(4));
    std::filesystem::create_directories(tmpDir);

    vision_cp::ControlPlaneConfig cfg;
    cfg.httpHost = "127.0.0.1";
    cfg.httpPort = 0;
    cfg.grpcHost = "127.0.0.1";
    cfg.grpcPort = 0;
    cfg.dataDir = tmpDir.string();
    cfg.adminUser = "admin";
    cfg.adminPassword = "test-password-123";
    cfg.finalizeDefaults();

    vision_cp::ControlPlaneServer cp(cfg);
    std::string err;
    ASSERT_TRUE(cp.start(err)) << err;
    const uint16_t httpPort = cp.boundHttpPort();
    const uint16_t grpcPort = cp.boundGrpcPort();

    // Start real vision_worker registering against control plane
    vision_engine::WorkerConfig wcfg;
    wcfg.workerId = "test-worker-1";
    wcfg.grpcIp = "127.0.0.1";
    wcfg.grpcPort = 0;
    wcfg.pluginDir = VISION_PLUGINS_DIR;
    wcfg.controlPlaneAddress = "127.0.0.1:" + std::to_string(grpcPort);
    vision_engine::WorkerService wsvc(wcfg);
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
        vision_engine::WorkerService& wsvc;
        grpc::Server* wserver;
        vision_cp::ControlPlaneServer& cp;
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
    ASSERT_NE(loginRes.setCookie.find("vis_refresh="), std::string::npos);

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
    EXPECT_EQ(roKey.rfind("vis_sk_", 0), 0u);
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
        readBytes(std::string(VISION_TEST_MODELS_DIR) + "/test_yolo.onnx");
    auto mdlRes = httpCall(
        httpPort, http::verb::post, "/v1/models",
        nlohmann::json({{"name", "test_yolo.onnx"},
                        {"task", "detect"},
                        {"contentBase64", vision_auth::base64Encode(modelBytes)}})
            .dump(),
        token);
    ASSERT_EQ(mdlRes.status, 201) << mdlRes.body;
    const std::string modelId = nlohmann::json::parse(mdlRes.body).value("id", "");

    auto bmRes = httpCall(httpPort, http::verb::post, "/v1/models/" + modelId + "/benchmark",
                          nlohmann::json({{"backend", "cpu"},
                                          {"inputWidth", 64},
                                          {"inputHeight", 64},
                                          {"warmupRuns", 2},
                                          {"benchmarkRuns", 5}})
                              .dump(),
                          token);
    ASSERT_EQ(bmRes.status, 200) << bmRes.body;
    EXPECT_GT(nlohmann::json::parse(bmRes.body).value("fps", 0.0), 0.0);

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
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));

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

    // Cleanup
    httpCall(httpPort, http::verb::post, "/v1/deployments/" + depId + "/stop", "{}", token);
    wsvc.shutdown();
    wserver->Shutdown();
    cp.stop();
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
}
