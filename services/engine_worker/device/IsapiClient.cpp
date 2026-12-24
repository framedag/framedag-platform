// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "IsapiClient.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <ctime>
#include <map>
#include <sstream>
#include <string_view>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include "Crypto.h"
#include "XmlMini.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace framedag_device {

namespace {

struct HttpResult {
    int status = 0;
    std::string body;
    std::string wwwAuth;
    std::string error;
};

HttpResult sendRawHttp(http::verb method,
                       const std::string& host,
                       int port,
                       const std::string& target,
                       const std::string& body,
                       const std::string& contentType,
                       const std::string& authorization,
                       int timeoutMs) {
    HttpResult out;
    try {
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        auto results = resolver.resolve(host, std::to_string(port));

        beast::tcp_stream stream(ioc);
        stream.expires_after(std::chrono::milliseconds(std::max(1000, timeoutMs)));
        stream.connect(results);

        http::request<http::string_body> req{method, target, 11};
        req.set(http::field::host, host + ":" + std::to_string(port));
        req.set(http::field::user_agent, "FrameDAG-ISAPI/1.0");
        if (!authorization.empty()) req.set(http::field::authorization, authorization);
        if (!body.empty()) {
            req.set(http::field::content_type, contentType.empty() ? "application/xml" : contentType);
            req.body() = body;
            req.prepare_payload();
        }
        http::write(stream, req);

        beast::flat_buffer buf;
        http::response<http::string_body> res;
        http::read(stream, buf, res);

        out.status = static_cast<int>(res.result_int());
        out.body = res.body();
        if (auto it = res.find(http::field::www_authenticate); it != res.end()) {
            out.wwwAuth = std::string(it->value());
        }
        boost::system::error_code ec;
        stream.socket().shutdown(tcp::socket::shutdown_both, ec);
    } catch (const std::exception& e) {
        out.error = e.what();
    }
    return out;
}

HttpResult sendWithDigestAuth(http::verb method,
                              const std::string& host,
                              int port,
                              const std::string& target,
                              const std::string& body,
                              const std::string& username,
                              const std::string& password,
                              int timeoutMs) {
    auto res = sendRawHttp(method, host, port, target, body, "application/xml", "", timeoutMs);
    if (res.status == 401 && !username.empty() && !res.wwwAuth.empty()) {
        const std::string authHeader = IsapiClient::buildDigestAuthHeader(
            std::string(http::to_string(method)), target, username, password, res.wwwAuth,
            framedag_auth::randomHex(8));
        if (!authHeader.empty()) {
            res = sendRawHttp(method, host, port, target, body, "application/xml", authHeader, timeoutMs);
        }
    }
    return res;
}

char asciiLowerChar(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (asciiLowerChar(a[i]) != asciiLowerChar(b[i])) return false;
    }
    return true;
}

std::string parseDigestParam(std::string_view hdr, std::string_view key) {
    size_t i = 0;
    while (i < hdr.size()) {
        while (i < hdr.size() &&
               (hdr[i] == ' ' || hdr[i] == '\t' || hdr[i] == ',' || hdr[i] == '\r' ||
                hdr[i] == '\n')) {
            ++i;
        }
        if (i >= hdr.size()) break;
        const size_t nameStart = i;
        while (i < hdr.size() && hdr[i] != '=' && hdr[i] != ',' && hdr[i] != ' ' &&
               hdr[i] != '\t' && hdr[i] != '\r' && hdr[i] != '\n') {
            ++i;
        }
        const std::string_view name = hdr.substr(nameStart, i - nameStart);
        while (i < hdr.size() && (hdr[i] == ' ' || hdr[i] == '\t')) ++i;
        if (name.empty() || i >= hdr.size() || hdr[i] != '=') {
            // Scheme token (e.g. "Digest") or malformed parameter; continue scanning.
            if (i == nameStart) ++i;
            continue;
        }
        ++i;
        while (i < hdr.size() && (hdr[i] == ' ' || hdr[i] == '\t')) ++i;
        if (i >= hdr.size()) return {};
        std::string value;
        if (hdr[i] == '"' || hdr[i] == '\'') {
            const char quote = hdr[i++];
            const size_t valueStart = i;
            while (i < hdr.size() && hdr[i] != quote) ++i;
            value.assign(hdr.substr(valueStart, i - valueStart));
            if (i < hdr.size()) ++i;
        } else {
            const size_t valueStart = i;
            while (i < hdr.size() && hdr[i] != ',' && hdr[i] != ' ' && hdr[i] != '\t' &&
                   hdr[i] != '\r' && hdr[i] != '\n') {
                ++i;
            }
            value.assign(hdr.substr(valueStart, i - valueStart));
        }
        if (equalsIgnoreCase(name, key)) return value;
    }
    return {};
}

