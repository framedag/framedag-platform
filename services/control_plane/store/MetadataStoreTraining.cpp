// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <utility>

namespace framedag_cp {

using namespace store_detail;

bool MetadataStore::upsertDataset(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = d.value("id", "");
    if (id.empty()) return false;
    const int64_t now = nowMs();
    auto stmt = prepareSql(
        "INSERT INTO datasets (id, name, description, task, labels_json, samples_json, "
        "created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET name=excluded.name, description=excluded.description, "
        "task=excluded.task, labels_json=excluded.labels_json, "
        "samples_json=excluded.samples_json, updated_at=excluded.updated_at;");
    if (!stmt ||
        !bindParams(stmt, "upsertDataset", id, d.value("name", id),
                    d.value("description", ""), d.value("task", "classification"),
                    d.value("labels", nlohmann::json::array()).dump(),
                    d.value("samples", nlohmann::json::array()).dump(),
                    d.value<int64_t>("createdAt", now), now) ||
        !stepDone(stmt, "upsertDataset")) {
        return false;
    }
    return true;
}

std::optional<nlohmann::json> MetadataStore::findDataset(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, description, task, labels_json, samples_json, created_at, updated_at, "
        "(SELECT id FROM dataset_versions dv WHERE dv.dataset_id=datasets.id ORDER BY dv.version DESC LIMIT 1), "
        "(SELECT version FROM dataset_versions dv WHERE dv.dataset_id=datasets.id ORDER BY dv.version DESC LIMIT 1), "
        "(SELECT COUNT(*) FROM dataset_versions dv WHERE dv.dataset_id=datasets.id) "
        "FROM datasets WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findDataset", id) || !stepRow(stmt, "findDataset")) {
        return std::nullopt;
    }
    auto samples = parseJsonOr(colText(stmt, 5), nlohmann::json::array());
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"description", colText(stmt, 2)},
        {"task", colText(stmt, 3)},
        {"labels", parseJsonOr(colText(stmt, 4), nlohmann::json::array())},
        {"samples", std::move(samples)},
        {"sampleCount", parseJsonOr(colText(stmt, 5), nlohmann::json::array()).size()},
        {"createdAt", sqlite3_column_int64(stmt, 6)},
        {"updatedAt", sqlite3_column_int64(stmt, 7)},
        {"latestVersionId", colText(stmt, 8)},
        {"latestVersion", sqlite3_column_int(stmt, 9)},
        {"versionCount", sqlite3_column_int(stmt, 10)},
    };
}

nlohmann::json MetadataStore::listDatasets() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, description, task, labels_json, samples_json, created_at, updated_at, "
        "(SELECT id FROM dataset_versions dv WHERE dv.dataset_id=datasets.id ORDER BY dv.version DESC LIMIT 1), "
        "(SELECT version FROM dataset_versions dv WHERE dv.dataset_id=datasets.id ORDER BY dv.version DESC LIMIT 1), "
        "(SELECT COUNT(*) FROM dataset_versions dv WHERE dv.dataset_id=datasets.id) "
        "FROM datasets ORDER BY updated_at DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        auto samples = parseJsonOr(colText(stmt, 5), nlohmann::json::array());
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"name", colText(stmt, 1)},
            {"description", colText(stmt, 2)},
            {"task", colText(stmt, 3)},
            {"labels", parseJsonOr(colText(stmt, 4), nlohmann::json::array())},
            {"sampleCount", samples.is_array() ? samples.size() : 0},
            {"createdAt", sqlite3_column_int64(stmt, 6)},
            {"updatedAt", sqlite3_column_int64(stmt, 7)},
            {"latestVersionId", colText(stmt, 8)},
            {"latestVersion", sqlite3_column_int(stmt, 9)},
            {"versionCount", sqlite3_column_int(stmt, 10)},
        });
    }
    rowsFinished(rc, stmt, "listDatasets");
    return arr;
}

