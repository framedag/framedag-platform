// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <utility>

#include "Crypto.h"

namespace framedag_cp {

using namespace store_detail;

bool MetadataStore::insertModel(const nlohmann::json& m) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = m.value("id", "");
    const std::string name = m.value("name", "");
    std::string familyId = m.value("familyId", m.value("family_id", ""));
    if (familyId.empty()) familyId = name.empty() ? id : name;
    const int versionSeq =
        m.contains("versionSeq") ? m.value("versionSeq", 1) : 1;
    const std::string stage = m.value("stage", "production");
    const std::string parentModelId =
        m.value("parentModelId", m.value("parent_model_id", ""));
    const std::string trainingJobId =
        m.value("trainingJobId", m.value("training_job_id", ""));
    const std::string datasetId = m.value("datasetId", m.value("dataset_id", ""));
    const std::string datasetVersionId =
        m.value("datasetVersionId", m.value("dataset_version_id", ""));
    const std::string packId = m.value("packId", m.value("pack_id", ""));
    const std::string recipeId = m.value("recipeId", m.value("recipe_id", ""));
    const auto artifacts = m.contains("artifacts") && m["artifacts"].is_array()
                               ? m["artifacts"]
                               : nlohmann::json::array();
    const auto preprocessContract =
        m.contains("preprocessContract") && m["preprocessContract"].is_object()
            ? m["preprocessContract"]
            : nlohmann::json::object();
    auto stmt = prepareSql(
        "INSERT INTO models (id, name, version, task, framework, file_path, sha256, "
        "size_bytes, input_shape_json, output_shape_json, labels_json, runtime, device, "
        "precision, backend_options_json, cache_key, created_at, family_id, version_seq, "
        "stage, parent_model_id, training_job_id, dataset_id, dataset_version_id, "
        "pack_id, recipe_id, artifacts_json, preprocess_contract_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
        "?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "insertModel", id, name,
                    m.value("version", "v1"), m.value("task", "detect"),
                    m.value("framework", "onnx"), m.value("filePath", ""),
                    m.value("sha256", ""), m.value<int64_t>("sizeBytes", 0),
                    m.value("inputShapes", nlohmann::json::array()).dump(),
                    m.value("outputShapes", nlohmann::json::array()).dump(),
                    m.value("labels", nlohmann::json::array()).dump(),
                    m.value("runtime", "onnxruntime"), m.value("device", "cpu"),
                    m.value("precision", "fp32"),
                    m.value("backendOptions", nlohmann::json::object()).dump(),
                    m.value("cacheKey", ""), m.value<int64_t>("createdAt", nowMs()),
                    familyId, versionSeq, stage, parentModelId, trainingJobId, datasetId,
                    datasetVersionId, packId, recipeId, artifacts.dump(),
                    preprocessContract.dump())) {
        return false;
    }
    return stepDone(stmt, "insertModel");
}

int MetadataStore::nextModelVersionSeq(const std::string& familyId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT COALESCE(MAX(version_seq), 0) FROM models "
        "WHERE family_id=? OR (family_id='' AND name=?);");
    if (!stmt || !bindParams(stmt, "nextModelVersionSeq", familyId, familyId) ||
        !stepRow(stmt, "nextModelVersionSeq")) {
        return 1;
    }
    return sqlite3_column_int(stmt, 0) + 1;
}

bool MetadataStore::setModelStage(const std::string& id, const std::string& stage) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string familyId;
    std::string name;
    {
        auto sel = prepareSql(
            "SELECT family_id, name FROM models WHERE id=?;");
        if (!sel || !bindParams(sel, "setModelStage.select", id) ||
            !stepRow(sel, "setModelStage.select")) {
            return false;
        }
        familyId = colText(sel, 0);
        name = colText(sel, 1);
        if (familyId.empty()) familyId = name.empty() ? id : name;
    }
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    if (stage == "production") {
        auto demote = prepareSql(
            "UPDATE models SET stage='validated' WHERE id<>? AND stage='production' "
            "AND (family_id=? OR (family_id='' AND name=?));");
        if (!demote || !bindParams(demote, "setModelStage.demote", id, familyId, name) ||
            !stepDone(demote, "setModelStage.demote")) {
            return false;
        }
    }
    auto upd = prepareSql(
        "UPDATE models SET stage=?, family_id=CASE WHEN family_id='' THEN ? ELSE family_id END "
        "WHERE id=?;");
    if (!upd || !bindParams(upd, "setModelStage.update", stage, familyId, id) ||
        !stepDone(upd, "setModelStage.update")) {
        return false;
    }
    return tx.commit();
}

