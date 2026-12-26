// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <utility>

namespace framedag_cp {

using namespace store_detail;

void MetadataStore::seedDemoPipelinesIfEmpty() {
    auto cnt = prepareSql("SELECT COUNT(*) FROM pipelines;");
    if (!cnt) return;
    const int rc = cnt.step();
    if (rc != SQLITE_ROW) {
        if (rc != SQLITE_DONE) logStepError(cnt, rc, "seedDemoPipelines.count", "read step");
        return;
    }
    if (sqlite3_column_int(cnt, 0) > 0) return;

    const int64_t ts = nowMs();

    nlohmann::json demo1 = {
        {"id", "industrial-defect-demo"},
        {"name", "Production Line Contour Defect Detection + Tracking + Zone Intrusion"},
        {"execution_mode", "realtime_stream"},
        {"queue_capacity", 4},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"},
              {"type", "source.test_pattern"},
              {"inputs", {{"width", 640}, {"height", 360}, {"target_fps", 15}}}},
             {{"id", "prep"},
              {"type", "cv.preprocess"},
              {"inputs", {{"blur_kernel", 3}}}},
             {{"id", "contour"},
              {"type", "cv.threshold_contour"},
              {"inputs", {{"threshold", 150}, {"min_area", 400}, {"label", "part"}}}},
             {{"id", "track"},
              {"type", "track.bytetrack"},
              {"inputs", {{"track_thresh", 0.4}, {"match_iou", 0.25}, {"max_lost", 15}}}},
             {{"id", "zone"},
              {"type", "rule.polygon_zone"},
              {"inputs",
               {{"debounce_ms", 2000},
                {"zones",
                 nlohmann::json::array({{{"name", "Alert Detection Zone"},
                                         {"points",
                                          nlohmann::json::array(
                                              {{160, 72}, {500, 72}, {500, 306}, {160, 306}})}}})}}}},
             {{"id", "measure"},
              {"type", "cv.geometry_measure"},
              {"inputs", {{"mm_per_pixel", 0.25}, {"min_width_mm", 5.0}, {"max_width_mm", 90.0}}}},
             {{"id", "hard"},
              {"type", "sink.hard_example"},
              {"inputs", {{"min_conf", 0.2}, {"max_conf", 0.95}, {"max_per_min", 15}}}},
             {{"id", "preview"}, {"type", "sink.whip_preview"}, {"inputs", {}}},
         })},
        {"edges",
         nlohmann::json::array({
             {{"from", "src"}, {"to", "prep"}},
             {{"from", "prep"}, {"to", "contour"}},
             {{"from", "contour"}, {"to", "track"}},
             {{"from", "track"}, {"to", "zone"}},
             {{"from", "zone"}, {"to", "measure"}},
             {{"from", "measure"}, {"to", "hard"}},
             {{"from", "hard"}, {"to", "preview"}},
         })},
    };

    nlohmann::json demo2 = {
        {"id", "python-sandbox-demo"},
        {"name", "Hybrid CV + Python SHM Edge Defect Operator"},
        {"execution_mode", "realtime_stream"},
        {"queue_capacity", 4},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"},
              {"type", "source.test_pattern"},
              {"inputs", {{"width", 640}, {"height", 360}, {"target_fps", 10}}}},
             {{"id", "prep"},
              {"type", "cv.preprocess"},
              {"inputs", {{"blur_kernel", 3}}}},
             {{"id", "py_edge"},
              {"type", "python.sandbox_op"},
              {"inputs",
               {{"operator", "edge_defect_py"},
                {"edge_threshold", 40},
                {"min_area", 300},
                {"timeout_ms", 2000}}}},
             {{"id", "preview"}, {"type", "sink.whip_preview"}, {"inputs", {}}},
         })},
        {"edges",
         nlohmann::json::array({
             {{"from", "src"}, {"to", "prep"}},
             {{"from", "prep"}, {"to", "py_edge"}},
             {{"from", "py_edge"}, {"to", "preview"}},
         })},
    };

    auto seedOne = [&](const std::string& id, const std::string& name, const std::string& desc,
                       const nlohmann::json& dag) {
        const std::string dagStr = dag.dump();
        auto s = prepareSql(
            "INSERT INTO pipelines (id, name, description, current_version, dag_json, "
            "created_at, updated_at) VALUES (?, ?, ?, 1, ?, ?, ?);");
        if (!s || !bindParams(s, "seed.pipelines", id, name, desc, dagStr, ts, ts) ||
            !stepDone(s, "seed.pipelines")) {
            return;
        }
        auto sv = prepareSql(
            "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, "
            "created_at) VALUES (?, ?, 1, ?, 'seed', ?);");
        if (!sv || !bindParams(sv, "seed.pipeline_versions", "pv_" + framedag_auth::randomHex(6),
                               id, dagStr, ts) ||
            !stepDone(sv, "seed.pipeline_versions")) {
            return;
        }
    };

    seedOne("industrial-defect-demo", "Production Line Contour Defect Detection + Tracking + Zone Intrusion",
            "OpenCV contour detection -> ByteTrack multi-object tracking -> ROI intrusion -> geometric dimension measurement -> hard-example loop",
            demo1);
    seedOne("python-sandbox-demo", "Hybrid CV + Python SHM Edge Defect Operator",
            "C++ OpenCV preprocess + standalone Python sandbox shared-memory edge defect operator (with crash auto-restart)", demo2);
}