bool MetadataStore::deleteDataset(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    {
        auto delVer = prepareSql("DELETE FROM dataset_versions WHERE dataset_id=?;");
        if (!delVer || !bindParams(delVer, "deleteDataset.versions", id) ||
            !stepDone(delVer, "deleteDataset.versions")) {
            return false;
        }
    }
    auto stmt = prepareSql("DELETE FROM datasets WHERE id=?;");
    if (!stmt || !bindParams(stmt, "deleteDataset", id) ||
        !stepDone(stmt, "deleteDataset")) {
        return false;
    }
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::upsertDatasetVersion(const nlohmann::json& v) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = v.value("id", "");
    const std::string datasetId = v.value("datasetId", "");
    if (id.empty() || datasetId.empty()) return false;
    const auto metadata = v.contains("metadata") && v["metadata"].is_object()
                              ? v["metadata"]
                              : nlohmann::json::object();
    auto stmt = prepareSql(
        "INSERT INTO dataset_versions (id, dataset_id, version, status, task, labels_json, "
        "samples_json, source, note, manifest_sha256, created_at, frozen_at, metadata_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET dataset_id=excluded.dataset_id, "
        "version=excluded.version, status=excluded.status, task=excluded.task, "
        "labels_json=excluded.labels_json, samples_json=excluded.samples_json, "
        "source=excluded.source, note=excluded.note, "
        "manifest_sha256=excluded.manifest_sha256, frozen_at=excluded.frozen_at, "
        "metadata_json=excluded.metadata_json;");
    if (!stmt ||
        !bindParams(stmt, "upsertDatasetVersion", id, datasetId,
                    v.value("version", 1), v.value("status", "draft"),
                    v.value("task", "classification"),
                    v.value("labels", nlohmann::json::array()).dump(),
                    v.value("samples", nlohmann::json::array()).dump(),
                    v.value("source", "upload"), v.value("note", ""),
                    v.value("manifestSha256", ""),
                    v.value<int64_t>("createdAt", nowMs()),
                    v.value<int64_t>("frozenAt", 0), metadata.dump()) ||
        !stepDone(stmt, "upsertDatasetVersion")) {
        return false;
    }
    return true;
}

std::optional<nlohmann::json> MetadataStore::findDatasetVersion(const std::string& id,
                                                                bool includeSamples) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, dataset_id, version, status, task, labels_json, samples_json, source, "
        "note, manifest_sha256, created_at, frozen_at, metadata_json "
        "FROM dataset_versions WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findDatasetVersion", id) ||
        !stepRow(stmt, "findDatasetVersion")) {
        return std::nullopt;
    }
    auto samples = parseJsonOr(colText(stmt, 6), nlohmann::json::array());
    nlohmann::json out = {
        {"id", colText(stmt, 0)},
        {"datasetId", colText(stmt, 1)},
        {"version", sqlite3_column_int(stmt, 2)},
        {"status", colText(stmt, 3)},
        {"task", colText(stmt, 4)},
        {"labels", parseJsonOr(colText(stmt, 5), nlohmann::json::array())},
        {"sampleCount", samples.is_array() ? samples.size() : 0},
        {"source", colText(stmt, 7)},
        {"note", colText(stmt, 8)},
        {"manifestSha256", colText(stmt, 9)},
        {"createdAt", sqlite3_column_int64(stmt, 10)},
        {"frozenAt", sqlite3_column_int64(stmt, 11)},
        {"metadata", parseJsonOr(colText(stmt, 12), nlohmann::json::object())},
    };
    if (includeSamples) out["samples"] = std::move(samples);
    return out;
}

nlohmann::json MetadataStore::listDatasetVersions(const std::string& datasetId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, dataset_id, version, status, task, labels_json, samples_json, source, "
        "note, manifest_sha256, created_at, frozen_at, metadata_json FROM dataset_versions "
        "WHERE dataset_id=? ORDER BY version DESC;");
    if (!stmt || !bindParams(stmt, "listDatasetVersions", datasetId)) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        auto samples = parseJsonOr(colText(stmt, 6), nlohmann::json::array());
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"datasetId", colText(stmt, 1)},
            {"version", sqlite3_column_int(stmt, 2)},
            {"status", colText(stmt, 3)},
            {"task", colText(stmt, 4)},
            {"labels", parseJsonOr(colText(stmt, 5), nlohmann::json::array())},
            {"sampleCount", samples.is_array() ? samples.size() : 0},
            {"source", colText(stmt, 7)},
            {"note", colText(stmt, 8)},
            {"manifestSha256", colText(stmt, 9)},
            {"createdAt", sqlite3_column_int64(stmt, 10)},
            {"frozenAt", sqlite3_column_int64(stmt, 11)},
            {"metadata", parseJsonOr(colText(stmt, 12), nlohmann::json::object())},
        });
    }
    rowsFinished(rc, stmt, "listDatasetVersions");
    return arr;
}

