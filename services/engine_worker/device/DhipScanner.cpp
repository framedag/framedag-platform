// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "DhipScanner.h"

#include <arpa/inet.h>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace framedag_device {

namespace {
constexpr uint8_t kDhipHeaderPrefix[4] = {0x20, 0x00, 0x00, 0x00};

void writeLe32(uint8_t* dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFF);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}
} // namespace

std::vector<uint8_t> DhipScanner::buildDiscoveryPacket() {
    const std::string body =
        R"JSON({"method":"DHDiscover.search","params":{"mac":"","uni":1}})JSON";
    std::vector<uint8_t> pkt(32 + body.size(), 0);
    std::memcpy(pkt.data(), kDhipHeaderPrefix, 4);
    pkt[4] = 'D';
    pkt[5] = 'H';
    pkt[6] = 'I';
    pkt[7] = 'P';
    writeLe32(pkt.data() + 16, static_cast<uint32_t>(body.size()));
    writeLe32(pkt.data() + 24, static_cast<uint32_t>(body.size()));
    std::memcpy(pkt.data() + 32, body.data(), body.size());
    return pkt;
}

bool DhipScanner::parseDiscoveryPacket(const uint8_t* data, size_t len, DiscoveredDeviceInfo& out) {
    if (!data || len < 10) return false;
    size_t jsonStart = 0;
    if (len >= 32 && data[0] == 0x20) {
        jsonStart = 32;
    } else {
        for (size_t i = 0; i < len; ++i) {
            if (data[i] == '{') {
                jsonStart = i;
                break;
            }
        }
    }
    if (jsonStart >= len || data[jsonStart] != '{') return false;
    std::string raw(reinterpret_cast<const char*>(data + jsonStart), len - jsonStart);
    while (!raw.empty() && raw.back() == '\0') raw.pop_back();
    auto j = nlohmann::json::parse(raw, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;

    const auto& params = j.contains("params") && j["params"].is_object() ? j["params"] : j;
    const auto& devInfo = params.contains("deviceInfo") && params["deviceInfo"].is_object()
                              ? params["deviceInfo"]
                              : params;

    std::string ip;
    if (devInfo.contains("IPv4Address") && devInfo["IPv4Address"].is_object()) {
        ip = devInfo["IPv4Address"].value("IPAddress", "");
    } else {
        ip = devInfo.value("IPv4Address", devInfo.value("ip", ""));
    }
    const std::string mac = j.value("mac", params.value("mac", devInfo.value("mac", "")));
    const std::string sn = devInfo.value("SerialNo", devInfo.value("serialNo", ""));
    if (ip.empty() && mac.empty() && sn.empty()) return false;

    out = DiscoveredDeviceInfo{};
    out.protocol = "dahua_dhip";
    out.vendor = devInfo.value("Vendor", "Dahua");
    out.model = devInfo.value("DeviceType", devInfo.value("DeviceClass", "IPC"));
    out.serialNumber = sn;
    out.macAddress = mac;
    out.host = ip;
    out.port = devInfo.value("HttpPort", 80);
    out.rtspPort = devInfo.value("RtspPort", 554);
    out.firmwareVersion = devInfo.value("Version", "");
    out.activated = devInfo.value("Init", 1) != 0;
    out.channelCount = std::max(1, devInfo.value("VideoInputChannels", 1));
    out.extra = {
        {"tcpPort", devInfo.value("Port", 37777)},
        {"deviceClass", devInfo.value("DeviceClass", "")},
        {"rtspTemplate",
         "rtsp://" + ip + ":" + std::to_string(out.rtspPort) + "/cam/realmonitor?channel=1&subtype=0"},
    };
    return true;
}

std::vector<DiscoveredDeviceInfo> DhipScanner::scan(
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
    const uint16_t targetPort = opts.dhipPortOverride > 0
                                    ? static_cast<uint16_t>(opts.dhipPortOverride)
                                    : kMulticastPort;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(targetPort);
    ::inet_pton(AF_INET, targetIp.c_str(), &dst.sin_addr);

    const auto pkt = buildDiscoveryPacket();
    ::sendto(fd, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(200, opts.timeoutMs));
    uint8_t buf[8192];
    while (std::chrono::steady_clock::now() < deadline) {
        const int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count());
        if (remain <= 0) break;
        pollfd pfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, std::min(remain, 200)) <= 0) continue;
        sockaddr_in src{};
        socklen_t srcLen = sizeof(src);
        const ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0,
                                     reinterpret_cast<sockaddr*>(&src), &srcLen);
        if (n <= 0) continue;
        DiscoveredDeviceInfo dev;
        if (parseDiscoveryPacket(buf, static_cast<size_t>(n), dev)) {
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