bool MetadataStore::insertPipeline(const nlohmann::json& p, const std::string& note) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = p.value("id", "");
    const std::string dagStr = p.contains("dag") ? p["dag"].dump() : p.value("dagJson", "{}");
    const int64_t ts = nowMs();

    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    {
        auto ins = prepareSql(
            "INSERT INTO pipelines (id, name, description, current_version, dag_json, "
            "created_at, updated_at) VALUES (?, ?, ?, 1, ?, ?, ?);");
        if (!ins || !bindParams(ins, "insertPipeline", id, p.value("name", id),
                                p.value("description", ""), dagStr, ts, ts) ||
            !stepDone(ins, "insertPipeline")) {
            return false;
        }
    }
    {
        auto ver = prepareSql(
            "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, "
            "created_at) VALUES (?, ?, 1, ?, ?, ?);");
        if (!ver || !bindParams(ver, "insertPipeline.version", "pv_" + framedag_auth::randomHex(6),
                                id, dagStr, note, ts) ||
            !stepDone(ver, "insertPipeline.version")) {
            return false;
        }
    }
    return tx.commit();
}

bool MetadataStore::updatePipeline(const std::string& id,
                                   const std::string& name,
                                   const std::string& description,
                                   const std::string& dagJson,
                                   const std::string& note) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    int curVer = 0;
    {
        auto s = prepareSql("SELECT current_version FROM pipelines WHERE id=?;");
        if (!s || !bindParams(s, "updatePipeline.select", id) ||
            !stepRow(s, "updatePipeline.select")) {
            return false;
        }
        curVer = sqlite3_column_int(s, 0);
    }
    const int nextVer = curVer + 1;
    const int64_t ts = nowMs();

    {
        auto upd = prepareSql(
            "UPDATE pipelines SET name=?, description=?, current_version=?, "
            "dag_json=?, updated_at=? WHERE id=?;");
        if (!upd || !bindParams(upd, "updatePipeline.update", name, description, nextVer, dagJson,
                                ts, id) ||
            !stepDone(upd, "updatePipeline.update")) {
            return false;
        }
    }
    {
        auto ver = prepareSql(
            "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, "
            "created_at) VALUES (?, ?, ?, ?, ?, ?);");
        if (!ver || !bindParams(ver, "updatePipeline.version", "pv_" + framedag_auth::randomHex(6),
                                id, nextVer, dagJson, note, ts) ||
            !stepDone(ver, "updatePipeline.version")) {
            return false;
        }
    }
    return tx.commit();
}

std::optional<nlohmann::json> MetadataStore::findPipeline(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, description, current_version, dag_json, created_at, "
        "updated_at FROM pipelines WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findPipeline", id)) return std::nullopt;
    if (!stepRow(stmt, "findPipeline")) return std::nullopt;
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"description", colText(stmt, 2)},
        {"version", sqlite3_column_int(stmt, 3)},
        {"dag", parseJsonOr(colText(stmt, 4), nlohmann::json::object())},
        {"createdAt", sqlite3_column_int64(stmt, 5)},
        {"updatedAt", sqlite3_column_int64(stmt, 6)},
    };
}

nlohmann::json MetadataStore::listPipelines() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, description, current_version, dag_json, created_at, updated_at "
        "FROM pipelines ORDER BY updated_at DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        const std::string dagStr = colText(stmt, 4);
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"name", colText(stmt, 1)},
            {"description", colText(stmt, 2)},
            {"version", sqlite3_column_int(stmt, 3)},
            {"dag", parseJsonOr(dagStr, nlohmann::json::object())},
            {"createdAt", sqlite3_column_int64(stmt, 5)},
            {"updatedAt", sqlite3_column_int64(stmt, 6)},
        });
    }
    rowsFinished(rc, stmt, "listPipelines");
    return arr;
}

