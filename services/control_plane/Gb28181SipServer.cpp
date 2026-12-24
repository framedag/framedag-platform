// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "Gb28181SipServer.h"

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstring>
#include <iomanip>
#include <netinet/in.h>
#include <poll.h>
#include <regex>
#include <span>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include "Crypto.h"

namespace framedag_cp {

namespace {

constexpr int64_t kNonceTtlMs = 60 * 1000;

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string toLower(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string_view trimView(std::string_view s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string_view::npos) return {};
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string trim(std::string_view s) {
    return std::string(trimView(s));
}

bool parseInteger(std::string_view text, int64_t& out) {
    const std::string_view t = trimView(text);
    if (t.empty()) return false;
    int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(t.data(), t.data() + t.size(), value, 10);
    if (ec != std::errc{} || ptr != t.data() + t.size()) return false;
    out = value;
    return true;
}

std::string extractXmlTag(std::string_view xml, std::string_view tag) {
    const std::string open = "<" + std::string(tag) + ">";
    const std::string close = "</" + std::string(tag) + ">";
    const auto p1 = xml.find(open);
    if (p1 == std::string_view::npos) return {};
    const auto p2 = xml.find(close, p1 + open.size());
    if (p2 == std::string_view::npos) return {};
    return trim(xml.substr(p1 + open.size(), p2 - (p1 + open.size())));
}

std::vector<std::string> extractXmlItems(std::string_view xml, std::string_view tag) {
    std::vector<std::string> out;
    const std::string open = "<" + std::string(tag) + ">";
    const std::string close = "</" + std::string(tag) + ">";
    size_t pos = 0;
    while (pos < xml.size()) {
        const auto p1 = xml.find(open, pos);
        if (p1 == std::string_view::npos) break;
        const auto p2 = xml.find(close, p1 + open.size());
        if (p2 == std::string_view::npos) break;
        out.emplace_back(xml.substr(p1 + open.size(), p2 - (p1 + open.size())));
        pos = p2 + close.size();
    }
    return out;
}

std::string extractSipUser(std::string_view uriHeader) {
    static const std::regex re(R"(sip:([^@;>\s]+))", std::regex::icase);
    const std::string header(uriHeader);
    std::smatch m;
    if (std::regex_search(header, m, re)) {
        return m[1].str();
    }
    return {};
}

std::string extractTag(std::string_view header) {
    static const std::regex re(R"(tag=([^;\s>]+))", std::regex::icase);
    const std::string h(header);
    std::smatch m;
    if (std::regex_search(h, m, re)) {
        return m[1].str();
    }
    return {};
}

std::string parseDigestParam(std::string_view hdr, std::string_view key) {
    const std::regex re(std::string(key) + R"re(\s*=\s*(?:"([^"]*)"|([^\s,]+)))re",
                        std::regex::icase);
    const std::string h(hdr);
    std::smatch m;
    if (std::regex_search(h, m, re)) {
        return m[1].matched ? m[1].str() : m[2].str();
    }
    return {};
}

std::string formatSsrc10(uint32_t ssrc) {
    std::array<char, 16> buf{};
    const auto [ptr, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), ssrc);
    if (ec != std::errc{}) return "0000000000";
    const size_t len = static_cast<size_t>(ptr - buf.data());
    std::string out;
    if (len < 10) out.assign(10 - len, '0');
    out.append(buf.data(), len);
    return out;
}

int parseCSeqNum(std::string_view cseq) {
    const std::string_view t = trimView(cseq);
    const auto space = t.find(' ');
    const std::string_view numPart = space == std::string_view::npos ? t : t.substr(0, space);
    int64_t value = 0;
    if (parseInteger(numPart, value) && value >= 0 && value <= 2147483647) {
        return static_cast<int>(value);
    }
    return 1;
}

void parseSipPacket(std::string_view raw,
                    std::string& startLine,
                    std::map<std::string, std::string>& hdrs,
                    std::string& body) {
    std::string_view head = raw;
    std::string_view bodyView;
    const auto sep = raw.find("\r\n\r\n");
    if (sep != std::string_view::npos) {
        head = raw.substr(0, sep);
        bodyView = raw.substr(sep + 4);
    } else {
        const auto sep2 = raw.find("\n\n");
        if (sep2 != std::string_view::npos) {
            head = raw.substr(0, sep2);
            bodyView = raw.substr(sep2 + 2);
        }
    }
    body.assign(bodyView);

    size_t pos = 0;
    bool first = true;
    while (pos <= head.size()) {
        const auto nl = head.find('\n', pos);
        const std::string_view line =
            nl == std::string_view::npos ? head.substr(pos) : head.substr(pos, nl - pos);
        const std::string_view clean =
            !line.empty() && line.back() == '\r' ? line.substr(0, line.size() - 1) : line;
        if (first) {
            startLine = trim(clean);
            first = false;
        } else {
            const auto colon = clean.find(':');
            if (colon != std::string_view::npos) {
                std::string k = toLower(trimView(clean.substr(0, colon)));
                // Expand compact SIP headers
                if (k == "v") k = "via";
                else if (k == "f") k = "from";
                else if (k == "t") k = "to";
                else if (k == "i") k = "call-id";
                else if (k == "m") k = "contact";
                else if (k == "l") k = "content-length";
                else if (k == "c") k = "content-type";
                hdrs[k] = trim(clean.substr(colon + 1));
            }
        }
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
}

std::string buildSipResponse(int code,
                             std::string_view reason,
                             const std::map<std::string, std::string>& reqHdrs,
                             std::string_view extraHeaders = {},
                             std::string_view toTag = {}) {
    std::string toHdr = reqHdrs.count("to") ? reqHdrs.at("to") : "";
    if (!toTag.empty() && toHdr.find("tag=") == std::string::npos) {
        toHdr += ";tag=" + std::string(toTag);
    }
    std::ostringstream oss;
    oss << "SIP/2.0 " << code << " " << reason << "\r\n";
    if (reqHdrs.count("via")) oss << "Via: " << reqHdrs.at("via") << "\r\n";
    if (reqHdrs.count("from")) oss << "From: " << reqHdrs.at("from") << "\r\n";
    if (!toHdr.empty()) oss << "To: " << toHdr << "\r\n";
    if (reqHdrs.count("call-id")) oss << "Call-ID: " << reqHdrs.at("call-id") << "\r\n";
    if (reqHdrs.count("cseq")) oss << "CSeq: " << reqHdrs.at("cseq") << "\r\n";
    if (!extraHeaders.empty()) oss << extraHeaders;
    oss << "Content-Length: 0\r\n\r\n";
    return oss.str();
}

} // namespace

Gb28181SipServer::UdpSocket::~UdpSocket() {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

Gb28181SipServer::Gb28181SipServer(Gb28181Config cfg) : m_cfg(std::move(cfg)) {}

Gb28181SipServer::~Gb28181SipServer() {
    stop();
}

void Gb28181SipServer::setRegisterCallback(RegisterCallback cb) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_onRegister = std::move(cb);
}

void Gb28181SipServer::setCatalogCallback(CatalogCallback cb) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_onCatalog = std::move(cb);
}

void Gb28181SipServer::setOfflineCallback(OfflineCallback cb) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_onOffline = std::move(cb);
}

