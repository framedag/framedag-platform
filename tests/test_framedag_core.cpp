#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdsa.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <opencv2/imgproc.hpp>

#include "Crypto.h"
#include "DagSpec.h"
#include "Event.h"
#include "FramePacket.h"
#include "ImageBuffer.h"
#include "JwksClient.h"
#include "Jwt.h"
#include "ZipWriter.h"

TEST(FrameDAGAuthTest, ScryptAndApiKey) {
    const std::string hash = framedag_auth::hashPasswordScrypt("S3cret!Pass");
    EXPECT_TRUE(framedag_auth::verifyPasswordScrypt("S3cret!Pass", hash));
    EXPECT_FALSE(framedag_auth::verifyPasswordScrypt("wrong-pass", hash));

    auto gen = framedag_auth::generateApiKey();
    EXPECT_TRUE(framedag_auth::isApiKeyFormat(gen.fullKey));
    EXPECT_EQ(gen.prefix.rfind("framedag_sk_", 0), 0u);
    auto parsed = framedag_auth::parseApiKey(gen.fullKey);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->id, gen.id);
    EXPECT_EQ(framedag_auth::sha256Hex(parsed->secret), gen.secretHash);
}

TEST(FrameDAGAuthTest, Ed25519AndHs256Jwt) {
    auto kp = framedag_auth::Ed25519KeyPair::generate("framedag-test-1");
    nlohmann::json claims = {
        {"iss", "framedag"},
        {"aud", "studio"},
        {"sub", "usr_1"},
        {"type", "access"},
        {"iat", 1700000000},
        {"exp", 1700003600},
    };
    const std::string tok = framedag_auth::signJwtEd25519(claims, kp);
    framedag_auth::JwtVerifyOptions opts;
    opts.expectedIssuer = "framedag";
    opts.expectedAudience = "studio";
    opts.expectedType = "access";
    opts.nowEpochSec = 1700001000;
    nlohmann::json out;
    std::string err;
    EXPECT_TRUE(framedag_auth::verifyJwtWithJwk(tok, kp.toPublicJwk(), opts, out, err)) << err;
    EXPECT_EQ(out.value("sub", ""), "usr_1");

    const std::string hsTok = framedag_auth::signJwtHs256(claims, "super-secret-key", "hs1");
    EXPECT_TRUE(framedag_auth::verifyJwtHs256(hsTok, "super-secret-key", opts, out, err)) << err;
    EXPECT_FALSE(framedag_auth::verifyJwtHs256(hsTok, "bad-key", opts, out, err));
}

TEST(FrameDAGCoreTest, ImageBufferJpegRoundTrip) {
    cv::Mat img(120, 160, CV_8UC3, cv::Scalar(40, 80, 120));
    cv::rectangle(img, cv::Rect(20, 20, 50, 40), cv::Scalar(240, 240, 240), -1);
    auto buf = framedag_core::ImageBuffer::fromCvMatCopy(img);
    EXPECT_EQ(buf.width(), 160);
    EXPECT_EQ(buf.height(), 120);
    auto jpeg = buf.encodeJpeg(85);
    EXPECT_GT(jpeg.size(), 500u);
    auto decoded = framedag_core::ImageBuffer::decodeEncoded(jpeg.data(), jpeg.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->width(), 160);
    EXPECT_EQ(decoded->height(), 120);
}

TEST(FrameDAGCoreTest, FramePacketExportsAndZipWriter) {
    auto ann = framedag_core::FramePacket::makeEmptyAnnotations();
    ann["detections"].push_back({
        {"class_id", 1},
        {"label", "scratch"},
        {"score", 0.55},
        {"bbox", {64, 36, 192, 144}},
    });
    const std::string yolo = framedag_core::FramePacket::toYoloTxt(ann, 640, 360);
    EXPECT_NE(yolo.find("1 "), std::string::npos);

    int nextAnnId = 1;
    auto coco = framedag_core::FramePacket::toCocoAnnotations(1, ann, 640, 360, nextAnnId);
    ASSERT_EQ(coco.size(), 1u);
    EXPECT_EQ(nextAnnId, 2);

    framedag_core::ZipWriter zip;
    zip.addText("labels/train/a.txt", yolo);
    auto bytes = zip.finalize();
    ASSERT_GT(bytes.size(), 40u);
    EXPECT_EQ(bytes[0], 'P');
    EXPECT_EQ(bytes[1], 'K');
    EXPECT_EQ(bytes[2], 3);
    EXPECT_EQ(bytes[3], 4);
}

