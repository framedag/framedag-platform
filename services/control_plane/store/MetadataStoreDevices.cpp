// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <utility>

namespace framedag_cp {

using namespace store_detail;

void MetadataStore::seedDemoDevicesIfEmpty() {
    auto cnt = prepareSql("SELECT COUNT(*) FROM devices;");
    if (!cnt) return;
    const int rc = cnt.step();
    if (rc != SQLITE_ROW) {
        if (rc != SQLITE_DONE) logStepError(cnt, rc, "seedDemoDevices.count", "read step");
        return;
    }
    if (sqlite3_column_int(cnt, 0) > 0) return;

    const int64_t ts = nowMs();
    auto insDev = [&](const std::string& id, const std::string& name, const std::string& proto,
                      const std::string& vendor, const std::string& model, const std::string& sn,
                      const std::string& mac, const std::string& host, int port, int rtspPort,
                      const std::string& fw, const nlohmann::json& caps) {
        auto s = prepareSql(
            "INSERT INTO devices (id, name, protocol, vendor, model, serial_number, mac_address, "
            "gb_device_id, host, port, rtsp_port, xaddr, endpoint_uuid, firmware_version, "
            "auth_cipher, worker_id, status, activated, capabilities_json, last_error, "
            "last_seen_ms, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, '', ?, ?, ?, ?, '', ?, '', '', 'online', 1, ?, '', ?, ?, ?);");
        const std::string xaddr =
            proto == "onvif"
                ? ("http://" + host + ":" + std::to_string(port) + "/onvif/device_service")
                : std::string();
        if (!s || !bindParams(s, "seed.devices", id, name, proto, vendor, model, sn, mac, host,
                              port, rtspPort, xaddr, fw, caps.dump(), ts, ts, ts) ||
            !stepDone(s, "seed.devices")) {
            return;
        }
    };

    insDev("dev-hik-conveyor-01", "Line 1 Hikvision Bullet Camera (Demo)", "hik_sadp", "Hikvision",
           "DS-2CD3T47G2-LS", "DS-2CD3T47G220260101AAWR123456", "C4:2F:90:11:22:01",
           "192.168.1.101", 80, 554, "V5.7.15",
           {{"isapi", true}, {"ptz", false}, {"rtsp", true}});
    insDev("dev-onvif-entrance-01", "Campus Gate ONVIF PTZ Camera (Demo)", "onvif", "ONVIF-Demo",
           "IPC-PTZ-4K", "ONV-PTZ-2026-0002", "00:1A:79:AA:BB:02",
           "192.168.1.102", 80, 554, "V3.2.0",
           {{"onvif", true}, {"ptz", true}, {"rtsp", true}});

    auto insCh = [&](const std::string& id, const std::string& devId, int chNo,
                     const std::string& extId, const std::string& name, bool ptz,
                     const nlohmann::json& profiles) {
        auto s = prepareSql(
            "INSERT INTO device_channels (id, device_id, channel_no, external_id, name, "
            "status, ptz_supported, profiles_json, extra_json) "
            "VALUES (?, ?, ?, ?, ?, 'online', ?, ?, '{}');");
        if (!s || !bindParams(s, "seed.device_channels", id, devId, chNo, extId, name,
                              ptz ? 1 : 0, profiles.dump()) ||
            !stepDone(s, "seed.device_channels")) {
            return;
        }
    };

    insCh("ch-conveyor-1", "dev-hik-conveyor-01", 1, "1", "Line 1 Conveyor Main View", false,
          nlohmann::json::array({
              {{"profile", "main"}, {"token", "101"}, {"codec", "h264"}, {"width", 1920}, {"height", 1080}, {"fps", 25},
               {"uri", "rtsp://192.168.1.101:554/Streaming/Channels/101"}},
              {{"profile", "sub"}, {"token", "102"}, {"codec", "h264"}, {"width", 640}, {"height", 360}, {"fps", 15},
               {"uri", "rtsp://192.168.1.101:554/Streaming/Channels/102"}},
          }));
    insCh("ch-entrance-1", "dev-onvif-entrance-01", 1, "Profile_1", "Gate Entrance PTZ", true,
          nlohmann::json::array({
              {{"profile", "main"}, {"token", "Profile_1"}, {"codec", "h264"}, {"width", 1920}, {"height", 1080}, {"fps", 25},
               {"uri", "rtsp://192.168.1.102:554/onvif/live/main"}},
              {{"profile", "sub"}, {"token", "Profile_2"}, {"codec", "h264"}, {"width", 640}, {"height", 360}, {"fps", 15},
               {"uri", "rtsp://192.168.1.102:554/onvif/live/sub"}},
          }));

    // Link existing seeded demo streams to demo devices
    const char* links[] = {
        "UPDATE streams SET device_id='dev-hik-conveyor-01', channel_id='ch-conveyor-1', stream_profile='main' WHERE id='stream-conveyor-demo' AND device_id='';",
        "UPDATE streams SET device_id='dev-onvif-entrance-01', channel_id='ch-entrance-1', stream_profile='main' WHERE id='stream-entrance-demo' AND device_id='';",
    };
    for (const char* sql : links) {
        std::string err;
        execSql(sql, err);
    }
}

bool MetadataStore::insertDevice(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto authCipher = encryptJsonAuth(d.value("auth", nlohmann::json::object()));
    if (!authCipher) return false;
    const int64_t ts = nowMs();
    auto stmt = prepareSql(
        "INSERT INTO devices (id, name, protocol, vendor, model, serial_number, mac_address, "
        "gb_device_id, host, port, rtsp_port, xaddr, endpoint_uuid, firmware_version, "
        "auth_cipher, worker_id, status, activated, capabilities_json, last_error, "
        "last_seen_ms, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    const std::string status =
        d.value("status", d.value("activated", true) ? "online" : "unactivated");
    if (!bindParams(stmt, "insertDevice", d.value("id", ""),
                    d.value("name", d.value("host", d.value("id", ""))),
                    d.value("protocol", "onvif"), d.value("vendor", ""), d.value("model", ""),
                    d.value("serialNumber", ""), d.value("macAddress", ""),
                    d.value("gbDeviceId", ""), d.value("host", ""), d.value("port", 80),
                    d.value("rtspPort", 554), d.value("xaddr", ""), d.value("endpointUuid", ""),
                    d.value("firmwareVersion", ""), *authCipher, d.value("workerId", ""), status,
                    d.value("activated", true) ? 1 : 0,
                    d.value("capabilities", nlohmann::json::object()).dump(),
                    d.value("lastError", ""), d.value<int64_t>("lastSeenMs", ts), ts, ts)) {
        return false;
    }
    return stepDone(stmt, "insertDevice");
}

bool MetadataStore::updateDevice(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    auto sel = prepareSql(
        "SELECT name, protocol, vendor, model, serial_number, mac_address, "
        "gb_device_id, host, port, rtsp_port, xaddr, endpoint_uuid, firmware_version, "
        "auth_cipher, worker_id, status, activated, capabilities_json, last_error "
        "FROM devices WHERE id=?;");
    if (!sel || !bindParams(sel, "updateDevice.select", id) || !stepRow(sel, "updateDevice.select")) {
        return false;
    }

    nlohmann::json existing = {
        {"name", colText(sel, 0)},
        {"protocol", colText(sel, 1)},
        {"vendor", colText(sel, 2)},
        {"model", colText(sel, 3)},
        {"serialNumber", colText(sel, 4)},
        {"macAddress", colText(sel, 5)},
        {"gbDeviceId", colText(sel, 6)},
        {"host", colText(sel, 7)},
        {"port", sqlite3_column_int(sel, 8)},
        {"rtspPort", sqlite3_column_int(sel, 9)},
        {"xaddr", colText(sel, 10)},
        {"endpointUuid", colText(sel, 11)},
        {"firmwareVersion", colText(sel, 12)},
        {"workerId", colText(sel, 14)},
        {"status", colText(sel, 15)},
        {"activated", sqlite3_column_int(sel, 16) != 0},
        {"capabilities", parseJsonOr(colText(sel, 17), nlohmann::json::object())},
        {"lastError", colText(sel, 18)},
    };
    auto authObj = decryptJsonAuth(colText(sel, 13), "device " + id);
    if (!authObj.is_object()) authObj = nlohmann::json::object();
    if (patch.is_object() && patch.contains("auth") && patch["auth"].is_object()) {
        for (const auto& [k, v] : patch["auth"].items()) {
            if (!v.is_null() && !(v.is_string() && v.get<std::string>().empty())) {
                authObj[k] = v;
            }
        }
    }
    const auto authCipher = encryptJsonAuth(authObj);
    if (!authCipher) return false;

    auto upd = prepareSql(
        "UPDATE devices SET name=?, protocol=?, vendor=?, model=?, serial_number=?, "
        "mac_address=?, gb_device_id=?, host=?, port=?, rtsp_port=?, xaddr=?, "
        "endpoint_uuid=?, firmware_version=?, auth_cipher=?, worker_id=?, status=?, "
        "activated=?, capabilities_json=?, last_error=?, updated_at=? WHERE id=?;");
    if (!upd) return false;
    if (!bindParams(
            upd, "updateDevice",
            jsonStr(patch, "name", jsonStr(existing, "name")),
            jsonStr(patch, "protocol", jsonStr(existing, "protocol", "onvif")),
            jsonStr(patch, "vendor", jsonStr(existing, "vendor")),
            jsonStr(patch, "model", jsonStr(existing, "model")),
            jsonStr(patch, "serialNumber", jsonStr(existing, "serialNumber")),
            jsonStr(patch, "macAddress", jsonStr(existing, "macAddress")),
            jsonStr(patch, "gbDeviceId", jsonStr(existing, "gbDeviceId")),
            jsonStr(patch, "host", jsonStr(existing, "host")),
            jsonInt(patch, "port", jsonInt(existing, "port", 80)),
            jsonInt(patch, "rtspPort", jsonInt(existing, "rtspPort", 554)),
            jsonStr(patch, "xaddr", jsonStr(existing, "xaddr")),
            jsonStr(patch, "endpointUuid", jsonStr(existing, "endpointUuid")),
            jsonStr(patch, "firmwareVersion", jsonStr(existing, "firmwareVersion")), *authCipher,
            jsonStr(patch, "workerId", jsonStr(existing, "workerId")),
            jsonStr(patch, "status", jsonStr(existing, "status", "online")),
            jsonBool(patch, "activated", jsonBool(existing, "activated", true)) ? 1 : 0,
            jsonValueOr(patch, "capabilities",
                        jsonValueOr(existing, "capabilities", nlohmann::json::object()))
                .dump(),
            jsonStr(patch, "lastError", jsonStr(existing, "lastError")), nowMs(), id)) {
        return false;
    }
    if (!stepDone(upd, "updateDevice")) return false;
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::updateDeviceStatus(const std::string& id,
                                       const std::string& status,
                                       int64_t lastSeenMs,
                                       const std::string& lastError) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "UPDATE devices SET status=?, last_seen_ms=CASE WHEN ?>0 THEN ? ELSE last_seen_ms END, "
        "last_error=?, updated_at=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateDeviceStatus", status, lastSeenMs, lastSeenMs, lastError, nowMs(),
                    id)) {
        return false;
    }
    if (!stepDone(stmt, "updateDeviceStatus")) return false;
    return sqlite3_changes(m_db) > 0;
}

