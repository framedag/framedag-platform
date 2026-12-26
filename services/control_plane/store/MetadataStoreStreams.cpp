// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <unordered_map>
#include <utility>

#include "PolicyEngine.h"

namespace framedag_cp {

using namespace store_detail;

namespace store_detail {
std::unordered_map<std::string, int> computeStreamBoundCounts(sqlite3* db) {
    std::unordered_map<std::string, int> counts;
    SqliteStmt cs;
    if (!cs.prepare(db, "SELECT stream_id, inputs_json FROM deployments;")) {
        spdlog::error("MetadataStore[computeStreamBoundCounts]: prepare failed: {}",
                      db ? sqlite3_errmsg(db) : "database is not open");
        return counts;
    }
    int rc = SQLITE_OK;
    while ((rc = cs.step()) == SQLITE_ROW) {
        const std::string primary = colText(cs, 0);
        std::unordered_map<std::string, bool> seen;
        if (!primary.empty()) {
            ++counts[primary];
            seen[primary] = true;
        }
        auto inputs = parseJsonOr(colText(cs, 1), nlohmann::json::array());
        if (!inputs.is_array()) continue;
        for (const auto& inp : inputs) {
            if (!inp.is_object()) continue;
            const std::string sid = jsonStr(inp, "streamId",
                                            jsonStr(inp, "stream_id", jsonStr(inp, "stream")));
            if (sid.empty() || seen.count(sid)) continue;
            seen[sid] = true;
            ++counts[sid];
        }
    }
    rowsFinished(rc, cs, "computeStreamBoundCounts");
    return counts;
}
} // namespace store_detail

void MetadataStore::seedDemoStreamsAndPoliciesIfEmpty() {
    const int64_t ts = nowMs();
    {
        auto cnt = prepareSql("SELECT COUNT(*) FROM streams;");
        if (!cnt) return;
        const int rc = cnt.step();
        if (rc != SQLITE_ROW) {
            if (rc != SQLITE_DONE) logStepError(cnt, rc, "seedDemoStreams.count", "read step");
            return;
        }
        if (sqlite3_column_int(cnt, 0) == 0) {
            auto seedStream = [&](const std::string& id, const std::string& name,
                                  const std::string& desc, const std::string& lifecycle,
                                  int preRoll, const std::string& tagsJson) {
                auto s = prepareSql(
                    "INSERT INTO streams (id, name, description, protocol, uri, auth_json, "
                    "ingest_mode, lifecycle_mode, idle_timeout_sec, pre_roll_sec, "
                    "reconnect_json, extra_json, probe_info_json, tags_json, worker_id, "
                    "status, fps, width, height, codec, created_at, updated_at) "
                    "VALUES (?, ?, ?, 'test_pattern', 'synth://conveyor', '{}', 'pull', ?, "
                    "30, ?, '{\"initial_ms\":1000,\"max_ms\":30000,\"max_retries\":0}', "
                    "'{\"width\":640,\"height\":360,\"target_fps\":15}', '{}', ?, '', "
                    "'idle', 15, 640, 360, 'raw_synth', ?, ?);");
                if (!s || !bindParams(s, "seed.streams", id, name, desc, lifecycle, preRoll,
                                      tagsJson, ts, ts) ||
                    !stepDone(s, "seed.streams")) {
                    return;
                }
            };
            seedStream("stream-conveyor-demo", "Line 1 Conveyor (Synthetic Stream)",
                       "Built-in industrial conveyor test source with always-on pull and 3-second pre-roll buffer",
                       "always_on", 3, R"(["production","demo"])");
            seedStream("stream-entrance-demo", "Campus Gate Channel (On-Demand Stream)",
                       "On-demand demo source decoded only when a policy is active or during preview", "on_demand", 0,
                       R"(["security","demo"])");
        }
    }
    {
        auto cnt = prepareSql("SELECT COUNT(*) FROM activation_policies;");
        if (!cnt) return;
        const int rc = cnt.step();
        if (rc != SQLITE_ROW) {
            if (rc != SQLITE_DONE) logStepError(cnt, rc, "seedDemoPolicies.count", "read step");
            return;
        }
        if (sqlite3_column_int(cnt, 0) == 0) {
            auto seedPol = [&](const std::string& id, const std::string& name,
                               const std::string& desc, const std::string& actionMode,
                               int activeFps, int standbyFps, const std::string& logic,
                               const nlohmann::json& rules) {
                auto s = prepareSql(
                    "INSERT INTO activation_policies (id, name, description, timezone, "
                    "action_mode, active_fps, standby_fps, logic, rules_json, created_at, "
                    "updated_at) VALUES (?, ?, ?, 'Asia/Shanghai', ?, ?, ?, ?, ?, ?, ?);");
                if (!s || !bindParams(s, "seed.policies", id, name, desc, actionMode, activeFps,
                                      standbyFps, logic, rules.dump(), ts, ts) ||
                    !stepDone(s, "seed.policies")) {
                    return;
                }
            };
            seedPol("pol-always-on", "7×24 Always Active", "Continuous full-speed inference around the clock with all alert events reported",
                    "compute_gate", 15, 0, "ANY", nlohmann::json::array());
            seedPol("pol-smart-guard", "Night Watch + Event/Motion Smart Wake-up",
                    "Immediately wake inference at night 20:00–07:30, on PLC/access-control events, or when motion is detected",
                    "compute_gate", 15, 1, "ANY",
                    nlohmann::json::array({
                        {{"id", "night_shift"},
                         {"type", "time_schedule"},
                         {"windows",
                          nlohmann::json::array({{{"days", {1, 2, 3, 4, 5, 6, 7}},
                                                  {"start", "20:00"},
                                                  {"end", "07:30"}}})},
                         {"exclude_dates", nlohmann::json::array()}},
                        {{"id", "plc_trigger"},
                         {"type", "external_event"},
                         {"event_types", {"plc.workpiece_arrived", "access.door_opened"}},
                         {"source_filter", "*"},
                         {"hold_sec", 30},
                         {"cooldown_sec", 5},
                         {"pre_roll_sec", 2}},
                        {{"id", "motion_wake"},
                         {"type", "motion_detect"},
                         {"sensitivity", 0.15},
                         {"min_area_ratio", 0.01},
                         {"hold_sec", 15},
                         {"roi", nlohmann::json::array()}},
                    }));
        }
    }
}

bool MetadataStore::insertStream(const nlohmann::json& s) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto authCipher = encryptJsonAuth(s.value("auth", nlohmann::json::object()));
    if (!authCipher) return false;
    const int64_t ts = nowMs();
    auto stmt = prepareSql(
        "INSERT INTO streams (id, name, description, protocol, uri, auth_json, ingest_mode, "
        "lifecycle_mode, idle_timeout_sec, pre_roll_sec, reconnect_json, extra_json, source_json, "
        "probe_info_json, tags_json, worker_id, device_id, channel_id, stream_profile, "
        "inherit_device_auth, status, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'registered', ?, ?);");
    if (!stmt) return false;
    const std::string ingestMode =
        s.value("ingestMode", s.value("protocol", "") == "whep" ? "webrtc" : "pull");
    const std::string reconnectJson =
        s.value("reconnect",
                nlohmann::json{{"initial_ms", 1000}, {"max_ms", 30000}, {"max_retries", 0}})
            .dump();
    nlohmann::json sourceObj = nlohmann::json::object();
    if (s.contains("source") && s["source"].is_object()) {
        sourceObj = s["source"];
    } else if (s.contains("extra") && s["extra"].is_object() &&
               s["extra"].contains("framedag") && s["extra"]["framedag"].is_object()) {
        sourceObj = s["extra"]["framedag"];
    }
    if (!bindParams(stmt, "insertStream", s.value("id", ""), s.value("name", s.value("id", "")),
                    s.value("description", ""), s.value("protocol", "rtsp"), s.value("uri", ""),
                    *authCipher, ingestMode, s.value("lifecycleMode", "on_demand"),
                    s.value("idleTimeoutSec", 30), s.value("preRollSec", 0), reconnectJson,
                    s.value("extra", nlohmann::json::object()).dump(), sourceObj.dump(),
                    s.value("probeInfo", nlohmann::json::object()).dump(),
                    s.value("tags", nlohmann::json::array()).dump(), s.value("workerId", ""),
                    s.value("deviceId", ""), s.value("channelId", ""),
                    s.value("streamProfile", "custom"),
                    s.value("inheritDeviceAuth", false) ? 1 : 0, ts, ts)) {
        return false;
    }
    return stepDone(stmt, "insertStream");
}