void Gb28181SipServer::setAlarmCallback(AlarmCallback cb) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_onAlarm = std::move(cb);
}

std::string Gb28181SipServer::buildPtzCmdHex(const std::string& action, double speed, int presetId) {
    // GB/T 28181-2016 Annex A 8-byte PTZ command: A5 0F 01 <cmd> <pan> <tilt> <zoom> <checksum>
    std::array<uint8_t, 8> b{0xA5, 0x0F, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00};
    const uint8_t spd = static_cast<uint8_t>(std::clamp(static_cast<int>(speed * 255.0), 16, 255));
    const std::string_view act(action);
    if (act == "stop") {
        b[3] = 0x00;
    } else if (act == "right") {
        b[3] = 0x01;
        b[4] = spd;
    } else if (act == "left") {
        b[3] = 0x02;
        b[4] = spd;
    } else if (act == "down") {
        b[3] = 0x04;
        b[5] = spd;
    } else if (act == "up") {
        b[3] = 0x08;
        b[5] = spd;
    } else if (act == "zoom_in") {
        b[3] = 0x10;
        b[6] = static_cast<uint8_t>((spd >> 4) << 4);
    } else if (act == "zoom_out") {
        b[3] = 0x20;
        b[6] = static_cast<uint8_t>((spd >> 4) << 4);
    } else if (act == "preset_goto") {
        b[3] = 0x82;
        b[5] = static_cast<uint8_t>(std::clamp(presetId, 1, 255));
    }
    int sum = 0;
    for (uint8_t v : std::span<const uint8_t>(b.data(), 7)) sum += v;
    b[7] = static_cast<uint8_t>(sum & 0xFF);
    static constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                  '8', '9', 'A', 'B', 'C', 'D', 'E', 'F'};
    std::string out;
    out.reserve(16);
    for (uint8_t v : b) {
        out.push_back(kHex[v >> 4]);
        out.push_back(kHex[v & 0x0F]);
    }
    return out;
}

