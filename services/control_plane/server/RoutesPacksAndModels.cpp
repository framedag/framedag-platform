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

bool ControlPlaneServer::handlePackRoutes(RequestContext& rc) {
    // 1. Literal subpaths BEFORE regex item routes.
    if (rc.req.method() == http::verb::get && rc.path == "/v1/packs/recipes") {
        if (!rc.requireScope("pipelines:read")) return true;
        nlohmann::json recipes = nlohmann::json::array();
        for (const auto& pack : m_store.listPacks()) {
            if (!pack.is_object() || !pack.value("enabled", true)) continue;
            const std::string packId = pack.value("id", "");
            const std::string packName = pack.value("name", packId);
            const std::string packVersion = pack.value("version", "0.1.0");
            const std::string envStatus = pack.value("envStatus", "none");
            const std::string installDir = pack.value("installDir", "");
            const auto manifest = pack.value("manifest", nlohmann::json::object());
            std::unordered_map<std::string, nlohmann::json> exporterMap;
            if (manifest.contains("exporters") && manifest["exporters"].is_array()) {
                for (const auto& exp : manifest["exporters"]) {
                    if (exp.is_object() && !exp.value("id", "").empty()) {
                        exporterMap[exp.value("id", "")] = exp;
                    }
                }
            }
            if (manifest.contains("recipes") && manifest["recipes"].is_array() &&
                !manifest["recipes"].empty()) {
                for (const auto& rec : manifest["recipes"]) {
                    if (!rec.is_object()) continue;
                    nlohmann::json item = rec;
                    item["packId"] = packId;
                    item["packName"] = packName;
                    item["packVersion"] = packVersion;
                    item["envStatus"] = envStatus;
                    if (item.contains("defaultConfig") && item["defaultConfig"].is_string() &&
                        !installDir.empty()) {
                        const std::string relCfg = item["defaultConfig"].get<std::string>();
                        const std::filesystem::path cfgPath =
                            std::filesystem::path(installDir) / relCfg;
                        if (isPathContainedIn(cfgPath, installDir)) {
                            const auto loaded = readJsonObjectFile(cfgPath);
                            if (!loaded.empty()) item["defaultConfig"] = loaded;
                        }
                    }
                    nlohmann::json exporterDetails = nlohmann::json::array();
                    if (rec.contains("exporters") && rec["exporters"].is_array()) {
                        for (const auto& eidVal : rec["exporters"]) {
                            if (!eidVal.is_string()) continue;
                            auto eit = exporterMap.find(eidVal.get<std::string>());
                            if (eit != exporterMap.end()) exporterDetails.push_back(eit->second);
                        }
                    }
                    item["exporterDetails"] = std::move(exporterDetails);
                    recipes.push_back(std::move(item));
                }
            } else if (manifest.contains("trainer") && manifest["trainer"].is_object()) {
                const auto& tr = manifest["trainer"];
                recipes.push_back({
                    {"packId", packId},
                    {"packName", packName},
                    {"packVersion", packVersion},
                    {"envStatus", envStatus},
                    {"id", "default_classifier"},
                    {"name", packName + " Classifier"},
                    {"task", "classification"},
                    {"datasetFormats", nlohmann::json::array({"folder"})},
                    {"binary", tr.value("binary", "")},
                    {"runtime", tr.value("runtime", "libtorch")},
                    {"framework", tr.value("framework", tr.value("runtime", "libtorch"))},
                    {"primaryMetric",
                     {{"key", "valAccuracy"}, {"label", "Val Accuracy"}, {"direction", "max"}}},
                    {"configSchema", nlohmann::json::array()},
                    {"exporterDetails", nlohmann::json::array()},
                });
            }
        }
        rc.send(makeJsonResp(http::status::ok, {{"recipes", std::move(recipes)}}, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/packs/install") {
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

        std::string localPath;
        std::string archiveBase64;
        bool linkLocal = false;
        bool syncEnv = false;
        if (rawZip) {
            const std::string qSync = queryValue(rc.query, "syncEnv");
            syncEnv = (qSync == "1" || qSync == "true");
        } else {
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            localPath = body.value("localPath", "");
            archiveBase64 = body.value("archiveBase64", "");
            linkLocal = body.value("link", false);
            syncEnv = body.value("syncEnv", false);
        }

        const auto packsRoot =
            std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "packs");
        std::error_code ec;
        std::filesystem::create_directories(packsRoot, ec);
        if (ec) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "packs_dir_failed"}, {"detail", ec.message()}},
                                 rc.cors));
            return true;
        }

        struct CleanupPaths {
            std::vector<std::filesystem::path> paths;
            ~CleanupPaths() {
                std::error_code rmEc;
                for (const auto& p : paths) {
                    if (!p.empty()) std::filesystem::remove_all(p, rmEc);
                }
            }
        } cleanup;

        std::filesystem::path sourceDir;
        bool isZip = false;
        std::string sourceRef;
        if (rawZip || !archiveBase64.empty()) {
            isZip = true;
            sourceRef = "upload.zip";
            const auto stagingDir = packsRoot / (".tmp_" + framedag_auth::randomHex(6));
            const auto tmpZip = stagingDir.string() + ".zip";
            cleanup.paths.push_back(tmpZip);
            cleanup.paths.push_back(stagingDir);
            if (rawZip) {
                if (rc.req.body().empty()) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "empty_archive"}}, rc.cors));
                    return true;
                }
                if (!writeFileBytes(tmpZip, rc.req.body().data(), rc.req.body().size())) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "write_archive_failed"}}, rc.cors));
                    return true;
                }
            } else {
                std::string b64 = archiveBase64;
                const size_t comma = b64.find(',');
                if (b64.rfind("data:", 0) == 0 && comma != std::string::npos) {
                    b64 = b64.substr(comma + 1);
                }
                auto decoded = framedag_auth::base64Decode(b64);
                if (!decoded || decoded->empty() || decoded->size() > 64 * 1024 * 1024) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "invalid_archive_base64"}}, rc.cors));
                    return true;
                }
                if (!writeFileBytes(tmpZip, decoded->data(), decoded->size())) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                         {{"error", "write_archive_failed"}}, rc.cors));
                    return true;
                }
            }
            std::filesystem::create_directories(stagingDir, ec);
            static const char* kSafeUnzipPy = R"PY(