TEST(FrameDAGCoreTest, DagSpecTopoSortAndCycleReject) {
    nlohmann::json valid = {
        {"id", "ok"},
        {"nodes",
         nlohmann::json::array({
             {{"id", "a"}, {"type", "source.test_pattern"}},
             {{"id", "b"}, {"type", "cv.preprocess"}},
             {{"id", "c"}, {"type", "sink.whip_preview"}},
         })},
        {"edges",
         nlohmann::json::array({
             {{"from", "a"}, {"to", "b"}},
             {{"from", "b"}, {"to", "c"}},
         })},
    };
    framedag_core::DagSpec spec;
    std::string err;
    ASSERT_TRUE(framedag_core::DagSpec::parseAndValidate(valid, spec, err)) << err;
    ASSERT_EQ(spec.topoOrder.size(), 3u);
    EXPECT_EQ(spec.topoOrder[0], "a");
    EXPECT_EQ(spec.topoOrder[1], "b");
    EXPECT_EQ(spec.topoOrder[2], "c");

    nlohmann::json cyclic = valid;
    cyclic["edges"].push_back({{"from", "c"}, {"to", "b"}});
    EXPECT_FALSE(framedag_core::DagSpec::parseAndValidate(cyclic, spec, err));
}


namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

class LocalJsonHttpServer {
public:
    using Handler = std::function<std::pair<int, std::string>(const std::string&, const std::string&)>;

    explicit LocalJsonHttpServer(Handler handler) : m_handler(std::move(handler)) {
        tcp::endpoint ep(net::ip::make_address("127.0.0.1"), 0);
        m_acceptor.open(ep.protocol());
        m_acceptor.set_option(net::socket_base::reuse_address(true));
        m_acceptor.bind(ep);
        m_acceptor.listen();
        m_acceptor.non_blocking(true);
        m_port = m_acceptor.local_endpoint().port();
        m_thread = std::thread([this] { run(); });
    }

    ~LocalJsonHttpServer() { stop(); }

    void stop() {
        if (!m_stop.exchange(true)) {
            boost::system::error_code ec;
            m_acceptor.close(ec);
            if (m_thread.joinable()) m_thread.join();
        }
    }

    uint16_t port() const { return m_port; }
    std::string baseUrl() const { return "http://127.0.0.1:" + std::to_string(m_port); }

private:
    void run() {
        while (!m_stop.load()) {
            tcp::socket socket(m_ioc);
            boost::system::error_code ec;
            m_acceptor.accept(socket, ec);
            if (ec) {
                if (m_stop.load()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            beast::tcp_stream stream(std::move(socket));
            stream.expires_after(std::chrono::seconds(2));
            beast::flat_buffer buffer;
            http::request<http::string_body> req;
            http::read(stream, buffer, req, ec);
            if (ec) continue;
            auto [status, body] = m_handler(std::string(req.target()), req.body());
            http::response<http::string_body> res{static_cast<http::status>(status), 11};
            res.set(http::field::content_type,
                    (status == 200 && body == "not_json") ? "text/plain" : "application/json");
            res.set(http::field::server, "framedag-test");
            res.set(http::field::connection, "close");
            res.body() = body;
            res.prepare_payload();
            http::write(stream, res, ec);
            stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        }
    }

    Handler m_handler;
    net::io_context m_ioc;
    tcp::acceptor m_acceptor{m_ioc};
    uint16_t m_port = 0;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
};

} // namespace

TEST(FrameDAGAuthJwtEdgeTest, ClaimsAlgorithmsAndPemHelpers) {
    auto kp = framedag_auth::Ed25519KeyPair::generate("edge-kid");
    framedag_auth::JwtVerifyOptions opts;
    opts.expectedIssuer = "issuer";
    opts.expectedAudience = "aud";
    opts.expectedType = "access";
    opts.nowEpochSec = 2000;
    opts.requireExp = true;

    std::string err;
    nlohmann::json out;

    // Malformed tokens and unsupported algorithms.
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwks("not-a-jwt", {{"keys", nlohmann::json::array()}}, opts, out, err));
    EXPECT_NE(err.find("malformed"), std::string::npos);
    EXPECT_FALSE(framedag_auth::decodeJwtUnverified("a.b.c.d").has_value());
    EXPECT_FALSE(framedag_auth::decodeJwtUnverified("a.b").has_value());