bool MetadataStore::upsertEvaluation(const nlohmann::json& e) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = e.value("id", "");
    if (id.empty()) return false;
    const int64_t now = nowMs();
    auto stmt = prepareSql(
        "INSERT INTO evaluations (id, name, target_type, target_id, pipeline_id, "
        "pipeline_version_id, dataset_id, dataset_version_id, split, status, progress_json, "
        "metrics_json, per_class_json, confusion_matrix_json, samples_json, error, created_at, "
        "updated_at, started_at, finished_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET name=excluded.name, target_type=excluded.target_type, "
        "target_id=excluded.target_id, pipeline_id=excluded.pipeline_id, "
        "pipeline_version_id=excluded.pipeline_version_id, dataset_id=excluded.dataset_id, "
        "dataset_version_id=excluded.dataset_version_id, split=excluded.split, "
        "status=excluded.status, progress_json=excluded.progress_json, "
        "metrics_json=excluded.metrics_json, per_class_json=excluded.per_class_json, "
        "confusion_matrix_json=excluded.confusion_matrix_json, samples_json=excluded.samples_json, "
        "error=excluded.error, updated_at=excluded.updated_at, started_at=excluded.started_at, "
        "finished_at=excluded.finished_at;");
    if (!stmt ||
        !bindParams(stmt, "upsertEvaluation", id, e.value("name", ""),
                    e.value("targetType", "pipeline_version"), e.value("targetId", ""),
                    e.value("pipelineId", ""), e.value("pipelineVersionId", ""),
                    e.value("datasetId", ""), e.value("datasetVersionId", ""),
                    e.value("split", "all"), e.value("status", "queued"),
                    e.value("progress", nlohmann::json::object()).dump(),
                    e.value("metrics", nlohmann::json::object()).dump(),
                    e.value("perClass", nlohmann::json::object()).dump(),
                    e.value("confusionMatrix", nlohmann::json::object()).dump(),
                    e.value("samples", nlohmann::json::array()).dump(),
                    e.value("error", ""), e.value<int64_t>("createdAt", now), now,
                    e.value<int64_t>("startedAt", 0), e.value<int64_t>("finishedAt", 0)) ||
        !stepDone(stmt, "upsertEvaluation")) {
        return false;
    }
    return true;
}

namespace {
nlohmann::json evaluationFromRow(SqliteStmt& stmt, bool includeSamples) {
    nlohmann::json out = {
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"targetType", colText(stmt, 2)},
        {"targetId", colText(stmt, 3)},
        {"pipelineId", colText(stmt, 4)},
        {"pipelineVersionId", colText(stmt, 5)},
        {"datasetId", colText(stmt, 6)},
        {"datasetVersionId", colText(stmt, 7)},
        {"split", colText(stmt, 8)},
        {"status", colText(stmt, 9)},
        {"progress", parseJsonOr(colText(stmt, 10), nlohmann::json::object())},
        {"metrics", parseJsonOr(colText(stmt, 11), nlohmann::json::object())},
        {"perClass", parseJsonOr(colText(stmt, 12), nlohmann::json::object())},
        {"confusionMatrix", parseJsonOr(colText(stmt, 13), nlohmann::json::object())},
        {"error", colText(stmt, 15)},
        {"createdAt", sqlite3_column_int64(stmt, 16)},
        {"updatedAt", sqlite3_column_int64(stmt, 17)},
        {"startedAt", sqlite3_column_int64(stmt, 18)},
        {"finishedAt", sqlite3_column_int64(stmt, 19)},
    };
    auto samples = parseJsonOr(colText(stmt, 14), nlohmann::json::array());
    out["sampleCount"] = samples.is_array() ? samples.size() : 0;
    if (includeSamples) out["samples"] = std::move(samples);
    return out;
}
} // namespace

std::optional<nlohmann::json> MetadataStore::findEvaluation(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, target_type, target_id, pipeline_id, pipeline_version_id, dataset_id, "
        "dataset_version_id, split, status, progress_json, metrics_json, per_class_json, "
        "confusion_matrix_json, samples_json, error, created_at, updated_at, started_at, "
        "finished_at FROM evaluations WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findEvaluation", id) ||
        !stepRow(stmt, "findEvaluation")) {
        return std::nullopt;
    }
    return evaluationFromRow(stmt, true);
}

nlohmann::json MetadataStore::listEvaluations() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, target_type, target_id, pipeline_id, pipeline_version_id, dataset_id, "
        "dataset_version_id, split, status, progress_json, metrics_json, per_class_json, "
        "confusion_matrix_json, samples_json, error, created_at, updated_at, started_at, "
        "finished_at FROM evaluations ORDER BY created_at DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) arr.push_back(evaluationFromRow(stmt, false));
    rowsFinished(rc, stmt, "listEvaluations");
    return arr;
}

