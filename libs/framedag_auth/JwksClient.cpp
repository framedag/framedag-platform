// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

#include "JwksClient.h"

#include <cctype>
#include <fstream>
#include <sstream>

#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <openssl/ssl.h>

namespace framedag_auth {

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace ssl = boost::asio::ssl;
using tcp = boost::asio::ip::tcp;

struct ParsedUrl {
    std::string scheme;
    std::string host;
    std::string port;
    std::string target;
};

std::optional<ParsedUrl> parseUrl(const std::string& url)
{
    const size_t schemePos = url.find("://");
    if (schemePos == std::string::npos) {
        return std::nullopt;
    }
    ParsedUrl out;
    out.scheme = url.substr(0, schemePos);
    for (char& c : out.scheme) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const std::string rest = url.substr(schemePos + 3);
    if (out.scheme == "file") {
        out.target = rest;
        return out;
    }
    if (out.scheme != "http" && out.scheme != "https") {
        return std::nullopt;
    }
    const size_t pathPos = rest.find('/');
    const std::string authority = pathPos == std::string::npos ? rest : rest.substr(0, pathPos);
    out.target = pathPos == std::string::npos ? "/" : rest.substr(pathPos);

    if (authority.empty()) {
        return std::nullopt;
    }
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos) return std::nullopt;
        out.host = authority.substr(1, close - 1);
        if (close + 1 < authority.size() && authority[close + 1] == ':') {
            out.port = authority.substr(close + 2);
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            out.host = authority.substr(0, colon);
            out.port = authority.substr(colon + 1);
        } else {
            out.host = authority;
        }
    }
    if (out.port.empty()) {
        out.port = (out.scheme == "https") ? "443" : "80";
    }
    return out;
}

std::string urlEncode(std::string_view s)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

HttpJsonResult performHttpRequest(const std::string& url,
                                  http::verb method,
                                  const std::string& contentType,
                                  const std::string& body,
                                  int timeoutMs,
                                  bool tlsVerify)
{
    HttpJsonResult result;
    auto parsed = parseUrl(url);
    if (!parsed) {
        result.error = "invalid URL: " + url;
        return result;
    }

    if (parsed->scheme == "file" && method == http::verb::get) {
        std::ifstream ifs(parsed->target);
        if (!ifs) {
            result.error = "failed to open file: " + parsed->target;
            return result;
        }
        std::ostringstream oss;
        oss << ifs.rdbuf();
        auto json = nlohmann::json::parse(oss.str(), nullptr, false);
        if (json.is_discarded()) {
            result.error = "invalid JSON in file: " + parsed->target;
            return result;
        }
        result.ok = true;
        result.statusCode = 200;
        result.body = std::move(json);
        return result;
    }

    try {
        boost::asio::io_context ioc;
        tcp::resolver resolver(ioc);
        auto endpoints = resolver.resolve(parsed->host, parsed->port);

        http::request<http::string_body> req{method, parsed->target, 11};
        const bool defaultPort =
            (parsed->scheme == "https" && parsed->port == "443") ||
            (parsed->scheme == "http" && parsed->port == "80");
        req.set(http::field::host,
                defaultPort ? parsed->host : (parsed->host + ":" + parsed->port));
        req.set(http::field::accept, "application/json");
        req.set(http::field::user_agent, "FrameDAG-Auth/1.0");
        if (!contentType.empty()) {
            req.set(http::field::content_type, contentType);
        }
        if (!body.empty()) {
            req.body() = body;
            req.prepare_payload();
        }

        beast::flat_buffer buffer;
        http::response<http::string_body> res;
        const auto timeout = std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 4000);

        if (parsed->scheme == "https") {
            ssl::context sslCtx(ssl::context::tls_client);
            if (tlsVerify) {
                sslCtx.set_default_verify_paths();
                sslCtx.set_verify_mode(ssl::verify_peer);
            } else {
                sslCtx.set_verify_mode(ssl::verify_none);
            }
            beast::ssl_stream<beast::tcp_stream> stream(ioc, sslCtx);
            if (SSL_set_tlsext_host_name(stream.native_handle(), parsed->host.c_str()) != 1) {
                result.error = "failed to set TLS SNI hostname";
                return result;
            }
            if (tlsVerify) {
                stream.set_verify_callback(
                    ssl::host_name_verification(parsed->host));
            }
            beast::get_lowest_layer(stream).expires_after(timeout);
            beast::get_lowest_layer(stream).connect(endpoints);
            stream.handshake(ssl::stream_base::client);
            http::write(stream, req);
            http::read(stream, buffer, res);
            beast::error_code ec;
            stream.shutdown(ec);
        } else {
            beast::tcp_stream stream(ioc);
            stream.expires_after(timeout);
            stream.connect(endpoints);
            http::write(stream, req);
            http::read(stream, buffer, res);
            beast::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        }

        result.statusCode = static_cast<int>(res.result_int());
        auto parsedJson = nlohmann::json::parse(res.body(), nullptr, false);
        if (parsedJson.is_discarded()) {
            result.error = "non-JSON response (HTTP " + std::to_string(result.statusCode) + ")";
            return result;
        }
        result.body = std::move(parsedJson);
        result.ok = (result.statusCode >= 200 && result.statusCode < 300);
        if (!result.ok) {
            std::string err = "HTTP " + std::to_string(result.statusCode);
            if (result.body.is_object()) {
                if (result.body.contains("error_description") &&
                    result.body["error_description"].is_string()) {
                    err = result.body["error_description"].get<std::string>();
                } else if (result.body.contains("error") && result.body["error"].is_string()) {
                    err = result.body["error"].get<std::string>();
                }
            }
            result.error = std::move(err);
        }
        return result;
    } catch (const std::exception& ex) {
        result.error = ex.what();
        return result;
    }
}

