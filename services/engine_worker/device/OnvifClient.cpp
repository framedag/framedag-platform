// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "OnvifClient.h"

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <ctime>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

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

class ScopedFd {
public:
    explicit ScopedFd(int fd = -1) : m_fd(fd) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : m_fd(other.release()) {}
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) reset(other.release());
        return *this;
    }
    int get() const { return m_fd; }
    bool valid() const { return m_fd >= 0; }
    int release() {
        const int fd = m_fd;
        m_fd = -1;
        return fd;
    }
    void reset(int fd = -1) {
        if (m_fd >= 0) ::close(m_fd);
        m_fd = fd;
    }

private:
    int m_fd = -1;
};

struct ParsedEndpoint {
    std::string host;
    int port = 80;
    std::string path = "/onvif/device_service";
};

ParsedEndpoint parseEndpoint(const std::string& xaddrOrHost, int fallbackPort) {
    ParsedEndpoint ep;
    ep.port = fallbackPort > 0 ? fallbackPort : 80;
    std::string s = xaddrOrHost;
    if (s.rfind("http://", 0) == 0) {
        s = s.substr(7);
    } else if (s.rfind("https://", 0) == 0) {
        s = s.substr(8);
        if (fallbackPort <= 0) ep.port = 443;
    }
    const size_t slash = s.find('/');
    const std::string hostPort = (slash == std::string::npos) ? s : s.substr(0, slash);
    ep.path = (slash == std::string::npos) ? "/onvif/device_service" : s.substr(slash);
    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos && hostPort.find(']') == std::string::npos) {
        ep.host = hostPort.substr(0, colon);
        const std::string_view portStr = std::string_view(hostPort).substr(colon + 1);
        int port = 0;
        const auto [ptr, ec] =
            std::from_chars(portStr.data(), portStr.data() + portStr.size(), port);
        if (ec == std::errc{} && ptr == portStr.data() + portStr.size() && port > 0 &&
            port <= 65535) {
            ep.port = port;
        }
    } else {
        ep.host = hostPort;
    }
    return ep;
}

struct SoapReply {
    int status = 0;
    std::string body;
    std::string error;
};

SoapReply postSoap(const ParsedEndpoint& ep,
                   const std::string& soapAction,
                   const std::string& securityHeader,
                   const std::string& bodyXml,
                   int timeoutMs) {
    SoapReply rep;
    const std::string envelope =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" "
        "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
        "xmlns:tptz=\"http://www.onvif.org/ver20/ptz/wsdl\" "
        "xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
        "<s:Header>" + securityHeader + "</s:Header>"
        "<s:Body>" + bodyXml + "</s:Body></s:Envelope>";
    try {
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        auto results = resolver.resolve(ep.host, std::to_string(ep.port));

        beast::tcp_stream stream(ioc);
        stream.expires_after(std::chrono::milliseconds(std::max(1000, timeoutMs)));
        stream.connect(results);

        http::request<http::string_body> req{http::verb::post, ep.path, 11};
        req.set(http::field::host, ep.host + ":" + std::to_string(ep.port));
        req.set(http::field::user_agent, "FrameDAG-ONVIF/1.0");
        req.set(http::field::content_type,
                "application/soap+xml; charset=utf-8; action=\"" + soapAction + "\"");
        req.body() = envelope;
        req.prepare_payload();
        http::write(stream, req);

        beast::flat_buffer buf;
        http::response<http::string_body> res;
        http::read(stream, buf, res);
        rep.status = static_cast<int>(res.result_int());
        rep.body = res.body();
        boost::system::error_code ec;
        stream.socket().shutdown(tcp::socket::shutdown_both, ec);
    } catch (const std::exception& e) {
        rep.error = e.what();
    }
    return rep;
}

