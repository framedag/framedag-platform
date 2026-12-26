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

extern char** environ;

namespace framedag_cp::cp_detail {

nlohmann::json buildDefaultTrainingWorkflow(const nlohmann::json& cfg) {
    const nlohmann::json c = cfg.is_object() ? cfg : nlohmann::json::object();
    const nlohmann::json empty = nlohmann::json::object();
    return nlohmann::json{
        {"kind", "training"},
        {"nodes",
         nlohmann::json::array({
             {{"id", "dataset"}, {"type", "dataset.version"}, {"inputs", {{"dataset_id", ""}}}},
             {{"id", "split"}, {"type", "dataset.split"},
              {"inputs", {{"val_ratio", c.value("valRatio", c.value("val_ratio", 0.2))},
                          {"seed", c.value("seed", 42)}}}},
             {{"id", "model"}, {"type", "model.classifier"},
              {"inputs", {{"architecture", c.value("architecture", std::string("default"))},
                          {"input_size", c.value("inputSize", c.value("input_size", 32))}}}},
             {{"id", "loss"}, {"type", "train.cross_entropy"}, {"inputs", empty}},
             {{"id", "optimizer"}, {"type", "train.adamw"},
              {"inputs", {{"lr", c.value("learningRate", c.value("learning_rate", 0.001))},
                          {"weight_decay", c.value("weightDecay", c.value("weight_decay", 0.0001))}}}},
             {{"id", "train"}, {"type", "train.fit"},
              {"inputs", {{"epochs", c.value("epochs", 8)},
                          {"batch_size", c.value("batchSize", c.value("batch_size", 16))},
                          {"seed", c.value("seed", 42)},
                          {"device", c.value("device", std::string("auto"))}}}},
             {{"id", "evaluate"}, {"type", "train.evaluate"}, {"inputs", empty}},
             {{"id", "publish"}, {"type", "model.register"},
              {"inputs", {{"name", c.value("modelName", std::string("trained-classifier"))}}}},
         })},
        {"edges",
         nlohmann::json::array({
             {{"from", "dataset:dataset"}, {"to", "split:dataset"}},
             {{"from", "split:train"}, {"to", "train:train_dataset"}},
             {{"from", "split:val"}, {"to", "train:val_dataset"}},
             {{"from", "model:model"}, {"to", "train:model"}},
             {{"from", "loss:loss"}, {"to", "train:loss"}},
             {{"from", "optimizer:optimizer"}, {"to", "train:optimizer"}},
             {{"from", "train:trained_model"}, {"to", "evaluate:model"}},
             {{"from", "split:val"}, {"to", "evaluate:dataset"}},
             {{"from", "evaluate:trained_model"}, {"to", "publish:model"}},
         })},
    };
}

nlohmann::json enrichTrainingJob(nlohmann::json job) {
    if (!job.is_object()) return job;
    const std::filesystem::path dir = job.value("outputDir", "");
    if (!dir.empty()) {
        const auto progress = readJsonObjectFile(dir / "progress.json");
        if (!progress.empty()) job["progress"] = progress;
        const auto metrics = readJsonObjectFile(dir / "metrics.json");
        if (!metrics.empty()) job["metrics"] = metrics;
        const auto ckpts = readJsonArrayFile(dir / "checkpoints.json");
        if (!ckpts.empty()) job["checkpoints"] = ckpts;
        const auto result = readJsonObjectFile(dir / "result.json");
        if (!result.empty()) {
            if (result.contains("metrics")) job["metrics"] = result["metrics"];
            if (result.contains("checkpoints") && result["checkpoints"].is_array() &&
                !result["checkpoints"].empty()) {
                job["checkpoints"] = result["checkpoints"];
            }
            if (result.contains("error") && job.value("error", "").empty()) {
                job["error"] = result["error"];
            }
            if (result.contains("model")) job["resultModel"] = result["model"];
        }
        std::ifstream lf(dir / "log.txt");
        if (lf) {
            std::string line;
            std::vector<std::string> lines;
            while (std::getline(lf, line)) {
                lines.push_back(line);
                if (lines.size() > 200) lines.erase(lines.begin());
            }
            std::string joined;
            for (const auto& l : lines) joined += l + "\n";
            job["logs"] = std::move(joined);
        }
    }
    return job;
}


std::optional<nlohmann::json> ensureLegacyDatasetVersion(MetadataStore& store,
                                                         const std::string& datasetId) {
    auto versions = store.listDatasetVersions(datasetId);
    if (!versions.empty()) return store.findDatasetVersion(versions[0]["id"], true);
    auto ds = store.findDataset(datasetId);
    if (!ds) return std::nullopt;
    const int64_t ts = nowMs();
    const auto labels = ds->value("labels", nlohmann::json::array());
    const auto samples = ds->value("samples", nlohmann::json::array());
    nlohmann::json ver = {
        {"id", "dsv_" + framedag_auth::randomHex(6)},
        {"datasetId", datasetId},
        {"version", 1},
        {"status", "frozen"},
        {"task", ds->value("task", "classification")},
        {"labels", labels},
        {"samples", samples},
        {"source", "legacy"},
        {"note", "migrated from dataset record"},
        {"manifestSha256", framedag_auth::sha256Hex(labels.dump() + samples.dump())},
        {"createdAt", ts},
        {"frozenAt", ts},
    };
    if (!store.upsertDatasetVersion(ver)) return std::nullopt;
    return store.findDatasetVersion(ver["id"], true);
}

std::optional<nlohmann::json> latestFrozenDatasetVersion(MetadataStore& store,
                                                         const std::string& datasetId) {
    auto versions = store.listDatasetVersions(datasetId);
    if (versions.empty()) {
        ensureLegacyDatasetVersion(store, datasetId);
        versions = store.listDatasetVersions(datasetId);
    }
    for (const auto& v : versions) {
        if (v.value("status", "") == "frozen") {
            return store.findDatasetVersion(v.value("id", ""), true);
        }
    }
    return std::nullopt;
}


std::string findRepoFileUpwards(const std::string& relativePath,
                                const std::string& envVar) {
    const char* env = std::getenv(envVar.c_str());
    if (env && *env) {
        std::error_code ec;
        if (std::filesystem::exists(env, ec)) return env;
    }
    std::vector<std::filesystem::path> starts;
    std::error_code ec;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !exe.empty()) starts.push_back(exe.parent_path());
    try {
        starts.push_back(std::filesystem::current_path());
    } catch (...) {
    }
    for (auto start : starts) {
        for (int depth = 0; depth < 8 && !start.empty(); ++depth) {
            const auto candidate = start / relativePath;
            if (std::filesystem::exists(candidate, ec)) return candidate.string();
            if (start == start.root_path()) break;
            start = start.parent_path();
        }
    }
    return {};
}

