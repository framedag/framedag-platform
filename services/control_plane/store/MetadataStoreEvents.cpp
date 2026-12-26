// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <map>
#include <utility>
#include <vector>

#include "Event.h"

namespace framedag_cp {

using namespace store_detail;

namespace {

constexpr const char* kEventSelectCols =
    "id, deployment_id, pipeline_id, worker_id, kind, severity, label, confidence, "
    "payload_json, snapshot_path, image_width, image_height, is_hard_example, feedback, "
    "created_at_ms, schema_version, event_type, category, source_runtime, source_backend, "
    "source_precision, operator_type, node_id, pipeline_version, frame_id, stream_id, "
    "group_key, subject, object_count, value, unit, tags_json, artifacts_json, model_id, "
    "duration_us, trace_id, notify";

SqlParam intBind(int64_t v)
{
    return SqlParam{v};
}
SqlParam doubleBind(double v)
{
    return SqlParam{v};
}

void appendEqFilter(std::string& where,
                    std::vector<SqlParam>& binds,
                    const char* column,
                    const std::string& value)
{
    if (value.empty()) return;
    where += " AND ";
    where += column;
    where += "=?";
    binds.push_back(textBind(value));
}

void buildEventWhere(const EventQuery& q, std::string& where, std::vector<SqlParam>& binds)
{
    where = " WHERE 1=1";
    appendEqFilter(where, binds, "deployment_id", q.deploymentId);
    appendEqFilter(where, binds, "pipeline_id", q.pipelineId);
    appendEqFilter(where, binds, "kind", q.kind);
    appendEqFilter(where, binds, "event_type", q.eventType);
    appendEqFilter(where, binds, "category", q.category);
    appendEqFilter(where, binds, "severity", q.severity);
    appendEqFilter(where, binds, "source_runtime", q.sourceRuntime);
    appendEqFilter(where, binds, "source_backend", q.sourceBackend);
    appendEqFilter(where, binds, "operator_type", q.operatorType);
    appendEqFilter(where, binds, "node_id", q.nodeId);
    appendEqFilter(where, binds, "stream_id", q.streamId);
    appendEqFilter(where, binds, "label", q.label);
    appendEqFilter(where, binds, "group_key", q.groupKey);
    if (q.minConfidence >= 0.0) {
        where += " AND confidence>=?";
        binds.push_back(doubleBind(q.minConfidence));
    }
    if (q.maxConfidence >= 0.0) {
        where += " AND confidence<=?";
        binds.push_back(doubleBind(q.maxConfidence));
    }
    if (q.fromMs > 0) {
        where += " AND created_at_ms>=?";
        binds.push_back(intBind(q.fromMs));
    }
    if (q.toMs > 0) {
        where += " AND created_at_ms<=?";
        binds.push_back(intBind(q.toMs));
    }
    if (!q.search.empty()) {
        const std::string like = "%" + q.search + "%";
        where += " AND (label LIKE ? OR subject LIKE ? OR event_type LIKE ? OR kind LIKE ? "
                 "OR node_id LIKE ? OR operator_type LIKE ? OR payload_json LIKE ?)";
        for (int i = 0; i < 7; ++i) binds.push_back(textBind(like));
    }
}

nlohmann::json eventRowJson(SqliteStmt& stmt, bool includeSnapshotPath)
{
    const std::string snapshotPath = colText(stmt, 9);
    const std::string runtime = colText(stmt, 18);
    const std::string backend = colText(stmt, 19);
    const std::string precision = colText(stmt, 20);
    const std::string operatorType = colText(stmt, 21);
    const std::string nodeId = colText(stmt, 22);
    const std::string modelId = colText(stmt, 33);
    nlohmann::json source = {
        {"runtime", runtime},
        {"backend", backend},
        {"precision", precision},
        {"operatorType", operatorType},
        {"nodeId", nodeId},
        {"modelId", modelId},
    };
    nlohmann::json tags = parseJsonOr(colText(stmt, 31), nlohmann::json::array());
    nlohmann::json artifacts = parseJsonOr(colText(stmt, 32), nlohmann::json::array());
    nlohmann::json j = {
        {"id", colText(stmt, 0)},
        {"deploymentId", colText(stmt, 1)},
        {"pipelineId", colText(stmt, 2)},
        {"workerId", colText(stmt, 3)},
        {"kind", colText(stmt, 4)},
        {"severity", colText(stmt, 5)},
        {"label", colText(stmt, 6)},
        {"confidence", sqlite3_column_double(stmt, 7)},
        {"payload", parseJsonOr(colText(stmt, 8), nlohmann::json::object())},
        {"snapshotPath", snapshotPath},
        {"hasSnapshot", !snapshotPath.empty()},
        {"imageWidth", sqlite3_column_int(stmt, 10)},
        {"imageHeight", sqlite3_column_int(stmt, 11)},
        {"isHardExample", sqlite3_column_int(stmt, 12) != 0},
        {"feedback", colText(stmt, 13)},
        {"timestampMs", sqlite3_column_int64(stmt, 14)},
        {"schemaVersion", colText(stmt, 15)},
        {"eventType", colText(stmt, 16)},
        {"category", colText(stmt, 17)},
        {"sourceRuntime", runtime},
        {"sourceBackend", backend},
        {"sourcePrecision", precision},
        {"operatorType", operatorType},
        {"nodeId", nodeId},
        {"pipelineVersion", colText(stmt, 23)},
        {"frameId", sqlite3_column_int64(stmt, 24)},
        {"streamId", colText(stmt, 25)},
        {"groupKey", colText(stmt, 26)},
        {"subject", colText(stmt, 27)},
        {"objectCount", sqlite3_column_int(stmt, 28)},
        {"value", sqlite3_column_double(stmt, 29)},
        {"unit", colText(stmt, 30)},
        {"tags", tags},
        {"artifacts", artifacts},
        {"hasArtifacts", artifacts.is_array() && !artifacts.empty()},
        {"modelId", modelId},
        {"durationUs", sqlite3_column_int64(stmt, 34)},
        {"traceId", colText(stmt, 35)},
        {"notify", sqlite3_column_int(stmt, 36) != 0},
        {"source", source},
    };
    if (!includeSnapshotPath) j.erase("snapshotPath");
    return j;
}

nlohmann::json subscriptionRowJson(SqliteStmt& stmt, bool includeSecret,
                                   const framedag_auth::CredentialVault& vault)
{
    const std::string secretCipher = colText(stmt, 3);
    nlohmann::json j = {
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"url", colText(stmt, 2)},
        {"hasSecret", !secretCipher.empty()},
        {"enabled", sqlite3_column_int(stmt, 4) != 0},
        {"eventTypes", parseJsonOr(colText(stmt, 5), nlohmann::json::array())},
        {"categories", parseJsonOr(colText(stmt, 6), nlohmann::json::array())},
        {"minSeverity", colText(stmt, 7)},
        {"deploymentId", colText(stmt, 8)},
        {"headers", parseJsonOr(colText(stmt, 9), nlohmann::json::object())},
        {"timeoutMs", sqlite3_column_int(stmt, 10)},
        {"maxAttempts", sqlite3_column_int(stmt, 11)},
        {"createdAtMs", sqlite3_column_int64(stmt, 12)},
        {"updatedAtMs", sqlite3_column_int64(stmt, 13)},
    };
    if (includeSecret && !secretCipher.empty()) {
        std::string plain;
        if (vault.decrypt(secretCipher, plain)) {
            j["secret"] = plain;
        } else {
            spdlog::warn("Failed to decrypt webhook secret for subscription {}", colText(stmt, 0));
            j["secret"] = "";
        }
    }
    return j;
}

} // namespace

