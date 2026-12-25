// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <atomic>
#include <string>

#include <nlohmann/json.hpp>

#include "Crypto.h"
#include "device/IsapiClient.h"
#include "device/OnvifClient.h"
#include "test_support.h"

namespace {

using namespace framedag_test;

struct MockCameraServer {
    std::atomic<bool> isapiAuthed{false};
    std::atomic<bool> isapiPtzOk{false};
    std::atomic<bool> isapiTimeOk{false};
    std::atomic<bool> onvifDigestSeen{false};
    std::atomic<bool> onvifPtzOk{false};
    std::atomic<bool> onvifRebootOk{false};

    uint16_t port = 0;
    LoopbackHttpServer server;

    MockCameraServer() : server([this](const HttpRequestView& req) { return handle(req); }) {
        port = server.port();
    }

    HttpResponseSpec handle(const HttpRequestView& req) {
        const std::string& target = req.target;
        const std::string auth = req.header("authorization");
        HttpResponseSpec res;
        res.status = 200;
        res.contentType = "application/xml";

        if (target.rfind("/ISAPI/", 0) == 0) {
            if (auth.find("Digest ") == std::string::npos) {
                res.status = 401;
                res.headers.emplace_back(
                    "WWW-Authenticate",
                    R"(Digest realm="Hikvision", nonce="testnonce123", qop="auth")");
                res.body = "<ResponseStatus>401</ResponseStatus>";
            } else {
                isapiAuthed.store(true);
                if (target == "/ISAPI/System/deviceInfo") {
                    res.body =
                        "<DeviceInfo><model>DS-2CD3T47G2</model>"
                        "<serialNumber>SN-HIK-999</serialNumber>"
                        "<macAddress>C4:2F:90:AA:BB:CC</macAddress>"
                        "<firmwareVersion>V5.7.15</firmwareVersion></DeviceInfo>";
                } else if (target == "/ISAPI/Streaming/channels") {
                    res.body =
                        "<StreamingChannelList>"
                        "<StreamingChannel><id>101</id><Video><videoCodecType>H.264</videoCodecType>"
                        "<videoResolutionWidth>1920</videoResolutionWidth>"
                        "<videoResolutionHeight>1080</videoResolutionHeight>"
                        "<maxFrameRate>2500</maxFrameRate></Video></StreamingChannel>"
                        "<StreamingChannel><id>102</id><Video><videoCodecType>H.264</videoCodecType>"
                        "<videoResolutionWidth>640</videoResolutionWidth>"
                        "<videoResolutionHeight>360</videoResolutionHeight>"
                        "<maxFrameRate>1500</maxFrameRate></Video></StreamingChannel>"
                        "</StreamingChannelList>";
                } else if (target.find("/ISAPI/PTZCtrl/") == 0) {
                    isapiPtzOk.store(true);
                    res.body = "<ResponseStatus><statusCode>1</statusCode></ResponseStatus>";
                } else if (target == "/ISAPI/System/time") {
                    isapiTimeOk.store(true);
                    res.body = "<ResponseStatus><statusCode>1</statusCode></ResponseStatus>";
                } else {
                    res.body = "<InputProxyChannelList/>";
                }
            }
        } else if (target.rfind("/onvif/", 0) == 0) {
            res.contentType = "application/soap+xml";
            const std::string& body = req.body;
            const std::string base = "http://127.0.0.1:" + std::to_string(port);
            if (body.find("GetSystemDateAndTime") != std::string::npos) {
                res.body =
                    "<s:Envelope><s:Body><tds:GetSystemDateAndTimeResponse>"
                    "<tds:SystemDateAndTime><tt:UTCDateTime>"
                    "<tt:Time><tt:Hour>12</tt:Hour><tt:Minute>0</tt:Minute>"
                    "<tt:Second>0</tt:Second></tt:Time>"
                    "<tt:Date><tt:Year>2026</tt:Year><tt:Month>12</tt:Month>"
                    "<tt:Day>22</tt:Day></tt:Date>"
                    "</tt:UTCDateTime></tds:SystemDateAndTime>"
                    "</tds:GetSystemDateAndTimeResponse></s:Body></s:Envelope>";
            } else if (body.find("GetDeviceInformation") != std::string::npos) {
                onvifDigestSeen.store(body.find("PasswordDigest") != std::string::npos);
                res.body =
                    "<s:Envelope><s:Body><tds:GetDeviceInformationResponse>"
                    "<tds:Manufacturer>OnvifMock</tds:Manufacturer>"
                    "<tds:Model>Dome-4K</tds:Model>"
                    "<tds:FirmwareVersion>V3.1</tds:FirmwareVersion>"
                    "<tds:SerialNumber>ONV-888</tds:SerialNumber>"
                    "</tds:GetDeviceInformationResponse></s:Body></s:Envelope>";
            } else if (body.find("GetCapabilities") != std::string::npos) {
                res.body =
                    "<s:Envelope><s:Body><tds:GetCapabilitiesResponse><tds:Capabilities>"
                    "<tt:Media><tt:XAddr>" +
                    base +
                    "/onvif/media_service</tt:XAddr></tt:Media>"
                    "<tt:PTZ><tt:XAddr>" +
                    base +
                    "/onvif/ptz_service</tt:XAddr></tt:PTZ>"
                    "</tds:Capabilities></tds:GetCapabilitiesResponse></s:Body></s:Envelope>";
            } else if (body.find("GetProfiles") != std::string::npos) {
                res.body =
                    "<s:Envelope><s:Body><trt:GetProfilesResponse>"
                    "<trt:Profiles token=\"Profile_1\"><tt:Name>Main</tt:Name>"
                    "<tt:VideoEncoderConfiguration><tt:Encoding>H264</tt:Encoding>"
                    "<tt:Resolution><tt:Width>1920</tt:Width><tt:Height>1080</tt:Height>"
                    "</tt:Resolution>"
                    "<tt:RateControl><tt:FrameRateLimit>25</tt:FrameRateLimit></tt:RateControl>"
                    "</tt:VideoEncoderConfiguration></trt:Profiles>"
                    "<trt:Profiles token=\"Profile_2\"><tt:Name>Sub</tt:Name>"
                    "<tt:VideoEncoderConfiguration><tt:Encoding>H264</tt:Encoding>"
                    "<tt:Resolution><tt:Width>640</tt:Width><tt:Height>360</tt:Height>"
                    "</tt:Resolution>"
                    "<tt:RateControl><tt:FrameRateLimit>15</tt:FrameRateLimit></tt:RateControl>"
                    "</tt:VideoEncoderConfiguration></trt:Profiles>"
                    "</trt:GetProfilesResponse></s:Body></s:Envelope>";
            } else if (body.find("GetStreamUri") != std::string::npos) {
                res.body =
                    "<s:Envelope><s:Body><trt:GetStreamUriResponse><trt:MediaUri>"
                    "<tt:Uri>rtsp://127.0.0.1:554/onvif/live</tt:Uri>"
                    "</trt:MediaUri></trt:GetStreamUriResponse></s:Body></s:Envelope>";
            } else if (body.find("ContinuousMove") != std::string::npos) {
                onvifPtzOk.store(true);
                res.body =
                    "<s:Envelope><s:Body><tptz:ContinuousMoveResponse/></s:Body></s:Envelope>";
            } else if (body.find("SystemReboot") != std::string::npos) {
                onvifRebootOk.store(true);
                res.body = "<s:Envelope><s:Body><tds:SystemRebootResponse/></s:Body></s:Envelope>";
            }
        }
        return res;
    }
};

} // namespace

