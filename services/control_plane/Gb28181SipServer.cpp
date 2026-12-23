// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "Gb28181SipServer.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <netinet/in.h>
#include <poll.h>
#include <regex>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include "Crypto.h"

namespace framedag_cp {

namespace {

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(std::string s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string extractXmlTag(const std::string& xml, const std::string& tag) {
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    const auto p1 = xml.find(open);
    if (p1 == std::string::npos) return {};
    const auto p2 = xml.find(close, p1 + open.size());
    if (p2 == std::string::npos) return {};
    return trim(xml.substr(p1 + open.size(), p2 - (p1 + open.size())));
}

std::vector<std::string> extractXmlItems(const std::string& xml, const std::string& tag) {
    std::vector<std::string> out;
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    size_t pos = 0;
    while (pos < xml.size()) {
        const auto p1 = xml.find(open, pos);
        if (p1 == std::string::npos) break;
        const auto p2 = xml.find(close, p1 + open.size());
        if (p2 == std::string::npos) break;
        out.push_back(xml.substr(p1 + open.size(), p2 - (p1 + open.size())));
        pos = p2 + close.size();
    }
    return out;
}

std::string extractSipUser(const std::string& uriHeader) {
    static const std::regex re(R"(sip:([^@;>\s]+))", std::regex::icase);
    std::smatch m;
    if (std::regex_search(uriHeader, m, re)) {
        return m[1].str();
    }
    return {};
}

std::string extractTag(const std::string& header) {
    static const std::regex re(R"(tag=([^;\s>]+))", std::regex::icase);
    std::smatch m;
    if (std::regex_search(header, m, re)) {
        return m[1].str();
    }
    return {};
}

std::string parseDigestParam(const std::string& hdr, const std::string& key) {
    std::regex re(key + R"re(\s*=\s*(?:"([^"]*)"|([^\s,]+)))re", std::regex::icase);
    std::smatch m;
    if (std::regex_search(hdr, m, re)) {
        return m[1].matched ? m[1].str() : m[2].str();
    }
    return {};
}

std::string formatSsrc10(uint32_t ssrc) {
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "%010u", ssrc);
    return std::string(buf);
}

int parseCSeqNum(const std::string& cseq) {
    try {
        return std::stoi(trim(cseq));
    } catch (...) {
        return 1;
    }
}

void parseSipPacket(const std::string& raw,
                    std::string& startLine,
                    std::map<std::string, std::string>& hdrs,
                    std::string& body) {
    const auto sep = raw.find("\r\n\r\n");
    std::string head;
    if (sep != std::string::npos) {
        head = raw.substr(0, sep);
        body = raw.substr(sep + 4);
    } else {
        const auto sep2 = raw.find("\n\n");
        if (sep2 != std::string::npos) {
            head = raw.substr(0, sep2);
            body = raw.substr(sep2 + 2);
        } else {
            head = raw;
            body.clear();
        }
    }

    std::istringstream iss(head);
    std::string line;
    if (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        startLine = trim(line);
    }
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string k = toLower(trim(line.substr(0, colon)));
        // Expand compact SIP headers
        if (k == "v") k = "via";
        else if (k == "f") k = "from";
        else if (k == "t") k = "to";
        else if (k == "i") k = "call-id";
        else if (k == "m") k = "contact";
        else if (k == "l") k = "content-length";
        else if (k == "c") k = "content-type";
        hdrs[k] = trim(line.substr(colon + 1));
    }
}

std::string buildSipResponse(int code,
                             const std::string& reason,
                             const std::map<std::string, std::string>& reqHdrs,
                             const std::string& extraHeaders = "",
                             const std::string& toTag = "") {
    std::string toHdr = reqHdrs.count("to") ? reqHdrs.at("to") : "";
    if (!toTag.empty() && toHdr.find("tag=") == std::string::npos) {
        toHdr += ";tag=" + toTag;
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

Gb28181SipServer::Gb28181SipServer(Gb28181Config cfg) : m_cfg(std::move(cfg)) {}

Gb28181SipServer::~Gb28181SipServer() {
    stop();
}

std::string Gb28181SipServer::buildPtzCmdHex(const std::string& action, double speed, int presetId) {
    // GB/T 28181-2016 Annex A 8-byte PTZ command: A5 0F 01 <cmd> <pan> <tilt> <zoom> <checksum>
    uint8_t b[8] = {0xA5, 0x0F, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00};
    const uint8_t spd = static_cast<uint8_t>(std::clamp(static_cast<int>(speed * 255.0), 16, 255));
    if (action == "stop") {
        b[3] = 0x00;
    } else if (action == "right") {
        b[3] = 0x01;
        b[4] = spd;
    } else if (action == "left") {
        b[3] = 0x02;
        b[4] = spd;
    } else if (action == "down") {
        b[3] = 0x04;
        b[5] = spd;
    } else if (action == "up") {
        b[3] = 0x08;
        b[5] = spd;
    } else if (action == "zoom_in") {
        b[3] = 0x10;
        b[6] = static_cast<uint8_t>((spd >> 4) << 4);
    } else if (action == "zoom_out") {
        b[3] = 0x20;
        b[6] = static_cast<uint8_t>((spd >> 4) << 4);
    } else if (action == "preset_goto") {
        b[3] = 0x82;
        b[5] = static_cast<uint8_t>(std::clamp(presetId, 1, 255));
    }
    int sum = 0;
    for (int i = 0; i < 7; ++i) sum += b[i];
    b[7] = static_cast<uint8_t>(sum & 0xFF);
    std::ostringstream oss;
    oss << std::uppercase << std::hex << std::setfill('0');
    for (int i = 0; i < 8; ++i) oss << std::setw(2) << static_cast<unsigned int>(b[i]);
    return oss.str();
}

bool Gb28181SipServer::start(std::string& errorOut) {
    if (m_running.load()) return true;
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        errorOut = "Failed to create GB28181 SIP UDP socket";
        return false;
    }
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(m_cfg.port);
    if (m_cfg.bindHost.empty() || m_cfg.bindHost == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, m_cfg.bindHost.c_str(), &addr.sin_addr) != 1) {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        errorOut = "Failed to bind GB28181 SIP UDP " + m_cfg.bindHost + ":" + std::to_string(m_cfg.port);
        return false;
    }

    sockaddr_in actual{};
    socklen_t alen = sizeof(actual);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&actual), &alen) == 0) {
        m_boundPort.store(ntohs(actual.sin_port));
    }

    m_sockFd = fd;
    m_running.store(true);
    m_recvThread = std::thread([this] { recvLoop(); });
    m_reaperThread = std::thread([this] { reaperLoop(); });
    spdlog::info("GB28181 SIP server listening on udp://{}:{} (id={})",
                 m_cfg.bindHost, m_boundPort.load(), m_cfg.sipId);
    return true;
}