std::string formatUtcIso(int64_t epochSec) {
    std::time_t tt = static_cast<std::time_t>(epochSec);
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

std::string extractScopeVal(std::string_view scopes, std::string_view prefix) {
    size_t pos = 0;
    while (pos < scopes.size()) {
        while (pos < scopes.size() &&
               (scopes[pos] == ' ' || scopes[pos] == '\t' || scopes[pos] == '\r' ||
                scopes[pos] == '\n')) {
            ++pos;
        }
        if (pos >= scopes.size()) break;
        const size_t start = pos;
        while (pos < scopes.size() && scopes[pos] != ' ' && scopes[pos] != '\t' &&
               scopes[pos] != '\r' && scopes[pos] != '\n') {
            ++pos;
        }
        const std::string_view tok = scopes.substr(start, pos - start);
        if (tok.starts_with(prefix)) return std::string(tok.substr(prefix.size()));
    }
    return {};
}

int64_t fetchDeviceTimeOffsetSec(const ParsedEndpoint& ep, int timeoutMs) {
    auto r = postSoap(ep, "http://www.onvif.org/ver10/device/wsdl/GetSystemDateAndTime", "",
                      "<tds:GetSystemDateAndTime/>", std::min(timeoutMs, 2000));
    if (r.status < 200 || r.status >= 300) return 0;
    const auto utcBlocks = xml_mini::findAllBlocks(r.body, "UTCDateTime", false);
    if (utcBlocks.empty()) return 0;
    const auto& u = utcBlocks[0];
    std::tm t{};
    t.tm_year = parseIntOr(xml_mini::findFirstText(u, "Year"), 0) - 1900;
    t.tm_mon = parseIntOr(xml_mini::findFirstText(u, "Month"), 1) - 1;
    t.tm_mday = parseIntOr(xml_mini::findFirstText(u, "Day"), 1);
    t.tm_hour = parseIntOr(xml_mini::findFirstText(u, "Hour"), 0);
    t.tm_min = parseIntOr(xml_mini::findFirstText(u, "Minute"), 0);
    t.tm_sec = parseIntOr(xml_mini::findFirstText(u, "Second"), 0);
    if (t.tm_year < 100) return 0;
    const std::time_t devSec = timegm(&t);
    const std::time_t nowSec = std::time(nullptr);
    return static_cast<int64_t>(devSec) - static_cast<int64_t>(nowSec);
}

std::string extractFirstUrl(std::string_view xaddrs) {
    size_t pos = 0;
    while (pos < xaddrs.size()) {
        while (pos < xaddrs.size() &&
               (xaddrs[pos] == ' ' || xaddrs[pos] == '\t' || xaddrs[pos] == '\r' ||
                xaddrs[pos] == '\n')) {
            ++pos;
        }
        if (pos >= xaddrs.size()) break;
        const size_t start = pos;
        while (pos < xaddrs.size() && xaddrs[pos] != ' ' && xaddrs[pos] != '\t' &&
               xaddrs[pos] != '\r' && xaddrs[pos] != '\n') {
            ++pos;
        }
        const std::string_view tok = xaddrs.substr(start, pos - start);
        if (tok.starts_with("http://") || tok.starts_with("https://")) return std::string(tok);
    }
    return {};
}

} // namespace

std::string OnvifClient::buildWsDiscoveryProbe(const std::string& uuid) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
           "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\" "
           "xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
           "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
           "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
           "<e:Header>"
           "<w:MessageID>uuid:" + xml_mini::xmlEscape(uuid) + "</w:MessageID>"
           "<w:To e:mustUnderstand=\"true\">urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
           "<w:Action e:mustUnderstand=\"true\">http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
           "</e:Header>"
           "<e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body>"
           "</e:Envelope>";
}

bool OnvifClient::parseProbeMatch(const std::string& xml, DiscoveredDeviceInfo& out) {
    auto matches = xml_mini::findAllBlocks(xml, "ProbeMatch", false);
    if (matches.empty()) return false;
    const auto& m = matches[0];
    const std::string xaddr = extractFirstUrl(xml_mini::findFirstText(m, "XAddrs"));
    const std::string uuid = xml_mini::findFirstText(m, "Address");
    const std::string scopes = xml_mini::findFirstText(m, "Scopes");
    if (xaddr.empty() && uuid.empty()) return false;

    out = DiscoveredDeviceInfo{};
    out.protocol = "onvif";
    out.xaddr = xaddr;
    out.endpointUuid = uuid;
    auto ep = parseEndpoint(xaddr, 80);
    out.host = ep.host;
    out.port = ep.port;
    out.rtspPort = 554;
    out.activated = true;
    out.channelCount = 1;
    out.vendor = extractScopeVal(scopes, "onvif://www.onvif.org/hardware/");
    std::string name = extractScopeVal(scopes, "onvif://www.onvif.org/name/");
    out.model = name.empty() ? out.vendor : name;
    if (out.vendor.empty()) out.vendor = "ONVIF";
    out.extra = {
        {"scopes", scopes},
    };
    return true;
}

