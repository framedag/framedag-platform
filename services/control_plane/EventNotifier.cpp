// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "EventNotifier.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <optional>
#include <string_view>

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
#include "PolicyEngine.h"

namespace framedag_cp {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
namespace ssl = net::ssl;
using tcp = net::ip::tcp;

namespace {

std::string lower(std::string_view sv)
{
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string jsonStr(const nlohmann::json& j, const char* key, const std::string& fallback = {})
{
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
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

std::optional<uint16_t> parsePort(std::string_view text)
{
    if (text.empty()) return std::nullopt;
    uint32_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0 || value > 65535u) {
        return std::nullopt;
    }
    return static_cast<uint16_t>(value);
}

struct ParsedUrl {
    bool valid = false;
    bool tls = false;
    std::string scheme;
    std::string host;
    std::string port;
    uint16_t portNum = 0;
    std::string hostHeader;
    std::string target = "/";
};

ParsedUrl parseUrl(std::string_view url)
{
    ParsedUrl out;
    const auto sep = url.find("://");
    if (sep == std::string_view::npos) return out;
    out.scheme = lower(url.substr(0, sep));
    if (out.scheme == "http") {
        out.tls = false;
        out.port = "80";
        out.portNum = 80;
    } else if (out.scheme == "https") {
        out.tls = true;
        out.port = "443";
        out.portNum = 443;
    } else {
        return out;
    }

    const std::string_view rest = url.substr(sep + 3);
    const auto slash = rest.find('/');
    const std::string_view authority =
        slash == std::string_view::npos ? rest : rest.substr(0, slash);
    out.target = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    if (authority.empty()) return out;

    const auto at = authority.rfind('@');
    const std::string_view hostPort = at == std::string_view::npos ? authority : authority.substr(at + 1);
    if (hostPort.empty()) return out;

    std::string_view hostView;
    std::string_view portView;
    if (hostPort.front() == '[') {
        const auto close = hostPort.find(']');
        if (close == std::string_view::npos || close <= 1) return out;
        hostView = hostPort.substr(1, close - 1);
        if (close + 1 < hostPort.size()) {
            if (hostPort[close + 1] != ':') return out;
            portView = hostPort.substr(close + 2);
            if (portView.empty()) return out;
        }
    } else {
        const auto colon = hostPort.rfind(':');
        if (colon == std::string_view::npos) {
            hostView = hostPort;
        } else {
            if (hostPort.find(':') != colon) return out; // unbracketed IPv6 is invalid
            hostView = hostPort.substr(0, colon);
            portView = hostPort.substr(colon + 1);
            if (portView.empty()) return out;
        }
    }
    if (hostView.empty()) return out;
    out.host = std::string(hostView);
    if (!portView.empty()) {
        auto port = parsePort(portView);
        if (!port) return out;
        out.portNum = *port;
        out.port = std::string(portView);
    }
    const bool ipv6 = out.host.find(':') != std::string::npos;
    out.hostHeader = (ipv6 ? ("[" + out.host + "]") : out.host) + ":" + out.port;
    out.valid = true;
    return out;
}

// Reuse the synchronous I/O and TLS client contexts per worker thread to avoid
// reconstructing SSL_CTX and io_context on every delivery attempt.
net::io_context& threadIoContext()
{
    thread_local net::io_context ioc;
    return ioc;
}

ssl::context& threadSslContext()
{
    struct Holder {
        ssl::context ctx{ssl::context::tls_client};
        Holder() { ctx.set_default_verify_paths(); }
    };
    thread_local Holder holder;
    return holder.ctx;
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
    req.set(http::field::host, parsed.hostHeader);
    req.set(http::field::user_agent, "FrameDAG-Event-Dispatcher/1.0");
    req.set(http::field::content_type, "application/json");
    if (extraHeaders.is_object()) {
        for (const auto& [k, v] : extraHeaders.items()) {
            if (!v.is_string()) continue;
            const std::string key = lower(k);
            if (key == "host" || key == "content-type") continue;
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
    if (sub.contains("enabled")) {
        if (!sub["enabled"].is_boolean() || !sub["enabled"].get<bool>()) return false;
    }
    if (sub.contains("deploymentId") && !sub["deploymentId"].is_string()) return false;
    const std::string dep = jsonStr(sub, "deploymentId");
    if (!dep.empty() && dep != jsonStr(event, "deploymentId")) return false;

    if (sub.contains("minSeverity") && !sub["minSeverity"].is_string()) return false;
    const std::string minSev = jsonStr(sub, "minSeverity", "info");
    if (framedag_core::severityRank(jsonStr(event, "severity", "info")) <
        framedag_core::severityRank(minSev)) {
        return false;
    }

    if (sub.contains("categories")) {
        if (!sub["categories"].is_array()) return false;
        if (!sub["categories"].empty()) {
            const std::string cat = jsonStr(event, "category");
            bool ok = false;
            for (const auto& c : sub["categories"]) {
                if (c.is_string() && PolicyEngine::wildcardMatch(c.get<std::string>(), cat)) {
                    ok = true;
                    break;
                }
            }
            if (!ok) return false;
        }
    }
    if (sub.contains("eventTypes")) {
        if (!sub["eventTypes"].is_array()) return false;
        if (!sub["eventTypes"].empty()) {
            const std::string et = jsonStr(event, "eventType");
            const std::string kind = jsonStr(event, "kind");
            bool ok = false;
            for (const auto& t : sub["eventTypes"]) {
                if (!t.is_string()) continue;
                const std::string pat = t.get<std::string>();
                if (PolicyEngine::wildcardMatch(pat, et) || PolicyEngine::wildcardMatch(pat, kind) ||
                    pat == jsonStr(event, "category")) {
                    ok = true;
                    break;
                }
            }
            if (!ok) return false;
        }
    }
    return true;
}

nlohmann::json buildWebhookPayload(const nlohmann::json& event,
                                   const std::string& deliveryId,
                                   int attempt,
                                   int64_t nowMs)
{
    nlohmann::json ev = event;
    if (ev.is_object()) {
        if (ev.contains("snapshotPath")) ev.erase("snapshotPath");
        if (ev.contains("hasSnapshot") && ev["hasSnapshot"].is_boolean() &&
            ev["hasSnapshot"].get<bool>()) {
            ev["snapshotUrl"] = "/v1/events/" + jsonStr(ev, "id") + "/snapshot";
        }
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
                                   const std::string& deliveryId,
                                   const std::function<bool()>& shouldCancel)
{
    WebhookPostResult result;
    const ParsedUrl parsed = parseUrl(url);
    if (!parsed.valid) {
        result.error = "invalid webhook url";
        return result;
    }
    auto cancelled = [&] { return shouldCancel && shouldCancel(); };
    if (cancelled()) {
        result.error = "cancelled";
        return result;
    }
    try {
        net::io_context& ioc = threadIoContext();
        tcp::resolver resolver(ioc);
        boost::system::error_code resolveEc;
        const auto endpoints = resolver.resolve(parsed.host, parsed.port, resolveEc);
        if (resolveEc) {
            result.error = "resolve failed: " + resolveEc.message();
            return result;
        }
        const auto timeout = std::chrono::milliseconds(std::max(100, timeoutMs));
        http::response<http::string_body> res;

        if (!parsed.tls) {
            beast::tcp_stream stream(ioc);
            stream.expires_after(timeout);
            stream.connect(endpoints);
            if (cancelled()) {
                result.error = "cancelled";
                return result;
            }
            http::request<http::string_body> req{http::verb::post, parsed.target, 11};
            prepareRequestHeaders(req, parsed, body, secret, extraHeaders, eventId, eventType,
                                  deliveryId);
            stream.expires_after(timeout);
            http::write(stream, req);
            if (cancelled()) {
                result.error = "cancelled";
                return result;
            }
            beast::flat_buffer buf;
            stream.expires_after(timeout);
            http::read(stream, buf, res);
            boost::system::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        } else {
            beast::ssl_stream<beast::tcp_stream> stream(ioc, threadSslContext());
            stream.set_verify_mode(ssl::verify_peer);
            stream.set_verify_callback(ssl::host_name_verification(parsed.host));
            if (!SSL_set_tlsext_host_name(stream.native_handle(), parsed.host.c_str())) {
                result.error = "failed to set TLS SNI hostname";
                return result;
            }
            beast::get_lowest_layer(stream).expires_after(timeout);
            beast::get_lowest_layer(stream).connect(endpoints);
            if (cancelled()) {
                result.error = "cancelled";
                return result;
            }
            beast::get_lowest_layer(stream).expires_after(timeout);
            stream.handshake(ssl::stream_base::client);
            http::request<http::string_body> req{http::verb::post, parsed.target, 11};
            prepareRequestHeaders(req, parsed, body, secret, extraHeaders, eventId, eventType,
                                  deliveryId);
            beast::get_lowest_layer(stream).expires_after(timeout);
            http::write(stream, req);
            if (cancelled()) {
                result.error = "cancelled";
                return result;
            }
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
