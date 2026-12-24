// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_DEVICE_ISAPI_CLIENT_H_
#define FRAMEDAG_DEVICE_ISAPI_CLIENT_H_

#include <string>

#include <nlohmann/json.hpp>

#include "DeviceTypes.h"

namespace framedag_device {

// Hikvision ISAPI HTTP client with RFC 2617 HTTP Digest authentication
class IsapiClient {
public:
    static DeviceProbeResult probeDevice(const std::string& host,
                                         int port,
                                         int rtspPort,
                                         const nlohmann::json& auth,
                                         int timeoutMs = 4000);

    static bool controlPtz(const PtzCommand& cmd, std::string& messageOut);

    static bool maintenance(const MaintenanceRequest& req, std::string& messageOut);

    // Helper exposed for unit testing
    static std::string buildDigestAuthHeader(const std::string& method,
                                             const std::string& uri,
                                             const std::string& username,
                                             const std::string& password,
                                             const std::string& wwwAuthenticate,
                                             const std::string& cnonce = "0a4f113b",
                                             const std::string& nc = "00000001");
};

} // namespace framedag_device

#endif // FRAMEDAG_DEVICE_ISAPI_CLIENT_H_
