// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <utility>

#include "Crypto.h"

namespace framedag_cp {

using namespace store_detail;

std::optional<AdminUserRecord> MetadataStore::findUserByUsername(const std::string& username) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, username, password_hash, role, created_at FROM admin_users WHERE username = ?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findUserByUsername", username)) return std::nullopt;
    if (!stepRow(stmt, "findUserByUsername")) return std::nullopt;
    AdminUserRecord r;
    r.id = colText(stmt, 0);
    r.username = colText(stmt, 1);
    r.passwordHash = colText(stmt, 2);
    r.role = colText(stmt, 3);
    r.createdAt = sqlite3_column_int64(stmt, 4);
    return r;
}

std::optional<AdminUserRecord> MetadataStore::findUserById(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, username, password_hash, role, created_at FROM admin_users WHERE id = ?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findUserById", id)) return std::nullopt;
    if (!stepRow(stmt, "findUserById")) return std::nullopt;
    AdminUserRecord r;
    r.id = colText(stmt, 0);
    r.username = colText(stmt, 1);
    r.passwordHash = colText(stmt, 2);
    r.role = colText(stmt, 3);
    r.createdAt = sqlite3_column_int64(stmt, 4);
    return r;
}

bool MetadataStore::upsertUser(const std::string& id,
                               const std::string& username,
                               const std::string& passwordHash,
                               const std::string& role) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO admin_users (id, username, password_hash, role, created_at) "
        "VALUES (?, ?, ?, ?, ?) "
        "ON CONFLICT(username) DO UPDATE SET role=excluded.role;");
    if (!stmt) return false;
    if (!bindParams(stmt, "upsertUser", id, username, passwordHash, role, nowSec())) return false;
    return stepDone(stmt, "upsertUser");
}

bool MetadataStore::insertRefreshSession(const RefreshSessionRecord& rec) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO refresh_sessions (id, user_id, token_hash, family_id, revoked, expires_at, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "insertRefreshSession", rec.id, rec.userId, rec.tokenHash, rec.familyId,
                    rec.revoked ? 1 : 0, rec.expiresAt,
                    rec.createdAt > 0 ? rec.createdAt : nowSec())) {
        return false;
    }
    return stepDone(stmt, "insertRefreshSession");
}

std::optional<RefreshSessionRecord> MetadataStore::findRefreshSessionByHash(
    const std::string& tokenHash) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, user_id, token_hash, family_id, revoked, expires_at, created_at "
        "FROM refresh_sessions WHERE token_hash = ?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findRefreshSessionByHash", tokenHash)) return std::nullopt;
    if (!stepRow(stmt, "findRefreshSessionByHash")) return std::nullopt;
    RefreshSessionRecord r;
    r.id = colText(stmt, 0);
    r.userId = colText(stmt, 1);
    r.tokenHash = colText(stmt, 2);
    r.familyId = colText(stmt, 3);
    r.revoked = sqlite3_column_int(stmt, 4) != 0;
    r.expiresAt = sqlite3_column_int64(stmt, 5);
    r.createdAt = sqlite3_column_int64(stmt, 6);
    return r;
}

bool MetadataStore::revokeRefreshSession(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE refresh_sessions SET revoked = 1 WHERE id = ?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "revokeRefreshSession", id)) return false;
    return stepDone(stmt, "revokeRefreshSession");
}

bool MetadataStore::revokeRefreshFamily(const std::string& familyId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE refresh_sessions SET revoked = 1 WHERE family_id = ?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "revokeRefreshFamily", familyId)) return false;
    return stepDone(stmt, "revokeRefreshFamily");
}

bool MetadataStore::insertApiKey(const ApiKeyRecord& rec) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO api_keys (id, name, prefix, secret_hash, scopes_json, expires_at, "
        "revoked, last_used_at, created_by, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "insertApiKey", rec.id, rec.name, rec.prefix, rec.secretHash,
                    nlohmann::json(rec.scopes).dump(), rec.expiresAt, rec.revoked ? 1 : 0,
                    rec.lastUsedAt, rec.createdBy,
                    rec.createdAt > 0 ? rec.createdAt : nowSec())) {
        return false;
    }
    return stepDone(stmt, "insertApiKey");
}