    auto unsignedPayload = [](const nlohmann::json& payload, const std::string& alg) {
        auto b64 = [](const std::string& s) { return framedag_auth::base64UrlEncode(s); };
        nlohmann::json header{{"alg", alg}, {"typ", "JWT"}};
        return b64(header.dump()) + "." + b64(payload.dump()) + ".AAAA";
    };
    nlohmann::json baseClaims = {
        {"iss", "issuer"}, {"aud", "aud"}, {"type", "access"},
        {"exp", 3000}, {"nbf", 1000}, {"sub", "u1"},
    };
    auto jwkNoAlg = kp.toPublicJwk();
    jwkNoAlg.erase("alg");
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwk(
        unsignedPayload(baseClaims, "none"), jwkNoAlg, opts, out, err));
    EXPECT_NE(err.find("unsupported"), std::string::npos);

    // Claim validation branches.
    auto checkBadClaims = [&](nlohmann::json claims, const std::string& needle) {
        std::string msg;
        nlohmann::json ignored;
        EXPECT_FALSE(framedag_auth::validateJwtClaims(claims, opts, msg));
        EXPECT_NE(msg.find(needle), std::string::npos) << msg;
    };
    {
        auto c = baseClaims; c["exp"] = "bad";
        checkBadClaims(c, "invalid exp");
    }
    {
        auto c = baseClaims; c.erase("exp");
        checkBadClaims(c, "missing exp");
    }
    {
        auto c = baseClaims; c["exp"] = 100;
        checkBadClaims(c, "expired");
    }
    {
        auto c = baseClaims; c["nbf"] = "bad";
        checkBadClaims(c, "invalid nbf");
    }
    {
        auto c = baseClaims; c["nbf"] = 2500;
        checkBadClaims(c, "not yet valid");
    }
    {
        auto c = baseClaims; c["iss"] = "other";
        checkBadClaims(c, "issuer");
    }
    {
        auto c = baseClaims; c["aud"] = nlohmann::json::array({"x", "aud"});
        EXPECT_TRUE(framedag_auth::validateJwtClaims(c, opts, err)) << err;
        opts.expectedAudience = "missing";
        EXPECT_FALSE(framedag_auth::validateJwtClaims(c, opts, err));
        opts.expectedAudience = "aud";
    }
    {
        auto c = baseClaims; c["type"] = "refresh";
        checkBadClaims(c, "type");
    }

    // JWK algorithm mismatch, unknown kid, and invalid JWKS shape.
    auto token = framedag_auth::signJwtEd25519(baseClaims, kp);
    auto jwkWrongAlg = kp.toPublicJwk();
    jwkWrongAlg["alg"] = "RS256";
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwk(token, jwkWrongAlg, opts, out, err));
    EXPECT_NE(err.find("algorithm mismatch"), std::string::npos);

    nlohmann::json jwks = {{"keys", nlohmann::json::array({kp.toPublicJwk()})}};
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwks(token, nlohmann::json{{"keys", 1}}, opts, out, err));
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwks(token, {{"keys", nlohmann::json::array()}}, opts, out, err));
    EXPECT_NE(err.find("no matching"), std::string::npos);
    nlohmann::json wrongKid = kp.toPublicJwk();
    wrongKid["kid"] = "other";
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwks(token, {{"keys", nlohmann::json::array({wrongKid})}}, opts, out, err));
    // Matching kid but tampered signature.
    auto badToken = token.substr(0, token.size() - 4) + "AAAA";
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwks(badToken, jwks, opts, out, err));
    EXPECT_NE(err.find("signature"), std::string::npos);

    // HS256 rejects non-HS token and malformed token.
    EXPECT_FALSE(framedag_auth::verifyJwtHs256(token, "secret", opts, out, err));
    EXPECT_NE(err.find("algorithm"), std::string::npos);
    EXPECT_FALSE(framedag_auth::verifyJwtHs256("bad", "secret", opts, out, err));

    // PEM helpers and keypair load/fromPrivatePem failure branches.
    auto pemJwk = framedag_auth::publicJwkFromPem(kp.publicPem, "pem-kid", "EdDSA");
    ASSERT_TRUE(pemJwk.has_value());
    EXPECT_EQ(pemJwk->value("kid", ""), "pem-kid");
    EXPECT_FALSE(framedag_auth::publicJwkFromPem("not a pem", "x").has_value());
    EXPECT_FALSE(framedag_auth::Ed25519KeyPair::fromPrivatePem("not a pem").has_value());

    const auto keyPath = std::filesystem::temp_directory_path() /
                         ("framedag_key_test_" + framedag_auth::randomHex(4) + ".pem");
    auto created = framedag_auth::Ed25519KeyPair::loadOrGenerate(keyPath.string());
    EXPECT_FALSE(created.publicRaw32.empty());
    auto loaded = framedag_auth::Ed25519KeyPair::loadOrGenerate(keyPath.string());
    EXPECT_EQ(loaded.publicRaw32, created.publicRaw32);
    std::error_code ec;
    std::filesystem::remove(keyPath, ec);
}

