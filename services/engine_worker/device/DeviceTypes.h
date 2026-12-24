// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_TYPES_H_
#define FRAMEDAG_DEVICE_TYPES_H_

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace framedag_device {

// JSON fields are used as the protocol/API boundary representation; callers should
// validate types before converting to typed protocol structures.

struct DiscoveredDeviceInfo {
    std::string protocol; // hik_sadp | onvif | gb28181 | dahua_dhip | mdns | v4l2 | cidr
    std::string vendor;
    std::string model;
    std::string serialNumber;
    std::string macAddress;
    std::string host;
    int port = 80;
    int rtspPort = 554;
    std::string xaddr;
    std::string endpointUuid;
    std::string firmwareVersion;
    bool activated = true;
    int channelCount = 1;
    nlohmann::json extra = nlohmann::json::object();
};

struct DeviceChannelInfo {
    int channelNo = 1;
    std::string externalId;
    std::string name;
    std::string status = "online";
    bool ptzSupported = false;
    nlohmann::json profiles = nlohmann::json::array(); // [{profile, codec, width, height, fps, uri, snapshot_uri, token}]
    nlohmann::json extra = nlohmann::json::object();
};

struct DeviceProbeResult {
    bool ok = false;
    std::string error;
    std::string vendor;
    std::string model;
    std::string serialNumber;
    std::string macAddress;
    std::string firmwareVersion;
    nlohmann::json capabilities = nlohmann::json::object();
    std::vector<DeviceChannelInfo> channels;
};

struct DeviceScanOptions {
    std::vector<std::string> protocols = {"hik_sadp", "onvif", "dahua_dhip", "mdns", "v4l2"};
    std::string cidr;
    int timeoutMs = 2500;
    // Loopback/test overrides (optional)
    std::string targetIpOverride;
    int sadpPortOverride = 0;
    int onvifPortOverride = 0;
    int dhipPortOverride = 0;
    int mdnsPortOverride = 0;
    std::string v4l2DirOverride; // unused unless testing
    bool loopbackOnly = false;
};

struct PtzCommand {
    std::string protocol;
    std::string host;
    int port = 80;
    std::string xaddr;
    std::string channelExternalId;
    int channelNo = 1;
    nlohmann::json auth = nlohmann::json::object();
    std::string action; // up | down | left | right | zoom_in | zoom_out | stop | preset_goto
    double speed = 0.5;
    int presetId = 1;
};

struct MaintenanceRequest {
    std::string protocol;
    std::string host;
    int port = 80;
    std::string xaddr;
    nlohmann::json auth = nlohmann::json::object();
    std::string action; // sync_time | reboot | test_connection
};

} // namespace framedag_device

#endif // FRAMEDAG_DEVICE_TYPES_H_
