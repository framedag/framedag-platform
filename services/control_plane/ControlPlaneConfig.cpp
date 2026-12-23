// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneConfig.h"

#include <cstdlib>
#include <filesystem>

namespace framedag_cp {

namespace {
const char* getEnv(const char* name) {
    const char* v = std::getenv(name);
    return (v && *v) ? v : nullptr;
}
} // namespace

void ControlPlaneConfig::finalizeDefaults() {
    if (const char* envData = getEnv("FRAMEDAG_DATA_DIR")) {
        dataDir = envData;
    }
    if (const char* envPwd = getEnv("FRAMEDAG_ADMIN_PASSWORD")) {
        adminPassword = envPwd;
    }
    if (const char* envUser = getEnv("FRAMEDAG_ADMIN_USER")) {
        adminUser = envUser;
    }
    if (const char* envIssuer = getEnv("FRAMEDAG_OIDC_ISSUER")) {
        oidcIssuer = envIssuer;
    }
    if (const char* envClientId = getEnv("FRAMEDAG_OIDC_CLIENT_ID")) {
        oidcClientId = envClientId;
    }
    if (const char* envClientSecret = getEnv("FRAMEDAG_OIDC_CLIENT_SECRET")) {
        oidcClientSecret = envClientSecret;
    }
    if (dbPath.empty()) {
        dbPath = (std::filesystem::path(dataDir) / "framedag.db").string();
    }
    if (jwtKeyPath.empty()) {
        jwtKeyPath = (std::filesystem::path(dataDir) / "jwt_ed25519.pem").string();
    }
    if (credentialKeyPath.empty()) {
        credentialKeyPath = (std::filesystem::path(dataDir) / "device_master.key").string();
    }
    if (const char* envGbPwd = getEnv("FRAMEDAG_GB28181_PASSWORD")) {
        gb28181Password = envGbPwd;
    }
    if (const char* envGbId = getEnv("FRAMEDAG_GB28181_SIP_ID")) {
        gb28181SipId = envGbId;
    }
    if (oidcAudience.empty()) {
        oidcAudience = oidcClientId;
    }
}

bool ControlPlaneConfig::applyArgs(int argc, char* argv[], std::string& errorOut) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto needVal = [&](const std::string& flag) -> const char* {
            if (i + 1 >= argc) {
                errorOut = "Missing value for " + flag;
                return nullptr;
            }
            return argv[++i];
        };

        if (arg == "--host") {
            const char* v = needVal(arg);
            if (!v) return false;
            httpHost = v;
        } else if (arg == "--port") {
            const char* v = needVal(arg);
            if (!v) return false;
            httpPort = static_cast<uint16_t>(std::stoi(v));
        } else if (arg == "--grpc-host") {
            const char* v = needVal(arg);
            if (!v) return false;
            grpcHost = v;
        } else if (arg == "--grpc-port") {
            const char* v = needVal(arg);
            if (!v) return false;
            grpcPort = static_cast<uint16_t>(std::stoi(v));
        } else if (arg == "--data-dir") {
            const char* v = needVal(arg);
            if (!v) return false;
            dataDir = v;
        } else if (arg == "--db") {
            const char* v = needVal(arg);
            if (!v) return false;
            dbPath = v;
        } else if (arg == "--jwt-key") {
            const char* v = needVal(arg);
            if (!v) return false;
            jwtKeyPath = v;
        } else if (arg == "--admin-user") {
            const char* v = needVal(arg);
            if (!v) return false;
            adminUser = v;
        } else if (arg == "--admin-password") {
            const char* v = needVal(arg);
            if (!v) return false;
            adminPassword = v;
        } else if (arg == "--oidc-issuer") {
            const char* v = needVal(arg);
            if (!v) return false;
            oidcIssuer = v;
        } else if (arg == "--oidc-audience") {
            const char* v = needVal(arg);
            if (!v) return false;
            oidcAudience = v;
        } else if (arg == "--oidc-client-id") {
            const char* v = needVal(arg);
            if (!v) return false;
            oidcClientId = v;
        } else if (arg == "--oidc-client-secret") {
            const char* v = needVal(arg);
            if (!v) return false;
            oidcClientSecret = v;
        } else if (arg == "--oidc-jwks-uri") {
            const char* v = needVal(arg);
            if (!v) return false;
            oidcJwksUri = v;
        } else if (arg == "--static-jwks") {
            const char* v = needVal(arg);
            if (!v) return false;
            staticJwksJson = v;
        } else if (arg == "--cookie-secure") {
            cookieSecure = true;
        } else if (arg == "--credential-key") {
            const char* v = needVal(arg);
            if (!v) return false;
            credentialKeyPath = v;
        } else if (arg == "--gb28181-disable") {
            gb28181Enabled = false;
        } else if (arg == "--gb28181-host") {
            const char* v = needVal(arg);
            if (!v) return false;
            gb28181Host = v;
        } else if (arg == "--gb28181-port") {
            const char* v = needVal(arg);
            if (!v) return false;
            gb28181Port = static_cast<uint16_t>(std::stoi(v));
            gb28181ExplicitPort = true;
        } else if (arg == "--gb28181-sip-id") {
            const char* v = needVal(arg);
            if (!v) return false;
            gb28181SipId = v;
        } else if (arg == "--gb28181-realm") {
            const char* v = needVal(arg);
            if (!v) return false;
            gb28181Realm = v;
        } else if (arg == "--gb28181-password") {
            const char* v = needVal(arg);
            if (!v) return false;
            gb28181Password = v;
        } else if (arg == "--gb28181-auto-adopt") {
            gb28181AutoAdopt = true;
        } else {
            errorOut = "Unknown argument: " + arg;
            return false;
        }
    }
    finalizeDefaults();
    return true;
}

} // namespace framedag_cp