TEST(FrameDAGAuthJwksClientTest, FileHttpDiscoveryCacheRotationAndErrors) {
    std::string err;

    // Invalid URL, file URL, and invalid JSON branches.
    auto badUrl = framedag_auth::httpGetJson("ftp://127.0.0.1/x");
    EXPECT_FALSE(badUrl.ok);
    EXPECT_NE(badUrl.error.find("invalid URL"), std::string::npos);

    auto tmpDir = std::filesystem::temp_directory_path() /
                  ("framedag_jwks_test_" + framedag_auth::randomHex(4));
    std::filesystem::create_directories(tmpDir);
    const std::string goodFile = (tmpDir / "jwks.json").string();
    const std::string badFile = (tmpDir / "bad.json").string();
    {
        std::ofstream ofs(goodFile);
        ofs << R"({"keys":[]})";
    }
    {
        std::ofstream ofs(badFile);
        ofs << "{not-json";
    }
    auto goodRes = framedag_auth::httpGetJson("file://" + goodFile);
    EXPECT_TRUE(goodRes.ok);
    EXPECT_TRUE(goodRes.body.contains("keys"));
    EXPECT_FALSE(framedag_auth::httpGetJson("file://" + badFile).ok);
    EXPECT_FALSE(framedag_auth::httpGetJson("file://" + (tmpDir / "missing.json").string()).ok);

    // Static JWKS construction and fallback paths.
    auto staticKey = framedag_auth::Ed25519KeyPair::generate("static-kid");
    nlohmann::json staticJwksDoc = {{"keys", nlohmann::json::array({staticKey.toPublicJwk()})}};
    framedag_auth::JwksClient staticClient(
        framedag_auth::JwksClient::Options{.staticJwksJson = staticJwksDoc.dump()});
    EXPECT_TRUE(staticClient.refresh(false, err));
    auto staticGot = staticClient.getJwks(err);
    ASSERT_TRUE(staticGot.has_value());
    nlohmann::json claims = {
        {"iss", "issuer"}, {"aud", "aud"}, {"type", "access"},
        {"sub", "static-user"}, {"exp", 3000},
    };
    framedag_auth::JwtVerifyOptions vopts;
    vopts.expectedIssuer = "issuer";
    vopts.expectedAudience = "aud";
    vopts.expectedType = "access";
    vopts.nowEpochSec = 2000;
    nlohmann::json out;
    auto staticToken = framedag_auth::signJwtEd25519(claims, staticKey);
    EXPECT_TRUE(staticClient.verifyJwt(staticToken, vopts, out, err)) << err;
    EXPECT_EQ(out.value("sub", ""), "static-user");

    framedag_auth::JwksClient unconfiguredClient(framedag_auth::JwksClient::Options{});
    EXPECT_FALSE(unconfiguredClient.refresh(true, err));
    EXPECT_NE(err.find("JWKS URI not configured"), std::string::npos);
    EXPECT_FALSE(unconfiguredClient.getJwks(err).has_value());
    framedag_auth::JwksClient invalidStatic(
        framedag_auth::JwksClient::Options{.staticJwksJson = R"({"no_keys":1})"});
    EXPECT_FALSE(invalidStatic.refresh(false, err));

    // Local HTTP server with discovery, JWKS, token exchange, non-JSON and error responses.
    std::mutex stateMtx;
    auto activeKey = framedag_auth::Ed25519KeyPair::generate("rotate-kid");
    std::atomic<int> jwksRequests{0};
    std::atomic<int> discoveryRequests{0};
    std::atomic<int> tokenRequests{0};
    LocalJsonHttpServer server([&](const std::string& target, const std::string& body) -> std::pair<int, std::string> {
        std::lock_guard<std::mutex> lock(stateMtx);
        if (target == "/.well-known/openid-configuration") {
            discoveryRequests.fetch_add(1);
            return std::pair<int, std::string>{200, nlohmann::json{
                {"issuer", "http://issuer.test"},
                {"jwks_uri", "http://127.0.0.1:" + std::to_string(server.port()) + "/jwks"},
                {"authorization_endpoint", "http://auth.test/authorize"},
                {"token_endpoint", "http://127.0.0.1:" + std::to_string(server.port()) + "/token"},
                {"userinfo_endpoint", "http://auth.test/userinfo"},
            }.dump()};
        }
        if (target == "/discovery-no-jwks/.well-known/openid-configuration") {
            return {200, nlohmann::json{{"issuer", "x"}}.dump()};
        }
        if (target == "/jwks") {
            jwksRequests.fetch_add(1);
            return {200, nlohmann::json{{"keys", nlohmann::json::array({activeKey.toPublicJwk()})}}.dump()};
        }
        if (target == "/invalid-jwks") {
            return {200, nlohmann::json{{"not_keys", true}}.dump()};
        }
        if (target == "/bad-json") {
            return {200, "not_json"};
        }
        if (target == "/error") {
            return {401, nlohmann::json{{"error_description", "denied"}}.dump()};
        }
        if (target == "/token") {
            tokenRequests.fetch_add(1);
            return {200, nlohmann::json{{"id_token", "test-id-token"}, {"body", body}}.dump()};
        }
        return {404, nlohmann::json{{"error", "not_found"}}.dump()};
    });

    const std::string base = server.baseUrl();
    auto postRes = framedag_auth::httpPostFormJson(base + "/token",
                                                 {{"grant_type", "authorization_code"},
                                                  {"code", "abc 123"},
                                                  {"client_secret", "s&s"}});
    EXPECT_TRUE(postRes.ok);
    EXPECT_EQ(postRes.body.value("id_token", ""), "test-id-token");
    EXPECT_EQ(tokenRequests.load(), 1);

    auto nonJson = framedag_auth::httpGetJson(base + "/bad-json");
    EXPECT_FALSE(nonJson.ok);
    EXPECT_NE(nonJson.error.find("non-JSON"), std::string::npos);
    auto httpErr = framedag_auth::httpGetJson(base + "/error");
    EXPECT_FALSE(httpErr.ok);
    EXPECT_EQ(httpErr.statusCode, 401);
    EXPECT_NE(httpErr.error.find("denied"), std::string::npos);
    auto notFound = framedag_auth::httpGetJson(base + "/missing");
    EXPECT_FALSE(notFound.ok);
    EXPECT_NE(notFound.error.find("not_found"), std::string::npos);

    // Discovery failure, success with cached result, and missing jwks_uri rejection.
    std::string derr;
    EXPECT_FALSE(framedag_auth::fetchOidcDiscovery("", 1000, false, &derr).has_value());
    EXPECT_NE(derr.find("empty"), std::string::npos);
    EXPECT_FALSE(framedag_auth::fetchOidcDiscovery(base + "/discovery-no-jwks", 1000, false, &derr).has_value());
    EXPECT_FALSE(framedag_auth::fetchOidcDiscovery(base + "/missing", 1000, false, &derr).has_value());

    // Discovery updates an empty jwksUri from doc->jwksUri.
    LocalJsonHttpServer discServer([](const std::string& target, const std::string&) -> std::pair<int, std::string> {
        if (target == "/.well-known/openid-configuration") {
            return std::pair<int, std::string>{200, nlohmann::json{
                {"issuer", "http://issuer.test"}, {"jwks_uri", "http://127.0.0.1:1/jwks"},
                {"token_endpoint", "http://127.0.0.1:1/token"},
            }.dump()};
        }
        return std::pair<int, std::string>{404, nlohmann::json{{"error", "missing"}}.dump()};
    });
    framedag_auth::JwksClient discClient(framedag_auth::JwksClient::Options{
        .oidcIssuer = discServer.baseUrl(), .cacheTtlSec = 60,
        .refreshCooldownSec = 0, .httpTimeoutMs = 800, .tlsVerify = false});
    auto doc = discClient.discovery(derr);
    ASSERT_TRUE(doc.has_value());
    EXPECT_EQ(doc->issuer, "http://issuer.test");
    EXPECT_TRUE(discClient.discovery(derr).has_value());

    // Full client with issuer discovery; first JWKS request works.
    framedag_auth::JwksClient client(framedag_auth::JwksClient::Options{
        .oidcIssuer = base, .cacheTtlSec = 300, .refreshCooldownSec = 0,
        .httpTimeoutMs = 2000, .tlsVerify = false});
    auto clientDoc = client.discovery(derr);
    ASSERT_TRUE(clientDoc.has_value()) << derr;
    EXPECT_NE(clientDoc->jwksUri.find("/jwks"), std::string::npos);
    // Discovery cached.
    int beforeDisc = discoveryRequests.load();
    EXPECT_TRUE(client.discovery(derr).has_value());
    EXPECT_EQ(discoveryRequests.load(), beforeDisc);

    auto firstJwks = client.getJwks(derr);
    ASSERT_TRUE(firstJwks.has_value());
    int afterFirst = jwksRequests.load();
    EXPECT_GE(afterFirst, 1);
    // Cached TTL returns without network.
    EXPECT_TRUE(client.getJwks(derr).has_value());
    EXPECT_EQ(jwksRequests.load(), afterFirst);

    auto token1 = framedag_auth::signJwtEd25519(claims, activeKey);
    EXPECT_TRUE(client.verifyJwt(token1, vopts, out, derr)) << derr;
    EXPECT_EQ(out.value("sub", ""), "static-user");

    // Rotate server key: unknown kid triggers forced refresh.
    auto rotatedKey = framedag_auth::Ed25519KeyPair::generate("rotated-kid");
    {
        std::lock_guard<std::mutex> lock(stateMtx);
        activeKey = rotatedKey;
    }
    auto token2 = framedag_auth::signJwtEd25519(claims, rotatedKey);
    EXPECT_TRUE(client.verifyJwt(token2, vopts, out, derr)) << derr;
    EXPECT_EQ(out.value("sub", ""), "static-user");

    // Invalid JWKS response fails with a meaningful error.
    framedag_auth::JwksClient invalidClient(framedag_auth::JwksClient::Options{
        .jwksUri = base + "/invalid-jwks", .httpTimeoutMs = 2000, .tlsVerify = false});
    EXPECT_FALSE(invalidClient.refresh(true, derr));
    EXPECT_NE(derr.find("invalid JWKS"), std::string::npos);

    // verifyJwt returns false with deterministic error when JWKS unavailable.
    framedag_auth::JwksClient missingClient(framedag_auth::JwksClient::Options{
        .jwksUri = base + "/missing", .httpTimeoutMs = 2000, .tlsVerify = false});
    EXPECT_FALSE(missingClient.verifyJwt(token1, vopts, out, derr));

    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
}