std::string stripTrailingSlash(std::string s)
{
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

} // namespace

HttpJsonResult httpGetJson(const std::string& url, int timeoutMs, bool tlsVerify)
{
    return performHttpRequest(url, http::verb::get, "", "", timeoutMs, tlsVerify);
}

HttpJsonResult httpPostFormJson(
    const std::string& url,
    const std::vector<std::pair<std::string, std::string>>& formFields,
    int timeoutMs,
    bool tlsVerify)
{
    std::string body;
    for (size_t i = 0; i < formFields.size(); ++i) {
        if (i > 0) body.push_back('&');
        body += urlEncode(formFields[i].first) + "=" + urlEncode(formFields[i].second);
    }
    return performHttpRequest(
        url, http::verb::post, "application/x-www-form-urlencoded", body, timeoutMs, tlsVerify);
}

std::optional<OidcDiscoveryDoc> fetchOidcDiscovery(const std::string& issuer,
                                                   int timeoutMs,
                                                   bool tlsVerify,
                                                   std::string* errorOut)
{
    if (issuer.empty()) {
        if (errorOut) *errorOut = "empty OIDC issuer";
        return std::nullopt;
    }
    const std::string url = stripTrailingSlash(issuer) + "/.well-known/openid-configuration";
    auto res = httpGetJson(url, timeoutMs, tlsVerify);
    if (!res.ok || !res.body.is_object()) {
        if (errorOut) *errorOut = res.error.empty() ? "OIDC discovery failed" : res.error;
        return std::nullopt;
    }
    auto getString = [&](const char* key, const std::string& fallback = "") {
        if (!res.body.contains(key) || !res.body[key].is_string()) return fallback;
        return res.body[key].get<std::string>();
    };
    OidcDiscoveryDoc doc;
    doc.issuer = getString("issuer", issuer);
    doc.jwksUri = getString("jwks_uri");
    doc.authorizationEndpoint = getString("authorization_endpoint");
    doc.tokenEndpoint = getString("token_endpoint");
    doc.userinfoEndpoint = getString("userinfo_endpoint");
    if (doc.jwksUri.empty()) {
        if (errorOut) *errorOut = "OIDC discovery missing jwks_uri";
        return std::nullopt;
    }
    return doc;
}

JwksClient::JwksClient(Options opts)
    : m_opts(std::move(opts))
{
    if (!m_opts.staticJwksJson.empty()) {
        auto parsed = nlohmann::json::parse(m_opts.staticJwksJson, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_object() && parsed.contains("keys")) {
            m_cachedJwks = std::move(parsed);
            m_hasFetched = true;
            m_lastFetch = std::chrono::steady_clock::now();
        }
    }
}