std::optional<nlohmann::json> MetadataStore::findDeviceLocked(const std::string& id,
                                                              bool includeSecrets) {
    auto stmt = prepareSql(
        "SELECT d.id, d.name, d.protocol, d.vendor, d.model, d.serial_number, "
        "d.mac_address, d.gb_device_id, d.host, d.port, d.rtsp_port, d.xaddr, "
        "d.endpoint_uuid, d.firmware_version, d.auth_cipher, d.worker_id, d.status, "
        "d.activated, d.capabilities_json, d.last_error, d.last_seen_ms, d.created_at, "
        "d.updated_at, "
        "(SELECT COUNT(*) FROM device_channels c WHERE c.device_id=d.id), "
        "(SELECT COUNT(*) FROM streams s WHERE s.device_id=d.id) "
        "FROM devices d WHERE d.id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findDevice", id)) return std::nullopt;
    if (!stepRow(stmt, "findDevice")) return std::nullopt;
    const auto authObj = decryptJsonAuth(colText(stmt, 14), "device " + id);
    nlohmann::json doc = {
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"protocol", colText(stmt, 2)},
        {"vendor", colText(stmt, 3)},
        {"model", colText(stmt, 4)},
        {"serialNumber", colText(stmt, 5)},
        {"macAddress", colText(stmt, 6)},
        {"gbDeviceId", colText(stmt, 7)},
        {"host", colText(stmt, 8)},
        {"port", sqlite3_column_int(stmt, 9)},
        {"rtspPort", sqlite3_column_int(stmt, 10)},
        {"xaddr", colText(stmt, 11)},
        {"endpointUuid", colText(stmt, 12)},
        {"firmwareVersion", colText(stmt, 13)},
        {"hasAuth", authObj.is_object() && !authObj.empty()},
        {"workerId", colText(stmt, 15)},
        {"status", colText(stmt, 16)},
        {"activated", sqlite3_column_int(stmt, 17) != 0},
        {"capabilities", parseJsonOr(colText(stmt, 18), nlohmann::json::object())},
        {"lastError", colText(stmt, 19)},
        {"lastSeenMs", sqlite3_column_int64(stmt, 20)},
        {"channelCount", sqlite3_column_int(stmt, 23)},
        {"streamCount", sqlite3_column_int(stmt, 24)},
        {"createdAt", sqlite3_column_int64(stmt, 21)},
        {"updatedAt", sqlite3_column_int64(stmt, 22)},
    };
    if (includeSecrets) doc["auth"] = authObj;
    return doc;
}

