// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"

#include <chrono>
#include <filesystem>

#include <sqlite3.h>

#include "Crypto.h"

namespace vision_cp {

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

void bindText(sqlite3_stmt* stmt, int idx, const std::string& s) {
    sqlite3_bind_text(stmt, idx, s.c_str(), static_cast<int>(s.size()), SQLITE_TRANSIENT);
}

struct StmtGuard {
    sqlite3_stmt* stmt = nullptr;
    ~StmtGuard() {
        if (stmt) sqlite3_finalize(stmt);
    }
};

} // namespace

MetadataStore::MetadataStore(std::string dbPath) : m_dbPath(std::move(dbPath)) {}

MetadataStore::~MetadataStore() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_db) {
        sqlite3_close(m_db);
        m_db = nullptr;
    }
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
                         std::string& errorOut) {
    std::lock_guard<std::mutex> lock(m_mutex);
    try {
        auto parent = std::filesystem::path(m_dbPath).parent_path();
        if (!parent.empty()) {
            std::filesystem::create_directories(parent);
        }
    } catch (const std::exception& e) {
        errorOut = std::string("Failed to create DB directory: ") + e.what();
        return false;
    }

    if (sqlite3_open(m_dbPath.c_str(), &m_db) != SQLITE_OK) {
        errorOut = m_db ? sqlite3_errmsg(m_db) : "sqlite3_open failed";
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
  updated_at INTEGER NOT NULL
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
  created_at_ms INTEGER NOT NULL
);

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
)SQL";

    if (!execSql(schema, errorOut)) {
        return false;
    }

    // Seed admin user if absent
    sqlite3_stmt* checkStmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM admin_users WHERE username = ?;", -1,
                           &checkStmt, nullptr) == SQLITE_OK) {
        StmtGuard g{checkStmt};
        bindText(checkStmt, 1, seedAdminUser);
        if (sqlite3_step(checkStmt) == SQLITE_ROW && sqlite3_column_int(checkStmt, 0) == 0) {
            const std::string pwdHash = vision_auth::hashPasswordScrypt(seedAdminPassword);
            sqlite3_stmt* ins = nullptr;
            if (sqlite3_prepare_v2(
                    m_db,
                    "INSERT INTO admin_users (id, username, password_hash, role, created_at) "
                    "VALUES (?, ?, ?, 'admin', ?);",
                    -1, &ins, nullptr) == SQLITE_OK) {
                StmtGuard gi{ins};
                bindText(ins, 1, "usr_" + vision_auth::randomHex(6));
                bindText(ins, 2, seedAdminUser);
                bindText(ins, 3, pwdHash);
                sqlite3_bind_int64(ins, 4, nowSec());
                sqlite3_step(ins);
            }
        }
    }

    seedDemoPipelinesIfEmpty();
    return true;
}

void MetadataStore::seedDemoPipelinesIfEmpty() {
    sqlite3_stmt* cnt = nullptr;
    if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM pipelines;", -1, &cnt, nullptr) !=
        SQLITE_OK) {
        return;
    }
    StmtGuard g{cnt};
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
            StmtGuard gs{s};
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
            StmtGuard gv{sv};
            bindText(sv, 1, "pv_" + vision_auth::randomHex(6));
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    for (auto& w : listWorkers()) {
        if (w.id == workerId) return w;
    }
    return std::nullopt;
}

std::optional<WorkerRecord> MetadataStore::pickActiveWorker() {
    auto ws = listWorkers();
    std::optional<WorkerRecord> best;
    for (auto& w : ws) {
        if (w.status == "online") {
            if (!best || w.activeDeployments < best->activeDeployments) {
                best = w;
            }
        }
    }
    if (!best && !ws.empty()) best = ws.front();
    return best;
}

bool MetadataStore::insertModel(const nlohmann::json& m) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO models (id, name, version, task, framework, file_path, sha256, "
            "size_bytes, input_shape_json, output_shape_json, labels_json, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtGuard g{stmt};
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
    sqlite3_bind_int64(stmt, 12, m.value<int64_t>("createdAt", nowMs()));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<nlohmann::json> MetadataStore::findModel(const std::string& id) {
    auto models = listModels();
    for (auto& m : models) {
        if (m.value("id", "") == id) return m;
    }
    return std::nullopt;
}

nlohmann::json MetadataStore::listModels() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, version, task, framework, file_path, sha256, size_bytes, "
            "input_shape_json, output_shape_json, labels_json, created_at "
            "FROM models ORDER BY created_at DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    StmtGuard g{stmt};
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const std::string id = colText(stmt, 0);
        nlohmann::json bms = nlohmann::json::array();
        sqlite3_stmt* bs = nullptr;
        if (sqlite3_prepare_v2(
                m_db,
                "SELECT id, backend, worker_id, fps, p50_ms, p95_ms, p99_ms, input_width, "
                "input_height, created_at FROM model_benchmarks WHERE model_id=? "
                "ORDER BY created_at DESC LIMIT 10;",
                -1, &bs, nullptr) == SQLITE_OK) {
            StmtGuard gb{bs};
            bindText(bs, 1, id);
            while (sqlite3_step(bs) == SQLITE_ROW) {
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
            {"createdAt", sqlite3_column_int64(stmt, 11)},
            {"benchmarks", std::move(bms)},
        });
    }
    return arr;
}

