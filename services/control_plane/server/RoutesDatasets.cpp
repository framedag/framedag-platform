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

bool ControlPlaneServer::handleDatasetRoutes(RequestContext& rc) {
    // 1. Archive import route MUST run before /v1/datasets/:id regex.
    if (rc.req.method() == http::verb::post && rc.path == "/v1/datasets/import-archive") {
        if (!rc.requireScope("pipelines:write")) return true;
        const std::string ct = [&] {
            auto it = rc.req.find(http::field::content_type);
            if (it == rc.req.end()) return std::string();
            std::string v(it->value());
            std::transform(v.begin(), v.end(), v.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return v;
        }();
        const bool rawZip = ct.find("application/zip") != std::string::npos ||
                            ct.find("application/octet-stream") != std::string::npos;

        std::string id;
        std::string name;
        std::string description;
        std::string task = "auto";
        std::string format = "auto";
        std::string note = "archive import";
        std::string archiveBase64;
        std::string localPath;
        if (rawZip) {
            id = queryValue(rc.query, "id");
            name = queryValue(rc.query, "name", "Imported Dataset");
            description = queryValue(rc.query, "description");
            task = queryValue(rc.query, "task", "auto");
            format = queryValue(rc.query, "format", "auto");
            note = queryValue(rc.query, "note", "archive import");
        } else {
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            id = body.value("id", "");
            name = body.value("name", "");
            description = body.value("description", "");
            task = body.value("task", "auto");
            format = body.value("format", "auto");
            note = body.value("note", "archive import");
            archiveBase64 = body.value("archiveBase64", "");
            localPath = body.value("localPath", "");
        }
        if (name.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "missing_name"}}, rc.cors));
            return true;
        }
        if (id.empty()) id = "ds_" + framedag_auth::randomHex(6);
        if (!std::regex_match(id, std::regex("^[A-Za-z0-9_.-]{1,80}$"))) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_dataset_id"}},
                                 rc.cors));
            return true;
        }
        if (m_store.findDataset(id)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "dataset_exists"}}, rc.cors));
            return true;
        }
        if (task != "auto" && !isValidTaskName(task)) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "unsupported_task"}, {"detail", task}}, rc.cors));
            return true;
        }
        if (format != "auto" && format != "folder" && format != "yolo" && format != "coco") {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "unsupported_dataset_format"}, {"detail", format}},
                                 rc.cors));
            return true;
        }

        const std::string importer = resolveDatasetImporter();
        if (importer.empty()) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "dataset_importer_not_found"}}, rc.cors));
            return true;
        }
        const std::string versionId = "dsv_" + framedag_auth::randomHex(6);
        const std::filesystem::path dsDir =
            std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "datasets" / id);
        const std::filesystem::path versionDir = dsDir / versionId;
        std::error_code ec;
        std::filesystem::create_directories(versionDir, ec);
        if (ec) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "dataset_dir_failed"}, {"detail", ec.message()}},
                                 rc.cors));
            return true;
        }

        std::filesystem::path zipPath;
        bool removeZip = false;
        if (rawZip) {
            if (rc.req.body().empty()) {
                std::filesystem::remove_all(dsDir, ec);
                rc.send(makeJsonResp(http::status::bad_request, {{"error", "empty_archive"}},
                                     rc.cors));
                return true;
            }
            zipPath = versionDir / "upload.zip";
            removeZip = true;
            if (!writeFileBytes(zipPath.string(), rc.req.body().data(), rc.req.body().size())) {
                std::filesystem::remove_all(dsDir, ec);
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "write_archive_failed"}}, rc.cors));
                return true;
            }
        } else if (!archiveBase64.empty()) {
            std::string b64 = archiveBase64;
            const size_t comma = b64.find(',');
            if (b64.rfind("data:", 0) == 0 && comma != std::string::npos) {
                b64 = b64.substr(comma + 1);
            }
            auto decoded = framedag_auth::base64Decode(b64);
            if (!decoded || decoded->empty() || decoded->size() > 64 * 1024 * 1024) {
                std::filesystem::remove_all(dsDir, ec);
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_archive_base64"}}, rc.cors));
                return true;
            }
            zipPath = versionDir / "upload.zip";
            removeZip = true;
            if (!writeFileBytes(zipPath.string(), decoded->data(), decoded->size())) {
                std::filesystem::remove_all(dsDir, ec);
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "write_archive_failed"}}, rc.cors));
                return true;
            }
        } else if (!localPath.empty()) {
            const auto canon = std::filesystem::weakly_canonical(localPath, ec);
            if (ec || !std::filesystem::is_regular_file(canon, ec)) {
                std::filesystem::remove_all(dsDir, ec);
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "archive_not_found"}}, rc.cors));
                return true;
            }
            zipPath = canon;
        } else {
            std::filesystem::remove_all(dsDir, ec);
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "missing_archive"}},
                                 rc.cors));
            return true;
        }

        const std::string pyBin = resolvePythonInterpreter();
        std::string stdoutStr;
        std::string stderrStr;
        int exitCode = -1;
        const bool ran = runCommandCapture(
            {pyBin, importer, "--archive", zipPath.string(), "--output-dir", versionDir.string(),
             "--task", task, "--format", format},
            stdoutStr, stderrStr, exitCode);
        if (removeZip) std::filesystem::remove(zipPath, ec);
        auto res = nlohmann::json::parse(lastJsonObjectLine(stdoutStr), nullptr, false);
        if (!ran || exitCode != 0 || res.is_discarded() || !res.is_object() ||
            !res.value("ok", false)) {
            std::filesystem::remove_all(dsDir, ec);
            std::string detail;
            if (!res.is_discarded() && res.is_object() && res.contains("error") &&
                res["error"].is_string()) {
                detail = res["error"].get<std::string>();
            } else if (!stderrStr.empty()) {
                detail = stderrStr;
            } else if (!stdoutStr.empty()) {
                detail = stdoutStr;
            } else {
                detail = "importer exited with code " + std::to_string(exitCode);
            }
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "dataset_import_failed"}, {"detail", detail}},
                                 rc.cors));
            return true;
        }

        const std::string importedTask = res.value("task", task == "auto" ? "classification" : task);
        const std::string importedFormat = res.value("format", format);
        const auto labels = res.value("labels", nlohmann::json::array());
        const auto samples = res.value("samples", nlohmann::json::array());
        const auto stats = res.value("stats", nlohmann::json::object());
        const int64_t ts = nowMs();
        nlohmann::json ds = {
            {"id", id},
            {"name", name},
            {"description", description},
            {"task", importedTask},
            {"labels", labels},
            {"samples", samples},
            {"createdAt", ts},
            {"updatedAt", ts},
        };
        if (!m_store.upsertDataset(ds)) {
            std::filesystem::remove_all(dsDir, ec);
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        const std::string manifestSha =
            framedag_auth::sha256Hex(labels.dump() + samples.dump());
        nlohmann::json versionDoc = {
            {"id", versionId},
            {"datasetId", id},
            {"version", 1},
            {"status", "frozen"},
            {"task", importedTask},
            {"labels", labels},
            {"samples", samples},
            {"source", "archive_" + importedFormat},
            {"note", note},
            {"manifestSha256", manifestSha},
            {"createdAt", ts},
            {"frozenAt", ts},
            {"metadata", {{"format", importedFormat}, {"stats", stats}}},
        };
        if (!m_store.upsertDatasetVersion(versionDoc)) {
            std::filesystem::remove_all(dsDir, ec);
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                     "dataset.import_archive", id, "ok");
        auto enriched = m_store.findDataset(id);
        auto savedVer = m_store.findDatasetVersion(versionId, false);
        nlohmann::json resp = enriched ? *enriched : ds;
        resp["dataset"] = enriched ? *enriched : ds;
        resp["version"] = savedVer ? *savedVer : versionDoc;
        resp["stats"] = stats;
        rc.send(makeJsonResp(http::status::created, resp, rc.cors));
        return true;
    }

    // 2. Sample image preview route: /v1/datasets/:id/versions/:versionId/samples/:sampleId/image
    {
        static const std::regex sampleImgRe(
            "^/v1/datasets/([^/]+)/versions/([^/]+)/samples/([^/]+)/image$");
        std::smatch sm;
        if (std::regex_match(rc.path, sm, sampleImgRe)) {
            if (rc.req.method() != http::verb::get) return false;
            if (!rc.requireScope("pipelines:read")) return true;
            const std::string datasetId = sm[1].str();
            const std::string versionId = sm[2].str();
            const std::string sampleId = sm[3].str();
            auto versionOpt = m_store.findDatasetVersion(versionId, true);
            if (!versionOpt || versionOpt->value("datasetId", "") != datasetId) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "version_not_found"}},
                                     rc.cors));
                return true;
            }
            std::string imagePath;
            for (const auto& s : versionOpt->value("samples", nlohmann::json::array())) {
                if (s.is_object() && s.value("id", "") == sampleId) {
                    imagePath = s.value("imagePath", "");
                    break;
                }
            }
            if (imagePath.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "sample_not_found"}},
                                     rc.cors));
                return true;
            }
            if (!isPathContainedIn(imagePath, m_cfg.dataDir)) {
                rc.send(makeJsonResp(http::status::forbidden, {{"error", "invalid_sample_path"}},
                                     rc.cors));
                return true;
            }
            std::string bytes = readFileBytes(imagePath);
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "sample_image_missing"}},
                                     rc.cors));
                return true;
            }
            std::string mime = "application/octet-stream";
            if (bytes.size() >= 8 &&
                static_cast<unsigned char>(bytes[0]) == 0x89 && bytes[1] == 'P' &&
                bytes[2] == 'N' && bytes[3] == 'G') {
                mime = "image/png";
            } else if (bytes.size() >= 3 &&
                       static_cast<unsigned char>(bytes[0]) == 0xFF &&
                       static_cast<unsigned char>(bytes[1]) == 0xD8 &&
                       static_cast<unsigned char>(bytes[2]) == 0xFF) {
                mime = "image/jpeg";
            } else if (bytes.size() >= 12 &&
                       bytes.compare(0, 4, "RIFF") == 0 &&
                       bytes.compare(8, 4, "WEBP") == 0) {
                mime = "image/webp";
            } else if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M') {
                mime = "image/bmp";
            } else if (bytes.size() >= 4 && bytes.compare(0, 4, "GIF8") == 0) {
                mime = "image/gif";
            }
            rc.send(makeBinaryResp(http::status::ok, mime, std::move(bytes), "", rc.cors));
            return true;
        }
    }

    // Dataset versions: /v1/datasets/:id/versions[/:versionId[/samples|freeze|import-events]]
    {
        static const std::regex dsVerRe(
            "^/v1/datasets/([^/]+)/versions(?:/([^/]+))?(?:/(samples|freeze|import-events))?$");
        std::smatch vm;
        if (std::regex_match(rc.path, vm, dsVerRe)) {
            const std::string datasetId = vm[1].str();
            const bool hasVersion = vm[2].matched;
            const std::string versionId = hasVersion ? vm[2].str() : "";
            const std::string action = vm[3].matched ? vm[3].str() : "";
            auto ds = m_store.findDataset(datasetId);
            if (!ds) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "dataset_not_found"}},
                                     rc.cors));
                return true;
            }
            if (rc.req.method() == http::verb::get && !hasVersion) {
                if (!rc.requireScope("pipelines:read")) return true;
                if (m_store.listDatasetVersions(datasetId).empty()) {
                    ensureLegacyDatasetVersion(m_store, datasetId);
                }
                rc.send(makeJsonResp(http::status::ok,
                                     {{"versions", m_store.listDatasetVersions(datasetId)}},
                                     rc.cors));
                return true;
            }
            if (rc.req.method() == http::verb::post && !hasVersion) {
                if (!rc.requireScope("pipelines:write")) return true;
                nlohmann::json body;
                if (!rc.parseBody(body)) return true;
                const std::string copyFrom = body.value("copyFromVersionId", "");
                nlohmann::json labels = ds->value("labels", nlohmann::json::array());
                nlohmann::json samples = nlohmann::json::array();
                std::string source = body.value("source", "upload");
                if (!copyFrom.empty()) {
                    auto srcVer = m_store.findDatasetVersion(copyFrom, true);
                    if (!srcVer || srcVer->value("datasetId", "") != datasetId) {
                        rc.send(makeJsonResp(http::status::bad_request,
                                             {{"error", "source_version_not_found"}}, rc.cors));
                        return true;
                    }
                    labels = srcVer->value("labels", nlohmann::json::array());
                    samples = srcVer->value("samples", nlohmann::json::array());
                    source = body.value("source", "copy");
                } else if (body.contains("labels") && body["labels"].is_array()) {
                    labels = body["labels"];
                }
                int nextVersion = 1;
                for (const auto& existing : m_store.listDatasetVersions(datasetId)) {
                    nextVersion = std::max(nextVersion, existing.value("version", 0) + 1);
                }
                const int64_t ts = nowMs();
                nlohmann::json versionDoc = {
                    {"id", "dsv_" + framedag_auth::randomHex(6)},
                    {"datasetId", datasetId},
                    {"version", nextVersion},
                    {"status", "draft"},
                    {"task", ds->value("task", "classification")},
                    {"labels", labels},
                    {"samples", samples},
                    {"source", source},
                    {"note", body.value("note", "")},
                    {"manifestSha256", ""},
                    {"createdAt", ts},
                    {"frozenAt", 0},
                };
                if (!m_store.upsertDatasetVersion(versionDoc)) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "persist_failed"}}, rc.cors));
                    return true;
                }
                (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                             "dataset.version.create", versionDoc["id"].get<std::string>(),
                                             "ok");
                auto saved = m_store.findDatasetVersion(versionDoc["id"], true);
                rc.send(makeJsonResp(http::status::created, saved ? *saved : versionDoc, rc.cors));
                return true;
            }
            auto versionOpt = m_store.findDatasetVersion(versionId, true);
            if (!versionOpt || versionOpt->value("datasetId", "") != datasetId) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "version_not_found"}},
                                     rc.cors));
                return true;
            }
            auto version = *versionOpt;
            if (rc.req.method() == http::verb::get && action.empty()) {
                if (!rc.requireScope("pipelines:read")) return true;
                rc.send(makeJsonResp(http::status::ok, version, rc.cors));
                return true;
            }
            if (rc.req.method() != http::verb::post) return false;
            if (!rc.requireScope("pipelines:write")) return true;
            if (version.value("status", "") != "draft") {
                rc.send(makeJsonResp(http::status::conflict,
                                     {{"error", "version_not_draft"},
                                      {"status", version.value("status", "")}},
                                     rc.cors));
                return true;
            }
            if (action == "samples") {
                nlohmann::json body;
                if (!rc.parseBody(body)) return true;
                nlohmann::json incoming = body.contains("samples") && body["samples"].is_array()
                                              ? body["samples"]
                                              : nlohmann::json::array({body});
                if (incoming.empty()) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "samples_required"}}, rc.cors));
                    return true;
                }
                auto labels = version.value("labels", nlohmann::json::array());
                auto samples = version.value("samples", nlohmann::json::array());
                const std::string verTask = version.value("task", ds->value("task", "classification"));
                const bool requireLabel = (verTask == "classification");
                const std::filesystem::path samplesDir =
                    std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "datasets" /
                                              datasetId / versionId / "samples");
                std::error_code ec;
                std::filesystem::create_directories(samplesDir, ec);
                if (ec) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "dataset_dir_failed"}}, rc.cors));
                    return true;
                }
                std::string failDetail;
                for (const auto& itemSample : incoming) {
                    if (!itemSample.is_object()) {
                        failDetail = "invalid sample object";
                        break;
                    }
                    int labelIdx = -1;
                    std::string label;
                    if (itemSample.contains("label")) {
                        if (itemSample["label"].is_string()) {
                            label = itemSample["label"].get<std::string>();
                            for (size_t i = 0; i < labels.size(); ++i) {
                                if (labels[i].is_string() && labels[i].get<std::string>() == label) {
                                    labelIdx = static_cast<int>(i);
                                    break;
                                }
                            }
                        } else if (itemSample["label"].is_number_integer()) {
                            const int v = itemSample["label"].get<int>();
                            if (v >= 0 && v < static_cast<int>(labels.size())) {
                                labelIdx = v;
                                label = labels[static_cast<size_t>(v)].get<std::string>();
                            }
                        }
                    }
                    if (requireLabel && labelIdx < 0) {
                        failDetail = "sample label must be in labels";
                        break;
                    }
                    std::string b64 = itemSample.value("imageBase64", "");
                    const size_t comma = b64.find(',');
                    if (b64.rfind("data:", 0) == 0 && comma != std::string::npos) {
                        b64 = b64.substr(comma + 1);
                    }
                    auto decoded = framedag_auth::base64Decode(b64);
                    if (!decoded || decoded->empty() || decoded->size() > 64 * 1024 * 1024) {
                        failDetail = "invalid imageBase64";
                        break;
                    }
                    const size_t idx = samples.size();
                    const auto samplePath = samplesDir / ("sample_" + std::to_string(idx) + ".img");
                    if (!writeFileBytes(samplePath.string(), decoded->data(), decoded->size())) {
                        failDetail = "failed to write sample image";
                        break;
                    }
                    nlohmann::json sampleDoc = {
                        {"id", "s_" + std::to_string(idx)},
                        {"imagePath", samplePath.string()},
                    };
                    if (labelIdx >= 0) {
                        sampleDoc["label"] = label;
                        sampleDoc["labelIndex"] = labelIdx;
                    } else if (!label.empty()) {
                        sampleDoc["label"] = label;
                    }
                    if (itemSample.contains("annotations") && itemSample["annotations"].is_array()) {
                        sampleDoc["annotations"] = itemSample["annotations"];
                    }
                    if (itemSample.contains("split") && itemSample["split"].is_string()) {
                        sampleDoc["split"] = itemSample["split"];
                    }
                    if (itemSample.contains("width") && itemSample["width"].is_number()) {
                        sampleDoc["width"] = itemSample["width"];
                    }
                    if (itemSample.contains("height") && itemSample["height"].is_number()) {
                        sampleDoc["height"] = itemSample["height"];
                    }
                    samples.push_back(std::move(sampleDoc));
                }
                if (!failDetail.empty()) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "invalid_sample"}, {"detail", failDetail}},
                                         rc.cors));
                    return true;
                }
                version["labels"] = labels;
                version["samples"] = samples;
                if (!m_store.upsertDatasetVersion(version)) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "persist_failed"}}, rc.cors));
                    return true;
                }
                auto saved = m_store.findDatasetVersion(versionId, true);
                rc.send(makeJsonResp(http::status::ok, saved ? *saved : version, rc.cors));
                return true;
            }
            if (action == "freeze") {
                auto samples = version.value("samples", nlohmann::json::array());
                if (samples.empty()) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "samples_required"}}, rc.cors));
                    return true;
                }
                const int64_t ts = nowMs();
                const auto labels = version.value("labels", nlohmann::json::array());
                version["status"] = "frozen";
                version["manifestSha256"] =
                    framedag_auth::sha256Hex(labels.dump() + samples.dump());
                version["frozenAt"] = ts;
                if (!m_store.upsertDatasetVersion(version)) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "persist_failed"}}, rc.cors));
                    return true;
                }
                const int64_t createdAt = ds->value<int64_t>("createdAt", ts);
                nlohmann::json updatedDs = {
                    {"id", datasetId},
                    {"name", ds->value("name", datasetId)},
                    {"description", ds->value("description", "")},
                    {"task", ds->value("task", "classification")},
                    {"labels", labels},
                    {"samples", samples},
                    {"createdAt", createdAt},
                    {"updatedAt", ts},
                };
                (void)m_store.upsertDataset(updatedDs);
                (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                             "dataset.version.freeze", versionId, "ok");
                auto saved = m_store.findDatasetVersion(versionId, true);
                rc.send(makeJsonResp(http::status::ok, saved ? *saved : version, rc.cors));
                return true;
            }
            if (action == "import-events") {
                nlohmann::json body;
                if (!rc.parseBody(body)) return true;
                auto labels = version.value("labels", nlohmann::json::array());
                auto samples = version.value("samples", nlohmann::json::array());
                std::string defaultLabel = body.value("label", "");
                if (!defaultLabel.empty()) {
                    bool exists = std::any_of(labels.begin(), labels.end(),
                                              [&](const nlohmann::json& l) {
                                                  return l.is_string() &&
                                                         l.get<std::string>() == defaultLabel;
                                              });
                    if (!exists) labels.push_back(defaultLabel);
                }
                if (labels.empty()) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "label_required"}}, rc.cors));
                    return true;
                }
                const auto pickLabel = [&](const std::string& candidate) {
                    if (!defaultLabel.empty()) return defaultLabel;
                    if (!candidate.empty()) {
                        for (const auto& l : labels) {
                            if (l.is_string() && l.get<std::string>() == candidate)
                                return candidate;
                        }
                    }
                    return labels[0].get<std::string>();
                };
                const std::filesystem::path samplesDir =
                    std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "datasets" /
                                              datasetId / versionId / "samples");
                std::error_code ec;
                std::filesystem::create_directories(samplesDir, ec);
                if (ec) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "dataset_dir_failed"}}, rc.cors));
                    return true;
                }
                nlohmann::json errors = nlohmann::json::array();
                int imported = 0;
                auto addSample = [&](const std::string& sourcePath,
                                     const std::string& label,
                                     nlohmann::json provenance) {
                    const std::string bytes = readFileBytes(sourcePath);
                    if (bytes.empty()) {
                        errors.push_back(provenance);
                        return;
                    }
                    const size_t idx = samples.size();
                    const auto dst = samplesDir / ("sample_" + std::to_string(idx) + ".img");
                    if (!writeFileBytes(dst.string(), bytes.data(), bytes.size())) {
                        errors.push_back(provenance);
                        return;
                    }
                    provenance["imagePath"] = dst.string();
                    provenance["label"] = label;
                    provenance["id"] = "s_" + std::to_string(idx);
                    samples.push_back(std::move(provenance));
                    ++imported;
                };
                if (body.contains("evaluationId") && body["evaluationId"].is_string()) {
                    const std::string evalId = body["evaluationId"].get<std::string>();
                    auto eval = m_store.findEvaluation(evalId);
                    if (!eval) {
                        errors.push_back({{"sourceType", "evaluation"}, {"sourceId", evalId},
                                          {"error", "not_found"}});
                    } else {
                        std::set<std::string> wanted;
                        if (body.contains("sampleIds") && body["sampleIds"].is_array()) {
                            for (const auto& sid : body["sampleIds"]) {
                                if (sid.is_string()) wanted.insert(sid.get<std::string>());
                            }
                        }
                        for (const auto& s : eval->value("samples", nlohmann::json::array())) {
                            if (!s.is_object()) continue;
                            const std::string sid = s.value("sampleId", "");
                            if (!wanted.empty() && !wanted.count(sid)) continue;
                            if (wanted.empty() && s.value("correct", false)) continue;
                            addSample(s.value("imagePath", ""),
                                      pickLabel(s.value("label", "")),
                                      {{"sourceType", "evaluation"},
                                       {"sourceEvaluationId", evalId},
                                       {"sourceSampleId", sid},
                                       {"predictedLabel", s.value("prediction", "")},
                                       {"correct", s.value("correct", false)}});
                        }
                    }
                }
                if (body.contains("hardExampleIds") && body["hardExampleIds"].is_array()) {
                    for (const auto& idVal : body["hardExampleIds"]) {
                        if (!idVal.is_string()) continue;
                        const std::string hid = idVal.get<std::string>();
                        auto hx = m_store.findHardExample(hid);
                        if (!hx) {
                            errors.push_back({{"sourceType", "hard_example"}, {"sourceId", hid},
                                              {"error", "not_found"}});
                            continue;
                        }
                        addSample(hx->value("imagePath", ""),
                                  pickLabel(hx->value("label", "")),
                                  {{"sourceType", "hard_example"}, {"sourceId", hid},
                                   {"sourceEventId", hx->value("eventId", "")}});
                    }
                }
                if (body.contains("eventIds") && body["eventIds"].is_array()) {
                    for (const auto& idVal : body["eventIds"]) {
                        if (!idVal.is_string()) continue;
                        const std::string eid = idVal.get<std::string>();
                        auto ev = m_store.findEvent(eid);
                        if (!ev) {
                            errors.push_back({{"sourceType", "event"}, {"sourceId", eid},
                                              {"error", "not_found"}});
                            continue;
                        }
                        addSample(ev->value("snapshotPath", ""),
                                  pickLabel(ev->value("label", "")),
                                  {{"sourceType", "event"}, {"sourceEventId", eid}});
                    }
                }
                if (imported == 0) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "import_failed"}, {"errors", errors}},
                                         rc.cors));
                    return true;
                }
                version["labels"] = labels;
                version["samples"] = samples;
                if (!m_store.upsertDatasetVersion(version)) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "persist_failed"}}, rc.cors));
                    return true;
                }
                auto saved = m_store.findDatasetVersion(versionId, false);
                rc.send(makeJsonResp(http::status::ok,
                                     {{"version", saved ? *saved : version},
                                      {"imported", imported},
                                      {"errors", errors}},
                                     rc.cors));
                return true;
            }
            return false;
        }
    }
    static const std::regex dsRe("^/v1/datasets(?:/([^/]+))?$");
    std::smatch m;
    if (!std::regex_match(rc.path, m, dsRe)) return false;
    const bool item = m[1].matched;
    if (rc.req.method() == http::verb::get && !item) {
        if (!rc.requireScope("pipelines:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"datasets", m_store.listDatasets()}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && item) {
        if (!rc.requireScope("pipelines:read")) return true;
        auto ds = m_store.findDataset(m[1].str());
        if (!ds) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok, *ds, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && !item) {
        if (!rc.requireScope("pipelines:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string name = body.value("name", "");
        if (name.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "missing_name"}}, rc.cors));
            return true;
        }
        const std::string task = body.value("task", "classification");
        if (!isValidTaskName(task)) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "unsupported_task"}, {"detail", task}}, rc.cors));
            return true;
        }
        const bool requireClassificationLabels = (task == "classification");
        std::vector<std::string> labels;
        if (body.contains("labels") && body["labels"].is_array()) {
            for (const auto& l : body["labels"]) {
                if (l.is_string()) labels.push_back(l.get<std::string>());
            }
        }
        if (requireClassificationLabels && labels.size() < 2) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "at_least_two_labels_required"}}, rc.cors));
            return true;
        }
        if (!body.contains("samples") || !body["samples"].is_array() ||
            body["samples"].empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "samples_required"}}, rc.cors));
            return true;
        }
        const std::string id = body.value("id", "ds_" + framedag_auth::randomHex(6));
        if (id.empty() || !std::regex_match(id, std::regex("^[A-Za-z0-9_.-]{1,80}$"))) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_dataset_id"}},
                                 rc.cors));
            return true;
        }
        if (m_store.findDataset(id)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "dataset_exists"}}, rc.cors));
            return true;
        }
        const std::filesystem::path dir =
            std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "datasets" / id);
        const std::filesystem::path samplesDir = dir / "samples";
        std::error_code ec;
        std::filesystem::create_directories(samplesDir, ec);
        if (ec) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "dataset_dir_failed"}, {"detail", ec.message()}},
                                 rc.cors));
            return true;
        }
        nlohmann::json samples = nlohmann::json::array();
        size_t idx = 0;
        bool failed = false;
        std::string failDetail;
        for (const auto& itemSample : body["samples"]) {
            if (failed) break;
            if (!itemSample.is_object()) {
                failed = true;
                failDetail = "invalid sample object";
                break;
            }
            int labelIdx = -1;
            std::string label;
            if (itemSample.contains("label")) {
                if (itemSample["label"].is_string()) {
                    label = itemSample["label"].get<std::string>();
                    auto it = std::find(labels.begin(), labels.end(), label);
                    if (it != labels.end()) labelIdx = static_cast<int>(it - labels.begin());
                } else if (itemSample["label"].is_number_integer()) {
                    const int v = itemSample["label"].get<int>();
                    if (v >= 0 && v < static_cast<int>(labels.size())) {
                        labelIdx = v;
                        label = labels[static_cast<size_t>(v)];
                    }
                }
            }
            if (requireClassificationLabels && labelIdx < 0) {
                failed = true;
                failDetail = "sample label must be in labels";
                break;
            }
            std::string b64 = itemSample.value("imageBase64", "");
            const size_t comma = b64.find(',');
            if (b64.rfind("data:", 0) == 0 && comma != std::string::npos) {
                b64 = b64.substr(comma + 1);
            }
            auto decoded = framedag_auth::base64Decode(b64);
            if (!decoded || decoded->empty() || decoded->size() > 64 * 1024 * 1024) {
                failed = true;
                failDetail = "invalid imageBase64";
                break;
            }
            const auto samplePath =
                samplesDir / ("sample_" + std::to_string(idx) + ".img");
            {
                std::ofstream ofs(samplePath, std::ios::binary);
                ofs.write(decoded->data(), static_cast<std::streamsize>(decoded->size()));
                if (!ofs) {
                    failed = true;
                    failDetail = "failed to write sample image";
                    break;
                }
            }
            nlohmann::json sampleDoc = {
                {"id", "s_" + std::to_string(idx)},
                {"imagePath", samplePath.string()},
            };
            if (labelIdx >= 0) {
                sampleDoc["label"] = labels[static_cast<size_t>(labelIdx)];
                sampleDoc["labelIndex"] = labelIdx;
            } else if (!label.empty()) {
                sampleDoc["label"] = label;
            }
            if (itemSample.contains("annotations") && itemSample["annotations"].is_array()) {
                sampleDoc["annotations"] = itemSample["annotations"];
            }
            if (itemSample.contains("split") && itemSample["split"].is_string()) {
                sampleDoc["split"] = itemSample["split"];
            }
            if (itemSample.contains("width") && itemSample["width"].is_number()) {
                sampleDoc["width"] = itemSample["width"];
            }
            if (itemSample.contains("height") && itemSample["height"].is_number()) {
                sampleDoc["height"] = itemSample["height"];
            }
            samples.push_back(std::move(sampleDoc));
            ++idx;
        }
        if (failed) {
            std::filesystem::remove_all(dir, ec);
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_sample"}, {"detail", failDetail}}, rc.cors));
            return true;
        }
        const int64_t ts = nowMs();
        nlohmann::json ds = {
            {"id", id},
            {"name", name},
            {"description", body.value("description", "")},
            {"task", task},
            {"labels", labels},
            {"samples", samples},
            {"createdAt", ts},
            {"updatedAt", ts},
        };
        if (!m_store.upsertDataset(ds)) {
            std::filesystem::remove_all(dir, ec);
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        const std::string versionId = "dsv_" + framedag_auth::randomHex(6);
        const std::string manifestSha =
            framedag_auth::sha256Hex(nlohmann::json(labels).dump() + samples.dump());
        nlohmann::json versionDoc = {
            {"id", versionId},
            {"datasetId", id},
            {"version", 1},
            {"status", "frozen"},
            {"task", task},
            {"labels", labels},
            {"samples", samples},
            {"source", "upload"},
            {"note", "initial upload"},
            {"manifestSha256", manifestSha},
            {"createdAt", ts},
            {"frozenAt", ts},
        };
        if (!m_store.upsertDatasetVersion(versionDoc)) {
            std::filesystem::remove_all(dir, ec);
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "dataset.create",
                                    id, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        auto enriched = m_store.findDataset(id);
        rc.send(makeJsonResp(http::status::created, enriched ? *enriched : ds, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::delete_ && item) {
        if (!rc.requireScope("pipelines:write")) return true;
        const std::string id = m[1].str();
        const bool removed = m_store.deleteDataset(id);
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::path(m_cfg.dataDir) / "datasets" / id, ec);
        rc.send(makeJsonResp(removed ? http::status::ok : http::status::not_found,
                             {{"ok", removed}}, rc.cors));
        return true;
    }
    return false;
}


} // namespace framedag_cp