std::optional<nlohmann::json> MetadataStore::findDevice(const std::string& id, bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return findDeviceLocked(id, includeSecrets);
}

std::optional<nlohmann::json> MetadataStore::findDeviceByFingerprint(const std::string& mac,
                                                                     const std::string& sn,
                                                                     const std::string& gbDeviceId,
                                                                     bool includeSecrets) {
    auto norm = [](std::string_view s) {
        std::string o;
        o.reserve(s.size());
        for (unsigned char c : s) {
            if (std::isalnum(c)) o.push_back(static_cast<char>(std::tolower(c)));
        }
        return o;
    };
    const std::string nMac = norm(mac);
    const std::string nSn = norm(sn);
    const std::string nGb = norm(gbDeviceId);
    if (nMac.empty() && nSn.empty() && nGb.empty()) return std::nullopt;

    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, gb_device_id, mac_address, serial_number FROM devices;");
    if (!stmt) return std::nullopt;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        const std::string id = colText(stmt, 0);
        if (!nGb.empty() && norm(colText(stmt, 1)) == nGb) return findDeviceLocked(id, includeSecrets);
        if (!nMac.empty() && norm(colText(stmt, 2)) == nMac) return findDeviceLocked(id, includeSecrets);
        if (!nSn.empty() && norm(colText(stmt, 3)) == nSn) return findDeviceLocked(id, includeSecrets);
    }
    rowsFinished(rc, stmt, "findDeviceByFingerprint");
    return std::nullopt;
}

