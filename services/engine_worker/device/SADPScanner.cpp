// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "SADPScanner.h"

#include <algorithm>
#include <array>
#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <unistd.h>

#include "Crypto.h"
#include "XmlMini.h"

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

int parseIntOr(std::string_view s, int fallback) {
    if (s.empty()) return fallback;
    int value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return fallback;
    return value;
}

} // namespace

std::string SADPScanner::buildProbeXml(const std::string& uuid) {
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?><Probe><Uuid>" +
           xml_mini::xmlEscape(uuid) + "</Uuid><Types>inquiry</Types></Probe>";
}

bool SADPScanner::parseProbeMatch(const std::string& xml, DiscoveredDeviceInfo& out) {
    auto blocks = xml_mini::findAllBlocks(xml, "ProbeMatch", false);
    const std::string body = blocks.empty() ? xml : blocks[0];
    const std::string ip = xml_mini::findFirstText(body, "IPv4Address");
    const std::string sn = xml_mini::findFirstText(body, "DeviceSN");
    const std::string mac = xml_mini::findFirstText(body, "MAC");
    if (ip.empty() && sn.empty() && mac.empty()) {
        return false;
    }
    out = DiscoveredDeviceInfo{};
    out.protocol = "hik_sadp";
    out.vendor = "Hikvision";
    out.model = xml_mini::findFirstText(body, "DeviceDescription");
    if (out.model.empty()) out.model = xml_mini::findFirstText(body, "DeviceType");
    out.serialNumber = sn;
    out.macAddress = mac;
    out.host = ip;
    out.port = parseIntOr(xml_mini::findFirstText(body, "HttpPort"), 80);
    out.rtspPort = parseIntOr(xml_mini::findFirstText(body, "RTSPPort"), 554);
    out.firmwareVersion = xml_mini::findFirstText(body, "SoftwareVersion");
    const std::string actStr = xml_mini::toLowerAscii(xml_mini::findFirstText(body, "Activated"));
    out.activated = (actStr.empty() || actStr == "true" || actStr == "1" || actStr == "yes");
    const int digital = parseIntOr(xml_mini::findFirstText(body, "DigitalChannelNum"), 0);
    const int analog = parseIntOr(xml_mini::findFirstText(body, "AnalogChannelNum"), 0);
    out.channelCount = std::max(1, digital + analog);
    const int cmdPort = parseIntOr(xml_mini::findFirstText(body, "CommandPort"), 8000);
    out.extra = {
        {"commandPort", cmdPort},
        {"httpPort", out.port},
        {"digitalChannelNum", digital},
        {"analogChannelNum", analog},
        {"ipv4SubnetMask", xml_mini::findFirstText(body, "IPv4SubnetMask")},
        {"ipv4Gateway", xml_mini::findFirstText(body, "IPv4Gateway")},
        {"dhcp", xml_mini::toLowerAscii(xml_mini::findFirstText(body, "DHCP")) == "true"},
        {"supportHCPlatform", xml_mini::findFirstText(body, "SupportHCPlatform")},
        {"bootTime", xml_mini::findFirstText(body, "BootTime")},
    };
    return true;
}

std::vector<DiscoveredDeviceInfo> SADPScanner::scan(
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
    const uint16_t targetPort = opts.sadpPortOverride > 0
                                    ? static_cast<uint16_t>(opts.sadpPortOverride)
                                    : kMulticastPort;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(targetPort);
    if (::inet_pton(AF_INET, targetIp.c_str(), &dst.sin_addr) != 1) return results;

    const std::string probe = buildProbeXml(framedag_auth::randomHex(16));
    if (::sendto(fd.get(), probe.data(), probe.size(), 0, reinterpret_cast<sockaddr*>(&dst),
                 sizeof(dst)) < 0) {
        return results;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(200, opts.timeoutMs));
    std::array<char, 8192> buf{};
    while (std::chrono::steady_clock::now() < deadline) {
        const int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count());
        if (remain <= 0) break;
        pollfd pfd{fd.get(), POLLIN, 0};
        const int pr = ::poll(&pfd, 1, std::min(remain, 200));
        if (pr <= 0) continue;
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

} // namespace framedag_device