std::string resolvePythonTrainerRunner() {
    return findRepoFileUpwards("python_sandbox/framedag_sandbox/trainer.py",
                               "FRAMEDAG_PYTHON_TRAINER_RUNNER");
}

std::string resolvePythonEnvManager() {
    return findRepoFileUpwards("python_sandbox/framedag_sandbox/env_manager.py",
                               "FRAMEDAG_ENV_MANAGER");
}

std::string resolveDatasetImporter() {
    return findRepoFileUpwards("python_sandbox/framedag_sandbox/dataset_importer.py",
                               "FRAMEDAG_DATASET_IMPORTER");
}

std::string resolvePythonSdkDir() {
    return findRepoFileUpwards("sdk/python", "FRAMEDAG_PYTHON_SDK_DIR");
}

std::string resolvePythonSandboxDir() {
    return findRepoFileUpwards("python_sandbox", "FRAMEDAG_PYTHON_SANDBOX_DIR");
}

std::string resolvePythonInterpreter() {
    const char* env = std::getenv("FRAMEDAG_PYTHON_BIN");
    if (env && *env) return env;
    if (::access("/opt/framedag-python/bin/python", X_OK) == 0) {
        return "/opt/framedag-python/bin/python";
    }
    const char* pathEnv = std::getenv("PATH");
    if (pathEnv && *pathEnv) {
        std::string_view remaining(pathEnv);
        while (!remaining.empty()) {
            const size_t sep = remaining.find(':');
            const std::string_view dir =
                remaining.substr(0, sep == std::string_view::npos ? remaining.size() : sep);
            if (!dir.empty()) {
                const auto candidate = std::filesystem::path(dir) / "python3";
                if (::access(candidate.c_str(), X_OK) == 0) {
                    return candidate.string();
                }
            }
            if (sep == std::string_view::npos) break;
            remaining.remove_prefix(sep + 1);
        }
    }
    return "/usr/bin/python3";
}