nlohmann::json MetadataStore::listDevices(bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT d.id, d.name, d.protocol, d.vendor, d.model, d.serial_number, "
        "d.mac_address, d.gb_device_id, d.host, d.port, d.rtsp_port, d.xaddr, "
        "d.endpoint_uuid, d.firmware_version, d.auth_cipher, d.worker_id, d.status, "
        "d.activated, d.capabilities_json, d.last_error, d.last_seen_ms, d.created_at, "
        "d.updated_at, "
        "(SELECT COUNT(*) FROM device_channels c WHERE c.device_id=d.id), "
        "(SELECT COUNT(*) FROM streams s WHERE s.device_id=d.id) "
        "FROM devices d ORDER BY d.updated_at DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        const std::string id = colText(stmt, 0);
        const auto authObj = decryptJsonAuth(colText(stmt, 14), "device " + id);
        nlohmann::json doc = {
            {"id", id},
            {"name", colText(stmt, 1)},
            {"protocol", colText(stmt, 2)},
            {"vendor", colText(stmt, 3)},
            {"model", colText(stmt, 4)},
            {"serialNumber", colText(stmt, 5)},
            {"macAddress", colText(stmt, 6)},
            {"gbDeviceId", colText(stmt, 7)},
            {"host", colText(stmt, 8)},
            {"port", sqlite3_column_int(stmt, 9)},
            {"rtspPort", sqlite3_column_int(stmt, 10)},
            {"xaddr", colText(stmt, 11)},
            {"endpointUuid", colText(stmt, 12)},
            {"firmwareVersion", colText(stmt, 13)},
            {"hasAuth", authObj.is_object() && !authObj.empty()},
            {"workerId", colText(stmt, 15)},
            {"status", colText(stmt, 16)},
            {"activated", sqlite3_column_int(stmt, 17) != 0},
            {"capabilities", parseJsonOr(colText(stmt, 18), nlohmann::json::object())},
            {"lastError", colText(stmt, 19)},
            {"lastSeenMs", sqlite3_column_int64(stmt, 20)},
            {"channelCount", sqlite3_column_int(stmt, 23)},
            {"streamCount", sqlite3_column_int(stmt, 24)},
            {"createdAt", sqlite3_column_int64(stmt, 21)},
            {"updatedAt", sqlite3_column_int64(stmt, 22)},
        };
        if (includeSecrets) doc["auth"] = authObj;
        arr.push_back(std::move(doc));
    }
    rowsFinished(rc, stmt, "listDevices");
    return arr;
}