std::optional<nlohmann::json> MetadataStore::findModel(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, version, task, framework, file_path, sha256, size_bytes, "
        "input_shape_json, output_shape_json, labels_json, runtime, device, "
        "precision, backend_options_json, cache_key, created_at, family_id, version_seq, "
        "stage, parent_model_id, training_job_id, dataset_id, dataset_version_id, "
        "pack_id, recipe_id, artifacts_json, preprocess_contract_json FROM models "
        "WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findModel", id)) return std::nullopt;
    if (!stepRow(stmt, "findModel")) return std::nullopt;

    nlohmann::json bms = nlohmann::json::array();
    auto bs = prepareSql(
        "SELECT id, backend, worker_id, fps, p50_ms, p95_ms, p99_ms, input_width, "
        "input_height, created_at FROM model_benchmarks WHERE model_id=? "
        "ORDER BY created_at DESC LIMIT 10;");
    if (bs && bindParams(bs, "findModel.benchmarks", id)) {
        int rc = SQLITE_OK;
        while ((rc = bs.step()) == SQLITE_ROW) {
            bms.push_back({
                {"id", colText(bs, 0)},
                {"backend", colText(bs, 1)},
                {"workerId", colText(bs, 2)},
                {"fps", sqlite3_column_double(bs, 3)},
                {"p50Ms", sqlite3_column_double(bs, 4)},
                {"p95Ms", sqlite3_column_double(bs, 5)},
                {"p99Ms", sqlite3_column_double(bs, 6)},
                {"inputWidth", sqlite3_column_int(bs, 7)},
                {"inputHeight", sqlite3_column_int(bs, 8)},
                {"createdAt", sqlite3_column_int64(bs, 9)},
            });
        }
        rowsFinished(rc, bs, "findModel.benchmarks");
    }
    const std::string name = colText(stmt, 1);
    const std::string modelId = colText(stmt, 0);
    std::string familyId = colText(stmt, 17);
    if (familyId.empty()) familyId = name.empty() ? modelId : name;
    std::string stage = colText(stmt, 19);
    if (stage.empty()) stage = "production";
    return nlohmann::json{
        {"id", modelId},
        {"name", name},
        {"version", colText(stmt, 2)},
        {"task", colText(stmt, 3)},
        {"framework", colText(stmt, 4)},
        {"filePath", colText(stmt, 5)},
        {"sha256", colText(stmt, 6)},
        {"sizeBytes", sqlite3_column_int64(stmt, 7)},
        {"inputShapes", parseJsonOr(colText(stmt, 8), nlohmann::json::array())},
        {"outputShapes", parseJsonOr(colText(stmt, 9), nlohmann::json::array())},
        {"labels", parseJsonOr(colText(stmt, 10), nlohmann::json::array())},
        {"runtime", colText(stmt, 11)},
        {"device", colText(stmt, 12)},
        {"precision", colText(stmt, 13)},
        {"backendOptions", parseJsonOr(colText(stmt, 14), nlohmann::json::object())},
        {"cacheKey", colText(stmt, 15)},
        {"createdAt", sqlite3_column_int64(stmt, 16)},
        {"familyId", familyId},
        {"versionSeq", sqlite3_column_int(stmt, 18)},
        {"stage", stage},
        {"parentModelId", colText(stmt, 20)},
        {"trainingJobId", colText(stmt, 21)},
        {"datasetId", colText(stmt, 22)},
        {"datasetVersionId", colText(stmt, 23)},
        {"packId", colText(stmt, 24)},
        {"recipeId", colText(stmt, 25)},
        {"artifacts", parseJsonOr(colText(stmt, 26), nlohmann::json::array())},
        {"preprocessContract", parseJsonOr(colText(stmt, 27), nlohmann::json::object())},
        {"benchmarks", std::move(bms)},
    };
}