std::optional<ApiKeyRecord> MetadataStore::findApiKeyById(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, prefix, secret_hash, scopes_json, expires_at, revoked, last_used_at, "
        "created_by, created_at FROM api_keys WHERE id = ?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findApiKeyById", id)) return std::nullopt;
    if (!stepRow(stmt, "findApiKeyById")) return std::nullopt;
    ApiKeyRecord r;
    r.id = colText(stmt, 0);
    r.name = colText(stmt, 1);
    r.prefix = colText(stmt, 2);
    r.secretHash = colText(stmt, 3);
    auto sj = parseJsonOr(colText(stmt, 4), nlohmann::json::array());
    if (sj.is_array()) {
        for (const auto& s : sj) {
            if (s.is_string()) r.scopes.push_back(s.get<std::string>());
        }
    }
    r.expiresAt = sqlite3_column_int64(stmt, 5);
    r.revoked = sqlite3_column_int(stmt, 6) != 0;
    r.lastUsedAt = sqlite3_column_int64(stmt, 7);
    r.createdBy = colText(stmt, 8);
    r.createdAt = sqlite3_column_int64(stmt, 9);
    return r;
}

std::vector<ApiKeyRecord> MetadataStore::listApiKeys() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<ApiKeyRecord> out;
    auto stmt = prepareSql(
        "SELECT id, name, prefix, secret_hash, scopes_json, expires_at, revoked, last_used_at, "
        "created_by, created_at FROM api_keys ORDER BY created_at DESC;");
    if (!stmt) return out;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        ApiKeyRecord r;
        r.id = colText(stmt, 0);
        r.name = colText(stmt, 1);
        r.prefix = colText(stmt, 2);
        r.secretHash = colText(stmt, 3);
        auto sj = parseJsonOr(colText(stmt, 4), nlohmann::json::array());
        if (sj.is_array()) {
            for (const auto& s : sj) {
                if (s.is_string()) r.scopes.push_back(s.get<std::string>());
            }
        }
        r.expiresAt = sqlite3_column_int64(stmt, 5);
        r.revoked = sqlite3_column_int(stmt, 6) != 0;
        r.lastUsedAt = sqlite3_column_int64(stmt, 7);
        r.createdBy = colText(stmt, 8);
        r.createdAt = sqlite3_column_int64(stmt, 9);
        out.push_back(std::move(r));
    }
    rowsFinished(rc, stmt, "listApiKeys");
    return out;
}

bool MetadataStore::touchApiKeyLastUsed(const std::string& id, int64_t ts) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE api_keys SET last_used_at = ? WHERE id = ?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "touchApiKeyLastUsed", ts, id)) return false;
    return stepDone(stmt, "touchApiKeyLastUsed");
}

bool MetadataStore::revokeApiKey(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE api_keys SET revoked = 1 WHERE id = ?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "revokeApiKey", id)) return false;
    if (!stepDone(stmt, "revokeApiKey")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::appendAuditLog(const std::string& actor,
                                   const std::string& actorType,
                                   const std::string& action,
                                   const std::string& resource,
                                   const std::string& result,
                                   const std::string& detail) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO audit_logs (actor, actor_type, action, resource, result, detail, created_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "appendAuditLog", actor, actorType, action, resource, result, detail,
                    nowMs())) {
        return false;
    }
    return stepDone(stmt, "appendAuditLog");
}

nlohmann::json MetadataStore::listAuditLogs(int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, actor, actor_type, action, resource, result, detail, created_at "
        "FROM audit_logs ORDER BY id DESC LIMIT ?;");
    if (!stmt) return arr;
    if (!bindParams(stmt, "listAuditLogs", limit)) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", sqlite3_column_int64(stmt, 0)},
            {"actor", colText(stmt, 1)},
            {"actorType", colText(stmt, 2)},
            {"action", colText(stmt, 3)},
            {"resource", colText(stmt, 4)},
            {"result", colText(stmt, 5)},
            {"detail", colText(stmt, 6)},
            {"createdAt", sqlite3_column_int64(stmt, 7)},
        });
    }
    rowsFinished(rc, stmt, "listAuditLogs");
    return arr;
}

