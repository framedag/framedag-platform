// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <string_view>
#include <unordered_map>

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
    if (sqlite3_exec(m_db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) return false;
    m_active = true;
    return true;
}

bool SqliteTransaction::commit() {
    if (!m_db || !m_active) return false;
    if (sqlite3_exec(m_db, "COMMIT;", nullptr, nullptr, nullptr) != SQLITE_OK) return false;
    m_active = false;
    return true;
}

void SqliteTransaction::rollback() noexcept {
    if (!m_db || !m_active) return;
    sqlite3_exec(m_db, "ROLLBACK;", nullptr, nullptr, nullptr);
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

std::string colText(sqlite3_stmt* stmt, int idx) {
    const unsigned char* t = sqlite3_column_text(stmt, idx);
    if (!t) return {};
    return std::string(reinterpret_cast<const char*>(t),
                       static_cast<size_t>(sqlite3_column_bytes(stmt, idx)));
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

std::unordered_map<std::string, int> computeStreamBoundCounts(sqlite3* db) {
    std::unordered_map<std::string, int> counts;
    SqliteStmt cs;
    if (!cs.prepare(db, "SELECT stream_id, inputs_json FROM deployments;")) return counts;
    while (cs.step() == SQLITE_ROW) {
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
    return counts;
}

bool bindText(sqlite3_stmt* stmt, int idx, std::string_view s) {
    if (!stmt) return false;
    const char* data = s.empty() ? "" : s.data();
    return sqlite3_bind_text(stmt, idx, data, static_cast<int>(s.size()), SQLITE_TRANSIENT) ==
           SQLITE_OK;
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
        return false;
    }
    return true;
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
  created_at INTEGER NOT NULL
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
        "ALTER TABLE models ADD COLUMN runtime TEXT NOT NULL DEFAULT 'onnxruntime';",
        "ALTER TABLE models ADD COLUMN device TEXT NOT NULL DEFAULT 'cpu';",
        "ALTER TABLE models ADD COLUMN precision TEXT NOT NULL DEFAULT 'fp32';",
        "ALTER TABLE models ADD COLUMN backend_options_json TEXT NOT NULL DEFAULT '{}';",
        "ALTER TABLE models ADD COLUMN cache_key TEXT NOT NULL DEFAULT '';",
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
        char* ign = nullptr;
        sqlite3_exec(m_db, sql, nullptr, nullptr, &ign);
        if (ign) sqlite3_free(ign);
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
        char* ign = nullptr;
        sqlite3_exec(m_db, sql, nullptr, nullptr, &ign);
        if (ign) sqlite3_free(ign);
    }

    // Seed admin user if absent
    sqlite3_stmt* checkStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM admin_users WHERE username = ?;", -1,
                           &checkStmt, nullptr) == SQLITE_OK) {
        SqliteStmt g{checkStmt};
        bindText(checkStmt, 1, seedAdminUser);
        if (sqlite3_step(checkStmt) == SQLITE_ROW && sqlite3_column_int(checkStmt, 0) == 0) {
            const std::string pwdHash = framedag_auth::hashPasswordScrypt(seedAdminPassword);
            sqlite3_stmt* ins = nullptr;
            if (sqlite3_prepare_v2(
                    m_db,
                    "INSERT INTO admin_users (id, username, password_hash, role, created_at) "
                    "VALUES (?, ?, ?, 'admin', ?);",
                    -1, &ins, nullptr) == SQLITE_OK) {
                SqliteStmt gi{ins};
                bindText(ins, 1, "usr_" + framedag_auth::randomHex(6));
                bindText(ins, 2, seedAdminUser);
                bindText(ins, 3, pwdHash);
                sqlite3_bind_int64(ins, 4, nowSec());
                sqlite3_step(ins);
            }
        }
    }

    seedDemoPipelinesIfEmpty();
    seedDemoStreamsAndPoliciesIfEmpty();
    seedDemoDevicesIfEmpty();
    return true;
}

void MetadataStore::seedDemoPipelinesIfEmpty() {
    sqlite3_stmt* cnt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM pipelines;", -1, &cnt, nullptr) !=
        SQLITE_OK) {
        return;
    }
    SqliteStmt g{cnt};
    if (sqlite3_step(cnt) != SQLITE_ROW || sqlite3_column_int(cnt, 0) > 0) {
        return;
    }

    const int64_t ts = nowMs();

    nlohmann::json demo1 = {
        {"schema_version", "1.0"},
        {"id", "industrial-defect-demo"},
        {"name", "产线轮廓缺陷检测 + 追踪 + 区域入侵"},
        {"execution_mode", "realtime_stream"},
        {"queue_capacity", 4},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"},
              {"type", "source.test_pattern"},
              {"config", {{"width", 640}, {"height", 360}, {"fps", 15}}}},
             {{"id", "prep"},
              {"type", "cv.preprocess"},
              {"config", {{"blur_kernel", 3}}}},
             {{"id", "contour"},
              {"type", "cv.threshold_contour"},
              {"config", {{"threshold", 150}, {"min_area", 400}, {"label", "part"}}}},
             {{"id", "track"},
              {"type", "track.bytetrack"},
              {"config", {{"track_thresh", 0.4}, {"match_iou", 0.25}, {"max_lost", 15}}}},
             {{"id", "zone"},
              {"type", "rule.polygon_zone"},
              {"config",
               {{"debounce_ms", 2000},
                {"zones",
                 nlohmann::json::array({{{"name", "警戒检测区"},
                                         {"points",
                                          nlohmann::json::array(
                                              {{160, 72}, {500, 72}, {500, 306}, {160, 306}})}}})}}}},
             {{"id", "measure"},
              {"type", "cv.geometry_measure"},
              {"config", {{"mm_per_pixel", 0.25}, {"min_width_mm", 5.0}, {"max_width_mm", 90.0}}}},
             {{"id", "hard"},
              {"type", "sink.hard_example"},
              {"config", {{"min_conf", 0.2}, {"max_conf", 0.95}, {"max_per_min", 15}}}},
             {{"id", "preview"}, {"type", "sink.whip_preview"}, {"config", {}}},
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
        {"schema_version", "1.0"},
        {"id", "python-sandbox-demo"},
        {"name", "混合 CV + Python SHM 边缘缺陷算子"},
        {"execution_mode", "realtime_stream"},
        {"queue_capacity", 4},
        {"nodes",
         nlohmann::json::array({
             {{"id", "src"},
              {"type", "source.test_pattern"},
              {"config", {{"width", 640}, {"height", 360}, {"fps", 10}}}},
             {{"id", "prep"},
              {"type", "cv.preprocess"},
              {"config", {{"blur_kernel", 3}}}},
             {{"id", "py_edge"},
              {"type", "python.sandbox_op"},
              {"config",
               {{"operator", "edge_defect_py"},
                {"edge_threshold", 40},
                {"min_area", 300},
                {"timeout_ms", 2000}}}},
             {{"id", "preview"}, {"type", "sink.whip_preview"}, {"config", {}}},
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
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "INSERT INTO pipelines (id, name, description, current_version, dag_json, "
                "created_at, updated_at) VALUES (?, ?, ?, 1, ?, ?, ?);",
                -1, &s, nullptr) == SQLITE_OK) {
            SqliteStmt gs{s};
            bindText(s, 1, id);
            bindText(s, 2, name);
            bindText(s, 3, desc);
            bindText(s, 4, dagStr);
            sqlite3_bind_int64(s, 5, ts);
            sqlite3_bind_int64(s, 6, ts);
            sqlite3_step(s);
        }
        sqlite3_stmt* sv = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, "
                "created_at) VALUES (?, ?, 1, ?, 'seed', ?);",
                -1, &sv, nullptr) == SQLITE_OK) {
            SqliteStmt gv{sv};
            bindText(sv, 1, "pv_" + framedag_auth::randomHex(6));
            bindText(sv, 2, id);
            bindText(sv, 3, dagStr);
            sqlite3_bind_int64(sv, 4, ts);
            sqlite3_step(sv);
        }
    };

    seedOne("industrial-defect-demo", "产线轮廓缺陷检测 + 追踪 + 区域入侵",
            "OpenCV 轮廓检测 -> ByteTrack 多目标追踪 -> ROI 区域入侵 -> 几何尺寸测量 -> 难例回流",
            demo1);
    seedOne("python-sandbox-demo", "混合 CV + Python SHM 边缘缺陷算子",
            "C++ OpenCV 预处理 + 独立 Python 沙箱共享内存边缘缺陷算子 (支持崩溃自动拉起)", demo2);
}

std::optional<AdminUserRecord> MetadataStore::findUserByUsername(const std::string& username) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, username, password_hash, role, created_at FROM admin_users WHERE username = ?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, username);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, username, password_hash, role, created_at FROM admin_users WHERE id = ?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO admin_users (id, username, password_hash, role, created_at) "
            "VALUES (?, ?, ?, ?, ?) "
            "ON CONFLICT(username) DO UPDATE SET role=excluded.role;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    bindText(stmt, 2, username);
    bindText(stmt, 3, passwordHash);
    bindText(stmt, 4, role);
    sqlite3_bind_int64(stmt, 5, nowSec());
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::insertRefreshSession(const RefreshSessionRecord& rec) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO refresh_sessions (id, user_id, token_hash, family_id, revoked, expires_at, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, rec.id);
    bindText(stmt, 2, rec.userId);
    bindText(stmt, 3, rec.tokenHash);
    bindText(stmt, 4, rec.familyId);
    sqlite3_bind_int(stmt, 5, rec.revoked ? 1 : 0);
    sqlite3_bind_int64(stmt, 6, rec.expiresAt);
    sqlite3_bind_int64(stmt, 7, rec.createdAt > 0 ? rec.createdAt : nowSec());
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<RefreshSessionRecord> MetadataStore::findRefreshSessionByHash(
    const std::string& tokenHash) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, user_id, token_hash, family_id, revoked, expires_at, created_at "
            "FROM refresh_sessions WHERE token_hash = ?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, tokenHash);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE refresh_sessions SET revoked = 1 WHERE id = ?;", -1,
                           &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::revokeRefreshFamily(const std::string& familyId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE refresh_sessions SET revoked = 1 WHERE family_id = ?;",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, familyId);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::insertApiKey(const ApiKeyRecord& rec) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO api_keys (id, name, prefix, secret_hash, scopes_json, expires_at, "
            "revoked, last_used_at, created_by, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, rec.id);
    bindText(stmt, 2, rec.name);
    bindText(stmt, 3, rec.prefix);
    bindText(stmt, 4, rec.secretHash);
    bindText(stmt, 5, nlohmann::json(rec.scopes).dump());
    sqlite3_bind_int64(stmt, 6, rec.expiresAt);
    sqlite3_bind_int(stmt, 7, rec.revoked ? 1 : 0);
    sqlite3_bind_int64(stmt, 8, rec.lastUsedAt);
    bindText(stmt, 9, rec.createdBy);
    sqlite3_bind_int64(stmt, 10, rec.createdAt > 0 ? rec.createdAt : nowSec());
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<ApiKeyRecord> MetadataStore::findApiKeyById(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, prefix, secret_hash, scopes_json, expires_at, revoked, last_used_at, "
            "created_by, created_at FROM api_keys WHERE id = ?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, prefix, secret_hash, scopes_json, expires_at, revoked, last_used_at, "
            "created_by, created_at FROM api_keys ORDER BY created_at DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    SqliteStmt g{stmt};
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return out;
}

bool MetadataStore::touchApiKeyLastUsed(const std::string& id, int64_t ts) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE api_keys SET last_used_at = ? WHERE id = ?;", -1, &stmt,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    sqlite3_bind_int64(stmt, 1, ts);
    bindText(stmt, 2, id);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::revokeApiKey(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE api_keys SET revoked = 1 WHERE id = ?;", -1, &stmt,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::appendAuditLog(const std::string& actor,
                                   const std::string& actorType,
                                   const std::string& action,
                                   const std::string& resource,
                                   const std::string& result,
                                   const std::string& detail) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO audit_logs (actor, actor_type, action, resource, result, detail, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, actor);
    bindText(stmt, 2, actorType);
    bindText(stmt, 3, action);
    bindText(stmt, 4, resource);
    bindText(stmt, 5, result);
    bindText(stmt, 6, detail);
    sqlite3_bind_int64(stmt, 7, nowMs());
    return sqlite3_step(stmt) == SQLITE_DONE;
}