void Gb28181SipServer::stop() {
    if (!m_running.exchange(false)) return;
    if (m_recvThread.joinable()) m_recvThread.join();
    if (m_reaperThread.joinable()) m_reaperThread.join();
    if (m_sockFd >= 0) {
        ::close(m_sockFd);
        m_sockFd = -1;
    }
}

void Gb28181SipServer::sendRaw(const std::string& msg, const std::string& dstIp, uint16_t dstPort) {
    if (m_sockFd < 0 || dstIp.empty() || dstPort == 0) return;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(dstPort);
    if (::inet_pton(AF_INET, dstIp.c_str(), &dst.sin_addr) != 1) return;
    ::sendto(m_sockFd, msg.data(), msg.size(), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
}

void Gb28181SipServer::recvLoop() {
    char buf[65536];
    while (m_running.load()) {
        pollfd pfd{m_sockFd, POLLIN, 0};
        if (::poll(&pfd, 1, 100) <= 0) continue;
        sockaddr_in src{};
        socklen_t srcLen = sizeof(src);
        const ssize_t n = ::recvfrom(m_sockFd, buf, sizeof(buf) - 1, 0,
                                     reinterpret_cast<sockaddr*>(&src), &srcLen);
        if (n <= 0) continue;
        buf[n] = '\0';
        char ipStr[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &src.sin_addr, ipStr, sizeof(ipStr));
        handleDatagram(std::string(buf, static_cast<size_t>(n)), ipStr, ntohs(src.sin_port));
    }
}

void Gb28181SipServer::reaperLoop() {
    while (m_running.load()) {
        for (int i = 0; i < 20 && m_running.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!m_running.load()) break;
        const int64_t now = nowMs();
        const int64_t timeoutMs = static_cast<int64_t>(std::max(30, m_cfg.keepaliveTimeoutSec)) * 1000LL;
        std::vector<std::string> wentOffline;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto& [id, s] : m_sessions) {
                if (s.status == "online" && s.lastKeepaliveMs > 0 && (now - s.lastKeepaliveMs) > timeoutMs) {
                    s.status = "offline";
                    wentOffline.push_back(id);
                }
            }
        }
        if (m_onOffline) {
            for (const auto& id : wentOffline) m_onOffline(id);
        }
    }
}

