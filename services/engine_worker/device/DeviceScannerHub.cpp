// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "DeviceScannerHub.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_set>

#include "DhipScanner.h"
#include "MdnsAndLocalScanner.h"
#include "OnvifClient.h"
#include "SADPScanner.h"

namespace framedag_device {

namespace {
std::string normKey(std::string s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c)) out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string deviceFingerprint(const DiscoveredDeviceInfo& d) {
    if (!d.macAddress.empty()) return "mac:" + normKey(d.macAddress);
    if (!d.serialNumber.empty()) return "sn:" + normKey(d.serialNumber);
    if (!d.endpointUuid.empty()) return "uuid:" + normKey(d.endpointUuid);
    return "hp:" + d.host + ":" + std::to_string(d.port) + ":" + d.protocol;
}
} // namespace

std::vector<DiscoveredDeviceInfo> DeviceScannerHub::scan(
    const DeviceScanOptions& opts,
    const std::function<void(const DiscoveredDeviceInfo&)>& onFound) {
    std::set<std::string> protos;
    for (const auto& p : opts.protocols) protos.insert(p);
    if (protos.empty()) {
        protos = {"hik_sadp", "onvif", "dahua_dhip", "mdns", "v4l2"};
    }

    std::mutex mutex;
    std::unordered_set<std::string> seen;
    std::vector<DiscoveredDeviceInfo> merged;

    auto emit = [&](const DiscoveredDeviceInfo& dev) {
        const std::string fp = deviceFingerprint(dev);
        std::lock_guard<std::mutex> lock(mutex);
        if (!seen.insert(fp).second) return;
        merged.push_back(dev);
        if (onFound) onFound(dev);
    };

    std::vector<std::thread> threads;
    if (protos.count("hik_sadp")) {
        threads.emplace_back([&]() { SADPScanner::scan(opts, emit); });
    }
    if (protos.count("onvif")) {
        threads.emplace_back([&]() { OnvifClient::discover(opts, emit); });
    }
    if (protos.count("dahua_dhip")) {
        threads.emplace_back([&]() { DhipScanner::scan(opts, emit); });
    }
    if (protos.count("mdns")) {
        threads.emplace_back([&]() { MdnsAndLocalScanner::scanMdns(opts, emit); });
    }
    if (protos.count("v4l2")) {
        threads.emplace_back([&]() { MdnsAndLocalScanner::scanV4l2(emit); });
    }
    if (protos.count("cidr") && !opts.cidr.empty()) {
        threads.emplace_back([&]() { MdnsAndLocalScanner::scanCidr(opts, emit); });
    }
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
    return merged;
}

} // namespace framedag_device