nlohmann::json MetadataStore::listModels() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();

    std::unordered_map<std::string, nlohmann::json> benchmarksByModel;
    {
        auto bs = prepareSql(
            "SELECT model_id, id, backend, worker_id, fps, p50_ms, p95_ms, p99_ms, "
            "input_width, input_height, created_at FROM model_benchmarks "
            "ORDER BY model_id ASC, created_at DESC;");
        if (bs) {
            int rc = SQLITE_OK;
            while ((rc = bs.step()) == SQLITE_ROW) {
                const std::string mid = colText(bs, 0);
                auto& bucket = benchmarksByModel[mid];
                if (!bucket.is_array()) bucket = nlohmann::json::array();
                if (bucket.size() >= 10) continue;
                bucket.push_back({
                    {"id", colText(bs, 1)},
                    {"backend", colText(bs, 2)},
                    {"workerId", colText(bs, 3)},
                    {"fps", sqlite3_column_double(bs, 4)},
                    {"p50Ms", sqlite3_column_double(bs, 5)},
                    {"p95Ms", sqlite3_column_double(bs, 6)},
                    {"p99Ms", sqlite3_column_double(bs, 7)},
                    {"inputWidth", sqlite3_column_int(bs, 8)},
                    {"inputHeight", sqlite3_column_int(bs, 9)},
                    {"createdAt", sqlite3_column_int64(bs, 10)},
                });
            }
            rowsFinished(rc, bs, "listModels.benchmarks");
        }
    }

    auto stmt = prepareSql(
        "SELECT id, name, version, task, framework, file_path, sha256, size_bytes, "
        "input_shape_json, output_shape_json, labels_json, runtime, device, "
        "precision, backend_options_json, cache_key, created_at, family_id, version_seq, "
        "stage, parent_model_id, training_job_id, dataset_id, dataset_version_id, "
        "pack_id, recipe_id, artifacts_json, preprocess_contract_json "
        "FROM models ORDER BY created_at DESC;");
    if (!stmt) return arr;
    int stmtRc = SQLITE_OK;
    while ((stmtRc = stmt.step()) == SQLITE_ROW) {
        const std::string id = colText(stmt, 0);
        const std::string name = colText(stmt, 1);
        std::string familyId = colText(stmt, 17);
        if (familyId.empty()) familyId = name.empty() ? id : name;
        std::string stage = colText(stmt, 19);
        if (stage.empty()) stage = "production";
        auto bit = benchmarksByModel.find(id);
        nlohmann::json bms =
            bit == benchmarksByModel.end() ? nlohmann::json::array() : bit->second;
        arr.push_back({
            {"id", id},
            {"name", name},
            {"version", colText(stmt, 2)},
            {"task", colText(stmt, 3)},
            {"framework", colText(stmt, 4)},
            {"filePath", colText(stmt, 5)},
            {"sha256", colText(stmt, 6)},
            {"sizeBytes", sqlite3_column_int64(stmt, 7)},
            {"inputShapes", parseJsonOr(colText(stmt, 8), nlohmann::json::array())},
            {"outputShapes", parseJsonOr(colText(stmt, 9), nlohmann::json::array())},
            {"labels", parseJsonOr(colText(stmt, 10), nlohmann::json::array())},
            {"runtime", colText(stmt, 11)},
            {"device", colText(stmt, 12)},
            {"precision", colText(stmt, 13)},
            {"backendOptions", parseJsonOr(colText(stmt, 14), nlohmann::json::object())},
            {"cacheKey", colText(stmt, 15)},
            {"createdAt", sqlite3_column_int64(stmt, 16)},
            {"familyId", familyId},
            {"versionSeq", sqlite3_column_int(stmt, 18)},
            {"stage", stage},
            {"parentModelId", colText(stmt, 20)},
            {"trainingJobId", colText(stmt, 21)},
            {"datasetId", colText(stmt, 22)},
            {"datasetVersionId", colText(stmt, 23)},
            {"packId", colText(stmt, 24)},
            {"recipeId", colText(stmt, 25)},
            {"artifacts", parseJsonOr(colText(stmt, 26), nlohmann::json::array())},
            {"preprocessContract", parseJsonOr(colText(stmt, 27), nlohmann::json::object())},
            {"benchmarks", std::move(bms)},
        });
    }
    rowsFinished(stmtRc, stmt, "listModels");
    return arr;
}

