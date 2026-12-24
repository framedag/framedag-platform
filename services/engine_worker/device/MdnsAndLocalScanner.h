// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_MDNS_LOCAL_SCANNER_H_
#define FRAMEDAG_DEVICE_MDNS_LOCAL_SCANNER_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "DeviceTypes.h"

namespace framedag_device {

class MdnsAndLocalScanner {
public:
    static constexpr const char* kMdnsAddr = "224.0.0.251";
    static constexpr uint16_t kMdnsPort = 5353;

    static std::vector<uint8_t> buildMdnsQuery(const std::string& serviceName);
    static bool parseMdnsResponse(const uint8_t* data, size_t len,
                                  std::vector<DiscoveredDeviceInfo>& out);

    static std::vector<DiscoveredDeviceInfo> scanMdns(
        const DeviceScanOptions& opts,
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);

    static std::vector<DiscoveredDeviceInfo> scanV4l2(
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);

    // Parses CIDR (e.g. "192.168.1.0/24", capped at 254 hosts) or range ("192.168.1.1-192.168.1.50")
    static std::vector<std::string> expandCidrOrRange(const std::string& spec, size_t maxHosts = 254);

    static std::vector<DiscoveredDeviceInfo> scanCidr(
        const DeviceScanOptions& opts,
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);
};

} // namespace framedag_device

#endif // FRAMEDAG_DEVICE_MDNS_LOCAL_SCANNER_H_