bool MetadataStore::updateStream(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    auto sel = prepareSql(
        "SELECT name, description, protocol, uri, auth_json, ingest_mode, "
        "lifecycle_mode, idle_timeout_sec, pre_roll_sec, reconnect_json, extra_json, "
        "tags_json, worker_id, device_id, channel_id, stream_profile, "
        "inherit_device_auth, source_json FROM streams WHERE id=?;");
    if (!sel || !bindParams(sel, "updateStream.select", id) || !stepRow(sel, "updateStream.select")) {
        return false;
    }

    nlohmann::json existing = {
        {"name", colText(sel, 0)},
        {"description", colText(sel, 1)},
        {"protocol", colText(sel, 2)},
        {"uri", colText(sel, 3)},
        {"ingestMode", colText(sel, 5)},
        {"lifecycleMode", colText(sel, 6)},
        {"idleTimeoutSec", sqlite3_column_int(sel, 7)},
        {"preRollSec", sqlite3_column_int(sel, 8)},
        {"reconnect", parseJsonOr(colText(sel, 9), nlohmann::json::object())},
        {"extra", parseJsonOr(colText(sel, 10), nlohmann::json::object())},
        {"tags", parseJsonOr(colText(sel, 11), nlohmann::json::array())},
        {"workerId", colText(sel, 12)},
        {"deviceId", colText(sel, 13)},
        {"channelId", colText(sel, 14)},
        {"streamProfile", colText(sel, 15)},
        {"inheritDeviceAuth", sqlite3_column_int(sel, 16) != 0},
        {"source", parseJsonOr(colText(sel, 17), nlohmann::json::object())},
    };
    auto authObj = decryptJsonAuth(colText(sel, 4), "stream " + id);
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

    nlohmann::json sourcePatch = jsonValueOr(patch, "source",
        jsonValueOr(existing, "source", nlohmann::json::object()));
    if ((!sourcePatch.is_object() || sourcePatch.empty()) && patch.is_object() &&
        patch.contains("extra") && patch["extra"].is_object() &&
        patch["extra"].contains("framedag")) {
        sourcePatch = patch["extra"]["framedag"];
    }
    if ((!sourcePatch.is_object() || sourcePatch.empty()) && existing["extra"].is_object() &&
        existing["extra"].contains("framedag")) {
        sourcePatch = existing["extra"]["framedag"];
    }
    auto upd = prepareSql(
        "UPDATE streams SET name=?, description=?, protocol=?, uri=?, auth_json=?, "
        "ingest_mode=?, lifecycle_mode=?, idle_timeout_sec=?, pre_roll_sec=?, "
        "reconnect_json=?, extra_json=?, source_json=?, tags_json=?, worker_id=?, device_id=?, "
        "channel_id=?, stream_profile=?, inherit_device_auth=?, updated_at=? "
        "WHERE id=?;");
    if (!upd) return false;
    if (!bindParams(
            upd, "updateStream",
            jsonStr(patch, "name", jsonStr(existing, "name")),
            jsonStr(patch, "description", jsonStr(existing, "description")),
            jsonStr(patch, "protocol", jsonStr(existing, "protocol", "rtsp")),
            jsonStr(patch, "uri", jsonStr(existing, "uri")), *authCipher,
            jsonStr(patch, "ingestMode", jsonStr(existing, "ingestMode", "pull")),
            jsonStr(patch, "lifecycleMode", jsonStr(existing, "lifecycleMode", "on_demand")),
            jsonInt(patch, "idleTimeoutSec", jsonInt(existing, "idleTimeoutSec", 30)),
            jsonInt(patch, "preRollSec", jsonInt(existing, "preRollSec", 0)),
            jsonValueOr(patch, "reconnect",
                        jsonValueOr(existing, "reconnect", nlohmann::json::object()))
                .dump(),
            jsonValueOr(patch, "extra", jsonValueOr(existing, "extra", nlohmann::json::object()))
                .dump(),
            (sourcePatch.is_object() ? sourcePatch : nlohmann::json::object()).dump(),
            jsonValueOr(patch, "tags", jsonValueOr(existing, "tags", nlohmann::json::array()))
                .dump(),
            jsonStr(patch, "workerId", jsonStr(existing, "workerId")),
            jsonStr(patch, "deviceId", jsonStr(existing, "deviceId")),
            jsonStr(patch, "channelId", jsonStr(existing, "channelId")),
            jsonStr(patch, "streamProfile", jsonStr(existing, "streamProfile", "custom")),
            jsonBool(patch, "inheritDeviceAuth", jsonBool(existing, "inheritDeviceAuth", false))
                ? 1
                : 0,
            nowMs(), id)) {
        return false;
    }
    if (!stepDone(upd, "updateStream")) return false;
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::updateStreamStatus(const std::string& id,
                                       const std::string& status,
                                       double fps,
                                       int64_t bitrateKbps,
                                       int width,
                                       int height,
                                       const std::string& codec,
                                       const std::string& lastError,
                                       int64_t lastFrameMs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "UPDATE streams SET status=?, fps=CASE WHEN ?>0 THEN ? ELSE fps END, "
        "bitrate_kbps=CASE WHEN ?>0 THEN ? ELSE bitrate_kbps END, "
        "width=CASE WHEN ?>0 THEN ? ELSE width END, "
        "height=CASE WHEN ?>0 THEN ? ELSE height END, "
        "codec=CASE WHEN ?<>'' THEN ? ELSE codec END, "
        "last_error=?, last_frame_ms=CASE WHEN ?>0 THEN ? ELSE last_frame_ms END, "
        "updated_at=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateStreamStatus", status, fps, fps, bitrateKbps, bitrateKbps, width,
                    width, height, height, codec, codec, lastError, lastFrameMs, lastFrameMs,
                    nowMs(), id)) {
        return false;
    }
    if (!stepDone(stmt, "updateStreamStatus")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateStreamProbeInfo(const std::string& id, const nlohmann::json& probeInfo) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "UPDATE streams SET probe_info_json=?, codec=?, width=?, height=?, fps=?, "
        "bitrate_kbps=?, status=CASE WHEN status='registered' THEN 'idle' ELSE status END, "
        "last_error='', updated_at=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateStreamProbeInfo", probeInfo.dump(), probeInfo.value("codec", ""),
                    probeInfo.value("width", 0), probeInfo.value("height", 0),
                    probeInfo.value("fps", 0.0), probeInfo.value<int64_t>("bitrateKbps", 0),
                    nowMs(), id)) {
        return false;
    }
    if (!stepDone(stmt, "updateStreamProbeInfo")) return false;
    return sqlite3_changes(m_db) > 0;
}