bool MetadataStore::deleteModel(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    {
        auto delBench = prepareSql("DELETE FROM model_benchmarks WHERE model_id=?;");
        if (!delBench || !bindParams(delBench, "deleteModel.benchmarks", id) ||
            !stepDone(delBench, "deleteModel.benchmarks")) {
            return false;
        }
    }
    auto delModel = prepareSql("DELETE FROM models WHERE id=?;");
    if (!delModel || !bindParams(delModel, "deleteModel", id) ||
        !stepDone(delModel, "deleteModel")) {
        return false;
    }
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::insertModelBenchmark(const nlohmann::json& b) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO model_benchmarks (id, model_id, backend, worker_id, fps, p50_ms, p95_ms, "
        "p99_ms, input_width, input_height, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "insertModelBenchmark",
                    b.value("id", "bm_" + framedag_auth::randomHex(6)),
                    b.value("modelId", ""), b.value("backend", "cpu"), b.value("workerId", ""),
                    b.value("fps", 0.0), b.value("p50Ms", 0.0), b.value("p95Ms", 0.0),
                    b.value("p99Ms", 0.0), b.value("inputWidth", 640),
                    b.value("inputHeight", 640), b.value<int64_t>("createdAt", nowMs()))) {
        return false;
    }
    return stepDone(stmt, "insertModelBenchmark");
}

nlohmann::json MetadataStore::listModelBenchmarks(const std::string& modelId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, model_id, backend, worker_id, fps, p50_ms, p95_ms, p99_ms, input_width, "
        "input_height, created_at FROM model_benchmarks WHERE model_id=? ORDER BY created_at DESC;");
    if (!stmt) return arr;
    if (!bindParams(stmt, "listModelBenchmarks", modelId)) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"modelId", colText(stmt, 1)},
            {"backend", colText(stmt, 2)},
            {"workerId", colText(stmt, 3)},
            {"fps", sqlite3_column_double(stmt, 4)},
            {"p50Ms", sqlite3_column_double(stmt, 5)},
            {"p95Ms", sqlite3_column_double(stmt, 6)},
            {"p99Ms", sqlite3_column_double(stmt, 7)},
            {"inputWidth", sqlite3_column_int(stmt, 8)},
            {"inputHeight", sqlite3_column_int(stmt, 9)},
            {"createdAt", sqlite3_column_int64(stmt, 10)},
        });
    }
    rowsFinished(rc, stmt, "listModelBenchmarks");
    return arr;
}


namespace {
nlohmann::json packFromStmt(SqliteStmt& stmt) {
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"version", colText(stmt, 2)},
        {"description", colText(stmt, 3)},
        {"license", colText(stmt, 4)},
        {"sourceType", colText(stmt, 5)},
        {"sourceRef", colText(stmt, 6)},
        {"installDir", colText(stmt, 7)},
        {"manifest", parseJsonOr(colText(stmt, 8), nlohmann::json::object())},
        {"envHash", colText(stmt, 9)},
        {"envStatus", colText(stmt, 10)},
        {"envPython", colText(stmt, 11)},
        {"envError", colText(stmt, 12)},
        {"enabled", sqlite3_column_int(stmt, 13) != 0},
        {"readOnly", sqlite3_column_int(stmt, 14) != 0},
        {"createdAt", sqlite3_column_int64(stmt, 15)},
        {"updatedAt", sqlite3_column_int64(stmt, 16)},
    };
}
} // namespace

bool MetadataStore::upsertPack(const nlohmann::json& p) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = p.value("id", "");
    if (id.empty()) return false;
    const int64_t ts = nowMs();
    const auto manifest = p.contains("manifest") && p["manifest"].is_object()
                              ? p["manifest"]
                              : nlohmann::json::object();
    auto stmt = prepareSql(
        "INSERT INTO packs (id, name, version, description, license, source_type, source_ref, "
        "install_dir, manifest_json, env_hash, env_status, env_python, env_error, enabled, "
        "read_only, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET name=excluded.name, version=excluded.version, "
        "description=excluded.description, license=excluded.license, "
        "source_type=excluded.source_type, source_ref=excluded.source_ref, "
        "install_dir=excluded.install_dir, manifest_json=excluded.manifest_json, "
        "env_hash=excluded.env_hash, env_status=excluded.env_status, "
        "env_python=excluded.env_python, env_error=excluded.env_error, "
        "enabled=excluded.enabled, read_only=excluded.read_only, updated_at=excluded.updated_at;");
    if (!stmt ||
        !bindParams(stmt, "upsertPack", id, p.value("name", id), p.value("version", "0.1.0"),
                    p.value("description", ""), p.value("license", ""),
                    p.value("sourceType", "local"), p.value("sourceRef", ""),
                    p.value("installDir", ""), manifest.dump(), p.value("envHash", ""),
                    p.value("envStatus", "not_built"), p.value("envPython", ""),
                    p.value("envError", ""), p.value("enabled", true) ? 1 : 0,
                    p.value("readOnly", false) ? 1 : 0, p.value<int64_t>("createdAt", ts), ts) ||
        !stepDone(stmt, "upsertPack")) {
        return false;
    }
    return true;
}