bool MetadataStore::insertEvent(const nlohmann::json& ev) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT OR REPLACE INTO events (id, deployment_id, pipeline_id, worker_id, kind, "
        "severity, label, confidence, payload_json, snapshot_path, image_width, image_height, "
        "is_hard_example, feedback, created_at_ms, schema_version, event_type, category, "
        "source_runtime, source_backend, source_precision, operator_type, node_id, "
        "pipeline_version, frame_id, stream_id, group_key, subject, object_count, value, unit, "
        "tags_json, artifacts_json, model_id, duration_us, trace_id, notify) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    const std::string kind = ev.value("kind", "custom");
    std::string eventType = ev.value("eventType", ev.value("event_type", ""));
    std::string category = ev.value("category", "");
    if (eventType.empty()) {
        eventType = framedag_core::canonicalEventTypeFromKind(kind, category);
    }
    if (category.empty()) category = framedag_core::inferEventCategory(eventType);
    const int64_t ts = ev.value<int64_t>("timestampMs", nowMs());
    const std::string payloadDump =
        ev.contains("payload") ? ev["payload"].dump() : ev.value("payloadJson", "{}");
    const std::string tagsDump =
        ev.contains("tags") ? ev["tags"].dump() : ev.value("tagsJson", "[]");
    const std::string artifactsDump =
        ev.contains("artifacts") ? ev["artifacts"].dump() : ev.value("artifactsJson", "[]");
    if (!bindParams(stmt, "insertEvent", ev.value("id", ""), ev.value("deploymentId", ""),
                    ev.value("pipelineId", ""), ev.value("workerId", ""), kind,
                    ev.value("severity", "warning"), ev.value("label", ""),
                    ev.value("confidence", 0.0), payloadDump, ev.value("snapshotPath", ""),
                    ev.value("imageWidth", 0), ev.value("imageHeight", 0),
                    ev.value("isHardExample", false) ? 1 : 0, ev.value("feedback", ""), ts,
                    ev.value("schemaVersion", "1.0"), eventType, category,
                    ev.value("sourceRuntime", ""), ev.value("sourceBackend", ""),
                    ev.value("sourcePrecision", ""), ev.value("operatorType", ""),
                    ev.value("nodeId", ""), ev.value("pipelineVersion", ""),
                    ev.value<int64_t>("frameId", 0), ev.value("streamId", ""),
                    ev.value("groupKey", ""), ev.value("subject", ""),
                    ev.value("objectCount", 0), ev.value("value", 0.0), ev.value("unit", ""),
                    tagsDump, artifactsDump, ev.value("modelId", ""),
                    ev.value<int64_t>("durationUs", 0), ev.value("traceId", ""),
                    ev.value("notify", true) ? 1 : 0)) {
        return false;
    }
    return stepDone(stmt, "insertEvent");
}