std::optional<nlohmann::json> MetadataStore::findStream(const std::string& id, bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT s.id, s.name, s.description, s.protocol, s.uri, s.auth_json, "
        "s.ingest_mode, s.lifecycle_mode, s.idle_timeout_sec, s.pre_roll_sec, "
        "s.reconnect_json, s.extra_json, s.probe_info_json, s.tags_json, s.worker_id, "
        "s.status, s.fps, s.bitrate_kbps, s.width, s.height, s.codec, s.last_error, "
        "s.last_frame_ms, s.created_at, s.updated_at, s.device_id, s.channel_id, "
        "s.stream_profile, s.inherit_device_auth, COALESCE(d.name, ''), "
        "COALESCE(c.ptz_supported, 0), s.source_json FROM streams s "
        "LEFT JOIN devices d ON d.id = s.device_id "
        "LEFT JOIN device_channels c ON c.id = s.channel_id WHERE s.id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findStream", id)) return std::nullopt;
    if (!stepRow(stmt, "findStream")) return std::nullopt;

    const std::string rawUri = colText(stmt, 4);
    const auto authObj = decryptJsonAuth(colText(stmt, 5), "stream " + id);
    const auto boundCounts = computeStreamBoundCounts(m_db);
    const int boundCount = boundCounts.contains(id) ? boundCounts.at(id) : 0;
    const bool inheritAuth = sqlite3_column_int(stmt, 28) != 0;
    nlohmann::json doc = {
        {"id", id},
        {"name", colText(stmt, 1)},
        {"description", colText(stmt, 2)},
        {"protocol", colText(stmt, 3)},
        {"uri", includeSecrets ? rawUri : PolicyEngine::maskUriCredentials(rawUri)},
        {"hasAuth", (authObj.is_object() && !authObj.empty()) || inheritAuth},
        {"ingestMode", colText(stmt, 6)},
        {"lifecycleMode", colText(stmt, 7)},
        {"idleTimeoutSec", sqlite3_column_int(stmt, 8)},
        {"preRollSec", sqlite3_column_int(stmt, 9)},
        {"reconnect", parseJsonOr(colText(stmt, 10), nlohmann::json::object())},
        {"extra", parseJsonOr(colText(stmt, 11), nlohmann::json::object())},
        {"probeInfo", parseJsonOr(colText(stmt, 12), nlohmann::json::object())},
        {"tags", parseJsonOr(colText(stmt, 13), nlohmann::json::array())},
        {"workerId", colText(stmt, 14)},
        {"status", colText(stmt, 15)},
        {"fps", sqlite3_column_double(stmt, 16)},
        {"bitrateKbps", sqlite3_column_int64(stmt, 17)},
        {"width", sqlite3_column_int(stmt, 18)},
        {"height", sqlite3_column_int(stmt, 19)},
        {"codec", colText(stmt, 20)},
        {"lastError", colText(stmt, 21)},
        {"lastFrameMs", sqlite3_column_int64(stmt, 22)},
        {"boundDeployments", boundCount},
        {"createdAt", sqlite3_column_int64(stmt, 23)},
        {"updatedAt", sqlite3_column_int64(stmt, 24)},
        {"deviceId", colText(stmt, 25)},
        {"channelId", colText(stmt, 26)},
        {"streamProfile", colText(stmt, 27)},
        {"inheritDeviceAuth", inheritAuth},
        {"deviceName", colText(stmt, 29)},
        {"ptzSupported", sqlite3_column_int(stmt, 30) != 0},
    };
    auto sourceCol = parseJsonOr(colText(stmt, 31), nlohmann::json::object());
    if (sourceCol.is_object() && !sourceCol.empty()) {
        doc["source"] = sourceCol;
    } else if (doc["extra"].is_object() && doc["extra"].contains("framedag")) {
        doc["source"] = doc["extra"]["framedag"];
    }
    if (includeSecrets) doc["auth"] = authObj;
    return doc;
}