std::optional<OidcDiscoveryDoc> JwksClient::discovery(std::string& errorOut)
{
    std::string issuer;
    int timeoutMs = 0;
    bool tlsVerify = true;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_discovery) return m_discovery;
        issuer = m_opts.oidcIssuer;
        timeoutMs = m_opts.httpTimeoutMs;
        tlsVerify = m_opts.tlsVerify;
    }
    if (issuer.empty()) {
        errorOut = "OIDC issuer not configured";
        return std::nullopt;
    }
    auto doc = fetchOidcDiscovery(issuer, timeoutMs, tlsVerify, &errorOut);
    if (doc) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_discovery = *doc;
        if (m_opts.jwksUri.empty()) m_opts.jwksUri = doc->jwksUri;
    }
    return doc;
}

bool JwksClient::refresh(bool force, std::string& errorOut)
{
    std::string jwksUri;
    std::string oidcIssuer;
    int timeoutMs = 0;
    bool tlsVerify = true;
    std::optional<OidcDiscoveryDoc> discovery;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_opts.staticJwksJson.empty() && m_cachedJwks) return true;
        const auto now = std::chrono::steady_clock::now();
        if (m_hasFetched) {
            const auto age = std::chrono::duration_cast<std::chrono::seconds>(now - m_lastFetch).count();
            if (!force && age < m_opts.cacheTtlSec) return m_cachedJwks.has_value();
            if (force && age < m_opts.refreshCooldownSec && m_cachedJwks.has_value()) return true;
        }
        jwksUri = m_opts.jwksUri;
        oidcIssuer = m_opts.oidcIssuer;
        timeoutMs = m_opts.httpTimeoutMs;
        tlsVerify = m_opts.tlsVerify;
        discovery = m_discovery;
    }

    std::string uri = jwksUri;
    if (uri.empty() && !oidcIssuer.empty()) {
        auto doc = fetchOidcDiscovery(oidcIssuer, timeoutMs, tlsVerify, &errorOut);
        if (!doc) return false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_discovery = *doc;
            m_opts.jwksUri = doc->jwksUri;
        }
        uri = doc->jwksUri;
    }
    if (uri.empty()) {
        errorOut = "JWKS URI not configured";
        return false;
    }

    auto res = httpGetJson(uri, timeoutMs, tlsVerify);
    if (!res.ok || !res.body.is_object() || !res.body.contains("keys") || !res.body["keys"].is_array()) {
        errorOut = res.error.empty() ? "invalid JWKS response" : res.error;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cachedJwks = std::move(res.body);
        m_lastFetch = std::chrono::steady_clock::now();
        m_hasFetched = true;
    }
    return true;
}

std::optional<nlohmann::json> JwksClient::getJwks(std::string& errorOut)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_cachedJwks) {
            if (!m_opts.staticJwksJson.empty()) return m_cachedJwks;
            const auto age = std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::steady_clock::now() - m_lastFetch)
                                 .count();
            if (age < m_opts.cacheTtlSec) return m_cachedJwks;
        }
    }
    if (!refresh(false, errorOut)) {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cachedJwks;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_cachedJwks;
}

bool JwksClient::verifyJwt(std::string_view token,
                           const JwtVerifyOptions& opts,
                           nlohmann::json& payloadOut,
                           std::string& errorOut)
{
    auto jwks = getJwks(errorOut);
    if (!jwks) {
        if (errorOut.empty()) errorOut = "JWKS unavailable";
        return false;
    }
    if (verifyJwtWithJwks(token, *jwks, opts, payloadOut, errorOut)) {
        return true;
    }
    // Retry once after refreshing JWKS in case of key rotation (unknown kid).
    if (m_opts.staticJwksJson.empty()) {
        std::string refreshErr;
        if (refresh(true, refreshErr)) {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_cachedJwks) {
                return verifyJwtWithJwks(token, *m_cachedJwks, opts, payloadOut, errorOut);
            }
        }
    }
    return false;
}

} // namespace framedag_auth