bool runCommandCapture(const std::vector<std::string>& argvStorage,
                       std::string& stdoutOut,
                       std::string& stderrOut,
                       int& exitCodeOut) {
    stdoutOut.clear();
    stderrOut.clear();
    exitCodeOut = -1;
    if (argvStorage.empty()) {
        stderrOut = "empty command";
        return false;
    }
    int outPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};
    if (::pipe(outPipe) != 0) {
        stderrOut = std::string("pipe failed: ") + std::strerror(errno);
        return false;
    }
    if (::pipe(errPipe) != 0) {
        const int saved = errno;
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        stderrOut = std::string("pipe failed: ") + std::strerror(saved);
        return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, outPipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, errPipe[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, outPipe[0]);
    posix_spawn_file_actions_addclose(&actions, outPipe[1]);
    posix_spawn_file_actions_addclose(&actions, errPipe[0]);
    posix_spawn_file_actions_addclose(&actions, errPipe[1]);
    std::vector<char*> argv;
    argv.reserve(argvStorage.size() + 1);
    for (const auto& arg : argvStorage) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawnp(&pid, argvStorage[0].c_str(), &actions, nullptr,
                                  argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(outPipe[1]);
    ::close(errPipe[1]);
    if (rc != 0) {
        ::close(outPipe[0]);
        ::close(errPipe[0]);
        stderrOut = std::string("posix_spawnp failed: ") + std::strerror(rc);
        return false;
    }

    struct pollfd fds[2];
    fds[0].fd = outPipe[0];
    fds[0].events = POLLIN;
    fds[1].fd = errPipe[0];
    fds[1].events = POLLIN;
    int openFds = 2;
    char buf[8192];
    while (openFds > 0) {
        const int pr = ::poll(fds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < 2; ++i) {
            if (fds[i].fd < 0) continue;
            if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                const ssize_t n = ::read(fds[i].fd, buf, sizeof(buf));
                if (n > 0) {
                    if (i == 0) {
                        stdoutOut.append(buf, static_cast<size_t>(n));
                    } else {
                        stderrOut.append(buf, static_cast<size_t>(n));
                    }
                } else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                    ::close(fds[i].fd);
                    fds[i].fd = -1;
                    --openFds;
                }
            }
        }
    }
    if (fds[0].fd >= 0) ::close(fds[0].fd);
    if (fds[1].fd >= 0) ::close(fds[1].fd);

    int status = 0;
    pid_t wr = -1;
    do {
        wr = ::waitpid(pid, &status, 0);
    } while (wr < 0 && errno == EINTR);
    if (wr == pid) {
        if (WIFEXITED(status)) {
            exitCodeOut = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            exitCodeOut = 128 + WTERMSIG(status);
        }
    }
    return true;
}

bool packHasPythonRuntime(const nlohmann::json& manifest) {
    if (!manifest.is_object()) return false;
    if (manifest.contains("runtimeEnv") && manifest["runtimeEnv"].is_object() &&
        manifest["runtimeEnv"].contains("python") && manifest["runtimeEnv"]["python"].is_object()) {
        return true;
    }
    if (manifest.contains("python") && manifest["python"].is_object()) {
        return true;
    }
    if (manifest.contains("recipes") && manifest["recipes"].is_array()) {
        for (const auto& rec : manifest["recipes"]) {
            if (rec.is_object() && !rec.value("entry", "").empty()) return true;
        }
    }
    return false;
}

void probePackEnvStatus(const std::filesystem::path& packDir,
                        const std::filesystem::path& venvRoot,
                        std::string& envHashOut,
                        std::string& envStatusOut,
                        std::string& envPythonOut) {
    envHashOut.clear();
    envStatusOut = "not_built";
    envPythonOut.clear();
    const std::string envMgr = resolvePythonEnvManager();
    if (envMgr.empty()) return;
    const std::string pyBin = resolvePythonInterpreter();
    std::string stdoutStr;
    std::string stderrStr;
    int exitCode = -1;
    if (!runCommandCapture({pyBin, envMgr, "status", "--pack-dir", packDir.string(),
                            "--venv-root", venvRoot.string(), "--base-python", pyBin},
                           stdoutStr, stderrStr, exitCode)) {
        return;
    }
    if (exitCode != 0) return;
    auto res = nlohmann::json::parse(stdoutStr, nullptr, false);
    if (res.is_discarded() || !res.is_object() || !res.value("ok", false)) return;
    envHashOut = res.value("envHash", "");
    envStatusOut = res.value("status", "not_built");
    envPythonOut = res.value("pythonPath", "");
}

std::string lastJsonObjectLine(const std::string& text) {
    size_t end = text.size();
    while (end > 0) {
        while (end > 0 && (text[end - 1] == '\n' || text[end - 1] == '\r' ||
                           text[end - 1] == ' ' || text[end - 1] == '\t')) {
            --end;
        }
        if (end == 0) break;
        size_t start = text.rfind('\n', end - 1);
        start = (start == std::string::npos) ? 0 : start + 1;
        std::string line = text.substr(start, end - start);
        if (!line.empty() && line.front() == '{') return line;
        if (start == 0) break;
        end = start - 1;
    }
    return text;
}

} // namespace framedag_cp::cp_detail