nlohmann::json MetadataStore::listPipelineVersions(const std::string& pipelineId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, pipeline_id, version, dag_json, note, created_at FROM pipeline_versions "
        "WHERE pipeline_id=? ORDER BY version DESC;");
    if (!stmt || !bindParams(stmt, "listPipelineVersions", pipelineId)) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"pipelineId", colText(stmt, 1)},
            {"version", sqlite3_column_int(stmt, 2)},
            {"dag", parseJsonOr(colText(stmt, 3), nlohmann::json::object())},
            {"note", colText(stmt, 4)},
            {"createdAt", sqlite3_column_int64(stmt, 5)},
        });
    }
    rowsFinished(rc, stmt, "listPipelineVersions");
    return arr;
}

std::optional<nlohmann::json> MetadataStore::findPipelineVersion(
    const std::string& pipelineId,
    const std::string& versionId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, pipeline_id, version, dag_json, note, created_at FROM pipeline_versions "
        "WHERE pipeline_id=? AND (id=? OR CAST(version AS TEXT)=?);");
    if (!stmt || !bindParams(stmt, "findPipelineVersion", pipelineId, versionId, versionId) ||
        !stepRow(stmt, "findPipelineVersion")) {
        return std::nullopt;
    }
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"pipelineId", colText(stmt, 1)},
        {"version", sqlite3_column_int(stmt, 2)},
        {"dag", parseJsonOr(colText(stmt, 3), nlohmann::json::object())},
        {"note", colText(stmt, 4)},
        {"createdAt", sqlite3_column_int64(stmt, 5)},
    };
}

