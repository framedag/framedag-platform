// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>

#include <sqlite3.h>
#include <spdlog/spdlog.h>

#include "Crypto.h"
#include "Event.h"
#include "PolicyEngine.h"

namespace framedag_cp {

SqliteDb::~SqliteDb() {
    close();
}

SqliteDb::SqliteDb(SqliteDb&& other) noexcept : m_db(other.m_db) {
    other.m_db = nullptr;
}

SqliteDb& SqliteDb::operator=(SqliteDb&& other) noexcept {
    if (this != &other) {
        close();
        m_db = other.m_db;
        other.m_db = nullptr;
    }
    return *this;
}

bool SqliteDb::open(const std::string& path, std::string& errorOut) {
    close();
    sqlite3* db = nullptr;
    const int rc = sqlite3_open(path.c_str(), &db);
    if (rc != SQLITE_OK) {
        errorOut = db ? sqlite3_errmsg(db) : "sqlite3_open failed";
        if (db) sqlite3_close(db);
        return false;
    }
    m_db = db;
    return true;
}

void SqliteDb::close() noexcept {
    if (m_db) {
        sqlite3_close(m_db);
        m_db = nullptr;
    }
}

SqliteStmt::SqliteStmt(sqlite3_stmt* stmt) noexcept : m_stmt(stmt) {}

SqliteStmt::~SqliteStmt() {
    reset();
}

SqliteStmt::SqliteStmt(SqliteStmt&& other) noexcept : m_stmt(other.m_stmt) {
    other.m_stmt = nullptr;
}

SqliteStmt& SqliteStmt::operator=(SqliteStmt&& other) noexcept {
    if (this != &other) {
        reset();
        m_stmt = other.m_stmt;
        other.m_stmt = nullptr;
    }
    return *this;
}

void SqliteStmt::reset() noexcept {
    if (m_stmt) {
        sqlite3_finalize(m_stmt);
        m_stmt = nullptr;
    }
}

bool SqliteStmt::resetForReuse() noexcept {
    return m_stmt && sqlite3_reset(m_stmt) == SQLITE_OK;
}

bool SqliteStmt::clearBindings() noexcept {
    return !m_stmt || sqlite3_clear_bindings(m_stmt) == SQLITE_OK;
}

bool SqliteStmt::prepare(sqlite3* db, std::string_view sql) {
    reset();
    if (!db) return false;
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr);
    if (rc != SQLITE_OK) {
        if (stmt) sqlite3_finalize(stmt);
        return false;
    }
    m_stmt = stmt;
    return true;
}

bool SqliteStmt::bindText(int idx, std::string_view value) {
    if (!m_stmt) return false;
    const char* data = value.empty() ? "" : value.data();
    return sqlite3_bind_text(m_stmt, idx, data, static_cast<int>(value.size()), SQLITE_TRANSIENT) ==
           SQLITE_OK;
}

bool SqliteStmt::bindInt(int idx, int value) {
    return m_stmt && sqlite3_bind_int(m_stmt, idx, value) == SQLITE_OK;
}

bool SqliteStmt::bindInt64(int idx, int64_t value) {
    return m_stmt && sqlite3_bind_int64(m_stmt, idx, value) == SQLITE_OK;
}

bool SqliteStmt::bindDouble(int idx, double value) {
    return m_stmt && sqlite3_bind_double(m_stmt, idx, value) == SQLITE_OK;
}

int SqliteStmt::step() noexcept {
    return m_stmt ? sqlite3_step(m_stmt) : SQLITE_MISUSE;
}

bool SqliteStmt::exec() noexcept {
    return step() == SQLITE_DONE;
}

SqliteTransaction::SqliteTransaction(sqlite3* db, bool immediate)
    : m_db(db), m_immediate(immediate) {}

SqliteTransaction::~SqliteTransaction() {
    if (m_active) rollback();
}

bool SqliteTransaction::begin() {
    if (!m_db || m_active) return false;
    const char* sql = m_immediate ? "BEGIN IMMEDIATE;" : "BEGIN;";
    if (sqlite3_exec(m_db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
        spdlog::error("MetadataStore transaction: BEGIN failed: {}", sqlite3_errmsg(m_db));
        return false;
    }
    m_active = true;
    return true;
}

bool SqliteTransaction::commit() {
    if (!m_db || !m_active) return false;
    if (sqlite3_exec(m_db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        spdlog::error("MetadataStore transaction: COMMIT failed: {}", sqlite3_errmsg(m_db));
        return false;
    }
    m_active = false;
    return true;
}

void SqliteTransaction::rollback() noexcept {
    if (!m_db || !m_active) return;
    if (sqlite3_exec(m_db, "ROLLBACK;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        spdlog::error("MetadataStore transaction: ROLLBACK failed: {}", sqlite3_errmsg(m_db));
    }
    m_active = false;
}

namespace {

int64_t nowSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string colText(const SqliteStmt& stmt, int idx) {
    const unsigned char* t = sqlite3_column_text(stmt.get(), idx);
    if (!t) return {};
    return std::string(reinterpret_cast<const char*>(t),
                       static_cast<size_t>(sqlite3_column_bytes(stmt.get(), idx)));
}

nlohmann::json parseJsonOr(const std::string& s, nlohmann::json fallback) {
    if (s.empty()) return fallback;
    auto parsed = nlohmann::json::parse(s, nullptr, false);
    return parsed.is_discarded() ? std::move(fallback) : std::move(parsed);
}

std::string jsonStr(const nlohmann::json& j, const char* key, const std::string& fallback = {}) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

int jsonInt(const nlohmann::json& j, const char* key, int fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int>();
}

int64_t jsonInt64(const nlohmann::json& j, const char* key, int64_t fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int64_t>();
}

std::string jsonDumpOr(const nlohmann::json& j, const char* key, const char* fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    return it->dump();
}


bool jsonBool(const nlohmann::json& j, const char* key, bool fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

nlohmann::json jsonValueOr(const nlohmann::json& j, const char* key,
                           const nlohmann::json& fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    return *it;
}

std::string jsonStrEither(const nlohmann::json& j, const char* primary, const char* alias,
                          const std::string& fallback) {
    if (j.is_object()) {
        if (auto it = j.find(primary); it != j.end() && it->is_string()) {
            return it->get<std::string>();
        }
        if (alias) {
            if (auto it = j.find(alias); it != j.end() && it->is_string()) {
                return it->get<std::string>();
            }
        }
    }
    return fallback;
}

int jsonIntEither(const nlohmann::json& j, const char* primary, const char* alias,
                  int fallback) {
    if (j.is_object()) {
        if (auto it = j.find(primary); it != j.end() && it->is_number_integer()) {
            return it->get<int>();
        }
        if (alias) {
            if (auto it = j.find(alias); it != j.end() && it->is_number_integer()) {
                return it->get<int>();
            }
        }
    }
    return fallback;
}

using SqlParam = std::variant<std::string, int64_t, double>;


bool bindOne(SqliteStmt& stmt, int idx, const std::string& v) {
    return stmt.bindText(idx, v);
}


bool bindOne(SqliteStmt& stmt, int idx, int v) {
    return stmt.bindInt(idx, v);
}

bool bindOne(SqliteStmt& stmt, int idx, int64_t v) {
    return stmt.bindInt64(idx, v);
}

bool bindOne(SqliteStmt& stmt, int idx, double v) {
    return stmt.bindDouble(idx, v);
}

template <typename... Args>
bool bindParams(SqliteStmt& stmt, const char* what, Args&&... args) {
    int idx = 1;
    bool ok = true;
    ((ok = ok && bindOne(stmt, idx++, std::forward<Args>(args))), ...);
    if (!ok) {
        spdlog::error("MetadataStore[{}]: failed to bind SQL parameter {}", what, idx - 1);
    }
    return ok;
}

bool bindSqlParam(SqliteStmt& stmt, int idx, const SqlParam& p) {
    return std::visit(
        [&](const auto& v) -> bool {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::string>) {
                return stmt.bindText(idx, v);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                return stmt.bindInt64(idx, v);
            } else {
                return stmt.bindDouble(idx, v);
            }
        },
        p);
}

bool bindSqlParams(SqliteStmt& stmt, const std::vector<SqlParam>& binds, int startIdx = 1,
                   const char* what = "query") {
    int idx = startIdx;
    for (const auto& p : binds) {
        if (!bindSqlParam(stmt, idx, p)) {
            spdlog::error("MetadataStore[{}]: failed to bind SQL parameter {}", what, idx);
            return false;
        }
        ++idx;
    }
    return true;
}

std::string stmtError(const SqliteStmt& stmt) {
    sqlite3* db = stmt ? sqlite3_db_handle(stmt.get()) : nullptr;
    return db ? std::string(sqlite3_errmsg(db)) : std::string("statement is null");
}

void logStepError(const SqliteStmt& stmt, int rc, const char* what, const char* phase) {
    spdlog::error("MetadataStore[{}]: {} failed (rc={} {}: {})", what, phase, rc,
                  sqlite3_errstr(rc), stmtError(stmt));
}

bool stepDone(SqliteStmt& stmt, const char* what) {
    const int rc = stmt.step();
    if (rc == SQLITE_DONE) return true;
    logStepError(stmt, rc, what, "write step");
    return false;
}

bool stepRow(SqliteStmt& stmt, const char* what) {
    const int rc = stmt.step();
    if (rc == SQLITE_ROW) return true;
    if (rc != SQLITE_DONE) logStepError(stmt, rc, what, "read step");
    return false;
}

bool rowsFinished(int rc, SqliteStmt& stmt, const char* what) {
    if (rc == SQLITE_DONE) return true;
    logStepError(stmt, rc, what, "row iteration");
    return false;
}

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

} // namespace

MetadataStore::MetadataStore(std::string dbPath) : m_dbPath(std::move(dbPath)) {}

MetadataStore::~MetadataStore() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_db.close();
}

bool MetadataStore::execSql(const char* sql, std::string& errorOut) {
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(m_db, sql, nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        errorOut = errmsg ? errmsg : sqlite3_errmsg(m_db);
        if (errmsg) sqlite3_free(errmsg);
        spdlog::error("MetadataStore: execSql failed: {}", errorOut);
        return false;
    }
    return true;
}

SqliteStmt MetadataStore::prepareSql(std::string_view sql, std::string* errOut) const {
    SqliteStmt stmt;
    if (!stmt.prepare(m_db, sql)) {
        const std::string msg = m_db ? sqlite3_errmsg(m_db) : std::string("database is not open");
        if (errOut) *errOut = msg;
        spdlog::error("MetadataStore: failed to prepare SQL statement: {}", msg);
    }
    return stmt;
}

bool MetadataStore::init(const std::string& seedAdminUser,
                         const std::string& seedAdminPassword,
                         std::string& errorOut,
                         const std::string& credentialKeyPath) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::filesystem::path parent;
    try {
        parent = std::filesystem::path(m_dbPath).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent);
        }
    } catch (const std::exception& e) {
        errorOut = std::string("Failed to create DB directory: ") + e.what();
        return false;
    }

    const std::string keyPath = credentialKeyPath.empty()
                                    ? (parent / "device_master.key").string()
                                    : credentialKeyPath;
    if (!m_vault.init(keyPath, errorOut)) {
        return false;
    }

    if (!m_db.open(m_dbPath, errorOut)) {
        return false;
    }

    const char* schema = R"SQL(