bool MetadataStore::upsertWorker(const WorkerRecord& w) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO workers (id, host, grpc_port, cpu_cores, memory_total_mb, gpu_info, "
        "backends_json, operators_json, cpu_load, active_deployments, total_fps, uptime_sec, "
        "status, last_seen_ms) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'online', ?) "
        "ON CONFLICT(id) DO UPDATE SET host=excluded.host, grpc_port=excluded.grpc_port, "
        "cpu_cores=excluded.cpu_cores, memory_total_mb=excluded.memory_total_mb, "
        "gpu_info=excluded.gpu_info, backends_json=excluded.backends_json, "
        "operators_json=excluded.operators_json, cpu_load=excluded.cpu_load, "
        "active_deployments=excluded.active_deployments, uptime_sec=excluded.uptime_sec, "
        "status='online', last_seen_ms=excluded.last_seen_ms;");
    if (!stmt) return false;
    if (!bindParams(stmt, "upsertWorker", w.id, w.host, static_cast<int>(w.grpcPort),
                    static_cast<int>(w.cpuCores), static_cast<int64_t>(w.memoryTotalMb), w.gpuInfo,
                    w.backends.dump(), w.operators.dump(), w.cpuLoad, w.activeDeployments,
                    w.totalFps, w.uptimeSec, w.lastSeenMs > 0 ? w.lastSeenMs : nowMs())) {
        return false;
    }
    return stepDone(stmt, "upsertWorker");
}

bool MetadataStore::updateWorkerHeartbeat(const std::string& workerId,
                                          double cpuLoad,
                                          int activeDeployments,
                                          double totalFps,
                                          int64_t uptimeSec,
                                          int64_t ts) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "UPDATE workers SET cpu_load=?, active_deployments=?, total_fps=?, uptime_sec=?, "
        "status='online', last_seen_ms=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateWorkerHeartbeat", cpuLoad, activeDeployments, totalFps, uptimeSec,
                    ts, workerId)) {
        return false;
    }
    if (!stepDone(stmt, "updateWorkerHeartbeat")) return false;
    return sqlite3_changes(m_db) > 0;
}

std::vector<WorkerRecord> MetadataStore::listWorkers() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<WorkerRecord> out;
    auto stmt = prepareSql(
        "SELECT id, host, grpc_port, cpu_cores, memory_total_mb, gpu_info, backends_json, "
        "operators_json, cpu_load, active_deployments, total_fps, uptime_sec, status, last_seen_ms "
        "FROM workers ORDER BY id ASC;");
    if (!stmt) return out;
    const int64_t curMs = nowMs();
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        WorkerRecord w;
        w.id = colText(stmt, 0);
        w.host = colText(stmt, 1);
        w.grpcPort = static_cast<uint32_t>(sqlite3_column_int(stmt, 2));
        w.cpuCores = static_cast<uint32_t>(sqlite3_column_int(stmt, 3));
        w.memoryTotalMb = static_cast<uint64_t>(sqlite3_column_int64(stmt, 4));
        w.gpuInfo = colText(stmt, 5);
        w.backends = parseJsonOr(colText(stmt, 6), nlohmann::json::array());
        w.operators = parseJsonOr(colText(stmt, 7), nlohmann::json::array());
        w.cpuLoad = sqlite3_column_double(stmt, 8);
        w.activeDeployments = sqlite3_column_int(stmt, 9);
        w.totalFps = sqlite3_column_double(stmt, 10);
        w.uptimeSec = sqlite3_column_int64(stmt, 11);
        w.status = colText(stmt, 12);
        w.lastSeenMs = sqlite3_column_int64(stmt, 13);
        if (curMs - w.lastSeenMs > 20000) {
            w.status = "offline";
        }
        out.push_back(std::move(w));
    }
    rowsFinished(rc, stmt, "listWorkers");
    return out;
}