bool MetadataStore::deleteDevice(const std::string& id, bool cascadeStreams) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    {
        auto ss = prepareSql(cascadeStreams
                                 ? "DELETE FROM streams WHERE device_id=?;"
                                 : "UPDATE streams SET device_id='', channel_id='', "
                                   "inherit_device_auth=0 WHERE device_id=?;");
        if (!ss || !bindParams(ss, "deleteDevice.streams", id) ||
            !stepDone(ss, "deleteDevice.streams")) {
            return false;
        }
    }
    {
        auto dc = prepareSql("DELETE FROM device_channels WHERE device_id=?;");
        if (!dc || !bindParams(dc, "deleteDevice.channels", id) ||
            !stepDone(dc, "deleteDevice.channels")) {
            return false;
        }
    }
    auto del = prepareSql("DELETE FROM devices WHERE id=?;");
    if (!del || !bindParams(del, "deleteDevice", id) || !stepDone(del, "deleteDevice")) {
        return false;
    }
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::replaceDeviceChannels(const std::string& deviceId, const nlohmann::json& channels) {
    if (!channels.is_array()) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    // Keep existing channel IDs by externalId or channelNo so streams FK remains intact
    std::map<std::string, std::string> existingByExt;
    {
        auto sel = prepareSql(
            "SELECT id, external_id, channel_no FROM device_channels WHERE device_id=?;");
        if (!sel || !bindParams(sel, "replaceDeviceChannels.select", deviceId)) return false;
        int rc = SQLITE_OK;
        while ((rc = sel.step()) == SQLITE_ROW) {
            const std::string cid = colText(sel, 0);
            const std::string ext = colText(sel, 1);
            if (!ext.empty()) existingByExt[ext] = cid;
            existingByExt["no:" + std::to_string(sqlite3_column_int(sel, 2))] = cid;
        }
        if (!rowsFinished(rc, sel, "replaceDeviceChannels.select")) return false;
    }
    {
        auto del = prepareSql("DELETE FROM device_channels WHERE device_id=?;");
        if (!del || !bindParams(del, "replaceDeviceChannels.delete", deviceId) ||
            !stepDone(del, "replaceDeviceChannels.delete")) {
            return false;
        }
    }
    auto ins = prepareSql(
        "INSERT INTO device_channels (id, device_id, channel_no, external_id, name, "
        "status, ptz_supported, profiles_json, extra_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!ins) return false;
    for (const auto& ch : channels) {
        const int chNo = ch.value("channelNo", 1);
        const std::string ext = ch.value("externalId", std::to_string(chNo));
        std::string cid = ch.value("id", "");
        if (cid.empty()) {
            if (existingByExt.count(ext)) cid = existingByExt[ext];
            else if (existingByExt.count("no:" + std::to_string(chNo))) {
                cid = existingByExt["no:" + std::to_string(chNo)];
            } else {
                cid = "ch_" + framedag_auth::randomHex(6);
            }
        }
        if (!ins.resetForReuse()) {
            spdlog::error("MetadataStore[replaceDeviceChannels]: failed to reset insert statement");
            return false;
        }
        if (!ins.clearBindings()) {
            spdlog::error("MetadataStore[replaceDeviceChannels]: failed to clear bindings");
            return false;
        }
        if (!bindParams(ins, "replaceDeviceChannels.insert", cid, deviceId, chNo, ext,
                        ch.value("name", "Channel " + std::to_string(chNo)),
                        ch.value("status", "online"),
                        ch.value("ptzSupported", false) ? 1 : 0,
                        ch.value("profiles", nlohmann::json::array()).dump(),
                        ch.value("extra", nlohmann::json::object()).dump()) ||
            !stepDone(ins, "replaceDeviceChannels.insert")) {
            return false;
        }
    }
    return tx.commit();
}

nlohmann::json MetadataStore::listDeviceChannels(const std::string& deviceId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();

    std::unordered_map<std::string, nlohmann::json> linkedByChannel;
    {
        auto ss = prepareSql(
            "SELECT channel_id, id, name, stream_profile, status FROM streams "
            "WHERE channel_id IN (SELECT id FROM device_channels WHERE device_id=?);");
        if (ss && bindParams(ss, "listDeviceChannels.streams", deviceId)) {
            int rc = SQLITE_OK;
            while ((rc = ss.step()) == SQLITE_ROW) {
                linkedByChannel[colText(ss, 0)].push_back({
                    {"id", colText(ss, 1)},
                    {"name", colText(ss, 2)},
                    {"streamProfile", colText(ss, 3)},
                    {"status", colText(ss, 4)},
                });
            }
            rowsFinished(rc, ss, "listDeviceChannels.streams");
        }
    }

    auto stmt = prepareSql(
        "SELECT id, device_id, channel_no, external_id, name, status, ptz_supported, "
        "profiles_json, extra_json FROM device_channels WHERE device_id=? "
        "ORDER BY channel_no ASC;");
    if (!stmt || !bindParams(stmt, "listDeviceChannels", deviceId)) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        const std::string cid = colText(stmt, 0);
        auto linkedIt = linkedByChannel.find(cid);
        nlohmann::json linkedStreams = linkedIt == linkedByChannel.end()
                                           ? nlohmann::json::array()
                                           : linkedIt->second;
        arr.push_back({
            {"id", cid},
            {"deviceId", colText(stmt, 1)},
            {"channelNo", sqlite3_column_int(stmt, 2)},
            {"externalId", colText(stmt, 3)},
            {"name", colText(stmt, 4)},
            {"status", colText(stmt, 5)},
            {"ptzSupported", sqlite3_column_int(stmt, 6) != 0},
            {"profiles", parseJsonOr(colText(stmt, 7), nlohmann::json::array())},
            {"extra", parseJsonOr(colText(stmt, 8), nlohmann::json::object())},
            {"streams", std::move(linkedStreams)},
        });
    }
    rowsFinished(rc, stmt, "listDeviceChannels");
    return arr;
}

