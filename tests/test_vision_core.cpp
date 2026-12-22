#include <gtest/gtest.h>

#include <cstring>
#include <opencv2/imgproc.hpp>

#include "Crypto.h"
#include "DagSpec.h"
#include "FramePacket.h"
#include "ImageBuffer.h"
#include "Jwt.h"
#include "ZipWriter.h"

TEST(VisionAuthTest, ScryptAndApiKey) {
    const std::string hash = vision_auth::hashPasswordScrypt("S3cret!Pass");
    EXPECT_TRUE(vision_auth::verifyPasswordScrypt("S3cret!Pass", hash));
    EXPECT_FALSE(vision_auth::verifyPasswordScrypt("wrong-pass", hash));

    auto gen = vision_auth::generateApiKey();
    EXPECT_TRUE(vision_auth::isApiKeyFormat(gen.fullKey));
    EXPECT_EQ(gen.prefix.rfind("vis_sk_", 0), 0u);
    auto parsed = vision_auth::parseApiKey(gen.fullKey);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->id, gen.id);
    EXPECT_EQ(vision_auth::sha256Hex(parsed->secret), gen.secretHash);
}

TEST(VisionAuthTest, Ed25519AndHs256Jwt) {
    auto kp = vision_auth::Ed25519KeyPair::generate("vis-test-1");
    nlohmann::json claims = {
        {"iss", "visionflow"},
        {"aud", "studio"},
        {"sub", "usr_1"},
        {"type", "access"},
        {"iat", 1700000000},
        {"exp", 1700003600},
    };
    const std::string tok = vision_auth::signJwtEd25519(claims, kp);
    vision_auth::JwtVerifyOptions opts;
    opts.expectedIssuer = "visionflow";
    opts.expectedAudience = "studio";
    opts.expectedType = "access";
    opts.nowEpochSec = 1700001000;
    nlohmann::json out;
    std::string err;
    EXPECT_TRUE(vision_auth::verifyJwtWithJwk(tok, kp.toPublicJwk(), opts, out, err)) << err;
    EXPECT_EQ(out.value("sub", ""), "usr_1");

    const std::string hsTok = vision_auth::signJwtHs256(claims, "super-secret-key", "hs1");
    EXPECT_TRUE(vision_auth::verifyJwtHs256(hsTok, "super-secret-key", opts, out, err)) << err;
    EXPECT_FALSE(vision_auth::verifyJwtHs256(hsTok, "bad-key", opts, out, err));
}

TEST(VisionCoreTest, ImageBufferJpegRoundTrip) {
    cv::Mat img(120, 160, CV_8UC3, cv::Scalar(40, 80, 120));
    cv::rectangle(img, cv::Rect(20, 20, 50, 40), cv::Scalar(240, 240, 240), -1);
    auto buf = vision_core::ImageBuffer::fromCvMatCopy(img);
    EXPECT_EQ(buf.width(), 160);
    EXPECT_EQ(buf.height(), 120);
    auto jpeg = buf.encodeJpeg(85);
    EXPECT_GT(jpeg.size(), 500u);
    auto decoded = vision_core::ImageBuffer::decodeEncoded(jpeg.data(), jpeg.size());
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(decoded->width(), 160);
    EXPECT_EQ(decoded->height(), 120);
}

TEST(VisionCoreTest, FramePacketExportsAndZipWriter) {
    auto ann = vision_core::FramePacket::makeEmptyAnnotations();
    ann["detections"].push_back({
        {"class_id", 1},
        {"label", "scratch"},
        {"score", 0.55},
        {"bbox", {64, 36, 192, 144}},
    });
    const std::string yolo = vision_core::FramePacket::toYoloTxt(ann, 640, 360);
    EXPECT_NE(yolo.find("1 "), std::string::npos);

    int nextAnnId = 1;
    auto coco = vision_core::FramePacket::toCocoAnnotations(1, ann, 640, 360, nextAnnId);
    ASSERT_EQ(coco.size(), 1u);
    EXPECT_EQ(nextAnnId, 2);

    vision_core::ZipWriter zip;
    zip.addText("labels/train/a.txt", yolo);
    auto bytes = zip.finalize();
    ASSERT_GT(bytes.size(), 40u);
    EXPECT_EQ(bytes[0], 'P');
    EXPECT_EQ(bytes[1], 'K');
    EXPECT_EQ(bytes[2], 3);
    EXPECT_EQ(bytes[3], 4);
}

TEST(VisionCoreTest, DagSpecTopoSortAndCycleReject) {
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
    vision_core::DagSpec spec;
    std::string err;
    ASSERT_TRUE(vision_core::DagSpec::parseAndValidate(valid, spec, err)) << err;
    ASSERT_EQ(spec.topoOrder.size(), 3u);
    EXPECT_EQ(spec.topoOrder[0], "a");
    EXPECT_EQ(spec.topoOrder[1], "b");
    EXPECT_EQ(spec.topoOrder[2], "c");

    nlohmann::json cyclic = valid;
    cyclic["edges"].push_back({{"from", "c"}, {"to", "b"}});
    EXPECT_FALSE(vision_core::DagSpec::parseAndValidate(cyclic, spec, err));
}