std::optional<nlohmann::json> MetadataStore::findPack(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, version, description, license, source_type, source_ref, install_dir, "
        "manifest_json, env_hash, env_status, env_python, env_error, enabled, read_only, "
        "created_at, updated_at FROM packs WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findPack", id) || !stepRow(stmt, "findPack")) {
        return std::nullopt;
    }
    return packFromStmt(stmt);
}

nlohmann::json MetadataStore::listPacks() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, version, description, license, source_type, source_ref, install_dir, "
        "manifest_json, env_hash, env_status, env_python, env_error, enabled, read_only, "
        "created_at, updated_at FROM packs ORDER BY read_only DESC, name ASC, id ASC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) arr.push_back(packFromStmt(stmt));
    rowsFinished(rc, stmt, "listPacks");
    return arr;
}

bool MetadataStore::deletePack(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM packs WHERE id=?;");
    if (!stmt || !bindParams(stmt, "deletePack", id) || !stepDone(stmt, "deletePack")) {
        return false;
    }
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updatePackEnv(const std::string& id,
                                  const std::string& envHash,
                                  const std::string& envStatus,
                                  const std::string& envPython,
                                  const std::string& envError) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "UPDATE packs SET env_hash=?, env_status=?, env_python=?, env_error=?, updated_at=? "
        "WHERE id=?;");
    if (!stmt ||
        !bindParams(stmt, "updatePackEnv", envHash, envStatus, envPython, envError, nowMs(), id) ||
        !stepDone(stmt, "updatePackEnv")) {
        return false;
    }
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::setPackEnabled(const std::string& id, bool enabled) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("UPDATE packs SET enabled=?, updated_at=? WHERE id=?;");
    if (!stmt || !bindParams(stmt, "setPackEnabled", enabled ? 1 : 0, nowMs(), id) ||
        !stepDone(stmt, "setPackEnabled")) {
        return false;
    }
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::upsertCustomOperator(const nlohmann::json& op) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = op.value("id", op.value("name", ""));
    if (id.empty()) return false;
    const std::string name = op.value("name", id);
    const std::string description = op.value("description", "");
    const std::string source = op.value("source", "");
    const int64_t ts = nowMs();
    auto stmt = prepareSql(
        "INSERT INTO custom_operators (id, name, description, source, updated_at_ms) "
        "VALUES (?, ?, ?, ?, ?) ON CONFLICT(id) DO UPDATE SET "
        "name=excluded.name, description=excluded.description, source=excluded.source, "
        "updated_at_ms=excluded.updated_at_ms;");
    if (!stmt || !bindParams(stmt, "upsertCustomOperator", id, name, description, source, ts) ||
        !stepDone(stmt, "upsertCustomOperator")) {
        return false;
    }
    return true;
}

std::optional<nlohmann::json> MetadataStore::findCustomOperator(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, description, source, updated_at_ms FROM custom_operators WHERE id=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "findCustomOperator", id)) return std::nullopt;
    if (!stepRow(stmt, "findCustomOperator")) return std::nullopt;
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"description", colText(stmt, 2)},
        {"source", colText(stmt, 3)},
        {"updatedAt", sqlite3_column_int64(stmt, 4)},
    };
}

nlohmann::json MetadataStore::listCustomOperators() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, description, source, updated_at_ms FROM custom_operators "
        "ORDER BY updated_at_ms DESC, id ASC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"name", colText(stmt, 1)},
            {"description", colText(stmt, 2)},
            {"source", colText(stmt, 3)},
            {"updatedAt", sqlite3_column_int64(stmt, 4)},
        });
    }
    rowsFinished(rc, stmt, "listCustomOperators");
    return arr;
}

bool MetadataStore::deleteCustomOperator(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM custom_operators WHERE id=?;");
    if (!stmt || !bindParams(stmt, "deleteCustomOperator", id) ||
        !stepDone(stmt, "deleteCustomOperator")) {
        return false;
    }
    return sqlite3_changes(m_db) > 0;
}


} // namespace framedag_cp