import os, stat, sys, zipfile
from pathlib import Path, PurePosixPath
zip_path = sys.argv[1]
dest = Path(sys.argv[2]).resolve()
max_files = 5000
max_bytes = 512 * 1024 * 1024
with zipfile.ZipFile(zip_path, "r") as zf:
    infos = zf.infolist()
    if len(infos) > max_files:
        raise ValueError("archive exceeds max file count (5000)")
    total = 0
    for info in infos:
        name = info.filename.replace("\\", "/")
        if not name or name.startswith("/") or name.startswith("\\"):
            raise ValueError(f"invalid archive path: {info.filename}")
        parts = PurePosixPath(name).parts
        if any(p == ".." for p in parts):
            raise ValueError(f"archive path traversal detected: {info.filename}")
        if (info.external_attr >> 16) & 0o170000 == stat.S_IFLNK:
            raise ValueError(f"symlinks are not allowed in pack archive: {info.filename}")
        total += int(info.file_size or 0)
        if total > max_bytes:
            raise ValueError("archive exceeds max uncompressed size (512 MiB)")
    for info in infos:
        if info.is_dir():
            continue
        name = info.filename.replace("\\", "/")
        target = (dest / PurePosixPath(name)).resolve()
        target.relative_to(dest)
        target.parent.mkdir(parents=True, exist_ok=True)
        with zf.open(info, "r") as src, open(target, "wb") as out:
            while True:
                chunk = src.read(65536)
                if not chunk:
                    break
                out.write(chunk)
)PY";
            std::string stdoutStr;
            std::string stderrStr;
            int exitCode = -1;
            const std::string pyBin = resolvePythonInterpreter();
            if (!runCommandCapture({pyBin, "-c", kSafeUnzipPy, tmpZip, stagingDir.string()},
                                   stdoutStr, stderrStr, exitCode) ||
                exitCode != 0) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_pack_archive"},
                                      {"detail", stderrStr.empty() ? stdoutStr : stderrStr}},
                                     rc.cors));
                return true;
            }
            // Strip a single common top-level directory if framedag-pack.json lives inside it.
            if (std::filesystem::is_regular_file(stagingDir / "framedag-pack.json", ec)) {
                sourceDir = stagingDir;
            } else {
                std::vector<std::filesystem::path> entries;
                for (const auto& entry : std::filesystem::directory_iterator(stagingDir, ec)) {
                    const auto fname = entry.path().filename().string();
                    if (fname == "__MACOSX" || fname == ".DS_Store") continue;
                    entries.push_back(entry.path());
                }
                if (entries.size() == 1 && std::filesystem::is_directory(entries[0], ec) &&
                    std::filesystem::is_regular_file(entries[0] / "framedag-pack.json", ec)) {
                    sourceDir = entries[0];
                } else {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "missing_pack_manifest"}}, rc.cors));
                    return true;
                }
            }
        } else if (!localPath.empty()) {
            const auto canon = std::filesystem::weakly_canonical(localPath, ec);
            if (ec || !std::filesystem::is_directory(canon, ec)) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "local_pack_path_not_found"}}, rc.cors));
                return true;
            }
            sourceDir = canon;
            sourceRef = canon.string();
        } else {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "missing_pack_source"}}, rc.cors));
            return true;
        }

        const auto manifestPath = sourceDir / "framedag-pack.json";
        if (!std::filesystem::is_regular_file(manifestPath, ec)) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "missing_pack_manifest"}}, rc.cors));
            return true;
        }
        const auto manifest = readJsonObjectFile(manifestPath);
        if (manifest.empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_pack_manifest"}}, rc.cors));
            return true;
        }
        const std::string packId = manifest.value("id", "");
        static const std::regex kPackIdRe("^[a-z0-9][a-z0-9_.-]{1,63}$");
        if (packId.empty() || !std::regex_match(packId, kPackIdRe)) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_pack_id"}, {"detail", packId}}, rc.cors));
            return true;
        }
        const std::string version = manifest.value("version", "");
        if (version.empty() || version.find('/') != std::string::npos ||
            version.find("..") != std::string::npos) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_pack_version"}, {"detail", version}},
                                 rc.cors));
            return true;
        }
        const std::string schema = manifest.value("schema", "");
        if (!schema.empty() && schema != "framedag.pack" && schema != "framedag.pack.v1") {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "unsupported_pack_schema"}, {"detail", schema}},
                                 rc.cors));
            return true;
        }

        auto existing = m_store.findPack(packId);
        if (existing && existing->value("readOnly", false)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "pack_read_only"}}, rc.cors));
            return true;
        }

        std::filesystem::path installDir;
        std::string sourceType;
        if (!isZip && linkLocal) {
            installDir = sourceDir;
            sourceType = "local_link";
        } else {
            installDir = packsRoot / packId / version;
            std::filesystem::remove_all(installDir, ec);
            ec.clear();
            std::filesystem::create_directories(installDir, ec);
            if (ec) {
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "install_dir_failed"}, {"detail", ec.message()}},
                                     rc.cors));
                return true;
            }
            static const std::unordered_set<std::string> kSkipDirs = {
                ".git", "__pycache__", ".venv", "node_modules"};
            bool copyFailed = false;
            std::string copyErr;
            for (std::filesystem::recursive_directory_iterator it(sourceDir, ec), end;
                 !ec && it != end; it.increment(ec)) {
                const auto entryPath = it->path();
                const auto fname = entryPath.filename().string();
                if (it->is_symlink(ec)) {
                    if (it->is_directory(ec)) it.disable_recursion_pending();
                    continue;
                }
                if (it->is_directory(ec) && kSkipDirs.count(fname)) {
                    it.disable_recursion_pending();
                    continue;
                }
                const auto rel = std::filesystem::relative(entryPath, sourceDir, ec);
                if (ec) {
                    copyFailed = true;
                    copyErr = ec.message();
                    break;
                }
                const auto dst = installDir / rel;
                if (it->is_directory(ec)) {
                    std::filesystem::create_directories(dst, ec);
                } else if (it->is_regular_file(ec)) {
                    std::filesystem::create_directories(dst.parent_path(), ec);
                    std::filesystem::copy_file(entryPath, dst,
                                               std::filesystem::copy_options::overwrite_existing,
                                               ec);
                }
                if (ec) {
                    copyFailed = true;
                    copyErr = ec.message();
                    break;
                }
            }
            if (copyFailed || ec) {
                std::filesystem::remove_all(installDir, ec);
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "copy_pack_failed"},
                                      {"detail", copyErr.empty() ? ec.message() : copyErr}},
                                     rc.cors));
                return true;
            }
            sourceType = isZip ? "archive" : "local_copy";
        }

        const bool hasPy = packHasPythonRuntime(manifest);
        const int64_t createdAt =
            existing ? existing->value<int64_t>("createdAt", nowMs()) : nowMs();
        const bool enabled = existing ? existing->value("enabled", true) : true;
        nlohmann::json packDoc = {
            {"id", packId},
            {"name", manifest.value("name", packId)},
            {"version", version},
            {"description", manifest.value("description", "")},
            {"license", manifest.value("license", "")},
            {"sourceType", sourceType},
            {"sourceRef", sourceRef},
            {"installDir", std::filesystem::absolute(installDir).string()},
            {"manifest", manifest},
            {"envHash", ""},
            {"envStatus", hasPy ? "not_built" : "none"},
            {"envPython", ""},
            {"envError", ""},
            {"enabled", enabled},
            {"readOnly", false},
            {"createdAt", createdAt},
        };
        if (!m_store.upsertPack(packDoc)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        if (hasPy) {
            if (syncEnv) {
                nlohmann::json syncedPack;
                std::string envErr;
                if (!syncPackEnvironment(packId, false, syncedPack, envErr)) {
                    spdlog::warn("Pack {} installed but env sync failed: {}", packId, envErr);
                }
            } else {
                const auto venvRoot =
                    std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "venvs");
                std::string envHash;
                std::string envStatus;
                std::string envPython;
                probePackEnvStatus(installDir, venvRoot, envHash, envStatus, envPython);
                if (!envHash.empty()) {
                    (void)m_store.updatePackEnv(packId, envHash, envStatus, envPython, "");
                }
            }
        }
        (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "pack.install",
                                     packId, "ok");
        auto saved = m_store.findPack(packId);
        rc.send(makeJsonResp(existing ? http::status::ok : http::status::created,
                             saved ? *saved : packDoc, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/packs") {
        if (!rc.requireScope("pipelines:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"packs", m_store.listPacks()}}, rc.cors));
        return true;
    }

    // 2. Regex item routes.
    static const std::regex packRe("^/v1/packs/([^/]+)(?:/(sync-env))?$");
    std::smatch m;
    if (!std::regex_match(rc.path, m, packRe)) return false;
    const std::string packId = m[1].str();
    const std::string action = m[2].matched ? m[2].str() : "";

    if (rc.req.method() == http::verb::get && action.empty()) {
        if (!rc.requireScope("pipelines:read")) return true;
        auto pack = m_store.findPack(packId);
        if (!pack) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "pack_not_found"}}, rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok, *pack, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && action == "sync-env") {
        if (!rc.requireScope("pipelines:write")) return true;
        auto pack = m_store.findPack(packId);
        if (!pack) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "pack_not_found"}}, rc.cors));
            return true;
        }
        bool force = false;
        if (!rc.req.body().empty()) {
            auto parsed = nlohmann::json::parse(rc.req.body(), nullptr, false);
            if (!parsed.is_discarded() && parsed.is_object()) {
                force = parsed.value("force", false);
            }
        }
        nlohmann::json packOut;
        std::string envErr;
        if (!syncPackEnvironment(packId, force, packOut, envErr)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "env_sync_failed"},
                                  {"detail", envErr},
                                  {"pack", packOut}},
                                 rc.cors));
            return true;
        }
        (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                     "pack.sync_env", packId, "ok");
        rc.send(makeJsonResp(http::status::ok, packOut, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::patch && action.empty()) {
        if (!rc.requireScope("pipelines:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        auto pack = m_store.findPack(packId);
        if (!pack) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "pack_not_found"}}, rc.cors));
            return true;
        }
        if (!body.contains("enabled") || !body["enabled"].is_boolean()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "enabled_bool_required"}},
                                 rc.cors));
            return true;
        }
        (void)m_store.setPackEnabled(packId, body["enabled"].get<bool>());
        auto updated = m_store.findPack(packId);
        rc.send(makeJsonResp(http::status::ok, updated ? *updated : *pack, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::delete_ && action.empty()) {
        if (!rc.requireScope("pipelines:write")) return true;
        auto pack = m_store.findPack(packId);
        if (!pack) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "pack_not_found"}}, rc.cors));
            return true;
        }
        if (pack->value("readOnly", false)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "pack_read_only"}}, rc.cors));
            return true;
        }
        (void)m_store.deletePack(packId);
        if (pack->value("sourceType", "") != "local_link") {
            const auto packsRoot =
                std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "packs");
            const auto packDir = packsRoot / packId;
            if (isPathContainedIn(packDir, packsRoot)) {
                std::error_code ec;
                std::filesystem::remove_all(packDir, ec);
            }
        }
        (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "pack.delete",
                                     packId, "ok");
        rc.send(makeJsonResp(http::status::ok, {{"ok", true}}, rc.cors));
        return true;
    }

    return false;
}