std::optional<WorkerRecord> MetadataStore::findWorker(const std::string& workerId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, host, grpc_port, cpu_cores, memory_total_mb, gpu_info, "
        "backends_json, operators_json, cpu_load, active_deployments, total_fps, "
        "uptime_sec, status, last_seen_ms FROM workers WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findWorker", workerId)) return std::nullopt;
    if (!stepRow(stmt, "findWorker")) return std::nullopt;
    const int64_t curMs = nowMs();
    WorkerRecord w;
    w.id = colText(stmt, 0);
    w.host = colText(stmt, 1);
    w.grpcPort = static_cast<uint32_t>(sqlite3_column_int(stmt, 2));
    w.cpuCores = static_cast<uint32_t>(sqlite3_column_int(stmt, 3));
    w.memoryTotalMb = static_cast<uint64_t>(sqlite3_column_int64(stmt, 4));
    w.gpuInfo = colText(stmt, 5);
    w.backends = parseJsonOr(colText(stmt, 6), nlohmann::json::array());
    w.operators = parseJsonOr(colText(stmt, 7), nlohmann::json::array());
    w.cpuLoad = sqlite3_column_double(stmt, 8);
    w.activeDeployments = sqlite3_column_int(stmt, 9);
    w.totalFps = sqlite3_column_double(stmt, 10);
    w.uptimeSec = sqlite3_column_int64(stmt, 11);
    w.status = colText(stmt, 12);
    w.lastSeenMs = sqlite3_column_int64(stmt, 13);
    if (curMs - w.lastSeenMs > 20000) w.status = "offline";
    return w;
}

std::optional<WorkerRecord> MetadataStore::pickActiveWorker() {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t curMs = nowMs();
    auto loadOne = [&](const std::string& sql, bool bindCutoff) -> std::optional<WorkerRecord> {
        auto stmt = prepareSql(sql);
        if (!stmt) return std::nullopt;
        if (bindCutoff && !bindParams(stmt, "pickActiveWorker", curMs - 20000)) return std::nullopt;
        if (!stepRow(stmt, "pickActiveWorker")) return std::nullopt;
        WorkerRecord w;
        w.id = colText(stmt, 0);
        w.host = colText(stmt, 1);
        w.grpcPort = static_cast<uint32_t>(sqlite3_column_int(stmt, 2));
        w.cpuCores = static_cast<uint32_t>(sqlite3_column_int(stmt, 3));
        w.memoryTotalMb = static_cast<uint64_t>(sqlite3_column_int64(stmt, 4));
        w.gpuInfo = colText(stmt, 5);
        w.backends = parseJsonOr(colText(stmt, 6), nlohmann::json::array());
        w.operators = parseJsonOr(colText(stmt, 7), nlohmann::json::array());
        w.cpuLoad = sqlite3_column_double(stmt, 8);
        w.activeDeployments = sqlite3_column_int(stmt, 9);
        w.totalFps = sqlite3_column_double(stmt, 10);
        w.uptimeSec = sqlite3_column_int64(stmt, 11);
        w.status = colText(stmt, 12);
        w.lastSeenMs = sqlite3_column_int64(stmt, 13);
        if (curMs - w.lastSeenMs > 20000) w.status = "offline";
        return w;
    };
    static const char* kSelect =
        "SELECT id, host, grpc_port, cpu_cores, memory_total_mb, gpu_info, backends_json, "
        "operators_json, cpu_load, active_deployments, total_fps, uptime_sec, status, "
        "last_seen_ms FROM workers ";
    if (auto best = loadOne(std::string(kSelect) +
                                "WHERE status='online' AND last_seen_ms >= ? "
                                "ORDER BY active_deployments ASC, id ASC LIMIT 1;",
                            true)) {
        return best;
    }
    return loadOne(std::string(kSelect) + "ORDER BY id ASC LIMIT 1;", false);
}


} // namespace framedag_cp
