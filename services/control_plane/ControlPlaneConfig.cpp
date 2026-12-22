// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneConfig.h"

#include <cstdlib>
#include <filesystem>

namespace vision_cp {

namespace {
const char* getEnv(const char* name) {
    const char* v = std::getenv(name);
    return (v && *v) ? v : nullptr;
}
} // namespace

void ControlPlaneConfig::finalizeDefaults() {
    if (const char* envData = getEnv("VISION_DATA_DIR")) {
        dataDir = envData;
    }
    if (const char* envPwd = getEnv("VISION_ADMIN_PASSWORD")) {
        adminPassword = envPwd;
    }
    if (const char* envUser = getEnv("VISION_ADMIN_USER")) {
        adminUser = envUser;
    }
    if (const char* envIssuer = getEnv("VISION_OIDC_ISSUER")) {
        oidcIssuer = envIssuer;
    }
    if (const char* envClientId = getEnv("VISION_OIDC_CLIENT_ID")) {
        oidcClientId = envClientId;
    }
    if (const char* envClientSecret = getEnv("VISION_OIDC_CLIENT_SECRET")) {
        oidcClientSecret = envClientSecret;
    }
    if (dbPath.empty()) {
        dbPath = (std::filesystem::path(dataDir) / "vision.db").string();
    }
    if (jwtKeyPath.empty()) {
        jwtKeyPath = (std::filesystem::path(dataDir) / "jwt_ed25519.pem").string();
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
        } else {
            errorOut = "Unknown argument: " + arg;
            return false;
        }
    }
    finalizeDefaults();
    return true;
}

} // namespace vision_cp