nlohmann::json MetadataStore::listAuditLogs(int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, actor, actor_type, action, resource, result, detail, created_at "
            "FROM audit_logs ORDER BY id DESC LIMIT ?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    SqliteStmt g{stmt};
    sqlite3_bind_int(stmt, 1, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return arr;
}

bool MetadataStore::upsertWorker(const WorkerRecord& w) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO workers (id, host, grpc_port, cpu_cores, memory_total_mb, gpu_info, "
            "backends_json, operators_json, cpu_load, active_deployments, total_fps, uptime_sec, "
            "status, last_seen_ms) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'online', ?) "
            "ON CONFLICT(id) DO UPDATE SET host=excluded.host, grpc_port=excluded.grpc_port, "
            "cpu_cores=excluded.cpu_cores, memory_total_mb=excluded.memory_total_mb, "
            "gpu_info=excluded.gpu_info, backends_json=excluded.backends_json, "
            "operators_json=excluded.operators_json, cpu_load=excluded.cpu_load, "
            "active_deployments=excluded.active_deployments, uptime_sec=excluded.uptime_sec, "
            "status='online', last_seen_ms=excluded.last_seen_ms;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, w.id);
    bindText(stmt, 2, w.host);
    sqlite3_bind_int(stmt, 3, static_cast<int>(w.grpcPort));
    sqlite3_bind_int(stmt, 4, static_cast<int>(w.cpuCores));
    sqlite3_bind_int64(stmt, 5, static_cast<sqlite3_int64>(w.memoryTotalMb));
    bindText(stmt, 6, w.gpuInfo);
    bindText(stmt, 7, w.backends.dump());
    bindText(stmt, 8, w.operators.dump());
    sqlite3_bind_double(stmt, 9, w.cpuLoad);
    sqlite3_bind_int(stmt, 10, w.activeDeployments);
    sqlite3_bind_double(stmt, 11, w.totalFps);
    sqlite3_bind_int64(stmt, 12, w.uptimeSec);
    sqlite3_bind_int64(stmt, 13, w.lastSeenMs > 0 ? w.lastSeenMs : nowMs());
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::updateWorkerHeartbeat(const std::string& workerId,
                                          double cpuLoad,
                                          int activeDeployments,
                                          double totalFps,
                                          int64_t uptimeSec,
                                          int64_t ts) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "UPDATE workers SET cpu_load=?, active_deployments=?, total_fps=?, uptime_sec=?, "
            "status='online', last_seen_ms=? WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    sqlite3_bind_double(stmt, 1, cpuLoad);
    sqlite3_bind_int(stmt, 2, activeDeployments);
    sqlite3_bind_double(stmt, 3, totalFps);
    sqlite3_bind_int64(stmt, 4, uptimeSec);
    sqlite3_bind_int64(stmt, 5, ts);
    bindText(stmt, 6, workerId);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

std::vector<WorkerRecord> MetadataStore::listWorkers() {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<WorkerRecord> out;
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, host, grpc_port, cpu_cores, memory_total_mb, gpu_info, backends_json, "
            "operators_json, cpu_load, active_deployments, total_fps, uptime_sec, status, last_seen_ms "
            "FROM workers ORDER BY id ASC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return out;
    }
    SqliteStmt g{stmt};
    const int64_t curMs = nowMs();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return out;
}

std::optional<WorkerRecord> MetadataStore::findWorker(const std::string& workerId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, host, grpc_port, cpu_cores, memory_total_mb, gpu_info, "
                      "backends_json, operators_json, cpu_load, active_deployments, total_fps, "
                      "uptime_sec, status, last_seen_ms FROM workers WHERE id=?;")) {
        return std::nullopt;
    }
    stmt.bindText(1, workerId);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;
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
        SqliteStmt stmt;
        if (!stmt.prepare(m_db, sql)) return std::nullopt;
        if (bindCutoff) stmt.bindInt64(1, curMs - 20000);
        if (stmt.step() != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO models (id, name, version, task, framework, file_path, sha256, "
            "size_bytes, input_shape_json, output_shape_json, labels_json, runtime, device, "
            "precision, backend_options_json, cache_key, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, m.value("id", ""));
    bindText(stmt, 2, m.value("name", ""));
    bindText(stmt, 3, m.value("version", "v1"));
    bindText(stmt, 4, m.value("task", "detect"));
    bindText(stmt, 5, m.value("framework", "onnx"));
    bindText(stmt, 6, m.value("filePath", ""));
    bindText(stmt, 7, m.value("sha256", ""));
    sqlite3_bind_int64(stmt, 8, m.value<int64_t>("sizeBytes", 0));
    bindText(stmt, 9, m.value("inputShapes", nlohmann::json::array()).dump());
    bindText(stmt, 10, m.value("outputShapes", nlohmann::json::array()).dump());
    bindText(stmt, 11, m.value("labels", nlohmann::json::array()).dump());
    bindText(stmt, 12, m.value("runtime", "onnxruntime"));
    bindText(stmt, 13, m.value("device", "cpu"));
    bindText(stmt, 14, m.value("precision", "fp32"));
    bindText(stmt, 15, m.value("backendOptions", nlohmann::json::object()).dump());
    bindText(stmt, 16, m.value("cacheKey", ""));
    sqlite3_bind_int64(stmt, 17, m.value<int64_t>("createdAt", nowMs()));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<nlohmann::json> MetadataStore::findModel(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, name, version, task, framework, file_path, sha256, size_bytes, "
                      "input_shape_json, output_shape_json, labels_json, runtime, device, "
                      "precision, backend_options_json, cache_key, created_at FROM models "
                      "WHERE id=?;")) {
        return std::nullopt;
    }
    stmt.bindText(1, id);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;

    nlohmann::json bms = nlohmann::json::array();
    SqliteStmt bs;
    if (bs.prepare(m_db,
                   "SELECT id, backend, worker_id, fps, p50_ms, p95_ms, p99_ms, input_width, "
                   "input_height, created_at FROM model_benchmarks WHERE model_id=? "
                   "ORDER BY created_at DESC LIMIT 10;")) {
        bs.bindText(1, id);
        while (bs.step() == SQLITE_ROW) {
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
    }
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"name", colText(stmt, 1)},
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
        {"benchmarks", std::move(bms)},
    };
}

nlohmann::json MetadataStore::listModels() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();

    std::unordered_map<std::string, nlohmann::json> benchmarksByModel;
    {
        SqliteStmt bs;
        if (bs.prepare(m_db,
                       "SELECT model_id, id, backend, worker_id, fps, p50_ms, p95_ms, p99_ms, "
                       "input_width, input_height, created_at FROM model_benchmarks "
                       "ORDER BY model_id ASC, created_at DESC;")) {
            while (bs.step() == SQLITE_ROW) {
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
        }
    }

    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, name, version, task, framework, file_path, sha256, size_bytes, "
                      "input_shape_json, output_shape_json, labels_json, runtime, device, "
                      "precision, backend_options_json, cache_key, created_at "
                      "FROM models ORDER BY created_at DESC;")) {
        return arr;
    }
    while (stmt.step() == SQLITE_ROW) {
        const std::string id = colText(stmt, 0);
        auto bit = benchmarksByModel.find(id);
        nlohmann::json bms =
            bit == benchmarksByModel.end() ? nlohmann::json::array() : bit->second;
        arr.push_back({
            {"id", id},
            {"name", colText(stmt, 1)},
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
            {"benchmarks", std::move(bms)},
        });
    }
    return arr;
}