nlohmann::json MetadataStore::listStreams(bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    return listStreamsFiltered(nullptr, includeSecrets);
}

nlohmann::json MetadataStore::listStreamsFiltered(const std::string* deviceId, bool includeSecrets) {
    nlohmann::json arr = nlohmann::json::array();
    std::string sql =
        "SELECT s.id, s.name, s.description, s.protocol, s.uri, s.auth_json, "
        "s.ingest_mode, s.lifecycle_mode, s.idle_timeout_sec, s.pre_roll_sec, "
        "s.reconnect_json, s.extra_json, s.probe_info_json, s.tags_json, s.worker_id, "
        "s.status, s.fps, s.bitrate_kbps, s.width, s.height, s.codec, s.last_error, "
        "s.last_frame_ms, s.created_at, s.updated_at, s.device_id, s.channel_id, "
        "s.stream_profile, s.inherit_device_auth, COALESCE(d.name, ''), "
        "COALESCE(c.ptz_supported, 0), s.source_json FROM streams s "
        "LEFT JOIN devices d ON d.id = s.device_id "
        "LEFT JOIN device_channels c ON c.id = s.channel_id ";
    std::vector<SqlParam> binds;
    if (deviceId) {
        sql += "WHERE s.device_id=? ";
        binds.push_back(textBind(*deviceId));
    }
    sql += "ORDER BY s.updated_at DESC;";
    auto stmt = prepareSql(sql);
    if (!stmt || !bindSqlParams(stmt, binds, 1, "listStreams")) return arr;
    const auto boundCounts = computeStreamBoundCounts(m_db);
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        const std::string id = colText(stmt, 0);
        const std::string rawUri = colText(stmt, 4);
        const auto authObj = decryptJsonAuth(colText(stmt, 5), "stream " + id);
        int boundCount = 0;
        if (auto it = boundCounts.find(id); it != boundCounts.end()) boundCount = it->second;

        const bool inheritAuth = sqlite3_column_int(stmt, 28) != 0;
        nlohmann::json doc = {
            {"id", id},
            {"name", colText(stmt, 1)},
            {"description", colText(stmt, 2)},
            {"protocol", colText(stmt, 3)},
            {"uri", includeSecrets ? rawUri : PolicyEngine::maskUriCredentials(rawUri)},
            {"hasAuth", (authObj.is_object() && !authObj.empty()) || inheritAuth},
            {"ingestMode", colText(stmt, 6)},
            {"lifecycleMode", colText(stmt, 7)},
            {"idleTimeoutSec", sqlite3_column_int(stmt, 8)},
            {"preRollSec", sqlite3_column_int(stmt, 9)},
            {"reconnect", parseJsonOr(colText(stmt, 10), nlohmann::json::object())},
            {"extra", parseJsonOr(colText(stmt, 11), nlohmann::json::object())},
            {"probeInfo", parseJsonOr(colText(stmt, 12), nlohmann::json::object())},
            {"tags", parseJsonOr(colText(stmt, 13), nlohmann::json::array())},
            {"workerId", colText(stmt, 14)},
            {"status", colText(stmt, 15)},
            {"fps", sqlite3_column_double(stmt, 16)},
            {"bitrateKbps", sqlite3_column_int64(stmt, 17)},
            {"width", sqlite3_column_int(stmt, 18)},
            {"height", sqlite3_column_int(stmt, 19)},
            {"codec", colText(stmt, 20)},
            {"lastError", colText(stmt, 21)},
            {"lastFrameMs", sqlite3_column_int64(stmt, 22)},
            {"boundDeployments", boundCount},
            {"createdAt", sqlite3_column_int64(stmt, 23)},
            {"updatedAt", sqlite3_column_int64(stmt, 24)},
            {"deviceId", colText(stmt, 25)},
            {"channelId", colText(stmt, 26)},
            {"streamProfile", colText(stmt, 27)},
            {"inheritDeviceAuth", inheritAuth},
            {"deviceName", colText(stmt, 29)},
            {"ptzSupported", sqlite3_column_int(stmt, 30) != 0},
        };
        auto sourceCol = parseJsonOr(colText(stmt, 31), nlohmann::json::object());
        if (sourceCol.is_object() && !sourceCol.empty()) {
            doc["source"] = sourceCol;
        } else if (doc["extra"].is_object() && doc["extra"].contains("framedag")) {
            doc["source"] = doc["extra"]["framedag"];
        }
        if (includeSecrets) doc["auth"] = authObj;
        arr.push_back(std::move(doc));
    }
    rowsFinished(rc, stmt, "listStreams");
    return arr;
}