namespace framedag_cp {

using namespace cp_detail;

std::string ControlPlaneServer::trainerBinaryPath(const std::string& requestedRuntime) {
    const char* env = std::getenv("FRAMEDAG_TRAINER_BIN");
    if (env && *env) return env;
    struct TrainerEntry {
        std::string runtime;
        std::string framework;
        std::string binary;
    };
    std::vector<TrainerEntry> trainers;
    std::unordered_set<std::string> seenPackIds;
    auto collectFromManifest = [&](const std::filesystem::path& packDir,
                                   const nlohmann::json& manifest) {
        if (packDir.empty() || !manifest.is_object()) return;
        if (manifest.contains("trainer") && manifest["trainer"].is_object()) {
            const auto& trainer = manifest["trainer"];
            const std::string binaryRel = trainer.value("binary", std::string());
            if (!binaryRel.empty()) {
                const std::filesystem::path binary =
                    packDir / "build" / std::filesystem::path(binaryRel);
                if (isPathContainedIn(binary, packDir)) {
                    trainers.push_back({trainer.value("runtime", std::string()),
                                        trainer.value("framework", std::string()),
                                        binary.string()});
                }
            }
        }
        if (manifest.contains("recipes") && manifest["recipes"].is_array()) {
            for (const auto& rec : manifest["recipes"]) {
                if (!rec.is_object()) continue;
                const std::string binaryRel = rec.value("binary", std::string());
                if (binaryRel.empty()) continue;
                const std::filesystem::path binary =
                    packDir / "build" / std::filesystem::path(binaryRel);
                if (isPathContainedIn(binary, packDir)) {
                    trainers.push_back({rec.value("runtime", std::string()),
                                        rec.value("framework", std::string()),
                                        binary.string()});
                }
            }
        }
    };
    for (const auto& pack : m_store.listPacks()) {
        if (!pack.is_object()) continue;
        const std::string pid = pack.value("id", "");
        if (!pid.empty()) seenPackIds.insert(pid);
        if (!pack.value("enabled", true)) continue;
        if (pack.contains("manifest")) {
            collectFromManifest(pack.value("installDir", ""), pack["manifest"]);
        }
    }
    for (const auto& doc : loadPackManifestDocs()) {
        const std::string pid = doc.json.value("id", "");
        if (!pid.empty() && seenPackIds.count(pid)) continue;
        collectFromManifest(doc.packDir, doc.json);
    }
    if (!trainers.empty()) {
        const TrainerEntry* chosen = nullptr;
        if (!requestedRuntime.empty()) {
            for (const auto& t : trainers) {
                if (t.runtime == requestedRuntime || t.framework == requestedRuntime) {
                    chosen = &t;
                    break;
                }
            }
        }
        if (!chosen) {
            for (const auto& t : trainers) {
                std::error_code ec;
                if (std::filesystem::exists(t.binary, ec)) {
                    chosen = &t;
                    break;
                }
            }
        }
        if (!chosen) chosen = &trainers.front();
        return chosen->binary;
    }
    std::error_code ec;
    const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (ec) return {};
    const auto candidate = exe.parent_path().parent_path() / "trainer" / "framedag_trainer";
    if (std::filesystem::exists(candidate, ec)) return candidate.string();
    return {};
}


void ControlPlaneServer::syncEnvPacks() {
    const auto docs = loadPackManifestDocs();
    if (docs.empty()) return;
    const auto venvRoot = std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "venvs");
    for (const auto& doc : docs) {
        const std::string id = doc.json.value("id", "");
        if (id.empty()) continue;
        auto existing = m_store.findPack(id);
        bool enabled = existing ? existing->value("enabled", true) : true;
        int64_t createdAt = existing ? existing->value<int64_t>("createdAt", nowMs()) : nowMs();
        std::string envHash;
        std::string envStatus = "none";
        std::string envPython;
        if (packHasPythonRuntime(doc.json)) {
            probePackEnvStatus(doc.packDir, venvRoot, envHash, envStatus, envPython);
        }
        nlohmann::json packDoc = {
            {"id", id},
            {"name", doc.json.value("name", id)},
            {"version", doc.json.value("version", "0.1.0")},
            {"description", doc.json.value("description", "")},
            {"license", doc.json.value("license", "")},
            {"sourceType", "env"},
            {"sourceRef", doc.path.string()},
            {"installDir", doc.packDir.string()},
            {"manifest", doc.json},
            {"envHash", envHash},
            {"envStatus", envStatus},
            {"envPython", envPython},
            {"envError", ""},
            {"enabled", enabled},
            {"readOnly", true},
            {"createdAt", createdAt},
        };
        if (!m_store.upsertPack(packDoc)) {
            spdlog::warn("Failed to sync env pack {}", id);
        }
    }
}

