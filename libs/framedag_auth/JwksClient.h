// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_AUTH_JWKS_CLIENT_H_
#define FRAMEDAG_AUTH_JWKS_CLIENT_H_

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "Jwt.h"

namespace framedag_auth {

struct OidcDiscoveryDoc {
    std::string issuer;
    std::string jwksUri;
    std::string authorizationEndpoint;
    std::string tokenEndpoint;
    std::string userinfoEndpoint;
};

struct HttpJsonResult {
    bool ok = false;
    int statusCode = 0;
    nlohmann::json body;
    std::string error;
};

HttpJsonResult httpGetJson(const std::string& url,
                           int timeoutMs = 4000,
                           bool tlsVerify = true);

HttpJsonResult httpPostFormJson(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& formFields,
    int timeoutMs = 4000,
    bool tlsVerify = true);

std::optional<OidcDiscoveryDoc> fetchOidcDiscovery(const std::string& issuer,
                                                   int timeoutMs = 4000,
                                                   bool tlsVerify = true,
                                                   std::string* errorOut = nullptr);

class JwksClient {
public:
    struct Options {
        std::string jwksUri;
        std::string oidcIssuer;
        std::string staticJwksJson;
        int cacheTtlSec = 300;
        int refreshCooldownSec = 10;
        int httpTimeoutMs = 4000;
        bool tlsVerify = true;
    };

    explicit JwksClient(Options opts);

    bool refresh(bool force, std::string& errorOut);
    std::optional<nlohmann::json> getJwks(std::string& errorOut);
    std::optional<OidcDiscoveryDoc> discovery(std::string& errorOut);

    bool verifyJwt(std::string_view token,
                   const JwtVerifyOptions& opts,
                   nlohmann::json& payloadOut,
                   std::string& errorOut);

private:
    Options m_opts;
    mutable std::mutex m_mutex;
    std::optional<nlohmann::json> m_cachedJwks;
    std::optional<OidcDiscoveryDoc> m_discovery;
    std::chrono::steady_clock::time_point m_lastFetch{};
    bool m_hasFetched = false;
};

} // namespace framedag_auth

#endif // FRAMEDAG_AUTH_JWKS_CLIENT_H_
