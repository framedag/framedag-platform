// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneServer.h"
#include "server/ControlPlaneInternal.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <poll.h>
#include <regex>
#include <set>
#include <spawn.h>
#include <sstream>
#include <stop_token>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>

#include <boost/asio/connect.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <openssl/hmac.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "Crypto.h"
#include "DagSpec.h"
#include "Event.h"
#include "EventNotifier.h"
#include "FramePacket.h"
#include "ZipWriter.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace framedag_cp {

using namespace cp_detail;

nlohmann::json ControlPlaneServer::annotateDiscoveredDevice(const nlohmann::json& dev) {
    nlohmann::json out = dev;
    const std::string mac = dev.value("macAddress", "");
    const std::string sn = dev.value("serialNumber", "");
    const std::string gbId = dev.value("gbDeviceId", "");
    auto existing = m_store.findDeviceByFingerprint(mac, sn, gbId, false);
    if (existing) {
        const std::string curHost = existing->value("host", "");
        const std::string foundHost = dev.value("host", "");
        out["matchedDeviceId"] = existing->value("id", "");
        out["matchedDeviceName"] = existing->value("name", "");
        out["previousHost"] = curHost;
        if (!foundHost.empty() && !curHost.empty() && foundHost != curHost) {
            out["matchStatus"] = "ip_changed";
        } else {
            out["matchStatus"] = "adopted";
        }
    } else if (!dev.value("activated", true)) {
        out["matchStatus"] = "unactivated";
    } else {
        out["matchStatus"] = "new";
    }
    return out;
}

void ControlPlaneServer::handleDeviceOfflineCascade(const std::string& deviceId,
                                                    const std::string& reason) {
    if (!m_store.updateDeviceStatus(deviceId, "offline", 0, reason)) {
        spdlog::warn("Persistence operation failed: {}", "updateDeviceStatus");
    }
    auto streams = m_store.listStreamsByDevice(deviceId, false);
    auto deps = m_store.listDeployments();
    for (const auto& s : streams) {
        const std::string sid = s.value("id", "");
        if (!m_store.updateStreamStatus(sid, "offline", 0, 0, 0, 0, "", reason, 0)) {
            spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
        }
        for (const auto& d : deps) {
            if (d.value("status", "") != "running") continue;
            const auto depInputs = extractDeploymentInputs(d);
            bool usesStream = false;
            for (const auto& [_, depSid] : depInputs) {
                if (depSid == sid) {
                    usesStream = true;
                    break;
                }
            }
            if (usesStream) reconcileDeployment(d, true);
        }
    }
}