bool Gb28181SipServer::start(std::string& errorOut) {
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex);
    if (m_running.load()) return true;

    auto sock = std::make_shared<UdpSocket>();
    sock->fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock->fd < 0) {
        errorOut = "Failed to create GB28181 SIP UDP socket: " + std::string(std::strerror(errno));
        return false;
    }
    int reuse = 1;
    if (::setsockopt(sock->fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        errorOut = "Failed to set SO_REUSEADDR on GB28181 SIP socket: " +
                   std::string(std::strerror(errno));
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(m_cfg.port);
    if (m_cfg.bindHost.empty() || m_cfg.bindHost == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, m_cfg.bindHost.c_str(), &addr.sin_addr) != 1) {
        errorOut = "Invalid GB28181 bind host: " + m_cfg.bindHost;
        return false;
    }
    if (::bind(sock->fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        errorOut = "Failed to bind GB28181 SIP UDP " + m_cfg.bindHost + ":" +
                   std::to_string(m_cfg.port) + ": " + std::string(std::strerror(errno));
        return false;
    }

    sockaddr_in actual{};
    socklen_t alen = sizeof(actual);
    if (::getsockname(sock->fd, reinterpret_cast<sockaddr*>(&actual), &alen) != 0) {
        errorOut = "Failed to query bound GB28181 SIP port: " + std::string(std::strerror(errno));
        return false;
    }
    m_boundPort.store(ntohs(actual.sin_port));

    {
        std::lock_guard<std::mutex> lock(m_socketMutex);
        m_socket = std::move(sock);
    }
    m_running.store(true);
    m_recvThread = std::jthread([this](std::stop_token st) { recvLoop(st); });
    m_reaperThread = std::jthread([this](std::stop_token st) { reaperLoop(st); });
    spdlog::info("GB28181 SIP server listening on udp://{}:{} (id={})",
                 m_cfg.bindHost, m_boundPort.load(), m_cfg.sipId);
    return true;
}

void Gb28181SipServer::stop() {
    std::lock_guard<std::mutex> lifecycleLock(m_lifecycleMutex);
    m_running.store(false);
    if (m_recvThread.joinable()) m_recvThread.request_stop();
    if (m_reaperThread.joinable()) m_reaperThread.request_stop();
    if (m_recvThread.joinable() && m_recvThread.get_id() != std::this_thread::get_id()) {
        m_recvThread.join();
    }
    if (m_reaperThread.joinable() && m_reaperThread.get_id() != std::this_thread::get_id()) {
        m_reaperThread.join();
    }
    std::lock_guard<std::mutex> sockLock(m_socketMutex);
    m_socket.reset();
}

bool Gb28181SipServer::sendRaw(std::string_view msg, std::string_view dstIp, uint16_t dstPort) {
    if (dstIp.empty() || dstPort == 0) return false;
    std::shared_ptr<UdpSocket> sock;
    {
        std::lock_guard<std::mutex> lock(m_socketMutex);
        sock = m_socket;
    }
    if (!sock || sock->fd < 0) return false;

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(dstPort);
    const std::string ip(dstIp);
    if (::inet_pton(AF_INET, ip.c_str(), &dst.sin_addr) != 1) {
        spdlog::warn("GB28181 drop SIP datagram: invalid destination IP '{}'", ip);
        return false;
    }
    const ssize_t sent = ::sendto(sock->fd, msg.data(), msg.size(), 0,
                                  reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    if (sent < 0) {
        spdlog::warn("GB28181 sendto {}:{} failed: {}", ip, dstPort, std::strerror(errno));
        return false;
    }
    return static_cast<size_t>(sent) == msg.size();
}

void Gb28181SipServer::recvLoop(std::stop_token stopToken) {
    std::shared_ptr<UdpSocket> sock;
    {
        std::lock_guard<std::mutex> lock(m_socketMutex);
        sock = m_socket;
    }
    if (!sock || sock->fd < 0) return;

    std::array<char, 65536> buf{};
    while (!stopToken.stop_requested() && m_running.load()) {
        pollfd pfd{sock->fd, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            spdlog::warn("GB28181 SIP poll failed: {}", std::strerror(errno));
            break;
        }
        if (pr == 0) continue;
        if ((pfd.revents & POLLIN) == 0) continue;
        sockaddr_in src{};
        socklen_t srcLen = sizeof(src);
        const ssize_t n = ::recvfrom(sock->fd, buf.data(), buf.size(), 0,
                                     reinterpret_cast<sockaddr*>(&src), &srcLen);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            spdlog::warn("GB28181 SIP recvfrom failed: {}", std::strerror(errno));
            continue;
        }
        if (n == 0) continue;
        std::array<char, INET_ADDRSTRLEN> ipStr{};
        if (!::inet_ntop(AF_INET, &src.sin_addr, ipStr.data(), ipStr.size())) continue;
        handleDatagram(std::string_view(buf.data(), static_cast<size_t>(n)), ipStr.data(),
                       ntohs(src.sin_port));
    }
}

void Gb28181SipServer::reaperLoop(std::stop_token stopToken) {
    while (!stopToken.stop_requested() && m_running.load()) {
        for (int i = 0; i < 20; ++i) {
            if (stopToken.stop_requested() || !m_running.load()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (stopToken.stop_requested() || !m_running.load()) break;
        const int64_t now = nowMs();
        const int64_t timeoutMs = static_cast<int64_t>(std::max(30, m_cfg.keepaliveTimeoutSec)) * 1000LL;
        std::vector<std::string> wentOffline;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto it = m_pendingNonces.begin(); it != m_pendingNonces.end();) {
                if (it->second.expiresAtMs <= now) {
                    it = m_pendingNonces.erase(it);
                } else {
                    ++it;
                }
            }
            for (auto& [id, s] : m_sessions) {
                if (s.status == "online" && s.lastKeepaliveMs > 0 &&
                    (now - s.lastKeepaliveMs) > timeoutMs) {
                    s.status = "offline";
                    wentOffline.push_back(id);
                }
            }
        }
        if (!wentOffline.empty()) {
            OfflineCallback cb;
            {
                std::lock_guard<std::mutex> lock(m_callbackMutex);
                cb = m_onOffline;
            }
            if (cb) {
                for (const auto& id : wentOffline) cb(id);
            }
        }
    }
}

void Gb28181SipServer::handleDatagram(std::string_view msg,
                                      const std::string& srcIp,
                                      uint16_t srcPort) {
    std::string startLine;
    std::map<std::string, std::string> hdrs;
    std::string body;
    parseSipPacket(msg, startLine, hdrs, body);
    if (startLine.empty()) return;

    if (startLine.rfind("SIP/2.0 ", 0) == 0) {
        const std::string_view rest = trimView(std::string_view(startLine).substr(8));
        const auto space = rest.find(' ');
        const std::string_view codeText = space == std::string_view::npos ? rest : rest.substr(0, space);
        int64_t code = 0;
        if (!parseInteger(codeText, code) || code < 100 || code > 699) return;
        handleResponse(static_cast<int>(code), hdrs, body, srcIp, srcPort);
    } else if (startLine.rfind("REGISTER ", 0) == 0) {
        handleRegister(hdrs, srcIp, srcPort);
    } else if (startLine.rfind("MESSAGE ", 0) == 0) {
        handleMessage(hdrs, body, srcIp, srcPort);
    } else if (startLine.rfind("BYE ", 0) == 0) {
        const std::string callId = hdrs.count("call-id") ? hdrs.at("call-id") : "";
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_dialogs.erase(callId);
        }
        sendRaw(buildSipResponse(200, "OK", hdrs), srcIp, srcPort);
    }
}