TEST(OnvifAndIsapiTest, MockIsapiDigestAndPtzTimeFlow) {
    MockCameraServer mock;
    ASSERT_TRUE(mock.server.valid());
    const uint16_t port = mock.port;
    const nlohmann::json auth = {{"username", "admin"}, {"password", "cam12345"}};

    // Hikvision ISAPI Digest
    auto isapiRes = framedag_device::IsapiClient::probeDevice("127.0.0.1", port, 554, auth, 3000);
    ASSERT_TRUE(isapiRes.ok) << isapiRes.error;
    EXPECT_TRUE(mock.isapiAuthed.load());
    EXPECT_EQ(isapiRes.model, "DS-2CD3T47G2");
    EXPECT_EQ(isapiRes.serialNumber, "SN-HIK-999");
    ASSERT_EQ(isapiRes.channels.size(), 1u);
    ASSERT_EQ(isapiRes.channels[0].profiles.size(), 2u);
    EXPECT_EQ(isapiRes.channels[0].profiles[0]["uri"],
              "rtsp://127.0.0.1:554/Streaming/Channels/101");

    std::string msg;
    const framedag_device::PtzCommand ptz{
        .protocol = "hik_sadp",
        .host = "127.0.0.1",
        .port = port,
        .xaddr = "",
        .channelExternalId = "1",
        .channelNo = 1,
        .auth = auth,
        .action = "left",
        .speed = 0.6,
        .presetId = 1,
    };
    EXPECT_TRUE(framedag_device::IsapiClient::controlPtz(ptz, msg));
    EXPECT_TRUE(mock.isapiPtzOk.load());
    const framedag_device::MaintenanceRequest maint{
        .protocol = "hik_sadp",
        .host = "127.0.0.1",
        .port = port,
        .xaddr = "",
        .auth = auth,
        .action = "sync_time",
    };
    EXPECT_TRUE(framedag_device::IsapiClient::maintenance(maint, msg));
    EXPECT_TRUE(mock.isapiTimeOk.load());
}

