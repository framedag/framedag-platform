// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

namespace framedag_cp {

struct ControlPlaneConfig {
    std::string httpHost = "127.0.0.1";
    uint16_t httpPort = 4000;
    std::string grpcHost = "127.0.0.1";
    uint16_t grpcPort = 50081;

    std::string dataDir = "./framedag_data";
    std::string dbPath;            // defaults to <dataDir>/framedag.db
    std::string jwtKeyPath;        // defaults to <dataDir>/jwt_ed25519.pem
    std::string credentialKeyPath; // defaults to <dataDir>/device_master.key
    std::string mediaStorageDir;   // defaults to <dataDir>/media
    std::string mediaPublicBaseUrl; // optional external/CDN base for signed playback URLs

    // GB/T 28181 native SIP server (opt-in; requires explicit password when enabled)
    bool gb28181Enabled = false;
    std::string gb28181Host = "127.0.0.1";
    uint16_t gb28181Port = 5060;
    std::string gb28181SipId = "34020000002000000001";
    std::string gb28181Realm = "3402000000";
    std::string gb28181Password;
    std::chrono::seconds gb28181KeepaliveTimeout{180};
    bool gb28181AutoAdopt = false;
    bool gb28181ExplicitPort = false;

    std::string jwtIssuer = "framedag-control-plane";
    std::string jwtAudience = "framedag-studio";
    std::chrono::seconds accessTokenTtl{900};     // 15m
    std::chrono::seconds refreshTokenTtl{604800}; // 7d
    bool cookieSecure = true; // relaxed automatically for loopback dev binds unless --cookie-secure

    // FrameDAG media server integration (v2 PlatformAgent architecture)
    std::string framedagManagementUrl = "http://127.0.0.1:3000";
    std::string framedagApiKey;
    std::string mediaInputPolicy = "local"; // local | hybrid | framedag_only

    std::string adminUser = "admin";
    std::string adminPassword; // must be set via --admin-password or FRAMEDAG_ADMIN_PASSWORD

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

    // Applies environment overrides and derived defaults. Values explicitly set
    // through applyArgs (CLI) take precedence over environment variables.
    void finalizeDefaults();
    [[nodiscard]] bool validate(std::string& errorOut) const;
    bool applyArgs(int argc, char* argv[], std::string& errorOut);

private:
    // Bitmask of fields explicitly supplied on the command line.
    uint32_t m_cliOverrides = 0;
};

} // namespace framedag_cp