bool MetadataStore::upsertTrainingAlgorithm(const nlohmann::json& a) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = a.value("id", "");
    if (id.empty()) return false;
    const int64_t ts = nowMs();
    auto stmt = prepareSql(
        "INSERT INTO training_algorithms (id, name, description, task, framework, runtime, "
        "version, source, config_schema_json, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET name=excluded.name, description=excluded.description, "
        "task=excluded.task, framework=excluded.framework, runtime=excluded.runtime, "
        "version=excluded.version, source=excluded.source, "
        "config_schema_json=excluded.config_schema_json, updated_at=excluded.updated_at;");
    if (!stmt ||
        !bindParams(stmt, "upsertTrainingAlgorithm", id, a.value("name", id),
                    a.value("description", ""), a.value("task", "classification"),
                    a.value("framework", "python"), a.value("runtime", "python_algorithm"),
                    a.value("version", "v1"), a.value("source", ""),
                    a.value("configSchema", nlohmann::json::array()).dump(),
                    a.value<int64_t>("createdAt", ts), ts) ||
        !stepDone(stmt, "upsertTrainingAlgorithm")) {
        return false;
    }
    return true;
}

namespace {
nlohmann::json trainingAlgorithmFromStmt(SqliteStmt& stmt) {
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"description", colText(stmt, 2)},
        {"task", colText(stmt, 3)},
        {"framework", colText(stmt, 4)},
        {"runtime", colText(stmt, 5)},
        {"version", colText(stmt, 6)},
        {"source", colText(stmt, 7)},
        {"configSchema", parseJsonOr(colText(stmt, 8), nlohmann::json::array())},
        {"createdAt", sqlite3_column_int64(stmt, 9)},
        {"updatedAt", sqlite3_column_int64(stmt, 10)},
    };
}
} // namespace

std::optional<nlohmann::json> MetadataStore::findTrainingAlgorithm(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, description, task, framework, runtime, version, source, "
        "config_schema_json, created_at, updated_at FROM training_algorithms WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findTrainingAlgorithm", id) ||
        !stepRow(stmt, "findTrainingAlgorithm")) {
        return std::nullopt;
    }
    return trainingAlgorithmFromStmt(stmt);
}

nlohmann::json MetadataStore::listTrainingAlgorithms() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, description, task, framework, runtime, version, source, "
        "config_schema_json, created_at, updated_at FROM training_algorithms "
        "ORDER BY updated_at DESC, id ASC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) arr.push_back(trainingAlgorithmFromStmt(stmt));
    rowsFinished(rc, stmt, "listTrainingAlgorithms");
    return arr;
}

bool MetadataStore::deleteTrainingAlgorithm(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM training_algorithms WHERE id=?;");
    if (!stmt || !bindParams(stmt, "deleteTrainingAlgorithm", id) ||
        !stepDone(stmt, "deleteTrainingAlgorithm")) {
        return false;
    }
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::upsertTrainingJob(const nlohmann::json& j) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = j.value("id", "");
    if (id.empty()) return false;
    const int64_t now = nowMs();
    const auto primaryMetric = j.contains("primaryMetric") && j["primaryMetric"].is_object()
                                   ? j["primaryMetric"]
                                   : nlohmann::json::object();
    const auto exportTargets = j.contains("exportTargets") && j["exportTargets"].is_array()
                                   ? j["exportTargets"]
                                   : nlohmann::json::array();
    const auto checkpoints = j.contains("checkpoints") && j["checkpoints"].is_array()
                                 ? j["checkpoints"]
                                 : nlohmann::json::array();
    auto stmt = prepareSql(
        "INSERT INTO training_jobs (id, name, status, dataset_id, workflow_json, config_json, "
        "progress_json, metrics_json, error, model_id, output_dir, created_at, updated_at, "
        "started_at, finished_at, dataset_version_id, experiment_id, trainer_runtime, "
        "algorithm_id, algorithm_version, pack_id, recipe_id, task, primary_metric_json, "
        "export_targets_json, checkpoints_json) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET name=excluded.name, status=excluded.status, "
        "dataset_id=excluded.dataset_id, workflow_json=excluded.workflow_json, "
        "config_json=excluded.config_json, progress_json=excluded.progress_json, "
        "metrics_json=excluded.metrics_json, error=excluded.error, model_id=excluded.model_id, "
        "output_dir=excluded.output_dir, updated_at=excluded.updated_at, "
        "started_at=excluded.started_at, finished_at=excluded.finished_at, "
        "dataset_version_id=excluded.dataset_version_id, experiment_id=excluded.experiment_id, "
        "trainer_runtime=excluded.trainer_runtime, algorithm_id=excluded.algorithm_id, "
        "algorithm_version=excluded.algorithm_version, pack_id=excluded.pack_id, "
        "recipe_id=excluded.recipe_id, task=excluded.task, "
        "primary_metric_json=excluded.primary_metric_json, "
        "export_targets_json=excluded.export_targets_json, "
        "checkpoints_json=excluded.checkpoints_json;");
    if (!stmt ||
        !bindParams(stmt, "upsertTrainingJob", id, j.value("name", id), j.value("status", "queued"),
                    j.value("datasetId", ""),
                    j.value("workflow", nlohmann::json::object()).dump(),
                    j.value("config", nlohmann::json::object()).dump(),
                    j.value("progress", nlohmann::json::object()).dump(),
                    j.value("metrics", nlohmann::json::object()).dump(),
                    j.value("error", ""), j.value("modelId", ""), j.value("outputDir", ""),
                    j.value<int64_t>("createdAt", now), now,
                    j.value<int64_t>("startedAt", 0), j.value<int64_t>("finishedAt", 0),
                    j.value("datasetVersionId", ""), j.value("experimentId", ""),
                    j.value("trainerRuntime", ""), j.value("algorithmId", ""),
                    j.value("algorithmVersion", ""), j.value("packId", ""),
                    j.value("recipeId", ""), j.value("task", "classification"),
                    primaryMetric.dump(), exportTargets.dump(), checkpoints.dump()) ||
        !stepDone(stmt, "upsertTrainingJob")) {
        return false;
    }
    return true;
}

