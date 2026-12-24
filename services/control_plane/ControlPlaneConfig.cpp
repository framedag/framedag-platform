// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneConfig.h"

#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string_view>

namespace framedag_cp {

namespace {

enum CliOverride : uint32_t {
    kCliHttpHost = 1u << 0,
    kCliHttpPort = 1u << 1,
    kCliGrpcHost = 1u << 2,
    kCliGrpcPort = 1u << 3,
    kCliDataDir = 1u << 4,
    kCliDbPath = 1u << 5,
    kCliJwtKeyPath = 1u << 6,
    kCliAdminUser = 1u << 7,
    kCliAdminPassword = 1u << 8,
    kCliOidcIssuer = 1u << 9,
    kCliOidcAudience = 1u << 10,
    kCliOidcClientId = 1u << 11,
    kCliOidcClientSecret = 1u << 12,
    kCliOidcJwksUri = 1u << 13,
    kCliStaticJwks = 1u << 14,
    kCliCredentialKeyPath = 1u << 15,
    kCliGbPassword = 1u << 16,
    kCliGbSipId = 1u << 17,
    kCliCookieSecure = 1u << 18,
    kCliFramedagManagementUrl = 1u << 19,
    kCliFramedagApiKey = 1u << 20,
    kCliMediaInputPolicy = 1u << 21,
    kCliMediaStorageDir = 1u << 22,
    kCliMediaPublicBaseUrl = 1u << 23,
};

std::optional<std::string_view> getEnv(std::string_view name) {
    const std::string key(name);
    const char* v = std::getenv(key.c_str());
    if (!v || !*v) return std::nullopt;
    return std::string_view(v);
}

// Parses a full TCP/UDP port in [0, 65535] with std::from_chars.
std::optional<uint16_t> parsePort(std::string_view text) {
    if (text.empty()) return std::nullopt;
    uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value > 65535u) {
        return std::nullopt;
    }
    return static_cast<uint16_t>(value);
}

std::string derivePath(std::string_view dataDir, std::string_view fileName) {
    return (std::filesystem::path(dataDir) / fileName).string();
}

} // namespace

void ControlPlaneConfig::finalizeDefaults() {
    auto applyEnv = [this](uint32_t flag, std::string_view name, std::string& target) {
        if ((m_cliOverrides & flag) != 0) return;
        if (auto env = getEnv(name)) target.assign(*env);
    };

    applyEnv(kCliDataDir, "FRAMEDAG_DATA_DIR", dataDir);
    applyEnv(kCliAdminPassword, "FRAMEDAG_ADMIN_PASSWORD", adminPassword);
    applyEnv(kCliAdminUser, "FRAMEDAG_ADMIN_USER", adminUser);
    applyEnv(kCliOidcIssuer, "FRAMEDAG_OIDC_ISSUER", oidcIssuer);
    applyEnv(kCliOidcClientId, "FRAMEDAG_OIDC_CLIENT_ID", oidcClientId);
    applyEnv(kCliOidcClientSecret, "FRAMEDAG_OIDC_CLIENT_SECRET", oidcClientSecret);
    applyEnv(kCliGbPassword, "FRAMEDAG_GB28181_PASSWORD", gb28181Password);
    applyEnv(kCliGbSipId, "FRAMEDAG_GB28181_SIP_ID", gb28181SipId);
    applyEnv(kCliFramedagManagementUrl, "FRAMEDAG_MGMT_URL", framedagManagementUrl);
    applyEnv(kCliFramedagApiKey, "FRAMEDAG_MGMT_API_KEY", framedagApiKey);
    applyEnv(kCliMediaInputPolicy, "FRAMEDAG_MEDIA_INPUT_POLICY", mediaInputPolicy);
    applyEnv(kCliMediaStorageDir, "FRAMEDAG_MEDIA_STORAGE_DIR", mediaStorageDir);
    applyEnv(kCliMediaPublicBaseUrl, "FRAMEDAG_MEDIA_PUBLIC_BASE_URL", mediaPublicBaseUrl);

    if (dbPath.empty()) {
        dbPath = derivePath(dataDir, "framedag.db");
    }
    if (jwtKeyPath.empty()) {
        jwtKeyPath = derivePath(dataDir, "jwt_ed25519.pem");
    }
    if (credentialKeyPath.empty()) {
        credentialKeyPath = derivePath(dataDir, "device_master.key");
    }
    if (mediaStorageDir.empty()) {
        mediaStorageDir = derivePath(dataDir, "media");
    }
    if (oidcAudience.empty()) {
        oidcAudience = oidcClientId;
    }
    if ((m_cliOverrides & kCliCookieSecure) == 0 &&
        (httpHost == "127.0.0.1" || httpHost == "localhost" || httpHost == "::1")) {
        // Local HTTP development binds cannot use Secure cookies; production
        // non-loopback binds keep the secure default.
        cookieSecure = false;
    }
}

