// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_ONVIF_CLIENT_H_
#define FRAMEDAG_DEVICE_ONVIF_CLIENT_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "DeviceTypes.h"

namespace framedag_device {

// ONVIF WS-Discovery + SOAP Device/Media/PTZ client with WS-UsernameToken SHA-1 Digest
class OnvifClient {
public:
    static constexpr const char* kMulticastAddr = "239.255.255.250";
    static constexpr uint16_t kMulticastPort = 3702;

    static std::string buildWsDiscoveryProbe(const std::string& uuid);
    static bool parseProbeMatch(const std::string& xml, DiscoveredDeviceInfo& out);

    static std::vector<DiscoveredDeviceInfo> discover(
        const DeviceScanOptions& opts,
        const std::function<void(const DiscoveredDeviceInfo&)>& onFound = nullptr);

    static DeviceProbeResult probeDevice(const std::string& xaddrOrHost,
                                         int port,
                                         const nlohmann::json& auth,
                                         int timeoutMs = 4500);

    static bool controlPtz(const PtzCommand& cmd, std::string& messageOut);

    static bool maintenance(const MaintenanceRequest& req, std::string& messageOut);

    // Helper exposed for tests
    static std::string buildSecurityHeader(const std::string& username,
                                           const std::string& password,
                                           int64_t timeOffsetSec = 0);
};

} // namespace framedag_device

#endif // FRAMEDAG_DEVICE_ONVIF_CLIENT_H_
