// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_SADP_SCANNER_H_
#define FRAMEDAG_DEVICE_SADP_SCANNER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "DeviceTypes.h"

namespace framedag_device {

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

} // namespace framedag_device

#endif // FRAMEDAG_DEVICE_SADP_SCANNER_H_