bool ControlPlaneConfig::validate(std::string& errorOut) const {
    if (adminUser.empty()) {
        errorOut = "Admin user must not be empty";
        return false;
    }
    if (adminPassword.empty()) {
        errorOut = "Admin password is required (set --admin-password or FRAMEDAG_ADMIN_PASSWORD)";
        return false;
    }
    if (gb28181Enabled && gb28181Password.empty()) {
        errorOut = "GB28181 is enabled but no password configured "
                   "(set --gb28181-password / FRAMEDAG_GB28181_PASSWORD or disable it)";
        return false;
    }
    return true;
}

bool ControlPlaneConfig::applyArgs(int argc, char* argv[], std::string& errorOut) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i] ? std::string_view(argv[i]) : std::string_view{};
        auto needVal = [&](std::string_view flag) -> std::optional<std::string_view> {
            if (i + 1 >= argc || !argv[i + 1]) {
                errorOut = "Missing value for " + std::string(flag);
                return std::nullopt;
            }
            return std::string_view(argv[++i]);
        };
        auto parsePortFlag = [&](uint32_t flag, uint16_t& target) -> bool {
            const auto v = needVal(arg);
            if (!v) return false;
            const auto port = parsePort(*v);
            if (!port) {
                errorOut = "Invalid port for " + std::string(arg) + ": " + std::string(*v) +
                           " (expected 0-65535)";
                return false;
            }
            target = *port;
            m_cliOverrides |= flag;
            return true;
        };

        if (arg == "--host") {
            const auto v = needVal(arg);
            if (!v) return false;
            httpHost.assign(*v);
            m_cliOverrides |= kCliHttpHost;
        } else if (arg == "--port") {
            if (!parsePortFlag(kCliHttpPort, httpPort)) return false;
        } else if (arg == "--grpc-host") {
            const auto v = needVal(arg);
            if (!v) return false;
            grpcHost.assign(*v);
            m_cliOverrides |= kCliGrpcHost;
        } else if (arg == "--grpc-port") {
            if (!parsePortFlag(kCliGrpcPort, grpcPort)) return false;
        } else if (arg == "--data-dir") {
            const auto v = needVal(arg);
            if (!v) return false;
            dataDir.assign(*v);
            m_cliOverrides |= kCliDataDir;
            // Re-derive generated paths from the CLI data directory unless
            // explicitly provided via --db/--jwt-key/--credential-key.
            if ((m_cliOverrides & kCliDbPath) == 0) dbPath.clear();
            if ((m_cliOverrides & kCliJwtKeyPath) == 0) jwtKeyPath.clear();
            if ((m_cliOverrides & kCliCredentialKeyPath) == 0) credentialKeyPath.clear();
            if ((m_cliOverrides & kCliMediaStorageDir) == 0) mediaStorageDir.clear();
        } else if (arg == "--db") {
            const auto v = needVal(arg);
            if (!v) return false;
            dbPath.assign(*v);
            m_cliOverrides |= kCliDbPath;
        } else if (arg == "--jwt-key") {
            const auto v = needVal(arg);
            if (!v) return false;
            jwtKeyPath.assign(*v);
            m_cliOverrides |= kCliJwtKeyPath;
        } else if (arg == "--admin-user") {
            const auto v = needVal(arg);
            if (!v) return false;
            adminUser.assign(*v);
            m_cliOverrides |= kCliAdminUser;
        } else if (arg == "--admin-password") {
            const auto v = needVal(arg);
            if (!v) return false;
            adminPassword.assign(*v);
            m_cliOverrides |= kCliAdminPassword;
        } else if (arg == "--oidc-issuer") {
            const auto v = needVal(arg);
            if (!v) return false;
            oidcIssuer.assign(*v);
            m_cliOverrides |= kCliOidcIssuer;
        } else if (arg == "--oidc-audience") {
            const auto v = needVal(arg);
            if (!v) return false;
            oidcAudience.assign(*v);
            m_cliOverrides |= kCliOidcAudience;
        } else if (arg == "--oidc-client-id") {
            const auto v = needVal(arg);
            if (!v) return false;
            oidcClientId.assign(*v);
            m_cliOverrides |= kCliOidcClientId;
        } else if (arg == "--oidc-client-secret") {
            const auto v = needVal(arg);
            if (!v) return false;
            oidcClientSecret.assign(*v);
            m_cliOverrides |= kCliOidcClientSecret;
        } else if (arg == "--oidc-jwks-uri") {
            const auto v = needVal(arg);
            if (!v) return false;
            oidcJwksUri.assign(*v);
            m_cliOverrides |= kCliOidcJwksUri;
        } else if (arg == "--static-jwks") {
            const auto v = needVal(arg);
            if (!v) return false;
            staticJwksJson.assign(*v);
            m_cliOverrides |= kCliStaticJwks;
        } else if (arg == "--cookie-secure") {
            cookieSecure = true;
            m_cliOverrides |= kCliCookieSecure;
        } else if (arg == "--gb28181-enable") {
            gb28181Enabled = true;
        } else if (arg == "--credential-key") {
            const auto v = needVal(arg);
            if (!v) return false;
            credentialKeyPath.assign(*v);
            m_cliOverrides |= kCliCredentialKeyPath;
        } else if (arg == "--gb28181-disable") {
            gb28181Enabled = false;
        } else if (arg == "--gb28181-host") {
            const auto v = needVal(arg);
            if (!v) return false;
            gb28181Host.assign(*v);
        } else if (arg == "--gb28181-port") {
            if (!parsePortFlag(0, gb28181Port)) return false;
            gb28181ExplicitPort = true;
        } else if (arg == "--gb28181-sip-id") {
            const auto v = needVal(arg);
            if (!v) return false;
            gb28181SipId.assign(*v);
            m_cliOverrides |= kCliGbSipId;
        } else if (arg == "--gb28181-realm") {
            const auto v = needVal(arg);
            if (!v) return false;
            gb28181Realm.assign(*v);
        } else if (arg == "--gb28181-password") {
            const auto v = needVal(arg);
            if (!v) return false;
            gb28181Password.assign(*v);
            m_cliOverrides |= kCliGbPassword;
        } else if (arg == "--gb28181-auto-adopt") {
            gb28181AutoAdopt = true;
        } else if (arg == "--framedag-management") {
            const auto v = needVal(arg);
            if (!v) return false;
            framedagManagementUrl.assign(*v);
            m_cliOverrides |= kCliFramedagManagementUrl;
        } else if (arg == "--framedag-api-key") {
            const auto v = needVal(arg);
            if (!v) return false;
            framedagApiKey.assign(*v);
            m_cliOverrides |= kCliFramedagApiKey;
        } else if (arg == "--media-input-policy") {
            const auto v = needVal(arg);
            if (!v) return false;
            mediaInputPolicy.assign(*v);
            m_cliOverrides |= kCliMediaInputPolicy;
        } else if (arg == "--media-storage-dir") {
            const auto v = needVal(arg);
            if (!v) return false;
            mediaStorageDir.assign(*v);
            m_cliOverrides |= kCliMediaStorageDir;
        } else if (arg == "--media-public-base-url") {
            const auto v = needVal(arg);
            if (!v) return false;
            mediaPublicBaseUrl.assign(*v);
            m_cliOverrides |= kCliMediaPublicBaseUrl;
        } else {
            errorOut = "Unknown argument: " + std::string(arg);
            return false;
        }
    }
    finalizeDefaults();
    return true;
}

} // namespace framedag_cp