bool ControlPlaneServer::handleDeviceRoutes(RequestContext& rc) {
    // Device Management APIs
    if (rc.req.method() == http::verb::get && rc.path == "/v1/devices/gb28181/info") {
        if (!rc.requireScope("devices:read")) return true;
        nlohmann::json regArr = nlohmann::json::array();
        if (m_gbServer) {
            for (const auto& s : m_gbServer->listRegisteredDevices()) {
                auto existing = m_store.findDeviceByFingerprint("", "", s.gbDeviceId, false);
                nlohmann::json chs = nlohmann::json::array();
                for (const auto& c : s.channels) {
                    chs.push_back({
                        {"deviceId", c.deviceId},
                        {"name", c.name},
                        {"status", c.status},
                        {"ptzSupported", c.ptzSupported},
                    });
                }
                regArr.push_back({
                    {"gbDeviceId", s.gbDeviceId},
                    {"remoteIp", s.remoteIp},
                    {"remotePort", s.remotePort},
                    {"status", s.status},
                    {"lastRegisterMs", s.lastRegisterMs},
                    {"lastKeepaliveMs", s.lastKeepaliveMs},
                    {"channelCount", s.channels.size()},
                    {"channels", std::move(chs)},
                    {"adopted", existing.has_value()},
                    {"matchedDeviceId", existing ? existing->value("id", "") : ""},
                });
            }
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"enabled", m_gbServer != nullptr},
                           {"sipId", m_cfg.gb28181SipId},
                           {"realm", m_cfg.gb28181Realm},
                           {"host", m_cfg.gb28181Host},
                           {"port", m_gbServer ? m_gbServer->boundPort() : m_cfg.gb28181Port},
                           {"autoAdopt", m_cfg.gb28181AutoAdopt},
                           {"registeredDevices", std::move(regArr)}},
                          rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/devices/scan") {
        if (!rc.requireScope("devices:read")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string workerId = body.value("workerId", "");
        const std::string waddr = resolveWorkerAddress(workerId);
        if (waddr.empty()) {
            rc.send(makeJsonResp(http::status::service_unavailable,
                              {{"error", "no_worker_available"}}, rc.cors));
            return true;
        }
        const std::string scanId = "scan_" + framedag_auth::randomHex(5);
        auto stub = getWorkerStub(waddr);
        grpc::ClientContext ctx;
        const int64_t timeoutMs =
            std::clamp<int64_t>(jInt64(body, "timeoutMs", 2000), 100, 60000);
        ctx.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::milliseconds(timeoutMs + 4000));
        framedag::worker::ScanDevicesRequest sreq;
        if (body.contains("protocols") && body["protocols"].is_array()) {
            for (const auto& p : body["protocols"]) {
                if (p.is_string()) sreq.add_protocols(p.get<std::string>());
            }
        }
        sreq.set_cidr(jStr(body, "cidr", ""));
        sreq.set_timeout_ms(static_cast<int32_t>(timeoutMs));
        if (body.contains("extra") && body["extra"].is_object()) {
            sreq.set_extra_json(body["extra"].dump());
        }

        nlohmann::json items = nlohmann::json::array();
        auto reader = stub->ScanDevices(&ctx, sreq);
        framedag::common::DiscoveredDevice d;
        while (reader->Read(&d)) {
            nlohmann::json item = {
                {"protocol", d.protocol()},
                {"vendor", d.vendor()},
                {"model", d.model()},
                {"serialNumber", d.serial_number()},
                {"macAddress", d.mac_address()},
                {"host", d.host()},
                {"port", d.port()},
                {"rtspPort", d.rtsp_port()},
                {"xaddr", d.xaddr()},
                {"endpointUuid", d.endpoint_uuid()},
                {"firmwareVersion", d.firmware_version()},
                {"activated", d.activated()},
                {"channelCount", d.channel_count()},
                {"extra", parseJsonSafe(d.extra_json(), nlohmann::json::object())},
                {"workerId", workerId},
            };
            items.push_back(annotateDiscoveredDevice(item));
        }
        nlohmann::json session = {
            {"scanId", scanId},
            {"workerId", workerId},
            {"status", "completed"},
            {"devices", items},
            {"finishedAtMs", nowMs()},
        };
        {
            std::lock_guard<std::mutex> lock(m_scanMutex);
            constexpr size_t kMaxScanSessions = 128;
            while (m_scanSessions.size() >= kMaxScanSessions) {
                auto oldest = m_scanSessions.begin();
                for (auto it = m_scanSessions.begin(); it != m_scanSessions.end(); ++it) {
                    if (jInt64(it->second, "finishedAtMs", 0) <
                        jInt64(oldest->second, "finishedAtMs", 0)) {
                        oldest = it;
                    }
                }
                if (oldest == m_scanSessions.end()) break;
                m_scanSessions.erase(oldest);
            }
            m_scanSessions[scanId] = session;
        }
        rc.send(makeJsonResp(http::status::ok, session, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/devices") {
        if (!rc.requireScope("devices:read")) return true;
        auto list = m_store.listDevices(false);
        if (rc.query.count("protocol") && !rc.query["protocol"].empty()) {
            nlohmann::json filtered = nlohmann::json::array();
            for (auto& d : list) {
                if (d.value("protocol", "") == rc.query["protocol"]) filtered.push_back(std::move(d));
            }
            list = std::move(filtered);
        }
        rc.send(makeJsonResp(http::status::ok, {{"devices", std::move(list)}}, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/devices") {
        if (!rc.requireScope("devices:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string id = body.value("id", "dev_" + framedag_auth::randomHex(5));
        body["id"] = id;
        if (!body.contains("name") || body.value("name", "").empty()) {
            body["name"] = body.value("host", body.value("gbDeviceId", id));
        }
        if (!m_store.insertDevice(body)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "device_create_failed"}}, rc.cors));
            return true;
        }
        // Insert initial default channel so device can immediately map to streams
        const std::string proto = body.value("protocol", "onvif");
        const std::string host = body.value("host", "");
        const int rtspPort = body.value("rtspPort", 554);
        std::string mainUri;
        std::string subUri;
        if (proto == "hik_sadp") {
            mainUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/Streaming/Channels/101";
            subUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/Streaming/Channels/102";
        } else if (proto == "dahua_dhip") {
            mainUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=0";
            subUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=1";
        } else if (proto == "gb28181") {
            const std::string gid = body.value("gbDeviceId", "");
            mainUri = "gb28181://" + gid + "/" + gid;
        } else if (proto == "v4l2") {
            mainUri = host;
        } else {
            mainUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/stream1";
        }
        nlohmann::json profs = nlohmann::json::array({
            {{"profile", "main"}, {"token", "main"}, {"codec", "h264"}, {"width", 1920}, {"height", 1080}, {"fps", 25}, {"uri", mainUri}},
        });
        if (!subUri.empty()) {
            profs.push_back({{"profile", "sub"}, {"token", "sub"}, {"codec", "h264"}, {"width", 640}, {"height", 360}, {"fps", 15}, {"uri", subUri}});
        }
        if (!m_store.replaceDeviceChannels(id, nlohmann::json::array({{
            {"channelNo", 1},
            {"externalId", proto == "gb28181" ? body.value("gbDeviceId", "1") : "1"},
            {"name", body.value("name", id) + " Channel 1"},
            {"status", "online"},
            {"ptzSupported", proto == "hik_sadp" || proto == "onvif" || proto == "gb28181"},
            {"profiles", profs},
        }}))) {
            spdlog::warn("Persistence operation failed: {}", "replaceDeviceChannels");
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "device.create", id, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        auto created = *m_store.findDevice(id, false);
        created["channels"] = m_store.listDeviceChannels(id);
        rc.send(makeJsonResp(http::status::created, created, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/devices/batch-adopt") {
        if (!rc.requireScope("devices:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const auto defaultAuth = body.value("auth", nlohmann::json::object());
        const bool createMainStream = body.value("createMainStream", true);
        const std::string workerId = body.value("workerId", "");
        nlohmann::json adopted = nlohmann::json::array();

        if (body.contains("devices") && body["devices"].is_array()) {
            for (const auto& item : body["devices"]) {
                const std::string mac = item.value("macAddress", "");
                const std::string sn = item.value("serialNumber", "");
                const std::string gbId = item.value("gbDeviceId", "");
                auto existing = m_store.findDeviceByFingerprint(mac, sn, gbId, false);
                std::string devId;
                if (existing) {
                    devId = existing->value("id", "");
                    const std::string oldHost = existing->value("host", "");
                    const std::string newHost = item.value("host", oldHost);
                    nlohmann::json patch = {{"host", newHost}, {"port", item.value("port", existing->value("port", 80))}};
                    if (defaultAuth.is_object() && !defaultAuth.empty()) patch["auth"] = defaultAuth;
                    if (!m_store.updateDevice(devId, patch)) {
                        spdlog::warn("Persistence operation failed: {}", "updateDevice");
                    }
                    if (!oldHost.empty() && !newHost.empty() && oldHost != newHost) {
                        m_store.syncDeviceHostToStreams(devId, oldHost, newHost);
                    }
                } else {
                    devId = "dev_" + framedag_auth::randomHex(5);
                    nlohmann::json doc = item;
                    doc["id"] = devId;
                    if (!doc.contains("name") || doc.value("name", "").empty()) {
                        const std::string mdl = doc.value("model", "");
                        const std::string h = doc.value("host", "");
                        doc["name"] = mdl.empty() ? h : (mdl + " (" + h + ")");
                    }
                    if (!workerId.empty() && doc.value("workerId", "").empty()) {
                        doc["workerId"] = workerId;
                    }
                    doc["auth"] = item.contains("auth") && item["auth"].is_object() && !item["auth"].empty()
                                      ? item["auth"]
                                      : defaultAuth;
                    if (!m_store.insertDevice(doc)) {
                        spdlog::warn("Persistence operation failed: {}", "insertDevice");
                    }

                    const std::string proto = doc.value("protocol", "onvif");
                    const std::string host = doc.value("host", "");
                    const int rtspPort = doc.value("rtspPort", 554);
                    std::string uri = proto == "hik_sadp"
                                          ? ("rtsp://" + host + ":" + std::to_string(rtspPort) + "/Streaming/Channels/101")
                                          : proto == "dahua_dhip"
                                                ? ("rtsp://" + host + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=0")
                                                : proto == "gb28181"
                                                      ? ("gb28181://" + gbId + "/" + gbId)
                                                      : proto == "v4l2"
                                                            ? host
                                                            : ("rtsp://" + host + ":" + std::to_string(rtspPort) + "/stream1");
                    if (!m_store.replaceDeviceChannels(devId, nlohmann::json::array({{
                        {"channelNo", 1},
                        {"externalId", proto == "gb28181" ? gbId : "1"},
                        {"name", doc.value("name", devId) + " Channel 1"},
                        {"status", "online"},
                        {"ptzSupported", proto == "hik_sadp" || proto == "onvif" || proto == "gb28181"},
                        {"profiles", nlohmann::json::array({{
                            {"profile", "main"}, {"token", "main"}, {"codec", "h264"},
                            {"width", 1920}, {"height", 1080}, {"fps", 25}, {"uri", uri},
                        }})},
                    }}))) {
                        spdlog::warn("Persistence operation failed: {}", "replaceDeviceChannels");
                    }
                }

                if (createMainStream) {
                    auto chs = m_store.listDeviceChannels(devId);
                    if (!chs.empty()) {
                        const auto& ch = chs[0];
                        if (ch["streams"].empty() && !ch["profiles"].empty()) {
                            const auto& prof = ch["profiles"][0];
                            const std::string sid = "str_" + framedag_auth::randomHex(5);
                            const std::string proto = item.value("protocol", "rtsp");
                            const std::string sProto = (proto == "v4l2") ? "v4l2"
                                                       : (proto == "gb28181") ? "gb28181"
                                                                              : "rtsp";
                            if (!m_store.insertStream({
                                {"id", sid},
                                {"name", ch.value("name", sid) + " (Main Stream)"},
                                {"protocol", sProto},
                                {"uri", prof.value("uri", "")},
                                {"ingestMode", sProto == "gb28181" ? "push" : "pull"},
                                {"lifecycleMode", "on_demand"},
                                {"workerId", workerId},
                                {"deviceId", devId},
                                {"channelId", ch.value("id", "")},
                                {"streamProfile", "main"},
                                {"inheritDeviceAuth", true},
                            })) {
                                spdlog::warn("Persistence operation failed: {}", "insertStream");
                            }
                        }
                    }
                }
                if (auto d = m_store.findDevice(devId, false)) adopted.push_back(*d);
            }
        }
        rc.send(makeJsonResp(http::status::ok, {{"adopted", adopted}, {"count", adopted.size()}}, rc.cors));
        return true;
    }

    {
        static const std::regex scanGetRe("^/v1/devices/scan/([^/]+)$");
        static const std::regex devItemRe("^/v1/devices/([^/]+)$");
        static const std::regex devSyncChRe("^/v1/devices/([^/]+)/sync-channels$");
        static const std::regex devSyncStRe("^/v1/devices/([^/]+)/sync-streams$");
        static const std::regex devChCreateRe("^/v1/devices/([^/]+)/channels/([^/]+)/create-stream$");
        static const std::regex devPtzRe("^/v1/devices/([^/]+)/ptz$");
        static const std::regex devMaintRe("^/v1/devices/([^/]+)/maintenance$");
        std::smatch m;

        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, scanGetRe)) {
            if (!rc.requireScope("devices:read")) return true;
            std::optional<nlohmann::json> session;
            {
                std::lock_guard<std::mutex> lock(m_scanMutex);
                auto it = m_scanSessions.find(m[1].str());
                if (it != m_scanSessions.end()) session = it->second;
            }
            if (!session) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "scan_not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *session, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, devItemRe)) {
            if (!rc.requireScope("devices:read")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, false);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            (*dev)["channels"] = m_store.listDeviceChannels(devId);
            (*dev)["streams"] = m_store.listStreamsByDevice(devId, false);
            rc.send(makeJsonResp(http::status::ok, *dev, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::put && std::regex_match(rc.path, m, devItemRe)) {
            if (!rc.requireScope("devices:write")) return true;
            const std::string devId = m[1].str();
            auto existing = m_store.findDevice(devId, false);
            if (!existing) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string oldHost = existing->value("host", "");
            if (!m_store.updateDevice(devId, body)) {
                spdlog::warn("Persistence operation failed: {}", "updateDevice");
            }
            const std::string newHost = body.value("host", oldHost);
            int syncedStreams = 0;
            if (!oldHost.empty() && !newHost.empty() && oldHost != newHost) {
                syncedStreams = m_store.syncDeviceHostToStreams(devId, oldHost, newHost);
            }
            auto updated = *m_store.findDevice(devId, false);
            updated["syncedStreams"] = syncedStreams;
            rc.send(makeJsonResp(http::status::ok, updated, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, devItemRe)) {
            if (!rc.requireScope("devices:write")) return true;
            const std::string devId = m[1].str();
            const bool cascade = rc.query.count("cascadeStreams") && rc.query["cascadeStreams"] == "true";
            auto devStreams = m_store.listStreamsByDevice(devId, false);
            auto deps = m_store.listDeployments();
            for (const auto& s : devStreams) {
                for (const auto& d : deps) {
                    if (d.value("status", "") != "running") continue;
                    bool bound = false;
                    for (const auto& [_, depSid] : extractDeploymentInputs(d)) {
                        if (depSid == s.value("id", "")) {
                            bound = true;
                            break;
                        }
                    }
                    if (bound) {
                        rc.send(makeJsonResp(http::status::conflict,
                                          {{"error", "device_has_running_deployment"},
                                           {"deploymentId", d.value("id", "")}},
                                          rc.cors));
                        return true;
                    }
                }
            }
            if (!m_store.deleteDevice(devId, cascade)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "device.delete", devId, "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, {{"deleted", true}, {"cascadeStreams", cascade}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devSyncChRe)) {
            if (!rc.requireScope("devices:write")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, true);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            const std::string proto = dev->value("protocol", "onvif");
            if (proto == "gb28181") {
                if (!m_gbServer) {
                    rc.send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "gb28181_disabled"}}, rc.cors));
                    return true;
                }
                std::string err;
                const bool ok = m_gbServer->queryCatalog(dev->value("gbDeviceId", ""), err);
                rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                                  {{"ok", ok}, {"error", err}, {"channels", m_store.listDeviceChannels(devId)}},
                                  rc.cors));
                return true;
            }
            const std::string waddr = resolveWorkerAddress(dev->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(8));
            framedag::worker::ProbeDeviceRequest preq;
            preq.set_protocol(proto);
            preq.set_host(dev->value("host", ""));
            preq.set_port(dev->value("port", 80));
            preq.set_rtsp_port(dev->value("rtspPort", 554));
            preq.set_xaddr(dev->value("xaddr", ""));
            preq.set_auth_json(dev->value("auth", nlohmann::json::object()).dump());
            preq.set_timeout_ms(5000);
            framedag::worker::ProbeDeviceReply prep;
            auto st = stub->ProbeDevice(&ctx, preq, &prep);
            if (!st.ok() || !prep.ok()) {
                rc.send(makeJsonResp(http::status::bad_gateway,
                                  {{"ok", false},
                                   {"error", st.ok() ? prep.error() : st.error_message()}},
                                  rc.cors));
                return true;
            }
            nlohmann::json chArr = nlohmann::json::array();
            for (const auto& c : prep.channels()) {
                chArr.push_back({
                    {"channelNo", c.channel_no()},
                    {"externalId", c.external_id()},
                    {"name", c.name()},
                    {"status", c.status()},
                    {"ptzSupported", c.ptz_supported()},
                    {"profiles", parseJsonSafe(c.profiles_json(), nlohmann::json::array())},
                    {"extra", parseJsonSafe(c.extra_json(), nlohmann::json::object())},
                });
            }
            if (!m_store.replaceDeviceChannels(devId, chArr)) {
                spdlog::warn("Persistence operation failed: {}", "replaceDeviceChannels");
            }
            if (!m_store.updateDevice(devId, {
                {"vendor", prep.vendor().empty() ? dev->value("vendor", "") : prep.vendor()},
                {"model", prep.model().empty() ? dev->value("model", "") : prep.model()},
                {"serialNumber", prep.serial_number().empty() ? dev->value("serialNumber", "") : prep.serial_number()},
                {"macAddress", prep.mac_address().empty() ? dev->value("macAddress", "") : prep.mac_address()},
                {"firmwareVersion", prep.firmware_version().empty() ? dev->value("firmwareVersion", "") : prep.firmware_version()},
                {"capabilities", parseJsonSafe(prep.capabilities_json(), dev->value("capabilities", nlohmann::json::object()))},
                {"status", "online"},
                {"lastError", ""},
            })) {
                spdlog::warn("Persistence operation failed: {}", "updateDevice");
            }
            rc.send(makeJsonResp(http::status::ok,
                              {{"ok", true}, {"channels", m_store.listDeviceChannels(devId)}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devChCreateRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string devId = m[1].str();
            const std::string chId = m[2].str();
            auto dev = m_store.findDevice(devId, false);
            auto ch = m_store.findDeviceChannel(devId, chId);
            if (!dev || !ch) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "device_or_channel_not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string wantProfile = body.value("profile", "main");
            std::string uri;
            for (const auto& p : ch->value("profiles", nlohmann::json::array())) {
                if (p.value("profile", "") == wantProfile) {
                    uri = p.value("uri", "");
                    break;
                }
            }
            if (uri.empty() && !ch->value("profiles", nlohmann::json::array()).empty()) {
                uri = (*ch)["profiles"][0].value("uri", "");
            }
            const std::string devProto = dev->value("protocol", "rtsp");
            const std::string sProto = (devProto == "gb28181") ? "gb28181"
                                       : (devProto == "v4l2") ? "v4l2"
                                                              : "rtsp";
            const std::string sid = body.value("id", "str_" + framedag_auth::randomHex(5));
            const std::string sName = body.value(
                "name", ch->value("name", sid) + (wantProfile == "sub" ? " (Sub Stream)" : " (Main Stream)"));
            if (!m_store.insertStream({
                {"id", sid},
                {"name", sName},
                {"protocol", sProto},
                {"uri", uri},
                {"ingestMode", sProto == "gb28181" ? "push" : "pull"},
                {"lifecycleMode", body.value("lifecycleMode", "on_demand")},
                {"preRollSec", body.value("preRollSec", 2)},
                {"workerId", dev->value("workerId", "")},
                {"deviceId", devId},
                {"channelId", ch->value("id", "")},
                {"streamProfile", wantProfile},
                {"inheritDeviceAuth", true},
            })) {
                spdlog::warn("Persistence operation failed: {}", "insertStream");
            }
            rc.send(makeJsonResp(http::status::created, *m_store.findStream(sid, false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devPtzRe)) {
            if (!rc.requireScope("devices:control")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, true);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string action = body.value("action", "stop");
            const double speed = body.value("speed", 0.5);
            const int presetId = body.value("presetId", 1);
            const std::string proto = dev->value("protocol", "onvif");
            if (proto == "gb28181") {
                if (!m_gbServer) {
                    rc.send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "gb28181_disabled"}}, rc.cors));
                    return true;
                }
                std::string err;
                const bool ok = m_gbServer->sendPtzControl(
                    dev->value("gbDeviceId", ""), body.value("channelExternalId", ""),
                    action, speed, presetId, err);
                rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                                  {{"ok", ok}, {"message", ok ? "sent" : err}}, rc.cors));
                return true;
            }
            const std::string waddr = resolveWorkerAddress(dev->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(4));
            framedag::worker::PtzControlRequest preq;
            preq.set_protocol(proto);
            preq.set_host(dev->value("host", ""));
            preq.set_port(dev->value("port", 80));
            preq.set_xaddr(dev->value("capabilities", nlohmann::json::object()).value("ptzXAddr", dev->value("xaddr", "")));
            preq.set_channel_external_id(body.value("channelExternalId", "Profile_1"));
            preq.set_channel_no(body.value("channelNo", 1));
            preq.set_auth_json(dev->value("auth", nlohmann::json::object()).dump());
            preq.set_action(action);
            preq.set_speed(speed);
            preq.set_preset_id(presetId);
            framedag::common::StatusReply rep;
            auto st = stub->ControlDevicePtz(&ctx, preq, &rep);
            const bool ok = st.ok() && rep.ok();
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                              {{"ok", ok}, {"message", st.ok() ? rep.message() : st.error_message()}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devMaintRe)) {
            if (!rc.requireScope("devices:control")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, true);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string action = body.value("action", "test_connection");
            const std::string waddr = resolveWorkerAddress(dev->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
            framedag::worker::DeviceMaintenanceRequest mreq;
            mreq.set_protocol(dev->value("protocol", "onvif"));
            mreq.set_host(dev->value("host", ""));
            mreq.set_port(dev->value("port", 80));
            mreq.set_xaddr(dev->value("xaddr", ""));
            mreq.set_auth_json(dev->value("auth", nlohmann::json::object()).dump());
            mreq.set_action(action);
            framedag::common::StatusReply rep;
            auto st = stub->DeviceMaintenance(&ctx, mreq, &rep);
            const bool ok = st.ok() && rep.ok();
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "device." + action, devId, ok ? "ok" : "error")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                              {{"ok", ok}, {"message", st.ok() ? rep.message() : st.error_message()}},
                              rc.cors));
            return true;
        }
    }
    return false;
}


} // namespace framedag_cp