bool MetadataStore::deleteModel(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* bs = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM model_benchmarks WHERE model_id=?;", -1, &bs,
                           nullptr) == SQLITE_OK) {
        StmtGuard gb{bs};
        bindText(bs, 1, id);
        sqlite3_step(bs);
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM models WHERE id=?;", -1, &stmt, nullptr) !=
        SQLITE_OK) {
        return false;
    }
    StmtGuard g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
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
    StmtGuard g{stmt};
    bindText(stmt, 1, b.value("id", "bm_" + vision_auth::randomHex(6)));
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
    StmtGuard g{stmt};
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

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO pipelines (id, name, description, current_version, dag_json, created_at, "
            "updated_at) VALUES (?, ?, ?, 1, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtGuard g{stmt};
    bindText(stmt, 1, id);
    bindText(stmt, 2, p.value("name", id));
    bindText(stmt, 3, p.value("description", ""));
    bindText(stmt, 4, dagStr);
    sqlite3_bind_int64(stmt, 5, ts);
    sqlite3_bind_int64(stmt, 6, ts);
    if (sqlite3_step(stmt) != SQLITE_DONE) return false;

    sqlite3_stmt* sv = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, created_at) "
            "VALUES (?, ?, 1, ?, ?, ?);",
            -1, &sv, nullptr) == SQLITE_OK) {
        StmtGuard gv{sv};
        bindText(sv, 1, "pv_" + vision_auth::randomHex(6));
        bindText(sv, 2, id);
        bindText(sv, 3, dagStr);
        bindText(sv, 4, note);
        sqlite3_bind_int64(sv, 5, ts);
        sqlite3_step(sv);
    }
    return true;
}

bool MetadataStore::updatePipeline(const std::string& id,
                                   const std::string& name,
                                   const std::string& description,
                                   const std::string& dagJson,
                                   const std::string& note) {
    std::lock_guard<std::mutex> lock(m_mutex);
    int curVer = 0;
    {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT current_version FROM pipelines WHERE id=?;", -1, &s,
                               nullptr) != SQLITE_OK) {
            return false;
        }
        StmtGuard g{s};
        bindText(s, 1, id);
        if (sqlite3_step(s) != SQLITE_ROW) return false;
        curVer = sqlite3_column_int(s, 0);
    }
    const int nextVer = curVer + 1;
    const int64_t ts = nowMs();

    sqlite3_stmt* u = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "UPDATE pipelines SET name=?, description=?, current_version=?, dag_json=?, updated_at=? "
            "WHERE id=?;",
            -1, &u, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtGuard gu{u};
    bindText(u, 1, name);
    bindText(u, 2, description);
    sqlite3_bind_int(u, 3, nextVer);
    bindText(u, 4, dagJson);
    sqlite3_bind_int64(u, 5, ts);
    bindText(u, 6, id);
    if (sqlite3_step(u) != SQLITE_DONE) return false;

    sqlite3_stmt* sv = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO pipeline_versions (id, pipeline_id, version, dag_json, note, created_at) "
            "VALUES (?, ?, ?, ?, ?, ?);",
            -1, &sv, nullptr) == SQLITE_OK) {
        StmtGuard gv{sv};
        bindText(sv, 1, "pv_" + vision_auth::randomHex(6));
        bindText(sv, 2, id);
        sqlite3_bind_int(sv, 3, nextVer);
        bindText(sv, 4, dagJson);
        bindText(sv, 5, note);
        sqlite3_bind_int64(sv, 6, ts);
        sqlite3_step(sv);
    }
    return true;
}

