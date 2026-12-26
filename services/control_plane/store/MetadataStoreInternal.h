// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "MetadataStore.h"

#include <chrono>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>
#include <sqlite3.h>

#include "Crypto.h"

namespace framedag_cp::store_detail {

inline std::variant<std::string, int64_t, double> textBind(std::string v) {
    return v;
}

inline int64_t nowSec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline std::string colText(const SqliteStmt& stmt, int idx) {
    const unsigned char* t = sqlite3_column_text(stmt.get(), idx);
    if (!t) return {};
    return std::string(reinterpret_cast<const char*>(t),
                       static_cast<size_t>(sqlite3_column_bytes(stmt.get(), idx)));
}

inline nlohmann::json parseJsonOr(const std::string& s, nlohmann::json fallback) {
    if (s.empty()) return fallback;
    auto parsed = nlohmann::json::parse(s, nullptr, false);
    return parsed.is_discarded() ? std::move(fallback) : std::move(parsed);
}

inline std::string jsonStr(const nlohmann::json& j, const char* key, const std::string& fallback = {}) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

inline int jsonInt(const nlohmann::json& j, const char* key, int fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int>();
}

inline int64_t jsonInt64(const nlohmann::json& j, const char* key, int64_t fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int64_t>();
}

inline std::string jsonDumpOr(const nlohmann::json& j, const char* key, const char* fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    return it->dump();
}


inline bool jsonBool(const nlohmann::json& j, const char* key, bool fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

inline nlohmann::json jsonValueOr(const nlohmann::json& j, const char* key,
                           const nlohmann::json& fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || it->is_null()) return fallback;
    return *it;
}

inline std::string jsonStrEither(const nlohmann::json& j, const char* primary, const char* alias,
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

inline int jsonIntEither(const nlohmann::json& j, const char* primary, const char* alias,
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


inline bool bindOne(SqliteStmt& stmt, int idx, const std::string& v) {
    return stmt.bindText(idx, v);
}


inline bool bindOne(SqliteStmt& stmt, int idx, int v) {
    return stmt.bindInt(idx, v);
}

inline bool bindOne(SqliteStmt& stmt, int idx, int64_t v) {
    return stmt.bindInt64(idx, v);
}

inline bool bindOne(SqliteStmt& stmt, int idx, double v) {
    return stmt.bindDouble(idx, v);
}

template <typename... Args>
inline bool bindParams(SqliteStmt& stmt, const char* what, Args&&... args) {
    int idx = 1;
    bool ok = true;
    ((ok = ok && bindOne(stmt, idx++, std::forward<Args>(args))), ...);
    if (!ok) {
        spdlog::error("MetadataStore[{}]: failed to bind SQL parameter {}", what, idx - 1);
    }
    return ok;
}

inline bool bindSqlParam(SqliteStmt& stmt, int idx, const SqlParam& p) {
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

inline bool bindSqlParams(SqliteStmt& stmt, const std::vector<SqlParam>& binds, int startIdx = 1,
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

inline std::string stmtError(const SqliteStmt& stmt) {
    sqlite3* db = stmt ? sqlite3_db_handle(stmt.get()) : nullptr;
    return db ? std::string(sqlite3_errmsg(db)) : std::string("statement is null");
}

inline void logStepError(const SqliteStmt& stmt, int rc, const char* what, const char* phase) {
    spdlog::error("MetadataStore[{}]: {} failed (rc={} {}: {})", what, phase, rc,
                  sqlite3_errstr(rc), stmtError(stmt));
}

inline bool stepDone(SqliteStmt& stmt, const char* what) {
    const int rc = stmt.step();
    if (rc == SQLITE_DONE) return true;
    logStepError(stmt, rc, what, "write step");
    return false;
}

inline bool stepRow(SqliteStmt& stmt, const char* what) {
    const int rc = stmt.step();
    if (rc == SQLITE_ROW) return true;
    if (rc != SQLITE_DONE) logStepError(stmt, rc, what, "read step");
    return false;
}

inline bool rowsFinished(int rc, SqliteStmt& stmt, const char* what) {
    if (rc == SQLITE_DONE) return true;
    logStepError(stmt, rc, what, "row iteration");
    return false;
}

std::unordered_map<std::string, int> computeStreamBoundCounts(sqlite3* db);

} // namespace framedag_cp::store_detail
