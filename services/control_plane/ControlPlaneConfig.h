// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_CONTROL_PLANE_CONFIG_H_
#define VISION_CONTROL_PLANE_CONFIG_H_

#include <cstdint>
#include <string>
#include <vector>

namespace vision_cp {

struct ControlPlaneConfig {
    std::string httpHost = "127.0.0.1";
    uint16_t httpPort = 4000;
    std::string grpcHost = "127.0.0.1";
    uint16_t grpcPort = 50081;

    std::string dataDir = "./vision_data";
    std::string dbPath;            // defaults to <dataDir>/vision.db
    std::string jwtKeyPath;        // defaults to <dataDir>/jwt_ed25519.pem
    std::string credentialKeyPath; // defaults to <dataDir>/device_master.key

    // GB/T 28181 native SIP server
    bool gb28181Enabled = true;
    std::string gb28181Host = "127.0.0.1";
    uint16_t gb28181Port = 5060;
    std::string gb28181SipId = "34020000002000000001";
    std::string gb28181Realm = "3402000000";
    std::string gb28181Password = "vision28181";
    int gb28181KeepaliveTimeoutSec = 180;
    bool gb28181AutoAdopt = false;
    bool gb28181ExplicitPort = false;

    std::string jwtIssuer = "visionflow-control-plane";
    std::string jwtAudience = "visionflow-studio";
    int accessTokenTtlSec = 900;      // 15m
    int refreshTokenTtlSec = 604800;  // 7d
    bool cookieSecure = false;

    std::string adminUser = "admin";
    std::string adminPassword = "vision-admin-change-me";

    std::string oidcIssuer;
    std::string oidcAudience;
    std::string oidcClientId;
    std::string oidcClientSecret;
    std::string oidcRedirectUri;
    std::string oidcJwksUri;
    std::string staticJwksJson;
    bool oidcTlsVerify = true;

    std::vector<std::string> corsOrigins = {
        "http://127.0.0.1:5173",
        "http://localhost:5173",
        "http://127.0.0.1:5174",
        "http://localhost:5174",
    };

    void finalizeDefaults();
    bool applyArgs(int argc, char* argv[], std::string& errorOut);
};

} // namespace vision_cp

#endif // VISION_CONTROL_PLANE_CONFIG_H_