void Gb28181SipServer::handleRegister(const std::map<std::string, std::string>& hdrs,
                                      const std::string& srcIp,
                                      uint16_t srcPort) {
    const std::string gbId = extractSipUser(hdrs.count("from") ? hdrs.at("from") : "");
    if (gbId.empty()) {
        sendRaw(buildSipResponse(400, "Bad Request", hdrs), srcIp, srcPort);
        return;
    }

    int64_t expiresVal = 3600;
    if (hdrs.count("expires")) {
        if (!parseInteger(hdrs.at("expires"), expiresVal) || expiresVal < 0 ||
            expiresVal > 31536000) {
            expiresVal = 3600;
        }
    }
    const int expires = static_cast<int>(expiresVal);

    if (!m_cfg.password.empty()) {
        if (!hdrs.count("authorization")) {
            const std::string nonce = framedag_auth::randomHex(12);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_pendingNonces[gbId] = PendingNonce{nonce, nowMs() + kNonceTtlMs};
            }
            const std::string www = "WWW-Authenticate: Digest realm=\"" + m_cfg.realm +
                                    "\",nonce=\"" + nonce + "\",algorithm=MD5\r\n";
            sendRaw(buildSipResponse(401, "Unauthorized", hdrs, www, "vf-reg"), srcIp, srcPort);
            return;
        }
        const std::string auth = hdrs.at("authorization");
        const std::string user = parseDigestParam(auth, "username");
        const std::string realm = parseDigestParam(auth, "realm");
        const std::string nonce = parseDigestParam(auth, "nonce");
        const std::string uri = parseDigestParam(auth, "uri");
        const std::string resp = toLower(parseDigestParam(auth, "response"));

        if (realm != m_cfg.realm || user != gbId) {
            sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
            return;
        }

        PendingNonce pending;
        bool haveNonce = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_pendingNonces.find(gbId);
            if (it != m_pendingNonces.end()) {
                // Nonces are single-use to prevent replay.
                pending = it->second;
                m_pendingNonces.erase(it);
                haveNonce = pending.expiresAtMs >= nowMs() && pending.nonce == nonce;
            }
        }
        if (!haveNonce) {
            sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
            return;
        }
        const std::string ha1 = framedag_auth::md5Hex(user + ":" + realm + ":" + m_cfg.password);
        const std::string ha2 = framedag_auth::md5Hex("REGISTER:" + uri);
        const std::string expected = toLower(framedag_auth::md5Hex(ha1 + ":" + pending.nonce + ":" + ha2));

        if (!framedag_auth::constantTimeEquals(resp, expected)) {
            sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
            return;
        }
    }

    Gb28181DeviceSession sessionCopy;
    const bool offline = (expires == 0);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& s = m_sessions[gbId];
        s.gbDeviceId = gbId;
        s.remoteIp = srcIp;
        s.remotePort = srcPort;
        s.expiresSec = expires;
        s.lastRegisterMs = nowMs();
        s.lastKeepaliveMs = s.lastRegisterMs;
        s.status = offline ? "offline" : "online";
        sessionCopy = s;
        m_pendingNonces.erase(gbId);
    }

    const std::string extra = "Expires: " + std::to_string(expires) + "\r\n";
    sendRaw(buildSipResponse(200, "OK", hdrs, extra, "vf-reg"), srcIp, srcPort);

    if (offline) {
        OfflineCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            cb = m_onOffline;
        }
        if (cb) cb(gbId);
    } else {
        RegisterCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            cb = m_onRegister;
        }
        if (cb) cb(sessionCopy);
    }
}