bool MetadataStore::deleteModel(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    {
        SqliteStmt delBench;
        if (!delBench.prepare(m_db, "DELETE FROM model_benchmarks WHERE model_id=?;")) return false;
        delBench.bindText(1, id);
        if (!delBench.exec()) return false;
    }
    SqliteStmt delModel;
    if (!delModel.prepare(m_db, "DELETE FROM models WHERE id=?;")) return false;
    delModel.bindText(1, id);
    if (!delModel.exec()) return false;
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::insertModelBenchmark(const nlohmann::json& b) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO model_benchmarks (id, model_id, backend, worker_id, fps, p50_ms, p95_ms, "
            "p99_ms, input_width, input_height, created_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, b.value("id", "bm_" + framedag_auth::randomHex(6)));
    bindText(stmt, 2, b.value("modelId", ""));
    bindText(stmt, 3, b.value("backend", "cpu"));
    bindText(stmt, 4, b.value("workerId", ""));
    sqlite3_bind_double(stmt, 5, b.value("fps", 0.0));
    sqlite3_bind_double(stmt, 6, b.value("p50Ms", 0.0));
    sqlite3_bind_double(stmt, 7, b.value("p95Ms", 0.0));
    sqlite3_bind_double(stmt, 8, b.value("p99Ms", 0.0));
    sqlite3_bind_int(stmt, 9, b.value("inputWidth", 640));
    sqlite3_bind_int(stmt, 10, b.value("inputHeight", 640));
    sqlite3_bind_int64(stmt, 11, b.value<int64_t>("createdAt", nowMs()));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

nlohmann::json MetadataStore::listModelBenchmarks(const std::string& modelId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, model_id, backend, worker_id, fps, p50_ms, p95_ms, p99_ms, input_width, "
            "input_height, created_at FROM model_benchmarks WHERE model_id=? ORDER BY created_at DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, modelId);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return arr;
}

bool MetadataStore::insertPipeline(const nlohmann::json& p, const std::string& note) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string id = p.value("id", "");
    const std::string dagStr = p.contains("dag") ? p["dag"].dump() : p.value("dagJson", "{}");
    const int64_t ts = nowMs();

    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    {
        SqliteStmt ins;
        if (!ins.prepare(m_db,
                         "INSERT INTO pipelines (id, name, description, current_version, dag_json, "
                         "created_at, updated_at) VALUES (?, ?, ?, 1, ?, ?, ?);")) {
            return false;
        }
        ins.bindText(1, id);
        ins.bindText(2, p.value("name", id));
        ins.bindText(3, p.value("description", ""));
        ins.bindText(4, dagStr);
        ins.bindInt64(5, ts);
        ins.bindInt64(6, ts);
        if (!ins.exec()) return false;
    }
    {
        SqliteStmt ver;
        if (!ver.prepare(m_db,
                         "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, "
                         "created_at) VALUES (?, ?, 1, ?, ?, ?);")) {
            return false;
        }
        ver.bindText(1, "pv_" + framedag_auth::randomHex(6));
        ver.bindText(2, id);
        ver.bindText(3, dagStr);
        ver.bindText(4, note);
        ver.bindInt64(5, ts);
        if (!ver.exec()) return false;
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
        SqliteStmt s;
        if (!s.prepare(m_db, "SELECT current_version FROM pipelines WHERE id=?;")) return false;
        s.bindText(1, id);
        if (s.step() != SQLITE_ROW) return false;
        curVer = sqlite3_column_int(s, 0);
    }
    const int nextVer = curVer + 1;
    const int64_t ts = nowMs();

    {
        SqliteStmt upd;
        if (!upd.prepare(m_db,
                         "UPDATE pipelines SET name=?, description=?, current_version=?, "
                         "dag_json=?, updated_at=? WHERE id=?;")) {
            return false;
        }
        upd.bindText(1, name);
        upd.bindText(2, description);
        upd.bindInt(3, nextVer);
        upd.bindText(4, dagJson);
        upd.bindInt64(5, ts);
        upd.bindText(6, id);
        if (!upd.exec()) return false;
    }
    {
        SqliteStmt ver;
        if (!ver.prepare(m_db,
                         "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, "
                         "created_at) VALUES (?, ?, ?, ?, ?, ?);")) {
            return false;
        }
        ver.bindText(1, "pv_" + framedag_auth::randomHex(6));
        ver.bindText(2, id);
        ver.bindInt(3, nextVer);
        ver.bindText(4, dagJson);
        ver.bindText(5, note);
        ver.bindInt64(6, ts);
        if (!ver.exec()) return false;
    }
    return tx.commit();
}

std::optional<nlohmann::json> MetadataStore::findPipeline(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, name, description, current_version, dag_json, created_at, "
                      "updated_at FROM pipelines WHERE id=?;")) {
        return std::nullopt;
    }
    stmt.bindText(1, id);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, description, current_version, dag_json, created_at, updated_at "
            "FROM pipelines ORDER BY updated_at DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    SqliteStmt g{stmt};
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return arr;
}

bool MetadataStore::deletePipeline(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    {
        SqliteStmt delVer;
        if (!delVer.prepare(m_db, "DELETE FROM pipeline_versions WHERE pipeline_id=?;")) {
            return false;
        }
        delVer.bindText(1, id);
        if (!delVer.exec()) return false;
    }
    SqliteStmt del;
    if (!del.prepare(m_db, "DELETE FROM pipelines WHERE id=?;")) return false;
    del.bindText(1, id);
    if (!del.exec()) return false;
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

bool MetadataStore::insertDeployment(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    const std::string dagStr = d.contains("dag") ? d["dag"].dump() : d.value("dagJson", "{}");
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO deployments (id, name, pipeline_id, worker_id, status, dag_json, "
            "stream_id, policy_id, activation_state, activation_reason, manual_override_json, "
            "created_at, updated_at, inputs_json) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, d.value("id", ""));
    bindText(stmt, 2, d.value("name", ""));
    bindText(stmt, 3, d.value("pipelineId", ""));
    bindText(stmt, 4, d.value("workerId", ""));
    bindText(stmt, 5, d.value("status", "stopped"));
    bindText(stmt, 6, dagStr);
    bindText(stmt, 7, d.value("streamId", ""));
    bindText(stmt, 8, d.value("policyId", ""));
    bindText(stmt, 9, d.value("activationState", "ACTIVE"));
    bindText(stmt, 10, d.value("activationReason", "always_active"));
    bindText(stmt, 11, d.value("manualOverride", nlohmann::json::object()).dump());
    sqlite3_bind_int64(stmt, 12, ts);
    sqlite3_bind_int64(stmt, 13, ts);
    bindText(stmt, 14,
             d.contains("inputs") && d["inputs"].is_array() ? d["inputs"].dump() : "[]");
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::updateDeploymentStatus(const std::string& id, const std::string& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE deployments SET status=?, updated_at=? WHERE id=?;", -1,
                           &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, status);
    sqlite3_bind_int64(stmt, 2, nowMs());
    bindText(stmt, 3, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentDag(const std::string& id, const std::string& dagJson) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE deployments SET dag_json=?, updated_at=? WHERE id=?;", -1,
                           &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, dagJson);
    sqlite3_bind_int64(stmt, 2, nowMs());
    bindText(stmt, 3, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentPolicy(const std::string& id,
                                           const std::string& policyId,
                                           const std::string& streamId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const char* sql = streamId.empty()
                          ? "UPDATE deployments SET policy_id=?, updated_at=? WHERE id=?;"
                          : "UPDATE deployments SET policy_id=?, stream_id=?, updated_at=? WHERE id=?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    SqliteStmt g{stmt};
    bindText(stmt, 1, policyId);
    if (streamId.empty()) {
        sqlite3_bind_int64(stmt, 2, nowMs());
        bindText(stmt, 3, id);
    } else {
        bindText(stmt, 2, streamId);
        sqlite3_bind_int64(stmt, 3, nowMs());
        bindText(stmt, 4, id);
    }
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentOverride(const std::string& id,
                                             const nlohmann::json& overrideJson) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db, "UPDATE deployments SET manual_override_json=?, updated_at=? WHERE id=?;", -1,
            &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, overrideJson.dump());
    sqlite3_bind_int64(stmt, 2, nowMs());
    bindText(stmt, 3, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateDeploymentActivation(const std::string& id,
                                               const std::string& state,
                                               const std::string& reason) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "UPDATE deployments SET activation_state=?, activation_reason=?, updated_at=? WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, state);
    bindText(stmt, 2, reason);
    sqlite3_bind_int64(stmt, 3, nowMs());
    bindText(stmt, 4, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

std::optional<nlohmann::json> MetadataStore::findDeployment(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, name, pipeline_id, worker_id, status, dag_json, stream_id, "
                      "policy_id, activation_state, activation_reason, manual_override_json, "
                      "created_at, updated_at, inputs_json FROM deployments WHERE id=?;")) {
        return std::nullopt;
    }
    stmt.bindText(1, id);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;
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
    };
}

nlohmann::json MetadataStore::listDeployments() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, pipeline_id, worker_id, status, dag_json, stream_id, policy_id, "
            "activation_state, activation_reason, manual_override_json, created_at, updated_at, "
            "inputs_json FROM deployments ORDER BY updated_at DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    SqliteStmt g{stmt};
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
        });
    }
    return arr;
}