std::optional<nlohmann::json> MetadataStore::findEvent(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string sql = std::string("SELECT ") + kEventSelectCols +
                            " FROM events WHERE id=?;";
    auto stmt = prepareSql(sql);
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findEvent", id)) return std::nullopt;
    if (!stepRow(stmt, "findEvent")) return std::nullopt;
    return eventRowJson(stmt, true);
}

nlohmann::json MetadataStore::listEvents(const std::string& deploymentId,
                                         const std::string& kind,
                                         int limit) {
    EventQuery q;
    q.deploymentId = deploymentId;
    q.kind = kind;
    q.limit = limit;
    return listEvents(q, nullptr);
}

nlohmann::json MetadataStore::listEvents(const EventQuery& q, int* totalOut) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    std::string where;
    std::vector<SqlParam> binds;
    buildEventWhere(q, where, binds);

    if (totalOut) {
        *totalOut = 0;
        const std::string countSql = "SELECT COUNT(*) FROM events" + where + ";";
        auto cnt = prepareSql(countSql);
        if (cnt && bindSqlParams(cnt, binds, 1, "listEvents.count") &&
            stepRow(cnt, "listEvents.count")) {
            *totalOut = sqlite3_column_int(cnt, 0);
        }
    }

    const int limit = std::clamp(q.limit, 1, 5000);
    const int offset = std::max(0, q.offset);
    const bool asc = q.order == "asc" || q.order == "ASC";
    std::string sql = std::string("SELECT ") + kEventSelectCols + " FROM events" + where +
                      (asc ? " ORDER BY created_at_ms ASC" : " ORDER BY created_at_ms DESC") +
                      " LIMIT ? OFFSET ?;";
    auto stmt = prepareSql(sql);
    if (!stmt) return arr;
    if (!bindSqlParams(stmt, binds, 1, "listEvents") ||
        !stmt.bindInt(static_cast<int>(binds.size()) + 1, limit) ||
        !stmt.bindInt(static_cast<int>(binds.size()) + 2, offset)) {
        spdlog::error("MetadataStore[listEvents]: failed to bind query parameters");
        return arr;
    }
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back(eventRowJson(stmt, false));
    }
    rowsFinished(rc, stmt, "listEvents");
    return arr;
}

