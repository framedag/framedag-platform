// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>
#include <map>
#include <unordered_map>
#include <utility>

#include "Crypto.h"
#include "Event.h"
#include "PolicyEngine.h"

namespace framedag_cp {

using namespace store_detail;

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


} // namespace framedag_cp
