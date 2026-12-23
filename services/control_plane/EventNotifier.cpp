// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "EventNotifier.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <sstream>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <openssl/ssl.h>

#include "Crypto.h"
#include "Event.h"

namespace framedag_cp {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

namespace {

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool wildcardMatch(const std::string& pattern, const std::string& value)
{
    if (pattern.empty() || pattern == "*") return true;
    if (pattern == value) return true;
    if (pattern.size() > 1 && pattern.back() == '*') {
        return value.rfind(pattern.substr(0, pattern.size() - 1), 0) == 0;
    }
    return false;
}

std::string hexOf(std::string_view raw)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(raw.size() * 2);
    for (unsigned char c : raw) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0f]);
    }
    return out;
}

struct ParsedUrl {
    bool valid = false;
    bool tls = false;
    std::string scheme;
    std::string host;
    std::string port;
    std::string target = "/";
};

ParsedUrl parseUrl(const std::string& url)
{
    ParsedUrl out;
    const size_t sep = url.find("://");
    if (sep == std::string::npos) return out;
    out.scheme = lower(url.substr(0, sep));
    if (out.scheme == "http") {
        out.tls = false;
        out.port = "80";
    } else if (out.scheme == "https") {
        out.tls = true;
        out.port = "443";
    } else {
        return out;
    }
    const std::string rest = url.substr(sep + 3);
    const size_t slash = rest.find('/');
    const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    out.target = slash == std::string::npos ? "/" : rest.substr(slash);
    if (authority.empty()) return out;
    const size_t at = authority.rfind('@');
    const std::string hostPort = at == std::string::npos ? authority : authority.substr(at + 1);
    if (!hostPort.empty() && hostPort.front() == '[') {
        const size_t close = hostPort.find(']');
        if (close == std::string::npos) return out;
        out.host = hostPort.substr(1, close - 1);
        if (close + 1 < hostPort.size() && hostPort[close + 1] == ':') {
            out.port = hostPort.substr(close + 2);
        }
    } else {
        const size_t colon = hostPort.rfind(':');
        if (colon == std::string::npos) {
            out.host = hostPort;
        } else {
            out.host = hostPort.substr(0, colon);
            out.port = hostPort.substr(colon + 1);
        }
    }
    out.valid = !out.host.empty() && !out.port.empty();
    return out;
}

void prepareRequestHeaders(http::request<http::string_body>& req,
                           const ParsedUrl& parsed,
                           const std::string& body,
                           const std::string& secret,
                           const nlohmann::json& extraHeaders,
                           const std::string& eventId,
                           const std::string& eventType,
                           const std::string& deliveryId)
{
    req.set(http::field::host, parsed.host + ":" + parsed.port);
    req.set(http::field::user_agent, "FrameDAG-Event-Dispatcher/1.0");
    req.set(http::field::content_type, "application/json");
    if (extraHeaders.is_object()) {
        for (const auto& [k, v] : extraHeaders.items()) {
            if (!v.is_string()) continue;
            if (lower(k) == "host" || lower(k) == "content-type") continue;
            req.set(k, v.get<std::string>());
        }
    }
    if (!eventId.empty()) req.set("X-FrameDAG-Event-Id", eventId);
    if (!eventType.empty()) req.set("X-FrameDAG-Event-Type", eventType);
    if (!deliveryId.empty()) req.set("X-FrameDAG-Delivery-Id", deliveryId);
    if (!secret.empty()) {
        const std::string sig =
            "sha256=" + hexOf(framedag_auth::hmacSha256Raw(secret, body));
        req.set("X-FrameDAG-Signature", sig);
    }
    req.body() = body;
    req.prepare_payload();
}

} // namespace