bool ControlPlaneServer::syncPackEnvironment(const std::string& packId,
                                             bool force,
                                             nlohmann::json& packOut,
                                             std::string& errorOut) {
    errorOut.clear();
    auto packOpt = m_store.findPack(packId);
    if (!packOpt) {
        errorOut = "pack_not_found";
        return false;
    }
    const auto manifest = (*packOpt).value("manifest", nlohmann::json::object());
    if (!packHasPythonRuntime(manifest)) {
        (void)m_store.updatePackEnv(packId, "", "none", "", "");
        auto refreshed = m_store.findPack(packId);
        packOut = refreshed ? *refreshed : *packOpt;
        return true;
    }
    const std::string envMgr = resolvePythonEnvManager();
    if (envMgr.empty()) {
        errorOut = "env_manager.py not found (set FRAMEDAG_ENV_MANAGER)";
        (void)m_store.updatePackEnv(packId, packOpt->value("envHash", ""), "error", "", errorOut);
        auto refreshed = m_store.findPack(packId);
        packOut = refreshed ? *refreshed : *packOpt;
        return false;
    }
    const std::string pyBin = resolvePythonInterpreter();
    const std::string sdkDir = resolvePythonSdkDir();
    const std::string sandboxDir = resolvePythonSandboxDir();
    const std::filesystem::path installDir = packOpt->value("installDir", "");
    const auto venvRoot = std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "venvs");
    std::vector<std::string> argv = {
        pyBin,         envMgr,          "ensure",
        "--pack-dir",  installDir.string(),
        "--venv-root", venvRoot.string(),
        "--sdk-dir",   sdkDir,
        "--sandbox-dir", sandboxDir,
        "--base-python", pyBin,
    };
    if (force) argv.push_back("--force");
    std::string stdoutStr;
    std::string stderrStr;
    int exitCode = -1;
    if (!runCommandCapture(argv, stdoutStr, stderrStr, exitCode)) {
        errorOut = stderrStr.empty() ? "failed to run env_manager.py" : stderrStr;
        (void)m_store.updatePackEnv(packId, packOpt->value("envHash", ""), "error", "", errorOut);
        auto refreshed = m_store.findPack(packId);
        packOut = refreshed ? *refreshed : *packOpt;
        return false;
    }
    auto res = nlohmann::json::parse(lastJsonObjectLine(stdoutStr), nullptr, false);
    if (exitCode == 0 && !res.is_discarded() && res.is_object() && res.value("ok", false)) {
        const std::string envHash = res.value("envHash", "");
        const std::string envPython = res.value("pythonPath", "");
        (void)m_store.updatePackEnv(packId, envHash, "ready", envPython, "");
        auto refreshed = m_store.findPack(packId);
        packOut = refreshed ? *refreshed : *packOpt;
        return true;
    }
    if (!res.is_discarded() && res.is_object() && res.contains("error") &&
        res["error"].is_string()) {
        errorOut = res["error"].get<std::string>();
    } else if (!stderrStr.empty()) {
        errorOut = stderrStr;
    } else if (!stdoutStr.empty()) {
        errorOut = stdoutStr;
    } else {
        errorOut = "env_manager exited with code " + std::to_string(exitCode);
    }
    const std::string envHash = (!res.is_discarded() && res.is_object())
                                    ? res.value("envHash", packOpt->value("envHash", ""))
                                    : packOpt->value("envHash", "");
    (void)m_store.updatePackEnv(packId, envHash, "error", "", errorOut);
    auto refreshed = m_store.findPack(packId);
    packOut = refreshed ? *refreshed : *packOpt;
    return false;
}