std::string formatIsoUtcNow() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm utc{};
    if (!gmtime_r(&tt, &utc)) return {};
    std::array<char, 64> buf{};
    std::strftime(buf.data(), buf.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    return std::string(buf.data());
}

int parseIntOr(std::string_view s, int fallback) {
    if (s.empty()) return fallback;
    int value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return fallback;
    return value;
}

} // namespace

std::string IsapiClient::buildDigestAuthHeader(const std::string& method,
                                               const std::string& uri,
                                               const std::string& username,
                                               const std::string& password,
                                               const std::string& wwwAuthenticate,
                                               const std::string& cnonce,
                                               const std::string& nc) {
    if (wwwAuthenticate.find("Digest") == std::string::npos &&
        wwwAuthenticate.find("digest") == std::string::npos) {
        if (!username.empty()) {
            return "Basic " + framedag_auth::base64Encode(username + ":" + password);
        }
        return {};
    }
    const std::string realm = parseDigestParam(wwwAuthenticate, "realm");
    const std::string nonce = parseDigestParam(wwwAuthenticate, "nonce");
    const std::string qop = parseDigestParam(wwwAuthenticate, "qop");
    const std::string opaque = parseDigestParam(wwwAuthenticate, "opaque");

    const std::string ha1 = framedag_auth::md5Hex(username + ":" + realm + ":" + password);
    const std::string ha2 = framedag_auth::md5Hex(method + ":" + uri);

    const bool useAuthQop = (qop.find("auth") != std::string::npos);
    std::string response;
    if (useAuthQop) {
        response = framedag_auth::md5Hex(ha1 + ":" + nonce + ":" + nc + ":" + cnonce + ":auth:" + ha2);
    } else {
        response = framedag_auth::md5Hex(ha1 + ":" + nonce + ":" + ha2);
    }

    std::ostringstream oss;
    oss << "Digest username=\"" << username << "\", realm=\"" << realm << "\", nonce=\"" << nonce
        << "\", uri=\"" << uri << "\", response=\"" << response << "\"";
    if (useAuthQop) {
        oss << ", qop=auth, nc=" << nc << ", cnonce=\"" << cnonce << "\"";
    }
    if (!opaque.empty()) {
        oss << ", opaque=\"" << opaque << "\"";
    }
    return oss.str();
}

