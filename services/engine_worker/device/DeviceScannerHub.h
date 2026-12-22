// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef VISION_DEVICE_SCANNER_HUB_H_
#define VISION_DEVICE_SCANNER_HUB_H_

#include <functional>
#include <vector>

#include "DeviceTypes.h"

namespace vision_device {

// Orchestrates multi-protocol LAN discovery concurrently and deduplicates by MAC/SN/UUID/(host,port)
class DeviceScannerHub {
public:
    static std::vector<DiscoveredDeviceInfo> scan(
        const DeviceScanOptions& opts,
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);
};

} // namespace vision_device

#endif // VISION_DEVICE_SCANNER_HUB_H_