std::optional<nlohmann::json> MetadataStore::findPipeline(const std::string& id) {
    for (auto& p : listPipelines()) {
        if (p.value("id", "") == id) return p;
    }
    return std::nullopt;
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
    StmtGuard g{stmt};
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
    sqlite3_stmt* sv = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM pipeline_versions WHERE pipeline_id=?;", -1, &sv,
                           nullptr) == SQLITE_OK) {
        StmtGuard gv{sv};
        bindText(sv, 1, id);
        sqlite3_step(sv);
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "DELETE FROM pipelines WHERE id=?;", -1, &stmt, nullptr) !=
        SQLITE_OK) {
        return false;
    }
    StmtGuard g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertDeployment(const nlohmann::json& d) {
    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t ts = nowMs();
    const std::string dagStr = d.contains("dag") ? d["dag"].dump() : d.value("dagJson", "{}");
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT INTO deployments (id, name, pipeline_id, worker_id, status, dag_json, "
            "created_at, updated_at) VALUES (?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtGuard g{stmt};
    bindText(stmt, 1, d.value("id", ""));
    bindText(stmt, 2, d.value("name", ""));
    bindText(stmt, 3, d.value("pipelineId", ""));
    bindText(stmt, 4, d.value("workerId", ""));
    bindText(stmt, 5, d.value("status", "stopped"));
    bindText(stmt, 6, dagStr);
    sqlite3_bind_int64(stmt, 7, ts);
    sqlite3_bind_int64(stmt, 8, ts);
    return sqlite3_step(stmt) == SQLITE_DONE;
}

bool MetadataStore::updateDeploymentStatus(const std::string& id, const std::string& status) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, "UPDATE deployments SET status=?, updated_at=? WHERE id=?;", -1,
                           &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
    bindText(stmt, 1, dagJson);
    sqlite3_bind_int64(stmt, 2, nowMs());
    bindText(stmt, 3, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

std::optional<nlohmann::json> MetadataStore::findDeployment(const std::string& id) {
    for (auto& d : listDeployments()) {
        if (d.value("id", "") == id) return d;
    }
    return std::nullopt;
}

nlohmann::json MetadataStore::listDeployments() {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, name, pipeline_id, worker_id, status, dag_json, created_at, updated_at "
            "FROM deployments ORDER BY updated_at DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return arr;
    }
    StmtGuard g{stmt};
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"name", colText(stmt, 1)},
            {"pipelineId", colText(stmt, 2)},
            {"workerId", colText(stmt, 3)},
            {"status", colText(stmt, 4)},
            {"dag", parseJsonOr(colText(stmt, 5), nlohmann::json::object())},
            {"createdAt", sqlite3_column_int64(stmt, 6)},
            {"updatedAt", sqlite3_column_int64(stmt, 7)},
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
    StmtGuard g{stmt};
    bindText(stmt, 1, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

bool MetadataStore::insertEvent(const nlohmann::json& ev) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "INSERT OR REPLACE INTO events (id, deployment_id, pipeline_id, worker_id, kind, "
            "severity, label, confidence, payload_json, snapshot_path, image_width, image_height, "
            "is_hard_example, feedback, created_at_ms) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return false;
    }
    StmtGuard g{stmt};
    bindText(stmt, 1, ev.value("id", ""));
    bindText(stmt, 2, ev.value("deploymentId", ""));
    bindText(stmt, 3, ev.value("pipelineId", ""));
    bindText(stmt, 4, ev.value("workerId", ""));
    bindText(stmt, 5, ev.value("kind", "custom"));
    bindText(stmt, 6, ev.value("severity", "warning"));
    bindText(stmt, 7, ev.value("label", ""));
    sqlite3_bind_double(stmt, 8, ev.value("confidence", 0.0));
    bindText(stmt, 9,
             ev.contains("payload") ? ev["payload"].dump() : ev.value("payloadJson", "{}"));
    bindText(stmt, 10, ev.value("snapshotPath", ""));
    sqlite3_bind_int(stmt, 11, ev.value("imageWidth", 0));
    sqlite3_bind_int(stmt, 12, ev.value("imageHeight", 0));
    sqlite3_bind_int(stmt, 13, ev.value("isHardExample", false) ? 1 : 0);
    bindText(stmt, 14, ev.value("feedback", ""));
    sqlite3_bind_int64(stmt, 15, ev.value<int64_t>("timestampMs", nowMs()));
    return sqlite3_step(stmt) == SQLITE_DONE;
}