void Gb28181SipServer::handleMessage(const std::map<std::string, std::string>& hdrs,
                                     const std::string& body,
                                     const std::string& srcIp,
                                     uint16_t srcPort) {
    const std::string cmdType = extractXmlTag(body, "CmdType");
    const std::string deviceId = extractXmlTag(body, "DeviceID");
    const std::string fromUser = extractSipUser(hdrs.count("from") ? hdrs.at("from") : "");

    if (fromUser.empty()) {
        sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_sessions.find(fromUser);
        if (it == m_sessions.end()) {
            sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
            return;
        }
        if (!it->second.remoteIp.empty() && it->second.remoteIp != srcIp) {
            sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
            return;
        }
        if ((cmdType == "Keepalive" || cmdType == "Catalog") && !deviceId.empty() &&
            deviceId != fromUser) {
            sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
            return;
        }
    }

    sendRaw(buildSipResponse(200, "OK", hdrs), srcIp, srcPort);

    const std::string effectiveId = fromUser;

    if (cmdType == "Keepalive") {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(effectiveId);
        if (it == m_sessions.end()) return;
        auto& s = it->second;
        s.remoteIp = srcIp;
        s.remotePort = srcPort;
        s.lastKeepaliveMs = nowMs();
        s.status = "online";
        return;
    }

    if (cmdType == "Catalog") {
        std::vector<Gb28181Channel> channels;
        for (const auto& item : extractXmlItems(body, "Item")) {
            Gb28181Channel ch;
            ch.deviceId = extractXmlTag(item, "DeviceID");
            if (ch.deviceId.empty()) continue;
            ch.name = extractXmlTag(item, "Name");
            if (ch.name.empty()) ch.name = ch.deviceId;
            ch.manufacturer = extractXmlTag(item, "Manufacturer");
            ch.model = extractXmlTag(item, "Model");
            const std::string st = toLower(extractXmlTag(item, "Status"));
            ch.status = (st == "off" || st == "offline") ? "offline" : "online";
            const std::string ptzType = extractXmlTag(item, "PTZType");
            ch.ptzSupported = (!ptzType.empty() && ptzType != "0");
            channels.push_back(std::move(ch));
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_sessions.find(effectiveId);
            if (it == m_sessions.end()) return;
            auto& s = it->second;
            s.remoteIp = srcIp;
            s.remotePort = srcPort;
            s.lastKeepaliveMs = nowMs();
            s.status = "online";
            if (!channels.empty()) s.channels = channels;
        }
        if (!channels.empty()) {
            CatalogCallback cb;
            {
                std::lock_guard<std::mutex> lock(m_callbackMutex);
                cb = m_onCatalog;
            }
            if (cb) cb(effectiveId, channels);
        }
        return;
    }

    if (cmdType == "Alarm") {
        AlarmCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_callbackMutex);
            cb = m_onAlarm;
        }
        if (cb) {
            cb(effectiveId, {
                                 {"deviceId", deviceId},
                                 {"alarmPriority", extractXmlTag(body, "AlarmPriority")},
                                 {"alarmMethod", extractXmlTag(body, "AlarmMethod")},
                                 {"alarmTime", extractXmlTag(body, "AlarmTime")},
                                 {"alarmDescription", extractXmlTag(body, "AlarmDescription")},
                             });
        }
    }
}

