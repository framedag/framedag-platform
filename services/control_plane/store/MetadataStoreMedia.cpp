// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "MetadataStore.h"
#include "store/MetadataStoreInternal.h"

#include <algorithm>
#include <utility>

namespace framedag_cp {

using namespace store_detail;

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


} // namespace framedag_cp