std::vector<DiscoveredDeviceInfo> OnvifClient::discover(
    const DeviceScanOptions& opts,
    const std::function<void(const DiscoveredDeviceInfo&)>& onFound) {
    std::vector<DiscoveredDeviceInfo> results;
    ScopedFd fd(::socket(AF_INET, SOCK_DGRAM, 0));
    if (!fd.valid()) return results;

    int reuse = 1;
    ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int ttl = 2;
    ::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    if (opts.loopbackOnly || !opts.targetIpOverride.empty()) {
        int loop = 1;
        ::setsockopt(fd.get(), IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    }

    sockaddr_in bindAddr{};
    bindAddr.sin_family = AF_INET;
    if (opts.targetIpOverride.empty()) {
        bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, opts.targetIpOverride.c_str(), &bindAddr.sin_addr) != 1) {
        return results;
    }
    bindAddr.sin_port = 0;
    if (::bind(fd.get(), reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) < 0) {
        return results;
    }

    const std::string targetIp = opts.targetIpOverride.empty() ? kMulticastAddr : opts.targetIpOverride;
    const uint16_t targetPort = opts.onvifPortOverride > 0
                                    ? static_cast<uint16_t>(opts.onvifPortOverride)
                                    : kMulticastPort;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(targetPort);
    if (::inet_pton(AF_INET, targetIp.c_str(), &dst.sin_addr) != 1) return results;

    const std::string probe = buildWsDiscoveryProbe(framedag_auth::randomHex(16));
    if (::sendto(fd.get(), probe.data(), probe.size(), 0, reinterpret_cast<sockaddr*>(&dst),
                 sizeof(dst)) < 0) {
        return results;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(200, opts.timeoutMs));
    std::array<char, 16384> buf{};
    while (std::chrono::steady_clock::now() < deadline) {
        const int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count());
        if (remain <= 0) break;
        pollfd pfd{fd.get(), POLLIN, 0};
        if (::poll(&pfd, 1, std::min(remain, 200)) <= 0) continue;
        sockaddr_in src{};
        socklen_t srcLen = sizeof(src);
        const ssize_t n = ::recvfrom(fd.get(), buf.data(), buf.size(), 0,
                                     reinterpret_cast<sockaddr*>(&src), &srcLen);
        if (n <= 0) continue;
        DiscoveredDeviceInfo dev;
        if (parseProbeMatch(std::string(buf.data(), static_cast<size_t>(n)), dev)) {
            if (dev.host.empty()) {
                std::array<char, INET_ADDRSTRLEN> ipStr{};
                ::inet_ntop(AF_INET, &src.sin_addr, ipStr.data(), ipStr.size());
                dev.host = ipStr.data();
            }
            if (onFound) onFound(dev);
            results.push_back(std::move(dev));
        }
    }

    return results;
}

std::string OnvifClient::buildSecurityHeader(const std::string& username,
                                             const std::string& password,
                                             int64_t timeOffsetSec) {
    if (username.empty()) return {};
    const auto nonceBytes = framedag_auth::randomBytes(16);
    const std::string nonceRaw(reinterpret_cast<const char*>(nonceBytes.data()), nonceBytes.size());
    const std::string nonceB64 = framedag_auth::base64Encode(nonceRaw);
    const std::string created = formatUtcIso(static_cast<int64_t>(std::time(nullptr)) + timeOffsetSec);
    const std::string digestRaw = framedag_auth::sha1Raw(nonceRaw + created + password);
    const std::string digestB64 = framedag_auth::base64Encode(digestRaw);

    return "<Security s:mustUnderstand=\"1\" "
           "xmlns=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd\">"
           "<UsernameToken>"
           "<Username>" + xml_mini::xmlEscape(username) + "</Username>"
           "<Password Type=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-username-token-profile-1.0#PasswordDigest\">" +
           digestB64 + "</Password>"
           "<Nonce EncodingType=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-soap-message-security-1.0#Base64Binary\">" +
           nonceB64 + "</Nonce>"
           "<Created xmlns=\"http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd\">" +
           created + "</Created>"
           "</UsernameToken></Security>";
}

