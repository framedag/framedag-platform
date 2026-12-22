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
    std::string dbPath;      // defaults to <dataDir>/vision.db
    std::string jwtKeyPath;  // defaults to <dataDir>/jwt_ed25519.pem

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