void Gb28181SipServer::handleResponse(int statusCode,
                                      const std::map<std::string, std::string>& hdrs,
                                      const std::string& /*body*/,
                                      const std::string& srcIp,
                                      uint16_t srcPort) {
    const std::string callId = hdrs.count("call-id") ? hdrs.at("call-id") : "";
    const std::string cseq = hdrs.count("cseq") ? hdrs.at("cseq") : "";
    if (statusCode == 200 && cseq.find("INVITE") != std::string::npos) {
        MediaDialog dlg;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_dialogs.find(callId);
            if (it != m_dialogs.end()) {
                if (!it->second.remoteIp.empty() && it->second.remoteIp != srcIp) return;
                it->second.toTag = extractTag(hdrs.count("to") ? hdrs.at("to") : "");
                it->second.established = true;
                dlg = it->second;
                found = true;
            }
        }
        if (found) {
            const std::string toHdr = hdrs.count("to")
                                          ? hdrs.at("to")
                                          : ("<sip:" + dlg.channelId + "@" + m_cfg.realm + ">");
            const std::string fromHdr =
                hdrs.count("from")
                    ? hdrs.at("from")
                    : ("<sip:" + m_cfg.sipId + "@" + m_cfg.realm + ">;tag=" + dlg.fromTag);
            std::ostringstream ack;
            ack << "ACK sip:" << dlg.channelId << "@" << srcIp << ":" << srcPort << " SIP/2.0\r\n"
                << "Via: SIP/2.0/UDP " << m_cfg.bindHost << ":" << m_boundPort.load()
                << ";rport;branch=z9hG4bK-" << framedag_auth::randomHex(6) << "\r\n"
                << "Max-Forwards: 70\r\n"
                << "From: " << fromHdr << "\r\n"
                << "To: " << toHdr << "\r\n"
                << "Call-ID: " << callId << "\r\n"
                << "CSeq: " << parseCSeqNum(cseq) << " ACK\r\n"
                << "Content-Length: 0\r\n\r\n";
            sendRaw(ack.str(), srcIp, srcPort);
        }
    }
}

std::vector<Gb28181DeviceSession> Gb28181SipServer::listRegisteredDevices() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<Gb28181DeviceSession> out;
    out.reserve(m_sessions.size());
    for (const auto& [_, s] : m_sessions) out.push_back(s);
    return out;
}