TEST(OnvifAndIsapiTest, MockOnvifSoapProbePtzAndRebootFlow) {
    MockCameraServer mock;
    ASSERT_TRUE(mock.server.valid());
    const uint16_t port = mock.port;
    const nlohmann::json auth = {{"username", "admin"}, {"password", "cam12345"}};

    // ONVIF SOAP WS-UsernameToken Digest
    const std::string xaddr =
        "http://127.0.0.1:" + std::to_string(port) + "/onvif/device_service";
    auto onvifRes = framedag_device::OnvifClient::probeDevice(xaddr, port, auth, 3000);
    ASSERT_TRUE(onvifRes.ok) << onvifRes.error;
    EXPECT_TRUE(mock.onvifDigestSeen.load());
    EXPECT_EQ(onvifRes.vendor, "OnvifMock");
    EXPECT_EQ(onvifRes.model, "Dome-4K");
    EXPECT_TRUE(onvifRes.capabilities.value("ptz", false));
    ASSERT_EQ(onvifRes.channels.size(), 1u);
    ASSERT_EQ(onvifRes.channels[0].profiles.size(), 2u);
    EXPECT_EQ(onvifRes.channels[0].profiles[0]["uri"], "rtsp://127.0.0.1:554/onvif/live");

    std::string msg;
    const std::string ptzAddr = onvifRes.capabilities.value("ptzXAddr", "");
    const framedag_device::PtzCommand ptz{
        .protocol = "onvif",
        .host = "127.0.0.1",
        .port = port,
        .xaddr = ptzAddr,
        .channelExternalId = "Profile_1",
        .channelNo = 1,
        .auth = auth,
        .action = "right",
        .speed = 0.5,
        .presetId = 1,
    };
    EXPECT_TRUE(framedag_device::OnvifClient::controlPtz(ptz, msg));
    EXPECT_TRUE(mock.onvifPtzOk.load());
    const framedag_device::MaintenanceRequest maint{
        .protocol = "onvif",
        .host = "127.0.0.1",
        .port = port,
        .xaddr = xaddr,
        .auth = auth,
        .action = "reboot",
    };
    EXPECT_TRUE(framedag_device::OnvifClient::maintenance(maint, msg));
    EXPECT_TRUE(mock.onvifRebootOk.load());
}