bool ControlPlaneServer::handleModelRoutes(RequestContext& rc) {
    // Models
    if (rc.req.method() == http::verb::get && rc.path == "/v1/models") {
        if (!rc.requireScope("models:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"models", m_store.listModels()}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/models") {
        if (!rc.requireScope("models:write")) return true;
        const std::string modelId = "mdl_" + framedag_auth::randomHex(6);
        std::string name = "model.bin";
        std::string version;
        std::string task = "detect";
        std::string framework = "generic";
        std::string runtime = "other";
        std::string device = "cpu";
        std::string precision = "fp32";
        std::string familyId;
        std::string parentModelId;
        std::string stage = "production";
        nlohmann::json backendOptions = nlohmann::json::object();
        nlohmann::json labels = nlohmann::json::array();
        std::string rawBytes;

        const std::string ct = std::string(rc.req[http::field::content_type]);
        if (ct.find("application/json") != std::string::npos) {
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            name = body.value("name", name);
            version = body.value("version", "");
            task = body.value("task", task);
            framework = body.value("framework", framework);
            runtime = body.value("runtime", runtime);
            device = body.value("device", device);
            precision = body.value("precision", precision);
            familyId = body.value("familyId", body.value("family_id", ""));
            parentModelId = body.value("parentModelId", "");
            if (body.contains("stage") && body["stage"].is_string()) {
                stage = body["stage"].get<std::string>();
            }
            if (body.contains("labels") && body["labels"].is_array()) labels = body["labels"];
            if (body.contains("backendOptions")) {
                if (body["backendOptions"].is_object()) {
                    backendOptions = body["backendOptions"];
                } else if (body["backendOptions"].is_string()) {
                    auto parsed = nlohmann::json::parse(
                        body["backendOptions"].get<std::string>(), nullptr, false);
                    if (parsed.is_discarded() || !parsed.is_object()) {
                        rc.send(makeJsonResp(http::status::bad_request,
                                          {{"error", "invalid_backend_options"}}, rc.cors));
                        return true;
                    }
                    backendOptions = std::move(parsed);
                } else {
                    rc.send(makeJsonResp(http::status::bad_request,
                                      {{"error", "invalid_backend_options"}}, rc.cors));
                    return true;
                }
            }
            const std::string b64 = body.value("contentBase64", "");
            if (!b64.empty()) {
                auto decoded = framedag_auth::base64Decode(b64);
                if (!decoded) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                      {{"error", "invalid_base64"}}, rc.cors));
                    return true;
                }
                rawBytes = std::move(*decoded);
            } else if (body.contains("localPath") && body["localPath"].is_string()) {
                rawBytes = readFileBytes(body["localPath"].get<std::string>());
            }
        } else {
            rawBytes = rc.req.body();
            if (rc.query.count("name")) name = rc.query["name"];
            if (rc.query.count("task")) task = rc.query["task"];
            if (rc.query.count("runtime")) runtime = rc.query["runtime"];
            if (rc.query.count("device")) device = rc.query["device"];
            if (rc.query.count("precision")) precision = rc.query["precision"];
        }

        if (rawBytes.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "empty_model_content"}},
                              rc.cors));
            return true;
        }

        auto lowerStr = [](std::string v) {
            std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return v;
        };
        runtime = lowerStr(runtime);
        device = lowerStr(device);
        precision = lowerStr(precision);
        framework = lowerStr(framework);
        static const std::regex kRuntimeRe("^[a-z0-9][a-z0-9._-]{0,31}$");
        if (!std::regex_match(runtime, kRuntimeRe)) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_runtime"}}, rc.cors));
            return true;
        }
        if (framework.empty()) framework = "generic";
        if (!std::regex_match(framework, kRuntimeRe)) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_framework"}}, rc.cors));
            return true;
        }
        static const std::set<std::string> kPrecisions = {
            "fp32", "fp16", "bf16", "int8", "int4", "auto"};
        if (!kPrecisions.count(precision)) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_precision"}}, rc.cors));
            return true;
        }
        if (device.empty() || device.size() > 32 ||
            !std::all_of(device.begin(), device.end(), [](unsigned char c) {
                return std::isalnum(c) || c == '_' || c == '-';
            })) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_device"}}, rc.cors));
            return true;
        }

        std::string ext = std::filesystem::path(name).extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        const bool validExt = ext.size() >= 2 && ext.size() <= 16 && ext[0] == '.' &&
                              std::all_of(ext.begin() + 1, ext.end(), [](unsigned char c) {
                                  return std::isalnum(c) != 0;
                              });
        if (!validExt) ext = ".bin";
        const std::string filePath =
            (std::filesystem::path(m_cfg.dataDir) / "models" / (modelId + ext)).string();
        if (!writeFileBytes(filePath, rawBytes.data(), rawBytes.size())) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                              {{"error", "failed_to_save_model"}}, rc.cors));
            return true;
        }
        const std::string sha = framedag_auth::sha256Hex(rawBytes);
        const std::string cacheKey =
            "ck_" + framedag_auth::sha256Hex(sha + "|" + runtime + "|" + device + "|" +
                                              precision + "|" + backendOptions.dump())
                        .substr(0, 24);
        if (familyId.empty()) familyId = name.empty() ? modelId : name;
        const int versionSeq = m_store.nextModelVersionSeq(familyId);
        if (version.empty()) version = "v" + std::to_string(versionSeq);
        static const std::set<std::string> kStages = {
            "candidate", "validated", "production", "archived"};
        if (!kStages.count(stage)) stage = "production";
        nlohmann::json modelDoc = {
            {"id", modelId},
            {"name", name},
            {"version", version},
            {"task", task},
            {"framework", framework},
            {"filePath", filePath},
            {"sha256", sha},
            {"sizeBytes", static_cast<int64_t>(rawBytes.size())},
            {"inputShapes", nlohmann::json::array()},
            {"outputShapes", nlohmann::json::array()},
            {"labels", labels},
            {"runtime", runtime},
            {"device", device},
            {"precision", precision},
            {"backendOptions", backendOptions},
            {"cacheKey", cacheKey},
            {"createdAt", nowMs()},
            {"familyId", familyId},
            {"versionSeq", versionSeq},
            {"stage", stage},
            {"parentModelId", parentModelId},
            {"trainingJobId", ""},
            {"datasetId", ""},
            {"datasetVersionId", ""},
        };
        if (!m_store.insertModel(modelDoc)) {
            spdlog::warn("Persistence operation failed: {}", "insertModel");
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "model.upload", modelId,
                               "ok", name)) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created, modelDoc, rc.cors));
        return true;
    }
    {
        static const std::regex mdlRe("^/v1/models/([^/]+)$");
        static const std::regex mdlBmRe("^/v1/models/([^/]+)/benchmark$");
        static const std::regex mdlActionRe("^/v1/models/([^/]+)/(stage|rollback|lineage)$");
        std::smatch m;
        if (std::regex_match(rc.path, m, mdlActionRe)) {
            const std::string modelId = m[1].str();
            const std::string action = m[2].str();
            if (action == "lineage") {
                if (rc.req.method() != http::verb::get) return false;
                if (!rc.requireScope("models:read")) return true;
                auto mdl = m_store.findModel(modelId);
                if (!mdl) {
                    rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}},
                                      rc.cors));
                    return true;
                }
                const std::string familyId = mdl->value("familyId", mdl->value("name", modelId));
                nlohmann::json versions = nlohmann::json::array();
                for (const auto& item : m_store.listModels()) {
                    const std::string itemFamily = item.value("familyId", item.value("name", ""));
                    if (itemFamily == familyId) versions.push_back(item);
                }
                std::sort(versions.begin(), versions.end(), [](const nlohmann::json& a,
                                                               const nlohmann::json& b) {
                    return a.value("versionSeq", 0) < b.value("versionSeq", 0);
                });
                nlohmann::json lineage = {
                    {"model", *mdl},
                    {"versions", std::move(versions)},
                };
                const std::string trainingJobId = mdl->value("trainingJobId", "");
                if (!trainingJobId.empty()) {
                    auto job = m_store.findTrainingJob(trainingJobId);
                    if (job) lineage["trainingJob"] = *job;
                }
                const std::string datasetId = mdl->value("datasetId", "");
                if (!datasetId.empty()) {
                    auto ds = m_store.findDataset(datasetId);
                    if (ds) {
                        ds->erase("samples");
                        lineage["dataset"] = *ds;
                    }
                }
                const std::string versionId = mdl->value("datasetVersionId", "");
                if (!versionId.empty()) {
                    auto ver = m_store.findDatasetVersion(versionId, false);
                    if (ver) lineage["datasetVersion"] = *ver;
                }
                nlohmann::json relatedEvals = nlohmann::json::array();
                for (const auto& ev : m_store.listEvaluations()) {
                    const std::string pid = ev.value("pipelineId", "");
                    const std::string pvid = ev.value("pipelineVersionId", "");
                    nlohmann::json dag;
                    if (!pvid.empty()) {
                        auto pv = m_store.findPipelineVersion(pid, pvid);
                        if (pv) dag = (*pv)["dag"];
                    } else {
                        auto pp = m_store.findPipeline(pid);
                        if (pp) dag = (*pp)["dag"];
                    }
                    if (!dag.is_object() || !dag.contains("nodes") || !dag["nodes"].is_array()) {
                        continue;
                    }
                    bool usesModel = false;
                    for (const auto& n : dag["nodes"]) {
                        if (!n.is_object() || !n.contains("inputs") || !n["inputs"].is_object()) {
                            continue;
                        }
                        if (n["inputs"].value("model_id", "") == modelId) {
                            usesModel = true;
                            break;
                        }
                    }
                    if (usesModel) relatedEvals.push_back(ev);
                }
                lineage["evaluations"] = std::move(relatedEvals);
                rc.send(makeJsonResp(http::status::ok, lineage, rc.cors));
                return true;
            }
            if (rc.req.method() == http::verb::post) {
                if (!rc.requireScope("models:write")) return true;
                auto mdl = m_store.findModel(modelId);
                if (!mdl) {
                    rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}},
                                      rc.cors));
                    return true;
                }
                nlohmann::json body;
                if (!rc.parseBody(body)) return true;
                std::string stage = action == "rollback" ? "production"
                                                         : body.value("stage", "");
                static const std::set<std::string> kStages = {
                    "candidate", "validated", "production", "archived"};
                if (!kStages.count(stage)) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                      {{"error", "invalid_stage"}, {"stage", stage}}, rc.cors));
                    return true;
                }
                if (!m_store.setModelStage(modelId, stage)) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                      {{"error", "persist_failed"}}, rc.cors));
                    return true;
                }
                const std::string auditAction =
                    action == "rollback" ? "model.rollback" : "model.stage";
                (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                             auditAction, modelId, "ok",
                                             body.value("reason", std::string()));
                rc.send(makeJsonResp(http::status::ok, *m_store.findModel(modelId), rc.cors));
                return true;
            }
            return false;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, mdlRe)) {
            if (!rc.requireScope("models:read")) return true;
            auto mdl = m_store.findModel(m[1].str());
            if (!mdl) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *mdl, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, mdlRe)) {
            if (!rc.requireScope("models:write")) return true;
            auto mdl = m_store.findModel(m[1].str());
            if (mdl) {
                std::error_code ec;
                const std::string filePath = mdl->value("filePath", "");
                if (!std::filesystem::remove(filePath, ec) && ec) {
                    spdlog::warn("Failed to remove model file {}: {}", filePath, ec.message());
                }
            }
            const bool ok = m_store.deleteModel(m[1].str());
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, mdlBmRe)) {
            if (!rc.requireScope("models:write")) return true;
            auto mdl = m_store.findModel(m[1].str());
            if (!mdl) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "model_not_found"}},
                                  rc.cors));
                return true;
            }
            auto w = m_store.pickActiveWorker();
            if (!w) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string modelRuntime = mdl->value("runtime", "other");
            const std::string modelDevice = mdl->value("device", "cpu");
            const std::string defaultBackend =
                !modelDevice.empty() ? modelDevice
                                     : (modelRuntime.empty() ? std::string("cpu") : modelRuntime);
            const std::string requestedBackend = body.value("backend", defaultBackend);
            nlohmann::json backendOptions =
                body.contains("backendOptions")
                    ? body["backendOptions"]
                    : mdl->value("backendOptions", nlohmann::json::object());
            if (backendOptions.is_string()) {
                auto parsed = nlohmann::json::parse(
                    backendOptions.get<std::string>(), nullptr, false);
                backendOptions = (parsed.is_discarded() || !parsed.is_object())
                                     ? nlohmann::json::object()
                                     : parsed;
            }
            if (!backendOptions.is_object()) backendOptions = nlohmann::json::object();
            auto stub = getWorkerStub(w->host + ":" + std::to_string(w->grpcPort));
            grpc::ClientContext ctx;
            setRpcDeadline(ctx, std::chrono::seconds(30));
            framedag::worker::BenchmarkModelRequest breq;
            breq.set_model_id(m[1].str());
            breq.set_model_path(mdl->value("filePath", ""));
            breq.set_backend(requestedBackend);
            breq.set_backend_options_json(backendOptions.dump());
            breq.set_runtime(modelRuntime);
            breq.set_framework(mdl->value("framework", ""));
            breq.set_device(modelDevice);
            breq.set_precision(mdl->value("precision", "fp32"));
            breq.set_labels_json(
                mdl->value("labels", nlohmann::json::array()).dump());
            breq.set_input_width(body.value("inputWidth", 64));
            breq.set_input_height(body.value("inputHeight", 64));
            breq.set_warmup_runs(body.value("warmupRuns", 3));
            breq.set_benchmark_runs(body.value("benchmarkRuns", 10));
            framedag::worker::BenchmarkModelReply brep;
            auto status = stub->BenchmarkModel(&ctx, breq, &brep);
            if (!status.ok() || !brep.ok()) {
                rc.send(makeJsonResp(
                    http::status::bad_gateway,
                    {{"error", "benchmark_failed"},
                     {"detail", status.ok() ? brep.error() : status.error_message()}},
                    rc.cors));
                return true;
            }
            const std::string resolvedBackend =
                brep.resolved_backend().empty() ? brep.backend() : brep.resolved_backend();
            nlohmann::json rec = {
                {"id", "bm_" + framedag_auth::randomHex(6)},
                {"modelId", m[1].str()},
                {"backend", resolvedBackend},
                {"requestedBackend", requestedBackend},
                {"workerId", w->id},
                {"fps", brep.fps()},
                {"p50Ms", brep.p50_ms()},
                {"p95Ms", brep.p95_ms()},
                {"p99Ms", brep.p99_ms()},
                {"inputWidth", breq.input_width()},
                {"inputHeight", breq.input_height()},
                {"inputNames", parseJsonSafe(brep.input_names_json(), nlohmann::json::array())},
                {"outputNames", parseJsonSafe(brep.output_names_json(), nlohmann::json::array())},
                {"inputShapes", parseJsonSafe(brep.input_shapes_json(), nlohmann::json::array())},
                {"outputShapes", parseJsonSafe(brep.output_shapes_json(), nlohmann::json::array())},
                {"createdAt", nowMs()},
            };
            if (!m_store.insertModelBenchmark(rec)) {
                spdlog::warn("Persistence operation failed: {}", "insertModelBenchmark");
            }
            rc.send(makeJsonResp(http::status::ok, rec, rc.cors));
            return true;
        }
    }
    return false;
}


} // namespace framedag_cp