std::optional<nlohmann::json> MetadataStore::findDeviceChannel(const std::string& deviceId,
                                                               const std::string& channelId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, device_id, channel_no, external_id, name, status, ptz_supported, "
        "profiles_json, extra_json FROM device_channels WHERE device_id=? AND "
        "(id=? OR external_id=?) ORDER BY channel_no ASC LIMIT 1;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findDeviceChannel", deviceId, channelId, channelId)) {
        return std::nullopt;
    }
    if (!stepRow(stmt, "findDeviceChannel")) return std::nullopt;
    const std::string cid = colText(stmt, 0);
    nlohmann::json linkedStreams = nlohmann::json::array();
    auto ss = prepareSql(
        "SELECT id, name, stream_profile, status FROM streams WHERE channel_id=?;");
    if (ss && bindParams(ss, "findDeviceChannel.streams", cid)) {
        int rc = SQLITE_OK;
        while ((rc = ss.step()) == SQLITE_ROW) {
            linkedStreams.push_back({
                {"id", colText(ss, 0)},
                {"name", colText(ss, 1)},
                {"streamProfile", colText(ss, 2)},
                {"status", colText(ss, 3)},
            });
        }
        rowsFinished(rc, ss, "findDeviceChannel.streams");
    }
    return nlohmann::json{
        {"id", cid},
        {"deviceId", colText(stmt, 1)},
        {"channelNo", sqlite3_column_int(stmt, 2)},
        {"externalId", colText(stmt, 3)},
        {"name", colText(stmt, 4)},
        {"status", colText(stmt, 5)},
        {"ptzSupported", sqlite3_column_int(stmt, 6) != 0},
        {"profiles", parseJsonOr(colText(stmt, 7), nlohmann::json::array())},
        {"extra", parseJsonOr(colText(stmt, 8), nlohmann::json::object())},
        {"streams", std::move(linkedStreams)},
    };
}