bool ControlPlaneServer::startTrainingProcess(const nlohmann::json& job,
                                              pid_t& pidOut,
                                              std::string& errorOut) {
    const std::filesystem::path dir = job.value("outputDir", "");
    if (dir.empty()) {
        errorOut = "job outputDir is missing";
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path jobFile = dir / "job.json";
    if (!std::filesystem::exists(jobFile, ec)) {
        errorOut = "job.json is missing";
        return false;
    }
    const auto jobFileJson = readJsonObjectFile(jobFile);
    const std::string packId = jobFileJson.value("packId", job.value("packId", std::string()));
    const std::string packDir = jobFileJson.value("packDir", std::string());
    const std::string recipeEntry = jobFileJson.value("recipeEntry", std::string());
    const std::string recipeBinary = jobFileJson.value("recipeBinary", std::string());
    const bool pythonAlgorithm = !job.value("algorithmId", "").empty();
    std::vector<std::string> argvStorage;
    if (!recipeEntry.empty()) {
        const std::string runner = resolvePythonTrainerRunner();
        if (runner.empty()) {
            errorOut =
                "python trainer runner not found (set FRAMEDAG_PYTHON_TRAINER_RUNNER)";
            return false;
        }
        std::string pythonBin;
        if (!packId.empty()) {
            auto packOpt = m_store.findPack(packId);
            if (packOpt) {
                const std::string envStatus = packOpt->value("envStatus", "");
                const std::string envPython = packOpt->value("envPython", "");
                if (envStatus == "ready" && !envPython.empty() &&
                    std::filesystem::exists(envPython, ec)) {
                    pythonBin = envPython;
                } else {
                    nlohmann::json syncedPack;
                    std::string envErr;
                    if (!syncPackEnvironment(packId, false, syncedPack, envErr)) {
                        errorOut = "pack environment sync failed: " + envErr;
                        return false;
                    }
                    const std::string syncedPy = syncedPack.value("envPython", "");
                    if (!syncedPy.empty() && std::filesystem::exists(syncedPy, ec)) {
                        pythonBin = syncedPy;
                    }
                }
            }
        }
        if (pythonBin.empty()) pythonBin = resolvePythonInterpreter();
        argvStorage = {pythonBin, runner, "--job-file", jobFile.string()};
    } else if (!recipeBinary.empty()) {
        std::string trainer;
        if (!packDir.empty()) {
            const std::filesystem::path candidate =
                std::filesystem::path(packDir) / "build" / std::filesystem::path(recipeBinary);
            if (isPathContainedIn(candidate, packDir) && std::filesystem::exists(candidate, ec)) {
                trainer = candidate.string();
            }
        }
        if (trainer.empty()) {
            std::string requestedRuntime = job.value("trainerRuntime", std::string());
            trainer = trainerBinaryPath(requestedRuntime);
        }
        if (trainer.empty() || !std::filesystem::exists(trainer, ec)) {
            errorOut = "recipe trainer binary not found: " + recipeBinary;
            return false;
        }
        argvStorage = {trainer, "--job-file", jobFile.string()};
    } else if (pythonAlgorithm) {
        const std::string runner = resolvePythonTrainerRunner();
        if (runner.empty()) {
            errorOut =
                "python trainer runner not found (set FRAMEDAG_PYTHON_TRAINER_RUNNER)";
            return false;
        }
        const std::string pythonBin = resolvePythonInterpreter();
        argvStorage = {pythonBin, runner, "--job-file", jobFile.string()};
    } else {
        std::string requestedRuntime = job.value("trainerRuntime", std::string());
        if (requestedRuntime.empty() && job.contains("config") &&
            job["config"].is_object()) {
            requestedRuntime = job["config"].value(
                "trainerRuntime", job["config"].value("runtime", std::string()));
        }
        const std::string trainer = trainerBinaryPath(requestedRuntime);
        if (trainer.empty() || !std::filesystem::exists(trainer)) {
            errorOut =
                "trainer binary not found (set FRAMEDAG_TRAINER_BIN or install a training pack)";
            return false;
        }
        argvStorage = {trainer, "--job-file", jobFile.string()};
    }
    const std::string logFile = (dir / "trainer_stdout.log").string();
    const int logFd = ::open(logFile.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0644);
    if (logFd < 0) {
        errorOut = "cannot open trainer log file";
        return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, logFd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, logFd, STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, logFd);
    std::vector<char*> argv;
    argv.reserve(argvStorage.size() + 1);
    for (auto& arg : argvStorage) argv.push_back(arg.data());
    argv.push_back(nullptr);
    pid_t pid = -1;
    const int rc = ::posix_spawnp(&pid, argvStorage[0].c_str(), &actions, nullptr,
                                  argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(logFd);
    if (rc != 0) {
        errorOut = std::string("failed to spawn trainer: ") + std::strerror(rc);
        return false;
    }
    pidOut = pid;
    return true;
}

void ControlPlaneServer::trainingMonitorLoop(std::stop_token st) {
    while (!st.stop_requested()) {
        // Reap finished trainer processes.
        std::vector<std::pair<std::string, int>> finished;
        bool cancelRequested = false;
        {
            std::lock_guard<std::mutex> lock(m_trainMutex);
            for (auto it = m_trainPids.begin(); it != m_trainPids.end();) {
                int status = 0;
                const pid_t r = ::waitpid(it->second, &status, WNOHANG);
                if (r == it->second || (r < 0 && errno == ECHILD)) {
                    finished.emplace_back(it->first, status);
                    it = m_trainPids.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& [jobId, waitStatus] : finished) {
            {
                std::lock_guard<std::mutex> lock(m_trainMutex);
                cancelRequested = m_trainCancelRequested.erase(jobId) > 0;
            }
            auto jobOpt = m_store.findTrainingJob(jobId);
            if (!jobOpt) continue;
            auto job = *jobOpt;
            const std::filesystem::path dir = job.value("outputDir", "");
            const auto result = readJsonObjectFile(dir / "result.json");
            const auto progress = readJsonObjectFile(dir / "progress.json");
            if (!progress.empty()) job["progress"] = progress;
            if (result.contains("checkpoints") && result["checkpoints"].is_array()) {
                job["checkpoints"] = result["checkpoints"];
            } else {
                const auto ckpts = readJsonArrayFile(dir / "checkpoints.json");
                if (!ckpts.empty()) job["checkpoints"] = ckpts;
            }
            const bool ok = result.value("ok", false);
            bool cancelled = cancelRequested || result.value("cancelled", false);
            if (WIFEXITED(waitStatus) && WEXITSTATUS(waitStatus) == 3) cancelled = true;
            int64_t finishedAt = nowMs();
            if (ok) {
                const auto model = result.value("model", nlohmann::json::object());
                std::string modelId = job.value("modelId", "");
                if (modelId.empty()) {
                    modelId = "mdl_" + framedag_auth::randomHex(6);
                    const std::string modelPath = model.value("modelPath", "");
                    std::filesystem::path mp(modelPath);
                    std::string bytes;
                    std::error_code ec;
                    if (!modelPath.empty() && std::filesystem::exists(mp, ec)) {
                        std::ifstream ifs(mp, std::ios::binary);
                        bytes.assign(std::istreambuf_iterator<char>(ifs),
                                     std::istreambuf_iterator<char>());
                    }
                    const std::string task =
                        model.value("task", job.value("task", std::string("classification")));
                    const std::string packId =
                        model.value("packId", job.value("packId", std::string()));
                    const std::string recipeId =
                        model.value("recipeId", job.value("recipeId", std::string()));
                    const std::string runtime = model.value("runtime", "libtorch");
                    const std::string framework = model.value("framework", runtime);
                    const std::string precision = model.value("precision", "fp32");
                    const std::string sha = framedag_auth::sha256Hex(bytes);
                    const std::string modelName =
                        model.value("name", job.value("name", "trained-model"));
                    std::string familyId = model.value("familyId", modelName);
                    if (familyId.empty()) familyId = modelName.empty() ? modelId : modelName;
                    const int versionSeq = m_store.nextModelVersionSeq(familyId);
                    nlohmann::json inputShapes = nlohmann::json::array();
                    if (model.contains("inputShapes") && model["inputShapes"].is_array()) {
                        inputShapes = model["inputShapes"];
                    } else if (model.contains("inputSize") && model["inputSize"].is_number()) {
                        const int sz = model.value("inputSize", 32);
                        inputShapes = nlohmann::json::array({nlohmann::json::array({1, 3, sz, sz})});
                    } else if (task == "classification") {
                        inputShapes = nlohmann::json::array({nlohmann::json::array({1, 3, 32, 32})});
                    }
                    nlohmann::json outputShapes = nlohmann::json::array();
                    if (model.contains("outputShapes") && model["outputShapes"].is_array()) {
                        outputShapes = model["outputShapes"];
                    } else if (model.contains("numClasses") && model["numClasses"].is_number()) {
                        const int nc = model.value("numClasses", 2);
                        outputShapes = nlohmann::json::array({nlohmann::json::array({1, nc})});
                    } else if (task == "classification") {
                        outputShapes = nlohmann::json::array({nlohmann::json::array({1, 2})});
                    }
                    const std::string defaultArch =
                        !recipeId.empty()
                            ? recipeId
                            : (!job.value("algorithmId", "").empty()
                                   ? job.value("algorithmId", "")
                                   : std::string("small_cnn_classifier"));
                    nlohmann::json artifacts =
                        (model.contains("artifacts") && model["artifacts"].is_array())
                            ? model["artifacts"]
                            : nlohmann::json::array();
                    nlohmann::json preprocessContract =
                        (model.contains("preprocessContract") &&
                         model["preprocessContract"].is_object())
                            ? model["preprocessContract"]
                            : nlohmann::json::object();
                    nlohmann::json backendOptions = {
                        {"architecture", model.value("architecture", defaultArch)},
                        {"manifestPath", model.value("manifestPath", "")},
                        {"trainingJobId", jobId},
                        {"datasetId", job.value("datasetId", "")},
                        {"datasetVersionId", job.value("datasetVersionId", "")},
                        {"algorithmId", job.value("algorithmId", "")},
                        {"algorithmVersion", job.value("algorithmVersion", "")},
                        {"packId", packId},
                        {"recipeId", recipeId},
                    };
                    if (model.contains("inputSize")) backendOptions["inputSize"] = model["inputSize"];
                    if (model.contains("numClasses")) backendOptions["numClasses"] = model["numClasses"];
                    nlohmann::json modelDoc = {
                        {"id", modelId},
                        {"name", modelName},
                        {"version", "v" + std::to_string(versionSeq)},
                        {"task", task},
                        {"framework", framework},
                        {"filePath", modelPath},
                        {"sha256", sha},
                        {"sizeBytes", bytes.size()},
                        {"inputShapes", inputShapes},
                        {"outputShapes", outputShapes},
                        {"labels", model.value("labels", nlohmann::json::array())},
                        {"runtime", runtime},
                        {"device", model.value("device", "cpu")},
                        {"precision", precision},
                        {"backendOptions", backendOptions},
                        {"cacheKey", runtime + ":" + sha.substr(0, 16)},
                        {"createdAt", finishedAt},
                        {"familyId", familyId},
                        {"versionSeq", versionSeq},
                        {"stage", "candidate"},
                        {"parentModelId", model.value("parentModelId", "")},
                        {"trainingJobId", jobId},
                        {"datasetId", job.value("datasetId", "")},
                        {"datasetVersionId", job.value("datasetVersionId", "")},
                        {"packId", packId},
                        {"recipeId", recipeId},
                        {"artifacts", artifacts},
                        {"preprocessContract", preprocessContract},
                    };
                    if (!m_store.insertModel(modelDoc)) {
                        job["status"] = "failed";
                        job["error"] = "model registration failed";
                        job["finishedAt"] = finishedAt;
                        job["updatedAt"] = finishedAt;
                        m_store.upsertTrainingJob(job);
                        continue;
                    }
                }
                job["status"] = "succeeded";
                job["modelId"] = modelId;
                job["metrics"] = result.value("metrics", job.value("metrics", nlohmann::json::object()));
                job["progress"] = progress.empty()
                                      ? nlohmann::json{{"status", "succeeded"}}
                                      : progress;
                job["error"] = "";
                job["finishedAt"] = finishedAt;
                job["updatedAt"] = finishedAt;
            } else {
                std::string error = result.value("error", "");
                if (error.empty() && WIFEXITED(waitStatus)) {
                    error = "trainer exited with code " + std::to_string(WEXITSTATUS(waitStatus));
                }
                if (error.empty() && WIFSIGNALED(waitStatus)) {
                    error = "trainer terminated by signal " + std::to_string(WTERMSIG(waitStatus));
                }
                if (error.empty()) error = "training failed";
                job["status"] = cancelled ? "cancelled" : "failed";
                job["error"] = error;
                job["progress"] = progress.empty()
                                      ? nlohmann::json{{"status", cancelled ? "cancelled" : "failed"}}
                                      : progress;
                job["finishedAt"] = finishedAt;
                job["updatedAt"] = finishedAt;
            }
            m_store.upsertTrainingJob(job);
        }

        // Start queued jobs (one active training process at a time).
        size_t activeCount = 0;
        {
            std::lock_guard<std::mutex> lock(m_trainMutex);
            activeCount = m_trainPids.size();
        }
        if (activeCount == 0) {
            auto jobs = m_store.listTrainingJobs();
            for (const auto& j : jobs) {
                if (j.value("status", "") != "queued") continue;
                auto job = j;
                pid_t pid = -1;
                std::string spawnErr;
                if (!startTrainingProcess(job, pid, spawnErr)) {
                    const int64_t ts = nowMs();
                    job["status"] = "failed";
                    job["error"] = spawnErr;
                    job["finishedAt"] = ts;
                    job["updatedAt"] = ts;
                    m_store.upsertTrainingJob(job);
                    continue;
                }
                const int64_t ts = nowMs();
                job["status"] = "running";
                job["startedAt"] = ts;
                job["updatedAt"] = ts;
                job["error"] = "";
                job["progress"] = {{"status", "running"}};
                m_store.upsertTrainingJob(job);
                {
                    std::lock_guard<std::mutex> lock(m_trainMutex);
                    m_trainPids[job.value("id", "")] = pid;
                }
                break;
            }
        }

        std::unique_lock<std::mutex> lock(m_trainMutex);
        m_trainCv.wait_for(lock, std::chrono::milliseconds(200),
                           [&] { return st.stop_requested(); });
    }

    // Stop any remaining trainer children on server shutdown.
    std::lock_guard<std::mutex> lock(m_trainMutex);
    for (auto& [jobId, pid] : m_trainPids) {
        ::kill(pid, SIGTERM);
        int status = 0;
        ::waitpid(pid, &status, 0);
        auto jobOpt = m_store.findTrainingJob(jobId);
        if (jobOpt) {
            auto job = *jobOpt;
            const int64_t ts = nowMs();
            job["status"] = "failed";
            job["error"] = "control plane stopped";
            job["finishedAt"] = ts;
            job["updatedAt"] = ts;
            m_store.upsertTrainingJob(job);
        }
    }
    m_trainPids.clear();
}


} // namespace framedag_cp