TEST(FrameDAGAuthJwtEdgeTest, RsaAndEcJwksRoundTrip) {
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;
    using MdPtr = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

    auto exportPublicPem = [](EVP_PKEY* pkey) {
        BioPtr bio(BIO_new(BIO_s_mem()), &BIO_free);
        EXPECT_EQ(PEM_write_bio_PUBKEY(bio.get(), pkey), 1);
        char* ptr = nullptr;
        const long len = BIO_get_mem_data(bio.get(), &ptr);
        return std::string(ptr ? ptr : "", static_cast<size_t>(std::max(0L, len)));
    };
    auto makeSigningInput = [](const nlohmann::json& header, const nlohmann::json& payload) {
        return framedag_auth::base64UrlEncode(header.dump()) + "." +
               framedag_auth::base64UrlEncode(payload.dump());
    };
    auto signPkcs1 = [](EVP_PKEY* pkey, const std::string& input) {
        MdPtr md(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
        std::vector<uint8_t> sig;
        if (!md || EVP_DigestSignInit(md.get(), nullptr, EVP_sha256(), nullptr, pkey) != 1 ||
            EVP_DigestSignUpdate(md.get(), input.data(), input.size()) != 1) {
            return sig;
        }
        size_t len = 0;
        if (EVP_DigestSignFinal(md.get(), nullptr, &len) != 1) return sig;
        sig.resize(len);
        if (EVP_DigestSignFinal(md.get(), sig.data(), &len) != 1) return std::vector<uint8_t>{};
        sig.resize(len);
        return sig;
    };
    auto signEcdsaRaw = [&](EVP_PKEY* pkey, const std::string& input) {
        auto der = signPkcs1(pkey, input);
        std::vector<uint8_t> raw;
        if (der.empty()) return raw;
        const unsigned char* p = der.data();
        ECDSA_SIG* es = d2i_ECDSA_SIG(nullptr, &p, static_cast<long>(der.size()));
        if (!es) return raw;
        const BIGNUM* r = nullptr;
        const BIGNUM* s = nullptr;
        ECDSA_SIG_get0(es, &r, &s);
        raw.assign(64, 0);
        if (!r || !s || BN_bn2binpad(r, raw.data(), 32) != 32 ||
            BN_bn2binpad(s, raw.data() + 32, 32) != 32) {
            raw.clear();
        }
        ECDSA_SIG_free(es);
        return raw;
    };

    PkeyPtr rsa(EVP_RSA_gen(2048), &EVP_PKEY_free);
    PkeyPtr ec(EVP_EC_gen("P-256"), &EVP_PKEY_free);
    ASSERT_NE(rsa.get(), nullptr);
    ASSERT_NE(ec.get(), nullptr);

    const std::string rsaPem = exportPublicPem(rsa.get());
    const std::string ecPem = exportPublicPem(ec.get());
    ASSERT_FALSE(rsaPem.empty());
    ASSERT_FALSE(ecPem.empty());

    auto rsaJwkDefault = framedag_auth::publicJwkFromPem(rsaPem);
    ASSERT_TRUE(rsaJwkDefault.has_value());
    EXPECT_EQ(rsaJwkDefault->value("kty", ""), "RSA");
    EXPECT_EQ(rsaJwkDefault->value("alg", ""), "RS256");
    auto ecJwkDefault = framedag_auth::publicJwkFromPem(ecPem);
    ASSERT_TRUE(ecJwkDefault.has_value());
    EXPECT_EQ(ecJwkDefault->value("kty", ""), "EC");
    EXPECT_EQ(ecJwkDefault->value("alg", ""), "ES256");
    auto rsaJwk = framedag_auth::publicJwkFromPem(rsaPem, "rsa-kid", "RS256");
    auto ecJwk = framedag_auth::publicJwkFromPem(ecPem, "ec-kid", "ES256");
    ASSERT_TRUE(rsaJwk.has_value());
    ASSERT_TRUE(ecJwk.has_value());

    const int64_t now = 1700000000;
    nlohmann::json claims = {
        {"iss", "rsa-issuer"}, {"aud", "studio"}, {"type", "access"},
        {"sub", "rsa-user"}, {"iat", now}, {"exp", now + 600},
    };
    framedag_auth::JwtVerifyOptions opts;
    opts.expectedIssuer = "rsa-issuer";
    opts.expectedAudience = "studio";
    opts.expectedType = "access";
    opts.nowEpochSec = now + 10;

    const std::string rsaInput =
        makeSigningInput({{"alg", "RS256"}, {"typ", "JWT"}, {"kid", "rsa-kid"}}, claims);
    const auto rsaSig = signPkcs1(rsa.get(), rsaInput);
    ASSERT_FALSE(rsaSig.empty());
    const std::string rsaToken = rsaInput + "." + framedag_auth::base64UrlEncode(rsaSig);

    const std::string ecInput =
        makeSigningInput({{"alg", "ES256"}, {"typ", "JWT"}, {"kid", "ec-kid"}}, claims);
    const auto ecSig = signEcdsaRaw(ec.get(), ecInput);
    ASSERT_EQ(ecSig.size(), 64u);
    const std::string ecToken = ecInput + "." + framedag_auth::base64UrlEncode(ecSig);

    nlohmann::json jwks = {{"keys", nlohmann::json::array({*rsaJwk, *ecJwk})}};
    nlohmann::json out;
    std::string err;
    EXPECT_TRUE(framedag_auth::verifyJwtWithJwks(rsaToken, jwks, opts, out, err)) << err;
    EXPECT_EQ(out.value("sub", ""), "rsa-user");
    EXPECT_TRUE(framedag_auth::verifyJwtWithJwks(ecToken, jwks, opts, out, err)) << err;
    EXPECT_EQ(out.value("sub", ""), "rsa-user");
    EXPECT_TRUE(framedag_auth::verifyJwtWithJwk(rsaToken, *rsaJwk, opts, out, err)) << err;
    EXPECT_TRUE(framedag_auth::verifyJwtWithJwk(ecToken, *ecJwk, opts, out, err)) << err;

    // Tampered signatures fail in RSA/EC verification paths.
    std::string badRsa = rsaToken;
    badRsa[badRsa.size() - 6] = badRsa[badRsa.size() - 6] == 'A' ? 'B' : 'A';
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwk(badRsa, *rsaJwk, opts, out, err));
    EXPECT_NE(err.find("signature"), std::string::npos);

    std::string badEc = ecToken;
    badEc[badEc.size() - 6] = badEc[badEc.size() - 6] == 'A' ? 'B' : 'A';
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwk(badEc, *ecJwk, opts, out, err));

    // Invalid JWK parameter objects hit parser error branches.
    nlohmann::json badRsaJwk = {{"kty", "RSA"}, {"n", "!!!"}, {"e", "AQAB"}};
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwk(rsaToken, badRsaJwk, opts, out, err));
    nlohmann::json badEcJwk = {{"kty", "EC"}, {"crv", "P-256"}, {"x", "!!!"}, {"y", "!!!"}};
    EXPECT_FALSE(framedag_auth::verifyJwtWithJwk(ecToken, badEcJwk, opts, out, err));
}