DeviceProbeResult OnvifClient::probeDevice(const std::string& xaddrOrHost,
                                           int port,
                                           const nlohmann::json& auth,
                                           int timeoutMs) {
    DeviceProbeResult res;
    const auto devEp = parseEndpoint(xaddrOrHost, port);
    const std::string user = auth.value("username", "");
    const std::string pass = auth.value("password", "");
    const int64_t offset = fetchDeviceTimeOffsetSec(devEp, timeoutMs);
    const std::string secHdr = buildSecurityHeader(user, pass, offset);

    auto infoResp = postSoap(devEp, "http://www.onvif.org/ver10/device/wsdl/GetDeviceInformation",
                             secHdr, "<tds:GetDeviceInformation/>", timeoutMs);
    if (!infoResp.error.empty()) {
        res.error = "ONVIF connection failed: " + infoResp.error;
        return res;
    }
    if (infoResp.status == 401 || infoResp.body.find("NotAuthorized") != std::string::npos) {
        res.error = "ONVIF authentication failed";
        return res;
    }
    if (infoResp.status < 200 || infoResp.status >= 300) {
        res.error = "ONVIF GetDeviceInformation HTTP " + std::to_string(infoResp.status);
        return res;
    }

    res.ok = true;
    res.vendor = xml_mini::findFirstText(infoResp.body, "Manufacturer");
    res.model = xml_mini::findFirstText(infoResp.body, "Model");
    res.firmwareVersion = xml_mini::findFirstText(infoResp.body, "FirmwareVersion");
    res.serialNumber = xml_mini::findFirstText(infoResp.body, "SerialNumber");
    if (res.vendor.empty()) res.vendor = "ONVIF";

    // GetCapabilities for Media & PTZ service URLs
    std::string mediaXAddr = xaddrOrHost;
    std::string ptzXAddr;
    auto capResp = postSoap(devEp, "http://www.onvif.org/ver10/device/wsdl/GetCapabilities",
                            buildSecurityHeader(user, pass, offset),
                            "<tds:GetCapabilities><tds:Category>All</tds:Category></tds:GetCapabilities>",
                            timeoutMs);
    if (capResp.status >= 200 && capResp.status < 300) {
        auto mediaBlocks = xml_mini::findAllBlocks(capResp.body, "Media", false);
        if (!mediaBlocks.empty()) {
            std::string mx = xml_mini::findFirstText(mediaBlocks[0], "XAddr");
            if (!mx.empty()) mediaXAddr = mx;
        }
        auto ptzBlocks = xml_mini::findAllBlocks(capResp.body, "PTZ", false);
        if (!ptzBlocks.empty()) {
            ptzXAddr = xml_mini::findFirstText(ptzBlocks[0], "XAddr");
        }
    }

    res.capabilities = {
        {"onvif", true},
        {"ptz", !ptzXAddr.empty()},
        {"mediaXAddr", mediaXAddr},
        {"ptzXAddr", ptzXAddr},
    };

    const auto mediaEp = parseEndpoint(mediaXAddr, devEp.port);
    auto profResp = postSoap(mediaEp, "http://www.onvif.org/ver10/media/wsdl/GetProfiles",
                             buildSecurityHeader(user, pass, offset),
                             "<trt:GetProfiles/>", timeoutMs);
    DeviceChannelInfo ch;
    ch.channelNo = 1;
    ch.externalId = "1";
    ch.name = res.model.empty() ? "ONVIF Channel 1" : (res.model + " Channel 1");
    ch.status = "online";
    ch.ptzSupported = !ptzXAddr.empty();

    if (profResp.status >= 200 && profResp.status < 300) {
        auto profBlocks = xml_mini::findAllBlocks(profResp.body, "Profiles", true);
        int idx = 0;
        for (const auto& pb : profBlocks) {
            const std::string token = xml_mini::findAttr(pb, "token");
            if (token.empty()) continue;
            const std::string pname = xml_mini::findFirstText(pb, "Name");
            const std::string enc = xml_mini::toLowerAscii(xml_mini::findFirstText(pb, "Encoding"));
            const int w = parseIntOr(xml_mini::findFirstText(pb, "Width"), 1920);
            const int h = parseIntOr(xml_mini::findFirstText(pb, "Height"), 1080);
            const int fps = parseIntOr(xml_mini::findFirstText(pb, "FrameRateLimit"), 25);

            std::string uri;
            auto uriResp = postSoap(
                mediaEp, "http://www.onvif.org/ver10/media/wsdl/GetStreamUri",
                buildSecurityHeader(user, pass, offset),
                "<trt:GetStreamUri>"
                "<trt:StreamSetup><tt:Stream>RTP-Unicast</tt:Stream>"
                "<tt:Transport><tt:Protocol>RTSP</tt:Protocol></tt:Transport></trt:StreamSetup>"
                "<trt:ProfileToken>" + xml_mini::xmlEscape(token) + "</trt:ProfileToken>"
                "</trt:GetStreamUri>",
                timeoutMs);
            if (uriResp.status >= 200 && uriResp.status < 300) {
                uri = xml_mini::findFirstText(uriResp.body, "Uri");
            }
            const std::string profileLabel = (idx == 0) ? "main" : (idx == 1 ? "sub" : "third");
            ch.profiles.push_back({
                {"profile", profileLabel},
                {"token", token},
                {"name", pname},
                {"codec", enc.empty() ? "h264" : enc},
                {"width", w},
                {"height", h},
                {"fps", fps},
                {"uri", uri},
            });
            ++idx;
        }
    }
    res.channels.push_back(std::move(ch));
    return res;
}

