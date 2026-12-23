// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MdnsAndLocalScanner.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <linux/videodev2.h>
#include <map>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace framedag_device {

namespace {

void appendDnsName(std::vector<uint8_t>& buf, const std::string& name) {
    size_t start = 0;
    while (start < name.size()) {
        const size_t dot = name.find('.', start);
        const size_t end = (dot == std::string::npos) ? name.size() : dot;
        const size_t len = end - start;
        if (len > 0 && len < 64) {
            buf.push_back(static_cast<uint8_t>(len));
            buf.insert(buf.end(), name.begin() + static_cast<ptrdiff_t>(start),
                       name.begin() + static_cast<ptrdiff_t>(end));
        }
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    buf.push_back(0x00);
}

std::string readDnsName(const uint8_t* data, size_t len, size_t& off, int depth = 0) {
    if (depth > 8 || off >= len) return {};
    std::string out;
    size_t cur = off;
    bool jumped = false;
    while (cur < len) {
        const uint8_t l = data[cur];
        if (l == 0) {
            if (!jumped) off = cur + 1;
            break;
        }
        if ((l & 0xC0) == 0xC0) {
            if (cur + 1 >= len) break;
            const size_t ptr = (static_cast<size_t>(l & 0x3F) << 8) | data[cur + 1];
            if (!jumped) off = cur + 2;
            jumped = true;
            cur = ptr;
            if (++depth > 8) break;
            continue;
        }
        ++cur;
        if (cur + l > len) break;
        if (!out.empty()) out.push_back('.');
        out.append(reinterpret_cast<const char*>(data + cur), l);
        cur += l;
        if (!jumped) off = cur;
    }
    return out;
}

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

bool tcpPortOpen(const std::string& ip, int port, int timeoutMs) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    const int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        return false;
    }
    const int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        pollfd pfd{fd, POLLOUT, 0};
        if (::poll(&pfd, 1, timeoutMs) > 0 && (pfd.revents & POLLOUT)) {
            int err = 0;
            socklen_t elen = sizeof(err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                ok = true;
            }
        }
    }
    ::close(fd);
    return ok;
}

uint32_t parseIpv4HostOrder(const std::string& ip, bool& ok) {
    in_addr a{};
    if (::inet_pton(AF_INET, ip.c_str(), &a) != 1) {
        ok = false;
        return 0;
    }
    ok = true;
    return ntohl(a.s_addr);
}

std::string formatIpv4HostOrder(uint32_t v) {
    in_addr a{};
    a.s_addr = htonl(v);
    char buf[INET_ADDRSTRLEN] = {};
    ::inet_ntop(AF_INET, &a, buf, sizeof(buf));
    return std::string(buf);
}

} // namespace

std::vector<uint8_t> MdnsAndLocalScanner::buildMdnsQuery(const std::string& serviceName) {
    std::vector<uint8_t> q(12, 0);
    q[5] = 1; // QDCOUNT = 1
    appendDnsName(q, serviceName);
    q.push_back(0x00);
    q.push_back(0x0C); // PTR
    q.push_back(0x00);
    q.push_back(0x01); // IN
    return q;
}

