// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "DeviceScannerHub.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DhipScanner.h"
#include "MdnsAndLocalScanner.h"
#include "OnvifClient.h"
#include "SADPScanner.h"

namespace framedag_device {

namespace {
std::string normKey(std::string_view s) {
    std::string out;
    out.reserve(s.size());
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
    std::set<std::string> protos(opts.protocols.begin(), opts.protocols.end());
    if (protos.empty()) {
        protos = {"hik_sadp", "onvif", "dahua_dhip", "mdns", "v4l2"};
    }

    std::mutex mutex;
    std::unordered_set<std::string> seen;
    std::vector<DiscoveredDeviceInfo> merged;

    auto emit = [&](const DiscoveredDeviceInfo& dev) {
        const std::string fp = deviceFingerprint(dev);
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!seen.insert(fp).second) return;
            merged.push_back(dev);
        }
        // Invoke external callback outside the internal lock to avoid re-entrancy/deadlocks.
        if (onFound) onFound(dev);
    };

    std::vector<std::jthread> threads;
    auto addThread = [&](auto fn) {
        threads.emplace_back([fn = std::move(fn)]() mutable noexcept {
            try {
                fn();
            } catch (...) {
                // A failing scanner must not take down the whole discovery pass.
            }
        });
    };

    if (protos.count("hik_sadp")) {
        addThread([&]() { SADPScanner::scan(opts, emit); });
    }
    if (protos.count("onvif")) {
        addThread([&]() { OnvifClient::discover(opts, emit); });
    }
    if (protos.count("dahua_dhip")) {
        addThread([&]() { DhipScanner::scan(opts, emit); });
    }
    if (protos.count("mdns")) {
        addThread([&]() { MdnsAndLocalScanner::scanMdns(opts, emit); });
    }
    if (protos.count("v4l2")) {
        addThread([&]() { MdnsAndLocalScanner::scanV4l2(emit); });
    }
    if (protos.count("cidr") && !opts.cidr.empty()) {
        addThread([&]() { MdnsAndLocalScanner::scanCidr(opts, emit); });
    }
    for (auto& t : threads) {
        if (t.joinable()) t.join();
    }
    return merged;
}

} // namespace framedag_device