bool eventSubscriptionMatches(const nlohmann::json& sub, const nlohmann::json& event)
{
    if (!sub.is_object() || !event.is_object()) return false;
    if (sub.contains("enabled") && !sub["enabled"].get<bool>()) return false;
    const std::string dep = sub.value("deploymentId", "");
    if (!dep.empty() && dep != event.value("deploymentId", "")) return false;
    const std::string minSev = sub.value("minSeverity", "info");
    if (framedag_core::severityRank(event.value("severity", "info")) <
        framedag_core::severityRank(minSev)) {
        return false;
    }
    if (sub.contains("categories") && sub["categories"].is_array() &&
        !sub["categories"].empty()) {
        const std::string cat = event.value("category", "");
        bool ok = false;
        for (const auto& c : sub["categories"]) {
            if (c.is_string() && wildcardMatch(c.get<std::string>(), cat)) {
                ok = true;
                break;
            }
        }
        if (!ok) return false;
    }
    if (sub.contains("eventTypes") && sub["eventTypes"].is_array() &&
        !sub["eventTypes"].empty()) {
        const std::string et = event.value("eventType", "");
        const std::string kind = event.value("kind", "");
        bool ok = false;
        for (const auto& t : sub["eventTypes"]) {
            if (!t.is_string()) continue;
            const std::string pat = t.get<std::string>();
            if (wildcardMatch(pat, et) || wildcardMatch(pat, kind) ||
                pat == event.value("category", "")) {
                ok = true;
                break;
            }
        }
        if (!ok) return false;
    }
    return true;
}

nlohmann::json buildWebhookPayload(const nlohmann::json& event,
                                   const std::string& deliveryId,
                                   int attempt,
                                   int64_t nowMs)
{
    nlohmann::json ev = event;
    if (ev.contains("snapshotPath")) ev.erase("snapshotPath");
    if (ev.value("hasSnapshot", false)) {
        ev["snapshotUrl"] = "/v1/events/" + ev.value("id", "") + "/snapshot";
    }
    return nlohmann::json{
        {"schemaVersion", "1.0"},
        {"type", "event"},
        {"delivery", {{"id", deliveryId}, {"attempt", attempt}, {"timestampMs", nowMs}}},
        {"event", ev},
    };
}

WebhookPostResult postEventWebhook(const std::string& url,
                                   const std::string& body,
                                   const std::string& secret,
                                   const nlohmann::json& extraHeaders,
                                   int timeoutMs,
                                   const std::string& eventId,
                                   const std::string& eventType,
                                   const std::string& deliveryId)
{
    WebhookPostResult result;
    const ParsedUrl parsed = parseUrl(url);
    if (!parsed.valid) {
        result.error = "invalid webhook url";
        return result;
    }
    try {
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        const auto endpoints = resolver.resolve(parsed.host, parsed.port);
        const auto timeout = std::chrono::milliseconds(std::max(100, timeoutMs));
        http::response<http::string_body> res;

        if (!parsed.tls) {
            beast::tcp_stream stream(ioc);
            stream.expires_after(timeout);
            stream.connect(endpoints);
            http::request<http::string_body> req{http::verb::post, parsed.target, 11};
            prepareRequestHeaders(req, parsed, body, secret, extraHeaders, eventId, eventType,
                                  deliveryId);
            stream.expires_after(timeout);
            http::write(stream, req);
            beast::flat_buffer buf;
            stream.expires_after(timeout);
            http::read(stream, buf, res);
            boost::system::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        } else {
            ssl::context ctx(ssl::context::tls_client);
            ctx.set_default_verify_paths();
            beast::ssl_stream<beast::tcp_stream> stream(ioc, ctx);
            stream.set_verify_mode(ssl::verify_peer);
            stream.set_verify_callback(ssl::host_name_verification(parsed.host));
            if (!SSL_set_tlsext_host_name(stream.native_handle(), parsed.host.c_str())) {
                result.error = "failed to set TLS SNI hostname";
                return result;
            }
            beast::get_lowest_layer(stream).expires_after(timeout);
            beast::get_lowest_layer(stream).connect(endpoints);
            beast::get_lowest_layer(stream).expires_after(timeout);
            stream.handshake(ssl::stream_base::client);
            http::request<http::string_body> req{http::verb::post, parsed.target, 11};
            prepareRequestHeaders(req, parsed, body, secret, extraHeaders, eventId, eventType,
                                  deliveryId);
            beast::get_lowest_layer(stream).expires_after(timeout);
            http::write(stream, req);
            beast::flat_buffer buf;
            beast::get_lowest_layer(stream).expires_after(timeout);
            http::read(stream, buf, res);
            boost::system::error_code ec;
            stream.shutdown(ec);
        }

        result.httpStatus = static_cast<int>(res.result_int());
        result.responseBody = res.body();
        if (result.responseBody.size() > 2048) result.responseBody.resize(2048);
        result.ok = result.httpStatus >= 200 && result.httpStatus < 300;
        if (!result.ok) result.error = "HTTP " + std::to_string(result.httpStatus);
    } catch (const std::exception& ex) {
        result.error = ex.what();
    }
    return result;
}

} // namespace framedag_cp
