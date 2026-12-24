// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_DHIP_SCANNER_H_
#define FRAMEDAG_DEVICE_DHIP_SCANNER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "DeviceTypes.h"

namespace framedag_device {

// Dahua DHIP discovery (UDP multicast 239.255.255.251:37810)
class DhipScanner {
public:
    static constexpr const char* kMulticastAddr = "239.255.255.251";
    static constexpr uint16_t kMulticastPort = 37810;

    static std::vector<uint8_t> buildDiscoveryPacket();
    static bool parseDiscoveryPacket(const uint8_t* data, size_t len, DiscoveredDeviceInfo& out);

    static std::vector<DiscoveredDeviceInfo> scan(
        const DeviceScanOptions& opts,
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);
};

} // namespace framedag_device

#endif // FRAMEDAG_DEVICE_DHIP_SCANNER_H_