namespace {
nlohmann::json trainingJobFromStmt(SqliteStmt& stmt) {
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
        {"status", colText(stmt, 2)},
        {"datasetId", colText(stmt, 3)},
        {"workflow", parseJsonOr(colText(stmt, 4), nlohmann::json::object())},
        {"config", parseJsonOr(colText(stmt, 5), nlohmann::json::object())},
        {"progress", parseJsonOr(colText(stmt, 6), nlohmann::json::object())},
        {"metrics", parseJsonOr(colText(stmt, 7), nlohmann::json::object())},
        {"error", colText(stmt, 8)},
        {"modelId", colText(stmt, 9)},
        {"outputDir", colText(stmt, 10)},
        {"createdAt", sqlite3_column_int64(stmt, 11)},
        {"updatedAt", sqlite3_column_int64(stmt, 12)},
        {"startedAt", sqlite3_column_int64(stmt, 13)},
        {"finishedAt", sqlite3_column_int64(stmt, 14)},
        {"datasetVersionId", colText(stmt, 15)},
        {"experimentId", colText(stmt, 16)},
        {"trainerRuntime", colText(stmt, 17)},
        {"algorithmId", colText(stmt, 18)},
        {"algorithmVersion", colText(stmt, 19)},
        {"packId", colText(stmt, 20)},
        {"recipeId", colText(stmt, 21)},
        {"task", colText(stmt, 22)},
        {"primaryMetric", parseJsonOr(colText(stmt, 23), nlohmann::json::object())},
        {"exportTargets", parseJsonOr(colText(stmt, 24), nlohmann::json::array())},
        {"checkpoints", parseJsonOr(colText(stmt, 25), nlohmann::json::array())},
    };
}
} // namespace

std::optional<nlohmann::json> MetadataStore::findTrainingJob(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, name, status, dataset_id, workflow_json, config_json, progress_json, "
        "metrics_json, error, model_id, output_dir, created_at, updated_at, started_at, "
        "finished_at, dataset_version_id, experiment_id, trainer_runtime, algorithm_id, "
        "algorithm_version, pack_id, recipe_id, task, primary_metric_json, "
        "export_targets_json, checkpoints_json FROM training_jobs WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findTrainingJob", id) ||
        !stepRow(stmt, "findTrainingJob")) {
        return std::nullopt;
    }
    return trainingJobFromStmt(stmt);
}

nlohmann::json MetadataStore::listTrainingJobs() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, name, status, dataset_id, workflow_json, config_json, progress_json, "
        "metrics_json, error, model_id, output_dir, created_at, updated_at, started_at, "
        "finished_at, dataset_version_id, experiment_id, trainer_runtime, algorithm_id, "
        "algorithm_version, pack_id, recipe_id, task, primary_metric_json, "
        "export_targets_json, checkpoints_json FROM training_jobs ORDER BY created_at DESC;");
    if (!stmt) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) arr.push_back(trainingJobFromStmt(stmt));
    rowsFinished(rc, stmt, "listTrainingJobs");
    return arr;
}


} // namespace framedag_cp