bool Gb28181SipServer::queryCatalog(const std::string& gbDeviceId, std::string& errorOut) {
    Gb28181DeviceSession s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(gbDeviceId);
        if (it == m_sessions.end()) {
            errorOut = "GB28181 device not registered: " + gbDeviceId;
            return false;
        }
        s = it->second;
    }
    const int sn = m_snCounter.fetch_add(1);
    const std::string body =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Query>\r\n"
        "<CmdType>Catalog</CmdType>\r\n"
        "<SN>" + std::to_string(sn) + "</SN>\r\n"
        "<DeviceID>" + gbDeviceId + "</DeviceID>\r\n"
        "</Query>\r\n";
    std::ostringstream msg;
    msg << "MESSAGE sip:" << gbDeviceId << "@" << s.remoteIp << ":" << s.remotePort << " SIP/2.0\r\n"
        << "Via: SIP/2.0/UDP " << m_cfg.bindHost << ":" << m_boundPort.load()
        << ";rport;branch=z9hG4bK-" << framedag_auth::randomHex(6) << "\r\n"
        << "Max-Forwards: 70\r\n"
        << "From: <sip:" << m_cfg.sipId << "@" << m_cfg.realm << ">;tag=" << framedag_auth::randomHex(6) << "\r\n"
        << "To: <sip:" << gbDeviceId << "@" << m_cfg.realm << ">\r\n"
        << "Call-ID: cat-" << framedag_auth::randomHex(8) << "@" << m_cfg.bindHost << "\r\n"
        << "CSeq: " << sn << " MESSAGE\r\n"
        << "Content-Type: Application/MANSCDP+xml\r\n"
        << "Content-Length: " << body.size() << "\r\n\r\n"
        << body;
    if (!sendRaw(msg.str(), s.remoteIp, s.remotePort)) {
        errorOut = "Failed to send GB28181 Catalog query";
        return false;
    }
    return true;
}

bool Gb28181SipServer::sendInvite(const std::string& gbDeviceId,
                                  const std::string& channelId,
                                  const std::string& receiveIp,
                                  uint16_t receivePort,
                                  uint32_t ssrc,
                                  bool useTcp,
                                  std::string& callIdOut,
                                  std::string& errorOut) {
    Gb28181DeviceSession s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(gbDeviceId);
        if (it == m_sessions.end()) {
            errorOut = "GB28181 device not registered: " + gbDeviceId;
            return false;
        }
        s = it->second;
    }

    const std::string callId = "inv-" + framedag_auth::randomHex(8) + "@" + m_cfg.bindHost;
    const std::string fromTag = framedag_auth::randomHex(6);
    const std::string ssrcStr = formatSsrc10(ssrc);
    const std::string targetCh = channelId.empty() ? gbDeviceId : channelId;

    std::ostringstream sdp;
    sdp << "v=0\r\n"
        << "o=" << m_cfg.sipId << " 0 0 IN IP4 " << receiveIp << "\r\n"
        << "s=Play\r\n"
        << "c=IN IP4 " << receiveIp << "\r\n"
        << "t=0 0\r\n"
        << "m=video " << receivePort << " " << (useTcp ? "TCP/RTP/AVP" : "RTP/AVP") << " 96 98 97\r\n"
        << "a=recvonly\r\n"
        << "a=rtpmap:96 PS/90000\r\n"
        << "a=rtpmap:98 H264/90000\r\n"
        << "a=rtpmap:97 MPEG4/90000\r\n";
    if (useTcp) {
        sdp << "a=setup:passive\r\n"
            << "a=connection:new\r\n";
    }
    sdp << "y=" << ssrcStr << "\r\n";
    const std::string sdpBody = sdp.str();

    std::ostringstream msg;
    msg << "INVITE sip:" << targetCh << "@" << s.remoteIp << ":" << s.remotePort << " SIP/2.0\r\n"
        << "Via: SIP/2.0/UDP " << m_cfg.bindHost << ":" << m_boundPort.load()
        << ";rport;branch=z9hG4bK-" << framedag_auth::randomHex(6) << "\r\n"
        << "Max-Forwards: 70\r\n"
        << "From: <sip:" << m_cfg.sipId << "@" << m_cfg.realm << ">;tag=" << fromTag << "\r\n"
        << "To: <sip:" << targetCh << "@" << m_cfg.realm << ">\r\n"
        << "Call-ID: " << callId << "\r\n"
        << "CSeq: 20 INVITE\r\n"
        << "Contact: <sip:" << m_cfg.sipId << "@" << m_cfg.bindHost << ":" << m_boundPort.load() << ">\r\n"
        << "Subject: " << targetCh << ":" << ssrcStr << "," << m_cfg.sipId << ":0\r\n"
        << "Content-Type: APPLICATION/SDP\r\n"
        << "Content-Length: " << sdpBody.size() << "\r\n\r\n"
        << sdpBody;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dialogs[callId] = MediaDialog{callId, gbDeviceId, targetCh, s.remoteIp, s.remotePort,
                                        fromTag, "", 20, ssrc, false};
    }
    if (!sendRaw(msg.str(), s.remoteIp, s.remotePort)) {
        errorOut = "Failed to send GB28181 INVITE";
        return false;
    }
    callIdOut = callId;
    return true;
}