bool MetadataStore::deletePipeline(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    {
        auto delVer = prepareSql("DELETE FROM pipeline_versions WHERE pipeline_id=?;");
        if (!delVer || !bindParams(delVer, "deletePipeline.versions", id) ||
            !stepDone(delVer, "deletePipeline.versions")) {
            return false;
        }
    }
    auto del = prepareSql("DELETE FROM pipelines WHERE id=?;");
    if (!del || !bindParams(del, "deletePipeline", id) || !stepDone(del, "deletePipeline")) {
        return false;
    }
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::insertDeployment(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    const std::string dagStr = d.contains("dag") ? d["dag"].dump() : d.value("dagJson", "{}");
    auto stmt = prepareSql(
        "INSERT INTO deployments (id, name, pipeline_id, worker_id, status, dag_json, "
        "stream_id, policy_id, activation_state, activation_reason, manual_override_json, "
        "created_at, updated_at, inputs_json, pipeline_version_id) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    const std::string inputsJson =
        d.contains("inputs") && d["inputs"].is_array() ? d["inputs"].dump() : "[]";
    if (!bindParams(stmt, "insertDeployment", d.value("id", ""), d.value("name", ""),
                    d.value("pipelineId", ""), d.value("workerId", ""),
                    d.value("status", "stopped"), dagStr, d.value("streamId", ""),
                    d.value("policyId", ""), d.value("activationState", "ACTIVE"),
                    d.value("activationReason", "always_active"),
                    d.value("manualOverride", nlohmann::json::object()).dump(), ts, ts,
                    inputsJson, d.value("pipelineVersionId", ""))) {
        return false;
    }
    return stepDone(stmt, "insertDeployment");
}

bool MetadataStore::updateDeploymentStatus(const std::string& id, const std::string& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE deployments SET status=?, updated_at=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateDeploymentStatus", status, nowMs(), id)) return false;
    if (!stepDone(stmt, "updateDeploymentStatus")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentDag(const std::string& id, const std::string& dagJson) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE deployments SET dag_json=?, updated_at=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateDeploymentDag", dagJson, nowMs(), id)) return false;
    if (!stepDone(stmt, "updateDeploymentDag")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentPolicy(const std::string& id,
                                           const std::string& policyId,
                                           const std::string& streamId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool hasStream = !streamId.empty();
    auto stmt = prepareSql(hasStream
                               ? "UPDATE deployments SET policy_id=?, stream_id=?, updated_at=? WHERE id=?;"
                               : "UPDATE deployments SET policy_id=?, updated_at=? WHERE id=?;");
    if (!stmt) return false;
    const int64_t ts = nowMs();
    const bool bound = hasStream ? bindParams(stmt, "updateDeploymentPolicy", policyId, streamId,
                                              ts, id)
                                 : bindParams(stmt, "updateDeploymentPolicy", policyId, ts, id);
    if (!bound || !stepDone(stmt, "updateDeploymentPolicy")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentOverride(const std::string& id,
                                             const nlohmann::json& overrideJson) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE deployments SET manual_override_json=?, updated_at=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateDeploymentOverride", overrideJson.dump(), nowMs(), id)) {
        return false;
    }
    if (!stepDone(stmt, "updateDeploymentOverride")) return false;
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentActivation(const std::string& id,
                                               const std::string& state,
                                               const std::string& reason) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "UPDATE deployments SET activation_state=?, activation_reason=?, updated_at=? WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "updateDeploymentActivation", state, reason, nowMs(), id)) return false;
    if (!stepDone(stmt, "updateDeploymentActivation")) return false;
    return sqlite3_changes(m_db) > 0;
}

std::optional<nlohmann::json> MetadataStore::findDeployment(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, pipeline_id, worker_id, status, dag_json, stream_id, "
        "policy_id, activation_state, activation_reason, manual_override_json, "
        "created_at, updated_at, inputs_json, pipeline_version_id FROM deployments WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findDeployment", id)) return std::nullopt;
    if (!stepRow(stmt, "findDeployment")) return std::nullopt;
    const std::string streamId = colText(stmt, 6);
    nlohmann::json inputs = parseJsonOr(colText(stmt, 13), nlohmann::json::array());
    if ((!inputs.is_array() || inputs.empty()) && !streamId.empty()) {
        inputs = nlohmann::json::array({{{"name", "frame"}, {"streamId", streamId}}});
    }
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"pipelineId", colText(stmt, 2)},
        {"workerId", colText(stmt, 3)},
        {"status", colText(stmt, 4)},
        {"dag", parseJsonOr(colText(stmt, 5), nlohmann::json::object())},
        {"streamId", streamId},
        {"inputs", std::move(inputs)},
        {"policyId", colText(stmt, 7)},
        {"activationState", colText(stmt, 8)},
        {"activationReason", colText(stmt, 9)},
        {"manualOverride", parseJsonOr(colText(stmt, 10), nlohmann::json::object())},
        {"createdAt", sqlite3_column_int64(stmt, 11)},
        {"updatedAt", sqlite3_column_int64(stmt, 12)},
        {"pipelineVersionId", colText(stmt, 14)},
    };
}

nlohmann::json MetadataStore::listDeployments() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, pipeline_id, worker_id, status, dag_json, stream_id, policy_id, "
        "activation_state, activation_reason, manual_override_json, created_at, updated_at, "
        "inputs_json, pipeline_version_id FROM deployments ORDER BY updated_at DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        const std::string streamId = colText(stmt, 6);
        nlohmann::json inputs = parseJsonOr(colText(stmt, 13), nlohmann::json::array());
        if ((!inputs.is_array() || inputs.empty()) && !streamId.empty()) {
            inputs = nlohmann::json::array({{{"name", "frame"}, {"streamId", streamId}}});
        }
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"name", colText(stmt, 1)},
            {"pipelineId", colText(stmt, 2)},
            {"workerId", colText(stmt, 3)},
            {"status", colText(stmt, 4)},
            {"dag", parseJsonOr(colText(stmt, 5), nlohmann::json::object())},
            {"streamId", streamId},
            {"inputs", std::move(inputs)},
            {"policyId", colText(stmt, 7)},
            {"activationState", colText(stmt, 8)},
            {"activationReason", colText(stmt, 9)},
            {"manualOverride", parseJsonOr(colText(stmt, 10), nlohmann::json::object())},
            {"createdAt", sqlite3_column_int64(stmt, 11)},
            {"updatedAt", sqlite3_column_int64(stmt, 12)},
            {"pipelineVersionId", colText(stmt, 14)},
        });
    }
    rowsFinished(rc, stmt, "listDeployments");
    return arr;
}

bool MetadataStore::deleteDeployment(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM deployments WHERE id=?;");
    if (!stmt) return false;
    if (!bindParams(stmt, "deleteDeployment", id)) return false;
    if (!stepDone(stmt, "deleteDeployment")) return false;
    return sqlite3_changes(m_db) > 0;
}


} // namespace framedag_cp