bool MdnsAndLocalScanner::parseMdnsResponse(const uint8_t* data, size_t len,
                                            std::vector<DiscoveredDeviceInfo>& out) {
    if (!data || len < 12) return false;
    const uint16_t qdCount = readBe16(data + 4);
    const uint16_t anCount = readBe16(data + 6);
    const uint16_t nsCount = readBe16(data + 8);
    const uint16_t arCount = readBe16(data + 10);
    const uint16_t totalRR = static_cast<uint16_t>(anCount + nsCount + arCount);
    if (totalRR == 0) return false;

    size_t off = 12;
    for (uint16_t i = 0; i < qdCount && off < len; ++i) {
        readDnsName(data, len, off);
        if (off + 4 > len) return false;
        off += 4;
    }

    struct SrvInfo { std::string target; int port = 554; };
    std::map<std::string, std::string> ptrs; // instance -> service
    std::map<std::string, SrvInfo> srvs;
    std::map<std::string, std::string> addrs;

    for (uint16_t i = 0; i < totalRR && off < len; ++i) {
        const std::string name = readDnsName(data, len, off);
        if (off + 10 > len) break;
        const uint16_t type = readBe16(data + off);
        const uint16_t rdLen = readBe16(data + off + 8);
        off += 10;
        if (off + rdLen > len) break;
        const size_t rdataEnd = off + rdLen;

        if (type == 12) { // PTR
            size_t tmp = off;
            const std::string inst = readDnsName(data, len, tmp);
            if (!inst.empty()) ptrs[inst] = name;
        } else if (type == 33 && rdLen >= 6) { // SRV
            const int port = readBe16(data + off + 4);
            size_t tmp = off + 6;
            const std::string target = readDnsName(data, len, tmp);
            srvs[name] = SrvInfo{target, port};
        } else if (type == 1 && rdLen == 4) { // A
            char buf[INET_ADDRSTRLEN] = {};
            ::inet_ntop(AF_INET, data + off, buf, sizeof(buf));
            addrs[name] = buf;
        }
        off = rdataEnd;
    }

    bool found = false;
    for (const auto& [inst, svc] : ptrs) {
        DiscoveredDeviceInfo d;
        d.protocol = "mdns";
        d.vendor = "mDNS";
        d.model = inst;
        if (auto sit = srvs.find(inst); sit != srvs.end()) {
            const bool isRtsp = (svc.find("_rtsp") != std::string::npos);
            d.port = isRtsp ? 80 : sit->second.port;
            d.rtspPort = isRtsp ? sit->second.port : 554;
            if (auto ait = addrs.find(sit->second.target); ait != addrs.end()) {
                d.host = ait->second;
            }
            d.extra = {{"service", svc}, {"target", sit->second.target}};
        } else {
            d.extra = {{"service", svc}};
        }
        if (!d.host.empty() || !d.model.empty()) {
            out.push_back(std::move(d));
            found = true;
        }
    }
    return found;
}

std::vector<DiscoveredDeviceInfo> MdnsAndLocalScanner::scanMdns(
    const DeviceScanOptions& opts,
    const std::function<void(const DiscoveredDeviceInfo&)>& onFound) {
    std::vector<DiscoveredDeviceInfo> results;
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return results;

    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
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

    const std::string targetIp = opts.targetIpOverride.empty() ? kMdnsAddr : opts.targetIpOverride;
    const uint16_t targetPort = opts.mdnsPortOverride > 0
                                    ? static_cast<uint16_t>(opts.mdnsPortOverride)
                                    : kMdnsPort;
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(targetPort);
    ::inet_pton(AF_INET, targetIp.c_str(), &dst.sin_addr);

    for (const char* svc : {"_rtsp._tcp.local", "_onvif._tcp.local"}) {
        const auto q = buildMdnsQuery(svc);
        ::sendto(fd, q.data(), q.size(), 0, reinterpret_cast<sockaddr*>(&dst), sizeof(dst));
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max(200, opts.timeoutMs));
    uint8_t buf[4096];
    while (std::chrono::steady_clock::now() < deadline) {
        const int remain = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now())
                .count());
        if (remain <= 0) break;
        pollfd pfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, std::min(remain, 150)) <= 0) continue;
        sockaddr_in src{};
        socklen_t srcLen = sizeof(src);
        const ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0,
                                     reinterpret_cast<sockaddr*>(&src), &srcLen);
        if (n <= 0) continue;
        std::vector<DiscoveredDeviceInfo> batch;
        if (parseMdnsResponse(buf, static_cast<size_t>(n), batch)) {
            char ipStr[INET_ADDRSTRLEN] = {};
            ::inet_ntop(AF_INET, &src.sin_addr, ipStr, sizeof(ipStr));
            for (auto& d : batch) {
                if (d.host.empty()) d.host = ipStr;
                if (onFound) onFound(d);
                results.push_back(std::move(d));
            }
        }
    }

    ::close(fd);
    return results;
}

std::vector<DiscoveredDeviceInfo> MdnsAndLocalScanner::scanV4l2(
    const std::function<void(const DiscoveredDeviceInfo&)>& onFound) {
    std::vector<DiscoveredDeviceInfo> results;
    for (int i = 0; i < 16; ++i) {
        const std::string path = "/dev/video" + std::to_string(i);
        if (!std::filesystem::exists(path)) continue;
        const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        v4l2_capability cap{};
        if (::ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            const uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS)
                                      ? cap.device_caps
                                      : cap.capabilities;
            if (caps & V4L2_CAP_VIDEO_CAPTURE) {
                DiscoveredDeviceInfo d;
                d.protocol = "v4l2";
                d.vendor = reinterpret_cast<const char*>(cap.driver);
                d.model = reinterpret_cast<const char*>(cap.card);
                d.serialNumber = reinterpret_cast<const char*>(cap.bus_info);
                d.host = path;
                d.port = 0;
                d.rtspPort = 0;
                d.activated = true;
                d.channelCount = 1;
                d.extra = {{"busInfo", d.serialNumber}, {"devicePath", path}};
                if (onFound) onFound(d);
                results.push_back(std::move(d));
            }
        }
        ::close(fd);
    }
    return results;
}