void Gb28181SipServer::handleDatagram(const std::string& msg,
                                      const std::string& srcIp,
                                      uint16_t srcPort) {
    std::string startLine;
    std::map<std::string, std::string> hdrs;
    std::string body;
    parseSipPacket(msg, startLine, hdrs, body);
    if (startLine.empty()) return;

    if (startLine.rfind("SIP/2.0 ", 0) == 0) {
        int code = 0;
        try {
            code = std::stoi(startLine.substr(8));
        } catch (...) {
            return;
        }
        handleResponse(code, hdrs, body, srcIp, srcPort);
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

    int expires = 3600;
    if (hdrs.count("expires")) {
        try { expires = std::stoi(hdrs.at("expires")); } catch (...) {}
    }

    if (!m_cfg.password.empty()) {
        if (!hdrs.count("authorization")) {
            const std::string nonce = framedag_auth::randomHex(12);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_pendingNonces[gbId] = nonce;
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

        std::string expectedNonce;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_pendingNonces.count(gbId)) expectedNonce = m_pendingNonces[gbId];
        }
        if (expectedNonce.empty()) expectedNonce = nonce;
        const std::string ha1 = framedag_auth::md5Hex(user + ":" + realm + ":" + m_cfg.password);
        const std::string ha2 = framedag_auth::md5Hex("REGISTER:" + uri);
        const std::string expected = toLower(framedag_auth::md5Hex(ha1 + ":" + expectedNonce + ":" + ha2));

        if (!framedag_auth::constantTimeEquals(resp, expected)) {
            sendRaw(buildSipResponse(403, "Forbidden", hdrs), srcIp, srcPort);
            return;
        }
    }

    Gb28181DeviceSession sessionCopy;
    bool offline = (expires == 0);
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
        if (m_onOffline) m_onOffline(gbId);
    } else {
        if (m_onRegister) m_onRegister(sessionCopy);
    }
}

void Gb28181SipServer::handleMessage(const std::map<std::string, std::string>& hdrs,
                                     const std::string& body,
                                     const std::string& srcIp,
                                     uint16_t srcPort) {
    sendRaw(buildSipResponse(200, "OK", hdrs), srcIp, srcPort);

    const std::string cmdType = extractXmlTag(body, "CmdType");
    const std::string deviceId = extractXmlTag(body, "DeviceID");
    const std::string fromUser = extractSipUser(hdrs.count("from") ? hdrs.at("from") : "");
    const std::string effectiveId = !fromUser.empty() ? fromUser : deviceId;

    if (cmdType == "Keepalive") {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto& s = m_sessions[effectiveId];
        s.gbDeviceId = effectiveId;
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
            auto& s = m_sessions[effectiveId];
            s.gbDeviceId = effectiveId;
            s.remoteIp = srcIp;
            s.remotePort = srcPort;
            s.lastKeepaliveMs = nowMs();
            s.status = "online";
            if (!channels.empty()) s.channels = channels;
        }
        if (!channels.empty() && m_onCatalog) {
            m_onCatalog(effectiveId, channels);
        }
        return;
    }

    if (cmdType == "Alarm" && m_onAlarm) {
        m_onAlarm(effectiveId, {
            {"deviceId", deviceId},
            {"alarmPriority", extractXmlTag(body, "AlarmPriority")},
            {"alarmMethod", extractXmlTag(body, "AlarmMethod")},
            {"alarmTime", extractXmlTag(body, "AlarmTime")},
            {"alarmDescription", extractXmlTag(body, "AlarmDescription")},
        });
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
                it->second.toTag = extractTag(hdrs.count("to") ? hdrs.at("to") : "");
                it->second.established = true;
                dlg = it->second;
                found = true;
            }
        }
        if (found) {
            const std::string toHdr = hdrs.count("to") ? hdrs.at("to") : ("<sip:" + dlg.channelId + "@" + m_cfg.realm + ">");
            const std::string fromHdr = hdrs.count("from") ? hdrs.at("from") : ("<sip:" + m_cfg.sipId + "@" + m_cfg.realm + ">;tag=" + dlg.fromTag);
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
    sendRaw(msg.str(), s.remoteIp, s.remotePort);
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
    sendRaw(msg.str(), s.remoteIp, s.remotePort);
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
    sendRaw(msg.str(), dlg.remoteIp, dlg.remotePort);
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
    sendRaw(msg.str(), s.remoteIp, s.remotePort);
    return true;
}

} // namespace framedag_cp