TEST(EventEnvelopeTest, NormalizesLegacyAndCanonicalInferenceEvents) {
    // Legacy alert-style event from rule.polygon_zone.
    nlohmann::json legacy = {
        {"kind", "zone_intrusion"},
        {"severity", "warn"},
        {"label", "person"},
        {"confidence", 0.91},
        {"payload", {{"zone", "gate"}, {"track_id", 7}}},
    };
    framedag_core::EventSource src;
    src.runtime = "rule";
    src.backend = "cpp";
    src.operatorType = "rule.polygon_zone";
    src.nodeId = "zone";
    auto env = framedag_core::normalizeEventJson(legacy, src);
    EXPECT_EQ(env.eventType, "rule.zone_intrusion");
    EXPECT_EQ(env.category, "rule");
    EXPECT_EQ(env.kind, "zone_intrusion");
    EXPECT_EQ(env.severity, "warning");
    EXPECT_EQ(env.label, "person");
    EXPECT_DOUBLE_EQ(env.confidence, 0.91);
    EXPECT_EQ(env.source.runtime, "rule");
    EXPECT_EQ(env.source.nodeId, "zone");
    EXPECT_EQ(env.payload.value("zone", ""), "gate");

    // Canonical Python/ONNX event with artifacts and explicit source.
    nlohmann::json canonical = {
        {"schemaVersion", "1.0"},
        {"eventType", "inference.segmentation"},
        {"category", "inference"},
        {"severity", "info"},
        {"label", "widget"},
        {"subject", "widget"},
        {"confidence", 0.97},
        {"objectCount", 1},
        {"value", 12345.0},
        {"unit", "px"},
        {"tags", {"segmentation", "sam"}},
        {"source", {{"runtime", "onnxruntime"}, {"backend", "CPUExecutionProvider"},
                    {"operatorType", "sam_segment_py"}}},
        {"artifacts", {{{"kind", "mask"}, {"path", "/tmp/mask.png"}, {"mimeType", "image/png"}}}},
        {"payload", {{"bbox", {1, 2, 3, 4}}, {"area", 12345}}},
    };
    auto cenv = framedag_core::normalizeEventJson(canonical, src, "inference");
    EXPECT_EQ(cenv.eventType, "inference.segmentation");
    EXPECT_EQ(cenv.category, "inference");
    EXPECT_EQ(cenv.source.runtime, "onnxruntime");
    EXPECT_EQ(cenv.source.backend, "CPUExecutionProvider");
    EXPECT_EQ(cenv.source.nodeId, "zone");
    EXPECT_EQ(cenv.source.operatorType, "sam_segment_py");
    ASSERT_EQ(cenv.artifacts.size(), 1u);
    EXPECT_EQ(cenv.artifacts[0].kind, "mask");
    EXPECT_EQ(cenv.artifacts[0].path, "/tmp/mask.png");
    EXPECT_EQ(cenv.tags.size(), 2u);
    EXPECT_TRUE(cenv.hasValue);

    // Severity/category/type helpers.
    EXPECT_EQ(framedag_core::normalizeEventSeverity("high"), "critical");
    EXPECT_EQ(framedag_core::normalizeEventSeverity("debug"), "info");
    EXPECT_EQ(framedag_core::severityRank("critical"), 3);
    EXPECT_EQ(framedag_core::inferEventCategory("quality.judgement"), "quality");
    EXPECT_EQ(framedag_core::canonicalEventTypeFromKind("ng_judgement"), "quality.judgement");

    auto made = framedag_core::makeEventJson("inference.detection", "defect", 0.8, src,
                                             {{"count", 2}}, "warning", 2, "defect");
    auto round = framedag_core::EventEnvelope::fromJson(made);
    EXPECT_EQ(round.eventType, "inference.detection");
    EXPECT_EQ(round.severity, "warning");
    EXPECT_EQ(round.objectCount, 2);
    EXPECT_EQ(round.groupKey, "zone:inference.detection:defect");
}
