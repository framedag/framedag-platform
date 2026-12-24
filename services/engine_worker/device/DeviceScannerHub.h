// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_SCANNER_HUB_H_
#define FRAMEDAG_DEVICE_SCANNER_HUB_H_

#include <functional>
#include <vector>

#include "DeviceTypes.h"

namespace framedag_device {

// Orchestrates multi-protocol LAN discovery concurrently and deduplicates by MAC/SN/UUID/(host,port).
// onFound may be invoked concurrently from multiple scanner threads; callbacks must be thread-safe
// and should not perform blocking I/O (queue/offload work if needed).
class DeviceScannerHub {
public:
    static std::vector<DiscoveredDeviceInfo> scan(
        const DeviceScanOptions& opts,
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);
};

} // namespace framedag_device

#endif // FRAMEDAG_DEVICE_SCANNER_HUB_H_