DeviceProbeResult IsapiClient::probeDevice(const std::string& host,
                                           int port,
                                           int rtspPort,
                                           const nlohmann::json& auth,
                                           int timeoutMs) {
    DeviceProbeResult res;
    const std::string user = auth.value("username", "");
    const std::string pass = auth.value("password", "");
    const int effPort = port > 0 ? port : 80;
    const int effRtsp = rtspPort > 0 ? rtspPort : 554;

    auto infoResp = sendWithDigestAuth(http::verb::get, host, effPort,
                                       "/ISAPI/System/deviceInfo", "", user, pass, timeoutMs);
    if (!infoResp.error.empty()) {
        res.error = "ISAPI connection failed: " + infoResp.error;
        return res;
    }
    if (infoResp.status == 401) {
        res.error = "ISAPI authentication failed (HTTP 401)";
        return res;
    }
    if (infoResp.status < 200 || infoResp.status >= 300) {
        res.error = "ISAPI deviceInfo HTTP " + std::to_string(infoResp.status);
        return res;
    }

    res.ok = true;
    res.vendor = "Hikvision";
    res.model = xml_mini::findFirstText(infoResp.body, "model");
    res.serialNumber = xml_mini::findFirstText(infoResp.body, "serialNumber");
    res.macAddress = xml_mini::findFirstText(infoResp.body, "macAddress");
    res.firmwareVersion = xml_mini::findFirstText(infoResp.body, "firmwareVersion");
    res.capabilities = {
        {"isapi", true},
        {"ptz", true},
        {"rtsp", true},
    };

    // Fetch channel names from NVR proxy list if present
    std::map<int, std::string> proxyNames;
    auto proxyResp = sendWithDigestAuth(http::verb::get, host, effPort,
                                        "/ISAPI/ContentMgmt/InputProxy/channels", "", user, pass, timeoutMs);
    if (proxyResp.status >= 200 && proxyResp.status < 300) {
        for (const auto& block : xml_mini::findAllBlocks(proxyResp.body, "InputProxyChannel", false)) {
            int chId = parseIntOr(xml_mini::findFirstText(block, "id"), 0);
            std::string name = xml_mini::findFirstText(block, "name");
            if (chId > 0 && !name.empty()) proxyNames[chId] = name;
        }
    }

    // Fetch streaming channels
    std::map<int, DeviceChannelInfo> chMap;
    auto stResp = sendWithDigestAuth(http::verb::get, host, effPort,
                                     "/ISAPI/Streaming/channels", "", user, pass, timeoutMs);
    if (stResp.status >= 200 && stResp.status < 300) {
        for (const auto& block : xml_mini::findAllBlocks(stResp.body, "StreamingChannel", false)) {
            const std::string idStr = xml_mini::findFirstText(block, "id");
            const int streamCode = parseIntOr(idStr, 0);
            if (streamCode <= 0) continue;
            const int chNo = streamCode >= 100 ? (streamCode / 100) : streamCode;
            const int subIdx = streamCode >= 100 ? (streamCode % 100) : 1;
            const std::string profile = (subIdx == 1) ? "main" : (subIdx == 2 ? "sub" : "third");
            const std::string codec = xml_mini::toLowerAscii(
                xml_mini::findFirstText(block, "videoCodecType"));
            const int w = parseIntOr(xml_mini::findFirstText(block, "videoResolutionWidth"), 1920);
            const int h = parseIntOr(xml_mini::findFirstText(block, "videoResolutionHeight"), 1080);
            const int maxFps = parseIntOr(xml_mini::findFirstText(block, "maxFrameRate"), 2500);
            const double fps = maxFps > 100 ? (maxFps / 100.0) : static_cast<double>(maxFps);

            auto& ch = chMap[chNo];
            if (ch.externalId.empty()) {
                ch.channelNo = chNo;
                ch.externalId = std::to_string(chNo);
                ch.name = proxyNames.count(chNo) ? proxyNames[chNo]
                                                 : ("Channel " + std::to_string(chNo));
                ch.status = "online";
                ch.ptzSupported = true;
            }
            const std::string uri = "rtsp://" + host + ":" + std::to_string(effRtsp) +
                                    "/Streaming/Channels/" + std::to_string(streamCode);
            ch.profiles.push_back({
                {"profile", profile},
                {"token", std::to_string(streamCode)},
                {"codec", codec.empty() ? "h264" : codec},
                {"width", w},
                {"height", h},
                {"fps", fps},
                {"uri", uri},
            });
        }
    }

    if (chMap.empty()) {
        DeviceChannelInfo ch;
        ch.channelNo = 1;
        ch.externalId = "1";
        ch.name = "Channel 1";
        ch.status = "online";
        ch.ptzSupported = true;
        ch.profiles.push_back({
            {"profile", "main"},
            {"token", "101"},
            {"codec", "h264"},
            {"width", 1920},
            {"height", 1080},
            {"fps", 25.0},
            {"uri", "rtsp://" + host + ":" + std::to_string(effRtsp) + "/Streaming/Channels/101"},
        });
        ch.profiles.push_back({
            {"profile", "sub"},
            {"token", "102"},
            {"codec", "h264"},
            {"width", 640},
            {"height", 360},
            {"fps", 15.0},
            {"uri", "rtsp://" + host + ":" + std::to_string(effRtsp) + "/Streaming/Channels/102"},
        });
        res.channels.push_back(std::move(ch));
    } else {
        for (auto& [_, ch] : chMap) res.channels.push_back(std::move(ch));
    }
    return res;
}