bool OnvifClient::controlPtz(const PtzCommand& cmd, std::string& messageOut) {
    const std::string user = cmd.auth.value("username", "");
    const std::string pass = cmd.auth.value("password", "");
    const std::string targetUrl = !cmd.xaddr.empty() ? cmd.xaddr
                                                     : ("http://" + cmd.host + ":" +
                                                        std::to_string(cmd.port > 0 ? cmd.port : 80) +
                                                        "/onvif/ptz_service");
    const auto ep = parseEndpoint(targetUrl, cmd.port);
    const std::string token = cmd.channelExternalId.empty() ? "Profile_1" : cmd.channelExternalId;
    const std::string tokenXml = xml_mini::xmlEscape(token);
    constexpr int kTimeoutMs = 3000;
    const int64_t offset = user.empty() ? 0 : fetchDeviceTimeOffsetSec(ep, kTimeoutMs);
    const std::string secHdr = buildSecurityHeader(user, pass, offset);

    if (cmd.action == "stop") {
        auto r = postSoap(ep, "http://www.onvif.org/ver20/ptz/wsdl/Stop", secHdr,
                          "<tptz:Stop><tptz:ProfileToken>" + tokenXml +
                              "</tptz:ProfileToken><tptz:PanTilt>true</tptz:PanTilt>"
                              "<tptz:Zoom>true</tptz:Zoom></tptz:Stop>",
                          kTimeoutMs);
        messageOut = (r.status >= 200 && r.status < 300) ? "ok"
                                                         : (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error);
        return r.status >= 200 && r.status < 300;
    }
    if (cmd.action == "preset_goto") {
        auto r = postSoap(ep, "http://www.onvif.org/ver20/ptz/wsdl/GotoPreset", secHdr,
                          "<tptz:GotoPreset><tptz:ProfileToken>" + tokenXml +
                              "</tptz:ProfileToken><tptz:PresetToken>" +
                              std::to_string(std::max(1, cmd.presetId)) +
                              "</tptz:PresetToken></tptz:GotoPreset>",
                          kTimeoutMs);
        messageOut = (r.status >= 200 && r.status < 300) ? "ok"
                                                         : (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error);
        return r.status >= 200 && r.status < 300;
    }

    const double spd = std::clamp(cmd.speed, 0.1, 1.0);
    double vx = 0.0, vy = 0.0, vz = 0.0;
    if (cmd.action == "left") vx = -spd;
    else if (cmd.action == "right") vx = spd;
    else if (cmd.action == "up") vy = spd;
    else if (cmd.action == "down") vy = -spd;
    else if (cmd.action == "zoom_in") vz = spd;
    else if (cmd.action == "zoom_out") vz = -spd;

    std::ostringstream body;
    body << "<tptz:ContinuousMove><tptz:ProfileToken>" << tokenXml
         << "</tptz:ProfileToken><tptz:Velocity>"
         << "<tt:PanTilt x=\"" << vx << "\" y=\"" << vy << "\"/>"
         << "<tt:Zoom x=\"" << vz << "\"/></tptz:Velocity></tptz:ContinuousMove>";
    auto r = postSoap(ep, "http://www.onvif.org/ver20/ptz/wsdl/ContinuousMove", secHdr,
                      body.str(), kTimeoutMs);
    messageOut = (r.status >= 200 && r.status < 300) ? "ok"
                                                     : (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error);
    return r.status >= 200 && r.status < 300;
}

