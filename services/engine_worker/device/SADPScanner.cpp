// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "SADPScanner.h"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "Crypto.h"
#include "XmlMini.h"

namespace framedag_device {

namespace {
int parseIntOr(const std::string& s, int fallback) {
    if (s.empty()) return fallback;
    try {
        return std::stoi(s);
    } catch (...) {
        return fallback;
    }
}
} // namespace

std::string SADPScanner::buildProbeXml(const std::string& uuid) {
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?><Probe><Uuid>" + uuid +
           "</Uuid><Types>inquiry</Types></Probe>";
}

bool SADPScanner::parseProbeMatch(const std::string& xml, DiscoveredDeviceInfo& out) {
    auto blocks = xml_mini::findAllBlocks(xml, "ProbeMatch", false);
    const std::string& body = blocks.empty() ? xml : blocks[0];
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
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return results;

    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    int ttl = 2;
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    if (opts.loopbackOnly || !opts.targetIpOverride.empty()) {
        int loop = 1;
        ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    }

    sockaddr_in bindAddr{};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.s_addr = opts.targetIpOverride.empty()
                                   ? htonl(INADDR_ANY)
                                   : ::inet_addr(opts.targetIpOverride.c_str());
    bindAddr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) < 0) {
        ::close(fd);
        return results;
    }

    const std::string targetIp = opts.targetIpOverride.empty() ? kMulticastAddr : opts.targetIpOverride;
    const uint16_t targetPort = opts.sadpPortOverride > 0
                                    ? static_cast<uint16_t>(opts.sadpPortOverride)
                                    : kMulticastPort;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(targetPort);
    ::inet_pton(AF_INET, targetIp.c_str(), &dst.sin_addr);

    const std::string probe = buildProbeXml(framedag_auth::randomHex(16));
    ::sendto(fd, probe.data(), probe.size(), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(200, opts.timeoutMs));
    char buf[8192];
    while (std::chrono::steady_clock::now() < deadline) {
        const int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count());
        if (remain <= 0) break;
        pollfd pfd{fd, POLLIN, 0};
        const int pr = ::poll(&pfd, 1, std::min(remain, 200));
        if (pr <= 0) continue;
        sockaddr_in src{};
        socklen_t srcLen = sizeof(src);
        const ssize_t n = ::recvfrom(fd, buf, sizeof(buf) - 1, 0,
                                     reinterpret_cast<sockaddr*>(&src), &srcLen);
        if (n <= 0) continue;
        buf[n] = '\0';
        DiscoveredDeviceInfo dev;
        if (parseProbeMatch(std::string(buf, static_cast<size_t>(n)), dev)) {
            if (dev.host.empty()) {
                char ipStr[INET_ADDRSTRLEN] = {};
                ::inet_ntop(AF_INET, &src.sin_addr, ipStr, sizeof(ipStr));
                dev.host = ipStr;
            }
            if (onFound) onFound(dev);
            results.push_back(std::move(dev));
        }
    }

    ::close(fd);
    return results;
}

} // namespace framedag_device