nlohmann::json MetadataStore::queryEventStats(const EventQuery& q, int64_t bucketMs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string where;
    std::vector<SqlParam> binds;
    buildEventWhere(q, where, binds);

    nlohmann::json out = {
        {"total", 0},
        {"confidence", {{"avg", 0.0}, {"min", 0.0}, {"max", 0.0}}},
        {"byEventType", nlohmann::json::array()},
        {"byCategory", nlohmann::json::array()},
        {"bySeverity", nlohmann::json::array()},
        {"byKind", nlohmann::json::array()},
        {"bySource", nlohmann::json::array()},
        {"byNode", nlohmann::json::array()},
        {"byLabel", nlohmann::json::array()},
        {"timeline", nlohmann::json::array()},
        {"bucketMs", bucketMs > 0 ? bucketMs : 60000},
    };

    {
        const std::string sql =
            "SELECT COUNT(*), COALESCE(AVG(confidence), 0), COALESCE(MIN(confidence), 0), "
            "COALESCE(MAX(confidence), 0) FROM events" + where + ";";
        auto stmt = prepareSql(sql);
        if (stmt && bindSqlParams(stmt, binds, 1, "queryEventStats.totals")) {
            const int rc = stmt.step();
            if (rc == SQLITE_ROW) {
                out["total"] = sqlite3_column_int64(stmt, 0);
                out["confidence"] = {
                    {"avg", sqlite3_column_double(stmt, 1)},
                    {"min", sqlite3_column_double(stmt, 2)},
                    {"max", sqlite3_column_double(stmt, 3)},
                };
            } else if (rc != SQLITE_DONE) {
                logStepError(stmt, rc, "queryEventStats.totals", "read step");
            }
        }
    }

    auto runGroup = [&](const char* selectSql, const char* groupBySql, int cols,
                        const std::function<nlohmann::json(SqliteStmt&)>& rowFn)
        -> nlohmann::json {
        nlohmann::json arr = nlohmann::json::array();
        const std::string sql = std::string("SELECT ") + selectSql + " FROM events" + where +
                                " GROUP BY " + groupBySql + " ORDER BY cnt DESC LIMIT 50;";
        auto stmt = prepareSql(sql);
        if (!stmt || !bindSqlParams(stmt, binds, 1, "queryEventStats.group")) return arr;
        (void)cols;
        int rc = SQLITE_OK;
        while ((rc = stmt.step()) == SQLITE_ROW) arr.push_back(rowFn(stmt));
        rowsFinished(rc, stmt, "queryEventStats.group");
        return arr;
    };

    out["byEventType"] = runGroup(
        "event_type, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "event_type", 3,
        [](SqliteStmt& s) {
            return nlohmann::json{{"eventType", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["byCategory"] = runGroup(
        "category, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "category", 3,
        [](SqliteStmt& s) {
            return nlohmann::json{{"category", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["bySeverity"] = runGroup(
        "severity, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "severity", 3,
        [](SqliteStmt& s) {
            return nlohmann::json{{"severity", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["byKind"] = runGroup(
        "kind, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "kind", 3,
        [](SqliteStmt& s) {
            return nlohmann::json{{"kind", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["bySource"] = runGroup(
        "source_runtime, source_backend, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)",
        "source_runtime, source_backend", 4, [](SqliteStmt& s) {
            return nlohmann::json{{"runtime", colText(s, 0)},
                                  {"backend", colText(s, 1)},
                                  {"count", sqlite3_column_int64(s, 2)},
                                  {"avgConfidence", sqlite3_column_double(s, 3)}};
        });
    out["byNode"] = runGroup(
        "node_id, operator_type, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0), "
        "COALESCE(AVG(duration_us), 0)",
        "node_id, operator_type", 5, [](SqliteStmt& s) {
            return nlohmann::json{{"nodeId", colText(s, 0)},
                                  {"operatorType", colText(s, 1)},
                                  {"count", sqlite3_column_int64(s, 2)},
                                  {"avgConfidence", sqlite3_column_double(s, 3)},
                                  {"avgDurationUs", sqlite3_column_double(s, 4)}};
        });
    out["byLabel"] = runGroup(
        "label, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "label", 3,
        [](SqliteStmt& s) {
            return nlohmann::json{{"label", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });

    // Timeline buckets
    {
        const int64_t bucket = bucketMs > 0 ? bucketMs : 60000;
        nlohmann::json arr = nlohmann::json::array();
        const std::string sql =
            "SELECT (created_at_ms / ?) * ? AS bucket_ms, COUNT(*) FROM events" + where +
            " GROUP BY bucket_ms ORDER BY bucket_ms ASC LIMIT 1000;";
        auto stmt = prepareSql(sql);
        if (stmt && bindParams(stmt, "queryEventStats.timeline", bucket, bucket) &&
            bindSqlParams(stmt, binds, 3, "queryEventStats.timeline")) {
            int rc = SQLITE_OK;
            while ((rc = stmt.step()) == SQLITE_ROW) {
                arr.push_back({{"bucketMs", sqlite3_column_int64(stmt, 0)},
                               {"count", sqlite3_column_int64(stmt, 1)}});
            }
            rowsFinished(rc, stmt, "queryEventStats.timeline");
        }
        out["timeline"] = std::move(arr);
    }
    return out;
}

bool MetadataStore::deleteEvent(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM events WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "deleteEvent", id)) return false;
    if (!stepDone(stmt, "deleteEvent")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateEventFeedback(const std::string& id,
                                        const std::string& feedback,
                                        bool markHardExample) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(markHardExample
                               ? "UPDATE events SET feedback=?, is_hard_example=1 WHERE id=?;"
                               : "UPDATE events SET feedback=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateEventFeedback", feedback, id)) return false;
    if (!stepDone(stmt, "updateEventFeedback")) return false;
    return sqlite3_changes(m_db) > 0;
}

// ---- Event notification subscriptions & deliveries ----

bool MetadataStore::insertEventSubscription(const nlohmann::json& sub) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string secret = sub.value("secret", "");
    std::string secretCipher;
    if (!secret.empty()) {
        auto encrypted = m_vault.encrypt(secret);
        if (!encrypted) {
            spdlog::error("Failed to encrypt webhook subscription secret; aborting insert");
            return false;
        }
        secretCipher = std::move(*encrypted);
    }
    auto stmt = prepareSql(
        "INSERT OR REPLACE INTO event_subscriptions (id, name, url, secret_cipher, enabled, "
        "event_types_json, categories_json, min_severity, deployment_id, headers_json, "
        "timeout_ms, max_attempts, created_at_ms, updated_at_ms) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    const int64_t ts = nowMs();
    const std::string eventTypesJson =
        sub.contains("eventTypes") ? sub["eventTypes"].dump() : sub.value("eventTypesJson", "[]");
    const std::string categoriesJson =
        sub.contains("categories") ? sub["categories"].dump() : sub.value("categoriesJson", "[]");
    const std::string headersJson =
        sub.contains("headers") ? sub["headers"].dump() : sub.value("headersJson", "{}");
    if (!bindParams(stmt, "insertEventSubscription",
                    sub.value("id", "sub_" + framedag_auth::randomHex(6)),
                    sub.value("name", "webhook"), sub.value("url", ""), secretCipher,
                    sub.value("enabled", true) ? 1 : 0, eventTypesJson, categoriesJson,
                    sub.value("minSeverity", "info"), sub.value("deploymentId", ""),
                    headersJson, std::max(100, sub.value("timeoutMs", 3000)),
                    std::max(1, sub.value("maxAttempts", 3)),
                    sub.value<int64_t>("createdAtMs", ts),
                    sub.value<int64_t>("updatedAtMs", ts))) {
        return false;
    }
    return stepDone(stmt, "insertEventSubscription");
}

std::optional<nlohmann::json> MetadataStore::findEventSubscription(const std::string& id,
                                                                   bool includeSecret) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, url, secret_cipher, enabled, event_types_json, categories_json, "
        "min_severity, deployment_id, headers_json, timeout_ms, max_attempts, created_at_ms, "
        "updated_at_ms FROM event_subscriptions WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findEventSubscription", id)) return std::nullopt;
    if (!stepRow(stmt, "findEventSubscription")) return std::nullopt;
    return subscriptionRowJson(stmt, includeSecret, m_vault);
}

nlohmann::json MetadataStore::listEventSubscriptions(bool includeSecret) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, url, secret_cipher, enabled, event_types_json, categories_json, "
        "min_severity, deployment_id, headers_json, timeout_ms, max_attempts, created_at_ms, "
        "updated_at_ms FROM event_subscriptions ORDER BY created_at_ms DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back(subscriptionRowJson(stmt, includeSecret, m_vault));
    }
    rowsFinished(rc, stmt, "listEventSubscriptions");
    return arr;
}

bool MetadataStore::updateEventSubscription(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string sql = "UPDATE event_subscriptions SET updated_at_ms=?";
    std::vector<SqlParam> binds;
    binds.push_back(intBind(nowMs()));
    auto addText = [&](const char* col, const std::string& val) {
        sql += ", ";
        sql += col;
        sql += "=?";
        binds.push_back(textBind(val));
    };
    if (patch.contains("name") && patch["name"].is_string()) addText("name", patch["name"].get<std::string>());
    if (patch.contains("url") && patch["url"].is_string()) addText("url", patch["url"].get<std::string>());
    if (patch.contains("secret") && patch["secret"].is_string()) {
        const std::string sec = patch["secret"].get<std::string>();
        if (sec.empty()) {
            addText("secret_cipher", "");
        } else {
            auto encrypted = m_vault.encrypt(sec);
            if (!encrypted) {
                spdlog::error("Failed to encrypt webhook secret update; aborting");
                return false;
            }
            addText("secret_cipher", *encrypted);
        }
    }
    if (patch.contains("enabled")) {
        sql += ", enabled=?";
        binds.push_back(intBind(patch["enabled"].is_boolean()
                                    ? (patch["enabled"].get<bool>() ? 1 : 0)
                                    : (patch["enabled"].is_number() ? (patch["enabled"].get<int64_t>() != 0 ? 1 : 0) : 1)));
    }
    if (patch.contains("eventTypes")) addText("event_types_json", patch["eventTypes"].dump());
    if (patch.contains("categories")) addText("categories_json", patch["categories"].dump());
    if (patch.contains("minSeverity") && patch["minSeverity"].is_string()) {
        addText("min_severity", patch["minSeverity"].get<std::string>());
    }
    if (patch.contains("deploymentId") && patch["deploymentId"].is_string()) {
        addText("deployment_id", patch["deploymentId"].get<std::string>());
    }
    if (patch.contains("headers") && patch["headers"].is_object()) {
        addText("headers_json", patch["headers"].dump());
    }
    if (patch.contains("timeoutMs") && patch["timeoutMs"].is_number_integer()) {
        sql += ", timeout_ms=?";
        binds.push_back(intBind(std::max(100, patch["timeoutMs"].get<int>())));
    }
    if (patch.contains("maxAttempts") && patch["maxAttempts"].is_number_integer()) {
        sql += ", max_attempts=?";
        binds.push_back(intBind(std::max(1, patch["maxAttempts"].get<int>())));
    }
    sql += " WHERE id=?;";
    binds.push_back(textBind(id));
    auto stmt = prepareSql(sql);
    if (!stmt) return false;
    if (!bindSqlParams(stmt, binds, 1, "updateEventSubscription")) return false;
    if (!stepDone(stmt, "updateEventSubscription")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::deleteEventSubscription(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM event_subscriptions WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "deleteEventSubscription", id)) return false;
    if (!stepDone(stmt, "deleteEventSubscription")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertEventDelivery(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT OR REPLACE INTO event_deliveries (id, event_id, endpoint_id, event_type, "
        "status, attempts, http_status, response_body, error, created_at_ms, delivered_at_ms) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "insertEventDelivery",
                    d.value("id", "dl_" + framedag_auth::randomHex(6)), d.value("eventId", ""),
                    d.value("endpointId", ""), d.value("eventType", ""),
                    d.value("status", "pending"), d.value("attempts", 0),
                    d.value("httpStatus", 0), d.value("responseBody", ""), d.value("error", ""),
                    d.value<int64_t>("createdAtMs", nowMs()),
                    d.value<int64_t>("deliveredAtMs", 0))) {
        return false;
    }
    return stepDone(stmt, "insertEventDelivery");
}

bool MetadataStore::updateEventDelivery(const std::string& id,
                                        const std::string& status,
                                        int attempts,
                                        int httpStatus,
                                        const std::string& responseBody,
                                        const std::string& error,
                                        int64_t deliveredAtMs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "UPDATE event_deliveries SET status=?, attempts=?, http_status=?, response_body=?, "
        "error=?, delivered_at_ms=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateEventDelivery", status, attempts, httpStatus, responseBody, error,
                    deliveredAtMs, id)) {
        return false;
    }
    if (!stepDone(stmt, "updateEventDelivery")) return false;
    return sqlite3_changes(m_db) > 0;
}

nlohmann::json MetadataStore::listEventDeliveries(const std::string& eventId,
                                                  const std::string& endpointId,
                                                  int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    std::string sql =
        "SELECT id, event_id, endpoint_id, event_type, status, attempts, http_status, "
        "response_body, error, created_at_ms, delivered_at_ms FROM event_deliveries WHERE 1=1";
    if (!eventId.empty()) sql += " AND event_id=?";
    if (!endpointId.empty()) sql += " AND endpoint_id=?";
    sql += " ORDER BY created_at_ms DESC LIMIT ?;";
    std::vector<SqlParam> binds;
    if (!eventId.empty()) binds.push_back(textBind(eventId));
    if (!endpointId.empty()) binds.push_back(textBind(endpointId));
    binds.push_back(intBind(std::clamp(limit, 1, 1000)));
    auto stmt = prepareSql(sql);
    if (!stmt || !bindSqlParams(stmt, binds, 1, "listEventDeliveries")) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"eventId", colText(stmt, 1)},
            {"endpointId", colText(stmt, 2)},
            {"eventType", colText(stmt, 3)},
            {"status", colText(stmt, 4)},
            {"attempts", sqlite3_column_int(stmt, 5)},
            {"httpStatus", sqlite3_column_int(stmt, 6)},
            {"responseBody", colText(stmt, 7)},
            {"error", colText(stmt, 8)},
            {"createdAtMs", sqlite3_column_int64(stmt, 9)},
            {"deliveredAtMs", sqlite3_column_int64(stmt, 10)},
        });
    }
    rowsFinished(rc, stmt, "listEventDeliveries");
    return arr;
}

bool MetadataStore::insertHardExample(const nlohmann::json& ex) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT OR REPLACE INTO hard_examples (id, event_id, pipeline_id, deployment_id, "
        "label, confidence, image_path, image_width, image_height, annotations_json, status, "
        "created_at_ms) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    const std::string annotationsJson =
        ex.contains("annotations") ? ex["annotations"].dump() : ex.value("annotationsJson", "{}");
    if (!bindParams(stmt, "insertHardExample",
                    ex.value("id", "hx_" + framedag_auth::randomHex(6)), ex.value("eventId", ""),
                    ex.value("pipelineId", ""), ex.value("deploymentId", ""),
                    ex.value("label", "unknown"), ex.value("confidence", 0.0),
                    ex.value("imagePath", ""), ex.value("imageWidth", 0),
                    ex.value("imageHeight", 0), annotationsJson, ex.value("status", "pending"),
                    ex.value<int64_t>("timestampMs", nowMs()))) {
        return false;
    }
    return stepDone(stmt, "insertHardExample");
}

std::optional<nlohmann::json> MetadataStore::findHardExample(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, event_id, pipeline_id, deployment_id, label, confidence, image_path, "
        "image_width, image_height, annotations_json, status, created_at_ms "
        "FROM hard_examples WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findHardExample", id)) return std::nullopt;
    if (!stepRow(stmt, "findHardExample")) return std::nullopt;
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"eventId", colText(stmt, 1)},
        {"pipelineId", colText(stmt, 2)},
        {"deploymentId", colText(stmt, 3)},
        {"label", colText(stmt, 4)},
        {"confidence", sqlite3_column_double(stmt, 5)},
        {"imagePath", colText(stmt, 6)},
        {"imageWidth", sqlite3_column_int(stmt, 7)},
        {"imageHeight", sqlite3_column_int(stmt, 8)},
        {"annotations", parseJsonOr(colText(stmt, 9), nlohmann::json::object())},
        {"status", colText(stmt, 10)},
        {"timestampMs", sqlite3_column_int64(stmt, 11)},
    };
}

nlohmann::json MetadataStore::listHardExamples(const std::string& status, int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    std::string sql =
        "SELECT id, event_id, pipeline_id, deployment_id, label, confidence, image_path, "
        "image_width, image_height, annotations_json, status, created_at_ms "
        "FROM hard_examples WHERE 1=1";
    if (!status.empty()) sql += " AND status=?";
    sql += " ORDER BY created_at_ms DESC LIMIT ?;";
    std::vector<SqlParam> binds;
    if (!status.empty()) binds.push_back(textBind(status));
    binds.push_back(intBind(limit));
    auto stmt = prepareSql(sql);
    if (!stmt || !bindSqlParams(stmt, binds, 1, "listHardExamples")) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"eventId", colText(stmt, 1)},
            {"pipelineId", colText(stmt, 2)},
            {"deploymentId", colText(stmt, 3)},
            {"label", colText(stmt, 4)},
            {"confidence", sqlite3_column_double(stmt, 5)},
            {"imageWidth", sqlite3_column_int(stmt, 7)},
            {"imageHeight", sqlite3_column_int(stmt, 8)},
            {"annotations", parseJsonOr(colText(stmt, 9), nlohmann::json::object())},
            {"status", colText(stmt, 10)},
            {"timestampMs", sqlite3_column_int64(stmt, 11)},
        });
    }
    rowsFinished(rc, stmt, "listHardExamples");
    return arr;
}

bool MetadataStore::updateHardExampleStatus(const std::string& id, const std::string& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE hard_examples SET status=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateHardExampleStatus", status, id)) return false;
    if (!stepDone(stmt, "updateHardExampleStatus")) return false;
    return sqlite3_changes(m_db) > 0;
}


} // namespace framedag_cp