bool MetadataStore::deleteDeployment(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM deployments WHERE id=?;", -1, &stmt, nullptr) !=
        SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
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

struct EventBind {
    enum Type { Text, Int, Double } type;
    std::string s;
    int64_t i = 0;
    double d = 0.0;
};

EventBind textBind(const std::string& v)
{
    return EventBind{EventBind::Text, v, 0, 0.0};
}
EventBind intBind(int64_t v)
{
    return EventBind{EventBind::Int, {}, v, 0.0};
}
EventBind doubleBind(double v)
{
    return EventBind{EventBind::Double, {}, 0, v};
}

void bindEventParams(sqlite3_stmt* stmt, const std::vector<EventBind>& binds, int startIdx = 1)
{
    int idx = startIdx;
    for (const auto& p : binds) {
        switch (p.type) {
            case EventBind::Text: bindText(stmt, idx, p.s); break;
            case EventBind::Int: sqlite3_bind_int64(stmt, idx, p.i); break;
            case EventBind::Double: sqlite3_bind_double(stmt, idx, p.d); break;
        }
        ++idx;
    }
}

void appendEqFilter(std::string& where,
                    std::vector<EventBind>& binds,
                    const char* column,
                    const std::string& value)
{
    if (value.empty()) return;
    where += " AND ";
    where += column;
    where += "=?";
    binds.push_back(textBind(value));
}

void buildEventWhere(const EventQuery& q, std::string& where, std::vector<EventBind>& binds)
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

nlohmann::json eventRowJson(sqlite3_stmt* stmt, bool includeSnapshotPath)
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

nlohmann::json subscriptionRowJson(sqlite3_stmt* stmt, bool includeSecret,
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT OR REPLACE INTO events (id, deployment_id, pipeline_id, worker_id, kind, "
            "severity, label, confidence, payload_json, snapshot_path, image_width, image_height, "
            "is_hard_example, feedback, created_at_ms, schema_version, event_type, category, "
            "source_runtime, source_backend, source_precision, operator_type, node_id, "
            "pipeline_version, frame_id, stream_id, group_key, subject, object_count, value, unit, "
            "tags_json, artifacts_json, model_id, duration_us, trace_id, notify) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, "
            "?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    const std::string kind = ev.value("kind", "custom");
    std::string eventType = ev.value("eventType", ev.value("event_type", ""));
    std::string category = ev.value("category", "");
    if (eventType.empty()) {
        eventType = framedag_core::canonicalEventTypeFromKind(kind, category);
    }
    if (category.empty()) category = framedag_core::inferEventCategory(eventType);
    const int64_t ts = ev.value<int64_t>("timestampMs", nowMs());
    bindText(stmt, 1, ev.value("id", ""));
    bindText(stmt, 2, ev.value("deploymentId", ""));
    bindText(stmt, 3, ev.value("pipelineId", ""));
    bindText(stmt, 4, ev.value("workerId", ""));
    bindText(stmt, 5, kind);
    bindText(stmt, 6, ev.value("severity", "warning"));
    bindText(stmt, 7, ev.value("label", ""));
    sqlite3_bind_double(stmt, 8, ev.value("confidence", 0.0));
    const std::string payloadDump =
        ev.contains("payload") ? ev["payload"].dump() : ev.value("payloadJson", "{}");
    bindText(stmt, 9, payloadDump);
    bindText(stmt, 10, ev.value("snapshotPath", ""));
    sqlite3_bind_int(stmt, 11, ev.value("imageWidth", 0));
    sqlite3_bind_int(stmt, 12, ev.value("imageHeight", 0));
    sqlite3_bind_int(stmt, 13, ev.value("isHardExample", false) ? 1 : 0);
    bindText(stmt, 14, ev.value("feedback", ""));
    sqlite3_bind_int64(stmt, 15, ts);
    bindText(stmt, 16, ev.value("schemaVersion", "1.0"));
    bindText(stmt, 17, eventType);
    bindText(stmt, 18, category);
    bindText(stmt, 19, ev.value("sourceRuntime", ""));
    bindText(stmt, 20, ev.value("sourceBackend", ""));
    bindText(stmt, 21, ev.value("sourcePrecision", ""));
    bindText(stmt, 22, ev.value("operatorType", ""));
    bindText(stmt, 23, ev.value("nodeId", ""));
    bindText(stmt, 24, ev.value("pipelineVersion", ""));
    sqlite3_bind_int64(stmt, 25, ev.value<int64_t>("frameId", 0));
    bindText(stmt, 26, ev.value("streamId", ""));
    bindText(stmt, 27, ev.value("groupKey", ""));
    bindText(stmt, 28, ev.value("subject", ""));
    sqlite3_bind_int(stmt, 29, ev.value("objectCount", 0));
    sqlite3_bind_double(stmt, 30, ev.value("value", 0.0));
    bindText(stmt, 31, ev.value("unit", ""));
    bindText(stmt, 32,
             ev.contains("tags") ? ev["tags"].dump() : ev.value("tagsJson", "[]"));
    bindText(stmt, 33, ev.contains("artifacts") ? ev["artifacts"].dump()
                                                : ev.value("artifactsJson", "[]"));
    bindText(stmt, 34, ev.value("modelId", ""));
    sqlite3_bind_int64(stmt, 35, ev.value<int64_t>("durationUs", 0));
    bindText(stmt, 36, ev.value("traceId", ""));
    sqlite3_bind_int(stmt, 37, ev.value("notify", true) ? 1 : 0);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<nlohmann::json> MetadataStore::findEvent(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    const std::string sql = std::string("SELECT ") + kEventSelectCols +
                            " FROM events WHERE id=?;";
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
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
    std::vector<EventBind> binds;
    buildEventWhere(q, where, binds);

    if (totalOut) {
        sqlite3_stmt* cnt = nullptr;
        const std::string countSql = "SELECT COUNT(*) FROM events" + where + ";";
        if (sqlite3_prepare_v2(m_db, countSql.c_str(), -1, &cnt, nullptr) == SQLITE_OK) {
            SqliteStmt gc{cnt};
            bindEventParams(cnt, binds);
            *totalOut = sqlite3_step(cnt) == SQLITE_ROW ? sqlite3_column_int(cnt, 0) : 0;
        } else {
            *totalOut = 0;
        }
    }

    const int limit = std::clamp(q.limit, 1, 5000);
    const int offset = std::max(0, q.offset);
    const bool asc = q.order == "asc" || q.order == "ASC";
    std::string sql = std::string("SELECT ") + kEventSelectCols + " FROM events" + where +
                      (asc ? " ORDER BY created_at_ms ASC" : " ORDER BY created_at_ms DESC") +
                      " LIMIT ? OFFSET ?;";
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return arr;
    SqliteStmt g{stmt};
    bindEventParams(stmt, binds);
    sqlite3_bind_int(stmt, static_cast<int>(binds.size()) + 1, limit);
    sqlite3_bind_int(stmt, static_cast<int>(binds.size()) + 2, offset);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        arr.push_back(eventRowJson(stmt, false));
    }
    return arr;
}

nlohmann::json MetadataStore::queryEventStats(const EventQuery& q, int64_t bucketMs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string where;
    std::vector<EventBind> binds;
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
        sqlite3_stmt* stmt = nullptr;
        const std::string sql =
            "SELECT COUNT(*), COALESCE(AVG(confidence), 0), COALESCE(MIN(confidence), 0), "
            "COALESCE(MAX(confidence), 0) FROM events" + where + ";";
        if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            SqliteStmt g{stmt};
            bindEventParams(stmt, binds);
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                out["total"] = sqlite3_column_int64(stmt, 0);
                out["confidence"] = {
                    {"avg", sqlite3_column_double(stmt, 1)},
                    {"min", sqlite3_column_double(stmt, 2)},
                    {"max", sqlite3_column_double(stmt, 3)},
                };
            }
        }
    }

    auto runGroup = [&](const char* selectSql, const char* groupBySql, int cols,
                        const std::function<nlohmann::json(sqlite3_stmt*)>& rowFn)
        -> nlohmann::json {
        nlohmann::json arr = nlohmann::json::array();
        const std::string sql = std::string("SELECT ") + selectSql + " FROM events" + where +
                                " GROUP BY " + groupBySql + " ORDER BY cnt DESC LIMIT 50;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return arr;
        SqliteStmt g{stmt};
        bindEventParams(stmt, binds);
        (void)cols;
        while (sqlite3_step(stmt) == SQLITE_ROW) arr.push_back(rowFn(stmt));
        return arr;
    };

    out["byEventType"] = runGroup(
        "event_type, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "event_type", 3,
        [](sqlite3_stmt* s) {
            return nlohmann::json{{"eventType", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["byCategory"] = runGroup(
        "category, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "category", 3,
        [](sqlite3_stmt* s) {
            return nlohmann::json{{"category", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["bySeverity"] = runGroup(
        "severity, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "severity", 3,
        [](sqlite3_stmt* s) {
            return nlohmann::json{{"severity", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["byKind"] = runGroup(
        "kind, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "kind", 3,
        [](sqlite3_stmt* s) {
            return nlohmann::json{{"kind", colText(s, 0)},
                                  {"count", sqlite3_column_int64(s, 1)},
                                  {"avgConfidence", sqlite3_column_double(s, 2)}};
        });
    out["bySource"] = runGroup(
        "source_runtime, source_backend, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)",
        "source_runtime, source_backend", 4, [](sqlite3_stmt* s) {
            return nlohmann::json{{"runtime", colText(s, 0)},
                                  {"backend", colText(s, 1)},
                                  {"count", sqlite3_column_int64(s, 2)},
                                  {"avgConfidence", sqlite3_column_double(s, 3)}};
        });
    out["byNode"] = runGroup(
        "node_id, operator_type, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0), "
        "COALESCE(AVG(duration_us), 0)",
        "node_id, operator_type", 5, [](sqlite3_stmt* s) {
            return nlohmann::json{{"nodeId", colText(s, 0)},
                                  {"operatorType", colText(s, 1)},
                                  {"count", sqlite3_column_int64(s, 2)},
                                  {"avgConfidence", sqlite3_column_double(s, 3)},
                                  {"avgDurationUs", sqlite3_column_double(s, 4)}};
        });
    out["byLabel"] = runGroup(
        "label, COUNT(*) AS cnt, COALESCE(AVG(confidence), 0)", "label", 3,
        [](sqlite3_stmt* s) {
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
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            SqliteStmt g{stmt};
            sqlite3_bind_int64(stmt, 1, bucket);
            sqlite3_bind_int64(stmt, 2, bucket);
            bindEventParams(stmt, binds, 3);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                arr.push_back({{"bucketMs", sqlite3_column_int64(stmt, 0)},
                               {"count", sqlite3_column_int64(stmt, 1)}});
            }
        }
        out["timeline"] = std::move(arr);
    }
    return out;
}

bool MetadataStore::deleteEvent(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM events WHERE id=?;", -1, &stmt, nullptr) !=
        SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateEventFeedback(const std::string& id,
                                        const std::string& feedback,
                                        bool markHardExample) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    const char* sql = markHardExample
                          ? "UPDATE events SET feedback=?, is_hard_example=1 WHERE id=?;"
                          : "UPDATE events SET feedback=? WHERE id=?;";
    if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
    SqliteStmt g{stmt};
    bindText(stmt, 1, feedback);
    bindText(stmt, 2, id);
    sqlite3_step(stmt);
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT OR REPLACE INTO event_subscriptions (id, name, url, secret_cipher, enabled, "
            "event_types_json, categories_json, min_severity, deployment_id, headers_json, "
            "timeout_ms, max_attempts, created_at_ms, updated_at_ms) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    const int64_t ts = nowMs();
    bindText(stmt, 1, sub.value("id", "sub_" + framedag_auth::randomHex(6)));
    bindText(stmt, 2, sub.value("name", "webhook"));
    bindText(stmt, 3, sub.value("url", ""));
    bindText(stmt, 4, secretCipher);
    sqlite3_bind_int(stmt, 5, sub.value("enabled", true) ? 1 : 0);
    bindText(stmt, 6, sub.contains("eventTypes") ? sub["eventTypes"].dump()
                                                 : sub.value("eventTypesJson", "[]"));
    bindText(stmt, 7, sub.contains("categories") ? sub["categories"].dump()
                                                 : sub.value("categoriesJson", "[]"));
    bindText(stmt, 8, sub.value("minSeverity", "info"));
    bindText(stmt, 9, sub.value("deploymentId", ""));
    bindText(stmt, 10, sub.contains("headers") ? sub["headers"].dump()
                                               : sub.value("headersJson", "{}"));
    sqlite3_bind_int(stmt, 11, std::max(100, sub.value("timeoutMs", 3000)));
    sqlite3_bind_int(stmt, 12, std::max(1, sub.value("maxAttempts", 3)));
    sqlite3_bind_int64(stmt, 13, sub.value<int64_t>("createdAtMs", ts));
    sqlite3_bind_int64(stmt, 14, sub.value<int64_t>("updatedAtMs", ts));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<nlohmann::json> MetadataStore::findEventSubscription(const std::string& id,
                                                                   bool includeSecret) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, url, secret_cipher, enabled, event_types_json, categories_json, "
            "min_severity, deployment_id, headers_json, timeout_ms, max_attempts, created_at_ms, "
            "updated_at_ms FROM event_subscriptions WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
    return subscriptionRowJson(stmt, includeSecret, m_vault);
}

nlohmann::json MetadataStore::listEventSubscriptions(bool includeSecret) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, url, secret_cipher, enabled, event_types_json, categories_json, "
            "min_severity, deployment_id, headers_json, timeout_ms, max_attempts, created_at_ms, "
            "updated_at_ms FROM event_subscriptions ORDER BY created_at_ms DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    SqliteStmt g{stmt};
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        arr.push_back(subscriptionRowJson(stmt, includeSecret, m_vault));
    }
    return arr;
}

bool MetadataStore::updateEventSubscription(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string sql = "UPDATE event_subscriptions SET updated_at_ms=?";
    std::vector<EventBind> binds;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return false;
    SqliteStmt g{stmt};
    bindEventParams(stmt, binds);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::deleteEventSubscription(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM event_subscriptions WHERE id=?;", -1, &stmt,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertEventDelivery(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT OR REPLACE INTO event_deliveries (id, event_id, endpoint_id, event_type, "
            "status, attempts, http_status, response_body, error, created_at_ms, delivered_at_ms) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, d.value("id", "dl_" + framedag_auth::randomHex(6)));
    bindText(stmt, 2, d.value("eventId", ""));
    bindText(stmt, 3, d.value("endpointId", ""));
    bindText(stmt, 4, d.value("eventType", ""));
    bindText(stmt, 5, d.value("status", "pending"));
    sqlite3_bind_int(stmt, 6, d.value("attempts", 0));
    sqlite3_bind_int(stmt, 7, d.value("httpStatus", 0));
    bindText(stmt, 8, d.value("responseBody", ""));
    bindText(stmt, 9, d.value("error", ""));
    sqlite3_bind_int64(stmt, 10, d.value<int64_t>("createdAtMs", nowMs()));
    sqlite3_bind_int64(stmt, 11, d.value<int64_t>("deliveredAtMs", 0));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::updateEventDelivery(const std::string& id,
                                        const std::string& status,
                                        int attempts,
                                        int httpStatus,
                                        const std::string& responseBody,
                                        const std::string& error,
                                        int64_t deliveredAtMs) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "UPDATE event_deliveries SET status=?, attempts=?, http_status=?, response_body=?, "
            "error=?, delivered_at_ms=? WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, status);
    sqlite3_bind_int(stmt, 2, attempts);
    sqlite3_bind_int(stmt, 3, httpStatus);
    bindText(stmt, 4, responseBody);
    bindText(stmt, 5, error);
    sqlite3_bind_int64(stmt, 6, deliveredAtMs);
    bindText(stmt, 7, id);
    sqlite3_step(stmt);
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return arr;
    SqliteStmt g{stmt};
    int idx = 1;
    if (!eventId.empty()) bindText(stmt, idx++, eventId);
    if (!endpointId.empty()) bindText(stmt, idx++, endpointId);
    sqlite3_bind_int(stmt, idx, std::clamp(limit, 1, 1000));
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return arr;
}

bool MetadataStore::insertHardExample(const nlohmann::json& ex) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT OR REPLACE INTO hard_examples (id, event_id, pipeline_id, deployment_id, "
            "label, confidence, image_path, image_width, image_height, annotations_json, status, "
            "created_at_ms) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, ex.value("id", "hx_" + framedag_auth::randomHex(6)));
    bindText(stmt, 2, ex.value("eventId", ""));
    bindText(stmt, 3, ex.value("pipelineId", ""));
    bindText(stmt, 4, ex.value("deploymentId", ""));
    bindText(stmt, 5, ex.value("label", "unknown"));
    sqlite3_bind_double(stmt, 6, ex.value("confidence", 0.0));
    bindText(stmt, 7, ex.value("imagePath", ""));
    sqlite3_bind_int(stmt, 8, ex.value("imageWidth", 0));
    sqlite3_bind_int(stmt, 9, ex.value("imageHeight", 0));
    bindText(stmt, 10,
             ex.contains("annotations") ? ex["annotations"].dump()
                                        : ex.value("annotationsJson", "{}"));
    bindText(stmt, 11, ex.value("status", "pending"));
    sqlite3_bind_int64(stmt, 12, ex.value<int64_t>("timestampMs", nowMs()));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<nlohmann::json> MetadataStore::findHardExample(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, event_id, pipeline_id, deployment_id, label, confidence, image_path, "
            "image_width, image_height, annotations_json, status, created_at_ms "
            "FROM hard_examples WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return arr;
    SqliteStmt g{stmt};
    int idx = 1;
    if (!status.empty()) bindText(stmt, idx++, status);
    sqlite3_bind_int(stmt, idx, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return arr;
}

bool MetadataStore::updateHardExampleStatus(const std::string& id, const std::string& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE hard_examples SET status=? WHERE id=?;", -1, &stmt,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, status);
    bindText(stmt, 2, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

void MetadataStore::seedDemoStreamsAndPoliciesIfEmpty() {
    const int64_t ts = nowMs();
    {
        sqlite3_stmt* cnt = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM streams;", -1, &cnt, nullptr) ==
            SQLITE_OK) {
            SqliteStmt g{cnt};
            if (sqlite3_step(cnt) == SQLITE_ROW && sqlite3_column_int(cnt, 0) == 0) {
                auto seedStream = [&](const std::string& id, const std::string& name,
                                      const std::string& desc, const std::string& lifecycle,
                                      int preRoll, const std::string& tagsJson) {
                    sqlite3_stmt* s = nullptr;
                    if (sqlite3_prepare_v2(
                            m_db,
                            "INSERT INTO streams (id, name, description, protocol, uri, auth_json, "
                            "ingest_mode, lifecycle_mode, idle_timeout_sec, pre_roll_sec, "
                            "reconnect_json, extra_json, probe_info_json, tags_json, worker_id, "
                            "status, fps, width, height, codec, created_at, updated_at) "
                            "VALUES (?, ?, ?, 'test_pattern', 'synth://conveyor', '{}', 'pull', ?, "
                            "30, ?, '{\"initial_ms\":1000,\"max_ms\":30000,\"max_retries\":0}', "
                            "'{\"width\":640,\"height\":360,\"target_fps\":15}', '{}', ?, '', "
                            "'idle', 15, 640, 360, 'raw_synth', ?, ?);",
                            -1, &s, nullptr) == SQLITE_OK) {
                        SqliteStmt gs{s};
                        bindText(s, 1, id);
                        bindText(s, 2, name);
                        bindText(s, 3, desc);
                        bindText(s, 4, lifecycle);
                        sqlite3_bind_int(s, 5, preRoll);
                        bindText(s, 6, tagsJson);
                        sqlite3_bind_int64(s, 7, ts);
                        sqlite3_bind_int64(s, 8, ts);
                        sqlite3_step(s);
                    }
                };
                seedStream("stream-conveyor-demo", "1号产线传送带 (合成流)",
                           "内置工业传送带测试源，常驻拉流并保留 3 秒 Pre-roll 预录缓冲",
                           "always_on", 3, R"(["产线","demo"])");
                seedStream("stream-entrance-demo", "园区大门通道 (按需流)",
                           "按需拉流演示源，仅在策略激活或预览时解码", "on_demand", 0,
                           R"(["安防","demo"])");
            }
        }
    }
    {
        sqlite3_stmt* cnt = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM activation_policies;", -1, &cnt,
                               nullptr) == SQLITE_OK) {
            SqliteStmt g{cnt};
            if (sqlite3_step(cnt) == SQLITE_ROW && sqlite3_column_int(cnt, 0) == 0) {
                auto seedPol = [&](const std::string& id, const std::string& name,
                                   const std::string& desc, const std::string& actionMode,
                                   int activeFps, int standbyFps, const std::string& logic,
                                   const nlohmann::json& rules) {
                    sqlite3_stmt* s = nullptr;
                    if (sqlite3_prepare_v2(
                            m_db,
                            "INSERT INTO activation_policies (id, name, description, timezone, "
                            "action_mode, active_fps, standby_fps, logic, rules_json, created_at, "
                            "updated_at) VALUES (?, ?, ?, 'Asia/Shanghai', ?, ?, ?, ?, ?, ?, ?);",
                            -1, &s, nullptr) == SQLITE_OK) {
                        SqliteStmt gs{s};
                        bindText(s, 1, id);
                        bindText(s, 2, name);
                        bindText(s, 3, desc);
                        bindText(s, 4, actionMode);
                        sqlite3_bind_int(s, 5, activeFps);
                        sqlite3_bind_int(s, 6, standbyFps);
                        bindText(s, 7, logic);
                        bindText(s, 8, rules.dump());
                        sqlite3_bind_int64(s, 9, ts);
                        sqlite3_bind_int64(s, 10, ts);
                        sqlite3_step(s);
                    }
                };
                seedPol("pol-always-on", "7×24 全时生效", "全天候持续全速推理并上报所有告警事件",
                        "compute_gate", 15, 0, "ANY", nlohmann::json::array());
                seedPol("pol-smart-guard", "夜间布防 + 事件/运动智能唤醒",
                        "夜间 20:00–07:30 或收到 PLC/门禁事件或检测到画面运动时立即唤醒推理",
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
}

bool MetadataStore::insertStream(const nlohmann::json& s) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto authCipher = encryptJsonAuth(s.value("auth", nlohmann::json::object()));
    if (!authCipher) return false;
    const int64_t ts = nowMs();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO streams (id, name, description, protocol, uri, auth_json, ingest_mode, "
            "lifecycle_mode, idle_timeout_sec, pre_roll_sec, reconnect_json, extra_json, "
            "probe_info_json, tags_json, worker_id, device_id, channel_id, stream_profile, "
            "inherit_device_auth, status, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'registered', ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, s.value("id", ""));
    bindText(stmt, 2, s.value("name", s.value("id", "")));
    bindText(stmt, 3, s.value("description", ""));
    bindText(stmt, 4, s.value("protocol", "rtsp"));
    bindText(stmt, 5, s.value("uri", ""));
    bindText(stmt, 6, *authCipher);
    bindText(stmt, 7, s.value("ingestMode", s.value("protocol", "") == "whep" ? "webrtc" : "pull"));
    bindText(stmt, 8, s.value("lifecycleMode", "on_demand"));
    sqlite3_bind_int(stmt, 9, s.value("idleTimeoutSec", 30));
    sqlite3_bind_int(stmt, 10, s.value("preRollSec", 0));
    bindText(stmt, 11, s.value("reconnect", nlohmann::json{{"initial_ms", 1000}, {"max_ms", 30000}, {"max_retries", 0}}).dump());
    bindText(stmt, 12, s.value("extra", nlohmann::json::object()).dump());
    bindText(stmt, 13, s.value("probeInfo", nlohmann::json::object()).dump());
    bindText(stmt, 14, s.value("tags", nlohmann::json::array()).dump());
    bindText(stmt, 15, s.value("workerId", ""));
    bindText(stmt, 16, s.value("deviceId", ""));
    bindText(stmt, 17, s.value("channelId", ""));
    bindText(stmt, 18, s.value("streamProfile", "custom"));
    sqlite3_bind_int(stmt, 19, s.value("inheritDeviceAuth", false) ? 1 : 0);
    sqlite3_bind_int64(stmt, 20, ts);
    sqlite3_bind_int64(stmt, 21, ts);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::updateStream(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    SqliteStmt sel;
    if (!sel.prepare(m_db,
                     "SELECT name, description, protocol, uri, auth_json, ingest_mode, "
                     "lifecycle_mode, idle_timeout_sec, pre_roll_sec, reconnect_json, extra_json, "
                     "tags_json, worker_id, device_id, channel_id, stream_profile, "
                     "inherit_device_auth FROM streams WHERE id=?;")) {
        return false;
    }
    sel.bindText(1, id);
    if (sel.step() != SQLITE_ROW) return false;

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

    SqliteStmt upd;
    if (!upd.prepare(m_db,
                     "UPDATE streams SET name=?, description=?, protocol=?, uri=?, auth_json=?, "
                     "ingest_mode=?, lifecycle_mode=?, idle_timeout_sec=?, pre_roll_sec=?, "
                     "reconnect_json=?, extra_json=?, tags_json=?, worker_id=?, device_id=?, "
                     "channel_id=?, stream_profile=?, inherit_device_auth=?, updated_at=? "
                     "WHERE id=?;")) {
        return false;
    }
    upd.bindText(1, jsonStr(patch, "name", jsonStr(existing, "name")));
    upd.bindText(2, jsonStr(patch, "description", jsonStr(existing, "description")));
    upd.bindText(3, jsonStr(patch, "protocol", jsonStr(existing, "protocol", "rtsp")));
    upd.bindText(4, jsonStr(patch, "uri", jsonStr(existing, "uri")));
    upd.bindText(5, *authCipher);
    upd.bindText(6, jsonStr(patch, "ingestMode", jsonStr(existing, "ingestMode", "pull")));
    upd.bindText(7, jsonStr(patch, "lifecycleMode", jsonStr(existing, "lifecycleMode", "on_demand")));
    upd.bindInt(8, jsonInt(patch, "idleTimeoutSec", jsonInt(existing, "idleTimeoutSec", 30)));
    upd.bindInt(9, jsonInt(patch, "preRollSec", jsonInt(existing, "preRollSec", 0)));
    upd.bindText(10, jsonValueOr(patch, "reconnect", jsonValueOr(existing, "reconnect",
                                                                 nlohmann::json::object()))
                          .dump());
    upd.bindText(11, jsonValueOr(patch, "extra", jsonValueOr(existing, "extra",
                                                             nlohmann::json::object()))
                          .dump());
    upd.bindText(12, jsonValueOr(patch, "tags", jsonValueOr(existing, "tags",
                                                            nlohmann::json::array()))
                          .dump());
    upd.bindText(13, jsonStr(patch, "workerId", jsonStr(existing, "workerId")));
    upd.bindText(14, jsonStr(patch, "deviceId", jsonStr(existing, "deviceId")));
    upd.bindText(15, jsonStr(patch, "channelId", jsonStr(existing, "channelId")));
    upd.bindText(16, jsonStr(patch, "streamProfile", jsonStr(existing, "streamProfile", "custom")));
    upd.bindInt(17, jsonBool(patch, "inheritDeviceAuth",
                             jsonBool(existing, "inheritDeviceAuth", false))
                        ? 1
                        : 0);
    upd.bindInt64(18, nowMs());
    upd.bindText(19, id);
    if (!upd.exec()) return false;
    const bool changed = sqlite3_changes(m_db) > 0;
    if (!changed) return false;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "UPDATE streams SET status=?, fps=CASE WHEN ?>0 THEN ? ELSE fps END, "
            "bitrate_kbps=CASE WHEN ?>0 THEN ? ELSE bitrate_kbps END, "
            "width=CASE WHEN ?>0 THEN ? ELSE width END, "
            "height=CASE WHEN ?>0 THEN ? ELSE height END, "
            "codec=CASE WHEN ?<>'' THEN ? ELSE codec END, "
            "last_error=?, last_frame_ms=CASE WHEN ?>0 THEN ? ELSE last_frame_ms END, "
            "updated_at=? WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, status);
    sqlite3_bind_double(stmt, 2, fps);
    sqlite3_bind_double(stmt, 3, fps);
    sqlite3_bind_int64(stmt, 4, bitrateKbps);
    sqlite3_bind_int64(stmt, 5, bitrateKbps);
    sqlite3_bind_int(stmt, 6, width);
    sqlite3_bind_int(stmt, 7, width);
    sqlite3_bind_int(stmt, 8, height);
    sqlite3_bind_int(stmt, 9, height);
    bindText(stmt, 10, codec);
    bindText(stmt, 11, codec);
    bindText(stmt, 12, lastError);
    sqlite3_bind_int64(stmt, 13, lastFrameMs);
    sqlite3_bind_int64(stmt, 14, lastFrameMs);
    sqlite3_bind_int64(stmt, 15, nowMs());
    bindText(stmt, 16, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::updateStreamProbeInfo(const std::string& id, const nlohmann::json& probeInfo) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "UPDATE streams SET probe_info_json=?, codec=?, width=?, height=?, fps=?, "
            "bitrate_kbps=?, status=CASE WHEN status='registered' THEN 'idle' ELSE status END, "
            "last_error='', updated_at=? WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, probeInfo.dump());
    bindText(stmt, 2, probeInfo.value("codec", ""));
    sqlite3_bind_int(stmt, 3, probeInfo.value("width", 0));
    sqlite3_bind_int(stmt, 4, probeInfo.value("height", 0));
    sqlite3_bind_double(stmt, 5, probeInfo.value("fps", 0.0));
    sqlite3_bind_int64(stmt, 6, probeInfo.value<int64_t>("bitrateKbps", 0));
    sqlite3_bind_int64(stmt, 7, nowMs());
    bindText(stmt, 8, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

std::optional<nlohmann::json> MetadataStore::findStream(const std::string& id, bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT s.id, s.name, s.description, s.protocol, s.uri, s.auth_json, "
                      "s.ingest_mode, s.lifecycle_mode, s.idle_timeout_sec, s.pre_roll_sec, "
                      "s.reconnect_json, s.extra_json, s.probe_info_json, s.tags_json, s.worker_id, "
                      "s.status, s.fps, s.bitrate_kbps, s.width, s.height, s.codec, s.last_error, "
                      "s.last_frame_ms, s.created_at, s.updated_at, s.device_id, s.channel_id, "
                      "s.stream_profile, s.inherit_device_auth, COALESCE(d.name, ''), "
                      "COALESCE(c.ptz_supported, 0) FROM streams s "
                      "LEFT JOIN devices d ON d.id = s.device_id "
                      "LEFT JOIN device_channels c ON c.id = s.channel_id WHERE s.id=?;")) {
        return std::nullopt;
    }
    stmt.bindText(1, id);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;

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
    if (includeSecrets) doc["auth"] = authObj;
    return doc;
}

nlohmann::json MetadataStore::listStreams(bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT s.id, s.name, s.description, s.protocol, s.uri, s.auth_json, "
                      "s.ingest_mode, s.lifecycle_mode, s.idle_timeout_sec, s.pre_roll_sec, "
                      "s.reconnect_json, s.extra_json, s.probe_info_json, s.tags_json, s.worker_id, "
                      "s.status, s.fps, s.bitrate_kbps, s.width, s.height, s.codec, s.last_error, "
                      "s.last_frame_ms, s.created_at, s.updated_at, s.device_id, s.channel_id, "
                      "s.stream_profile, s.inherit_device_auth, COALESCE(d.name, ''), "
                      "COALESCE(c.ptz_supported, 0) FROM streams s "
                      "LEFT JOIN devices d ON d.id = s.device_id "
                      "LEFT JOIN device_channels c ON c.id = s.channel_id "
                      "ORDER BY s.updated_at DESC;")) {
        return arr;
    }
    const auto boundCounts = computeStreamBoundCounts(m_db);
    while (stmt.step() == SQLITE_ROW) {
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
        if (includeSecrets) doc["auth"] = authObj;
        arr.push_back(std::move(doc));
    }
    return arr;
}

bool MetadataStore::deleteStream(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM streams WHERE id=?;", -1, &stmt, nullptr) !=
        SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertPolicy(const nlohmann::json& p) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO activation_policies (id, name, description, timezone, action_mode, "
            "active_fps, standby_fps, logic, rules_json, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, p.value("id", ""));
    bindText(stmt, 2, p.value("name", p.value("id", "")));
    bindText(stmt, 3, p.value("description", ""));
    bindText(stmt, 4, p.value("timezone", "Asia/Shanghai"));
    bindText(stmt, 5, p.value("action_mode", p.value("actionMode", "compute_gate")));
    sqlite3_bind_int(stmt, 6, p.value("active_fps", p.value("activeFps", 15)));
    sqlite3_bind_int(stmt, 7, p.value("standby_fps", p.value("standbyFps", 0)));
    bindText(stmt, 8, p.value("logic", "ANY"));
    bindText(stmt, 9, p.value("rules", nlohmann::json::array()).dump());
    sqlite3_bind_int64(stmt, 10, ts);
    sqlite3_bind_int64(stmt, 11, ts);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::updatePolicy(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    SqliteStmt sel;
    if (!sel.prepare(m_db,
                     "SELECT name, description, timezone, action_mode, active_fps, standby_fps, "
                     "logic, rules_json FROM activation_policies WHERE id=?;")) {
        return false;
    }
    sel.bindText(1, id);
    if (sel.step() != SQLITE_ROW) return false;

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

    SqliteStmt upd;
    if (!upd.prepare(m_db,
                     "UPDATE activation_policies SET name=?, description=?, timezone=?, "
                     "action_mode=?, active_fps=?, standby_fps=?, logic=?, rules_json=?, "
                     "updated_at=? WHERE id=?;")) {
        return false;
    }
    upd.bindText(1, name);
    upd.bindText(2, description);
    upd.bindText(3, timezone);
    upd.bindText(4, actionMode);
    upd.bindInt(5, activeFps);
    upd.bindInt(6, standbyFps);
    upd.bindText(7, logic);
    upd.bindText(8, rules.dump());
    upd.bindInt64(9, nowMs());
    upd.bindText(10, id);
    if (!upd.exec()) return false;
    if (sqlite3_changes(m_db) <= 0) return false;
    return tx.commit();
}

std::optional<nlohmann::json> MetadataStore::findPolicy(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, name, description, timezone, action_mode, active_fps, "
                      "standby_fps, logic, rules_json, created_at, updated_at "
                      "FROM activation_policies WHERE id=?;")) {
        return std::nullopt;
    }
    stmt.bindText(1, id);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;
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
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, description, timezone, action_mode, active_fps, standby_fps, "
            "logic, rules_json, created_at, updated_at FROM activation_policies ORDER BY updated_at DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    SqliteStmt g{stmt};
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return arr;
}

bool MetadataStore::deletePolicy(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM activation_policies WHERE id=?;", -1, &stmt,
                           nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertTriggerLog(const nlohmann::json& t) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO policy_triggers (id, event_type, source, stream_id, deployment_id, "
            "payload_json, matched_deployments_json, created_at_ms) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, t.value("id", "trg_" + framedag_auth::randomHex(6)));
    bindText(stmt, 2, t.value("eventType", ""));
    bindText(stmt, 3, t.value("source", ""));
    bindText(stmt, 4, t.value("streamId", ""));
    bindText(stmt, 5, t.value("deploymentId", ""));
    bindText(stmt, 6, t.value("payload", nlohmann::json::object()).dump());
    bindText(stmt, 7, t.value("matchedDeployments", nlohmann::json::array()).dump());
    sqlite3_bind_int64(stmt, 8, t.value<int64_t>("timestampMs", nowMs()));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

nlohmann::json MetadataStore::listTriggerLogs(int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, event_type, source, stream_id, deployment_id, payload_json, "
            "matched_deployments_json, created_at_ms FROM policy_triggers "
            "ORDER BY created_at_ms DESC LIMIT ?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    SqliteStmt g{stmt};
    sqlite3_bind_int(stmt, 1, limit);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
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
    return arr;
}

nlohmann::json MetadataStore::getStats() {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto count = [&](const char* sql) -> int64_t {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &s, nullptr) != SQLITE_OK) return 0;
        SqliteStmt g{s};
        return sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : 0;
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
    };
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
    sqlite3_stmt* cnt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM devices;", -1, &cnt, nullptr) != SQLITE_OK) {
        return;
    }
    SqliteStmt g{cnt};
    if (sqlite3_step(cnt) != SQLITE_ROW || sqlite3_column_int(cnt, 0) > 0) {
        return;
    }

    const int64_t ts = nowMs();
    auto insDev = [&](const std::string& id, const std::string& name, const std::string& proto,
                      const std::string& vendor, const std::string& model, const std::string& sn,
                      const std::string& mac, const std::string& host, int port, int rtspPort,
                      const std::string& fw, const nlohmann::json& caps) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "INSERT INTO devices (id, name, protocol, vendor, model, serial_number, mac_address, "
                "gb_device_id, host, port, rtsp_port, xaddr, endpoint_uuid, firmware_version, "
                "auth_cipher, worker_id, status, activated, capabilities_json, last_error, "
                "last_seen_ms, created_at, updated_at) "
                "VALUES (?, ?, ?, ?, ?, ?, ?, '', ?, ?, ?, ?, '', ?, '', '', 'online', 1, ?, '', ?, ?, ?);",
                -1, &s, nullptr) == SQLITE_OK) {
            SqliteStmt gs{s};
            bindText(s, 1, id);
            bindText(s, 2, name);
            bindText(s, 3, proto);
            bindText(s, 4, vendor);
            bindText(s, 5, model);
            bindText(s, 6, sn);
            bindText(s, 7, mac);
            bindText(s, 8, host);
            sqlite3_bind_int(s, 9, port);
            sqlite3_bind_int(s, 10, rtspPort);
            bindText(s, 11, proto == "onvif" ? ("http://" + host + ":" + std::to_string(port) + "/onvif/device_service") : "");
            bindText(s, 12, fw);
            bindText(s, 13, caps.dump());
            sqlite3_bind_int64(s, 14, ts);
            sqlite3_bind_int64(s, 15, ts);
            sqlite3_bind_int64(s, 16, ts);
            sqlite3_step(s);
        }
    };

    insDev("dev-hik-conveyor-01", "1号产线海康枪机 (演示)", "hik_sadp", "Hikvision",
           "DS-2CD3T47G2-LS", "DS-2CD3T47G220260101AAWR123456", "C4:2F:90:11:22:01",
           "192.168.1.101", 80, 554, "V5.7.15",
           {{"isapi", true}, {"ptz", false}, {"rtsp", true}});
    insDev("dev-onvif-entrance-01", "园区大门 ONVIF 球机 (演示)", "onvif", "ONVIF-Demo",
           "IPC-PTZ-4K", "ONV-PTZ-2026-0002", "00:1A:79:AA:BB:02",
           "192.168.1.102", 80, 554, "V3.2.0",
           {{"onvif", true}, {"ptz", true}, {"rtsp", true}});

    auto insCh = [&](const std::string& id, const std::string& devId, int chNo,
                     const std::string& extId, const std::string& name, bool ptz,
                     const nlohmann::json& profiles) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "INSERT INTO device_channels (id, device_id, channel_no, external_id, name, "
                "status, ptz_supported, profiles_json, extra_json) "
                "VALUES (?, ?, ?, ?, ?, 'online', ?, ?, '{}');",
                -1, &s, nullptr) == SQLITE_OK) {
            SqliteStmt gs{s};
            bindText(s, 1, id);
            bindText(s, 2, devId);
            sqlite3_bind_int(s, 3, chNo);
            bindText(s, 4, extId);
            bindText(s, 5, name);
            sqlite3_bind_int(s, 6, ptz ? 1 : 0);
            bindText(s, 7, profiles.dump());
            sqlite3_step(s);
        }
    };

    insCh("ch-conveyor-1", "dev-hik-conveyor-01", 1, "1", "1号传送带主视角", false,
          nlohmann::json::array({
              {{"profile", "main"}, {"token", "101"}, {"codec", "h264"}, {"width", 1920}, {"height", 1080}, {"fps", 25},
               {"uri", "rtsp://192.168.1.101:554/Streaming/Channels/101"}},
              {{"profile", "sub"}, {"token", "102"}, {"codec", "h264"}, {"width", 640}, {"height", 360}, {"fps", 15},
               {"uri", "rtsp://192.168.1.101:554/Streaming/Channels/102"}},
          }));
    insCh("ch-entrance-1", "dev-onvif-entrance-01", 1, "Profile_1", "大门出入口云台", true,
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
        char* ign = nullptr;
        sqlite3_exec(m_db, sql, nullptr, nullptr, &ign);
        if (ign) sqlite3_free(ign);
    }
}

bool MetadataStore::insertDevice(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto authCipher = encryptJsonAuth(d.value("auth", nlohmann::json::object()));
    if (!authCipher) return false;
    const int64_t ts = nowMs();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO devices (id, name, protocol, vendor, model, serial_number, mac_address, "
            "gb_device_id, host, port, rtsp_port, xaddr, endpoint_uuid, firmware_version, "
            "auth_cipher, worker_id, status, activated, capabilities_json, last_error, "
            "last_seen_ms, created_at, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, d.value("id", ""));
    bindText(stmt, 2, d.value("name", d.value("host", d.value("id", ""))));
    bindText(stmt, 3, d.value("protocol", "onvif"));
    bindText(stmt, 4, d.value("vendor", ""));
    bindText(stmt, 5, d.value("model", ""));
    bindText(stmt, 6, d.value("serialNumber", ""));
    bindText(stmt, 7, d.value("macAddress", ""));
    bindText(stmt, 8, d.value("gbDeviceId", ""));
    bindText(stmt, 9, d.value("host", ""));
    sqlite3_bind_int(stmt, 10, d.value("port", 80));
    sqlite3_bind_int(stmt, 11, d.value("rtspPort", 554));
    bindText(stmt, 12, d.value("xaddr", ""));
    bindText(stmt, 13, d.value("endpointUuid", ""));
    bindText(stmt, 14, d.value("firmwareVersion", ""));
    bindText(stmt, 15, *authCipher);
    bindText(stmt, 16, d.value("workerId", ""));
    bindText(stmt, 17, d.value("status", d.value("activated", true) ? "online" : "unactivated"));
    sqlite3_bind_int(stmt, 18, d.value("activated", true) ? 1 : 0);
    bindText(stmt, 19, d.value("capabilities", nlohmann::json::object()).dump());
    bindText(stmt, 20, d.value("lastError", ""));
    sqlite3_bind_int64(stmt, 21, d.value<int64_t>("lastSeenMs", ts));
    sqlite3_bind_int64(stmt, 22, ts);
    sqlite3_bind_int64(stmt, 23, ts);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::updateDevice(const std::string& id, const nlohmann::json& patch) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;

    SqliteStmt sel;
    if (!sel.prepare(m_db,
                     "SELECT name, protocol, vendor, model, serial_number, mac_address, "
                     "gb_device_id, host, port, rtsp_port, xaddr, endpoint_uuid, firmware_version, "
                     "auth_cipher, worker_id, status, activated, capabilities_json, last_error "
                     "FROM devices WHERE id=?;")) {
        return false;
    }
    sel.bindText(1, id);
    if (sel.step() != SQLITE_ROW) return false;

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

    SqliteStmt upd;
    if (!upd.prepare(m_db,
                     "UPDATE devices SET name=?, protocol=?, vendor=?, model=?, serial_number=?, "
                     "mac_address=?, gb_device_id=?, host=?, port=?, rtsp_port=?, xaddr=?, "
                     "endpoint_uuid=?, firmware_version=?, auth_cipher=?, worker_id=?, status=?, "
                     "activated=?, capabilities_json=?, last_error=?, updated_at=? WHERE id=?;")) {
        return false;
    }
    upd.bindText(1, jsonStr(patch, "name", jsonStr(existing, "name")));
    upd.bindText(2, jsonStr(patch, "protocol", jsonStr(existing, "protocol", "onvif")));
    upd.bindText(3, jsonStr(patch, "vendor", jsonStr(existing, "vendor")));
    upd.bindText(4, jsonStr(patch, "model", jsonStr(existing, "model")));
    upd.bindText(5, jsonStr(patch, "serialNumber", jsonStr(existing, "serialNumber")));
    upd.bindText(6, jsonStr(patch, "macAddress", jsonStr(existing, "macAddress")));
    upd.bindText(7, jsonStr(patch, "gbDeviceId", jsonStr(existing, "gbDeviceId")));
    upd.bindText(8, jsonStr(patch, "host", jsonStr(existing, "host")));
    upd.bindInt(9, jsonInt(patch, "port", jsonInt(existing, "port", 80)));
    upd.bindInt(10, jsonInt(patch, "rtspPort", jsonInt(existing, "rtspPort", 554)));
    upd.bindText(11, jsonStr(patch, "xaddr", jsonStr(existing, "xaddr")));
    upd.bindText(12, jsonStr(patch, "endpointUuid", jsonStr(existing, "endpointUuid")));
    upd.bindText(13, jsonStr(patch, "firmwareVersion", jsonStr(existing, "firmwareVersion")));
    upd.bindText(14, *authCipher);
    upd.bindText(15, jsonStr(patch, "workerId", jsonStr(existing, "workerId")));
    upd.bindText(16, jsonStr(patch, "status", jsonStr(existing, "status", "online")));
    upd.bindInt(17, jsonBool(patch, "activated", jsonBool(existing, "activated", true)) ? 1 : 0);
    upd.bindText(18, jsonValueOr(patch, "capabilities",
                                 jsonValueOr(existing, "capabilities", nlohmann::json::object()))
                          .dump());
    upd.bindText(19, jsonStr(patch, "lastError", jsonStr(existing, "lastError")));
    upd.bindInt64(20, nowMs());
    upd.bindText(21, id);
    if (!upd.exec()) return false;
    const bool changed = sqlite3_changes(m_db) > 0;
    if (!changed) return false;
    return tx.commit();
}

bool MetadataStore::updateDeviceStatus(const std::string& id,
                                       const std::string& status,
                                       int64_t lastSeenMs,
                                       const std::string& lastError) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "UPDATE devices SET status=?, last_seen_ms=CASE WHEN ?>0 THEN ? ELSE last_seen_ms END, "
            "last_error=?, updated_at=? WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    SqliteStmt g{stmt};
    bindText(stmt, 1, status);
    sqlite3_bind_int64(stmt, 2, lastSeenMs);
    sqlite3_bind_int64(stmt, 3, lastSeenMs);
    bindText(stmt, 4, lastError);
    sqlite3_bind_int64(stmt, 5, nowMs());
    bindText(stmt, 6, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

std::optional<nlohmann::json> MetadataStore::findDeviceLocked(const std::string& id,
                                                              bool includeSecrets) {
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT d.id, d.name, d.protocol, d.vendor, d.model, d.serial_number, "
                      "d.mac_address, d.gb_device_id, d.host, d.port, d.rtsp_port, d.xaddr, "
                      "d.endpoint_uuid, d.firmware_version, d.auth_cipher, d.worker_id, d.status, "
                      "d.activated, d.capabilities_json, d.last_error, d.last_seen_ms, d.created_at, "
                      "d.updated_at, "
                      "(SELECT COUNT(*) FROM device_channels c WHERE c.device_id=d.id), "
                      "(SELECT COUNT(*) FROM streams s WHERE s.device_id=d.id) "
                      "FROM devices d WHERE d.id=?;")) {
        return std::nullopt;
    }
    stmt.bindText(1, id);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;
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
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, gb_device_id, mac_address, serial_number FROM devices;")) {
        return std::nullopt;
    }
    while (stmt.step() == SQLITE_ROW) {
        const std::string id = colText(stmt, 0);
        if (!nGb.empty() && norm(colText(stmt, 1)) == nGb) return findDeviceLocked(id, includeSecrets);
        if (!nMac.empty() && norm(colText(stmt, 2)) == nMac) return findDeviceLocked(id, includeSecrets);
        if (!nSn.empty() && norm(colText(stmt, 3)) == nSn) return findDeviceLocked(id, includeSecrets);
    }
    return std::nullopt;
}

nlohmann::json MetadataStore::listDevices(bool includeSecrets) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT d.id, d.name, d.protocol, d.vendor, d.model, d.serial_number, "
                      "d.mac_address, d.gb_device_id, d.host, d.port, d.rtsp_port, d.xaddr, "
                      "d.endpoint_uuid, d.firmware_version, d.auth_cipher, d.worker_id, d.status, "
                      "d.activated, d.capabilities_json, d.last_error, d.last_seen_ms, d.created_at, "
                      "d.updated_at, "
                      "(SELECT COUNT(*) FROM device_channels c WHERE c.device_id=d.id), "
                      "(SELECT COUNT(*) FROM streams s WHERE s.device_id=d.id) "
                      "FROM devices d ORDER BY d.updated_at DESC;")) {
        return arr;
    }
    while (stmt.step() == SQLITE_ROW) {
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
    return arr;
}

bool MetadataStore::deleteDevice(const std::string& id, bool cascadeStreams) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteTransaction tx(m_db);
    if (!tx.begin()) return false;
    {
        SqliteStmt ss;
        const bool prepared =
            cascadeStreams
                ? ss.prepare(m_db, "DELETE FROM streams WHERE device_id=?;")
                : ss.prepare(m_db,
                             "UPDATE streams SET device_id='', channel_id='', "
                             "inherit_device_auth=0 WHERE device_id=?;");
        if (!prepared) return false;
        ss.bindText(1, id);
        if (!ss.exec()) return false;
    }
    {
        SqliteStmt dc;
        if (!dc.prepare(m_db, "DELETE FROM device_channels WHERE device_id=?;")) return false;
        dc.bindText(1, id);
        if (!dc.exec()) return false;
    }
    SqliteStmt del;
    if (!del.prepare(m_db, "DELETE FROM devices WHERE id=?;")) return false;
    del.bindText(1, id);
    if (!del.exec()) return false;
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
        SqliteStmt sel;
        if (sel.prepare(m_db,
                        "SELECT id, external_id, channel_no FROM device_channels WHERE device_id=?;")) {
            sel.bindText(1, deviceId);
            while (sel.step() == SQLITE_ROW) {
                const std::string cid = colText(sel, 0);
                const std::string ext = colText(sel, 1);
                if (!ext.empty()) existingByExt[ext] = cid;
                existingByExt["no:" + std::to_string(sqlite3_column_int(sel, 2))] = cid;
            }
        }
    }
    {
        SqliteStmt del;
        if (!del.prepare(m_db, "DELETE FROM device_channels WHERE device_id=?;")) return false;
        del.bindText(1, deviceId);
        if (!del.exec()) return false;
    }
    SqliteStmt ins;
    if (!ins.prepare(m_db,
                     "INSERT INTO device_channels (id, device_id, channel_no, external_id, name, "
                     "status, ptz_supported, profiles_json, extra_json) "
                     "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);")) {
        return false;
    }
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
        sqlite3_reset(ins.get());
        sqlite3_clear_bindings(ins.get());
        ins.bindText(1, cid);
        ins.bindText(2, deviceId);
        ins.bindInt(3, chNo);
        ins.bindText(4, ext);
        ins.bindText(5, ch.value("name", "通道 " + std::to_string(chNo)));
        ins.bindText(6, ch.value("status", "online"));
        ins.bindInt(7, ch.value("ptzSupported", false) ? 1 : 0);
        ins.bindText(8, ch.value("profiles", nlohmann::json::array()).dump());
        ins.bindText(9, ch.value("extra", nlohmann::json::object()).dump());
        if (!ins.exec()) return false;
    }
    return tx.commit();
}

nlohmann::json MetadataStore::listDeviceChannels(const std::string& deviceId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();

    std::unordered_map<std::string, nlohmann::json> linkedByChannel;
    {
        SqliteStmt ss;
        if (ss.prepare(m_db,
                       "SELECT channel_id, id, name, stream_profile, status FROM streams "
                       "WHERE channel_id IN (SELECT id FROM device_channels WHERE device_id=?);")) {
            ss.bindText(1, deviceId);
            while (ss.step() == SQLITE_ROW) {
                linkedByChannel[colText(ss, 0)].push_back({
                    {"id", colText(ss, 1)},
                    {"name", colText(ss, 2)},
                    {"streamProfile", colText(ss, 3)},
                    {"status", colText(ss, 4)},
                });
            }
        }
    }

    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, device_id, channel_no, external_id, name, status, ptz_supported, "
                      "profiles_json, extra_json FROM device_channels WHERE device_id=? "
                      "ORDER BY channel_no ASC;")) {
        return arr;
    }
    stmt.bindText(1, deviceId);
    while (stmt.step() == SQLITE_ROW) {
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
    return arr;
}

std::optional<nlohmann::json> MetadataStore::findDeviceChannel(const std::string& deviceId,
                                                               const std::string& channelId) {
    std::lock_guard<std::mutex> lock(m_mutex);
    SqliteStmt stmt;
    if (!stmt.prepare(m_db,
                      "SELECT id, device_id, channel_no, external_id, name, status, ptz_supported, "
                      "profiles_json, extra_json FROM device_channels WHERE device_id=? AND "
                      "(id=? OR external_id=?) ORDER BY channel_no ASC LIMIT 1;")) {
        return std::nullopt;
    }
    stmt.bindText(1, deviceId);
    stmt.bindText(2, channelId);
    stmt.bindText(3, channelId);
    if (stmt.step() != SQLITE_ROW) return std::nullopt;
    const std::string cid = colText(stmt, 0);
    nlohmann::json linkedStreams = nlohmann::json::array();
    SqliteStmt ss;
    if (ss.prepare(m_db,
                   "SELECT id, name, stream_profile, status FROM streams WHERE channel_id=?;")) {
        ss.bindText(1, cid);
        while (ss.step() == SQLITE_ROW) {
            linkedStreams.push_back({
                {"id", colText(ss, 0)},
                {"name", colText(ss, 1)},
                {"streamProfile", colText(ss, 2)},
                {"status", colText(ss, 3)},
            });
        }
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
    nlohmann::json out = nlohmann::json::array();
    for (auto& s : listStreams(includeSecrets)) {
        if (s.value("deviceId", "") == deviceId) out.push_back(std::move(s));
    }
    return out;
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
        SqliteStmt sel;
        if (!sel.prepare(m_db, "SELECT id, uri FROM streams WHERE device_id=?;")) return 0;
        sel.bindText(1, deviceId);
        while (sel.step() == SQLITE_ROW) {
            const std::string id = colText(sel, 0);
            std::string uri = colText(sel, 1);
            const auto pos = uri.find(oldHost);
            if (pos != std::string::npos) {
                uri.replace(pos, oldHost.size(), newHost);
                updates.emplace_back(id, std::move(uri));
            }
        }
    }
    if (updates.empty()) {
        tx.commit();
        return 0;
    }
    SqliteStmt upd;
    if (!upd.prepare(m_db, "UPDATE streams SET uri=?, updated_at=? WHERE id=?;")) return 0;
    const int64_t ts = nowMs();
    for (const auto& [id, uri] : updates) {
        sqlite3_reset(upd.get());
        sqlite3_clear_bindings(upd.get());
        upd.bindText(1, uri);
        upd.bindInt64(2, ts);
        upd.bindText(3, id);
        if (!upd.exec()) return 0;
    }
    if (!tx.commit()) return 0;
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