nlohmann::json MetadataStore::listStreamsByDevice(const std::string& deviceId, bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return listStreamsFiltered(&deviceId, includeSecrets);
}

int MetadataStore::syncDeviceHostToStreams(const std::string& deviceId,
                                           const std::string& oldHost,
                                           const std::string& newHost) {
    if (oldHost.empty() || newHost.empty() || oldHost == newHost) return 0;
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return 0;

    std::vector<std::pair<std::string, std::string>> updates;
    {
        auto sel = prepareSql("SELECT id, uri FROM streams WHERE device_id=?;");
        if (!sel || !bindParams(sel, "syncDeviceHostToStreams.select", deviceId)) return 0;
        int rc = SQLITE_OK;
        while ((rc = sel.step()) == SQLITE_ROW) {
            const std::string id = colText(sel, 0);
            std::string uri = colText(sel, 1);
            const auto pos = uri.find(oldHost);
            if (pos != std::string::npos) {
                uri.replace(pos, oldHost.size(), newHost);
                updates.emplace_back(id, std::move(uri));
            }
        }
        if (!rowsFinished(rc, sel, "syncDeviceHostToStreams.select")) return 0;
    }
    if (updates.empty()) {
        if (!tx.commit()) {
            spdlog::error("MetadataStore[syncDeviceHostToStreams]: failed to commit read transaction");
        }
        return 0;
    }
    auto upd = prepareSql("UPDATE streams SET uri=?, updated_at=? WHERE id=?;");
    if (!upd) return 0;
    const int64_t ts = nowMs();
    for (const auto& [id, uri] : updates) {
        if (!upd.resetForReuse()) {
            spdlog::error("MetadataStore[syncDeviceHostToStreams]: failed to reset update statement");
            return 0;
        }
        if (!upd.clearBindings()) {
            spdlog::error("MetadataStore[syncDeviceHostToStreams]: failed to clear bindings");
            return 0;
        }
        if (!bindParams(upd, "syncDeviceHostToStreams.update", uri, ts, id) ||
            !stepDone(upd, "syncDeviceHostToStreams.update")) {
            return 0;
        }
    }
    if (!tx.commit()) {
        spdlog::error("MetadataStore[syncDeviceHostToStreams]: failed to commit updates");
        return 0;
    }
    return static_cast<int>(updates.size());
}

nlohmann::json MetadataStore::getEffectiveStreamAuth(const nlohmann::json& streamDocWithSecrets) {
    auto auth = streamDocWithSecrets.value("auth", nlohmann::json::object());
    if (streamDocWithSecrets.value("inheritDeviceAuth", false)) {
        const std::string devId = streamDocWithSecrets.value("deviceId", "");
        if (!devId.empty()) {
            auto dev = findDevice(devId, true);
            if (dev) {
                auto devAuth = dev->value("auth", nlohmann::json::object());
                if (devAuth.is_object()) {
                    for (const auto& [k, v] : devAuth.items()) {
                        if (!auth.contains(k) || (auth[k].is_string() && auth[k].get<std::string>().empty())) {
                            auth[k] = v;
                        }
                    }
                }
            }
        }
    }
    return auth;
}


} // namespace framedag_cp