std::optional<nlohmann::json> MetadataStore::findEvent(const std::string& id) {
    std::lock_guard<std::mutex> lock(m_mutex);
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            m_db,
            "SELECT id, deployment_id, pipeline_id, worker_id, kind, severity, label, confidence, "
            "payload_json, snapshot_path, image_width, image_height, is_hard_example, feedback, "
            "created_at_ms FROM events WHERE id=?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    StmtGuard g{stmt};
    bindText(stmt, 1, id);
    if (sqlite3_step(stmt) != SQLITE_ROW) return std::nullopt;
    return nlohmann::json{
        {"id", colText(stmt, 0)},
        {"deploymentId", colText(stmt, 1)},
        {"pipelineId", colText(stmt, 2)},
        {"workerId", colText(stmt, 3)},
        {"kind", colText(stmt, 4)},
        {"severity", colText(stmt, 5)},
        {"label", colText(stmt, 6)},
        {"confidence", sqlite3_column_double(stmt, 7)},
        {"payload", parseJsonOr(colText(stmt, 8), nlohmann::json::object())},
        {"snapshotPath", colText(stmt, 9)},
        {"hasSnapshot", !colText(stmt, 9).empty()},
        {"imageWidth", sqlite3_column_int(stmt, 10)},
        {"imageHeight", sqlite3_column_int(stmt, 11)},
        {"isHardExample", sqlite3_column_int(stmt, 12) != 0},
        {"feedback", colText(stmt, 13)},
        {"timestampMs", sqlite3_column_int64(stmt, 14)},
    };
}

nlohmann::json MetadataStore::listEvents(const std::string& deploymentId,
                                         const std::string& kind,
                                         int limit) {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json arr = nlohmann::json::array();
    std::string sql =
        "SELECT id, deployment_id, pipeline_id, worker_id, kind, severity, label, confidence, "
        "payload_json, snapshot_path, image_width, image_height, is_hard_example, feedback, "
        "created_at_ms FROM events WHERE 1=1";
    if (!deploymentId.empty()) sql += " AND deployment_id=?";
    if (!kind.empty()) sql += " AND kind=?";
    sql += " ORDER BY created_at_ms DESC LIMIT ?;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(m_db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) return arr;
    StmtGuard g{stmt};
    int idx = 1;
    if (!deploymentId.empty()) bindText(stmt, idx++, deploymentId);
    if (!kind.empty()) bindText(stmt, idx++, kind);
    sqlite3_bind_int(stmt, idx, limit);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const std::string sp = colText(stmt, 9);
        arr.push_back({
            {"id", colText(stmt, 0)},
            {"deploymentId", colText(stmt, 1)},
            {"pipelineId", colText(stmt, 2)},
            {"workerId", colText(stmt, 3)},
            {"kind", colText(stmt, 4)},
            {"severity", colText(stmt, 5)},
            {"label", colText(stmt, 6)},
            {"confidence", sqlite3_column_double(stmt, 7)},
            {"payload", parseJsonOr(colText(stmt, 8), nlohmann::json::object())},
            {"hasSnapshot", !sp.empty()},
            {"imageWidth", sqlite3_column_int(stmt, 10)},
            {"imageHeight", sqlite3_column_int(stmt, 11)},
            {"isHardExample", sqlite3_column_int(stmt, 12) != 0},
            {"feedback", colText(stmt, 13)},
            {"timestampMs", sqlite3_column_int64(stmt, 14)},
        });
    }
    return arr;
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
    StmtGuard g{stmt};
    bindText(stmt, 1, feedback);
    bindText(stmt, 2, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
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
    StmtGuard g{stmt};
    bindText(stmt, 1, ex.value("id", "hx_" + vision_auth::randomHex(6)));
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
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
    StmtGuard g{stmt};
    bindText(stmt, 1, status);
    bindText(stmt, 2, id);
    sqlite3_step(stmt);
    return sqlite3_changes(m_db) > 0;
}

nlohmann::json MetadataStore::getStats() {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto count = [&](const char* sql) -> int64_t {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &s, nullptr) != SQLITE_OK) return 0;
        StmtGuard g{s};
        return sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : 0;
    };
    return {
        {"models", count("SELECT COUNT(*) FROM models;")},
        {"pipelines", count("SELECT COUNT(*) FROM pipelines;")},
        {"deployments", count("SELECT COUNT(*) FROM deployments;")},
        {"activeDeployments", count("SELECT COUNT(*) FROM deployments WHERE status='running';")},
        {"workers", count("SELECT COUNT(*) FROM workers;")},
        {"events", count("SELECT COUNT(*) FROM events;")},
        {"hardExamples", count("SELECT COUNT(*) FROM hard_examples;")},
        {"apiKeys", count("SELECT COUNT(*) FROM api_keys WHERE revoked=0;")},
    };
}

} // namespace vision_cp