PRAGMA journal_mode = WAL;
PRAGMA synchronous = NORMAL;
PRAGMA busy_timeout = 5000;

CREATE TABLE IF NOT EXISTS admin_users (
  id TEXT PRIMARY KEY,
  username TEXT UNIQUE NOT NULL,
  password_hash TEXT NOT NULL,
  role TEXT NOT NULL DEFAULT 'admin',
  created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS refresh_sessions (
  id TEXT PRIMARY KEY,
  user_id TEXT NOT NULL,
  token_hash TEXT UNIQUE NOT NULL,
  family_id TEXT NOT NULL,
  revoked INTEGER NOT NULL DEFAULT 0,
  expires_at INTEGER NOT NULL,
  created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS api_keys (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  prefix TEXT NOT NULL,
  secret_hash TEXT NOT NULL,
  scopes_json TEXT NOT NULL,
  expires_at INTEGER NOT NULL DEFAULT 0,
  revoked INTEGER NOT NULL DEFAULT 0,
  last_used_at INTEGER NOT NULL DEFAULT 0,
  created_by TEXT NOT NULL,
  created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS audit_logs (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  actor TEXT NOT NULL,
  actor_type TEXT NOT NULL,
  action TEXT NOT NULL,
  resource TEXT NOT NULL,
  result TEXT NOT NULL,
  detail TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS settings (
  key TEXT PRIMARY KEY,
  value_json TEXT NOT NULL,
  updated_at INTEGER NOT NULL,
  updated_by TEXT NOT NULL DEFAULT ''
);

CREATE TABLE IF NOT EXISTS workers (
  id TEXT PRIMARY KEY,
  host TEXT NOT NULL,
  grpc_port INTEGER NOT NULL,
  cpu_cores INTEGER NOT NULL DEFAULT 0,
  memory_total_mb INTEGER NOT NULL DEFAULT 0,
  gpu_info TEXT NOT NULL DEFAULT '',
  backends_json TEXT NOT NULL DEFAULT '[]',
  operators_json TEXT NOT NULL DEFAULT '[]',
  cpu_load REAL NOT NULL DEFAULT 0.0,
  active_deployments INTEGER NOT NULL DEFAULT 0,
  total_fps REAL NOT NULL DEFAULT 0.0,
  uptime_sec INTEGER NOT NULL DEFAULT 0,
  status TEXT NOT NULL DEFAULT 'online',
  last_seen_ms INTEGER NOT NULL DEFAULT 0
);

CREATE TABLE IF NOT EXISTS models (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  version TEXT NOT NULL DEFAULT 'v1',
  task TEXT NOT NULL DEFAULT 'detect',
  framework TEXT NOT NULL DEFAULT 'onnx',
  file_path TEXT NOT NULL,
  sha256 TEXT NOT NULL,
  size_bytes INTEGER NOT NULL DEFAULT 0,
  input_shape_json TEXT NOT NULL DEFAULT '[]',
  output_shape_json TEXT NOT NULL DEFAULT '[]',
  labels_json TEXT NOT NULL DEFAULT '[]',
  runtime TEXT NOT NULL DEFAULT 'onnxruntime',
  device TEXT NOT NULL DEFAULT 'cpu',
  precision TEXT NOT NULL DEFAULT 'fp32',
  backend_options_json TEXT NOT NULL DEFAULT '{}',
  cache_key TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL,
  pack_id TEXT NOT NULL DEFAULT '',
  recipe_id TEXT NOT NULL DEFAULT '',
  artifacts_json TEXT NOT NULL DEFAULT '[]',
  preprocess_contract_json TEXT NOT NULL DEFAULT '{}'
);

CREATE TABLE IF NOT EXISTS model_benchmarks (
  id TEXT PRIMARY KEY,
  model_id TEXT NOT NULL,
  backend TEXT NOT NULL,
  worker_id TEXT NOT NULL,
  fps REAL NOT NULL,
  p50_ms REAL NOT NULL,
  p95_ms REAL NOT NULL,
  p99_ms REAL NOT NULL,
  input_width INTEGER NOT NULL,
  input_height INTEGER NOT NULL,
  created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS datasets (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  task TEXT NOT NULL DEFAULT 'classification',
  labels_json TEXT NOT NULL DEFAULT '[]',
  samples_json TEXT NOT NULL DEFAULT '[]',
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS training_jobs (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  status TEXT NOT NULL DEFAULT 'queued',
  dataset_id TEXT NOT NULL DEFAULT '',
  workflow_json TEXT NOT NULL DEFAULT '{}',
  config_json TEXT NOT NULL DEFAULT '{}',
  progress_json TEXT NOT NULL DEFAULT '{}',
  metrics_json TEXT NOT NULL DEFAULT '{}',
  error TEXT NOT NULL DEFAULT '',
  model_id TEXT NOT NULL DEFAULT '',
  output_dir TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL,
  started_at INTEGER NOT NULL DEFAULT 0,
  finished_at INTEGER NOT NULL DEFAULT 0,
  pack_id TEXT NOT NULL DEFAULT '',
  recipe_id TEXT NOT NULL DEFAULT '',
  task TEXT NOT NULL DEFAULT 'classification',
  primary_metric_json TEXT NOT NULL DEFAULT '{}',
  export_targets_json TEXT NOT NULL DEFAULT '[]',
  checkpoints_json TEXT NOT NULL DEFAULT '[]'
);

CREATE TABLE IF NOT EXISTS packs (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  version TEXT NOT NULL DEFAULT '0.1.0',
  description TEXT NOT NULL DEFAULT '',
  license TEXT NOT NULL DEFAULT '',
  source_type TEXT NOT NULL DEFAULT 'local',
  source_ref TEXT NOT NULL DEFAULT '',
  install_dir TEXT NOT NULL DEFAULT '',
  manifest_json TEXT NOT NULL DEFAULT '{}',
  env_hash TEXT NOT NULL DEFAULT '',
  env_status TEXT NOT NULL DEFAULT 'not_built',
  env_python TEXT NOT NULL DEFAULT '',
  env_error TEXT NOT NULL DEFAULT '',
  enabled INTEGER NOT NULL DEFAULT 1,
  read_only INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS custom_operators (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  source TEXT NOT NULL,
  updated_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS dataset_versions (
  id TEXT PRIMARY KEY,
  dataset_id TEXT NOT NULL,
  version INTEGER NOT NULL,
  status TEXT NOT NULL DEFAULT 'draft',
  task TEXT NOT NULL DEFAULT 'classification',
  labels_json TEXT NOT NULL DEFAULT '[]',
  samples_json TEXT NOT NULL DEFAULT '[]',
  source TEXT NOT NULL DEFAULT 'upload',
  note TEXT NOT NULL DEFAULT '',
  manifest_sha256 TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL,
  frozen_at INTEGER NOT NULL DEFAULT 0,
  metadata_json TEXT NOT NULL DEFAULT '{}'
);
CREATE INDEX IF NOT EXISTS idx_dataset_versions_dataset
  ON dataset_versions(dataset_id, version DESC);

CREATE TABLE IF NOT EXISTS evaluations (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL DEFAULT '',
  target_type TEXT NOT NULL DEFAULT 'pipeline_version',
  target_id TEXT NOT NULL DEFAULT '',
  pipeline_id TEXT NOT NULL DEFAULT '',
  pipeline_version_id TEXT NOT NULL DEFAULT '',
  dataset_id TEXT NOT NULL DEFAULT '',
  dataset_version_id TEXT NOT NULL DEFAULT '',
  split TEXT NOT NULL DEFAULT 'all',
  status TEXT NOT NULL DEFAULT 'queued',
  progress_json TEXT NOT NULL DEFAULT '{}',
  metrics_json TEXT NOT NULL DEFAULT '{}',
  per_class_json TEXT NOT NULL DEFAULT '{}',
  confusion_matrix_json TEXT NOT NULL DEFAULT '{}',
  samples_json TEXT NOT NULL DEFAULT '[]',
  error TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL,
  started_at INTEGER NOT NULL DEFAULT 0,
  finished_at INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_evaluations_created ON evaluations(created_at DESC);

CREATE TABLE IF NOT EXISTS training_algorithms (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  task TEXT NOT NULL DEFAULT 'classification',
  framework TEXT NOT NULL DEFAULT 'python',
  runtime TEXT NOT NULL DEFAULT 'python_algorithm',
  version TEXT NOT NULL DEFAULT 'v1',
  source TEXT NOT NULL,
  config_schema_json TEXT NOT NULL DEFAULT '[]',
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS pipelines (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  current_version INTEGER NOT NULL DEFAULT 1,
  dag_json TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL,
  inputs_json TEXT NOT NULL DEFAULT '[]'
);

CREATE TABLE IF NOT EXISTS pipeline_versions (
  id TEXT PRIMARY KEY,
  pipeline_id TEXT NOT NULL,
  version INTEGER NOT NULL,
  dag_json TEXT NOT NULL,
  note TEXT NOT NULL DEFAULT '',
  created_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS deployments (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  pipeline_id TEXT NOT NULL,
  worker_id TEXT NOT NULL,
  status TEXT NOT NULL DEFAULT 'stopped',
  dag_json TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS events (
  id TEXT PRIMARY KEY,
  deployment_id TEXT NOT NULL,
  pipeline_id TEXT NOT NULL,
  worker_id TEXT NOT NULL,
  kind TEXT NOT NULL,
  severity TEXT NOT NULL,
  label TEXT NOT NULL,
  confidence REAL NOT NULL DEFAULT 0.0,
  payload_json TEXT NOT NULL DEFAULT '{}',
  snapshot_path TEXT NOT NULL DEFAULT '',
  image_width INTEGER NOT NULL DEFAULT 0,
  image_height INTEGER NOT NULL DEFAULT 0,
  is_hard_example INTEGER NOT NULL DEFAULT 0,
  feedback TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  schema_version TEXT NOT NULL DEFAULT '1.0',
  event_type TEXT NOT NULL DEFAULT 'custom',
  category TEXT NOT NULL DEFAULT 'custom',
  source_runtime TEXT NOT NULL DEFAULT '',
  source_backend TEXT NOT NULL DEFAULT '',
  source_precision TEXT NOT NULL DEFAULT '',
  operator_type TEXT NOT NULL DEFAULT '',
  node_id TEXT NOT NULL DEFAULT '',
  pipeline_version TEXT NOT NULL DEFAULT '',
  frame_id INTEGER NOT NULL DEFAULT 0,
  stream_id TEXT NOT NULL DEFAULT '',
  group_key TEXT NOT NULL DEFAULT '',
  subject TEXT NOT NULL DEFAULT '',
  object_count INTEGER NOT NULL DEFAULT 0,
  value REAL NOT NULL DEFAULT 0.0,
  unit TEXT NOT NULL DEFAULT '',
  tags_json TEXT NOT NULL DEFAULT '[]',
  artifacts_json TEXT NOT NULL DEFAULT '[]',
  model_id TEXT NOT NULL DEFAULT '',
  duration_us INTEGER NOT NULL DEFAULT 0,
  trace_id TEXT NOT NULL DEFAULT '',
  notify INTEGER NOT NULL DEFAULT 1
);
CREATE TABLE IF NOT EXISTS event_subscriptions (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  url TEXT NOT NULL,
  secret_cipher TEXT NOT NULL DEFAULT '',
  enabled INTEGER NOT NULL DEFAULT 1,
  event_types_json TEXT NOT NULL DEFAULT '[]',
  categories_json TEXT NOT NULL DEFAULT '[]',
  min_severity TEXT NOT NULL DEFAULT 'info',
  deployment_id TEXT NOT NULL DEFAULT '',
  headers_json TEXT NOT NULL DEFAULT '{}',
  timeout_ms INTEGER NOT NULL DEFAULT 3000,
  max_attempts INTEGER NOT NULL DEFAULT 3,
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS event_deliveries (
  id TEXT PRIMARY KEY,
  event_id TEXT NOT NULL,
  endpoint_id TEXT NOT NULL,
  event_type TEXT NOT NULL DEFAULT '',
  status TEXT NOT NULL DEFAULT 'pending',
  attempts INTEGER NOT NULL DEFAULT 0,
  http_status INTEGER NOT NULL DEFAULT 0,
  response_body TEXT NOT NULL DEFAULT '',
  error TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  delivered_at_ms INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_event_deliveries_event ON event_deliveries(event_id);
CREATE INDEX IF NOT EXISTS idx_event_deliveries_endpoint ON event_deliveries(endpoint_id);

CREATE TABLE IF NOT EXISTS hard_examples (
  id TEXT PRIMARY KEY,
  event_id TEXT NOT NULL DEFAULT '',
  pipeline_id TEXT NOT NULL DEFAULT '',
  deployment_id TEXT NOT NULL DEFAULT '',
  label TEXT NOT NULL DEFAULT 'unknown',
  confidence REAL NOT NULL DEFAULT 0.0,
  image_path TEXT NOT NULL,
  image_width INTEGER NOT NULL DEFAULT 0,
  image_height INTEGER NOT NULL DEFAULT 0,
  annotations_json TEXT NOT NULL DEFAULT '{}',
  status TEXT NOT NULL DEFAULT 'pending',
  created_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS streams (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  protocol TEXT NOT NULL DEFAULT 'test_pattern',
  uri TEXT NOT NULL DEFAULT '',
  auth_json TEXT NOT NULL DEFAULT '{}',
  ingest_mode TEXT NOT NULL DEFAULT 'pull',
  lifecycle_mode TEXT NOT NULL DEFAULT 'on_demand',
  idle_timeout_sec INTEGER NOT NULL DEFAULT 30,
  pre_roll_sec INTEGER NOT NULL DEFAULT 0,
  reconnect_json TEXT NOT NULL DEFAULT '{"initial_ms":1000,"max_ms":30000,"max_retries":0}',
  extra_json TEXT NOT NULL DEFAULT '{}',
  source_json TEXT NOT NULL DEFAULT '{}',
  probe_info_json TEXT NOT NULL DEFAULT '{}',
  tags_json TEXT NOT NULL DEFAULT '[]',
  worker_id TEXT NOT NULL DEFAULT '',
  status TEXT NOT NULL DEFAULT 'registered',
  fps REAL NOT NULL DEFAULT 0.0,
  bitrate_kbps INTEGER NOT NULL DEFAULT 0,
  width INTEGER NOT NULL DEFAULT 0,
  height INTEGER NOT NULL DEFAULT 0,
  codec TEXT NOT NULL DEFAULT '',
  last_error TEXT NOT NULL DEFAULT '',
  last_frame_ms INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS activation_policies (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  description TEXT NOT NULL DEFAULT '',
  timezone TEXT NOT NULL DEFAULT 'Asia/Shanghai',
  action_mode TEXT NOT NULL DEFAULT 'compute_gate',
  active_fps INTEGER NOT NULL DEFAULT 15,
  standby_fps INTEGER NOT NULL DEFAULT 0,
  logic TEXT NOT NULL DEFAULT 'ANY',
  rules_json TEXT NOT NULL DEFAULT '[]',
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS policy_triggers (
  id TEXT PRIMARY KEY,
  event_type TEXT NOT NULL,
  source TEXT NOT NULL DEFAULT '',
  stream_id TEXT NOT NULL DEFAULT '',
  deployment_id TEXT NOT NULL DEFAULT '',
  payload_json TEXT NOT NULL DEFAULT '{}',
  matched_deployments_json TEXT NOT NULL DEFAULT '[]',
  created_at_ms INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS devices (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL,
  protocol TEXT NOT NULL DEFAULT 'onvif',
  vendor TEXT NOT NULL DEFAULT '',
  model TEXT NOT NULL DEFAULT '',
  serial_number TEXT NOT NULL DEFAULT '',
  mac_address TEXT NOT NULL DEFAULT '',
  gb_device_id TEXT NOT NULL DEFAULT '',
  host TEXT NOT NULL DEFAULT '',
  port INTEGER NOT NULL DEFAULT 80,
  rtsp_port INTEGER NOT NULL DEFAULT 554,
  xaddr TEXT NOT NULL DEFAULT '',
  endpoint_uuid TEXT NOT NULL DEFAULT '',
  firmware_version TEXT NOT NULL DEFAULT '',
  auth_cipher TEXT NOT NULL DEFAULT '',
  worker_id TEXT NOT NULL DEFAULT '',
  status TEXT NOT NULL DEFAULT 'online',
  activated INTEGER NOT NULL DEFAULT 1,
  capabilities_json TEXT NOT NULL DEFAULT '{}',
  last_error TEXT NOT NULL DEFAULT '',
  last_seen_ms INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL,
  updated_at INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS device_channels (
  id TEXT PRIMARY KEY,
  device_id TEXT NOT NULL,
  channel_no INTEGER NOT NULL DEFAULT 1,
  external_id TEXT NOT NULL DEFAULT '',
  name TEXT NOT NULL DEFAULT '',
  status TEXT NOT NULL DEFAULT 'online',
  ptz_supported INTEGER NOT NULL DEFAULT 0,
  profiles_json TEXT NOT NULL DEFAULT '[]',
  extra_json TEXT NOT NULL DEFAULT '{}'
);

CREATE TABLE IF NOT EXISTS media_recordings (
  id TEXT PRIMARY KEY,
  name TEXT NOT NULL DEFAULT '',
  session_id TEXT NOT NULL DEFAULT '',
  stream_id TEXT NOT NULL DEFAULT '',
  mode TEXT NOT NULL DEFAULT 'on_demand',
  status TEXT NOT NULL DEFAULT 'pending',
  container TEXT NOT NULL DEFAULT 'hls',
  output_path TEXT NOT NULL DEFAULT '',
  playlist_path TEXT NOT NULL DEFAULT '',
  metadata_path TEXT NOT NULL DEFAULT '',
  storage_prefix TEXT NOT NULL DEFAULT '',
  started_at_ms INTEGER NOT NULL DEFAULT 0,
  stopped_at_ms INTEGER NOT NULL DEFAULT 0,
  duration_ms INTEGER NOT NULL DEFAULT 0,
  retention_sec INTEGER NOT NULL DEFAULT 0,
  segment_duration_sec INTEGER NOT NULL DEFAULT 4,
  source_json TEXT NOT NULL DEFAULT '{}',
  error TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_media_recordings_created ON media_recordings(created_at_ms DESC);
CREATE INDEX IF NOT EXISTS idx_media_recordings_status ON media_recordings(status);

CREATE TABLE IF NOT EXISTS media_assets (
  id TEXT PRIMARY KEY,
  kind TEXT NOT NULL DEFAULT 'recording',
  recording_id TEXT NOT NULL DEFAULT '',
  session_id TEXT NOT NULL DEFAULT '',
  stream_id TEXT NOT NULL DEFAULT '',
  name TEXT NOT NULL DEFAULT '',
  status TEXT NOT NULL DEFAULT 'ready',
  playlist_path TEXT NOT NULL DEFAULT '',
  storage_prefix TEXT NOT NULL DEFAULT '',
  thumbnail_path TEXT NOT NULL DEFAULT '',
  duration_ms INTEGER NOT NULL DEFAULT 0,
  started_at_ms INTEGER NOT NULL DEFAULT 0,
  stopped_at_ms INTEGER NOT NULL DEFAULT 0,
  size_bytes INTEGER NOT NULL DEFAULT 0,
  codec_video TEXT NOT NULL DEFAULT '',
  codec_audio TEXT NOT NULL DEFAULT '',
  width INTEGER NOT NULL DEFAULT 0,
  height INTEGER NOT NULL DEFAULT 0,
  tags_json TEXT NOT NULL DEFAULT '[]',
  source_event_id TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_media_assets_created ON media_assets(created_at_ms DESC);
CREATE INDEX IF NOT EXISTS idx_media_assets_recording ON media_assets(recording_id);
CREATE INDEX IF NOT EXISTS idx_media_assets_kind ON media_assets(kind);

CREATE TABLE IF NOT EXISTS media_segments (
  recording_id TEXT NOT NULL,
  seq INTEGER NOT NULL,
  file_path TEXT NOT NULL DEFAULT '',
  storage_key TEXT NOT NULL DEFAULT '',
  start_ms INTEGER NOT NULL DEFAULT 0,
  duration_ms INTEGER NOT NULL DEFAULT 0,
  started_at_ms INTEGER NOT NULL DEFAULT 0,
  size_bytes INTEGER NOT NULL DEFAULT 0,
  keyframe INTEGER NOT NULL DEFAULT 1,
  uploaded INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (recording_id, seq)
);

CREATE TABLE IF NOT EXISTS media_event_markers (
  id TEXT PRIMARY KEY,
  asset_id TEXT NOT NULL,
  recording_id TEXT NOT NULL DEFAULT '',
  event_id TEXT NOT NULL DEFAULT '',
  event_type TEXT NOT NULL DEFAULT '',
  severity TEXT NOT NULL DEFAULT 'info',
  asset_time_ms INTEGER NOT NULL DEFAULT 0,
  wallclock_ms INTEGER NOT NULL DEFAULT 0,
  label TEXT NOT NULL DEFAULT '',
  payload_json TEXT NOT NULL DEFAULT '{}',
  created_at_ms INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_media_markers_asset ON media_event_markers(asset_id, asset_time_ms);
CREATE INDEX IF NOT EXISTS idx_media_markers_recording ON media_event_markers(recording_id);

CREATE TABLE IF NOT EXISTS media_clip_jobs (
  id TEXT PRIMARY KEY,
  recording_id TEXT NOT NULL,
  asset_id TEXT NOT NULL DEFAULT '',
  start_ms INTEGER NOT NULL DEFAULT 0,
  end_ms INTEGER NOT NULL DEFAULT 0,
  pre_roll_ms INTEGER NOT NULL DEFAULT 0,
  post_roll_ms INTEGER NOT NULL DEFAULT 0,
  reason TEXT NOT NULL DEFAULT '',
  status TEXT NOT NULL DEFAULT 'pending',
  output_asset_id TEXT NOT NULL DEFAULT '',
  error TEXT NOT NULL DEFAULT '',
  created_at_ms INTEGER NOT NULL,
  updated_at_ms INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_media_clip_jobs_status ON media_clip_jobs(status);
)SQL";

    if (!execSql(schema, errorOut)) {
        return false;
    }

    // Idempotent column migrations for deployments & streams tables
    const char* alterCols[] = {
        "ALTER TABLE deployments ADD COLUMN stream_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE deployments ADD COLUMN policy_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE deployments ADD COLUMN activation_state TEXT NOT NULL DEFAULT 'ACTIVE';",
        "ALTER TABLE deployments ADD COLUMN activation_reason TEXT NOT NULL DEFAULT 'always_active';",
        "ALTER TABLE deployments ADD COLUMN manual_override_json TEXT NOT NULL DEFAULT '{}';",
        "ALTER TABLE deployments ADD COLUMN inputs_json TEXT NOT NULL DEFAULT '[]';",
        "ALTER TABLE streams ADD COLUMN device_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE streams ADD COLUMN channel_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE streams ADD COLUMN stream_profile TEXT NOT NULL DEFAULT 'custom';",
        "ALTER TABLE streams ADD COLUMN inherit_device_auth INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE streams ADD COLUMN source_json TEXT NOT NULL DEFAULT '{}';",
        "ALTER TABLE models ADD COLUMN runtime TEXT NOT NULL DEFAULT 'onnxruntime';",
        "ALTER TABLE models ADD COLUMN device TEXT NOT NULL DEFAULT 'cpu';",
        "ALTER TABLE models ADD COLUMN precision TEXT NOT NULL DEFAULT 'fp32';",
        "ALTER TABLE models ADD COLUMN backend_options_json TEXT NOT NULL DEFAULT '{}';",
        "ALTER TABLE models ADD COLUMN cache_key TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN family_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN version_seq INTEGER NOT NULL DEFAULT 1;",
        "ALTER TABLE models ADD COLUMN stage TEXT NOT NULL DEFAULT 'production';",
        "ALTER TABLE models ADD COLUMN parent_model_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN training_job_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN dataset_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN dataset_version_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN pack_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN recipe_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE models ADD COLUMN artifacts_json TEXT NOT NULL DEFAULT '[]';",
        "ALTER TABLE models ADD COLUMN preprocess_contract_json TEXT NOT NULL DEFAULT '{}';",
        "ALTER TABLE training_jobs ADD COLUMN dataset_version_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE training_jobs ADD COLUMN experiment_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE training_jobs ADD COLUMN trainer_runtime TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE training_jobs ADD COLUMN algorithm_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE training_jobs ADD COLUMN algorithm_version TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE training_jobs ADD COLUMN pack_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE training_jobs ADD COLUMN recipe_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE training_jobs ADD COLUMN task TEXT NOT NULL DEFAULT 'classification';",
        "ALTER TABLE training_jobs ADD COLUMN primary_metric_json TEXT NOT NULL DEFAULT '{}';",
        "ALTER TABLE training_jobs ADD COLUMN export_targets_json TEXT NOT NULL DEFAULT '[]';",
        "ALTER TABLE training_jobs ADD COLUMN checkpoints_json TEXT NOT NULL DEFAULT '[]';",
        "ALTER TABLE dataset_versions ADD COLUMN metadata_json TEXT NOT NULL DEFAULT '{}';",
        "ALTER TABLE deployments ADD COLUMN pipeline_version_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN schema_version TEXT NOT NULL DEFAULT '1.0';",
        "ALTER TABLE events ADD COLUMN event_type TEXT NOT NULL DEFAULT 'custom';",
        "ALTER TABLE events ADD COLUMN category TEXT NOT NULL DEFAULT 'custom';",
        "ALTER TABLE events ADD COLUMN source_runtime TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN source_backend TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN source_precision TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN operator_type TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN node_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN pipeline_version TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN frame_id INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE events ADD COLUMN stream_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN group_key TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN subject TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN object_count INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE events ADD COLUMN value REAL NOT NULL DEFAULT 0.0;",
        "ALTER TABLE events ADD COLUMN unit TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN tags_json TEXT NOT NULL DEFAULT '[]';",
        "ALTER TABLE events ADD COLUMN artifacts_json TEXT NOT NULL DEFAULT '[]';",
        "ALTER TABLE events ADD COLUMN model_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN duration_us INTEGER NOT NULL DEFAULT 0;",
        "ALTER TABLE events ADD COLUMN trace_id TEXT NOT NULL DEFAULT '';",
        "ALTER TABLE events ADD COLUMN notify INTEGER NOT NULL DEFAULT 1;",
    };
    for (const char* sql : alterCols) {
        char* errmsg = nullptr;
        if (sqlite3_exec(m_db, sql, nullptr, nullptr, &errmsg) != SQLITE_OK) {
            const std::string msg = errmsg ? errmsg : sqlite3_errmsg(m_db);
            if (msg.find("duplicate column name") == std::string::npos) {
                spdlog::error("MetadataStore[init]: migration failed: {}", msg);
            }
        }
        if (errmsg) sqlite3_free(errmsg);
    }
    const char* eventIndexes[] = {
        "CREATE INDEX IF NOT EXISTS idx_events_created_at ON events(created_at_ms DESC);",
        "CREATE INDEX IF NOT EXISTS idx_events_type ON events(event_type);",
        "CREATE INDEX IF NOT EXISTS idx_events_category ON events(category);",
        "CREATE INDEX IF NOT EXISTS idx_events_severity ON events(severity);",
        "CREATE INDEX IF NOT EXISTS idx_events_deployment ON events(deployment_id);",
        "CREATE INDEX IF NOT EXISTS idx_events_node ON events(node_id);",
        "CREATE INDEX IF NOT EXISTS idx_events_group_key ON events(group_key);",
    };
    for (const char* sql : eventIndexes) {
        std::string err;
        execSql(sql, err);
    }

    // Seed admin user if absent
    {
        auto checkStmt =
            prepareSql("SELECT COUNT(*) FROM admin_users WHERE username = ?;", &errorOut);
        if (!checkStmt) return false;
        if (!bindParams(checkStmt, "init.seedAdmin.check", seedAdminUser)) {
            errorOut = "Failed to bind admin user check";
            return false;
        }
        const int rc = checkStmt.step();
        if (rc != SQLITE_ROW) {
            if (rc != SQLITE_DONE) logStepError(checkStmt, rc, "init.seedAdmin.check", "read step");
            errorOut = "Failed to query admin user: " + stmtError(checkStmt);
            return false;
        }
        if (sqlite3_column_int(checkStmt, 0) == 0) {
            const std::string pwdHash = framedag_auth::hashPasswordScrypt(seedAdminPassword);
            auto ins = prepareSql(
                "INSERT INTO admin_users (id, username, password_hash, role, created_at) "
                "VALUES (?, ?, ?, 'admin', ?);",
                &errorOut);
            if (!ins) return false;
            if (!bindParams(ins, "init.seedAdmin.insert", "usr_" + framedag_auth::randomHex(6),
                            seedAdminUser, pwdHash, nowSec())) {
                errorOut = "Failed to bind admin user insert";
                return false;
            }
            if (!stepDone(ins, "init.seedAdmin.insert")) {
                errorOut = "Failed to insert admin user: " + stmtError(ins);
                return false;
            }
        }
    }

    seedDemoPipelinesIfEmpty();
    seedDemoStreamsAndPoliciesIfEmpty();
    seedDemoDevicesIfEmpty();
    return true;
}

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

namespace {

constexpr const char* kEventSelectCols =
    "id, deployment_id, pipeline_id, worker_id, kind, severity, label, confidence, "
    "payload_json, snapshot_path, image_width, image_height, is_hard_example, feedback, "
    "created_at_ms, schema_version, event_type, category, source_runtime, source_backend, "
    "source_precision, operator_type, node_id, pipeline_version, frame_id, stream_id, "
    "group_key, subject, object_count, value, unit, tags_json, artifacts_json, model_id, "
    "duration_us, trace_id, notify";

SqlParam textBind(std::string v)
{
    return SqlParam{std::move(v)};
}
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

namespace {

const char* kMediaRecordingCols =
    "id, name, session_id, stream_id, mode, status, container, output_path, "
    "playlist_path, metadata_path, storage_prefix, started_at_ms, stopped_at_ms, "
    "duration_ms, retention_sec, segment_duration_sec, source_json, error, "
    "created_at_ms, updated_at_ms";

nlohmann::json mediaRecordingRow(const SqliteStmt& st) {
    return {
        {"id", colText(st, 0)}, {"name", colText(st, 1)}, {"sessionId", colText(st, 2)},
        {"streamId", colText(st, 3)}, {"mode", colText(st, 4)}, {"status", colText(st, 5)},
        {"container", colText(st, 6)}, {"outputPath", colText(st, 7)},
        {"playlistPath", colText(st, 8)}, {"metadataPath", colText(st, 9)},
        {"storagePrefix", colText(st, 10)},
        {"startedAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 11))},
        {"stoppedAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 12))},
        {"durationMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 13))},
        {"retentionSec", static_cast<int>(sqlite3_column_int(st.get(), 14))},
        {"segmentDurationSec", static_cast<int>(sqlite3_column_int(st.get(), 15))},
        {"source", parseJsonOr(colText(st, 16), nlohmann::json::object())},
        {"error", colText(st, 17)},
        {"createdAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 18))},
        {"updatedAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 19))},
    };
}

} // namespace

namespace {
std::string sqlPlaceholders(int n) {
    std::string s;
    for (int i = 0; i < n; ++i) {
        if (i) s += ",";
        s += "?";
    }
    return s;
}
} // namespace

bool MetadataStore::upsertMediaRecording(const nlohmann::json& r) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    const std::string cols =
        "id,name,session_id,stream_id,mode,status,container,output_path,playlist_path,"
        "metadata_path,storage_prefix,started_at_ms,stopped_at_ms,duration_ms,retention_sec,"
        "segment_duration_sec,source_json,error,created_at_ms,updated_at_ms";
    auto stmt = prepareSql("INSERT OR REPLACE INTO media_recordings (" + cols +
                           ") VALUES (" + sqlPlaceholders(20) + ");");
    if (!stmt) return false;
    if (!bindParams(stmt, "upsertMediaRecording", jsonStr(r, "id"), jsonStr(r, "name"),
                    jsonStr(r, "sessionId"), jsonStr(r, "streamId"), jsonStr(r, "mode", "on_demand"),
                    jsonStr(r, "status", "pending"), jsonStr(r, "container", "hls"),
                    jsonStr(r, "outputPath"), jsonStr(r, "playlistPath"),
                    jsonStr(r, "metadataPath"), jsonStr(r, "storagePrefix"),
                    jsonInt64(r, "startedAtMs", 0), jsonInt64(r, "stoppedAtMs", 0),
                    jsonInt64(r, "durationMs", 0), jsonInt64(r, "retentionSec", 0),
                    jsonInt(r, "segmentDurationSec", 4),
                    jsonDumpOr(r, "source", "{}"), jsonStr(r, "error"),
                    jsonInt64(r, "createdAtMs", ts), jsonInt64(r, "updatedAtMs", ts))) {
        return false;
    }
    return stepDone(stmt, "upsertMediaRecording");
}

std::optional<nlohmann::json> MetadataStore::findMediaRecording(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(std::string("SELECT ") + kMediaRecordingCols +
                           " FROM media_recordings WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findMediaRecording", id) ||
        !stepRow(stmt, "findMediaRecording")) {
        return std::nullopt;
    }
    return mediaRecordingRow(stmt);
}

nlohmann::json MetadataStore::listMediaRecordings(const std::string& status,
                                                   const std::string& sessionId,
                                                   int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(std::string("SELECT ") + kMediaRecordingCols +
                           " FROM media_recordings WHERE (?='' OR status=?) "
                           "AND (?='' OR session_id=?) ORDER BY created_at_ms DESC LIMIT ?;");
    if (!stmt || !bindParams(stmt, "listMediaRecordings", status, status, sessionId, sessionId,
                             static_cast<int64_t>(std::max(1, limit)))) {
        return arr;
    }
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) arr.push_back(mediaRecordingRow(stmt));
    rowsFinished(rc, stmt, "listMediaRecordings");
    return arr;
}

bool MetadataStore::deleteMediaRecording(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto del = prepareSql("DELETE FROM media_recordings WHERE id=?;");
    if (!del || !bindParams(del, "deleteMediaRecording", id) ||
        !stepDone(del, "deleteMediaRecording")) {
        return false;
    }
    const int changed = sqlite3_changes(m_db);
    for (const char* sql : {"DELETE FROM media_segments WHERE recording_id=?;",
                            "DELETE FROM media_clip_jobs WHERE recording_id=?;",
                            "DELETE FROM media_event_markers WHERE recording_id=?;"}) {
        auto s = prepareSql(sql);
        if (s && bindParams(s, "deleteMediaRecording.deps", id)) stepDone(s, "deleteMediaRecording.deps");
    }
    return changed > 0;
}

namespace {
const char* kMediaAssetCols =
    "id,kind,recording_id,session_id,stream_id,name,status,playlist_path,storage_prefix,"
    "thumbnail_path,duration_ms,started_at_ms,stopped_at_ms,size_bytes,codec_video,"
    "codec_audio,width,height,tags_json,source_event_id,created_at_ms,updated_at_ms";

nlohmann::json mediaAssetRow(const SqliteStmt& st) {
    return {
        {"id", colText(st, 0)}, {"kind", colText(st, 1)}, {"recordingId", colText(st, 2)},
        {"sessionId", colText(st, 3)}, {"streamId", colText(st, 4)}, {"name", colText(st, 5)},
        {"status", colText(st, 6)}, {"playlistPath", colText(st, 7)},
        {"storagePrefix", colText(st, 8)}, {"thumbnailPath", colText(st, 9)},
        {"durationMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 10))},
        {"startedAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 11))},
        {"stoppedAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 12))},
        {"sizeBytes", static_cast<int64_t>(sqlite3_column_int64(st.get(), 13))},
        {"codecVideo", colText(st, 14)}, {"codecAudio", colText(st, 15)},
        {"width", static_cast<int>(sqlite3_column_int(st.get(), 16))},
        {"height", static_cast<int>(sqlite3_column_int(st.get(), 17))},
        {"tags", parseJsonOr(colText(st, 18), nlohmann::json::array())},
        {"sourceEventId", colText(st, 19)},
        {"createdAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 20))},
        {"updatedAtMs", static_cast<int64_t>(sqlite3_column_int64(st.get(), 21))},
    };
}
} // namespace

bool MetadataStore::upsertMediaAsset(const nlohmann::json& a) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    const std::string cols =
        "id,kind,recording_id,session_id,stream_id,name,status,playlist_path,storage_prefix,"
        "thumbnail_path,duration_ms,started_at_ms,stopped_at_ms,size_bytes,codec_video,"
        "codec_audio,width,height,tags_json,source_event_id,created_at_ms,updated_at_ms";
    auto stmt = prepareSql("INSERT OR REPLACE INTO media_assets (" + cols +
                           ") VALUES (" + sqlPlaceholders(22) + ");");
    if (!stmt) return false;
    if (!bindParams(stmt, "upsertMediaAsset", jsonStr(a, "id"),
                    jsonStr(a, "kind", "recording"), jsonStr(a, "recordingId"),
                    jsonStr(a, "sessionId"), jsonStr(a, "streamId"), jsonStr(a, "name"),
                    jsonStr(a, "status", "ready"), jsonStr(a, "playlistPath"),
                    jsonStr(a, "storagePrefix"), jsonStr(a, "thumbnailPath"),
                    jsonInt64(a, "durationMs", 0), jsonInt64(a, "startedAtMs", 0),
                    jsonInt64(a, "stoppedAtMs", 0), jsonInt64(a, "sizeBytes", 0),
                    jsonStr(a, "codecVideo"), jsonStr(a, "codecAudio"), jsonInt(a, "width", 0),
                    jsonInt(a, "height", 0), jsonDumpOr(a, "tags", "[]"),
                    jsonStr(a, "sourceEventId"), jsonInt64(a, "createdAtMs", ts),
                    jsonInt64(a, "updatedAtMs", ts))) {
        return false;
    }
    return stepDone(stmt, "upsertMediaAsset");
}

std::optional<nlohmann::json> MetadataStore::findMediaAsset(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(std::string("SELECT ") + kMediaAssetCols +
                           " FROM media_assets WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findMediaAsset", id) || !stepRow(stmt, "findMediaAsset")) {
        return std::nullopt;
    }
    return mediaAssetRow(stmt);
}

nlohmann::json MetadataStore::listMediaAssets(const std::string& kind,
                                               const std::string& recordingId,
                                               const std::string& search, int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    const std::string like = "%" + search + "%";
    auto stmt = prepareSql(std::string("SELECT ") + kMediaAssetCols +
                           " FROM media_assets WHERE (?='' OR kind=?) "
                           "AND (?='' OR recording_id=?) AND (?='' OR id LIKE ? OR name LIKE ? "
                           "OR session_id LIKE ? OR stream_id LIKE ?) "
                           "ORDER BY created_at_ms DESC LIMIT ?;");
    if (!stmt || !bindParams(stmt, "listMediaAssets", kind, kind, recordingId, recordingId,
                             search, like, like, like, like,
                             static_cast<int64_t>(std::max(1, limit)))) {
        return arr;
    }
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) arr.push_back(mediaAssetRow(stmt));
    rowsFinished(rc, stmt, "listMediaAssets");
    return arr;
}

bool MetadataStore::deleteMediaAsset(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto del = prepareSql("DELETE FROM media_assets WHERE id=?;");
    if (!del || !bindParams(del, "deleteMediaAsset", id) || !stepDone(del, "deleteMediaAsset")) {
        return false;
    }
    const int changed = sqlite3_changes(m_db);
    auto mar = prepareSql("DELETE FROM media_event_markers WHERE asset_id=?;");
    if (mar && bindParams(mar, "deleteMediaAsset.markers", id)) {
        stepDone(mar, "deleteMediaAsset.markers");
    }
    return changed > 0;
}

bool MetadataStore::upsertMediaSegment(const nlohmann::json& seg) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT OR REPLACE INTO media_segments (recording_id, seq, file_path, storage_key, "
        "start_ms, duration_ms, started_at_ms, size_bytes, keyframe, uploaded) "
        "VALUES (?,?,?,?,?,?,?,?,?,?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "upsertMediaSegment", jsonStr(seg, "recordingId"),
                    jsonInt(seg, "seq", 0), jsonStr(seg, "filePath"),
                    jsonStr(seg, "storageKey"), jsonInt64(seg, "startMs", 0),
                    jsonInt64(seg, "durationMs", 0), jsonInt64(seg, "startedAtMs", 0),
                    jsonInt64(seg, "sizeBytes", 0), jsonBool(seg, "keyframe", true) ? 1 : 0,
                    jsonBool(seg, "uploaded", false) ? 1 : 0)) {
        return false;
    }
    return stepDone(stmt, "upsertMediaSegment");
}

nlohmann::json MetadataStore::listMediaSegments(const std::string& recordingId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT recording_id, seq, file_path, storage_key, start_ms, duration_ms, "
        "started_at_ms, size_bytes, keyframe, uploaded FROM media_segments "
        "WHERE recording_id=? ORDER BY seq ASC;");
    if (!stmt || !bindParams(stmt, "listMediaSegments", recordingId)) return arr;
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({{"recordingId", colText(stmt, 0)},
                       {"seq", static_cast<int>(sqlite3_column_int(stmt, 1))},
                       {"filePath", colText(stmt, 2)}, {"storageKey", colText(stmt, 3)},
                       {"startMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 4))},
                       {"durationMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 5))},
                       {"startedAtMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 6))},
                       {"sizeBytes", static_cast<int64_t>(sqlite3_column_int64(stmt, 7))},
                       {"keyframe", sqlite3_column_int(stmt, 8) != 0},
                       {"uploaded", sqlite3_column_int(stmt, 9) != 0}});
    }
    rowsFinished(rc, stmt, "listMediaSegments");
    return arr;
}

bool MetadataStore::deleteMediaSegmentsForRecording(const std::string& recordingId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM media_segments WHERE recording_id=?;");
    if (!stmt || !bindParams(stmt, "deleteMediaSegmentsForRecording", recordingId)) return false;
    return stepDone(stmt, "deleteMediaSegmentsForRecording");
}

bool MetadataStore::upsertMediaEventMarker(const nlohmann::json& m) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    auto stmt = prepareSql(
        "INSERT OR REPLACE INTO media_event_markers (id, asset_id, recording_id, event_id, "
        "event_type, severity, asset_time_ms, wallclock_ms, label, payload_json, created_at_ms) "
        "VALUES (?,?,?,?,?,?,?,?,?,?,?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "upsertMediaEventMarker", jsonStr(m, "id"), jsonStr(m, "assetId"),
                    jsonStr(m, "recordingId"), jsonStr(m, "eventId"),
                    jsonStr(m, "eventType"), jsonStr(m, "severity", "info"),
                    jsonInt64(m, "assetTimeMs", 0), jsonInt64(m, "wallclockMs", 0),
                    jsonStr(m, "label"), jsonDumpOr(m, "payload", "{}"),
                    jsonInt64(m, "createdAtMs", ts))) {
        return false;
    }
    return stepDone(stmt, "upsertMediaEventMarker");
}

nlohmann::json MetadataStore::listMediaEventMarkers(const std::string& assetId,
                                                     const std::string& recordingId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    auto stmt = prepareSql(
        "SELECT id, asset_id, recording_id, event_id, event_type, severity, asset_time_ms, "
        "wallclock_ms, label, payload_json, created_at_ms FROM media_event_markers "
        "WHERE asset_id=? AND (?='' OR recording_id=?) "
        "ORDER BY asset_time_ms ASC, created_at_ms ASC;");
    if (!stmt || !bindParams(stmt, "listMediaEventMarkers", assetId, recordingId, recordingId)) {
        return arr;
    }
    int rc = SQLITE_OK;
    while ((rc = stmt.step()) == SQLITE_ROW) {
        arr.push_back({{"id", colText(stmt, 0)}, {"assetId", colText(stmt, 1)},
                       {"recordingId", colText(stmt, 2)}, {"eventId", colText(stmt, 3)},
                       {"eventType", colText(stmt, 4)}, {"severity", colText(stmt, 5)},
                       {"assetTimeMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 6))},
                       {"wallclockMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 7))},
                       {"label", colText(stmt, 8)},
                       {"payload", parseJsonOr(colText(stmt, 9), nlohmann::json::object())},
                       {"createdAtMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 10))}});
    }
    rowsFinished(rc, stmt, "listMediaEventMarkers");
    return arr;
}

bool MetadataStore::deleteMediaEventMarkersForAsset(const std::string& assetId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM media_event_markers WHERE asset_id=?;");
    if (!stmt || !bindParams(stmt, "deleteMediaEventMarkersForAsset", assetId)) return false;
    return stepDone(stmt, "deleteMediaEventMarkersForAsset");
}

bool MetadataStore::deleteMediaEventMarkersForRecording(const std::string& recordingId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("DELETE FROM media_event_markers WHERE recording_id=?;");
    if (!stmt || !bindParams(stmt, "deleteMediaEventMarkersForRecording", recordingId)) return false;
    return stepDone(stmt, "deleteMediaEventMarkersForRecording");
}

bool MetadataStore::upsertMediaClipJob(const nlohmann::json& j) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    auto stmt = prepareSql(
        "INSERT OR REPLACE INTO media_clip_jobs (id, recording_id, asset_id, start_ms, end_ms, "
        "pre_roll_ms, post_roll_ms, reason, status, output_asset_id, error, created_at_ms, "
        "updated_at_ms) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?);");
    if (!stmt) return false;
    if (!bindParams(stmt, "upsertMediaClipJob", jsonStr(j, "id"), jsonStr(j, "recordingId"),
                    jsonStr(j, "assetId"), jsonInt64(j, "startMs", 0), jsonInt64(j, "endMs", 0),
                    jsonInt64(j, "preRollMs", 0), jsonInt64(j, "postRollMs", 0),
                    jsonStr(j, "reason"), jsonStr(j, "status", "pending"),
                    jsonStr(j, "outputAssetId"), jsonStr(j, "error"),
                    jsonInt64(j, "createdAtMs", ts), jsonInt64(j, "updatedAtMs", ts))) {
        return false;
    }
    return stepDone(stmt, "upsertMediaClipJob");
}

std::optional<nlohmann::json> MetadataStore::findMediaClipJob(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "SELECT id, recording_id, asset_id, start_ms, end_ms, pre_roll_ms, post_roll_ms, "
        "reason, status, output_asset_id, error, created_at_ms, updated_at_ms "
        "FROM media_clip_jobs WHERE id=?;");
    if (!stmt || !bindParams(stmt, "findMediaClipJob", id) || !stepRow(stmt, "findMediaClipJob")) {
        return std::nullopt;
    }
    return nlohmann::json{
        {"id", colText(stmt, 0)}, {"recordingId", colText(stmt, 1)},
        {"assetId", colText(stmt, 2)},
        {"startMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 3))},
        {"endMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 4))},
        {"preRollMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 5))},
        {"postRollMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 6))},
        {"reason", colText(stmt, 7)}, {"status", colText(stmt, 8)},
        {"outputAssetId", colText(stmt, 9)}, {"error", colText(stmt, 10)},
        {"createdAtMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 11))},
        {"updatedAtMs", static_cast<int64_t>(sqlite3_column_int64(stmt, 12))},
    };
}

nlohmann::json MetadataStore::listMediaClipJobs(const std::string& status,
                                               const std::string& recordingId, int limit) {
    std::vector<std::string> ids;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto stmt = prepareSql(
            "SELECT id FROM media_clip_jobs WHERE (?='' OR status=?) "
            "AND (?='' OR recording_id=?) ORDER BY created_at_ms DESC LIMIT ?;");
        if (!stmt || !bindParams(stmt, "listMediaClipJobs", status, status, recordingId,
                                 recordingId,
                                 static_cast<int64_t>(std::max(1, limit)))) {
            return nlohmann::json::array();
        }
        int rc = SQLITE_OK;
        while ((rc = stmt.step()) == SQLITE_ROW) ids.push_back(colText(stmt, 0));
        rowsFinished(rc, stmt, "listMediaClipJobs");
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& id : ids) {
        if (auto j = findMediaClipJob(id)) arr.push_back(*j);
    }
    return arr;
}

nlohmann::json MetadataStore::getStats() {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto count = [&](const char* sql) -> int64_t {
        auto s = prepareSql(sql);
        if (!s) return 0;
        const int rc = s.step();
        if (rc == SQLITE_ROW) return sqlite3_column_int64(s, 0);
        if (rc != SQLITE_DONE) logStepError(s, rc, "getStats", "read step");
        return 0;
    };
    return {
        {"models", count("SELECT COUNT(*) FROM models;")},
        {"pipelines", count("SELECT COUNT(*) FROM pipelines;")},
        {"streams", count("SELECT COUNT(*) FROM streams;")},
        {"onlineStreams", count("SELECT COUNT(*) FROM streams WHERE status='online';")},
        {"devices", count("SELECT COUNT(*) FROM devices;")},
        {"onlineDevices", count("SELECT COUNT(*) FROM devices WHERE status='online';")},
        {"deviceChannels", count("SELECT COUNT(*) FROM device_channels;")},
        {"policies", count("SELECT COUNT(*) FROM activation_policies;")},
        {"deployments", count("SELECT COUNT(*) FROM deployments;")},
        {"activeDeployments", count("SELECT COUNT(*) FROM deployments WHERE status='running';")},
        {"workers", count("SELECT COUNT(*) FROM workers;")},
        {"events", count("SELECT COUNT(*) FROM events;")},
        {"eventSubscriptions", count("SELECT COUNT(*) FROM event_subscriptions;")},
        {"eventDeliveries", count("SELECT COUNT(*) FROM event_deliveries;")},
        {"hardExamples", count("SELECT COUNT(*) FROM hard_examples;")},
        {"apiKeys", count("SELECT COUNT(*) FROM api_keys WHERE revoked=0;")},
        {"mediaRecordings", count("SELECT COUNT(*) FROM media_recordings;")},
        {"mediaAssets", count("SELECT COUNT(*) FROM media_assets;")},
        {"mediaClips", count("SELECT COUNT(*) FROM media_clip_jobs;")},
    };
}

std::optional<nlohmann::json> MetadataStore::getSetting(const std::string& key) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql("SELECT value_json FROM settings WHERE key=?;");
    if (!stmt) return std::nullopt;
    if (!bindParams(stmt, "getSetting", key)) return std::nullopt;
    const int rc = stmt.step();
    if (rc == SQLITE_ROW) {
        return parseJsonOr(colText(stmt, 0), nlohmann::json::object());
    }
    if (rc != SQLITE_DONE) logStepError(stmt, rc, "getSetting", "read step");
    return std::nullopt;
}

bool MetadataStore::setSetting(const std::string& key, const nlohmann::json& value,
                               const std::string& updatedBy) {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto stmt = prepareSql(
        "INSERT INTO settings (key, value_json, updated_at, updated_by) VALUES (?, ?, ?, ?) "
        "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json, "
        "updated_at=excluded.updated_at, updated_by=excluded.updated_by;");
    if (!stmt) return false;
    if (!bindParams(stmt, "setSetting", key, value.dump(), nowMs(), updatedBy)) return false;
    return stepDone(stmt, "setSetting");
}

std::optional<std::string> MetadataStore::encryptJsonAuth(const nlohmann::json& authObj) const {
    if (!authObj.is_object() || authObj.empty()) return std::string("{}");
    const std::string plain = authObj.dump();
    auto encrypted = m_vault.encrypt(plain);
    if (!encrypted) {
        spdlog::error("CredentialVault encrypt failed; refusing to persist plaintext auth");
        return std::nullopt;
    }
    return encrypted;
}

nlohmann::json MetadataStore::decryptJsonAuth(const std::string& stored,
                                              std::string_view context) const {
    if (stored.empty()) return nlohmann::json::object();
    std::string plain;
    if (!m_vault.decrypt(stored, plain)) {
        if (context.empty()) {
            spdlog::warn("Failed to decrypt stored credentials");
        } else {
            spdlog::warn("Failed to decrypt stored credentials for {}", context);
        }
        return nlohmann::json::object();
    }
    return parseJsonOr(plain, nlohmann::json::object());
}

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
