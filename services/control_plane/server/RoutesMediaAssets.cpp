// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneServer.h"
#include "server/ControlPlaneInternal.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <poll.h>
#include <regex>
#include <set>
#include <spawn.h>
#include <sstream>
#include <stop_token>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_set>

#include <boost/asio/connect.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <openssl/hmac.h>
#include <openssl/ssl.h>
#include <spdlog/spdlog.h>

#include "Crypto.h"
#include "DagSpec.h"
#include "Event.h"
#include "EventNotifier.h"
#include "FramePacket.h"
#include "ZipWriter.h"

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = net::ip::tcp;

namespace framedag_cp {

using namespace cp_detail;

std::string ControlPlaneServer::makeMediaToken(const std::string& assetId,
                                                int64_t expiresAtMs) const {
    const std::string payload = assetId + "." + std::to_string(expiresAtMs);
    const std::string sig = framedag_auth::base64UrlEncode(
        framedag_auth::hmacSha256Raw(m_mediaUrlSecret, payload));
    return payload + "." + sig;
}

bool ControlPlaneServer::verifyMediaToken(const std::string& assetId,
                                          const std::string& token) const {
    const size_t dot = token.rfind('.');
    if (dot == std::string::npos) return false;
    const std::string payload = token.substr(0, dot);
    const std::string sig = token.substr(dot + 1);
    std::string expectedPayload = assetId + ".";
    if (payload.rfind(expectedPayload, 0) != 0) return false;
    int64_t exp = 0;
    const std::string expStr = payload.substr(expectedPayload.size());
    const auto [ptr, ec] = std::from_chars(expStr.data(), expStr.data() + expStr.size(), exp);
    if (ec != std::errc{} || ptr != expStr.data() + expStr.size()) return false;
    if (exp < nowMs()) return false;
    const std::string expectedSig = framedag_auth::base64UrlEncode(
        framedag_auth::hmacSha256Raw(m_mediaUrlSecret, payload));
    return framedag_auth::constantTimeEquals(sig, expectedSig);
}

bool ControlPlaneServer::startFramedagRecording(const std::string& recId,
                                                const nlohmann::json& source,
                                                const std::string& playlistPath,
                                                nlohmann::json& recOut,
                                                std::string& errorOut) {
    std::string sessionId;
    std::string fromMediaStream;
    bool wantVideo = true;
    bool wantAudio = true;
    if (!resolveFramedagSource(source, sessionId, fromMediaStream, wantVideo, wantAudio, errorOut)) {
        return false;
    }
    nlohmann::json media = nlohmann::json::object();
    if (wantVideo) media["video"] = {{"from", fromMediaStream}};
    if (wantAudio) media["audio"] = {{"from", fromMediaStream}};
    nlohmann::json body = {{"container", "hls"}, {"url", playlistPath}, {"media", media}};
    int status = 0;
    std::string err;
    auto resp = framedagRequest("POST", "/v1/sessions/" + urlEncodePath(sessionId) +
                                             "/recordings", body, status, err);
    if (status < 200 || status >= 300) {
        errorOut = err.empty() ? "framedag recording start failed" : err;
        return false;
    }
    auto rec = m_store.findMediaRecording(recId);
    if (!rec) {
        errorOut = "recording_not_found";
        return false;
    }
    const std::string storedPath = resp.value("storage", playlistPath);
    (*rec)["status"] = "recording";
    (*rec)["playlistPath"] = storedPath;
    (*rec)["outputPath"] = storedPath;
    (*rec)["metadataPath"] =
        (std::filesystem::path(storedPath).parent_path() / "metadata.json").string();
    (*rec)["sessionId"] = sessionId;
    nlohmann::json src = (*rec).value("source", nlohmann::json::object());
    if (!src.is_object()) src = nlohmann::json::object();
    src["framedagSessionId"] = sessionId;
    src["framedagRecordingId"] = resp.value("id", "");
    src["mediaStreamId"] = fromMediaStream;
    (*rec)["source"] = src;
    (*rec)["updatedAtMs"] = nowMs();
    m_store.upsertMediaRecording(*rec);
    auto existing = m_store.listMediaAssets("", recId, "", 1);
    if (!existing.is_array() || existing.empty()) {
        const int64_t now = nowMs();
        nlohmann::json asset = {
            {"id", "asset_" + framedag_auth::randomHex(6)},
            {"kind", "recording"},
            {"recordingId", recId},
            {"sessionId", sessionId},
            {"streamId", (*rec).value("streamId", "")},
            {"name", (*rec).value("name", recId)},
            {"status", "processing"},
            {"playlistPath", storedPath},
            {"storagePrefix", (*rec).value("storagePrefix", "")},
            {"startedAtMs", (*rec).value("startedAtMs", now)},
            {"createdAtMs", now},
            {"updatedAtMs", now},
            {"tags", nlohmann::json::array()},
        };
        m_store.upsertMediaAsset(asset);
    }
    recOut = *rec;
    return true;
}

bool ControlPlaneServer::ingestRecordingMetadata(const std::string& recId,
                                                 const nlohmann::json& metadata,
                                                 nlohmann::json& recOut,
                                                 nlohmann::json& assetOut,
                                                 std::string& errorOut) {
    auto rec = m_store.findMediaRecording(recId);
    if (!rec) {
        errorOut = "recording_not_found";
        return false;
    }
    const int64_t ts = nowMs();
    const nlohmann::json emptyMeta = nlohmann::json::object();
    const auto& m = metadata.is_object() ? metadata : emptyMeta;
    (*rec)["status"] = "stopped";
    (*rec)["stoppedAtMs"] = jInt64(m, "stoppedAtMs", jInt64(*rec, "stoppedAtMs", ts));
    (*rec)["durationMs"] = jInt64(m, "durationMs", jInt64(*rec, "durationMs", 0));
    if (jInt64(*rec, "startedAtMs", 0) == 0) {
        (*rec)["startedAtMs"] = jInt64(m, "startedAtMs", 0);
    }
    (*rec)["updatedAtMs"] = ts;
    const std::string playlist = (*rec).value("playlistPath", "");
    const std::filesystem::path base =
        playlist.empty() ? std::filesystem::path() : std::filesystem::path(playlist).parent_path();
    int64_t totalSize = 0;
    if (m.contains("segments") && m["segments"].is_array()) {
        int fallbackSeq = 0;
        for (const auto& seg : m["segments"]) {
            if (!seg.is_object()) continue;
            std::string file = jStr(seg, "file", jStr(seg, "filePath", ""));
            std::filesystem::path fp(file);
            if (fp.is_relative() && !base.empty()) fp = base / fp;
            std::error_code fec;
            int64_t sz = jInt64(seg, "sizeBytes", 0);
            if (std::filesystem::exists(fp, fec) && std::filesystem::is_regular_file(fp, fec)) {
                sz = static_cast<int64_t>(std::filesystem::file_size(fp, fec));
            }
            totalSize += sz;
            const int64_t startMs = jInt64(seg, "startMs", 0);
            nlohmann::json row = {
                {"recordingId", recId},
                {"seq", jInt(seg, "index", jInt(seg, "seq", fallbackSeq))},
                {"filePath", fp.string()},
                {"storageKey", jStr(seg, "storageKey", "")},
                {"startMs", startMs},
                {"durationMs", jInt64(seg, "durationMs", 0)},
                {"startedAtMs", jInt64(seg, "startedAtMs",
                                         jInt64(*rec, "startedAtMs", 0) + startMs)},
                {"sizeBytes", sz},
                {"keyframe", seg.value("keyframe", true)},
                {"uploaded", seg.value("uploaded", false)},
            };
            m_store.upsertMediaSegment(row);
            ++fallbackSeq;
        }
    }
    nlohmann::json asset = nlohmann::json::object();
    auto existing = m_store.listMediaAssets("", recId, "", 1);
    if (existing.is_array() && !existing.empty()) asset = existing[0];
    if (asset.value("id", "").empty()) {
        asset = {{"id", "asset_" + framedag_auth::randomHex(6)}, {"kind", "recording"},
                 {"createdAtMs", ts}};
    }
    asset["recordingId"] = recId;
    asset["sessionId"] = (*rec).value("sessionId", "");
    asset["streamId"] = (*rec).value("streamId", "");
    if (asset.value("name", "").empty()) asset["name"] = (*rec).value("name", "");
    asset["status"] = "ready";
    asset["playlistPath"] = playlist;
    asset["storagePrefix"] = (*rec).value("storagePrefix", "");
    asset["durationMs"] = jInt64(*rec, "durationMs", 0);
    asset["startedAtMs"] = jInt64(*rec, "startedAtMs", 0);
    asset["stoppedAtMs"] = jInt64(*rec, "stoppedAtMs", 0);
    asset["sizeBytes"] = totalSize > 0 ? totalSize : asset.value("sizeBytes", int64_t{0});
    asset["codecVideo"] = jStr(m, "codecVideo", asset.value("codecVideo", ""));
    asset["codecAudio"] = jStr(m, "codecAudio", asset.value("codecAudio", ""));
    asset["width"] = jInt(m, "width", asset.value("width", 0));
    asset["height"] = jInt(m, "height", asset.value("height", 0));
    if (!asset.contains("tags")) asset["tags"] = nlohmann::json::array();
    asset["updatedAtMs"] = ts;
    m_store.upsertMediaAsset(asset);
    (*rec)["assetId"] = asset.value("id", "");
    m_store.upsertMediaRecording(*rec);
    recOut = *rec;
    assetOut = asset;
    return true;
}


void ControlPlaneServer::processEventLinkage(const nlohmann::json& eventJson) {
    if (!eventJson.is_object()) return;
    const std::string streamId = jStr(eventJson, "streamId", "");
    if (streamId.empty()) return;
    const int64_t ts = jInt64(eventJson, "timestampMs", nowMs());
    const std::string eventId = jStr(eventJson, "id", "ev_" + framedag_auth::randomHex(6));
    const std::string kind = jStr(eventJson, "kind", "custom");
    const std::string eventType = jStr(eventJson, "eventType", kind);
    const std::string severity = jStr(eventJson, "severity", "info");
    const std::string label = jStr(eventJson, "label", jStr(eventJson, "subject", ""));
    const nlohmann::json payload = eventJson.value("payload", nlohmann::json::object());
    auto assets = m_store.listMediaAssets("", "", streamId, 200);
    if (!assets.is_array()) return;
    for (const auto& asset : assets) {
        if (!asset.is_object() || asset.value("streamId", "") != streamId) continue;
        const std::string recordingId = asset.value("recordingId", "");
        if (recordingId.empty()) continue;
        const int64_t started = asset.value("startedAtMs", int64_t{0});
        int64_t assetTimeMs = started > 0 ? ts - started : 0;
        const int64_t duration = asset.value("durationMs", int64_t{0});
        if (assetTimeMs < -2000) continue;
        if (duration > 0 && assetTimeMs > duration + 2000) continue;
        if (assetTimeMs < 0) assetTimeMs = 0;
        const std::string assetId = asset.value("id", "");
        nlohmann::json marker = {
            {"id", "mk_" + eventId + "_" + assetId},
            {"assetId", assetId},
            {"recordingId", recordingId},
            {"eventId", eventId},
            {"eventType", eventType},
            {"severity", severity},
            {"assetTimeMs", assetTimeMs},
            {"wallclockMs", ts},
            {"label", label},
            {"payload", payload},
            {"createdAtMs", nowMs()},
        };
        if (!m_store.upsertMediaEventMarker(marker)) {
            spdlog::warn("Failed to persist media event marker for event {}", eventId);
        }

        std::set<std::string> policyIds;
        const std::string depId = jStr(eventJson, "deploymentId", "");
        auto deps = m_store.listDeployments();
        if (deps.is_array()) {
            for (const auto& dep : deps) {
                if (!dep.is_object()) continue;
                const bool match = (!depId.empty() && dep.value("id", "") == depId) ||
                                   (dep.value("streamId", "") == streamId);
                if (!match) continue;
                const std::string pid = dep.value("policyId", "");
                if (!pid.empty()) policyIds.insert(pid);
            }
        }
        for (const auto& pid : policyIds) {
            auto pol = m_store.findPolicy(pid);
            if (!pol || !pol->contains("rules") || !(*pol)["rules"].is_array()) continue;
            for (const auto& rule : (*pol)["rules"]) {
                if (!rule.is_object() || rule.value("type", "") != "media_action") continue;
                if (rule.contains("event_types") && rule["event_types"].is_array() &&
                    !rule["event_types"].empty()) {
                    bool matchedType = false;
                    for (const auto& et : rule["event_types"]) {
                        if (et.is_string() &&
                            (PolicyEngine::wildcardMatch(et.get<std::string>(), eventType) ||
                             PolicyEngine::wildcardMatch(et.get<std::string>(), kind))) {
                            matchedType = true;
                            break;
                        }
                    }
                    if (!matchedType) continue;
                }
                bool wantClip = false;
                if (rule.contains("actions") && rule["actions"].is_array()) {
                    for (const auto& a : rule["actions"]) {
                        if (a.is_string() && a.get<std::string>() == "clip") wantClip = true;
                    }
                } else {
                    wantClip = true;
                }
                if (!wantClip) continue;
                const int64_t preMs = rule.value("pre_roll_ms",
                    rule.value<int64_t>("pre_roll_sec", 0) * 1000);
                const int64_t postMs = rule.value("post_roll_ms",
                    rule.value<int64_t>("post_roll_sec", 0) * 1000);
                const std::string jobId = "clip_" + eventId + "_" + assetId;
                if (m_store.findMediaClipJob(jobId)) continue;
                nlohmann::json job = {
                    {"id", jobId},
                    {"recordingId", recordingId},
                    {"assetId", assetId},
                    {"startMs", assetTimeMs},
                    {"endMs", assetTimeMs},
                    {"preRollMs", preMs},
                    {"postRollMs", postMs},
                    {"reason", "event:" + eventType},
                    {"status", "pending"},
                    {"createdAtMs", nowMs()},
                    {"updatedAtMs", nowMs()},
                };
                if (!m_store.upsertMediaClipJob(job)) {
                    spdlog::warn("Failed to enqueue clip job {}", jobId);
                }
            }
        }
    }
}

void ControlPlaneServer::clipLoop(std::stop_token st) {
    while (!st.stop_requested()) {
        auto jobs = m_store.listMediaClipJobs("pending", "", 20);
        if (jobs.is_array()) {
            for (const auto& job : jobs) {
                if (st.stop_requested()) break;
                if (job.is_object()) processClipJob(job);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
}

bool ControlPlaneServer::processClipJob(const nlohmann::json& job) {
    const std::string jobId = jStr(job, "id", "");
    auto fail = [&](const std::string& err) {
        nlohmann::json bad = job;
        bad["status"] = "error";
        bad["error"] = err;
        bad["updatedAtMs"] = nowMs();
        m_store.upsertMediaClipJob(bad);
        spdlog::warn("Clip job {} failed: {}", jobId, err);
        return false;
    };
    const std::string recordingId = jStr(job, "recordingId", "");
    nlohmann::json sourceAsset = nlohmann::json::object();
    if (auto a = m_store.findMediaAsset(jStr(job, "assetId", ""))) sourceAsset = *a;
    if (sourceAsset.empty()) {
        auto list = m_store.listMediaAssets("", recordingId, "", 1);
        if (list.is_array() && !list.empty()) sourceAsset = list[0];
    }
    if (sourceAsset.empty()) return fail("asset_not_found");
    auto segments = m_store.listMediaSegments(recordingId);
    if (!segments.is_array() || segments.empty()) return fail("no_segments");

    int64_t anchorStart = jInt64(job, "startMs", 0);
    int64_t anchorEnd = jInt64(job, "endMs", anchorStart);
    if (anchorEnd < anchorStart) std::swap(anchorStart, anchorEnd);
    const int64_t pre = std::max<int64_t>(0, jInt64(job, "preRollMs", 0));
    const int64_t post = std::max<int64_t>(0, jInt64(job, "postRollMs", 0));
    const int64_t rangeStart = std::max<int64_t>(0, anchorStart - pre);
    const int64_t rangeEnd = std::max(rangeStart, anchorEnd + post);
    nlohmann::json selected = nlohmann::json::array();
    for (const auto& seg : segments) {
        if (!seg.is_object()) continue;
        const int64_t s = seg.value("startMs", int64_t{0});
        const int64_t d = std::max<int64_t>(1, seg.value("durationMs", int64_t{0}));
        if (s + d > rangeStart && s < rangeEnd) selected.push_back(seg);
    }
    if (selected.empty()) return fail("no_segments_in_range");

    const std::filesystem::path sourceRoot =
        std::filesystem::path(sourceAsset.value("playlistPath", "")).parent_path();
    const std::filesystem::path clipDir =
        std::filesystem::path(m_cfg.mediaStorageDir) / "clips" / jobId;
    std::error_code ec;
    std::filesystem::create_directories(clipDir, ec);
    if (!sourceRoot.empty()) {
        const auto initSrc = sourceRoot / "init.mp4";
        if (std::filesystem::exists(initSrc, ec)) {
            std::filesystem::copy_file(initSrc, clipDir / "init.mp4",
                                       std::filesystem::copy_options::overwrite_existing, ec);
        }
    }

    const std::string clipAssetId = "asset_" + framedag_auth::randomHex(6);
    std::ostringstream playlist;
    playlist << "#EXTM3U\n#EXT-X-VERSION:7\n";
    int64_t totalMs = 0;
    int64_t maxDurMs = 0;
    int64_t firstStartMs = -1;
    int64_t lastEndMs = 0;
    int64_t totalBytes = 0;
    int idx = 0;
    nlohmann::json clipSegments = nlohmann::json::array();
    for (const auto& seg : selected) {
        const std::filesystem::path src(seg.value("filePath", ""));
        if (!std::filesystem::exists(src, ec)) return fail("segment_file_missing");
        const std::string dstName = "segment_" + std::to_string(idx) + ".m4s";
        std::filesystem::copy_file(src, clipDir / dstName,
                                   std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) return fail("segment_copy_failed");
        int64_t durMs = std::max<int64_t>(1, seg.value("durationMs", int64_t{0}));
        int64_t segStart = seg.value("startMs", int64_t{0});
        if (firstStartMs < 0) firstStartMs = segStart;
        lastEndMs = segStart + durMs;
        totalMs += durMs;
        maxDurMs = std::max(maxDurMs, durMs);
        std::error_code fec;
        totalBytes += static_cast<int64_t>(std::filesystem::file_size(clipDir / dstName, fec));
        playlist << "#EXTINF:" << (static_cast<double>(durMs) / 1000.0) << ",\n"
                 << dstName << "\n";
        clipSegments.push_back({{"recordingId", clipAssetId}, {"seq", idx},
                                {"filePath", (clipDir / dstName).string()},
                                {"startMs", segStart - firstStartMs},
                                {"durationMs", durMs},
                                {"startedAtMs", sourceAsset.value("startedAtMs", int64_t{0}) +
                                                    (segStart - firstStartMs)},
                                {"sizeBytes", static_cast<int64_t>(std::filesystem::file_size(
                                                  clipDir / dstName, fec))}});
        ++idx;
    }
    const int64_t targetDur = std::max<int64_t>(1, (maxDurMs + 999) / 1000);
    std::ostringstream finalPlaylist;
    finalPlaylist << playlist.str() << "#EXT-X-TARGETDURATION:" << targetDur << "\n"
                  << "#EXT-X-MEDIA-SEQUENCE:0\n#EXT-X-MAP:URI=\"init.mp4\"\n"
                  << "#EXT-X-PLAYLIST-TYPE:VOD\n#EXT-X-ENDLIST\n";
    const std::filesystem::path clipPlaylist = clipDir / "index.m3u8";
    {
        std::ofstream out(clipPlaylist);
        out << finalPlaylist.str();
    }
    const int64_t now = nowMs();
    nlohmann::json clipAsset = nlohmann::json::object();
    clipAsset["id"] = clipAssetId;
    clipAsset["kind"] = "clip";
    clipAsset["recordingId"] = clipAssetId;
    clipAsset["sessionId"] = sourceAsset.value("sessionId", "");
    clipAsset["streamId"] = sourceAsset.value("streamId", "");
    clipAsset["name"] = sourceAsset.value("name", "recording") + "-" + jStr(job, "reason", "clip");
    clipAsset["status"] = "ready";
    clipAsset["playlistPath"] = clipPlaylist.string();
    clipAsset["storagePrefix"] = clipDir.string();
    clipAsset["durationMs"] = totalMs;
    clipAsset["startedAtMs"] =
        sourceAsset.value("startedAtMs", int64_t{0}) + (firstStartMs < 0 ? 0 : firstStartMs);
    clipAsset["stoppedAtMs"] = sourceAsset.value("startedAtMs", int64_t{0}) + lastEndMs;
    clipAsset["sizeBytes"] = totalBytes;
    clipAsset["codecVideo"] = sourceAsset.value("codecVideo", "");
    clipAsset["codecAudio"] = sourceAsset.value("codecAudio", "");
    clipAsset["width"] = sourceAsset.value("width", 0);
    clipAsset["height"] = sourceAsset.value("height", 0);
    clipAsset["tags"] = nlohmann::json::array({"clip"});
    clipAsset["sourceEventId"] = sourceAsset.value("sourceEventId", "");
    clipAsset["createdAtMs"] = now;
    clipAsset["updatedAtMs"] = now;
    if (!m_store.upsertMediaAsset(clipAsset)) return fail("asset_store_failed");
    for (auto s : clipSegments) {
        nlohmann::json row = s;
        m_store.upsertMediaSegment(row);
    }
    nlohmann::json done = job;
    done["status"] = "ready";
    done["outputAssetId"] = clipAsset["id"];
    done["error"] = "";
    done["updatedAtMs"] = now;
    m_store.upsertMediaClipJob(done);
    return true;
}


int ControlPlaneServer::cleanupExpiredMedia() {
    int removed = 0;
    const int64_t now = nowMs();
    auto recs = m_store.listMediaRecordings("", "", 1000);
    if (!recs.is_array()) return 0;
    auto removeIfUnderStorage = [&](const std::filesystem::path& dir) {
        if (dir.empty()) return;
        std::error_code ec;
        const auto root = std::filesystem::weakly_canonical(m_cfg.mediaStorageDir, ec);
        const auto target = std::filesystem::weakly_canonical(dir, ec);
        const std::string rootStr = root.string();
        if (target.string().rfind(rootStr + "/", 0) == 0) {
            std::filesystem::remove_all(target, ec);
        }
    };
    for (const auto& rec : recs) {
        if (!rec.is_object()) continue;
        const int64_t retention = rec.value("retentionSec", int64_t{0});
        if (retention <= 0) continue;
        const int64_t stopped = rec.value("stoppedAtMs", int64_t{0});
        const int64_t ref = stopped > 0 ? stopped : rec.value("createdAtMs", int64_t{0});
        if (ref <= 0 || ref + retention * 1000 > now) continue;
        const std::string recId = rec.value("id", "");
        auto assets = m_store.listMediaAssets("", recId, "", 1000);
        if (assets.is_array()) {
            for (const auto& a : assets) {
                if (!a.is_object()) continue;
                const std::string playlist = a.value("playlistPath", "");
                if (!playlist.empty()) {
                    removeIfUnderStorage(std::filesystem::path(playlist).parent_path());
                }
                m_store.deleteMediaAsset(a.value("id", ""));
            }
        }
        const std::string recPlaylist = rec.value("playlistPath", "");
        if (!recPlaylist.empty()) {
            removeIfUnderStorage(std::filesystem::path(recPlaylist).parent_path());
        }
        m_store.deleteMediaRecording(recId);
        ++removed;
    }
    return removed;
}

void ControlPlaneServer::mediaCleanupLoop(std::stop_token st) {
    int ticks = 0;
    while (!st.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (++ticks >= 120) {
            ticks = 0;
            const int removed = cleanupExpiredMedia();
            if (removed > 0) spdlog::info("Media retention cleanup removed {} recordings", removed);
        }
    }
}

bool ControlPlaneServer::handleMediaAssetRoutes(RequestContext& rc) {
    const int64_t ts = nowMs();
    auto audit = [&](const char* action, const std::string& resource, const char* result) {
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, action,
                                    resource, result)) {
            spdlog::warn("Persistence operation failed: appendAuditLog");
        }
    };

    if (rc.path == "/v1/recordings") {
        if (rc.req.method() == http::verb::get) {
            if (!rc.requireScope("media:read")) return true;
            int64_t limit = 100;
            if (!rc.queryInt("limit", 100, 1, 500, limit)) return true;
            const std::string status = queryValue(rc.query, "status");
            const std::string sessionId = queryValue(rc.query, "sessionId");
            rc.send(makeJsonResp(http::status::ok,
                                 {{"recordings",
                                   m_store.listMediaRecordings(status, sessionId,
                                                               static_cast<int>(limit))}},
                                 rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post) {
            if (!rc.requireScope("media:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string id = body.value("id", "rec_" + framedag_auth::randomHex(6));
            body["id"] = id;
            body["createdAtMs"] = body.value<int64_t>("createdAtMs", ts);
            body["updatedAtMs"] = ts;
            if (!body.contains("mode")) body["mode"] = "on_demand";
            if (!body.contains("status")) body["status"] = "pending";
            if (!body.contains("container")) body["container"] = "hls";
            bool hasSource = false;
            nlohmann::json source = nlohmann::json::object();
            if (body.contains("source") && body["source"].is_object()) {
                source = body["source"];
                hasSource = true;
            } else if (body.contains("streamId") && body["streamId"].is_string()) {
                if (auto sd = m_store.findStream(body["streamId"].get<std::string>(), true)) {
                    auto extra = sd->value("extra", nlohmann::json::object());
                    if (sd->contains("source") && (*sd)["source"].is_object()) {
                        source = (*sd)["source"];
                    } else if (extra.is_object() && extra.contains("framedag") &&
                               extra["framedag"].is_object()) {
                        source = extra["framedag"];
                    }
                    if (source.is_object() &&
                        (source.value("type", "") == "framedag" || source.contains("sessionId"))) {
                        hasSource = true;
                    }
                }
            }
            std::string playlistPath =
                (std::filesystem::path(m_cfg.mediaStorageDir) / "recordings" / id /
                 "index.m3u8")
                    .string();
            if (hasSource) {
                body["sessionId"] = jStr(source, "sessionId", jStr(body, "sessionId", ""));
                body["playlistPath"] = playlistPath;
                body["outputPath"] = playlistPath;
                body["metadataPath"] =
                    (std::filesystem::path(playlistPath).parent_path() / "metadata.json").string();
                body["startedAtMs"] = body.value("startedAtMs", ts);
                body["status"] = "starting";
                body["source"] = source;
            }
            if (!m_store.upsertMediaRecording(body)) {
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "store_failed"}}, rc.cors));
                return true;
            }
            if (hasSource) {
                std::error_code dirEc;
                std::filesystem::create_directories(
                    std::filesystem::path(playlistPath).parent_path(), dirEc);
                nlohmann::json recOut;
                std::string startErr;
                if (!startFramedagRecording(id, source, playlistPath, recOut, startErr)) {
                    body["status"] = "error";
                    body["error"] = startErr;
                    body["updatedAtMs"] = nowMs();
                    m_store.upsertMediaRecording(body);
                    audit("recording.start", id, "error");
                    rc.send(makeJsonResp(http::status::bad_gateway,
                                         {{"error", "framedag_recording_start_failed"},
                                          {"detail", startErr},
                                          {"recording", body}},
                                         rc.cors));
                    return true;
                }
                audit("recording.start", id, "ok");
                rc.send(makeJsonResp(http::status::created, recOut, rc.cors));
                return true;
            }
            audit("recording.create", id, "ok");
            rc.send(makeJsonResp(http::status::created, *m_store.findMediaRecording(id), rc.cors));
            return true;
        }
    }

    static const std::regex recRe("^/v1/recordings/([^/]+)$");
    static const std::regex recStopRe("^/v1/recordings/([^/]+)/stop$");
    static const std::regex recSegRe("^/v1/recordings/([^/]+)/segments$");
    static const std::regex recCompleteRe("^/v1/recordings/([^/]+)/complete$");
    std::smatch rm;
    if (std::regex_match(rc.path, rm, recRe)) {
        const std::string id = rm[1].str();
        auto rec = m_store.findMediaRecording(id);
        if (!rec) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "recording_not_found"}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get) {
            if (!rc.requireScope("media:read")) return true;
            (*rec)["segments"] = m_store.listMediaSegments(id);
            rc.send(makeJsonResp(http::status::ok, *rec, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_) {
            if (!rc.requireScope("media:write")) return true;
            m_store.deleteMediaRecording(id);
            audit("recording.delete", id, "ok");
            rc.send(makeJsonResp(http::status::ok, {{"ok", true}, {"id", id}}, rc.cors));
            return true;
        }
    }
    if (std::regex_match(rc.path, rm, recStopRe) && rc.req.method() == http::verb::post) {
        if (!rc.requireScope("media:write")) return true;
        const std::string id = rm[1].str();
        auto rec = m_store.findMediaRecording(id);
        if (!rec) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "recording_not_found"}}, rc.cors));
            return true;
        }
        auto source = rec->value("source", nlohmann::json::object());
        if (source.is_object()) {
            const std::string sid = jStr(source, "framedagSessionId", "");
            const std::string rid = jStr(source, "framedagRecordingId", "");
            if (!sid.empty() && !rid.empty()) {
                int st = 0;
                std::string err;
                framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sid) +
                                             "/recordings/" + urlEncodePath(rid),
                                nlohmann::json::object(), st, err);
                if (st < 200 || st >= 300) {
                    spdlog::warn("Framedag recording stop failed for {}: {}", id, err);
                }
            }
        }
        nlohmann::json metadata = nlohmann::json::object();
        if (!rc.req.body().empty()) {
            auto parsed = nlohmann::json::parse(rc.req.body(), nullptr, false);
            if (parsed.is_object()) {
                metadata = parsed.contains("metadata") && parsed["metadata"].is_object()
                               ? parsed["metadata"] : parsed;
            }
        }
        if (metadata.empty() && !rec->value("metadataPath", "").empty()) {
            std::ifstream in(rec->value("metadataPath", ""));
            if (in) {
                auto parsed = nlohmann::json::parse(in, nullptr, false);
                if (!parsed.is_discarded() && parsed.is_object()) metadata = parsed;
            }
        }
        if (!metadata.empty() || !rec->value("playlistPath", "").empty()) {
            nlohmann::json recOut = *rec;
            nlohmann::json assetOut;
            std::string err;
            if (ingestRecordingMetadata(id, metadata, recOut, assetOut, err)) {
                audit("recording.stop", id, "ok");
                rc.send(makeJsonResp(http::status::ok, recOut, rc.cors));
                return true;
            }
        }
        (*rec)["status"] = "stopped";
        (*rec)["stoppedAtMs"] = ts;
        (*rec)["updatedAtMs"] = ts;
        const int64_t started = (*rec).value("startedAtMs", int64_t{0});
        if (started > 0 && ts > started) (*rec)["durationMs"] = ts - started;
        m_store.upsertMediaRecording(*rec);
        audit("recording.stop", id, "ok");
        rc.send(makeJsonResp(http::status::ok, *rec, rc.cors));
        return true;
    }
    if (std::regex_match(rc.path, rm, recCompleteRe) && rc.req.method() == http::verb::post) {
        if (!rc.requireScope("media:write")) return true;
        const std::string id = rm[1].str();
        auto rec = m_store.findMediaRecording(id);
        if (!rec) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "recording_not_found"}}, rc.cors));
            return true;
        }
        nlohmann::json metadata = nlohmann::json::object();
        if (!rc.req.body().empty()) {
            auto parsed = nlohmann::json::parse(rc.req.body(), nullptr, false);
            if (parsed.is_object()) {
                metadata = parsed.contains("metadata") && parsed["metadata"].is_object()
                               ? parsed["metadata"] : parsed;
            }
        }
        if (metadata.empty() && !rec->value("metadataPath", "").empty()) {
            std::ifstream in(rec->value("metadataPath", ""));
            if (in) {
                auto parsed = nlohmann::json::parse(in, nullptr, false);
                if (!parsed.is_discarded() && parsed.is_object()) metadata = parsed;
            }
        }
        nlohmann::json recOut;
        nlohmann::json assetOut;
        std::string err;
        if (!ingestRecordingMetadata(id, metadata, recOut, assetOut, err)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", err}}, rc.cors));
            return true;
        }
        audit("recording.complete", id, "ok");
        rc.send(makeJsonResp(http::status::ok,
                             {{"ok", true},
                              {"recording", recOut},
                              {"asset", assetOut},
                              {"segments", m_store.listMediaSegments(id)}},
                             rc.cors));
        return true;
    }

    if (std::regex_match(rc.path, rm, recSegRe)) {
        const std::string id = rm[1].str();
        if (!m_store.findMediaRecording(id)) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "recording_not_found"}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get) {
            if (!rc.requireScope("media:read")) return true;
            rc.send(makeJsonResp(http::status::ok,
                                 {{"segments", m_store.listMediaSegments(id)}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post) {
            if (!rc.requireScope("media:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            nlohmann::json list = body.contains("segments") && body["segments"].is_array()
                                      ? body["segments"]
                                      : nlohmann::json::array({body});
            int count = 0;
            for (auto seg : list) {
                if (!seg.is_object()) continue;
                seg["recordingId"] = id;
                if (!seg.contains("seq")) seg["seq"] = count;
                if (m_store.upsertMediaSegment(seg)) ++count;
            }
            rc.send(makeJsonResp(http::status::ok, {{"ok", true}, {"count", count}}, rc.cors));
            return true;
        }
    }

    if (rc.path == "/v1/assets") {
        if (rc.req.method() == http::verb::get) {
            if (!rc.requireScope("media:read")) return true;
            int64_t limit = 200;
            if (!rc.queryInt("limit", 200, 1, 1000, limit)) return true;
            rc.send(makeJsonResp(http::status::ok,
                                 {{"assets", m_store.listMediaAssets(
                                                  queryValue(rc.query, "kind"),
                                                  queryValue(rc.query, "recordingId"),
                                                  queryValue(rc.query, "search"),
                                                  static_cast<int>(limit))}},
                                 rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post) {
            if (!rc.requireScope("media:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string id = body.value("id", "asset_" + framedag_auth::randomHex(6));
            body["id"] = id;
            body["createdAtMs"] = body.value<int64_t>("createdAtMs", ts);
            body["updatedAtMs"] = ts;
            if (!body.contains("kind")) body["kind"] = "recording";
            if (!body.contains("status")) body["status"] = "ready";
            if (!m_store.upsertMediaAsset(body)) {
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "store_failed"}}, rc.cors));
                return true;
            }
            audit("asset.create", id, "ok");
            rc.send(makeJsonResp(http::status::created, *m_store.findMediaAsset(id), rc.cors));
            return true;
        }
    }

    static const std::regex assetRe("^/v1/assets/([^/]+)$");
    static const std::regex assetEvRe("^/v1/assets/([^/]+)/events$");
    static const std::regex assetPlayRe("^/v1/assets/([^/]+)/playback$");
    static const std::regex assetClipRe("^/v1/assets/([^/]+)/clips$");
    if (std::regex_match(rc.path, rm, assetRe)) {
        const std::string id = rm[1].str();
        auto asset = m_store.findMediaAsset(id);
        if (!asset) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "asset_not_found"}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get) {
            if (!rc.requireScope("media:read")) return true;
            const std::string recId = asset->value("recordingId", "");
            (*asset)["events"] = m_store.listMediaEventMarkers(id, recId);
            (*asset)["segments"] = recId.empty() ? nlohmann::json::array()
                                                 : m_store.listMediaSegments(recId);
            rc.send(makeJsonResp(http::status::ok, *asset, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_) {
            if (!rc.requireScope("media:write")) return true;
            m_store.deleteMediaAsset(id);
            audit("asset.delete", id, "ok");
            rc.send(makeJsonResp(http::status::ok, {{"ok", true}, {"id", id}}, rc.cors));
            return true;
        }
    }

    if (std::regex_match(rc.path, rm, assetEvRe)) {
        const std::string aid = rm[1].str();
        auto asset = m_store.findMediaAsset(aid);
        if (!asset) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "asset_not_found"}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get) {
            if (!rc.requireScope("media:read")) return true;
            rc.send(makeJsonResp(http::status::ok,
                                 {{"events", m_store.listMediaEventMarkers(
                                                 aid, asset->value("recordingId", ""))}},
                                 rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post) {
            if (!rc.requireScope("media:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string id = body.value("id", "mk_" + framedag_auth::randomHex(6));
            body["id"] = id;
            body["assetId"] = aid;
            if (!body.contains("recordingId")) body["recordingId"] = asset->value("recordingId", "");
            body["createdAtMs"] = ts;
            if (!m_store.upsertMediaEventMarker(body)) {
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "store_failed"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, body, rc.cors));
            return true;
        }
    }

    if (std::regex_match(rc.path, rm, assetPlayRe) && rc.req.method() == http::verb::get) {
        if (!rc.requireScope("media:read")) return true;
        const std::string aid = rm[1].str();
        auto asset = m_store.findMediaAsset(aid);
        if (!asset) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "asset_not_found"}}, rc.cors));
            return true;
        }
        const std::string recId = asset->value("recordingId", "");
        const std::string playlistPath = asset->value("playlistPath", "");
        const bool ready = asset->value("status", "") == "ready" && !playlistPath.empty();
        const int64_t expiresAtMs = ts + 3600 * 1000;
        const std::string token = makeMediaToken(aid, expiresAtMs);
        nlohmann::json playback = {
            {"mode", "vod"}, {"ready", ready}, {"expiresAtMs", expiresAtMs},
            {"token", token}};
        if (ready) {
            const std::string filename =
                std::filesystem::path(playlistPath).filename().string();
            std::string base = "/v1/media/" + urlEncodePath(aid) + "/" +
                               urlEncodePath(token) + "/";
            if (!m_cfg.mediaPublicBaseUrl.empty()) {
                std::string prefix = m_cfg.mediaPublicBaseUrl;
                while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
                base = prefix + base;
            }
            playback["baseUrl"] = base;
            playback["playlistUrl"] = base + urlEncodePath(filename);
        }
        rc.send(makeJsonResp(http::status::ok,
                             {{"asset", *asset},
                              {"events", m_store.listMediaEventMarkers(aid, recId)},
                              {"playback", playback}},
                             rc.cors));
        return true;
    }

    if (std::regex_match(rc.path, rm, assetClipRe) && rc.req.method() == http::verb::post) {
        if (!rc.requireScope("media:write")) return true;
        const std::string aid = rm[1].str();
        auto asset = m_store.findMediaAsset(aid);
        if (!asset) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "asset_not_found"}}, rc.cors));
            return true;
        }
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string cid = body.value("id", "clip_" + framedag_auth::randomHex(6));
        body["id"] = cid;
        body["assetId"] = aid;
        if (!body.contains("recordingId")) body["recordingId"] = asset->value("recordingId", "");
        if (body.value("recordingId", "").empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "missing_recording_id"}}, rc.cors));
            return true;
        }
        body["createdAtMs"] = body.value<int64_t>("createdAtMs", ts);
        body["updatedAtMs"] = ts;
        if (!body.contains("status")) body["status"] = "pending";
        if (!m_store.upsertMediaClipJob(body)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "store_failed"}}, rc.cors));
            return true;
        }
        audit("clip.create", cid, "ok");
        rc.send(makeJsonResp(http::status::created, *m_store.findMediaClipJob(cid), rc.cors));
        return true;
    }

    if (rc.path == "/v1/media/cleanup" && rc.req.method() == http::verb::post) {
        if (!rc.requireScope("media:write")) return true;
        const int removed = cleanupExpiredMedia();
        audit("media.cleanup", "media", "ok");
        rc.send(makeJsonResp(http::status::ok, {{"ok", true}, {"removed", removed}}, rc.cors));
        return true;
    }
    if (rc.path == "/v1/clips" && rc.req.method() == http::verb::get) {
        if (!rc.requireScope("media:read")) return true;
        int64_t limit = 100;
        if (!rc.queryInt("limit", 100, 1, 500, limit)) return true;
        rc.send(makeJsonResp(http::status::ok,
                             {{"clips", m_store.listMediaClipJobs(
                                            queryValue(rc.query, "status"),
                                            queryValue(rc.query, "recordingId"),
                                            static_cast<int>(limit))}},
                             rc.cors));
        return true;
    }
    static const std::regex clipRe("^/v1/clips/([^/]+)$");
    if (std::regex_match(rc.path, rm, clipRe) && rc.req.method() == http::verb::get) {
        if (!rc.requireScope("media:read")) return true;
        auto job = m_store.findMediaClipJob(rm[1].str());
        if (!job) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "clip_not_found"}}, rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok, *job, rc.cors));
        return true;
    }
    return false;
}



} // namespace framedag_cp