std::vector<std::string> MdnsAndLocalScanner::expandCidrOrRange(const std::string& spec, size_t maxHosts) {
    std::vector<std::string> out;
    if (spec.empty()) return out;

    const size_t dash = spec.find('-');
    if (dash != std::string::npos) {
        bool ok1 = false, ok2 = false;
        const uint32_t s = parseIpv4HostOrder(spec.substr(0, dash), ok1);
        const uint32_t e = parseIpv4HostOrder(spec.substr(dash + 1), ok2);
        if (ok1 && ok2 && e >= s) {
            for (uint32_t ip = s; ip <= e && out.size() < maxHosts; ++ip) {
                out.push_back(formatIpv4HostOrder(ip));
            }
        }
        return out;
    }

    const size_t slash = spec.find('/');
    if (slash != std::string::npos) {
        bool ok = false;
        const uint32_t base = parseIpv4HostOrder(spec.substr(0, slash), ok);
        if (!ok) return out;
        int prefix = 32;
        try {
            prefix = std::stoi(spec.substr(slash + 1));
        } catch (...) {
            return out;
        }
        if (prefix < 0 || prefix > 32) return out;
        if (prefix < 24) prefix = 24; // cap scan range to /24
        const uint32_t mask = (prefix == 0) ? 0u : (0xFFFFFFFFu << (32 - prefix));
        const uint32_t net = base & mask;
        const uint32_t bcast = net | (~mask);
        if (prefix >= 31) {
            for (uint32_t ip = net; ip <= bcast && out.size() < maxHosts; ++ip) {
                out.push_back(formatIpv4HostOrder(ip));
            }
        } else {
            for (uint32_t ip = net + 1; ip < bcast && out.size() < maxHosts; ++ip) {
                out.push_back(formatIpv4HostOrder(ip));
            }
        }
        return out;
    }

    bool ok = false;
    parseIpv4HostOrder(spec, ok);
    if (ok) out.push_back(spec);
    return out;
}

std::vector<DiscoveredDeviceInfo> MdnsAndLocalScanner::scanCidr(
    const DeviceScanOptions& opts,
    const std::function<void(const DiscoveredDeviceInfo&)>& onFound) {
    std::vector<DiscoveredDeviceInfo> results;
    const auto ips = expandCidrOrRange(opts.cidr, 254);
    if (ips.empty()) return results;

    std::mutex resMutex;
    std::atomic<size_t> idx{0};
    const size_t workers = std::min<size_t>(16, ips.size());
    std::vector<std::thread> threads;
    threads.reserve(workers);
    const int probeMs = std::clamp(opts.timeoutMs / 6, 150, 400);

    for (size_t t = 0; t < workers; ++t) {
        threads.emplace_back([&]() {
            while (true) {
                const size_t i = idx.fetch_add(1);
                if (i >= ips.size()) break;
                const auto& ip = ips[i];
                const bool rtspOpen = tcpPortOpen(ip, 554, probeMs);
                const bool httpOpen = tcpPortOpen(ip, 80, probeMs);
                const bool sdkOpen = tcpPortOpen(ip, 8000, probeMs);
                if (rtspOpen || sdkOpen || httpOpen) {
                    if (!rtspOpen && !sdkOpen) continue; // skip plain web servers
                    DiscoveredDeviceInfo d;
                    d.protocol = "cidr";
                    d.vendor = sdkOpen ? "Hikvision/Compatible" : "Generic RTSP";
                    d.model = sdkOpen ? "IP Camera (8000/554)" : "RTSP Device";
                    d.host = ip;
                    d.port = httpOpen ? 80 : (sdkOpen ? 8000 : 554);
                    d.rtspPort = 554;
                    d.activated = true;
                    d.channelCount = 1;
                    d.extra = {{"rtspOpen", rtspOpen}, {"httpOpen", httpOpen}, {"sdk8000Open", sdkOpen}};
                    if (onFound) onFound(d);
                    std::lock_guard<std::mutex> lock(resMutex);
                    results.push_back(std::move(d));
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    return results;
}

} // namespace framedag_device
