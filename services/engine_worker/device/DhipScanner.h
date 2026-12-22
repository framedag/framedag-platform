// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_DEVICE_DHIP_SCANNER_H_
#define VISION_DEVICE_DHIP_SCANNER_H_

#include <functional>
#include <string>
#include <vector>

#include "DeviceTypes.h"

namespace vision_device {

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

} // namespace vision_device

#endif // VISION_DEVICE_DHIP_SCANNER_H_