bool MetadataStore::deleteStream(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM streams WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "deleteStream", id)) return false;
    if (!stepDone(stmt, "deleteStream")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertPolicy(const nlohmann::json& p) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    auto stmt = prepareSql(
        "INSERT INTO activation_policies (id, name, description, timezone, action_mode, "
        "active_fps, standby_fps, logic, rules_json, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "insertPolicy", p.value("id", ""), p.value("name", p.value("id", "")),
                    p.value("description", ""), p.value("timezone", "Asia/Shanghai"),
                    p.value("action_mode", p.value("actionMode", "compute_gate")),
                    p.value("active_fps", p.value("activeFps", 15)),
                    p.value("standby_fps", p.value("standbyFps", 0)), p.value("logic", "ANY"),
                    p.value("rules", nlohmann::json::array()).dump(), ts, ts)) {
        return false;
    }
    return stepDone(stmt, "insertPolicy");
}

bool MetadataStore::updatePolicy(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    auto sel = prepareSql(
        "SELECT name, description, timezone, action_mode, active_fps, standby_fps, "
        "logic, rules_json FROM activation_policies WHERE id=?;");
    if (!sel || !bindParams(sel, "updatePolicy.select", id) || !stepRow(sel, "updatePolicy.select")) {
        return false;
    }

    const std::string name = jsonStr(patch, "name", colText(sel, 0));
    const std::string description = jsonStr(patch, "description", colText(sel, 1));
    const std::string timezone = jsonStr(patch, "timezone", colText(sel, 2));
    const std::string actionMode = jsonStrEither(
        patch, "action_mode", "actionMode", colText(sel, 3).empty() ? "compute_gate" : colText(sel, 3));
    const int activeFps = jsonIntEither(patch, "active_fps", "activeFps", sqlite3_column_int(sel, 4));
    const int standbyFps = jsonIntEither(patch, "standby_fps", "standbyFps", sqlite3_column_int(sel, 5));
    const std::string logic = jsonStr(patch, "logic", colText(sel, 6));
    const nlohmann::json rules =
        jsonValueOr(patch, "rules", parseJsonOr(colText(sel, 7), nlohmann::json::array()));

    auto upd = prepareSql(
        "UPDATE activation_policies SET name=?, description=?, timezone=?, "
        "action_mode=?, active_fps=?, standby_fps=?, logic=?, rules_json=?, "
        "updated_at=? WHERE id=?;");
    if (!upd) return false;
    if (!bindParams(upd, "updatePolicy", name, description, timezone, actionMode, activeFps,
                    standbyFps, logic, rules.dump(), nowMs(), id)) {
        return false;
    }
    if (!stepDone(upd, "updatePolicy")) return false;
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

std::optional<nlohmann::json> MetadataStore::findPolicy(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, description, timezone, action_mode, active_fps, "
        "standby_fps, logic, rules_json, created_at, updated_at "
        "FROM activation_policies WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findPolicy", id)) return std::nullopt;
    if (!stepRow(stmt, "findPolicy")) return std::nullopt;
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"description", colText(stmt, 2)},
        {"timezone", colText(stmt, 3)},
        {"action_mode", colText(stmt, 4)},
        {"active_fps", sqlite3_column_int(stmt, 5)},
        {"standby_fps", sqlite3_column_int(stmt, 6)},
        {"logic", colText(stmt, 7)},
        {"rules", parseJsonOr(colText(stmt, 8), nlohmann::json::array())},
        {"createdAt", sqlite3_column_int64(stmt, 9)},
        {"updatedAt", sqlite3_column_int64(stmt, 10)},
    };
}