bool OnvifClient::maintenance(const MaintenanceRequest& req, std::string& messageOut) {
    const std::string user = req.auth.value("username", "");
    const std::string pass = req.auth.value("password", "");
    const auto ep = parseEndpoint(
        !req.xaddr.empty() ? req.xaddr
                           : ("http://" + req.host + ":" +
                              std::to_string(req.port > 0 ? req.port : 80) +
                              "/onvif/device_service"),
        req.port);
    constexpr int kTimeoutMs = 3000;
    const int64_t offset = user.empty() ? 0 : fetchDeviceTimeOffsetSec(ep, kTimeoutMs);
    const std::string secHdr = buildSecurityHeader(user, pass, offset);

    if (req.action == "test_connection") {
        auto r = postSoap(ep, "http://www.onvif.org/ver10/device/wsdl/GetDeviceInformation",
                          secHdr, "<tds:GetDeviceInformation/>", kTimeoutMs);
        messageOut = (r.status >= 200 && r.status < 300) ? "connected"
                                                         : (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error);
        return r.status >= 200 && r.status < 300;
    }
    if (req.action == "reboot") {
        auto r = postSoap(ep, "http://www.onvif.org/ver10/device/wsdl/SystemReboot",
                          secHdr, "<tds:SystemReboot/>", kTimeoutMs);
        messageOut = (r.status >= 200 && r.status < 300) ? "rebooting"
                                                         : (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error);
        return r.status >= 200 && r.status < 300;
    }
    if (req.action == "sync_time") {
        const std::time_t nowSec = std::time(nullptr);
        std::tm u{};
        if (!gmtime_r(&nowSec, &u)) {
            messageOut = "Failed to compute current UTC time";
            return false;
        }
        std::ostringstream body;
        body << "<tds:SetSystemDateAndTime>"
             << "<tds:DateTimeType>Manual</tds:DateTimeType>"
             << "<tds:DaylightSavings>false</tds:DaylightSavings>"
             << "<tds:UTCDateTime>"
             << "<tt:Time><tt:Hour>" << u.tm_hour << "</tt:Hour><tt:Minute>" << u.tm_min
             << "</tt:Minute><tt:Second>" << u.tm_sec << "</tt:Second></tt:Time>"
             << "<tt:Date><tt:Year>" << (u.tm_year + 1900) << "</tt:Year><tt:Month>"
             << (u.tm_mon + 1) << "</tt:Month><tt:Day>" << u.tm_mday
             << "</tt:Day></tt:Date></tds:UTCDateTime></tds:SetSystemDateAndTime>";
        auto r = postSoap(ep, "http://www.onvif.org/ver10/device/wsdl/SetSystemDateAndTime",
                          secHdr, body.str(), kTimeoutMs);
        messageOut = (r.status >= 200 && r.status < 300) ? "time_synced"
                                                         : (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error);
        return r.status >= 200 && r.status < 300;
    }
    messageOut = "Unsupported action: " + req.action;
    return false;
}

} // namespace framedag_device
