// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_DEVICE_SADP_SCANNER_H_
#define VISION_DEVICE_SADP_SCANNER_H_

#include <functional>
#include <string>
#include <vector>

#include "DeviceTypes.h"

namespace vision_device {

class SADPScanner {
public:
    static constexpr const char* kMulticastAddr = "239.255.255.250";
    static constexpr uint16_t kMulticastPort = 37020;

    static std::string buildProbeXml(const std::string& uuid);
    static bool parseProbeMatch(const std::string& xml, DiscoveredDeviceInfo& out);

    static std::vector<DiscoveredDeviceInfo> scan(
        const DeviceScanOptions& opts,
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);
};

} // namespace vision_device

#endif // VISION_DEVICE_SADP_SCANNER_H_