nlohmann::json MetadataStore::listPolicies() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, description, timezone, action_mode, active_fps, standby_fps, "
        "logic, rules_json, created_at, updated_at FROM activation_policies ORDER BY updated_at DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"name", colText(stmt, 1)},
            {"description", colText(stmt, 2)},
            {"timezone", colText(stmt, 3)},
            {"action_mode", colText(stmt, 4)},
            {"active_fps", sqlite3_column_int(stmt, 5)},
            {"standby_fps", sqlite3_column_int(stmt, 6)},
            {"logic", colText(stmt, 7)},
            {"rules", parseJsonOr(colText(stmt, 8), nlohmann::json::array())},
            {"createdAt", sqlite3_column_int64(stmt, 9)},
            {"updatedAt", sqlite3_column_int64(stmt, 10)},
        });
    }
    rowsFinished(rc, stmt, "listPolicies");
    return arr;
}

bool MetadataStore::deletePolicy(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM activation_policies WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "deletePolicy", id)) return false;
    if (!stepDone(stmt, "deletePolicy")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertTriggerLog(const nlohmann::json& t) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO policy_triggers (id, event_type, source, stream_id, deployment_id, "
        "payload_json, matched_deployments_json, created_at_ms) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "insertTriggerLog",
                    t.value("id", "trg_" + framedag_auth::randomHex(6)),
                    t.value("eventType", ""), t.value("source", ""), t.value("streamId", ""),
                    t.value("deploymentId", ""),
                    t.value("payload", nlohmann::json::object()).dump(),
                    t.value("matchedDeployments", nlohmann::json::array()).dump(),
                    t.value<int64_t>("timestampMs", nowMs()))) {
        return false;
    }
    return stepDone(stmt, "insertTriggerLog");
}

nlohmann::json MetadataStore::listTriggerLogs(int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, event_type, source, stream_id, deployment_id, payload_json, "
        "matched_deployments_json, created_at_ms FROM policy_triggers "
        "ORDER BY created_at_ms DESC LIMIT ?;");
    if (!stmt) return arr;
    if (!bindParams(stmt, "listTriggerLogs", limit)) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"eventType", colText(stmt, 1)},
            {"source", colText(stmt, 2)},
            {"streamId", colText(stmt, 3)},
            {"deploymentId", colText(stmt, 4)},
            {"payload", parseJsonOr(colText(stmt, 5), nlohmann::json::object())},
            {"matchedDeployments", parseJsonOr(colText(stmt, 6), nlohmann::json::array())},
            {"timestampMs", sqlite3_column_int64(stmt, 7)},
        });
    }
    rowsFinished(rc, stmt, "listTriggerLogs");
    return arr;
}


} // namespace framedag_cp