bool IsapiClient::controlPtz(const PtzCommand& cmd, std::string& messageOut) {
    const std::string user = cmd.auth.value("username", "");
    const std::string pass = cmd.auth.value("password", "");
    const int port = cmd.port > 0 ? cmd.port : 80;
    const int ch = cmd.channelNo > 0 ? cmd.channelNo : 1;

    if (cmd.action == "preset_goto") {
        const std::string target = "/ISAPI/PTZCtrl/channels/" + std::to_string(ch) +
                                   "/presets/" + std::to_string(std::max(1, cmd.presetId)) + "/goto";
        auto r = sendWithDigestAuth(http::verb::put, cmd.host, port, target, "", user, pass, 3000);
        if (r.status >= 200 && r.status < 300) {
            messageOut = "ok";
            return true;
        }
        messageOut = r.error.empty() ? ("ISAPI PTZ HTTP " + std::to_string(r.status)) : r.error;
        return false;
    }

    const int spd = std::clamp(static_cast<int>(cmd.speed * 100.0), 10, 100);
    int pan = 0, tilt = 0, zoom = 0;
    if (cmd.action == "left") pan = -spd;
    else if (cmd.action == "right") pan = spd;
    else if (cmd.action == "up") tilt = spd;
    else if (cmd.action == "down") tilt = -spd;
    else if (cmd.action == "zoom_in") zoom = spd;
    else if (cmd.action == "zoom_out") zoom = -spd;

    const std::string xml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<PTZData version=\"2.0\" xmlns=\"http://www.hikvision.com/ver20/XMLSchema\">"
        "<pan>" + std::to_string(pan) + "</pan>"
        "<tilt>" + std::to_string(tilt) + "</tilt>"
        "<zoom>" + std::to_string(zoom) + "</zoom>"
        "</PTZData>";
    const std::string target = "/ISAPI/PTZCtrl/channels/" + std::to_string(ch) + "/continuous";
    auto r = sendWithDigestAuth(http::verb::put, cmd.host, port, target, xml, user, pass, 3000);
    if (r.status >= 200 && r.status < 300) {
        messageOut = "ok";
        return true;
    }
    messageOut = r.error.empty() ? ("ISAPI PTZ HTTP " + std::to_string(r.status)) : r.error;
    return false;
}

bool IsapiClient::maintenance(const MaintenanceRequest& req, std::string& messageOut) {
    const std::string user = req.auth.value("username", "");
    const std::string pass = req.auth.value("password", "");
    const int port = req.port > 0 ? req.port : 80;

    if (req.action == "test_connection") {
        auto r = sendWithDigestAuth(http::verb::get, req.host, port,
                                    "/ISAPI/System/deviceInfo", "", user, pass, 3000);
        if (r.status >= 200 && r.status < 300) {
            messageOut = "connected";
            return true;
        }
        messageOut = r.error.empty() ? ("HTTP " + std::to_string(r.status)) : r.error;
        return false;
    }
    if (req.action == "sync_time") {
        const std::string xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<Time><timeMode>manual</timeMode><localTime>" + formatIsoUtcNow() +
            "</localTime><timeZone>CST-8:00:00</timeZone></Time>";
        auto r = sendWithDigestAuth(http::verb::put, req.host, port,
                                    "/ISAPI/System/time", xml, user, pass, 3000);
        if (r.status >= 200 && r.status < 300) {
            messageOut = "time_synced";
            return true;
        }
        messageOut = r.error.empty() ? ("HTTP " + std::to_string(r.status)) : r.error;
        return false;
    }
    if (req.action == "reboot") {
        auto r = sendWithDigestAuth(http::verb::put, req.host, port,
                                    "/ISAPI/System/reboot", "", user, pass, 3000);
        if (r.status >= 200 && r.status < 300) {
            messageOut = "rebooting";
            return true;
        }
        messageOut = r.error.empty() ? ("HTTP " + std::to_string(r.status)) : r.error;
        return false;
    }
    messageOut = "Unsupported maintenance action: " + req.action;
    return false;
}

} // namespace framedag_device