bool Gb28181SipServer::sendBye(const std::string& callId, std::string& errorOut) {
    MediaDialog dlg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_dialogs.find(callId);
        if (it == m_dialogs.end()) {
            errorOut = "Dialog not found: " + callId;
            return false;
        }
        dlg = it->second;
        m_dialogs.erase(it);
    }
    std::ostringstream msg;
    msg << "BYE sip:" << dlg.channelId << "@" << dlg.remoteIp << ":" << dlg.remotePort << " SIP/2.0\r\n"
        << "Via: SIP/2.0/UDP " << m_cfg.bindHost << ":" << m_boundPort.load()
        << ";rport;branch=z9hG4bK-" << framedag_auth::randomHex(6) << "\r\n"
        << "Max-Forwards: 70\r\n"
        << "From: <sip:" << m_cfg.sipId << "@" << m_cfg.realm << ">;tag=" << dlg.fromTag << "\r\n"
        << "To: <sip:" << dlg.channelId << "@" << m_cfg.realm << ">"
        << (dlg.toTag.empty() ? "" : (";tag=" + dlg.toTag)) << "\r\n"
        << "Call-ID: " << callId << "\r\n"
        << "CSeq: " << (dlg.cseq + 1) << " BYE\r\n"
        << "Content-Length: 0\r\n\r\n";
    if (!sendRaw(msg.str(), dlg.remoteIp, dlg.remotePort)) {
        errorOut = "Failed to send GB28181 BYE";
        return false;
    }
    return true;
}

bool Gb28181SipServer::sendPtzControl(const std::string& gbDeviceId,
                                      const std::string& channelId,
                                      const std::string& action,
                                      double speed,
                                      int presetId,
                                      std::string& errorOut) {
    Gb28181DeviceSession s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_sessions.find(gbDeviceId);
        if (it == m_sessions.end()) {
            errorOut = "GB28181 device not registered: " + gbDeviceId;
            return false;
        }
        s = it->second;
    }
    const int sn = m_snCounter.fetch_add(1);
    const std::string ptzHex = buildPtzCmdHex(action, speed, presetId);
    const std::string targetCh = channelId.empty() ? gbDeviceId : channelId;
    const std::string body =
        "<?xml version=\"1.0\" encoding=\"GB2312\"?>\r\n"
        "<Control>\r\n"
        "<CmdType>DeviceControl</CmdType>\r\n"
        "<SN>" + std::to_string(sn) + "</SN>\r\n"
        "<DeviceID>" + targetCh + "</DeviceID>\r\n"
        "<PTZCmd>" + ptzHex + "</PTZCmd>\r\n"
        "</Control>\r\n";
    std::ostringstream msg;
    msg << "MESSAGE sip:" << targetCh << "@" << s.remoteIp << ":" << s.remotePort << " SIP/2.0\r\n"
        << "Via: SIP/2.0/UDP " << m_cfg.bindHost << ":" << m_boundPort.load()
        << ";rport;branch=z9hG4bK-" << framedag_auth::randomHex(6) << "\r\n"
        << "Max-Forwards: 70\r\n"
        << "From: <sip:" << m_cfg.sipId << "@" << m_cfg.realm << ">;tag=" << framedag_auth::randomHex(6) << "\r\n"
        << "To: <sip:" << targetCh << "@" << m_cfg.realm << ">\r\n"
        << "Call-ID: ptz-" << framedag_auth::randomHex(8) << "@" << m_cfg.bindHost << "\r\n"
        << "CSeq: " << sn << " MESSAGE\r\n"
        << "Content-Type: Application/MANSCDP+xml\r\n"
        << "Content-Length: " << body.size() << "\r\n\r\n"
        << body;
    if (!sendRaw(msg.str(), s.remoteIp, s.remotePort)) {
        errorOut = "Failed to send GB28181 PTZ control";
        return false;
    }
    return true;
}

} // namespace framedag_cp
