// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "ControlPlaneServer.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <regex>
#include <set>
#include <iterator>
#include <limits>
#include <optional>
#include <string_view>
#include <sstream>
#include <stop_token>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <boost/asio/connect.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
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

namespace framedag_cp {

namespace {

const std::vector<std::string> kAllAdminScopes = {
    "pipelines:read",   "pipelines:write",  "models:read",       "models:write",
    "devices:read",     "devices:write",    "devices:control",
    "streams:read",     "streams:write",    "policies:read",     "policies:write",
    "triggers:fire",    "deployments:read", "deployments:write", "events:read",
    "events:write",     "datasets:export",  "workers:read",      "keys:manage",
    "audit:read",       "media:read",       "media:write",       "settings:manage",
};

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

nlohmann::json readJsonObjectFile(const std::filesystem::path& path) {
    std::ifstream ifs(path);
    if (!ifs) return nlohmann::json::object();
    auto j = nlohmann::json::parse(ifs, nullptr, false);
    return (j.is_discarded() || !j.is_object()) ? nlohmann::json::object() : j;
}

bool writeJsonObjectFile(const std::filesystem::path& path, const nlohmann::json& j) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = path.string() + ".tmp";
    {
        std::ofstream ofs(tmp);
        if (!ofs) return false;
        ofs << j.dump(2);
        if (!ofs) return false;
    }
    std::filesystem::rename(tmp, path, ec);
    return !ec;
}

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

bool isPathContainedIn(const std::filesystem::path& candidate,
                       const std::filesystem::path& base) {
    std::error_code ec;
    const auto canonBase = std::filesystem::weakly_canonical(base, ec);
    if (ec || canonBase.empty()) return false;
    const auto canonCand = std::filesystem::weakly_canonical(candidate, ec);
    if (ec || canonCand.empty()) return false;
    const auto rel = canonCand.lexically_relative(canonBase);
    if (rel.empty()) return false;
    auto it = rel.begin();
    if (it == rel.end() || *it == "..") return false;
    return true;
}

bool isValidTaskName(const std::string& task) {
    static const std::regex kTaskRe("^[a-z][a-z0-9_.-]{0,31}$");
    return std::regex_match(task, kTaskRe);
}

nlohmann::json readJsonArrayFile(const std::filesystem::path& path) {
    std::ifstream ifs(path);
    if (!ifs) return nlohmann::json::array();
    auto j = nlohmann::json::parse(ifs, nullptr, false);
    return (j.is_discarded() || !j.is_array()) ? nlohmann::json::array() : j;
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

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string urlDecode(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hexNibble(s[i + 1]);
            const int lo = hexNibble(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        } else if (s[i] == '+') {
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
    }
    return out;
}

QueryMap parseQuery(std::string_view query) {
    QueryMap out;
    size_t start = 0;
    while (start < query.size()) {
        const size_t amp = query.find('&', start);
        const std::string_view pair =
            query.substr(start, amp == std::string_view::npos ? std::string_view::npos : amp - start);
        const size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            out[urlDecode(pair.substr(0, eq))] = urlDecode(pair.substr(eq + 1));
        } else if (!pair.empty()) {
            out[urlDecode(pair)] = "";
        }
        if (amp == std::string_view::npos) break;
        start = amp + 1;
    }
    return out;
}

std::string extractCookie(std::string_view cookieHeader, std::string_view name) {
    size_t pos = 0;
    while (pos < cookieHeader.size()) {
        const size_t semi = cookieHeader.find(';', pos);
        std::string_view item = cookieHeader.substr(
            pos, semi == std::string_view::npos ? std::string_view::npos : semi - pos);
        const size_t start = item.find_first_not_of(" \t");
        if (start != std::string_view::npos) {
            item = item.substr(start);
            const size_t eq = item.find('=');
            if (eq != std::string_view::npos && item.substr(0, eq) == name) {
                return std::string(item.substr(eq + 1));
            }
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return {};
}

std::string queryValue(const QueryMap& query, std::string_view key, std::string fallback = {}) {
    const auto it = query.find(std::string(key));
    if (it == query.end()) return fallback;
    return it->second;
}

std::string jStr(const nlohmann::json& j, const char* key, const std::string& fallback = {}) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

int jInt(const nlohmann::json& j, const char* key, int fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int>();
}

int64_t jInt64(const nlohmann::json& j, const char* key, int64_t fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int64_t>();
}

ControlPlaneConfig finalizeConfig(ControlPlaneConfig cfg) {
    cfg.finalizeDefaults();
    return cfg;
}

void setRpcDeadline(grpc::ClientContext& ctx, std::chrono::milliseconds timeout) {
    ctx.set_deadline(std::chrono::system_clock::now() + timeout);
}

std::string readFileBytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return {};
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

bool writeFileBytes(const std::string& path, const void* data, size_t size) {
    std::filesystem::path p(path);
    if (!p.parent_path().empty()) {
        std::error_code ec;
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    ofs.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    return ofs.good();
}

nlohmann::json parseJsonSafe(const std::string& s, nlohmann::json fallback = nlohmann::json::object()) {
    if (s.empty()) return fallback;
    auto j = nlohmann::json::parse(s, nullptr, false);
    return j.is_discarded() ? std::move(fallback) : std::move(j);
}

http::response<http::string_body> makeJsonResp(http::status status,
                                               const nlohmann::json& body,
                                               const std::string& corsOrigin = "",
                                               const std::string& setCookie = "") {
    http::response<http::string_body> res{status, 11};
    res.set(http::field::content_type, "application/json; charset=utf-8");
    res.set(http::field::cache_control, "no-store");
    if (!corsOrigin.empty()) {
        res.set(http::field::access_control_allow_origin, corsOrigin);
        res.set(http::field::access_control_allow_credentials, "true");
        res.set(http::field::access_control_allow_headers, "Authorization, Content-Type");
        res.set(http::field::access_control_allow_methods, "GET, POST, PUT, PATCH, DELETE, OPTIONS");
    }
    if (!setCookie.empty()) {
        res.set(http::field::set_cookie, setCookie);
    }
    res.body() = body.dump();
    res.prepare_payload();
    return res;
}

http::response<http::string_body> makeBinaryResp(http::status status,
                                                 const std::string& contentType,
                                                 std::string data,
                                                 const std::string& disposition = "",
                                                 const std::string& corsOrigin = "") {
    http::response<http::string_body> res{status, 11};
    res.set(http::field::content_type, contentType);
    if (!disposition.empty()) {
        res.set(http::field::content_disposition, disposition);
    }
    if (!corsOrigin.empty()) {
        res.set(http::field::access_control_allow_origin, corsOrigin);
        res.set(http::field::access_control_allow_credentials, "true");
    }
    res.body() = std::move(data);
    res.prepare_payload();
    return res;
}

std::string buildCorsOrigin(const ControlPlaneConfig& cfg, const std::string& originHeader) {
    if (originHeader.empty()) return {};
    for (const auto& allowed : cfg.corsOrigins) {
        if (allowed == "*" || allowed == originHeader) {
            return originHeader;
        }
    }
    return {};
}

nlohmann::json operatorPortToJson(const framedag::common::OperatorPort& p) {
    nlohmann::json out = {{"name", p.name()}, {"type", p.type()}};
    if (!p.label().empty()) out["label"] = p.label();
    out["required"] = p.required();
    out["literal"] = p.literal();
    if (p.variadic()) out["variadic"] = true;
    if (!p.default_json().empty()) {
        out["defaultValue"] = parseJsonSafe(p.default_json(), nullptr);
    }
    if (!p.value_schema_json().empty()) {
        out["valueSchema"] = parseJsonSafe(p.value_schema_json(), nlohmann::json::object());
    }
    if (!p.ui_json().empty()) {
        out["ui"] = parseJsonSafe(p.ui_json(), nlohmann::json::object());
    }
    return out;
}

nlohmann::json operatorProtoToJson(const framedag::common::OperatorDescriptor& op) {
    nlohmann::json ins = nlohmann::json::array();
    for (const auto& p : op.input_ports()) {
        ins.push_back(operatorPortToJson(p));
    }
    nlohmann::json outs = nlohmann::json::array();
    for (const auto& p : op.output_ports()) {
        outs.push_back(operatorPortToJson(p));
    }
    nlohmann::json out = {
        {"typeId", op.type_id()},
        {"displayName", op.display_name()},
        {"category", op.category()},
        {"runtime", op.runtime()},
        {"description", op.description()},
        {"inputPorts", std::move(ins)},
        {"outputPorts", std::move(outs)},
        {"spatialEffect", op.spatial_effect()},
    };
    return out;
}

nlohmann::json protoEventToPublicJson(const framedag::common::FrameDAGEvent& e)
{
    nlohmann::json source = {
        {"runtime", e.source_runtime()},
        {"backend", e.source_backend()},
        {"precision", e.source_precision()},
        {"operatorType", e.operator_type()},
        {"nodeId", e.node_id()},
        {"modelId", e.model_id()},
    };
    nlohmann::json arts = nlohmann::json::array();
    for (const auto& a : e.artifacts()) {
        arts.push_back({
            {"kind", a.kind()},
            {"path", a.path()},
            {"mimeType", a.mime_type()},
            {"sizeBytes", a.size_bytes()},
        });
    }
    return {
        {"id", e.id()},
        {"schemaVersion", e.schema_version().empty() ? "1.0" : e.schema_version()},
        {"eventType", e.event_type()},
        {"category", e.category()},
        {"kind", e.kind()},
        {"severity", e.severity()},
        {"label", e.label()},
        {"subject", e.subject()},
        {"confidence", e.confidence()},
        {"objectCount", e.object_count()},
        {"value", e.value()},
        {"unit", e.unit()},
        {"groupKey", e.group_key()},
        {"deploymentId", e.deployment_id()},
        {"pipelineId", e.pipeline_id()},
        {"pipelineVersion", e.pipeline_version()},
        {"workerId", e.worker_id()},
        {"frameId", e.frame_id()},
        {"streamId", e.stream_id()},
        {"nodeId", e.node_id()},
        {"timestampMs", e.timestamp_ms()},
        {"durationUs", e.duration_us()},
        {"notify", e.notify()},
        {"isHardExample", e.is_hard_example()},
        {"imageWidth", e.image_width()},
        {"imageHeight", e.image_height()},
        {"sourceRuntime", e.source_runtime()},
        {"sourceBackend", e.source_backend()},
        {"sourcePrecision", e.source_precision()},
        {"operatorType", e.operator_type()},
        {"modelId", e.model_id()},
        {"source", source},
        {"tags", parseJsonSafe(e.tags_json(), nlohmann::json::array())},
        {"artifacts", arts},
        {"payload", parseJsonSafe(e.payload_json(), nlohmann::json::object())},
    };
}

struct PackManifestDoc {
    std::filesystem::path path;
    std::filesystem::path packDir;
    nlohmann::json json;
};

std::vector<PackManifestDoc> loadPackManifestDocs() {
    std::vector<PackManifestDoc> docs;
    const char* env = std::getenv("FRAMEDAG_PACK_MANIFESTS");
    if (!env || !*env) return docs;
    std::string_view text(env);
    while (!text.empty()) {
        const size_t sep = text.find(':');
        const std::string entry(text.substr(0, sep));
        if (!entry.empty()) {
            std::filesystem::path path(entry);
            std::ifstream ifs(path);
            if (ifs) {
                auto doc = nlohmann::json::parse(ifs, nullptr, false);
                if (!doc.is_discarded() && doc.is_object()) {
                    PackManifestDoc item;
                    item.path = std::filesystem::absolute(path);
                    item.packDir = item.path.parent_path();
                    item.json = std::move(doc);
                    docs.push_back(std::move(item));
                }
            }
        }
        if (sep == std::string_view::npos) break;
        text.remove_prefix(sep + 1);
    }
    return docs;
}

std::optional<nlohmann::json> resolveModelBindingToken(const std::string& expr,
                                                       const nlohmann::json& mdl,
                                                       const std::string& bindingRuntime) {
    if (expr.empty() || expr[0] != '$') return nlohmann::json(expr);
    const std::string token = expr.substr(1);
    auto nonEmptyString = [&](const char* key) -> std::optional<nlohmann::json> {
        if (!mdl.contains(key) || !mdl[key].is_string()) return std::nullopt;
        const auto value = mdl[key].get<std::string>();
        if (value.empty()) return std::nullopt;
        return value;
    };
    if (token == "path") return nonEmptyString("filePath");
    if (token == "runtime") return nonEmptyString("runtime");
    if (token == "framework") return nonEmptyString("framework");
    if (token == "task") return nonEmptyString("task");
    if (token == "device") return nonEmptyString("device");
    if (token == "precision") return nonEmptyString("precision");
    if (token == "executionBackend") {
        const std::string runtime = mdl.value("runtime", std::string());
        const std::string device = mdl.value("device", std::string("cpu"));
        if (runtime.empty() || runtime == bindingRuntime) {
            return device.empty() ? std::nullopt : std::optional<nlohmann::json>(device);
        }
        return runtime;
    }
    if (token == "labels") {
        if (!mdl.contains("labels") || !mdl["labels"].is_array()) return std::nullopt;
        if (mdl["labels"].empty()) return std::nullopt;
        return nlohmann::json(mdl["labels"]);
    }
    if (token == "labelCount") {
        if (!mdl.contains("labels") || !mdl["labels"].is_array() || mdl["labels"].empty()) {
            return std::nullopt;
        }
        return static_cast<int64_t>(mdl["labels"].size());
    }
    if (token == "preprocessContract") {
        if (!mdl.contains("preprocessContract") || !mdl["preprocessContract"].is_object() ||
            mdl["preprocessContract"].empty()) {
            return std::nullopt;
        }
        return nlohmann::json(mdl["preprocessContract"]);
    }
    if (token.rfind("artifact.", 0) == 0) {
        const std::string fmt = token.substr(std::string("artifact.").size());
        if (!fmt.empty() && mdl.contains("artifacts") && mdl["artifacts"].is_array()) {
            for (const auto& art : mdl["artifacts"]) {
                if (!art.is_object()) continue;
                if (art.value("format", "") == fmt) {
                    const std::string p = art.value("path", "");
                    if (!p.empty()) return nlohmann::json(p);
                }
            }
        }
        return nonEmptyString("filePath");
    }
    if (token == "backendOptions") {
        if (!mdl.contains("backendOptions") || !mdl["backendOptions"].is_object() ||
            mdl["backendOptions"].empty()) {
            return std::nullopt;
        }
        return nlohmann::json(mdl["backendOptions"]);
    }
    if (token.rfind("backendOptions.", 0) == 0) {
        const std::string key = token.substr(std::string("backendOptions.").size());
        if (!mdl.contains("backendOptions") || !mdl["backendOptions"].is_object()) {
            return std::nullopt;
        }
        const auto& opts = mdl["backendOptions"];
        auto it = opts.find(key);
        if (it == opts.end() || it->is_null()) return std::nullopt;
        return nlohmann::json(*it);
    }
    return std::nullopt;
}

nlohmann::json applyModelMetadata(nlohmann::json dag, MetadataStore& store) {
    if (!dag.is_object() || !dag.contains("nodes") || !dag["nodes"].is_array()) return dag;
    std::unordered_map<std::string, std::pair<nlohmann::json, std::string>> bindings;
    std::unordered_set<std::string> seenPackIds;
    auto collectBindings = [&](const nlohmann::json& manifest) {
        if (!manifest.is_object() || !manifest.contains("operators") ||
            !manifest["operators"].is_array()) {
            return;
        }
        for (const auto& op : manifest["operators"]) {
            if (!op.is_object() || !op.contains("modelBinding") ||
                !op["modelBinding"].is_object()) {
                continue;
            }
            const std::string id = op.value("id", "");
            if (id.empty()) continue;
            bindings[id] = {op["modelBinding"],
                            op["modelBinding"].value("runtime", std::string())};
        }
    };
    for (const auto& pack : store.listPacks()) {
        if (!pack.is_object()) continue;
        const std::string pid = pack.value("id", "");
        if (!pid.empty()) seenPackIds.insert(pid);
        if (!pack.value("enabled", true)) continue;
        if (pack.contains("manifest")) collectBindings(pack["manifest"]);
    }
    for (const auto& doc : loadPackManifestDocs()) {
        const std::string pid = doc.json.value("id", "");
        if (!pid.empty() && seenPackIds.count(pid)) continue;
        collectBindings(doc.json);
    }
    if (bindings.empty()) return dag;
    for (auto& n : dag["nodes"]) {
        if (!n.is_object() || !n.contains("inputs") || !n["inputs"].is_object()) continue;
        auto& cfg = n["inputs"];
        if (!cfg.contains("model_id") || !cfg["model_id"].is_string()) continue;
        auto mdl = store.findModel(cfg["model_id"].get<std::string>());
        if (!mdl) continue;
        const std::string type = n.value("type", "");
        auto it = bindings.find(type);
        if (it == bindings.end()) continue;
        const auto& binding = it->second.first;
        const std::string& bindingRuntime = it->second.second;
        if (!binding.contains("inputs") || !binding["inputs"].is_object()) continue;
        for (const auto& [inputName, expr] : binding["inputs"].items()) {
            if (cfg.contains(inputName) || !expr.is_string()) continue;
            auto value = resolveModelBindingToken(expr.get<std::string>(), *mdl, bindingRuntime);
            if (value) cfg[inputName] = *value;
        }
    }
    return dag;
}

nlohmann::json injectCustomOperators(nlohmann::json dag, MetadataStore& store) {
    if (!dag.is_object()) return dag;
    std::vector<std::string> names;
    auto collect = [&](const nlohmann::json& nodes) {
        if (!nodes.is_array()) return;
        for (const auto& n : nodes) {
            if (!n.is_object()) continue;
            const std::string type = n.value("type", "");
            if (type.rfind("python.", 0) != 0) continue;
            if (!n.contains("inputs") || !n["inputs"].is_object()) continue;
            const auto& in = n["inputs"];
            if (!in.contains("operator") || !in["operator"].is_string()) continue;
            const std::string op = in["operator"].get<std::string>();
            if (op.empty()) continue;
            if (std::find(names.begin(), names.end(), op) == names.end()) names.push_back(op);
        }
    };
    collect(dag.value("nodes", nlohmann::json::array()));
    if (dag.contains("groups") && dag["groups"].is_object()) {
        for (const auto& [_, def] : dag["groups"].items()) {
            if (def.is_object()) collect(def.value("nodes", nlohmann::json::array()));
        }
    }
    nlohmann::json bundled = nlohmann::json::array();
    for (const auto& name : names) {
        auto op = store.findCustomOperator(name);
        if (!op) continue;
        bundled.push_back({{"name", name}, {"source", op->value("source", "")}});
    }
    if (!bundled.empty()) {
        dag["custom_operators"] = std::move(bundled);
    } else if (dag.contains("custom_operators")) {
        dag.erase("custom_operators");
    }
    return dag;
}

bool venvSupportsNumpy(const std::string& envPython) {
    if (envPython.empty()) return false;
    std::error_code ec;
    const std::filesystem::path pyPath(envPython);
    if (!std::filesystem::exists(pyPath, ec)) return false;

    const auto venvDir = pyPath.parent_path().parent_path();
    const auto libDir = venvDir / "lib";
    if (std::filesystem::is_directory(libDir, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(libDir, ec)) {
            if (!entry.is_directory(ec)) continue;
            const auto npDir = entry.path() / "site-packages" / "numpy";
            if (std::filesystem::is_directory(npDir, ec)) return true;
        }
    }

    int64_t mtimeKey = 0;
    const auto cfgPath = venvDir / "pyvenv.cfg";
    if (std::filesystem::is_regular_file(cfgPath, ec)) {
        const auto ft = std::filesystem::last_write_time(cfgPath, ec);
        if (!ec) {
            mtimeKey = static_cast<int64_t>(ft.time_since_epoch().count());
        }
    }
    const std::string cacheKey = envPython + "@" + std::to_string(mtimeKey);
    static std::mutex s_cacheMu;
    static std::unordered_map<std::string, bool> s_cache;
    {
        std::lock_guard<std::mutex> lock(s_cacheMu);
        auto it = s_cache.find(cacheKey);
        if (it != s_cache.end()) return it->second;
    }

    bool ok = false;
    posix_spawn_file_actions_t actions;
    if (::posix_spawn_file_actions_init(&actions) == 0) {
        ::posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
        ::posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        std::string arg0 = envPython;
        std::string arg1 = "-c";
        std::string arg2 = "import numpy";
        char* argv[] = {arg0.data(), arg1.data(), arg2.data(), nullptr};
        pid_t pid = -1;
        if (::posix_spawnp(&pid, arg0.c_str(), &actions, nullptr, argv, environ) == 0 && pid > 0) {
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        }
        ::posix_spawn_file_actions_destroy(&actions);
    }

    {
        std::lock_guard<std::mutex> lock(s_cacheMu);
        s_cache[cacheKey] = ok;
    }
    return ok;
}

std::string normalizeOperatorPortType(const std::string& rawType, bool hasOptions) {
    std::string tl = rawType;
    std::transform(tl.begin(), tl.end(), tl.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (hasOptions || tl == "enum" || tl == "select") return "Enum";
    if (tl == "int" || tl == "integer") return "Int";
    if (tl == "float" || tl == "double" || tl == "number") return "Float";
    if (tl == "bool" || tl == "boolean") return "Bool";
    if (tl == "json" || tl == "object" || tl == "dict" || tl == "list" || tl == "array") {
        return "Json";
    }
    if (tl == "modelref" || tl == "model" || tl == "model_ref") return "ModelRef";
    return rawType.empty() ? "String" : rawType;
}

nlohmann::json buildPackOperatorDescriptor(const nlohmann::json& pack,
                                           const nlohmann::json& op) {
    const std::string opId = op.value("id", "");
    const std::string packId = pack.value("id", "");
    const std::string packName = pack.value("name", packId);
    const std::string packVersion = pack.value("version", "");
    const std::string opTask = op.value("task", "");
    const bool isNative = op.value("native", false);

    nlohmann::json inputPorts = nlohmann::json::array();
    if (op.contains("inputs") && op["inputs"].is_array() && !op["inputs"].empty()) {
        for (const auto& inp : op["inputs"]) {
            if (!inp.is_object()) continue;
            nlohmann::json port = inp;
            if (!port.contains("name")) continue;
            if (!port.contains("type")) port["type"] = "Frame";
            if (!port.contains("label")) port["label"] = port["name"];
            if (!port.contains("literal")) port["literal"] = false;
            inputPorts.push_back(std::move(port));
        }
    }
    if (inputPorts.empty()) {
        inputPorts.push_back({
            {"name", "frame"},
            {"type", "Frame"},
            {"label", "Frame"},
            {"required", true},
            {"literal", false},
        });
    }

    bool hasModelPort = false;
    if (op.contains("params") && op["params"].is_array()) {
        for (const auto& param : op["params"]) {
            if (!param.is_object()) continue;
            const std::string pname = param.value("name", param.value("key", std::string()));
            if (pname.empty()) continue;
            if (pname == "model_id" || pname == "model") hasModelPort = true;
            const bool hasOptions =
                (param.contains("options") && param["options"].is_array()) ||
                (param.contains("enum") && param["enum"].is_array());
            const std::string normType =
                normalizeOperatorPortType(param.value("type", "String"), hasOptions);
            nlohmann::json ui = param.contains("ui") && param["ui"].is_object()
                                    ? param["ui"]
                                    : nlohmann::json::object();
            if (param.contains("group") && param["group"].is_string()) {
                ui["group"] = param["group"];
            } else if (!ui.contains("group")) {
                ui["group"] = "basic";
            }
            if (param.contains("step") && param["step"].is_number()) ui["step"] = param["step"];
            if (param.contains("widget") && param["widget"].is_string()) {
                ui["widget"] = param["widget"];
            }
            if (param.value("hotPatch", param.value("hot_patch", false))) {
                ui["hotPatch"] = true;
            }
            if (param.contains("description") && param["description"].is_string()) {
                ui["description"] = param["description"];
            }
            nlohmann::json valueSchema =
                param.contains("valueSchema") && param["valueSchema"].is_object()
                    ? param["valueSchema"]
                    : nlohmann::json::object();
            if (param.contains("min") && param["min"].is_number()) {
                valueSchema["minimum"] = param["min"];
            }
            if (param.contains("minimum") && param["minimum"].is_number()) {
                valueSchema["minimum"] = param["minimum"];
            }
            if (param.contains("max") && param["max"].is_number()) {
                valueSchema["maximum"] = param["max"];
            }
            if (param.contains("maximum") && param["maximum"].is_number()) {
                valueSchema["maximum"] = param["maximum"];
            }
            if (param.contains("options") && param["options"].is_array()) {
                valueSchema["enum"] = param["options"];
            } else if (param.contains("enum") && param["enum"].is_array()) {
                valueSchema["enum"] = param["enum"];
            }
            std::string portType = normType;
            if (normType == "ModelRef") {
                portType = "String";
                ui["widget"] = "model_select";
                const std::string pTask = param.value("task", opTask);
                if (!pTask.empty()) ui["task"] = pTask;
                const std::string pPack =
                    param.value("packId", param.value("pack_id", packId));
                if (!pPack.empty()) ui["packId"] = pPack;
            }
            nlohmann::json port = {
                {"name", pname},
                {"type", portType},
                {"label", param.value("label", pname)},
                {"required", param.value("required", false)},
                {"literal", true},
            };
            if (param.contains("defaultValue")) {
                port["defaultValue"] = param["defaultValue"];
            } else if (param.contains("default")) {
                port["defaultValue"] = param["default"];
            }
            if (!valueSchema.empty()) port["valueSchema"] = std::move(valueSchema);
            if (!ui.empty()) port["ui"] = std::move(ui);
            inputPorts.push_back(std::move(port));
        }
    }

    const auto manifest = pack.value("manifest", nlohmann::json::object());
    const bool hasRecipes =
        manifest.contains("recipes") && manifest["recipes"].is_array() &&
        !manifest["recipes"].empty();
    if (!hasModelPort && (op.contains("modelBinding") || hasRecipes)) {
        nlohmann::json ui = {{"widget", "model_select"}, {"group", "basic"}};
        if (!opTask.empty()) ui["task"] = opTask;
        if (!packId.empty()) ui["packId"] = packId;
        inputPorts.push_back({
            {"name", "model_id"},
            {"type", "String"},
            {"label", "Model"},
            {"required", false},
            {"literal", true},
            {"defaultValue", ""},
            {"ui", std::move(ui)},
        });
    }

    nlohmann::json outputPorts = nlohmann::json::array();
    if (op.contains("outputs") && op["outputs"].is_array() && !op["outputs"].empty()) {
        for (const auto& outp : op["outputs"]) {
            if (!outp.is_object() || !outp.contains("name")) continue;
            nlohmann::json port = outp;
            if (!port.contains("type")) port["type"] = "Frame";
            if (!port.contains("label")) port["label"] = port["name"];
            outputPorts.push_back(std::move(port));
        }
    }
    if (outputPorts.empty()) {
        outputPorts.push_back({{"name", "frame"}, {"type", "Frame"}, {"label", "Frame"}});
    }

    nlohmann::json implSummary = nlohmann::json::array();
    if (op.contains("implementations") && op["implementations"].is_array()) {
        for (const auto& impl : op["implementations"]) {
            if (!impl.is_object()) continue;
            nlohmann::json item = {
                {"backend", impl.value("backend", "")},
                {"kind", impl.value("kind", "")},
            };
            if (impl.contains("symbol") && impl["symbol"].is_string()) {
                item["symbol"] = impl["symbol"];
            }
            if (impl.contains("profiles") && impl["profiles"].is_array()) {
                item["profiles"] = impl["profiles"];
            }
            if (impl.contains("acceptsFormats") && impl["acceptsFormats"].is_array()) {
                item["acceptsFormats"] = impl["acceptsFormats"];
            }
            implSummary.push_back(std::move(item));
        }
    }

    nlohmann::json out = {
        {"typeId", opId},
        {"displayName", op.value("name", opId)},
        {"category", op.value("category", "ai_infer")},
        {"runtime", isNative ? "cpp" : "python"},
        {"description", op.value("description", "")},
        {"spatialEffect", "none"},
        {"packId", packId},
        {"packName", packName},
        {"packVersion", packVersion},
        {"task", opTask},
        {"inputPorts", std::move(inputPorts)},
        {"outputPorts", std::move(outputPorts)},
    };
    if (!implSummary.empty()) {
        out["implementations"] = std::move(implSummary);
    }
    return out;
}

void resolveModelIntoParams(const std::string& modelId,
                            const nlohmann::json* binding,
                            MetadataStore& store,
                            nlohmann::json& execParams) {
    if (modelId.empty()) return;
    auto mdl = store.findModel(modelId);
    if (!mdl) return;
    execParams["model_id"] = modelId;
    const std::string bindingRuntime =
        (binding && binding->is_object()) ? binding->value("runtime", std::string()) : "";
    std::string modelPath = mdl->value("filePath", "");
    if (binding && binding->is_object() && binding->contains("inputs") &&
        (*binding)["inputs"].is_object()) {
        const auto& bInputs = (*binding)["inputs"];
        if (bInputs.contains("model_path") && bInputs["model_path"].is_string()) {
            auto val = resolveModelBindingToken(
                bInputs["model_path"].get<std::string>(), *mdl, bindingRuntime);
            if (val && val->is_string() && !val->get<std::string>().empty()) {
                modelPath = val->get<std::string>();
            }
        }
        for (const auto& [k, expr] : bInputs.items()) {
            if (k == "model_path" || execParams.contains(k) || !expr.is_string()) continue;
            auto val =
                resolveModelBindingToken(expr.get<std::string>(), *mdl, bindingRuntime);
            if (val) execParams[k] = *val;
        }
    }
    execParams["model_path"] = modelPath;
    execParams["model_labels"] = mdl->value("labels", nlohmann::json::array());
    execParams["preprocess_contract"] = mdl->value("preprocessContract", nlohmann::json::object());
    execParams["model_artifacts"] = mdl->value("artifacts", nlohmann::json::array());
    execParams["model_task"] = mdl->value("task", "");
    execParams["model_pack_id"] = mdl->value("packId", "");
}

std::string normalizeExecutionProfileBackend(const std::string& rawProfile) {
    std::string p = rawProfile;
    std::transform(p.begin(), p.end(), p.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (p == "nvidia_trt_fp16" || p == "nvidia_trt" || p == "trt" || p == "tensorrt") return "tensorrt";
    if (p == "intel_ov" || p == "intel_ov_gpu" || p == "ov" || p == "openvino") return "openvino";
    if (p == "cpu_ort" || p == "ort" || p == "onnxruntime") return "onnxruntime";
    if (p == "python_debug" || p == "python" || p == "python_pytorch") return "python";
    if (p == "auto_best" || p == "auto" || p.empty()) return "auto_best";
    return p;
}

int defaultBackendPriority(const std::string& backend) {
    std::string b = backend;
    std::transform(b.begin(), b.end(), b.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (b.find("tensorrt") != std::string::npos || b == "trt") return 100;
    if (b.find("openvino") != std::string::npos || b == "ov") return 90;
    if (b.find("onnxruntime") != std::string::npos || b == "ort") return 80;
    if (b.find("libtorch") != std::string::npos) return 70;
    if (b.find("cpp") != std::string::npos || b.find("native") != std::string::npos) return 60;
    if (b.find("python") != std::string::npos) return 40;
    return 50;
}

struct SelectedImpl {
    bool valid = false;
    bool isNative = false;
    std::string backend;
    std::string symbol;
    std::string entry;
    std::string matchedArtifactFormat;
    std::string matchedArtifactPath;
    std::string defaultDevice;
    std::string defaultPrecision;
};

SelectedImpl selectPackImplementation(
    const nlohmann::json& opManifest,
    const nlohmann::json* modelDoc,
    const std::unordered_map<std::string, nlohmann::json>& workerOpsByTypeId,
    const std::string& rawProfile) {
    const std::string profile = rawProfile.empty() ? "auto_best" : rawProfile;
    const std::string normProfile = normalizeExecutionProfileBackend(profile);
    const bool explicitProfile = (normProfile != "auto_best");

    std::unordered_map<std::string, std::string> artifactsByFormat;
    if (modelDoc && modelDoc->contains("artifacts") && (*modelDoc)["artifacts"].is_array()) {
        for (const auto& art : (*modelDoc)["artifacts"]) {
            if (!art.is_object()) continue;
            const std::string fmt = art.value("format", "");
            const std::string path = art.value("path", "");
            if (!fmt.empty() && !path.empty()) artifactsByFormat[fmt] = path;
        }
    }

    auto formatMatchFor = [&](const nlohmann::json& impl) -> std::pair<std::string, std::string> {
        if (!impl.contains("acceptsFormats") || !impl["acceptsFormats"].is_array()) {
            return {"", ""};
        }
        for (const auto& fmtJ : impl["acceptsFormats"]) {
            if (!fmtJ.is_string()) continue;
            const std::string fmt = fmtJ.get<std::string>();
            auto it = artifactsByFormat.find(fmt);
            if (it != artifactsByFormat.end()) return {fmt, it->second};
        }
        return {"", ""};
    };

    SelectedImpl best;
    int bestScore = -1000000;

    if (opManifest.contains("implementations") && opManifest["implementations"].is_array()) {
        for (const auto& impl : opManifest["implementations"]) {
            if (!impl.is_object()) continue;
            const std::string backend = impl.value("backend", "");
            const std::string kind = impl.value("kind", "");
            const std::string symbol = impl.value("symbol", "");
            const std::string entry = impl.value("entry", "");
            const bool isNative = (kind == "native_plugin");
            if (isNative) {
                if (symbol.empty()) continue;
                if (!workerOpsByTypeId.empty() && !workerOpsByTypeId.contains(symbol)) continue;
            } else if (kind == "python") {
                if (entry.empty() && opManifest.value("entry", "").empty()) continue;
            } else {
                continue;
            }

            bool profileMatches = false;
            const std::string normBackend = normalizeExecutionProfileBackend(backend);
            if (explicitProfile) {
                if (backend == profile || normBackend == normProfile) {
                    profileMatches = true;
                } else if (impl.contains("profiles") && impl["profiles"].is_array()) {
                    for (const auto& pf : impl["profiles"]) {
                        if (pf.is_string() && (pf.get<std::string>() == profile ||
                                               normalizeExecutionProfileBackend(pf.get<std::string>()) == normProfile)) {
                            profileMatches = true;
                            break;
                        }
                    }
                }
            }

            const auto [matchedFmt, matchedPath] = formatMatchFor(impl);
            int score = impl.value("priority", defaultBackendPriority(backend));
            if (profileMatches) score += 10000;
            if (!matchedFmt.empty()) score += 1000;

            if (!best.valid || score > bestScore) {
                bestScore = score;
                best.valid = true;
                best.isNative = isNative;
                best.backend = backend.empty() ? (isNative ? "native" : "python") : backend;
                best.symbol = symbol;
                best.entry = entry.empty() ? opManifest.value("entry", "") : entry;
                best.matchedArtifactFormat = matchedFmt;
                best.matchedArtifactPath = matchedPath;
                best.defaultDevice = impl.value("defaultDevice", "");
                best.defaultPrecision = impl.value("defaultPrecision", "");
            }
        }
    }

    if (!best.valid) {
        const std::string topEntry = opManifest.value("entry", "");
        if (!topEntry.empty() && !opManifest.value("native", false) && !opManifest.value("builtin", false)) {
            best.valid = true;
            best.isNative = false;
            best.backend = "python";
            best.entry = topEntry;
        }
    }
    return best;
}

nlohmann::json prepareDagForExecution(nlohmann::json dag,
                                      MetadataStore& store,
                                      const WorkerRecord* targetWorker = nullptr,
                                      const std::string& executionProfile = "",
                                      nlohmann::json* resolvedRoutesOut = nullptr) {
    if (!dag.is_object()) return dag;
    dag = applyModelMetadata(std::move(dag), store);

    const std::string effectiveProfile =
        !executionProfile.empty()
            ? executionProfile
            : dag.value("executionProfile", std::string("auto_best"));

    std::unordered_map<std::string, nlohmann::json> workerOpsByTypeId;
    if (targetWorker && targetWorker->operators.is_array()) {
        for (const auto& wop : targetWorker->operators) {
            if (!wop.is_object()) continue;
            const std::string tid = wop.value("typeId", "");
            if (!tid.empty()) workerOpsByTypeId[tid] = wop;
        }
    }

    if (resolvedRoutesOut) *resolvedRoutesOut = nlohmann::json::array();

    struct PackOpRef {
        nlohmann::json pack;
        nlohmann::json op;
    };
    std::unordered_map<std::string, PackOpRef> packOps;
    for (const auto& pack : store.listPacks()) {
        if (!pack.is_object() || !pack.value("enabled", true)) continue;
        const auto manifest = pack.value("manifest", nlohmann::json::object());
        if (!manifest.contains("operators") || !manifest["operators"].is_array()) continue;
        for (const auto& op : manifest["operators"]) {
            if (!op.is_object()) continue;
            if (op.value("builtin", false)) continue;
            const std::string opId = op.value("id", "");
            if (opId.empty()) continue;
            const bool hasEntry = !op.value("entry", "").empty() && !op.value("native", false);
            const bool hasImpls = op.contains("implementations") &&
                                  op["implementations"].is_array() &&
                                  !op["implementations"].empty();
            if (!hasEntry && !hasImpls) continue;
            packOps[opId] = {pack, op};
        }
    }

    auto compileNodeArray = [&](nlohmann::json& nodes) {
        if (!nodes.is_array()) return;
        for (auto& n : nodes) {
            if (!n.is_object()) continue;
            const std::string nodeId = n.value("id", "");
            const std::string type = n.value("type", "");
            auto it = packOps.find(type);
            if (it != packOps.end()) {
                const auto& packDoc = it->second.pack;
                const auto& opManifest = it->second.op;
                nlohmann::json execParams =
                    (n.contains("inputs") && n["inputs"].is_object())
                        ? n["inputs"]
                        : nlohmann::json::object();
                if (opManifest.contains("params") && opManifest["params"].is_array()) {
                    for (const auto& param : opManifest["params"]) {
                        if (!param.is_object()) continue;
                        const std::string pname =
                            param.value("name", param.value("key", std::string()));
                        if (pname.empty() || execParams.contains(pname)) continue;
                        if (param.contains("defaultValue")) {
                            execParams[pname] = param["defaultValue"];
                        } else if (param.contains("default")) {
                            execParams[pname] = param["default"];
                        }
                    }
                }
                std::string modelId;
                if (execParams.contains("model_id") && execParams["model_id"].is_string()) {
                    modelId = execParams["model_id"].get<std::string>();
                } else if (execParams.contains("model") && execParams["model"].is_string()) {
                    modelId = execParams["model"].get<std::string>();
                }
                std::optional<nlohmann::json> modelOpt =
                    modelId.empty() ? std::nullopt : store.findModel(modelId);
                const nlohmann::json* modelPtr = modelOpt ? &(*modelOpt) : nullptr;

                const SelectedImpl sel =
                    selectPackImplementation(opManifest, modelPtr, workerOpsByTypeId, effectiveProfile);
                if (!sel.valid) continue;

                if (sel.isNative) {
                    nlohmann::json nativeInputs = nlohmann::json::object();
                    std::unordered_set<std::string> allowedPorts;
                    auto wopIt = workerOpsByTypeId.find(sel.symbol);
                    if (wopIt != workerOpsByTypeId.end() &&
                        wopIt->second.contains("inputPorts") &&
                        wopIt->second["inputPorts"].is_array()) {
                        for (const auto& wp : wopIt->second["inputPorts"]) {
                            if (wp.is_object() && wp.contains("name") && wp["name"].is_string()) {
                                allowedPorts.insert(wp["name"].get<std::string>());
                            }
                        }
                    }
                    auto putIfAllowed = [&](const std::string& k, const nlohmann::json& v) {
                        if (allowedPorts.empty() || allowedPorts.contains(k)) {
                            nativeInputs[k] = v;
                        }
                    };
                    for (const auto& [k, v] : execParams.items()) {
                        putIfAllowed(k, v);
                    }
                    if (!sel.matchedArtifactPath.empty()) {
                        putIfAllowed("model_path", sel.matchedArtifactPath);
                    } else if (modelPtr && !modelPtr->value("filePath", "").empty()) {
                        putIfAllowed("model_path", modelPtr->value("filePath", ""));
                    }
                    if (!sel.defaultDevice.empty() && !nativeInputs.contains("device")) {
                        putIfAllowed("device", sel.defaultDevice);
                    }
                    if (!sel.defaultPrecision.empty() && !nativeInputs.contains("precision")) {
                        putIfAllowed("precision", sel.defaultPrecision);
                    }
                    n["type"] = sel.symbol;
                    n["inputs"] = std::move(nativeInputs);
                    if (resolvedRoutesOut) {
                        resolvedRoutesOut->push_back({
                            {"nodeId", nodeId},
                            {"logicalType", type},
                            {"resolvedType", sel.symbol},
                            {"backend", sel.backend},
                            {"profile", effectiveProfile},
                            {"artifactFormat", sel.matchedArtifactFormat},
                        });
                    }
                    continue;
                }

                // Python implementation path (compile to python.custom_op)
                const std::string installDir = packDoc.value("installDir", "");
                const std::string entryRel = sel.entry;
                std::string filePart = entryRel;
                std::string symbolSuffix;
                const size_t colon = entryRel.rfind(':');
                if (colon != std::string::npos && colon + 1 < entryRel.size()) {
                    const std::string maybeSym = entryRel.substr(colon + 1);
                    static const std::regex kIdentRe("^[A-Za-z_][A-Za-z0-9_]*$");
                    if (std::regex_match(maybeSym, kIdentRe)) {
                        filePart = entryRel.substr(0, colon);
                        symbolSuffix = ":" + maybeSym;
                    }
                }
                std::string absEntry = entryRel;
                if (!installDir.empty() && !filePart.empty()) {
                    const std::filesystem::path candidate =
                        std::filesystem::path(installDir) / filePart;
                    if (isPathContainedIn(candidate, installDir)) {
                        std::error_code ec;
                        const auto canon = std::filesystem::weakly_canonical(candidate, ec);
                        absEntry = (ec ? candidate : canon).string() + symbolSuffix;
                    }
                }
                const nlohmann::json* bindingPtr =
                    (opManifest.contains("modelBinding") && opManifest["modelBinding"].is_object())
                        ? &opManifest["modelBinding"]
                        : nullptr;
                if (!modelId.empty()) {
                    resolveModelIntoParams(modelId, bindingPtr, store, execParams);
                }
                if (!sel.matchedArtifactPath.empty()) {
                    execParams["model_path"] = sel.matchedArtifactPath;
                }
                if (!installDir.empty()) execParams["pack_dir"] = installDir;
                execParams["operator_entry"] = absEntry;

                const std::string envStatus = packDoc.value("envStatus", "");
                const std::string envPython = packDoc.value("envPython", "");
                if (envStatus == "ready" && !envPython.empty() && venvSupportsNumpy(envPython)) {
                    execParams["python_bin"] = envPython;
                }

                const auto defaults = opManifest.value("defaults", nlohmann::json::object());
                int timeoutMs = defaults.value("timeout_ms", 5000);
                if (execParams.contains("timeout_ms") && execParams["timeout_ms"].is_number()) {
                    timeoutMs = execParams["timeout_ms"].get<int>();
                }
                int maxInputs = defaults.value("max_inputs", 1);
                if (execParams.contains("max_inputs") && execParams["max_inputs"].is_number()) {
                    maxInputs = execParams["max_inputs"].get<int>();
                }
                n["type"] = "python.custom_op";
                n["inputs"] = {
                    {"operator", type},
                    {"timeout_ms", timeoutMs},
                    {"max_inputs", maxInputs},
                    {"params", std::move(execParams)},
                };
                if (resolvedRoutesOut) {
                    resolvedRoutesOut->push_back({
                        {"nodeId", nodeId},
                        {"logicalType", type},
                        {"resolvedType", "python.custom_op"},
                        {"backend", sel.backend},
                        {"profile", effectiveProfile},
                        {"artifactFormat", sel.matchedArtifactFormat},
                    });
                }
            } else if (type == "python.custom_op" || type == "python.sandbox_op") {
                if (!n.contains("inputs") || !n["inputs"].is_object()) continue;
                auto& in = n["inputs"];
                nlohmann::json params =
                    (in.contains("params") && in["params"].is_object())
                        ? in["params"]
                        : nlohmann::json::object();
                std::string modelId;
                if (params.contains("model_id") && params["model_id"].is_string()) {
                    modelId = params["model_id"].get<std::string>();
                } else if (in.contains("model_id") && in["model_id"].is_string()) {
                    modelId = in["model_id"].get<std::string>();
                }
                if (!modelId.empty()) {
                    resolveModelIntoParams(modelId, nullptr, store, params);
                    in["params"] = std::move(params);
                }
            }
        }
    };

    if (dag.contains("nodes")) compileNodeArray(dag["nodes"]);
    if (dag.contains("groups") && dag["groups"].is_object()) {
        for (auto& [_, def] : dag["groups"].items()) {
            if (def.is_object() && def.contains("nodes")) compileNodeArray(def["nodes"]);
        }
    }
    return injectCustomOperators(std::move(dag), store);
}

// Backward compatibility for datasets created before dataset versions existed:
// synthesize a frozen v1 snapshot from the dataset row on first use.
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

std::vector<std::pair<std::string, std::string>> extractDeploymentInputs(
    const nlohmann::json& j) {
    std::vector<std::pair<std::string, std::string>> out;
    if (!j.is_object()) return out;
    auto add = [&](const std::string& rawName, const std::string& sid, bool defaultFrame) {
        if (sid.empty()) return;
        std::string name = rawName;
        if (name.empty()) {
            name = defaultFrame ? "frame" : ("input" + std::to_string(out.size()));
        }
        out.emplace_back(std::move(name), sid);
    };
    if (j.contains("inputs") && j["inputs"].is_array()) {
        size_t idx = 0;
        for (const auto& item : j["inputs"]) {
            if (item.is_string()) {
                add("input" + std::to_string(idx), item.get<std::string>(), false);
            } else if (item.is_object()) {
                const std::string sid = item.value(
                    "streamId", item.value("stream_id", item.value("stream", "")));
                const std::string name = item.value(
                    "name", item.value("inputName", item.value("input_name", "")));
                add(name, sid, false);
            }
            ++idx;
        }
    }
    if (out.empty() && j.contains("streamIds") && j["streamIds"].is_array()) {
        size_t idx = 0;
        for (const auto& item : j["streamIds"]) {
            if (item.is_string()) add("input" + std::to_string(idx), item.get<std::string>(), false);
            ++idx;
        }
    }
    if (out.empty()) {
        const std::string sid = j.value("streamId", j.value("stream_id", ""));
        add("frame", sid, true);
    }
    return out;
}


std::string urlEncodePath(std::string_view in) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in) {
        const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (safe) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[(c >> 4) & 0xF]);
            out.push_back(hex[c & 0xF]);
        }
    }
    return out;
}

nlohmann::json normalizeFramedagStreamBody(const nlohmann::json& body,
                                           const nlohmann::json& existingExtra = {}) {
    nlohmann::json out = body;
    if (!out.is_object()) return out;
    nlohmann::json extra = existingExtra.is_object() ? existingExtra : nlohmann::json::object();
    if (out.contains("extra") && out["extra"].is_object()) {
        for (const auto& [k, v] : out["extra"].items()) extra[k] = v;
    }
    if (out.contains("source") && out["source"].is_object()) {
        auto src = out["source"];
        if (!src.contains("type")) src["type"] = "framedag";
        extra["framedag"] = src;
        out["protocol"] = "framedag";
        out["extra"] = extra;
    } else if (out.value("protocol", "") == "framedag" && extra.contains("framedag")) {
        out["extra"] = extra;
    }
    return out;
}

struct FrameDagHttpUrl {
    bool valid = false;
    bool tls = false;
    std::string host;
    std::string port;
    std::string target;
};

FrameDagHttpUrl parseFrameDagUrl(const std::string& base, const std::string& path) {
    FrameDagHttpUrl out;
    const auto sep = base.find("://");
    if (sep == std::string::npos) return out;
    const std::string scheme = base.substr(0, sep);
    out.tls = (scheme == "https");
    if (scheme != "http" && scheme != "https") return out;
    std::string rest = base.substr(sep + 3);
    auto slash = rest.find('/');
    std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    auto colon = authority.rfind(':');
    if (colon == std::string::npos) {
        out.host = authority;
        out.port = out.tls ? "443" : "80";
    } else {
        out.host = authority.substr(0, colon);
        out.port = authority.substr(colon + 1);
    }
    if (out.host.empty()) return out;
    out.target = path;
    if (out.target.empty() || out.target.front() != '/') out.target = "/" + out.target;
    out.valid = true;
    return out;
}

} // namespace

bool AuthPrincipal::hasScope(const std::string& scope) const {
    if (!authenticated) return false;
    if (role == "admin") return true;
    for (const auto& s : scopes) {
        if (s == "*" || s == scope) return true;
    }
    return false;
}

ControlPlaneServer::ControlPlaneServer(ControlPlaneConfig cfg)
    : m_cfg(finalizeConfig(std::move(cfg))), m_store(m_cfg.dbPath) {}

ControlPlaneServer::~ControlPlaneServer() {
    stop();
}

bool ControlPlaneServer::start(std::string& errorOut) {
    m_cfg.finalizeDefaults();
    if (!m_cfg.validate(errorOut)) {
        return false;
    }
    std::error_code dirEc;
    for (const auto& dir : {m_cfg.dataDir,
                            (std::filesystem::path(m_cfg.dataDir) / "models").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "snapshots").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "hard_examples").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "datasets").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "training_jobs").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "packs").string(),
                            (std::filesystem::path(m_cfg.dataDir) / "venvs").string(),
                            m_cfg.mediaStorageDir}) {
        std::filesystem::create_directories(dir, dirEc);
        if (dirEc) {
            errorOut = "Failed to create data directory " + dir + ": " + dirEc.message();
            return false;
        }
    }

    if (!m_store.init(m_cfg.adminUser, m_cfg.adminPassword, errorOut, m_cfg.credentialKeyPath)) {
        return false;
    }
    syncEnvPacks();
    loadFramedagRuntimeConfig();
    m_jwtKey = framedag_auth::Ed25519KeyPair::loadOrGenerate(m_cfg.jwtKeyPath);
    if (m_mediaUrlSecret.empty()) m_mediaUrlSecret = framedag_auth::randomHex(24);

    if (!m_cfg.oidcIssuer.empty() || !m_cfg.oidcJwksUri.empty() || !m_cfg.staticJwksJson.empty()) {
        framedag_auth::JwksClient::Options opts;
        opts.oidcIssuer = m_cfg.oidcIssuer;
        opts.jwksUri = m_cfg.oidcJwksUri;
        opts.staticJwksJson = m_cfg.staticJwksJson;
        opts.tlsVerify = m_cfg.oidcTlsVerify;
        m_oidcJwks = std::make_unique<framedag_auth::JwksClient>(opts);
    }

    // Start gRPC control service
    m_grpcImpl = std::make_unique<GrpcControlImpl>(this);
    const std::string grpcAddr = m_cfg.grpcHost + ":" + std::to_string(m_cfg.grpcPort);
    int selectedGrpcPort = 0;
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    builder.SetMaxSendMessageSize(64 * 1024 * 1024);
    builder.AddListeningPort(grpcAddr, grpc::InsecureServerCredentials(), &selectedGrpcPort);
    builder.RegisterService(m_grpcImpl.get());
    m_grpcServer = builder.BuildAndStart();
    if (!m_grpcServer || selectedGrpcPort <= 0) {
        errorOut = "Failed to bind gRPC FrameDAGControlService on " + grpcAddr;
        return false;
    }
    m_boundGrpcPort = static_cast<uint16_t>(selectedGrpcPort);

    // Start HTTP/WS server
    try {
        m_ioc = std::make_unique<net::io_context>();
        auto addr = net::ip::make_address(m_cfg.httpHost);
        tcp::endpoint ep{addr, m_cfg.httpPort};
        m_acceptor = std::make_unique<tcp::acceptor>(*m_ioc);
        m_acceptor->open(ep.protocol());
        m_acceptor->set_option(net::socket_base::reuse_address(true));
        m_acceptor->bind(ep);
        m_acceptor->listen(net::socket_base::max_listen_connections);
        m_boundHttpPort = m_acceptor->local_endpoint().port();
    } catch (const std::exception& e) {
        errorOut = std::string("Failed to bind HTTP server: ") + e.what();
        m_grpcServer->Shutdown();
        m_grpcServer.reset();
        return false;
    }

    // Start native C++20 GB/T 28181 SIP server
    if (m_cfg.gb28181Enabled) {
        Gb28181Config gbCfg;
        gbCfg.bindHost = m_cfg.gb28181Host;
        gbCfg.port = m_cfg.gb28181Port;
        gbCfg.sipId = m_cfg.gb28181SipId;
        gbCfg.realm = m_cfg.gb28181Realm;
        gbCfg.password = m_cfg.gb28181Password;
        gbCfg.keepaliveTimeoutSec = static_cast<int>(m_cfg.gb28181KeepaliveTimeout.count());
        m_gbServer = std::make_unique<Gb28181SipServer>(gbCfg);
        m_gbServer->setRegisterCallback([this](const Gb28181DeviceSession& sess) {
            auto existing = m_store.findDeviceByFingerprint("", "", sess.gbDeviceId, false);
            if (existing) {
                if (!m_store.updateDeviceStatus(existing->value("id", ""), "online",
                                                sess.lastRegisterMs)) {
                    spdlog::warn("Failed to persist GB28181 online status for {}", sess.gbDeviceId);
                }
                if (existing->value("host", "") != sess.remoteIp) {
                    if (!m_store.updateDevice(existing->value("id", ""),
                                              {{"host", sess.remoteIp},
                                               {"port", sess.remotePort}})) {
                        spdlog::warn("Failed to update GB28181 device endpoint for {}",
                                     sess.gbDeviceId);
                    }
                }
            } else if (m_cfg.gb28181AutoAdopt) {
                const std::string devId = "dev_gb_" + framedag_auth::randomHex(4);
                if (!m_store.insertDevice({
                        {"id", devId},
                        {"name", "GB Device " + sess.gbDeviceId},
                        {"protocol", "gb28181"},
                        {"vendor", "GB28181"},
                        {"model", "GB/T 28181"},
                        {"gbDeviceId", sess.gbDeviceId},
                        {"host", sess.remoteIp},
                        {"port", sess.remotePort},
                        {"rtspPort", 0},
                        {"status", "online"},
                        {"activated", true},
                        {"capabilities", {{"gb28181", true}, {"ptz", true}}},
                        {"lastSeenMs", sess.lastRegisterMs},
                    })) {
                    spdlog::warn("Failed to adopt GB28181 device {}", sess.gbDeviceId);
                }
            }
            if (m_gbServer) {
                std::string qerr;
                if (!m_gbServer->queryCatalog(sess.gbDeviceId, qerr)) {
                    spdlog::warn("Failed to query GB28181 catalog for {}: {}", sess.gbDeviceId,
                                 qerr);
                }
            }
        });
        m_gbServer->setCatalogCallback(
            [this](const std::string& gbId, const std::vector<Gb28181Channel>& chs) {
                auto dev = m_store.findDeviceByFingerprint("", "", gbId, false);
                if (!dev) return;
                nlohmann::json arr = nlohmann::json::array();
                int idx = 1;
                for (const auto& c : chs) {
                    arr.push_back({
                        {"channelNo", idx++},
                        {"externalId", c.deviceId},
                        {"name", c.name},
                        {"status", c.status},
                        {"ptzSupported", c.ptzSupported},
                        {"profiles", nlohmann::json::array({{
                            {"profile", "main"},
                            {"token", c.deviceId},
                            {"codec", "h264"},
                            {"width", 1920},
                            {"height", 1080},
                            {"fps", 25},
                            {"uri", "gb28181://" + gbId + "/" + c.deviceId},
                        }})},
                    });
                }
                if (!m_store.replaceDeviceChannels(dev->value("id", ""), arr)) {
                    spdlog::warn("Failed to replace GB28181 channels for {}", gbId);
                }
            });
        m_gbServer->setOfflineCallback([this](const std::string& gbId) {
            auto dev = m_store.findDeviceByFingerprint("", "", gbId, false);
            if (dev) handleDeviceOfflineCascade(dev->value("id", ""), "gb28181_offline");
        });

        std::string gbErr;
        if (!m_gbServer->start(gbErr)) {
            if (!m_cfg.gb28181ExplicitPort && m_cfg.gb28181Port != 0) {
                gbCfg.port = 0;
                m_gbServer = std::make_unique<Gb28181SipServer>(gbCfg);
                if (!m_gbServer->start(gbErr)) {
                    spdlog::warn("GB28181 SIP server disabled: {}", gbErr);
                    m_gbServer.reset();
                }
            } else {
                spdlog::warn("GB28181 SIP server failed to bind: {}", gbErr);
                m_gbServer.reset();
            }
        }
    }

    m_running.store(true);
    m_notifyThread = std::jthread([this](std::stop_token st) { notifyLoop(st); });
    m_clipThread = std::jthread([this](std::stop_token st) { clipLoop(st); });
    m_mediaCleanupThread = std::jthread([this](std::stop_token st) { mediaCleanupLoop(st); });
    m_acceptThread = std::jthread([this](std::stop_token st) { acceptLoop(st); });
    m_policyThread = std::jthread([this](std::stop_token st) { policyLoop(st); });
    m_framedagReconcileThread =
        std::jthread([this](std::stop_token st) { framedagReconcileLoop(st); });
    m_trainThread = std::jthread([this](std::stop_token st) { trainingMonitorLoop(st); });
    m_evalThread = std::jthread([this](std::stop_token st) { evaluationLoop(st); });

    spdlog::info("FrameDAGControlPlane HTTP/WS listening on http://{}:{}", m_cfg.httpHost,
                 m_boundHttpPort);
    spdlog::info("FrameDAGControlPlane gRPC listening on {}:{}", m_cfg.grpcHost, m_boundGrpcPort);
    return true;
}

void ControlPlaneServer::stop() {
    // P0 shutdown ordering: stop accepting new connections, wake/cancel and
    // join policy/notify and all connection worker threads BEFORE stopping and
    // destroying the GB28181 server (callbacks may access it during teardown).
    m_running.exchange(false);

    {
        std::lock_guard<std::mutex> lock(m_notifyMutex);
        m_notifyCv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(m_stopMutex);
        m_stopCv.notify_all();
    }
    {
        std::lock_guard<std::mutex> lock(m_eventSubsMutex);
        for (auto& sub : m_eventSubscribers) {
            {
                std::lock_guard<std::mutex> sl(sub->mutex);
                sub->closed = true;
            }
            sub->cv.notify_all();
        }
    }

    if (m_acceptThread.joinable()) m_acceptThread.request_stop();
    if (m_policyThread.joinable()) m_policyThread.request_stop();
    if (m_framedagReconcileThread.joinable()) m_framedagReconcileThread.request_stop();
    m_framedagReconcileCv.notify_all();
    if (m_notifyThread.joinable()) m_notifyThread.request_stop();
    if (m_clipThread.joinable()) m_clipThread.request_stop();
    if (m_mediaCleanupThread.joinable()) m_mediaCleanupThread.request_stop();
    if (m_trainThread.joinable()) m_trainThread.request_stop();
    m_trainCv.notify_all();
    if (m_evalThread.joinable()) m_evalThread.request_stop();
    m_evalCv.notify_all();

    // Unblock the synchronous accept() call by connecting to ourselves.
    if (m_acceptor && m_boundHttpPort > 0) {
        try {
            net::io_context wakeIoc;
            tcp::socket wakeSock(wakeIoc);
            boost::system::error_code ec;
            const std::string wakeIp =
                (m_cfg.httpHost == "0.0.0.0" || m_cfg.httpHost.empty()) ? "127.0.0.1"
                                                                         : m_cfg.httpHost;
            wakeSock.connect(tcp::endpoint(net::ip::make_address(wakeIp), m_boundHttpPort), ec);
            wakeSock.close(ec);
        } catch (...) {
        }
    }
    if (m_acceptThread.joinable()) {
        m_acceptThread.join();
    }
    if (m_acceptor) {
        boost::system::error_code ec;
        m_acceptor->close(ec);
    }

    // Join policy/notify threads before touching shared resources.
    if (m_policyThread.joinable()) {
        m_policyThread.join();
    }
    if (m_framedagReconcileThread.joinable()) {
        m_framedagReconcileThread.join();
    }
    if (m_notifyThread.joinable()) {
        m_notifyThread.join();
    }
    if (m_clipThread.joinable()) {
        m_clipThread.join();
    }
    if (m_mediaCleanupThread.joinable()) {
        m_mediaCleanupThread.join();
    }
    if (m_trainThread.joinable()) {
        m_trainThread.join();
    }
    if (m_evalThread.joinable()) {
        m_evalThread.join();
    }

    // Cancel any gRPC server-streaming calls held by WebSocket workers.
    {
        std::lock_guard<std::mutex> lock(m_streamRpcMutex);
        for (auto* ctx : m_streamRpcContexts) {
            if (ctx) ctx->TryCancel();
        }
        m_streamRpcContexts.clear();
    }

    // Join all connection workers before destroying the GB28181 server.
    {
        std::vector<ConnectionWorker> workers;
        {
            std::scoped_lock lock(m_connMutex);
            workers.swap(m_connWorkers);
        }
        for (auto& worker : workers) {
            if (worker.thread.joinable()) {
                worker.thread.join();
            }
        }
    }

    // Safe now: all workers/callbacks have been joined.
    if (m_gbServer) {
        m_gbServer->stop();
        m_gbServer.reset();
    }
    if (m_grpcServer) {
        m_grpcServer->Shutdown();
        m_grpcServer.reset();
    }
    m_grpcImpl.reset();
    m_acceptor.reset();
    m_ioc.reset();
}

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

namespace {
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
} // namespace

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

void ControlPlaneServer::fillStreamConfigProto(const nlohmann::json& s,
                                               framedag::worker::StreamConfigRequest* out) {
    if (!out) return;
    out->set_stream_id(s.value("id", ""));
    out->set_protocol(s.value("protocol", "test_pattern"));
    out->set_uri(s.value("uri", ""));
    out->set_auth_json(m_store.getEffectiveStreamAuth(s).dump());
    out->set_ingest_mode(s.value("ingestMode", "pull"));
    out->set_lifecycle_mode(s.value("lifecycleMode", "on_demand"));
    out->set_idle_timeout_sec(s.value("idleTimeoutSec", 30));
    out->set_pre_roll_sec(s.value("preRollSec", 0));
    out->set_reconnect_json(s.value("reconnect", nlohmann::json::object()).dump());
    out->set_extra_json(s.value("extra", nlohmann::json::object()).dump());
}

void ControlPlaneServer::fillDeploymentInputsProto(const nlohmann::json& source,
                                                   framedag::worker::DeployRequest* dreq) {
    if (!dreq) return;
    const auto defs = extractDeploymentInputs(source);
    if (defs.empty()) return;
    dreq->set_stream_id(defs.front().second);
    for (size_t i = 0; i < defs.size(); ++i) {
        const auto& [name, sid] = defs[i];
        auto* inp = dreq->add_inputs();
        inp->set_input_name(name);
        inp->set_stream_id(sid);
        auto s = m_store.findStream(sid, true);
        if (s && s->value("protocol", "") != "framedag") {
            fillStreamConfigProto(*s, inp->mutable_stream_config());
            inp->mutable_stream_config()->set_stream_id(sid);
            if (i == 0) {
                fillStreamConfigProto(*s, dreq->mutable_stream_config());
                dreq->mutable_stream_config()->set_stream_id(sid);
            }
        }
    }
}

bool ControlPlaneServer::startStreamInternal(const nlohmann::json& streamDoc,
                                             std::string& errorOut) {
    const std::string sid = streamDoc.value("id", "");
    const std::string proto = streamDoc.value("protocol", "");
    const std::string workerId = resolveWorkerId(streamDoc.value("workerId", ""));
    auto waddr = resolveWorkerAddress(workerId);
    if (proto == "framedag") {
        return startFramedagStream(streamDoc, workerId, errorOut);
    }
    if (waddr.empty()) {
        errorOut = "no_worker_available";
        return false;
    }
    auto stub = getWorkerStub(waddr);

    if (proto == "gb28181") {
        if (!m_gbServer) {
            errorOut = "gb28181_server_disabled";
            return false;
        }
        const std::string devId = streamDoc.value("deviceId", "");
        auto dev = m_store.findDevice(devId, false);
        const std::string gbDevId = dev ? dev->value("gbDeviceId", "") : "";
        std::string chExt;
        if (auto ch = m_store.findDeviceChannel(devId, streamDoc.value("channelId", ""))) {
            chExt = ch->value("externalId", "");
        }
        if (gbDevId.empty()) {
            errorOut = "gb28181_device_missing";
            return false;
        }
        const uint32_t ssrc = static_cast<uint32_t>(
            std::chrono::steady_clock::now().time_since_epoch().count() & 0x0FFFFFFF);
        grpc::ClientContext rctx;
        setRpcDeadline(rctx, std::chrono::seconds(5));
        framedag::worker::Gb28181ReceiverRequest rreq;
        rreq.set_stream_id(sid);
        rreq.set_bind_ip("127.0.0.1");
        rreq.set_ssrc(ssrc);
        framedag::worker::Gb28181ReceiverReply rrep;
        auto rst = stub->OpenGb28181Receiver(&rctx, rreq, &rrep);
        if (!rst.ok() || !rrep.ok()) {
            errorOut = rst.ok() ? rrep.error() : rst.error_message();
            return false;
        }
        std::string callId;
        if (!m_gbServer->sendInvite(gbDevId, chExt, rrep.listen_ip(),
                                    static_cast<uint16_t>(rrep.listen_port()), ssrc, false,
                                    callId, errorOut)) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(m_gbMutex);
            m_streamGbCallIds[sid] = callId;
        }
        if (!m_store.updateStreamStatus(sid, "connecting", 0, 0, 0, 0, "mpeg-ps", "", 0)) {
            spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
        }
        return true;
    }

    grpc::ClientContext ctx;
    setRpcDeadline(ctx, std::chrono::seconds(5));
    framedag::worker::StreamConfigRequest sreq;
    fillStreamConfigProto(streamDoc, &sreq);
    framedag::common::StatusReply rep;
    auto st = stub->StartStream(&ctx, sreq, &rep);
    if (!st.ok() || !rep.ok()) {
        errorOut = st.ok() ? rep.message() : st.error_message();
        return false;
    }
    if (!m_store.updateStreamStatus(sid, "connecting", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    return true;
}

bool ControlPlaneServer::stopStreamInternal(const std::string& streamId, std::string& errorOut) {
    auto s = m_store.findStream(streamId, true);
    if (!s) {
        errorOut = "not_found";
        return false;
    }
    if (s->value("protocol", "") == "framedag") {
        return stopFramedagStream(*s, errorOut);
    }
    {
        std::string callId;
        {
            std::lock_guard<std::mutex> lock(m_gbMutex);
            if (auto it = m_streamGbCallIds.find(streamId); it != m_streamGbCallIds.end()) {
                callId = it->second;
                m_streamGbCallIds.erase(it);
            }
        }
        if (!callId.empty() && m_gbServer) {
            std::string berr;
            m_gbServer->sendBye(callId, berr);
        }
    }
    auto waddr = resolveWorkerAddress(s->value("workerId", ""));
    if (!waddr.empty()) {
        auto stub = getWorkerStub(waddr);
        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::seconds(3));
        framedag::worker::StreamIdRequest sr;
        sr.set_stream_id(streamId);
        framedag::common::StatusReply rep;
        stub->StopStream(&ctx, sr, &rep);
    }
    if (!m_store.updateStreamStatus(streamId, "stopped", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    return true;
}

nlohmann::json ControlPlaneServer::annotateDiscoveredDevice(const nlohmann::json& dev) {
    nlohmann::json out = dev;
    const std::string mac = dev.value("macAddress", "");
    const std::string sn = dev.value("serialNumber", "");
    const std::string gbId = dev.value("gbDeviceId", "");
    auto existing = m_store.findDeviceByFingerprint(mac, sn, gbId, false);
    if (existing) {
        const std::string curHost = existing->value("host", "");
        const std::string foundHost = dev.value("host", "");
        out["matchedDeviceId"] = existing->value("id", "");
        out["matchedDeviceName"] = existing->value("name", "");
        out["previousHost"] = curHost;
        if (!foundHost.empty() && !curHost.empty() && foundHost != curHost) {
            out["matchStatus"] = "ip_changed";
        } else {
            out["matchStatus"] = "adopted";
        }
    } else if (!dev.value("activated", true)) {
        out["matchStatus"] = "unactivated";
    } else {
        out["matchStatus"] = "new";
    }
    return out;
}

void ControlPlaneServer::handleDeviceOfflineCascade(const std::string& deviceId,
                                                    const std::string& reason) {
    if (!m_store.updateDeviceStatus(deviceId, "offline", 0, reason)) {
        spdlog::warn("Persistence operation failed: {}", "updateDeviceStatus");
    }
    auto streams = m_store.listStreamsByDevice(deviceId, false);
    auto deps = m_store.listDeployments();
    for (const auto& s : streams) {
        const std::string sid = s.value("id", "");
        if (!m_store.updateStreamStatus(sid, "offline", 0, 0, 0, 0, "", reason, 0)) {
            spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
        }
        for (const auto& d : deps) {
            if (d.value("status", "") != "running") continue;
            const auto depInputs = extractDeploymentInputs(d);
            bool usesStream = false;
            for (const auto& [_, depSid] : depInputs) {
                if (depSid == sid) {
                    usesStream = true;
                    break;
                }
            }
            if (usesStream) reconcileDeployment(d, true);
        }
    }
}

void ControlPlaneServer::reconcileDeployment(const nlohmann::json& dep, bool forcePush) {
    if (dep.value("status", "") != "running") return;
    const std::string depId = dep.value("id", "");
    const std::string polId = dep.value("policyId", "");
    nlohmann::json pol = nlohmann::json::object();
    if (!polId.empty()) {
        if (auto p = m_store.findPolicy(polId)) pol = *p;
    }

    bool streamOnline = true;
    for (const auto& [_, sid] : extractDeploymentInputs(dep)) {
        if (sid.empty()) continue;
        if (auto s = m_store.findStream(sid, false)) {
            const std::string st = s->value("status", "idle");
            if (st == "offline" || st == "error") {
                streamOnline = false;
                break;
            }
        }
    }

    const auto eval = m_policyEngine.evaluate(
        depId, pol, streamOnline, dep.value("manualOverride", nlohmann::json::object()), nowMs());
    const std::string prevState = dep.value("activationState", "");
    const std::string prevReason = dep.value("activationReason", "");

    if (!forcePush && eval.activationState == prevState && eval.reason == prevReason &&
        !eval.flushPreRoll) {
        return;
    }

    if (!m_store.updateDeploymentActivation(depId, eval.activationState, eval.reason)) {
        spdlog::warn("Persistence operation failed: {}", "updateDeploymentActivation");
    }
    const std::string waddr = resolveWorkerAddress(dep.value("workerId", ""));
    if (waddr.empty()) return;

    auto stub = getWorkerStub(waddr);
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    framedag::worker::ActivationUpdateRequest req;
    req.set_deployment_id(depId);
    req.set_active(eval.active);
    req.set_target_fps(eval.targetFps);
    req.set_alert_enabled(eval.alertEnabled);
    req.set_activation_state(eval.activationState);
    req.set_reason(eval.reason);
    req.set_flush_pre_roll(eval.flushPreRoll);
    req.set_motion_config_json(eval.motionConfig.dump());
    framedag::common::StatusReply rep;
    stub->SetDeploymentActivation(&ctx, req, &rep);
}

namespace {
bool findLastClassification(const nlohmann::json& j, std::string& label, double& score) {
    bool found = false;
    if (j.is_object()) {
        if (j.contains("class_id") && j.contains("label") && j["label"].is_string()) {
            label = j["label"].get<std::string>();
            score = j.value("score", j.value("confidence", 0.0));
            found = true;
        }
        for (const auto& [_, v] : j.items()) {
            if (findLastClassification(v, label, score)) found = true;
        }
    } else if (j.is_array()) {
        for (const auto& v : j) {
            if (findLastClassification(v, label, score)) found = true;
        }
    }
    return found;
}
} // namespace

void ControlPlaneServer::runEvaluation(const std::string& evalId) {
    auto evOpt = m_store.findEvaluation(evalId);
    if (!evOpt) return;
    auto ev = *evOpt;
    auto finishFail = [&](const std::string& error) {
        ev["status"] = "failed";
        ev["error"] = error;
        ev["finishedAt"] = nowMs();
        ev["updatedAt"] = ev["finishedAt"];
        m_store.upsertEvaluation(ev);
        std::lock_guard<std::mutex> lock(m_evalMutex);
        m_evalCancelRequested.erase(evalId);
        (void)m_store.appendAuditLog("system", "system", "evaluation.failed", evalId, "error",
                                     error);
    };
    const int64_t startedAt = nowMs();
    ev["status"] = "running";
    ev["startedAt"] = startedAt;
    ev["updatedAt"] = startedAt;
    m_store.upsertEvaluation(ev);
    auto cancelRequested = [&]() {
        std::lock_guard<std::mutex> lock(m_evalMutex);
        return m_evalCancelRequested.count(evalId) > 0;
    };
    try {
        auto dsVersion = m_store.findDatasetVersion(ev.value("datasetVersionId", ""), true);
        if (!dsVersion) return finishFail("dataset_version_not_found");
        auto p = m_store.pickActiveWorker();
        if (!p) return finishFail("no_worker_available");
        const std::string pipelineId = ev.value("pipelineId", "");
        const std::string versionId = ev.value("pipelineVersionId", "");
        nlohmann::json dag;
        if (!versionId.empty()) {
            auto pv = m_store.findPipelineVersion(pipelineId, versionId);
            if (!pv) return finishFail("pipeline_version_not_found");
            dag = (*pv)["dag"];
        } else {
            auto pipe = m_store.findPipeline(pipelineId);
            if (!pipe) return finishFail("pipeline_not_found");
            dag = (*pipe)["dag"];
        }
        const std::string dagJson =
            prepareDagForExecution(dag, m_store, p ? &(*p) : nullptr,
                                   dag.value("executionProfile", std::string("auto_best")))
                .dump();
        const auto labelsJson = dsVersion->value("labels", nlohmann::json::array());
        std::vector<std::string> labels;
        for (const auto& l : labelsJson) {
            if (l.is_string()) labels.push_back(l.get<std::string>());
        }
        const auto dsSamples = dsVersion->value("samples", nlohmann::json::array());
        const size_t total = dsSamples.is_array() ? dsSamples.size() : 0;
        auto stub = getWorkerStub(p->host + ":" + std::to_string(p->grpcPort));
        std::unordered_map<std::string, std::string> modelPaths = collectModelPaths();
        std::unordered_map<std::string, std::unordered_map<std::string, int>> confusion;
        nlohmann::json sampleResults = nlohmann::json::array();
        int correctCount = 0;
        int errorCount = 0;
        const int64_t loopStart = nowMs();
        bool cancelled = false;
        size_t processed = 0;
        auto updateProgress = [&](size_t done) {
            ev["progress"] = {{"processed", done}, {"total", total}};
            ev["updatedAt"] = nowMs();
            m_store.upsertEvaluation(ev);
        };
        for (const auto& sample : dsSamples) {
            if (cancelRequested()) {
                cancelled = true;
                break;
            }
            const std::string sampleId = sample.value("id", "");
            const std::string gt = sample.value("label", "");
            const std::string imagePath = sample.value("imagePath", "");
            const int64_t t0 = nowMs();
            std::string prediction;
            double confidence = 0.0;
            std::string sampleErr;
            const std::string bytes = readFileBytes(imagePath);
            if (bytes.empty()) {
                sampleErr = "image_not_found";
            } else {
                grpc::ClientContext ctx;
                setRpcDeadline(ctx, std::chrono::seconds(30));
                framedag::worker::DebugFrameRequest dreq;
                dreq.set_pipeline_json(dagJson);
                dreq.set_image_bytes(bytes.data(), bytes.size());
                for (const auto& [mid, mp] : modelPaths) {
                    (*dreq.mutable_model_paths())[mid] = mp;
                }
                framedag::worker::DebugFrameReply drep;
                auto st = stub->DebugSingleFrame(&ctx, dreq, &drep);
                if (!st.ok()) {
                    sampleErr = "worker_rpc_failed: " + st.error_message();
                } else if (!drep.ok()) {
                    sampleErr = drep.error().empty() ? "debug_frame_failed" : drep.error();
                } else {
                    auto fin = parseJsonSafe(drep.final_annotations_json(),
                                             nlohmann::json::object());
                    findLastClassification(fin, prediction, confidence);
                }
            }
            const bool correct = !sampleErr.empty() ? false : (!prediction.empty() && prediction == gt);
            if (!sampleErr.empty()) ++errorCount;
            if (correct) ++correctCount;
            confusion[gt][prediction.empty() ? "__unknown__" : prediction]++;
            sampleResults.push_back({
                {"sampleId", sampleId},
                {"label", gt},
                {"prediction", prediction},
                {"confidence", confidence},
                {"correct", correct},
                {"error", sampleErr},
                {"durationMs", nowMs() - t0},
                {"imagePath", imagePath},
            });
            processed++;
            if (processed == total || processed % 1 == 0) updateProgress(processed);
        }
        if (cancelled) {
            ev["status"] = "cancelled";
            ev["error"] = "cancelled";
            ev["samples"] = std::move(sampleResults);
            ev["finishedAt"] = nowMs();
            ev["updatedAt"] = ev["finishedAt"];
            ev["metrics"] = {{"total", total}, {"processed", processed}, {"correct", correctCount},
                             {"accuracy", processed > 0 ? static_cast<double>(correctCount) /
                                                              static_cast<double>(processed)
                                                        : 0.0},
                             {"errors", errorCount}};
            m_store.upsertEvaluation(ev);
            {
                std::lock_guard<std::mutex> lock(m_evalMutex);
                m_evalCancelRequested.erase(evalId);
            }
            return;
        }
        nlohmann::json matrix = nlohmann::json::array();
        nlohmann::json perClass = nlohmann::json::object();
        for (const auto& gt : labels) {
            nlohmann::json row = nlohmann::json::array();
            for (const auto& pred : labels) {
                int cnt = 0;
                auto it = confusion.find(gt);
                if (it != confusion.end()) {
                    auto pit = it->second.find(pred);
                    if (pit != it->second.end()) cnt = pit->second;
                }
                row.push_back(cnt);
            }
            int support = 0;
            auto git = confusion.find(gt);
            if (git != confusion.end()) {
                for (const auto& [_, cnt] : git->second) {
                    (void)_;
                    support += cnt;
                }
            }
            matrix.push_back(std::move(row));
            int tp = 0;
            auto it = confusion.find(gt);
            if (it != confusion.end()) {
                auto pit = it->second.find(gt);
                if (pit != it->second.end()) tp = pit->second;
            }
            int predicted = 0;
            for (const auto& other : labels) {
                auto oit = confusion.find(other);
                if (oit != confusion.end()) {
                    auto pit = oit->second.find(gt);
                    if (pit != oit->second.end()) predicted += pit->second;
                }
            }
            const double precision = predicted > 0 ? static_cast<double>(tp) / predicted : 0.0;
            const double recall = support > 0 ? static_cast<double>(tp) / support : 0.0;
            const double f1 = (precision + recall) > 0.0
                                  ? 2.0 * precision * recall / (precision + recall)
                                  : 0.0;
            perClass[gt] = {{"precision", precision},
                            {"recall", recall},
                            {"f1", f1},
                            {"support", support},
                            {"predicted", predicted}};
        }
        const int64_t durationMs = nowMs() - loopStart;
        ev["status"] = "succeeded";
        ev["error"] = "";
        ev["samples"] = std::move(sampleResults);
        ev["sampleCount"] = total;
        ev["progress"] = {{"processed", processed}, {"total", total}};
        ev["confusionMatrix"] = {{"labels", labels}, {"matrix", matrix}};
        ev["perClass"] = perClass;
        ev["metrics"] = {
            {"accuracy", processed > 0 ? static_cast<double>(correctCount) / processed : 0.0},
            {"total", total},
            {"processed", processed},
            {"correct", correctCount},
            {"errors", errorCount},
            {"durationMs", durationMs},
            {"avgDurationMs", processed > 0 ? static_cast<double>(durationMs) / processed : 0.0},
        };
        ev["finishedAt"] = nowMs();
        ev["updatedAt"] = ev["finishedAt"];
        m_store.upsertEvaluation(ev);
        std::lock_guard<std::mutex> lock(m_evalMutex);
        m_evalCancelRequested.erase(evalId);
        (void)m_store.appendAuditLog("system", "system", "evaluation.complete", evalId, "ok");
    } catch (const std::exception& ex) {
        finishFail(std::string("evaluation exception: ") + ex.what());
    } catch (...) {
        finishFail("evaluation exception");
    }
}

void ControlPlaneServer::evaluationLoop(std::stop_token st) {
    while (!st.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(m_evalMutex);
            m_evalCv.wait_for(lock, std::chrono::milliseconds(150),
                              [&] { return st.stop_requested(); });
        }
        if (st.stop_requested()) break;
        std::string nextId;
        auto evals = m_store.listEvaluations();
        for (auto it = evals.rbegin(); it != evals.rend(); ++it) {
            if ((*it).value("status", "") == "queued") {
                nextId = (*it).value("id", "");
                break;
            }
        }
        if (!nextId.empty()) runEvaluation(nextId);
    }
}

void ControlPlaneServer::policyLoop(std::stop_token stopToken) {
    while (m_running.load(std::memory_order_acquire) && !stopToken.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(m_stopMutex);
            m_stopCv.wait_for(lock, std::chrono::seconds(1), [&] {
                return !m_running.load(std::memory_order_acquire) || stopToken.stop_requested();
            });
        }
        if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) break;
        try {
            auto deps = m_store.listDeployments();
            for (const auto& d : deps) {
                if (d.value("status", "") == "running") {
                    reconcileDeployment(d, false);
                }
            }
        } catch (const std::exception& e) {
            spdlog::warn("Policy loop iteration failed: {}", e.what());
        }
    }
}

void ControlPlaneServer::acceptLoop(std::stop_token stopToken) {
    constexpr size_t kMaxConnections = 512;
    while (m_running.load(std::memory_order_acquire) && !stopToken.stop_requested()) {
        tcp::socket socket(*m_ioc);
        boost::system::error_code ec;
        m_acceptor->accept(socket, ec);
        if (ec) {
            if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) break;
            continue;
        }
        if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) {
            socket.close(ec);
            break;
        }
        // Bound blocking request reads so stop() cannot wait indefinitely on idle clients.
        timeval readTimeout{15, 0};
        ::setsockopt(socket.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &readTimeout,
                     sizeof(readTimeout));

        auto done = std::make_shared<std::atomic<bool>>(false);
        std::vector<std::jthread> finished;
        {
            std::scoped_lock lock(m_connMutex);
            for (auto it = m_connWorkers.begin(); it != m_connWorkers.end();) {
                if (it->done && it->done->load(std::memory_order_acquire)) {
                    finished.push_back(std::move(it->thread));
                    it = m_connWorkers.erase(it);
                } else {
                    ++it;
                }
            }
            if (m_connWorkers.size() >= kMaxConnections) {
                spdlog::warn("Connection limit reached ({}); rejecting new HTTP connection",
                             kMaxConnections);
                socket.close(ec);
                continue;
            }
            ConnectionWorker worker;
            worker.done = done;
            worker.thread = std::jthread(
                [this, s = std::move(socket), done](std::stop_token) mutable {
                    handleConnection(std::move(s));
                    done->store(true, std::memory_order_release);
                });
            m_connWorkers.push_back(std::move(worker));
        }
        // jthread destructors join finished worker threads outside the lock.
    }
}

std::shared_ptr<framedag::worker::FrameDAGWorkerService::Stub> ControlPlaneServer::getWorkerStub(
    const std::string& address) {
    std::lock_guard<std::mutex> lock(m_stubMutex);
    auto it = m_workerStubs.find(address);
    if (it != m_workerStubs.end()) return it->second;
    constexpr size_t kMaxCachedStubs = 128;
    while (m_workerStubs.size() >= kMaxCachedStubs && !m_workerStubOrder.empty()) {
        std::string victim = std::move(m_workerStubOrder.front());
        m_workerStubOrder.pop_front();
        m_workerStubs.erase(victim);
    }
    grpc::ChannelArguments args;
    args.SetMaxReceiveMessageSize(64 * 1024 * 1024);
    args.SetMaxSendMessageSize(64 * 1024 * 1024);
    auto ch = grpc::CreateCustomChannel(address, grpc::InsecureChannelCredentials(), args);
    auto stub = framedag::worker::FrameDAGWorkerService::NewStub(ch);
    std::shared_ptr<framedag::worker::FrameDAGWorkerService::Stub> sp(std::move(stub));
    m_workerStubs[address] = sp;
    m_workerStubOrder.push_back(address);
    return sp;
}

bool ControlPlaneServer::resolveDeploymentWorkerId(
    const nlohmann::json& request,
    const std::vector<std::pair<std::string, std::string>>& inputDefs,
    std::string& workerIdOut,
    std::string& errorOut) {
    const std::string explicitWorker = request.value("workerId", "");
    std::set<std::string> boundWorkers;
    for (const auto& [_, sid] : inputDefs) {
        auto s = m_store.findStream(sid, false);
        if (!s) continue;
        const std::string sw = s->value("workerId", "");
        if (!sw.empty()) boundWorkers.insert(sw);
    }
    if (boundWorkers.size() > 1) {
        std::string list;
        for (const auto& w : boundWorkers) {
            if (!list.empty()) list += ", ";
            list += w;
        }
        errorOut = "mixed_worker_inputs: all input streams must be hosted by the same worker (" +
                   list + ")";
        return false;
    }
    std::string target = explicitWorker;
    if (target.empty() && !boundWorkers.empty()) target = *boundWorkers.begin();
    if (!target.empty() && !boundWorkers.empty() && *boundWorkers.begin() != target) {
        errorOut = "mixed_worker_inputs: deployment worker " + target +
                   " does not match input stream worker " + *boundWorkers.begin();
        return false;
    }
    if (target.empty()) {
        if (auto w = m_store.pickActiveWorker()) target = w->id;
    }
    if (target.empty() || !m_store.findWorker(target)) {
        errorOut = "no_worker_available";
        return false;
    }
    workerIdOut = target;
    return true;
}

std::string ControlPlaneServer::resolveWorkerId(const std::string& requestedWorkerId) {
    if (!requestedWorkerId.empty()) {
        if (auto w = m_store.findWorker(requestedWorkerId)) return w->id;
    }
    if (auto w = m_store.pickActiveWorker()) return w->id;
    return {};
}

nlohmann::json ControlPlaneServer::framedagRequest(const std::string& method,
                                                   const std::string& path,
                                                   const nlohmann::json& body,
                                                   int& statusOut,
                                                   std::string& errorOut) const {
    return framedagRequestWithConfig(framedagConfigSnapshot(), method, path, body,
                                     statusOut, errorOut, true);
}

nlohmann::json ControlPlaneServer::framedagRequestWithConfig(
    const FramedagRuntimeConfig& cfg,
    const std::string& method,
    const std::string& path,
    const nlohmann::json& body,
    int& statusOut,
    std::string& errorOut,
    bool recordStatus) const {
    statusOut = 0;
    errorOut.clear();
    const auto failStatus = [&](bool reachable, const std::string& err) {
        if (recordStatus) setFramedagStatus(reachable, err);
    };
    const auto url = parseFrameDagUrl(cfg.managementUrl, path);
    if (!url.valid) {
        errorOut = cfg.managementUrl.empty()
                       ? "framedag management url not configured"
                       : "invalid framedag management url: " + cfg.managementUrl;
        failStatus(false, errorOut);
        return nlohmann::json::object();
    }
    try {
        net::io_context ioc;
        tcp::resolver resolver(ioc);
        auto endpoints = resolver.resolve(url.host, url.port);
        http::verb verb = http::verb::get;
        if (method == "POST") verb = http::verb::post;
        else if (method == "DELETE") verb = http::verb::delete_;
        else if (method == "PUT") verb = http::verb::put;
        const auto timeout = std::chrono::milliseconds(
            std::clamp(cfg.requestTimeoutMs > 0 ? cfg.requestTimeoutMs : 10000, 500, 120000));
        http::request<http::string_body> req{verb, url.target, 11};
        req.set(http::field::host, url.host + ":" + url.port);
        req.set(http::field::accept, "application/json");
        if (!cfg.apiKey.empty()) {
            req.set(http::field::authorization, "Bearer " + cfg.apiKey);
        }
        if (verb != http::verb::get && verb != http::verb::delete_) {
            req.set(http::field::content_type, "application/json");
            req.body() = body.is_null() ? "{}" : body.dump();
            req.prepare_payload();
        }
        http::response<http::string_body> res;
        if (!url.tls) {
            beast::tcp_stream stream(ioc);
            stream.expires_after(timeout);
            stream.connect(endpoints);
            http::write(stream, req);
            beast::flat_buffer buf;
            stream.expires_after(timeout);
            http::read(stream, buf, res);
            boost::system::error_code ec;
            stream.socket().shutdown(tcp::socket::shutdown_both, ec);
        } else {
            boost::asio::ssl::context ctx(boost::asio::ssl::context::tls_client);
            ctx.set_default_verify_paths();
            beast::ssl_stream<beast::tcp_stream> stream(ioc, ctx);
            stream.set_verify_mode(boost::asio::ssl::verify_peer);
            stream.set_verify_callback(boost::asio::ssl::host_name_verification(url.host));
            if (!SSL_set_tlsext_host_name(stream.native_handle(), url.host.c_str())) {
                errorOut = "failed to set TLS SNI";
                failStatus(false, errorOut);
                return nlohmann::json::object();
            }
            beast::get_lowest_layer(stream).expires_after(timeout);
            beast::get_lowest_layer(stream).connect(endpoints);
            stream.handshake(boost::asio::ssl::stream_base::client);
            http::write(stream, req);
            beast::flat_buffer buf;
            beast::get_lowest_layer(stream).expires_after(timeout);
            http::read(stream, buf, res);
            boost::system::error_code ec;
            stream.shutdown(ec);
        }
        statusOut = static_cast<int>(res.result_int());
        auto parsed = nlohmann::json::parse(res.body(), nullptr, false);
        if (parsed.is_discarded()) {
            if (statusOut < 200 || statusOut >= 300) {
                errorOut = "framedag management HTTP " + std::to_string(statusOut) +
                           ": " + res.body();
                failStatus(true, errorOut);
            } else {
                failStatus(true, "");
            }
            return nlohmann::json{{"raw", res.body()}};
        }
        if (statusOut < 200 || statusOut >= 300) {
            errorOut = "framedag management HTTP " + std::to_string(statusOut) + ": " +
                       parsed.dump();
            failStatus(true, errorOut);
        } else {
            std::string version;
            if (parsed.is_object() && parsed.contains("version") && parsed["version"].is_string()) {
                version = parsed["version"].get<std::string>();
            }
            failStatus(true, "");
            if (!version.empty()) {
                std::lock_guard<std::mutex> lock(m_framedagStatusMutex);
                m_framedagStatus.version = version;
            }
        }
        return parsed;
    } catch (const std::exception& e) {
        errorOut = std::string("framedag management request failed: ") + e.what();
        failStatus(false, errorOut);
        return nlohmann::json::object();
    }
}

ControlPlaneServer::FramedagRuntimeConfig
ControlPlaneServer::framedagConfigSnapshot() const {
    std::lock_guard<std::mutex> lock(m_framedagConfigMutex);
    return m_framedagConfig;
}

ControlPlaneServer::FramedagConnectionStatus
ControlPlaneServer::framedagStatusSnapshot() const {
    std::lock_guard<std::mutex> lock(m_framedagStatusMutex);
    return m_framedagStatus;
}

void ControlPlaneServer::setFramedagStatus(bool reachable, const std::string& errorOut,
                                           const std::string& version) const {
    std::lock_guard<std::mutex> lock(m_framedagStatusMutex);
    m_framedagStatus.reachable = reachable;
    m_framedagStatus.lastCheckAtMs = nowMs();
    m_framedagStatus.lastError = errorOut;
    if (!version.empty()) m_framedagStatus.version = version;
}

nlohmann::json ControlPlaneServer::framedagConfigJson() const {
    const auto cfg = framedagConfigSnapshot();
    const auto status = framedagStatusSnapshot();
    return {
        {"enabled", cfg.enabled},
        {"managementUrl", cfg.managementUrl},
        {"hasApiKey", !cfg.apiKey.empty()},
        {"apiKeyUpdatedAtMs", cfg.apiKeyUpdatedAtMs},
        {"requestTimeoutMs", cfg.requestTimeoutMs},
        {"updatedAtMs", cfg.updatedAtMs},
        {"updatedBy", cfg.updatedBy},
        {"status",
         {{"reachable", status.reachable},
          {"lastCheckAtMs", status.lastCheckAtMs},
          {"lastError", status.lastError},
          {"version", status.version}}},
    };
}

bool ControlPlaneServer::ensureFramedagConfigured(std::string& errorOut) const {
    const auto cfg = framedagConfigSnapshot();
    if (!cfg.enabled) {
        errorOut = "framedag integration is disabled";
        return false;
    }
    if (cfg.managementUrl.empty()) {
        errorOut = "framedag management url is not configured";
        return false;
    }
    return true;
}

nlohmann::json ControlPlaneServer::probeFramedagConnection(const FramedagRuntimeConfig& cfg,
                                                           std::string& errorOut,
                                                           bool recordStatus) {
    errorOut.clear();
    if (cfg.managementUrl.empty()) {
        errorOut = "framedag management url is required";
        return {{"ok", false}, {"error", "management_url_required"}, {"detail", errorOut}};
    }
    FramedagRuntimeConfig probeCfg = cfg;
    probeCfg.requestTimeoutMs = std::min(probeCfg.requestTimeoutMs > 0
                                             ? probeCfg.requestTimeoutMs
                                             : 5000,
                                         5000);
    int status = 0;
    std::string err;
    auto health = framedagRequestWithConfig(probeCfg, "GET", "/health",
                                            nlohmann::json::object(), status, err, false);
    if (status < 200 || status >= 300) {
        if (recordStatus) setFramedagStatus(false, err);
        errorOut = err.empty() ? "framedag health check failed" : err;
        return {{"ok", false}, {"error", "framedag_unavailable"}, {"detail", errorOut}};
    }
    auto sessions = framedagRequestWithConfig(probeCfg, "GET",
                                              "/v1/sessions?page=1&per_page=1",
                                              nlohmann::json::object(), status, err, false);
    if (status == 401 || status == 403) {
        if (recordStatus) setFramedagStatus(true, err);
        errorOut = err;
        return {{"ok", false}, {"error", "framedag_auth_failed"}, {"detail", errorOut}};
    }
    if (status < 200 || status >= 300) {
        if (recordStatus) setFramedagStatus(true, err);
        errorOut = err.empty() ? "framedag sessions check failed" : err;
        return {{"ok", false}, {"error", "framedag_unavailable"}, {"detail", errorOut}};
    }
    std::string version;
    if (health.is_object() && health.contains("version") && health["version"].is_string()) {
        version = health["version"].get<std::string>();
    }
    if (recordStatus) setFramedagStatus(true, "", version);
    return {{"ok", true},
            {"error", ""},
            {"detail", "reachable"},
            {"sessionsAccessible", true},
            {"version", version}};
}

void ControlPlaneServer::loadFramedagRuntimeConfig() {
    FramedagRuntimeConfig cfg;
    auto row = m_store.getSetting("framedag.integration");
    if (row && row->is_object()) {
        cfg.enabled = row->value("enabled", false);
        cfg.managementUrl = row->value("managementUrl", "");
        cfg.requestTimeoutMs = std::clamp(row->value("requestTimeoutMs", 10000), 500, 120000);
        cfg.updatedAtMs = row->value("updatedAtMs", int64_t{0});
        cfg.updatedBy = row->value("updatedBy", "");
        cfg.apiKeyUpdatedAtMs = row->value("apiKeyUpdatedAtMs", int64_t{0});
        const std::string encrypted = row->value("apiKeyEncrypted", "");
        if (!encrypted.empty()) {
            if (!m_store.vault().decrypt(encrypted, cfg.apiKey)) {
                spdlog::warn("Failed to decrypt runtime FrameDAG API key; clearing in memory");
                cfg.apiKey.clear();
            }
        }
    } else {
        cfg.enabled = !m_cfg.framedagManagementUrl.empty();
        cfg.managementUrl = m_cfg.framedagManagementUrl;
        cfg.apiKey = m_cfg.framedagApiKey;
        cfg.apiKeyUpdatedAtMs = cfg.apiKey.empty() ? 0 : nowMs();
        cfg.updatedAtMs = nowMs();
        cfg.updatedBy = "startup";
    }
    while (!cfg.managementUrl.empty() && cfg.managementUrl.back() == '/') {
        cfg.managementUrl.pop_back();
    }
    {
        std::lock_guard<std::mutex> lock(m_framedagConfigMutex);
        m_framedagConfig = cfg;
    }
    spdlog::info("FrameDAG runtime integration: enabled={} managementUrl={} hasApiKey={}",
                 cfg.enabled, cfg.managementUrl.empty() ? "<unset>" : cfg.managementUrl,
                 !cfg.apiKey.empty());
}

bool ControlPlaneServer::persistFramedagRuntimeConfig(const FramedagRuntimeConfig& cfg,
                                                      std::string& errorOut) {
    nlohmann::json row = {
        {"enabled", cfg.enabled},
        {"managementUrl", cfg.managementUrl},
        {"apiKeyEncrypted", ""},
        {"apiKeyUpdatedAtMs", cfg.apiKeyUpdatedAtMs},
        {"requestTimeoutMs", cfg.requestTimeoutMs},
        {"updatedAtMs", cfg.updatedAtMs},
        {"updatedBy", cfg.updatedBy},
    };
    if (!cfg.apiKey.empty()) {
        auto encrypted = m_store.vault().encrypt(cfg.apiKey);
        if (!encrypted) {
            errorOut = "failed to encrypt framedag api key";
            return false;
        }
        row["apiKeyEncrypted"] = *encrypted;
    }
    if (!m_store.setSetting("framedag.integration", row, cfg.updatedBy)) {
        errorOut = "failed to persist framedag integration config";
        return false;
    }
    return true;
}

void ControlPlaneServer::clearFramedagSubscriptions(
    bool deleteRemote, const FramedagRuntimeConfig* cfgForDelete) {
    std::unordered_map<std::string, FramedagSubscription> old;
    {
        std::lock_guard<std::mutex> lock(m_framedagMutex);
        old.swap(m_framedagSubs);
    }
    if (!deleteRemote || !cfgForDelete || cfgForDelete->managementUrl.empty()) return;
    for (const auto& [sid, sub] : old) {
        if (sub.sessionId.empty() || sub.subId.empty()) continue;
        int status = 0;
        std::string err;
        framedagRequestWithConfig(*cfgForDelete, "DELETE",
                                  "/v1/sessions/" + urlEncodePath(sub.sessionId) +
                                      "/platform-sources/" + urlEncodePath(sub.subId),
                                  nlohmann::json::object(), status, err, false);
        if (status < 200 || status >= 300) {
            spdlog::warn("Failed to clean old FrameDAG subscription {} for stream {}: {}",
                         sub.subId, sid, err);
        }
    }
}

void ControlPlaneServer::notifyFramedagReconcile() {
    m_framedagReconcileWake.store(true, std::memory_order_release);
    m_framedagReconcileCv.notify_all();
}

bool ControlPlaneServer::resolveFramedagSource(const nlohmann::json& src,
                                               std::string& sessionIdOut,
                                               std::string& fromMediaStreamOut,
                                               bool& wantVideoOut,
                                               bool& wantAudioOut,
                                               std::string& errorOut) const {
    fromMediaStreamOut.clear();
    if (!src.is_object() || src.empty()) {
        errorOut = "missing framedag source configuration";
        return false;
    }
    sessionIdOut = src.value("sessionId", "");
    if (sessionIdOut.empty()) {
        errorOut = "framedag source sessionId is required";
        return false;
    }
    fromMediaStreamOut = src.value("mediaStreamId", src.value("media_stream_id", ""));
    if (fromMediaStreamOut.empty() && src.contains("selector") && src["selector"].is_object()) {
        const auto& sel = src["selector"];
        fromMediaStreamOut = sel.value("mediaStreamId", sel.value("media_stream_id", ""));
        if (fromMediaStreamOut.empty()) {
            int status = 0;
            std::string err;
            auto streams = framedagRequest(
                "GET", "/v1/sessions/" + urlEncodePath(sessionIdOut) + "/media-streams",
                nlohmann::json::object(), status, err);
            if (status < 200 || status >= 300 || !streams.is_array()) {
                errorOut = err.empty() ? "failed to list framedag session media streams" : err;
                return false;
            }
            const std::string kind = sel.value("kind", "owner");
            const std::string wanted = sel.value("owner", sel.value("participantId",
                                      sel.value("user", "")));
            for (const auto& st : streams) {
                if (!st.is_object()) continue;
                const std::string type = st.value("type", "");
                if (kind != "mixed" && type == "mixed") continue;
                const auto& info = st.value("info", nlohmann::json::object());
                if (!wanted.empty() && kind != "mixed") {
                    const std::string owner = info.value("owner", info.value("user", ""));
                    if (owner != wanted) continue;
                }
                bool hasVideo = false, hasAudio = false;
                for (const auto& tr : st.value("media", nlohmann::json::object())
                                          .value("tracks", nlohmann::json::array())) {
                    if (tr.value("type", "") == "video") hasVideo = true;
                    if (tr.value("type", "") == "audio") hasAudio = true;
                }
                if (!hasVideo && !hasAudio) continue;
                fromMediaStreamOut = st.value("id", "");
                if (!fromMediaStreamOut.empty()) break;
            }
            if (fromMediaStreamOut.empty()) {
                errorOut = "no matching framedag stream for selector";
                return false;
            }
        }
    }
    if (fromMediaStreamOut.empty()) {
        errorOut = "framedag source mediaStreamId/selector is required";
        return false;
    }
    nlohmann::json tracks = src.value("tracks", nlohmann::json::object());
    wantVideoOut = tracks.value("video", true);
    wantAudioOut = tracks.value("audio", true);
    if (!wantVideoOut && !wantAudioOut) {
        errorOut = "framedag source must enable video or audio";
        return false;
    }
    return true;
}

void ControlPlaneServer::reconcileFramedagStreams() {
    const auto cfg = framedagConfigSnapshot();
    if (!cfg.enabled || cfg.managementUrl.empty()) return;
    auto streams = m_store.listStreams(true);
    if (!streams.is_array()) return;
    for (const auto& s : streams) {
        if (!s.is_object()) continue;
        if (s.value("protocol", "") != "framedag") continue;
        const std::string sid = s.value("id", "");
        const std::string status = s.value("status", "");
        if (sid.empty() || (status != "connecting" && status != "online" &&
                            status != "reconnecting" && status != "offline")) {
            continue;
        }
        nlohmann::json src = s.value("source", nlohmann::json::object());
        if (!src.is_object() || src.empty()) {
            auto extra = s.value("extra", nlohmann::json::object());
            if (extra.is_object()) src = extra.value("framedag", nlohmann::json::object());
        }
        std::string sessionId;
        std::string fromMediaStream;
        bool wantVideo = true, wantAudio = true;
        std::string err;
        if (!resolveFramedagSource(src, sessionId, fromMediaStream, wantVideo, wantAudio, err)) {
            continue;
        }
        // Worker liveness / placement recovery.
        std::string workerId = s.value("workerId", "");
        auto w = workerId.empty() ? std::nullopt : m_store.findWorker(workerId);
        if (!w || w->status != "online") {
            auto alt = resolveWorkerId("");
            if (!alt.empty() && alt != workerId) {
                workerId = alt;
                m_store.updateStream(sid, nlohmann::json{{"workerId", workerId}});
            } else if (workerId.empty()) {
                continue;
            }
        }
        int httpStatus = 0;
        std::string httpErr;
        auto subs = framedagRequest("GET", "/v1/sessions/" + urlEncodePath(sessionId) +
                                             "/platform-sources",
                                    nlohmann::json::object(), httpStatus, httpErr);
        if (httpStatus < 200 || httpStatus >= 300) {
            continue; // framedag management/agent unavailable; retry next tick
        }
        const nlohmann::json* existing = nullptr;
        if (subs.is_array()) {
            for (const auto& item : subs) {
                if (item.is_object() && item.value("platformStreamId", "") == sid) {
                    existing = &item;
                    break;
                }
            }
        }
        if (existing) {
            const std::string subId = existing->value("id", "");
            const std::string subFrom = existing->value("fromMediaStreamId", "");
            const std::string subAgent = existing->value("agentId", "");
            {
                std::scoped_lock lock(m_framedagMutex);
                m_framedagSubs[sid] = FramedagSubscription{sessionId, subId};
            }
            const int64_t lastFrame = s.value("lastFrameMs", int64_t{0});
            const bool staleFrames = status == "online" && lastFrame > 0 &&
                                     (nowMs() - lastFrame) > 10000;
            if (subFrom == fromMediaStream && (subAgent.empty() || subAgent == workerId) &&
                !staleFrames) {
                continue;
            }
            // Source drift (publisher reconnect/selector change), stale agent
            // session, or agent moved.
            spdlog::info("Reconciling framedag stream {}: from={} -> {}, agent={} -> {}",
                         sid, subFrom, fromMediaStream, subAgent, workerId);
            framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId) +
                                          "/platform-sources/" + urlEncodePath(subId),
                            nlohmann::json::object(), httpStatus, httpErr);
            {
                std::scoped_lock lock(m_framedagMutex);
                m_framedagSubs.erase(sid);
            }
        }
        std::string startErr;
        if (!startFramedagStream(s, workerId, startErr)) {
            spdlog::warn("FrameDAG reconcile start failed for {}: {}", sid, startErr);
        }
    }
}

void ControlPlaneServer::framedagReconcileLoop(std::stop_token stopToken) {
    while (m_running.load(std::memory_order_acquire) && !stopToken.stop_requested()) {
        {
            std::unique_lock<std::mutex> lock(m_framedagReconcileMutex);
            m_framedagReconcileCv.wait_for(lock, std::chrono::seconds(2), [&] {
                return !m_running.load(std::memory_order_acquire) ||
                       stopToken.stop_requested() ||
                       m_framedagReconcileWake.load(std::memory_order_acquire);
            });
            m_framedagReconcileWake.store(false, std::memory_order_release);
        }
        if (!m_running.load(std::memory_order_acquire) || stopToken.stop_requested()) break;
        try {
            reconcileFramedagStreams();
        } catch (const std::exception& e) {
            spdlog::warn("FrameDAG reconcile loop error: {}", e.what());
        }
    }
}

bool ControlPlaneServer::startFramedagStream(const nlohmann::json& streamDoc,
                                             const std::string& workerId,
                                             std::string& errorOut) {
    if (!ensureFramedagConfigured(errorOut)) {
        errorOut = "framedag_not_configured: " + errorOut;
        return false;
    }
    const std::string sid = streamDoc.value("id", "");
    nlohmann::json extra = streamDoc.value("extra", nlohmann::json::object());
    nlohmann::json src = streamDoc.value("source", nlohmann::json::object());
    if (!src.is_object() || src.empty()) {
        src = extra.is_object() ? extra.value("framedag", nlohmann::json::object())
                                : nlohmann::json::object();
    }
    if (!src.is_object() || src.empty()) {
        errorOut = "missing framedag source configuration";
        return false;
    }
    if (workerId.empty()) {
        errorOut = "no_platform_agent_available";
        return false;
    }
    std::string sessionId;
    std::string fromMediaStream;
    bool wantVideo = true;
    bool wantAudio = true;
    if (!resolveFramedagSource(src, sessionId, fromMediaStream, wantVideo, wantAudio, errorOut)) {
        return false;
    }
    nlohmann::json media = nlohmann::json::object();
    if (wantVideo) media["video"] = {{"from", fromMediaStream}};
    if (wantAudio) media["audio"] = {{"from", fromMediaStream}};
    nlohmann::json options = src.value("options", nlohmann::json::object());
    options["tracks"] = {{"video", wantVideo}, {"audio", wantAudio}};
    const uint64_t generation = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    nlohmann::json body = {
        {"id", sid},
        {"platformStreamId", sid},
        {"media", media},
        {"targetAgentId", workerId},
        {"generation", generation},
        {"options", options},
    };
    int status = 0;
    std::string err;
    auto resp = framedagRequest("POST", "/v1/sessions/" + urlEncodePath(sessionId) + "/platform-sources",
                                body, status, err);
    if (status < 200 || status >= 300) {
        errorOut = err.empty() ? "framedag platform source creation failed" : err;
        return false;
    }
    const std::string subId = resp.value("id", "");
    if (subId.empty()) {
        errorOut = "framedag platform source response missing id";
        return false;
    }
    {
        std::scoped_lock lock(m_framedagMutex);
        m_framedagSubs[sid] = FramedagSubscription{sessionId, subId};
    }
    m_store.updateStream(sid, nlohmann::json{{"workerId", workerId}});
    if (!m_store.updateStreamStatus(sid, "connecting", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    spdlog::info("FrameDAG platform source started: stream={} session={} sub={} agent={} from={}",
                 sid, sessionId, subId, workerId, fromMediaStream);
    return true;
}

bool ControlPlaneServer::stopFramedagStream(const nlohmann::json& streamDoc,
                                            std::string& errorOut) {
    const std::string sid = streamDoc.value("id", "");
    std::string sessionId;
    std::string subId;
    {
        std::scoped_lock lock(m_framedagMutex);
        auto it = m_framedagSubs.find(sid);
        if (it != m_framedagSubs.end()) {
            sessionId = it->second.sessionId;
            subId = it->second.subId;
            m_framedagSubs.erase(it);
        }
    }
    if (sessionId.empty()) {
        auto extra = streamDoc.value("extra", nlohmann::json::object());
        if (extra.is_object() && extra.contains("framedag") && extra["framedag"].is_object()) {
            sessionId = extra["framedag"].value("sessionId", "");
        }
    }
    if (sessionId.empty()) {
        errorOut = "framedag source sessionId is required to stop subscription";
        return false;
    }
    if (subId.empty()) {
        int status = 0;
        std::string err;
        auto list = framedagRequest("GET", "/v1/sessions/" + urlEncodePath(sessionId) +
                                               "/platform-sources",
                                    nlohmann::json::object(), status, err);
        if (status >= 200 && status < 300 && list.is_array()) {
            for (const auto& item : list) {
                if (item.value("platformStreamId", "") == sid) {
                    subId = item.value("id", "");
                    break;
                }
            }
        }
    }
    if (!subId.empty()) {
        int status = 0;
        std::string err;
        framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId) +
                                      "/platform-sources/" + urlEncodePath(subId),
                        nlohmann::json::object(), status, err);
        if (status < 200 || status >= 300) {
            spdlog::warn("FrameDAG platform source delete failed: stream={} sub={} err={}",
                         sid, subId, err);
        }
    }
    // Ensure local MediaStreamHub session is also cleaned even if framedag call raced.
    const std::string waddr = resolveWorkerAddress(streamDoc.value("workerId", ""));
    if (!waddr.empty()) {
        auto stub = getWorkerStub(waddr);
        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::seconds(3));
        framedag::worker::StreamIdRequest sr;
        sr.set_stream_id(sid);
        framedag::common::StatusReply rep;
        stub->StopStream(&ctx, sr, &rep);
    }
    if (!m_store.updateStreamStatus(sid, "stopped", 0, 0, 0, 0, "", "", 0)) {
        spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
    }
    return true;
}

std::string ControlPlaneServer::resolveWorkerAddress(const std::string& workerId) {
    std::optional<WorkerRecord> w;
    if (!workerId.empty()) {
        w = m_store.findWorker(workerId);
    }
    if (!w) {
        w = m_store.pickActiveWorker();
    }
    if (!w) return {};
    return w->host + ":" + std::to_string(w->grpcPort);
}

std::unordered_map<std::string, std::string> ControlPlaneServer::collectModelPaths() {
    std::unordered_map<std::string, std::string> mp;
    for (const auto& m : m_store.listModels()) {
        const std::string id = m.value("id", "");
        const std::string fp = m.value("filePath", "");
        if (!id.empty() && !fp.empty()) {
            mp[id] = fp;
        }
    }
    return mp;
}

AuthPrincipal ControlPlaneServer::authenticate(const std::string& authHeader,
                                               const std::string& queryToken) {
    AuthPrincipal p;
    std::string token = queryToken;
    if (token.empty() && authHeader.size() > 7 &&
        (authHeader.substr(0, 7) == "Bearer " || authHeader.substr(0, 7) == "bearer ")) {
        token = authHeader.substr(7);
    }
    if (token.empty()) return p;

    // 1. Prefixed scoped API Key (framedag_sk_<id>.<secret>)
    if (framedag_auth::isApiKeyFormat(token)) {
        auto parsed = framedag_auth::parseApiKey(token);
        if (!parsed) return p;
        auto rec = m_store.findApiKeyById(parsed->id);
        if (!rec || rec->revoked) return p;
        if (rec->expiresAt > 0 && rec->expiresAt <= nowSec()) return p;
        const std::string gotHash = framedag_auth::sha256Hex(parsed->secret);
        if (!framedag_auth::constantTimeEquals(gotHash, rec->secretHash)) return p;
        if (!m_store.touchApiKeyLastUsed(rec->id, nowSec())) {
            spdlog::warn("Persistence operation failed: {}", "touchApiKeyLastUsed");
        }
        p.authenticated = true;
        p.subject = rec->prefix;
        p.actorType = "api_key";
        p.role = "service";
        p.scopes = rec->scopes;
        return p;
    }

    // 2. Local Ed25519 JWT
    {
        framedag_auth::JwtVerifyOptions opts;
        opts.expectedIssuer = m_cfg.jwtIssuer;
        opts.expectedAudience = m_cfg.jwtAudience;
        opts.expectedType = "access";
        nlohmann::json payload;
        std::string err;
        if (framedag_auth::verifyJwtWithJwk(token, m_jwtKey.toPublicJwk(), opts, payload, err)) {
            p.authenticated = true;
            p.subject = payload.value("username", payload.value("sub", "admin"));
            p.actorType = "user";
            p.role = payload.value("role", "admin");
            if (payload.contains("scopes") && payload["scopes"].is_array()) {
                for (const auto& s : payload["scopes"]) {
                    if (s.is_string()) p.scopes.push_back(s.get<std::string>());
                }
            }
            return p;
        }
    }

    // 3. External OIDC / JWKS Bearer JWT
    if (m_oidcJwks) {
        framedag_auth::JwtVerifyOptions opts;
        opts.expectedIssuer = m_cfg.oidcIssuer;
        opts.expectedAudience = m_cfg.oidcAudience;
        nlohmann::json payload;
        std::string err;
        if (m_oidcJwks->verifyJwt(token, opts, payload, err)) {
            p.authenticated = true;
            p.subject = payload.value("preferred_username",
                                      payload.value("email", payload.value("sub", "oidc-user")));
            p.actorType = "oidc";
            p.role = "admin";
            p.scopes = kAllAdminScopes;
            return p;
        }
    }

    return p;
}

std::string ControlPlaneServer::issueAccessToken(const std::string& userId,
                                                 const std::string& username,
                                                 const std::string& role,
                                                 const std::vector<std::string>& scopes) {
    const int64_t now = nowSec();
    nlohmann::json payload = {
        {"iss", m_cfg.jwtIssuer},
        {"aud", m_cfg.jwtAudience},
        {"sub", userId},
        {"username", username},
        {"role", role},
        {"type", "access"},
        {"scopes", scopes},
        {"jti", framedag_auth::randomHex(8)},
        {"iat", now},
        {"exp", now + m_cfg.accessTokenTtl.count()},
    };
    return framedag_auth::signJwtEd25519(payload, m_jwtKey);
}

std::string ControlPlaneServer::createRefreshCookie(const std::string& userId,
                                                    const std::string& familyId) {
    const std::string rawToken = framedag_auth::randomBase64Url(32);
    RefreshSessionRecord rec;
    rec.id = "rt_" + framedag_auth::randomHex(8);
    rec.userId = userId;
    rec.tokenHash = framedag_auth::sha256Hex(rawToken);
    rec.familyId = familyId.empty() ? ("fam_" + framedag_auth::randomHex(8)) : familyId;
    rec.revoked = false;
    rec.expiresAt = nowSec() + m_cfg.refreshTokenTtl.count();
    rec.createdAt = nowSec();
    if (!m_store.insertRefreshSession(rec)) {
        spdlog::warn("Persistence operation failed: {}", "insertRefreshSession");
    }
    return buildSetRefreshCookie(rawToken, static_cast<int>(m_cfg.refreshTokenTtl.count()));
}

std::string ControlPlaneServer::buildSetRefreshCookie(const std::string& rawToken,
                                                      int maxAgeSec) const {
    std::ostringstream oss;
    oss << "framedag_refresh=" << rawToken << "; Path=/v1/auth; HttpOnly; SameSite=Lax; Max-Age="
        << maxAgeSec;
    if (m_cfg.cookieSecure) oss << "; Secure";
    return oss.str();
}

void ControlPlaneServer::handleReportEvent(const framedag::common::FrameDAGEvent& ev) {
    m_eventsReceivedTotal.fetch_add(1, std::memory_order_relaxed);
    const std::string evId = ev.id().empty() ? ("ev_" + framedag_auth::randomHex(6)) : ev.id();

    std::string snapshotPath;
    if (!ev.snapshot_jpeg().empty()) {
        snapshotPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" / (evId + ".jpg"))
                           .string();
        if (!writeFileBytes(snapshotPath, ev.snapshot_jpeg().data(), ev.snapshot_jpeg().size())) {
            spdlog::warn("Failed to write event snapshot {}", snapshotPath);
            snapshotPath.clear();
        }
    }

    auto payloadJson = parseJsonSafe(ev.payload_json(), nlohmann::json::object());
    const int64_t ts = ev.timestamp_ms() > 0 ? ev.timestamp_ms() : nowMs();
    const std::string kind = ev.kind().empty() ? "custom" : ev.kind();
    std::string eventType = ev.event_type();
    if (eventType.empty()) {
        eventType = framedag_core::canonicalEventTypeFromKind(kind);
    }
    std::string category = ev.category();
    if (category.empty()) category = framedag_core::inferEventCategory(eventType);
    const std::string severity =
        framedag_core::normalizeEventSeverity(ev.severity(), "warning");

    nlohmann::json tags = parseJsonSafe(ev.tags_json(), nlohmann::json::array());
    if (!tags.is_array()) tags = nlohmann::json::array();
    nlohmann::json artifacts = nlohmann::json::array();
    for (const auto& a : ev.artifacts()) {
        nlohmann::json aj = {
            {"kind", a.kind()},
            {"path", a.path()},
            {"mimeType", a.mime_type()},
            {"sizeBytes", a.size_bytes()},
        };
        if (!a.sha256().empty()) aj["sha256"] = a.sha256();
        auto meta = parseJsonSafe(a.metadata_json(), nlohmann::json::object());
        if (meta.is_object() && !meta.empty()) aj["metadata"] = meta;
        artifacts.push_back(std::move(aj));
    }
    if (!snapshotPath.empty()) {
        bool hasSnapshotArtifact = false;
        for (const auto& a : artifacts) {
            if (a.is_object() && a.value("kind", "") == "snapshot") hasSnapshotArtifact = true;
        }
        if (!hasSnapshotArtifact) {
            std::error_code ec;
            const int64_t size = std::filesystem::exists(snapshotPath, ec)
                                     ? static_cast<int64_t>(
                                           std::filesystem::file_size(snapshotPath, ec))
                                     : 0;
            artifacts.push_back({
                {"kind", "snapshot"},
                {"path", snapshotPath},
                {"mimeType", "image/jpeg"},
                {"sizeBytes", size},
            });
        }
    }

    const std::string subject = ev.subject().empty() ? ev.label() : ev.subject();
    nlohmann::json source = {
        {"runtime", ev.source_runtime()},
        {"backend", ev.source_backend()},
        {"precision", ev.source_precision()},
        {"operatorType", ev.operator_type()},
        {"nodeId", ev.node_id()},
        {"modelId", ev.model_id()},
    };
    nlohmann::json eventJson = {
        {"id", evId},
        {"schemaVersion", ev.schema_version().empty() ? "1.0" : ev.schema_version()},
        {"eventType", eventType},
        {"category", category},
        {"kind", kind},
        {"severity", severity},
        {"label", ev.label()},
        {"subject", subject},
        {"confidence", ev.confidence()},
        {"objectCount", ev.object_count()},
        {"value", ev.value()},
        {"unit", ev.unit()},
        {"groupKey", ev.group_key()},
        {"deploymentId", ev.deployment_id()},
        {"pipelineId", ev.pipeline_id()},
        {"pipelineVersion", ev.pipeline_version()},
        {"workerId", ev.worker_id()},
        {"frameId", ev.frame_id()},
        {"streamId", ev.stream_id()},
        {"nodeId", ev.node_id()},
        {"traceId", ev.trace_id()},
        {"timestampMs", ts},
        {"durationUs", ev.duration_us()},
        {"notify", ev.notify()},
        {"isHardExample", ev.is_hard_example()},
        {"imageWidth", ev.image_width()},
        {"imageHeight", ev.image_height()},
        {"source", source},
        {"sourceRuntime", ev.source_runtime()},
        {"sourceBackend", ev.source_backend()},
        {"sourcePrecision", ev.source_precision()},
        {"operatorType", ev.operator_type()},
        {"modelId", ev.model_id()},
        {"tags", tags},
        {"artifacts", artifacts},
        {"hasArtifacts", !artifacts.empty()},
        {"payload", payloadJson},
        {"snapshotPath", snapshotPath},
        {"hasSnapshot", !snapshotPath.empty()},
        {"feedback", ""},
    };
    if (!m_store.insertEvent(eventJson)) {
        spdlog::error("Failed to persist event {}", evId);
    }
    processEventLinkage(eventJson);

    if (ev.is_hard_example() && !ev.snapshot_jpeg().empty()) {
        const std::string hxId = "hx_" + framedag_auth::randomHex(6);
        const std::string imgPath =
            (std::filesystem::path(m_cfg.dataDir) / "hard_examples" / (hxId + ".jpg")).string();
        if (!writeFileBytes(imgPath, ev.snapshot_jpeg().data(), ev.snapshot_jpeg().size())) {
            spdlog::warn("Failed to write hard example image {}", imgPath);
        }

        nlohmann::json anns = framedag_core::FramePacket::makeEmptyAnnotations();
        if (payloadJson.contains("detections") && payloadJson["detections"].is_array()) {
            anns["detections"] = payloadJson["detections"];
        } else if (payloadJson.contains("detection") && payloadJson["detection"].is_object()) {
            anns["detections"].push_back(payloadJson["detection"]);
        } else if (payloadJson.contains("bbox")) {
            anns["detections"].push_back(payloadJson["bbox"]);
        }
        if (!m_store.insertHardExample({
                {"id", hxId},
                {"eventId", evId},
                {"pipelineId", ev.pipeline_id()},
                {"deploymentId", ev.deployment_id()},
                {"label", ev.label().empty() ? "unknown" : ev.label()},
                {"confidence", ev.confidence()},
                {"imagePath", imgPath},
                {"imageWidth", ev.image_width()},
                {"imageHeight", ev.image_height()},
                {"annotations", anns},
                {"status", "pending"},
                {"timestampMs", ts},
            })) {
            spdlog::warn("Failed to persist hard example {}", hxId);
        }
    }

    // External consumers never see local snapshot paths; hasSnapshot/snapshotUrl
    // are provided instead.
    nlohmann::json eventPublic = eventJson;
    eventPublic.erase("snapshotPath");
    broadcastEvent(eventPublic);
    if (ev.notify()) {
        enqueueNotification(eventPublic);
    }
}

void ControlPlaneServer::enqueueNotification(const nlohmann::json& event) {
    {
        std::lock_guard<std::mutex> lock(m_notifyMutex);
        constexpr size_t kMaxNotifyQueue = 4096;
        while (m_notifyQueue.size() >= kMaxNotifyQueue) {
            m_notifyQueue.pop_front();
        }
        m_notifyQueue.push_back(event);
    }
    m_notifyCv.notify_one();
}

void ControlPlaneServer::broadcastEvent(const nlohmann::json& event) {
    std::lock_guard<std::mutex> lock(m_eventSubsMutex);
    for (const auto& sub : m_eventSubscribers) {
        bool matched = false;
        {
            std::lock_guard<std::mutex> sl(sub->mutex);
            if (sub->closed) continue;
            if (!sub->deploymentId.empty() &&
                event.value("deploymentId", "") != sub->deploymentId) {
                continue;
            }
            if (!sub->eventType.empty() &&
                !PolicyEngine::wildcardMatch(sub->eventType, event.value("eventType", "")) &&
                !PolicyEngine::wildcardMatch(sub->eventType, event.value("kind", ""))) {
                continue;
            }
            if (!sub->category.empty() &&
                !PolicyEngine::wildcardMatch(sub->category, event.value("category", ""))) {
                continue;
            }
            if (!sub->minSeverity.empty() &&
                framedag_core::severityRank(event.value("severity", "info")) <
                    framedag_core::severityRank(sub->minSeverity)) {
                continue;
            }
            constexpr size_t kMaxSubQueue = 256;
            while (sub->queue.size() >= kMaxSubQueue) sub->queue.pop_front();
            sub->queue.push_back(event);
            matched = true;
        }
        if (matched) sub->cv.notify_one();
    }
}

void ControlPlaneServer::notifyLoop(std::stop_token stopToken) {
    const auto stopping = [&] {
        return stopToken.stop_requested() || !m_running.load(std::memory_order_acquire);
    };
    while (!stopping()) {
        nlohmann::json event;
        {
            std::unique_lock<std::mutex> lock(m_notifyMutex);
            m_notifyCv.wait(lock, [&] { return stopping() || !m_notifyQueue.empty(); });
            if (stopping()) break;
            if (m_notifyQueue.empty()) continue;
            event = std::move(m_notifyQueue.front());
            m_notifyQueue.pop_front();
        }
        const nlohmann::json subs = m_store.listEventSubscriptions(true);
        if (!subs.is_array()) continue;
        for (const auto& sub : subs) {
            if (stopping()) break;
            if (!eventSubscriptionMatches(sub, event)) continue;
            const std::string endpointId = sub.value("id", "");
            const std::string url = sub.value("url", "");
            const std::string secret = sub.value("secret", "");
            const nlohmann::json headers = sub.value("headers", nlohmann::json::object());
            const int timeoutMs = jInt(sub, "timeoutMs", 3000);
            const int maxAttempts = std::max(1, jInt(sub, "maxAttempts", 3));
            const std::string deliveryId = "dl_" + framedag_auth::randomHex(8);
            const int64_t createdAt = nowMs();
            if (!m_store.insertEventDelivery({
                    {"id", deliveryId},
                    {"eventId", event.value("id", "")},
                    {"endpointId", endpointId},
                    {"eventType", event.value("eventType", "")},
                    {"status", "pending"},
                    {"attempts", 0},
                    {"httpStatus", 0},
                    {"responseBody", ""},
                    {"error", ""},
                    {"createdAtMs", createdAt},
                    {"deliveredAtMs", 0},
                })) {
                spdlog::warn("Failed to persist event delivery {} for endpoint {}", deliveryId,
                             endpointId);
            }
            WebhookPostResult lastRes;
            int attempt = 0;
            for (attempt = 1; attempt <= maxAttempts; ++attempt) {
                if (stopping()) break;
                const nlohmann::json payload =
                    buildWebhookPayload(event, deliveryId, attempt, nowMs());
                lastRes = postEventWebhook(url, payload.dump(), secret, headers, timeoutMs,
                                           event.value("id", ""), event.value("eventType", ""),
                                           deliveryId, [this] {
                                               return !m_running.load(std::memory_order_acquire);
                                           });
                if (!m_store.updateEventDelivery(deliveryId, lastRes.ok ? "delivered" : "failed",
                                                 attempt, lastRes.httpStatus, lastRes.responseBody,
                                                 lastRes.error, lastRes.ok ? nowMs() : 0)) {
                    spdlog::warn("Failed to persist event delivery update {}", deliveryId);
                }
                if (lastRes.ok) break;
                if (attempt < maxAttempts) {
                    for (int i = 0; i < attempt * 2 && !stopping(); ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    }
                }
            }
            if (lastRes.ok) m_eventsNotifiedTotal.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

grpc::Status ControlPlaneServer::GrpcControlImpl::RegisterWorker(
    grpc::ServerContext* /*context*/,
    const framedag::worker::WorkerInfo* request,
    framedag::common::StatusReply* response) {
    WorkerRecord w;
    w.id = request->worker_id();
    w.host = request->host().empty() ? "127.0.0.1" : request->host();
    w.grpcPort = request->grpc_port();
    w.cpuCores = request->cpu_cores();
    w.memoryTotalMb = request->memory_total_mb();
    w.gpuInfo = request->gpu_info();
    w.backends = nlohmann::json::array();
    for (const auto& b : request->backends()) w.backends.push_back(b);
    w.operators = nlohmann::json::array();
    for (const auto& op : request->operators()) w.operators.push_back(operatorProtoToJson(op));
    w.cpuLoad = request->cpu_load();
    w.activeDeployments = request->active_deployments();
    w.uptimeSec = request->uptime_sec();
    w.status = "online";
    w.lastSeenMs = nowMs();

    const bool persisted = m_owner->m_store.upsertWorker(w);
    if (persisted) {
        spdlog::info("Worker registered: {} ({}:{}, {} ops)", w.id, w.host, w.grpcPort,
                     w.operators.size());
    } else {
        spdlog::error("Failed to persist worker registration for {}", w.id);
    }
    response->set_ok(persisted);
    response->set_message(persisted ? "registered" : "persist_failed");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::Heartbeat(
    grpc::ServerContext* /*context*/,
    const framedag::worker::HeartbeatRequest* request,
    framedag::common::StatusReply* response) {
    const bool updated = m_owner->m_store.updateWorkerHeartbeat(
        request->worker_id(), request->cpu_load(), request->active_deployments(),
        request->total_fps(), request->uptime_sec(), nowMs());
    response->set_ok(updated);
    response->set_message(updated ? "ok" : "worker_not_registered");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::ReportEvent(
    grpc::ServerContext* /*context*/,
    const framedag::common::FrameDAGEvent* request,
    framedag::common::StatusReply* response) {
    m_owner->handleReportEvent(*request);

    // Evaluate cross-stream visual cascade rules
    auto deps = m_owner->m_store.listDeployments();
    nlohmann::json polMap = nlohmann::json::object();
    for (const auto& p : m_owner->m_store.listPolicies()) {
        polMap[p.value("id", "")] = p;
    }
    auto woken = m_owner->m_policyEngine.onFrameDAGEvent(
        request->deployment_id(), request->kind(), request->confidence(), deps, polMap, nowMs(),
        request->event_type());
    for (const auto& depId : woken) {
        if (auto d = m_owner->m_store.findDeployment(depId)) {
            m_owner->reconcileDeployment(*d, true);
        }
    }

    response->set_ok(true);
    response->set_message("event_recorded");
    return grpc::Status::OK;
}

grpc::Status ControlPlaneServer::GrpcControlImpl::ReportStreamStatus(
    grpc::ServerContext* /*context*/,
    const framedag::common::StreamStatusEvent* request,
    framedag::common::StatusReply* response) {
    const int64_t ts = request->timestamp_ms() > 0 ? request->timestamp_ms() : nowMs();
    const bool updated = m_owner->m_store.updateStreamStatus(
        request->stream_id(), request->status(), request->fps(), request->bitrate_kbps(),
        request->width(), request->height(), request->codec(), request->last_error(),
        request->status() == "online" ? ts : 0);
    if (!updated) {
        spdlog::warn("Stream status update ignored for unknown stream {}", request->stream_id());
    }
    response->set_ok(true);
    response->set_message("status_updated");
    return grpc::Status::OK;
}

void ControlPlaneServer::handleWsEventsUpgrade(tcp::socket socket,
                                               http::request<http::string_body>& req,
                                               const QueryMap& query,
                                               const std::string& authHeader,
                                               const std::string& cors) {
    boost::system::error_code ec;
    auto principal = authenticate(authHeader, queryValue(query, "token"));
    if (!principal.authenticated || !principal.hasScope("events:read")) {
        auto r = makeJsonResp(http::status::unauthorized, {{"error", "unauthorized"}}, cors);
        http::write(socket, r, ec);
        return;
    }
    auto sub = std::make_shared<EventWsSubscriber>();
    sub->deploymentId = queryValue(query, "deploymentId");
    sub->eventType = queryValue(query, "eventType");
    sub->category = queryValue(query, "category");
    sub->minSeverity = queryValue(query, "minSeverity", "info");
    {
        std::lock_guard<std::mutex> lock(m_eventSubsMutex);
        m_eventSubscribers.push_back(sub);
    }
    struct UnsubGuard {
        ControlPlaneServer* self;
        std::shared_ptr<EventWsSubscriber> sub;
        ~UnsubGuard() {
            std::lock_guard<std::mutex> lock(self->m_eventSubsMutex);
            auto& v = self->m_eventSubscribers;
            v.erase(std::remove(v.begin(), v.end(), sub), v.end());
        }
    } unsubGuard{this, sub};

    m_wsClientsActive.fetch_add(1, std::memory_order_relaxed);
    struct ActiveGuard {
        std::atomic<uint64_t>& c;
        ~ActiveGuard() { c.fetch_sub(1, std::memory_order_relaxed); }
    } activeGuard{m_wsClientsActive};

    try {
        websocket::stream<tcp::socket> ws(std::move(socket));
        ws.accept(req, ec);
        if (ec) return;
        ws.text(true);
        const nlohmann::json hello = {
            {"type", "subscribed"},
            {"filters",
             {{"deploymentId", sub->deploymentId},
              {"eventType", sub->eventType},
              {"category", sub->category},
              {"minSeverity", sub->minSeverity}}},
        };
        ws.write(net::buffer(hello.dump()), ec);
        while (m_running.load(std::memory_order_acquire) && !ec) {
            nlohmann::json ev;
            {
                std::unique_lock<std::mutex> sl(sub->mutex);
                sub->cv.wait_for(sl, std::chrono::milliseconds(250), [&] {
                    return sub->closed || !m_running.load(std::memory_order_acquire) ||
                           !sub->queue.empty();
                });
                if (sub->closed || !m_running.load(std::memory_order_acquire)) {
                    break;
                }
                if (sub->queue.empty()) continue;
                ev = std::move(sub->queue.front());
                sub->queue.pop_front();
            }
            const nlohmann::json msg = {{"type", "event"}, {"event", ev}};
            ws.write(net::buffer(msg.dump()), ec);
        }
        boost::system::error_code cec;
        ws.close(websocket::close_code::normal, cec);
    } catch (const std::exception&) {
        // Client closed connection
    }
}

void ControlPlaneServer::handleWsOverlayUpgrade(tcp::socket socket,
                                                http::request<http::string_body>& req,
                                                const std::string& deploymentId,
                                                const QueryMap& query,
                                                const std::string& authHeader,
                                                const std::string& cors) {
    boost::system::error_code ec;
    auto principal = authenticate(authHeader, queryValue(query, "token"));
    auto dep = m_store.findDeployment(deploymentId);
    if (!principal.authenticated || !principal.hasScope("deployments:read") || !dep) {
        auto r = makeJsonResp(http::status::unauthorized, {{"error", "unauthorized_or_not_found"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }
    const std::string workerAddr = resolveWorkerAddress(dep->value("workerId", ""));
    if (workerAddr.empty()) {
        auto r = makeJsonResp(http::status::service_unavailable, {{"error", "no_worker_available"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }

    m_wsClientsActive.fetch_add(1, std::memory_order_relaxed);
    struct Guard {
        std::atomic<uint64_t>& c;
        ~Guard() { c.fetch_sub(1, std::memory_order_relaxed); }
    } g{m_wsClientsActive};

    try {
        websocket::stream<tcp::socket> ws(std::move(socket));
        ws.accept(req, ec);
        if (ec) return;
        ws.text(true);

        auto stub = getWorkerStub(workerAddr);
        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::hours(24));
        {
            std::lock_guard<std::mutex> lock(m_streamRpcMutex);
            m_streamRpcContexts.insert(&ctx);
        }
        struct RpcGuard {
            ControlPlaneServer* self;
            grpc::ClientContext* ctx;
            ~RpcGuard() {
                std::lock_guard<std::mutex> lock(self->m_streamRpcMutex);
                self->m_streamRpcContexts.erase(ctx);
            }
        } rpcGuard{this, &ctx};

        framedag::worker::OverlayFrameRequest oreq;
        oreq.set_deployment_id(deploymentId);
        auto reader = stub->StreamOverlay(&ctx, oreq);
        framedag::worker::OverlayFrame frame;
        while (m_running.load(std::memory_order_acquire) && reader->Read(&frame)) {
            nlohmann::json frameEvents = nlohmann::json::array();
            for (const auto& e : frame.events()) {
                frameEvents.push_back(protoEventToPublicJson(e));
            }
            nlohmann::json msg = {
                {"deploymentId", frame.deployment_id()},
                {"frameId", frame.frame_id()},
                {"timestampMs", frame.timestamp_ms()},
                {"width", frame.width()},
                {"height", frame.height()},
                {"fps", frame.fps()},
                {"droppedFrames", frame.dropped_frames()},
                {"previewJpegBase64", framedag_auth::base64Encode(frame.preview_jpeg())},
                {"annotations", parseJsonSafe(frame.annotations_json(), nlohmann::json::object())},
                {"nodeTimings", parseJsonSafe(frame.node_timings_json(), nlohmann::json::object())},
                {"activationState", frame.activation_state()},
                {"activationReason", frame.activation_reason()},
                {"alertEnabled", frame.alert_enabled()},
                {"events", std::move(frameEvents)},
            };
            ws.write(net::buffer(msg.dump()), ec);
            if (ec) {
                ctx.TryCancel();
                break;
            }
        }
        ctx.TryCancel();
        boost::system::error_code cec;
        ws.close(websocket::close_code::normal, cec);
    } catch (const std::exception&) {
        // Client closed connection
    }
}

void ControlPlaneServer::handleWsStreamPreviewUpgrade(tcp::socket socket,
                                                      http::request<http::string_body>& req,
                                                      const std::string& streamId,
                                                      const QueryMap& query,
                                                      const std::string& authHeader,
                                                      const std::string& cors) {
    boost::system::error_code ec;
    auto principal = authenticate(authHeader, queryValue(query, "token"));
    auto streamDoc = m_store.findStream(streamId, true);
    if (!principal.authenticated || !principal.hasScope("streams:read") || !streamDoc) {
        auto r = makeJsonResp(http::status::unauthorized, {{"error", "unauthorized_or_not_found"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }
    auto waddr = resolveWorkerAddress(streamDoc->value("workerId", ""));
    if (waddr.empty()) {
        auto r = makeJsonResp(http::status::service_unavailable, {{"error", "no_worker_available"}},
                              cors);
        http::write(socket, r, ec);
        return;
    }
    auto stub = getWorkerStub(waddr);
    // Ensure stream is started before previewing
    {
        grpc::ClientContext sctx;
        setRpcDeadline(sctx, std::chrono::seconds(5));
        framedag::worker::StreamConfigRequest sreq;
        fillStreamConfigProto(*streamDoc, &sreq);
        framedag::common::StatusReply srep;
        stub->StartStream(&sctx, sreq, &srep);
    }

    try {
        websocket::stream<tcp::socket> ws(std::move(socket));
        ws.accept(req, ec);
        if (ec) return;
        ws.text(true);

        grpc::ClientContext ctx;
        setRpcDeadline(ctx, std::chrono::hours(24));
        {
            std::lock_guard<std::mutex> lock(m_streamRpcMutex);
            m_streamRpcContexts.insert(&ctx);
        }
        struct RpcGuard {
            ControlPlaneServer* self;
            grpc::ClientContext* ctx;
            ~RpcGuard() {
                std::lock_guard<std::mutex> lock(self->m_streamRpcMutex);
                self->m_streamRpcContexts.erase(ctx);
            }
        } rpcGuard{this, &ctx};

        framedag::worker::StreamIdRequest preq;
        preq.set_stream_id(streamId);
        auto reader = stub->StreamPreview(&ctx, preq);
        framedag::worker::OverlayFrame frame;
        while (m_running.load(std::memory_order_acquire) && reader->Read(&frame)) {
            nlohmann::json msg = {
                {"streamId", streamId},
                {"frameId", frame.frame_id()},
                {"timestampMs", frame.timestamp_ms()},
                {"width", frame.width()},
                {"height", frame.height()},
                {"fps", frame.fps()},
                {"previewJpegBase64", framedag_auth::base64Encode(frame.preview_jpeg())},
            };
            ws.write(net::buffer(msg.dump()), ec);
            if (ec) {
                ctx.TryCancel();
                break;
            }
        }
        ctx.TryCancel();
        ws.close(websocket::close_code::normal, ec);
    } catch (const std::exception&) {
        // Client closed connection
    }
}

struct ControlPlaneServer::RequestContext {
    http::request<http::string_body>& req;
    tcp::socket& socket;
    const std::string& path;
    QueryMap& query;
    const std::string& cors;
    const std::string& cookieHeader;
    AuthPrincipal principal;

    void send(http::response<http::string_body> res);
    bool parseBody(nlohmann::json& out);
    bool queryInt(std::string_view key, int64_t fallback, int64_t minVal, int64_t maxVal,
                  int64_t& out);
    bool queryDouble(std::string_view key, double fallback, double& out);
    bool requireScope(const std::string& scope);
};

void ControlPlaneServer::RequestContext::send(http::response<http::string_body> res) {
    res.keep_alive(false);
    boost::system::error_code ec;
    http::write(socket, res, ec);
}

bool ControlPlaneServer::RequestContext::parseBody(nlohmann::json& out) {
    if (req.body().empty()) {
        out = nlohmann::json::object();
        return true;
    }
    auto parsed = nlohmann::json::parse(req.body(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, cors));
        return false;
    }
    out = std::move(parsed);
    return true;
}

bool ControlPlaneServer::RequestContext::queryInt(std::string_view key, int64_t fallback,
                                                  int64_t minVal, int64_t maxVal,
                                                  int64_t& out) {
    const auto it = query.find(std::string(key));
    if (it == query.end()) {
        out = fallback;
        return true;
    }
    int64_t value = 0;
    const std::string& text = it->second;
    const auto [ptr, errc] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (errc != std::errc{} || ptr != text.data() + text.size()) {
        send(makeJsonResp(http::status::bad_request,
                          {{"error", "invalid_query_param"}, {"param", std::string(key)}}, cors));
        return false;
    }
    out = std::clamp(value, minVal, maxVal);
    return true;
}

bool ControlPlaneServer::RequestContext::queryDouble(std::string_view key, double fallback,
                                                     double& out) {
    const auto it = query.find(std::string(key));
    if (it == query.end()) {
        out = fallback;
        return true;
    }
    double value = 0.0;
    const std::string& text = it->second;
    const auto [ptr, errc] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (errc != std::errc{} || ptr != text.data() + text.size()) {
        send(makeJsonResp(http::status::bad_request,
                          {{"error", "invalid_query_param"}, {"param", std::string(key)}}, cors));
        return false;
    }
    out = value;
    return true;
}

bool ControlPlaneServer::RequestContext::requireScope(const std::string& scope) {
    if (!principal.hasScope(scope)) {
        send(makeJsonResp(http::status::forbidden,
                          {{"error", "forbidden"}, {"requiredScope", scope}}, cors));
        return false;
    }
    return true;
}

void ControlPlaneServer::handleConnection(tcp::socket socket) {
    try {
        beast::flat_buffer buffer;
        http::request_parser<http::string_body> parser;
        parser.body_limit(64 * 1024 * 1024);

        boost::system::error_code ec;
        http::read(socket, buffer, parser, ec);
        if (ec) return;

        auto req = parser.release();
        m_httpRequestsTotal.fetch_add(1, std::memory_order_relaxed);

        const std::string rawTarget = std::string(req.target());
        std::string path = rawTarget;
        std::string queryStr;
        if (auto qpos = rawTarget.find('?'); qpos != std::string::npos) {
            path = rawTarget.substr(0, qpos);
            queryStr = rawTarget.substr(qpos + 1);
        }
        auto query = parseQuery(queryStr);
        const std::string origin = std::string(req[http::field::origin]);
        const std::string cors = buildCorsOrigin(m_cfg, origin);
        const std::string authHeader = std::string(req[http::field::authorization]);
        const std::string cookieHeader = std::string(req[http::field::cookie]);

        // Handle WebSocket upgrade (query token is allowed for WS only).
        if (websocket::is_upgrade(req)) {
            static const std::regex wsEventsRe("^/v1/ws/events$");
            if (std::regex_match(path, wsEventsRe)) {
                handleWsEventsUpgrade(std::move(socket), req, query, authHeader, cors);
                return;
            }
            static const std::regex wsRe("^/v1/ws/deployments/([^/]+)/overlay$");
            std::smatch m;
            if (std::regex_match(path, m, wsRe)) {
                handleWsOverlayUpgrade(std::move(socket), req, m[1].str(), query, authHeader, cors);
                return;
            }
            static const std::regex wsStreamRe("^/v1/ws/streams/([^/]+)/preview$");
            if (std::regex_match(path, m, wsStreamRe)) {
                handleWsStreamPreviewUpgrade(std::move(socket), req, m[1].str(), query, authHeader,
                                             cors);
                return;
            }
        }

        RequestContext ctx{
            .req = req,
            .socket = socket,
            .path = path,
            .query = query,
            .cors = cors,
            .cookieHeader = cookieHeader,
            .principal = AuthPrincipal{},
        };

        if (handlePublicRoutes(ctx)) return;

        // Everything below requires auth
        // Query-string bearer tokens are rejected on normal routes; only the
        // WebSocket handshake paths (handled above) and /v1/auth/me (compat)
        // accept ?token=. Prefer Authorization: Bearer.
        ctx.principal = authenticate(
            authHeader, path == "/v1/auth/me" ? queryValue(query, "token") : "");
        if (!ctx.principal.authenticated) {
            ctx.send(makeJsonResp(http::status::unauthorized, {{"error", "unauthorized"}}, cors));
            return;
        }

        if (handleAccountAdminRoutes(ctx)) return;
        if (handleSettingsRoutes(ctx)) return;
        if (handlePackRoutes(ctx)) return;
        if (handleModelRoutes(ctx)) return;
        if (handlePipelineRoutes(ctx)) return;
        if (handleDatasetRoutes(ctx)) return;
        if (handleEvaluationRoutes(ctx)) return;
        if (handleTrainingAlgorithmRoutes(ctx)) return;
        if (handleTrainingRoutes(ctx)) return;
        if (handleDeploymentRoutes(ctx)) return;
        if (handleEventRoutes(ctx)) return;
        if (handleHardExampleExportRoutes(ctx)) return;
        if (handleStreamRoutes(ctx)) return;
        if (handleMediaAssetRoutes(ctx)) return;
        if (handlePolicyTriggerRoutes(ctx)) return;
        if (handleDeviceRoutes(ctx)) return;

        ctx.send(makeJsonResp(http::status::not_found,
                              {{"error", "route_not_found"}, {"path", ctx.path}}, ctx.cors));
    } catch (const nlohmann::json::exception& e) {
        spdlog::warn("HTTP JSON validation error: {}", e.what());
        try {
            auto r = makeJsonResp(http::status::bad_request,
                                  {{"error", "invalid_json"}, {"detail", e.what()}});
            boost::system::error_code ec;
            http::write(socket, r, ec);
        } catch (...) {
        }
    } catch (const std::exception& e) {
        spdlog::error("HTTP request error: {}", e.what());
        try {
            auto r = makeJsonResp(http::status::internal_server_error,
                                  {{"error", "internal_error"}, {"detail", e.what()}});
            boost::system::error_code ec;
            http::write(socket, r, ec);
        } catch (...) {
        }
    }
}


bool ControlPlaneServer::handlePublicRoutes(RequestContext& rc) {
    // CORS preflight
    if (rc.req.method() == http::verb::options) {
        http::response<http::string_body> res{http::status::no_content, 11};
        if (!rc.cors.empty()) {
            res.set(http::field::access_control_allow_origin, rc.cors);
            res.set(http::field::access_control_allow_credentials, "true");
            res.set(http::field::access_control_allow_headers, "Authorization, Content-Type");
            res.set(http::field::access_control_allow_methods,
                    "GET, POST, PUT, PATCH, DELETE, OPTIONS");
        }
        res.prepare_payload();
        rc.send(std::move(res));
        return true;
    }

    // Signed media file serving (playlist, segments, init, thumbnails)
    if (rc.req.method() == http::verb::get) {
        static const std::regex mediaRe("^/v1/media/([^/]+)/([^/]+)/(.+)$");
        std::smatch mm;
        if (std::regex_match(rc.path, mm, mediaRe)) {
            const std::string assetId = mm[1].str();
            const std::string token = mm[2].str();
            const std::string rel = urlDecode(mm[3].str());
            if (!verifyMediaToken(assetId, token)) {
                rc.send(makeJsonResp(http::status::unauthorized,
                                     {{"error", "invalid_media_token"}}, rc.cors));
                return true;
            }
            auto asset = m_store.findMediaAsset(assetId);
            const std::string playlistPath =
                asset ? asset->value("playlistPath", "") : std::string();
            if (!asset || playlistPath.empty()) {
                rc.send(makeJsonResp(http::status::not_found,
                                     {{"error", "asset_not_found"}}, rc.cors));
                return true;
            }
            const std::filesystem::path root =
                std::filesystem::path(playlistPath).parent_path();
            std::error_code ec;
            const auto canonRoot = std::filesystem::weakly_canonical(root, ec);
            const auto target = std::filesystem::weakly_canonical(root / rel, ec);
            const std::string rootStr = canonRoot.string();
            const std::string targetStr = target.string();
            const bool safe = targetStr.rfind(rootStr + "/", 0) == 0;
            if (!safe || !std::filesystem::is_regular_file(target, ec)) {
                rc.send(makeJsonResp(http::status::not_found,
                                     {{"error", "media_file_not_found"}}, rc.cors));
                return true;
            }
            std::ifstream in(target, std::ios::binary);
            std::string bytes((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
            const std::string ext = target.extension().string();
            std::string ct = "application/octet-stream";
            if (ext == ".m3u8") ct = "application/vnd.apple.mpegurl";
            else if (ext == ".mp4" || ext == ".m4s") ct = "video/mp4";
            else if (ext == ".jpg" || ext == ".jpeg") ct = "image/jpeg";
            else if (ext == ".webp") ct = "image/webp";
            rc.send(makeBinaryResp(http::status::ok, ct, std::move(bytes), "", rc.cors));
            return true;
        }
    }

    // Public endpoints
    if (rc.req.method() == http::verb::get && rc.path == "/health") {
        rc.send(makeJsonResp(http::status::ok,
                          {{"status", "ok"},
                           {"service", "framedag_control_plane"},
                           {"stats", m_store.getStats()}},
                          rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/metrics") {
        auto stats = m_store.getStats();
        std::ostringstream oss;
        oss << "# TYPE framedag_http_requests_total counter\n"
            << "framedag_http_requests_total " << m_httpRequestsTotal.load() << "\n"
            << "# TYPE framedag_events_received_total counter\n"
            << "framedag_events_received_total " << m_eventsReceivedTotal.load() << "\n"
            << "# TYPE framedag_events_notified_total counter\n"
            << "framedag_events_notified_total " << m_eventsNotifiedTotal.load() << "\n"
            << "# TYPE framedag_ws_clients_active gauge\n"
            << "framedag_ws_clients_active " << m_wsClientsActive.load() << "\n"
            << "# TYPE framedag_models_total gauge\n"
            << "framedag_models_total " << stats.value("models", 0) << "\n"
            << "# TYPE framedag_pipelines_total gauge\n"
            << "framedag_pipelines_total " << stats.value("pipelines", 0) << "\n"
            << "# TYPE framedag_deployments_active gauge\n"
            << "framedag_deployments_active " << stats.value("activeDeployments", 0) << "\n"
            << "# TYPE framedag_workers_total gauge\n"
            << "framedag_workers_total " << stats.value("workers", 0) << "\n"
            << "# TYPE framedag_hard_examples_total gauge\n"
            << "framedag_hard_examples_total " << stats.value("hardExamples", 0) << "\n"
            << "# TYPE framedag_media_recordings_total gauge\n"
            << "framedag_media_recordings_total " << stats.value("mediaRecordings", 0) << "\n"
            << "# TYPE framedag_media_assets_total gauge\n"
            << "framedag_media_assets_total " << stats.value("mediaAssets", 0) << "\n"
            << "# TYPE framedag_media_clips_total gauge\n"
            << "framedag_media_clips_total " << stats.value("mediaClips", 0) << "\n";
        for (const auto& w : m_store.listWorkers()) {
            oss << "framedag_worker_fps{worker_id=\"" << w.id << "\"} " << w.totalFps << "\n";
        }
        rc.send(makeBinaryResp(http::status::ok, "text/plain; version=0.0.4", oss.str(), "",
                            rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/.well-known/jwks.json") {
        rc.send(makeJsonResp(http::status::ok,
                          {{"keys", nlohmann::json::array({m_jwtKey.toPublicJwk()})}}, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/auth/config") {
        nlohmann::json oidcCfg = {{"enabled", m_oidcJwks != nullptr && !m_cfg.oidcClientId.empty()}};
        if (!m_cfg.oidcIssuer.empty()) {
            oidcCfg["issuer"] = m_cfg.oidcIssuer;
            oidcCfg["clientId"] = m_cfg.oidcClientId;
            oidcCfg["redirectUri"] = m_cfg.oidcRedirectUri;
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"passwordLogin", true},
                           {"apiKeyPrefix", "framedag_sk_"},
                           {"availableScopes", kAllAdminScopes},
                           {"oidc", oidcCfg}},
                          rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/login") {
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string username = body.value("username", "");
        const std::string password = body.value("password", "");
        auto user = m_store.findUserByUsername(username);
        if (!user || !framedag_auth::verifyPasswordScrypt(password, user->passwordHash)) {
            if (!m_store.appendAuditLog(username.empty() ? "unknown" : username, "user",
                                   "auth.login", "session", "denied", "invalid_credentials")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "invalid_credentials"}}, rc.cors));
            return true;
        }
        const std::string accessToken =
            issueAccessToken(user->id, user->username, user->role, kAllAdminScopes);
        const std::string cookie = createRefreshCookie(user->id);
        if (!m_store.appendAuditLog(user->username, "user", "auth.login", "session", "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"accessToken", accessToken},
                           {"expiresIn", m_cfg.accessTokenTtl.count()},
                           {"user",
                            {{"id", user->id},
                             {"username", user->username},
                             {"role", user->role},
                             {"scopes", kAllAdminScopes}}}},
                          rc.cors, cookie));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/refresh") {
        const std::string rawTok = extractCookie(rc.cookieHeader, "framedag_refresh");
        if (rawTok.empty()) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "missing_refresh_cookie"}}, rc.cors));
            return true;
        }
        const std::string hash = framedag_auth::sha256Hex(rawTok);
        auto sess = m_store.findRefreshSessionByHash(hash);
        if (!sess) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "invalid_refresh_token"}}, rc.cors));
            return true;
        }
        if (sess->revoked || sess->expiresAt <= nowSec()) {
            if (!m_store.revokeRefreshFamily(sess->familyId)) {
                spdlog::warn("Persistence operation failed: {}", "revokeRefreshFamily");
            }
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "refresh_token_revoked_or_expired"}}, rc.cors,
                              buildSetRefreshCookie("", 0)));
            return true;
        }
        auto user = m_store.findUserById(sess->userId);
        if (!user) {
            rc.send(makeJsonResp(http::status::unauthorized, {{"error", "user_not_found"}}, rc.cors));
            return true;
        }
        if (!m_store.revokeRefreshSession(sess->id)) {
            spdlog::warn("Persistence operation failed: {}", "revokeRefreshSession");
        }
        const std::string newCookie = createRefreshCookie(user->id, sess->familyId);
        const std::string accessToken =
            issueAccessToken(user->id, user->username, user->role, kAllAdminScopes);
        rc.send(makeJsonResp(http::status::ok,
                          {{"accessToken", accessToken},
                           {"expiresIn", m_cfg.accessTokenTtl.count()},
                           {"user",
                            {{"id", user->id},
                             {"username", user->username},
                             {"role", user->role},
                             {"scopes", kAllAdminScopes}}}},
                          rc.cors, newCookie));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/logout") {
        const std::string rawTok = extractCookie(rc.cookieHeader, "framedag_refresh");
        if (!rawTok.empty()) {
            auto sess = m_store.findRefreshSessionByHash(framedag_auth::sha256Hex(rawTok));
            if (sess) m_store.revokeRefreshFamily(sess->familyId);
        }
        rc.send(makeJsonResp(http::status::ok, {{"ok", true}}, rc.cors,
                          buildSetRefreshCookie("", 0)));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/auth/oidc/exchange") {
        if (!m_oidcJwks) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "oidc_not_configured"}},
                              rc.cors));
            return true;
        }
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string code = body.value("code", "");
        const std::string codeVerifier = body.value("codeVerifier", "");
        const std::string redirectUri = body.value("redirectUri", m_cfg.oidcRedirectUri);
        std::string discErr;
        auto disc = m_oidcJwks->discovery(discErr);
        if (!disc || disc->tokenEndpoint.empty()) {
            rc.send(makeJsonResp(http::status::bad_gateway,
                              {{"error", "oidc_discovery_failed"}, {"detail", discErr}}, rc.cors));
            return true;
        }
        std::vector<std::pair<std::string, std::string>> form = {
            {"grant_type", "authorization_code"},
            {"code", code},
            {"client_id", m_cfg.oidcClientId},
            {"redirect_uri", redirectUri},
        };
        if (!codeVerifier.empty()) form.emplace_back("code_verifier", codeVerifier);
        if (!m_cfg.oidcClientSecret.empty())
            form.emplace_back("client_secret", m_cfg.oidcClientSecret);
        auto tokRes =
            framedag_auth::httpPostFormJson(disc->tokenEndpoint, form, 4000, m_cfg.oidcTlsVerify);
        if (!tokRes.ok || !tokRes.body.contains("id_token")) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "oidc_exchange_failed"}, {"detail", tokRes.error}},
                              rc.cors));
            return true;
        }
        const std::string idToken = tokRes.body.value("id_token", "");
        framedag_auth::JwtVerifyOptions vopts;
        vopts.expectedIssuer = m_cfg.oidcIssuer;
        vopts.expectedAudience = m_cfg.oidcClientId;
        nlohmann::json claims;
        std::string verr;
        if (!m_oidcJwks->verifyJwt(idToken, vopts, claims, verr)) {
            rc.send(makeJsonResp(http::status::unauthorized,
                              {{"error", "invalid_id_token"}, {"detail", verr}}, rc.cors));
            return true;
        }
        const std::string uname =
            claims.value("preferred_username", claims.value("email", claims.value("sub", "oidc")));
        const std::string uid = "oidc_" + framedag_auth::sha256Hex(uname).substr(0, 12);
        if (!m_store.upsertUser(uid, uname, "oidc-external", "admin")) {
            spdlog::warn("Persistence operation failed: {}", "upsertUser");
        }
        const std::string accessToken = issueAccessToken(uid, uname, "admin", kAllAdminScopes);
        const std::string cookie = createRefreshCookie(uid);
        if (!m_store.appendAuditLog(uname, "oidc", "auth.oidc_login", "session", "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"accessToken", accessToken},
                           {"expiresIn", m_cfg.accessTokenTtl.count()},
                           {"user",
                            {{"id", uid},
                             {"username", uname},
                             {"role", "admin"},
                             {"scopes", kAllAdminScopes}}}},
                          rc.cors, cookie));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleAccountAdminRoutes(RequestContext& rc) {
    if (rc.req.method() == http::verb::get && rc.path == "/v1/auth/me") {
        rc.send(makeJsonResp(http::status::ok,
                          {{"subject", rc.principal.subject},
                           {"actorType", rc.principal.actorType},
                           {"role", rc.principal.role},
                           {"scopes", rc.principal.scopes}},
                          rc.cors));
        return true;
    }

    // API Keys
    if (rc.req.method() == http::verb::get && rc.path == "/v1/api-keys") {
        if (!rc.requireScope("keys:manage")) return true;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& k : m_store.listApiKeys()) {
            arr.push_back({
                {"id", k.id},
                {"name", k.name},
                {"prefix", k.prefix},
                {"scopes", k.scopes},
                {"expiresAt", k.expiresAt},
                {"revoked", k.revoked},
                {"lastUsedAt", k.lastUsedAt},
                {"createdBy", k.createdBy},
                {"createdAt", k.createdAt},
            });
        }
        rc.send(makeJsonResp(http::status::ok, {{"keys", arr}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/api-keys") {
        if (!rc.requireScope("keys:manage")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        auto gen = framedag_auth::generateApiKey();
        ApiKeyRecord rec;
        rec.id = gen.id;
        rec.name = body.value("name", "api-key");
        rec.prefix = gen.prefix;
        rec.secretHash = gen.secretHash;
        if (body.contains("scopes") && body["scopes"].is_array()) {
            for (const auto& s : body["scopes"]) {
                if (s.is_string()) rec.scopes.push_back(s.get<std::string>());
            }
        } else {
            rec.scopes = {"pipelines:read", "models:read", "events:read"};
        }
        const int ttlDays = body.value("expiresInDays", 0);
        rec.expiresAt = ttlDays > 0 ? (nowSec() + static_cast<int64_t>(ttlDays) * 86400) : 0;
        rec.createdBy = rc.principal.subject;
        rec.createdAt = nowSec();
        if (!m_store.insertApiKey(rec)) {
            spdlog::warn("Persistence operation failed: {}", "insertApiKey");
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "api_key.create",
                               rec.prefix, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created,
                          {{"id", rec.id},
                           {"name", rec.name},
                           {"prefix", rec.prefix},
                           {"key", gen.fullKey},
                           {"scopes", rec.scopes},
                           {"expiresAt", rec.expiresAt}},
                          rc.cors));
        return true;
    }
    {
        static const std::regex keyDelRe("^/v1/api-keys/([^/]+)$");
        std::smatch m;
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, keyDelRe)) {
            if (!rc.requireScope("keys:manage")) return true;
            const bool ok = m_store.revokeApiKey(m[1].str());
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "api_key.revoke",
                                   m[1].str(), ok ? "ok" : "not_found")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                              {{"ok", ok}}, rc.cors));
            return true;
        }
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/audit-logs") {
        if (!rc.requireScope("audit:read")) return true;
        int64_t limit = 100;
        if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok, {{"logs", m_store.listAuditLogs(static_cast<int>(limit))}}, rc.cors));
        return true;
    }

    // Workers & Operators
    if (rc.req.method() == http::verb::get && rc.path == "/v1/workers") {
        if (!rc.requireScope("workers:read")) return true;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& w : m_store.listWorkers()) {
            arr.push_back({
                {"id", w.id},
                {"host", w.host},
                {"grpcPort", w.grpcPort},
                {"cpuCores", w.cpuCores},
                {"memoryTotalMb", w.memoryTotalMb},
                {"gpuInfo", w.gpuInfo},
                {"backends", w.backends},
                {"operatorCount", w.operators.size()},
                {"cpuLoad", w.cpuLoad},
                {"activeDeployments", w.activeDeployments},
                {"totalFps", w.totalFps},
                {"uptimeSec", w.uptimeSec},
                {"status", w.status},
                {"lastSeenMs", w.lastSeenMs},
            });
        }
        rc.send(makeJsonResp(http::status::ok, {{"workers", arr}}, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/operators") {
        if (!rc.requireScope("pipelines:read")) return true;
        nlohmann::json ops = nlohmann::json::array();
        std::unordered_map<std::string, size_t> indexByTypeId;
        auto markModelSelectPorts = [](nlohmann::json& op, const std::string& taskHint) {
            if (!op.is_object() || !op.contains("inputPorts") || !op["inputPorts"].is_array()) {
                return;
            }
            for (auto& port : op["inputPorts"]) {
                if (!port.is_object()) continue;
                const std::string pname = port.value("name", "");
                if (pname == "model_id" || pname == "model") {
                    nlohmann::json ui = (port.contains("ui") && port["ui"].is_object())
                                            ? port["ui"]
                                            : nlohmann::json::object();
                    if (!ui.contains("widget")) ui["widget"] = "model_select";
                    if (!taskHint.empty() && !ui.contains("task")) ui["task"] = taskHint;
                    port["ui"] = std::move(ui);
                }
            }
        };
        for (const auto& w : m_store.listWorkers()) {
            if (w.operators.is_array()) {
                for (const auto& op : w.operators) {
                    const std::string tid = op.value("typeId", "");
                    if (!tid.empty() && !indexByTypeId.count(tid)) {
                        nlohmann::json copy = op;
                        markModelSelectPorts(copy, "");
                        indexByTypeId[tid] = ops.size();
                        ops.push_back(std::move(copy));
                    }
                }
            }
        }
        for (const auto& pack : m_store.listPacks()) {
            if (!pack.is_object() || !pack.value("enabled", true)) continue;
            const auto manifest = pack.value("manifest", nlohmann::json::object());
            if (!manifest.contains("operators") || !manifest["operators"].is_array()) continue;
            const std::string packId = pack.value("id", "");
            const std::string packName = pack.value("name", packId);
            const std::string packVersion = pack.value("version", "");
            for (const auto& op : manifest["operators"]) {
                if (!op.is_object()) continue;
                const std::string opId = op.value("id", "");
                if (opId.empty()) continue;
                const std::string opTask = op.value("task", "");
                auto idxIt = indexByTypeId.find(opId);
                if (idxIt != indexByTypeId.end()) {
                    auto& existing = ops[idxIt->second];
                    existing["packId"] = packId;
                    existing["packName"] = packName;
                    existing["packVersion"] = packVersion;
                    if (!opTask.empty()) existing["task"] = opTask;
                    markModelSelectPorts(existing, opTask);
                } else if (!op.value("entry", "").empty() ||
                           (op.contains("implementations") && op["implementations"].is_array() &&
                            !op["implementations"].empty())) {
                    nlohmann::json desc = buildPackOperatorDescriptor(pack, op);
                    indexByTypeId[opId] = ops.size();
                    ops.push_back(std::move(desc));
                }
            }
        }
        const nlohmann::json executionProfiles = nlohmann::json::array({
            {{"id", "auto_best"}, {"label", "Auto Best"}, {"description", "Selects the highest-priority backend available on the target worker matching the model format."}},
            {{"id", "nvidia_trt_fp16"}, {"label", "TensorRT FP16"}, {"description", "Prefers TensorRT native plugins and engine artifacts."}},
            {{"id", "intel_ov"}, {"label", "OpenVINO"}, {"description", "Prefers OpenVINO native plugins and IR/ONNX artifacts."}},
            {{"id", "cpu_ort"}, {"label", "ONNX Runtime (CPU)"}, {"description", "Prefers ONNX Runtime native plugins."}},
            {{"id", "python_debug"}, {"label", "Python Sandbox"}, {"description", "Prefers Python operator implementations for rapid prototyping and debugging."}},
        });
        rc.send(makeJsonResp(http::status::ok,
                             {{"operators", ops}, {"executionProfiles", executionProfiles}},
                             rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/overview") {
        if (!rc.requireScope("pipelines:read")) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"stats", m_store.getStats()},
                           {"workers", m_store.listWorkers().size()}},
                          rc.cors));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleSettingsRoutes(RequestContext& rc) {
    if (rc.req.method() == http::verb::get && rc.path == "/v1/settings/framedag") {
        if (!rc.requireScope("settings:manage")) return true;
        rc.send(makeJsonResp(http::status::ok, framedagConfigJson(), rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::put && rc.path == "/v1/settings/framedag") {
        if (!rc.requireScope("settings:manage")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }
        if (body.contains("enabled") && !body["enabled"].is_boolean()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_enabled"}}, rc.cors));
            return true;
        }
        if (body.contains("managementUrl") && !body["managementUrl"].is_string()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_management_url"}}, rc.cors));
            return true;
        }
        if (body.contains("apiKey") && !body["apiKey"].is_string()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_api_key"}}, rc.cors));
            return true;
        }
        if (body.contains("clearApiKey") && !body["clearApiKey"].is_boolean()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_clear_api_key"}},
                                 rc.cors));
            return true;
        }
        auto trim = [](std::string v) {
            const auto begin = v.find_first_not_of(" \t\r\n");
            if (begin == std::string::npos) return std::string();
            const auto end = v.find_last_not_of(" \t\r\n");
            return v.substr(begin, end - begin + 1);
        };
        const auto oldCfg = framedagConfigSnapshot();
        FramedagRuntimeConfig cfg = oldCfg;
        if (body.contains("enabled")) cfg.enabled = body["enabled"].get<bool>();
        if (body.contains("managementUrl")) cfg.managementUrl = trim(body["managementUrl"].get<std::string>());
        while (cfg.managementUrl.size() > 8 && cfg.managementUrl.back() == '/') {
            cfg.managementUrl.pop_back();
        }
        if (!cfg.managementUrl.empty() &&
            !parseFrameDagUrl(cfg.managementUrl, "/health").valid) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_management_url"}}, rc.cors));
            return true;
        }
        if (cfg.enabled && cfg.managementUrl.empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "management_url_required"}}, rc.cors));
            return true;
        }
        bool keyChanged = false;
        if (body.contains("clearApiKey") && body["clearApiKey"].get<bool>()) {
            if (!cfg.apiKey.empty()) keyChanged = true;
            cfg.apiKey.clear();
        }
        if (body.contains("apiKey") && !body["apiKey"].get<std::string>().empty()) {
            cfg.apiKey = body["apiKey"].get<std::string>();
            keyChanged = true;
        }
        if (body.contains("requestTimeoutMs")) {
            if (!body["requestTimeoutMs"].is_number_integer()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_request_timeout"}}, rc.cors));
                return true;
            }
            const int64_t timeout = body["requestTimeoutMs"].get<int64_t>();
            if (timeout < 500 || timeout > 120000) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_request_timeout"}}, rc.cors));
                return true;
            }
            cfg.requestTimeoutMs = static_cast<int>(timeout);
        }
        cfg.updatedAtMs = nowMs();
        cfg.updatedBy = rc.principal.subject;
        if (keyChanged) cfg.apiKeyUpdatedAtMs = cfg.updatedAtMs;
        std::string persistErr;
        if (!persistFramedagRuntimeConfig(cfg, persistErr)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}, {"detail", persistErr}}, rc.cors));
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(m_framedagConfigMutex);
            m_framedagConfig = cfg;
        }
        const bool endpointChanged =
            oldCfg.managementUrl != cfg.managementUrl || oldCfg.apiKey != cfg.apiKey;
        if (endpointChanged) {
            clearFramedagSubscriptions(true, &oldCfg);
        } else if (!oldCfg.enabled && cfg.enabled) {
            clearFramedagSubscriptions(false, nullptr);
        }
        if (cfg.enabled) notifyFramedagReconcile();
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                    "settings.framedag.update", "framedag.integration", "ok",
                                    std::string("enabled=") + (cfg.enabled ? "true" : "false") +
                                        " url=" + cfg.managementUrl)) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::ok, framedagConfigJson(), rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/framedag/test-connection") {
        if (!rc.requireScope("settings:manage")) return true;
        nlohmann::json body = nlohmann::json::object();
        if (!rc.req.body().empty()) {
            if (!rc.parseBody(body)) return true;
            if (!body.is_object()) {
                rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}},
                                     rc.cors));
                return true;
            }
        }
        auto trim = [](std::string v) {
            const auto begin = v.find_first_not_of(" \t\r\n");
            if (begin == std::string::npos) return std::string();
            const auto end = v.find_last_not_of(" \t\r\n");
            return v.substr(begin, end - begin + 1);
        };
        bool custom = false;
        FramedagRuntimeConfig cfg = framedagConfigSnapshot();
        if (body.contains("managementUrl")) {
            if (!body["managementUrl"].is_string()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_management_url"}}, rc.cors));
                return true;
            }
            cfg.managementUrl = trim(body["managementUrl"].get<std::string>());
            while (cfg.managementUrl.size() > 8 && cfg.managementUrl.back() == '/') {
                cfg.managementUrl.pop_back();
            }
            custom = true;
        }
        if (body.contains("apiKey")) {
            if (!body["apiKey"].is_string()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_api_key"}}, rc.cors));
                return true;
            }
            if (!body["apiKey"].get<std::string>().empty()) {
                cfg.apiKey = body["apiKey"].get<std::string>();
                custom = true;
            }
        }
        if (cfg.managementUrl.empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "management_url_required"}}, rc.cors));
            return true;
        }
        if (!parseFrameDagUrl(cfg.managementUrl, "/health").valid) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_management_url"}}, rc.cors));
            return true;
        }
        std::string err;
        auto result = probeFramedagConnection(cfg, err, !custom);
        rc.send(makeJsonResp(http::status::ok, result, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/framedag/sessions") {
        if (!rc.requireScope("streams:read")) return true;
        std::string cfgErr;
        if (!ensureFramedagConfigured(cfgErr)) {
            rc.send(makeJsonResp(http::status::service_unavailable,
                                 {{"error", "framedag_not_configured"}, {"detail", cfgErr}},
                                 rc.cors));
            return true;
        }
        int status = 0;
        std::string err;
        auto result = framedagRequest("GET", "/v1/sessions?page=1&per_page=100",
                                      nlohmann::json::object(), status, err);
        if (status < 200 || status >= 300) {
            const auto errCode = (status == 401 || status == 403) ? "framedag_auth_failed"
                                                                  : "framedag_unavailable";
            rc.send(makeJsonResp(http::status::bad_gateway,
                                 {{"error", errCode}, {"detail", err}}, rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok,
                             {{"sessions", result.is_array() ? result : nlohmann::json::array()}},
                             rc.cors));
        return true;
    }

    {
        static const std::regex fdsMediaRe("^/v1/framedag/sessions/([^/]+)/media-streams$");
        std::smatch fm;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, fm, fdsMediaRe)) {
            if (!rc.requireScope("streams:read")) return true;
            std::string cfgErr;
            if (!ensureFramedagConfigured(cfgErr)) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                     {{"error", "framedag_not_configured"}, {"detail", cfgErr}},
                                     rc.cors));
                return true;
            }
            const std::string sessionId = fm[1].str();
            int status = 0;
            std::string err;
            auto result = framedagRequest(
                "GET", "/v1/sessions/" + urlEncodePath(sessionId) + "/media-streams",
                nlohmann::json::object(), status, err);
            if (status < 200 || status >= 300) {
                if (status == 404) {
                    rc.send(makeJsonResp(http::status::not_found,
                                         {{"error", "framedag_source_not_found"},
                                          {"detail", err}},
                                         rc.cors));
                    return true;
                }
                const auto errCode = (status == 401 || status == 403)
                                         ? "framedag_auth_failed"
                                         : "framedag_unavailable";
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", errCode}, {"detail", err}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(
                http::status::ok,
                {{"mediaStreams", result.is_array() ? result : nlohmann::json::array()}},
                rc.cors));
            return true;
        }
    }

    return false;
}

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

bool ControlPlaneServer::handlePipelineRoutes(RequestContext& rc) {
    // Custom Python operator definitions (used by python.custom_op nodes)
    {
        static const std::regex customOpRe("^/v1/custom-operators(?:/([^/]+))?$");
        std::smatch m;
        if (std::regex_match(rc.path, m, customOpRe)) {
            const bool item = m[1].matched;
            if (rc.req.method() == http::verb::get && !item) {
                if (!rc.requireScope("pipelines:read")) return true;
                rc.send(makeJsonResp(http::status::ok,
                                  {{"customOperators", m_store.listCustomOperators()}},
                                  rc.cors));
                return true;
            }
            if (rc.req.method() == http::verb::post && !item) {
                if (!rc.requireScope("pipelines:write")) return true;
                nlohmann::json body;
                if (!rc.parseBody(body)) return true;
                const std::string id = body.value("id", body.value("name", ""));
                if (id.empty() || !std::regex_match(id, std::regex("^[A-Za-z_][A-Za-z0-9_.-]{0,63}$"))) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                      {{"error", "invalid_operator_id"}}, rc.cors));
                    return true;
                }
                const std::string source = body.value("source", "");
                if (source.empty() || source.size() > 512 * 1024) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                      {{"error", "invalid_source"}}, rc.cors));
                    return true;
                }
                nlohmann::json op = {
                    {"id", id},
                    {"name", body.value("name", id)},
                    {"description", body.value("description", "")},
                    {"source", source},
                };
                if (!m_store.upsertCustomOperator(op)) {
                    rc.send(makeJsonResp(http::status::internal_server_error,
                                      {{"error", "persist_failed"}}, rc.cors));
                    return true;
                }
                if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                            "custom_operator.upsert", id, "ok")) {
                    spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
                }
                auto saved = m_store.findCustomOperator(id);
                rc.send(makeJsonResp(http::status::ok, saved ? *saved : op, rc.cors));
                return true;
            }
            if (rc.req.method() == http::verb::get && item) {
                if (!rc.requireScope("pipelines:read")) return true;
                auto op = m_store.findCustomOperator(m[1].str());
                if (!op) {
                    rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                    return true;
                }
                rc.send(makeJsonResp(http::status::ok, *op, rc.cors));
                return true;
            }
            if (rc.req.method() == http::verb::delete_ && item) {
                if (!rc.requireScope("pipelines:write")) return true;
                const bool ok = m_store.deleteCustomOperator(m[1].str());
                rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                                  {{"ok", ok}}, rc.cors));
                return true;
            }
        }
    }
    // Pipelines
    if (rc.req.method() == http::verb::get && rc.path == "/v1/pipelines") {
        if (!rc.requireScope("pipelines:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"pipelines", m_store.listPipelines()}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/pipelines") {
        if (!rc.requireScope("pipelines:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string id = body.value("id", "pipe_" + framedag_auth::randomHex(6));
        auto dag = body.contains("dag") ? body["dag"] : body;
        framedag_core::DagSpec parsed;
        std::string verr;
        if (!framedag_core::DagSpec::parseAndValidate(dag, parsed, verr)) {
            rc.send(makeJsonResp(http::status::bad_request,
                              {{"error", "invalid_dag"}, {"detail", verr}}, rc.cors));
            return true;
        }
        nlohmann::json doc = {
            {"id", id},
            {"name", body.value("name", parsed.name.empty() ? id : parsed.name)},
            {"description", body.value("description", "")},
            {"dag", dag},
        };
        if (!m_store.insertPipeline(doc, body.value("note", "created"))) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "pipeline_exists"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "pipeline.create", id,
                               "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created, *m_store.findPipeline(id), rc.cors));
        return true;
    }
    {
        static const std::regex pipeVerRe("^/v1/pipelines/([^/]+)/versions(?:/([^/]+))?$");
        std::smatch vm;
        if (rc.req.method() == http::verb::get &&
            std::regex_match(rc.path, vm, pipeVerRe)) {
            if (!rc.requireScope("pipelines:read")) return true;
            const std::string pipelineId = vm[1].str();
            if (!m_store.findPipeline(pipelineId)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (!vm[2].matched) {
                rc.send(makeJsonResp(http::status::ok,
                                     {{"versions", m_store.listPipelineVersions(pipelineId)}},
                                     rc.cors));
                return true;
            }
            auto ver = m_store.findPipelineVersion(pipelineId, vm[2].str());
            if (!ver) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "version_not_found"}},
                                     rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *ver, rc.cors));
            return true;
        }
    }
    {
        static const std::regex pipeRe("^/v1/pipelines/([^/]+)$");
        static const std::regex pipeDbgRe("^/v1/pipelines/([^/]+)/debug-frame$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, pipeRe)) {
            if (!rc.requireScope("pipelines:read")) return true;
            auto p = m_store.findPipeline(m[1].str());
            if (!p) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *p, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::put && std::regex_match(rc.path, m, pipeRe)) {
            if (!rc.requireScope("pipelines:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            auto existing = m_store.findPipeline(m[1].str());
            if (!existing) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            auto dag = body.contains("dag") ? body["dag"] : (*existing)["dag"];
            framedag_core::DagSpec parsed;
            std::string verr;
            if (!framedag_core::DagSpec::parseAndValidate(dag, parsed, verr)) {
                rc.send(makeJsonResp(http::status::bad_request,
                                  {{"error", "invalid_dag"}, {"detail", verr}}, rc.cors));
                return true;
            }
            if (!m_store.updatePipeline(
                m[1].str(), body.value("name", existing->value("name", "")),
                body.value("description", existing->value("description", "")), dag.dump(),
                body.value("note", "updated"))) {
                spdlog::warn("Persistence operation failed: {}", "updatePipeline");
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "pipeline.update",
                                   m[1].str(), "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findPipeline(m[1].str()), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, pipeRe)) {
            if (!rc.requireScope("pipelines:write")) return true;
            const bool ok = m_store.deletePipeline(m[1].str());
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, pipeDbgRe)) {
            if (!rc.requireScope("pipelines:read")) return true;
            auto p = m_store.findPipeline(m[1].str());
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            if (!p && !body.contains("dag")) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "pipeline_not_found"}},
                                  rc.cors));
                return true;
            }
            auto w = m_store.pickActiveWorker();
            if (!w) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            std::string imageBytes;
            if (body.contains("imageBase64") && body["imageBase64"].is_string()) {
                auto dec = framedag_auth::base64Decode(body["imageBase64"].get<std::string>());
                if (dec) imageBytes = std::move(*dec);
            }
            const nlohmann::json rawDag = body.contains("dag") ? body["dag"] : (*p)["dag"];
            std::unordered_map<std::string, std::string> origNodeTypes;
            if (rawDag.is_object() && rawDag.contains("nodes") && rawDag["nodes"].is_array()) {
                for (const auto& node : rawDag["nodes"]) {
                    if (node.is_object()) {
                        const std::string nid = node.value("id", "");
                        const std::string ntype = node.value("type", "");
                        if (!nid.empty() && !ntype.empty()) {
                            origNodeTypes[nid] = ntype;
                        }
                    }
                }
            }
            const std::string requestedProfile =
                body.value("executionProfile",
                           rawDag.value("executionProfile", std::string("auto_best")));
            nlohmann::json resolvedRoutes = nlohmann::json::array();
            auto dagJson = prepareDagForExecution(rawDag, m_store, w ? &(*w) : nullptr,
                                                  requestedProfile, &resolvedRoutes);
            auto stub = getWorkerStub(w->host + ":" + std::to_string(w->grpcPort));
            grpc::ClientContext ctx;
            setRpcDeadline(ctx, std::chrono::seconds(30));
            framedag::worker::DebugFrameRequest dreq;
            dreq.set_pipeline_json(dagJson.dump());
            if (!imageBytes.empty()) {
                dreq.set_image_bytes(imageBytes.data(), imageBytes.size());
            }
            for (const auto& [mid, mp] : collectModelPaths()) {
                (*dreq.mutable_model_paths())[mid] = mp;
            }
            framedag::worker::DebugFrameReply drep;
            auto st = stub->DebugSingleFrame(&ctx, dreq, &drep);
            if (!st.ok() || !drep.ok()) {
                rc.send(makeJsonResp(
                    http::status::bad_gateway,
                    {{"error", "debug_frame_failed"},
                     {"detail", st.ok() ? drep.error() : st.error_message()}},
                    rc.cors));
                return true;
            }
            int cacheHits = 0;
            nlohmann::json nodesArr = nlohmann::json::array();
            for (const auto& n : drep.nodes()) {
                nlohmann::json portsArr = nlohmann::json::array();
                for (const auto& p : n.ports()) {
                    portsArr.push_back({
                        {"port", p.port()},
                        {"type", p.type()},
                        {"previewJpegBase64", framedag_auth::base64Encode(p.preview_jpeg())},
                        {"summary", parseJsonSafe(p.summary_json(), nlohmann::json::object())},
                    });
                }
                const auto origIt = origNodeTypes.find(n.node_id());
                const std::string logicalType =
                    (origIt != origNodeTypes.end()) ? origIt->second : n.node_type();
                nlohmann::json nodeAnn = parseJsonSafe(n.annotations_json(), nlohmann::json::object());
                bool isCached = false;
                if (nodeAnn.is_object() && nodeAnn.contains("__debug_cached")) {
                    isCached = nodeAnn["__debug_cached"].is_boolean() &&
                               nodeAnn["__debug_cached"].get<bool>();
                    nodeAnn.erase("__debug_cached");
                }
                if (isCached) ++cacheHits;
                nodesArr.push_back({
                    {"nodeId", n.node_id()},
                    {"nodeType", logicalType},
                    {"durationUs", n.duration_us()},
                    {"cached", isCached},
                    {"previewJpegBase64", framedag_auth::base64Encode(n.preview_jpeg())},
                    {"annotations", std::move(nodeAnn)},
                    {"ports", std::move(portsArr)},
                    {"error", n.error()},
                });
            }
            nlohmann::json eventsArr = nlohmann::json::array();
            for (const auto& e : drep.events()) {
                eventsArr.push_back(protoEventToPublicJson(e));
            }
            rc.send(makeJsonResp(
                http::status::ok,
                {{"ok", true},
                 {"totalDurationUs", drep.total_duration_us()},
                 {"imageWidth", drep.image_width()},
                 {"imageHeight", drep.image_height()},
                 {"cacheHits", cacheHits},
                 {"executionProfile", requestedProfile},
                 {"resolvedRoutes", std::move(resolvedRoutes)},
                 {"nodes", std::move(nodesArr)},
                 {"events", std::move(eventsArr)},
                 {"finalAnnotations",
                  parseJsonSafe(drep.final_annotations_json(), nlohmann::json::object())}},
                rc.cors));
            return true;
        }
    }
    return false;
}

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

bool ControlPlaneServer::handleEvaluationRoutes(RequestContext& rc) {
    static const std::regex evalRe("^/v1/evaluations(?:/([^/]+)(?:/(cancel))?)?$");
    std::smatch m;
    if (!std::regex_match(rc.path, m, evalRe)) return false;
    const bool item = m[1].matched;
    const std::string evalId = item ? m[1].str() : "";
    const std::string action = m[2].matched ? m[2].str() : "";
    if (rc.req.method() == http::verb::get && !item) {
        if (!rc.requireScope("pipelines:read")) return true;
        rc.send(makeJsonResp(http::status::ok,
                             {{"evaluations", m_store.listEvaluations()}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && item) {
        if (!rc.requireScope("pipelines:read")) return true;
        auto ev = m_store.findEvaluation(evalId);
        if (!ev) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok, *ev, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && !item) {
        if (!rc.requireScope("pipelines:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string targetType = body.value("targetType", "pipeline_version");
        if (targetType != "pipeline_version" && targetType != "pipeline") {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "unsupported_target_type"},
                                  {"detail", targetType}}, rc.cors));
            return true;
        }
        const std::string pipelineId = body.value("pipelineId", "");
        auto pipe = m_store.findPipeline(pipelineId);
        if (!pipe) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "pipeline_not_found"}},
                                 rc.cors));
            return true;
        }
        std::string pipelineVersionId = body.value("pipelineVersionId", "");
        nlohmann::json pipeVerDoc;
        if (!pipelineVersionId.empty()) {
            auto pv = m_store.findPipelineVersion(pipelineId, pipelineVersionId);
            if (!pv) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "pipeline_version_not_found"}}, rc.cors));
                return true;
            }
            pipeVerDoc = *pv;
            pipelineVersionId = pipeVerDoc.value("id", "");
        } else {
            auto versions = m_store.listPipelineVersions(pipelineId);
            if (versions.is_array() && !versions.empty()) {
                pipeVerDoc = versions[0];
                pipelineVersionId = pipeVerDoc.value("id", "");
            }
        }
        const std::string datasetId = body.value("datasetId", "");
        if (!m_store.findDataset(datasetId)) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "dataset_not_found"}},
                                 rc.cors));
            return true;
        }
        std::string datasetVersionId = body.value("datasetVersionId", "");
        std::optional<nlohmann::json> dsVersion;
        if (!datasetVersionId.empty()) {
            dsVersion = m_store.findDatasetVersion(datasetVersionId, true);
            if (!dsVersion) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_not_found"}}, rc.cors));
                return true;
            }
            if (dsVersion->value("datasetId", "") != datasetId) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_mismatch"}}, rc.cors));
                return true;
            }
            if (dsVersion->value("status", "") != "frozen") {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_not_frozen"}}, rc.cors));
                return true;
            }
        } else {
            dsVersion = latestFrozenDatasetVersion(m_store, datasetId);
            if (!dsVersion) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_required"}}, rc.cors));
                return true;
            }
            datasetVersionId = dsVersion->value("id", "");
        }
        if (dsVersion->value("task", "classification") != "classification") {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "unsupported_evaluation_task"}}, rc.cors));
            return true;
        }
        const auto labels = dsVersion->value("labels", nlohmann::json::array());
        const auto samples = dsVersion->value("samples", nlohmann::json::array());
        if (!samples.is_array() || samples.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "samples_required"}},
                                 rc.cors));
            return true;
        }
        const std::string id = "eval_" + framedag_auth::randomHex(6);
        const int64_t ts = nowMs();
        const int versionNo = pipeVerDoc.is_object()
                                  ? pipeVerDoc.value("version", pipe->value("version", 1))
                                  : pipe->value("version", 1);
        nlohmann::json doc = {
            {"id", id},
            {"name", body.value("name", pipe->value("name", pipelineId) + " v" +
                                              std::to_string(versionNo))},
            {"targetType", targetType},
            {"targetId", pipelineVersionId.empty() ? pipelineId : pipelineVersionId},
            {"pipelineId", pipelineId},
            {"pipelineVersionId", pipelineVersionId},
            {"datasetId", datasetId},
            {"datasetVersionId", datasetVersionId},
            {"split", body.value("split", "all")},
            {"status", "queued"},
            {"progress", {{"processed", 0}, {"total", samples.size()}}},
            {"metrics", nlohmann::json::object()},
            {"perClass", nlohmann::json::object()},
            {"confusionMatrix", nlohmann::json::object()},
            {"samples", nlohmann::json::array()},
            {"error", ""},
            {"createdAt", ts},
            {"updatedAt", ts},
            {"startedAt", 0},
            {"finishedAt", 0},
        };
        if (!m_store.upsertEvaluation(doc)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                     "evaluation.create", id, "ok");
        m_evalCv.notify_all();
        rc.send(makeJsonResp(http::status::created, doc, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && item && action == "cancel") {
        if (!rc.requireScope("pipelines:write")) return true;
        auto ev = m_store.findEvaluation(evalId);
        if (!ev) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
            return true;
        }
        const std::string status = ev->value("status", "");
        if (status == "queued") {
            const int64_t ts = nowMs();
            (*ev)["status"] = "cancelled";
            (*ev)["error"] = "cancelled";
            (*ev)["finishedAt"] = ts;
            (*ev)["updatedAt"] = ts;
            m_store.upsertEvaluation(*ev);
        } else if (status == "running") {
            {
                std::lock_guard<std::mutex> lock(m_evalMutex);
                m_evalCancelRequested.insert(evalId);
            }
            m_evalCv.notify_all();
        }
        auto latest = m_store.findEvaluation(evalId);
        rc.send(makeJsonResp(http::status::ok, latest ? *latest : *ev, rc.cors));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleTrainingAlgorithmRoutes(RequestContext& rc) {
    static const std::regex algRe("^/v1/training-algorithms(?:/([^/]+))?$");
    std::smatch m;
    if (!std::regex_match(rc.path, m, algRe)) return false;
    const bool item = m[1].matched;
    const std::string id = item ? m[1].str() : "";
    if (rc.req.method() == http::verb::get && !item) {
        if (!rc.requireScope("pipelines:read")) return true;
        rc.send(makeJsonResp(http::status::ok,
                             {{"algorithms", m_store.listTrainingAlgorithms()}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && item) {
        if (!rc.requireScope("pipelines:read")) return true;
        auto alg = m_store.findTrainingAlgorithm(id);
        if (!alg) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok, *alg, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && !item) {
        if (!rc.requireScope("pipelines:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string algId = body.value("id", "");
        if (algId.empty() ||
            !std::regex_match(algId, std::regex("^[A-Za-z_][A-Za-z0-9_.-]{0,63}$"))) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_algorithm_id"}}, rc.cors));
            return true;
        }
        const std::string name = body.value("name", "");
        if (name.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "missing_name"}},
                                 rc.cors));
            return true;
        }
        const std::string task = body.value("task", "classification");
        if (!isValidTaskName(task)) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "unsupported_task"}, {"detail", task}}, rc.cors));
            return true;
        }
        const std::string source = body.value("source", "");
        if (source.empty() || source.size() > 512 * 1024) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_algorithm_source"}}, rc.cors));
            return true;
        }
        nlohmann::json schema = body.value("configSchema", nlohmann::json::array());
        if (!schema.is_array()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "invalid_config_schema"}}, rc.cors));
            return true;
        }
        std::set<std::string> seenKeys;
        static const std::set<std::string> kFieldTypes = {"int", "float", "string", "bool",
                                                          "select"};
        for (auto& field : schema) {
            if (!field.is_object()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_config_schema"}}, rc.cors));
                return true;
            }
            const std::string key = field.value("key", "");
            const std::string type = field.value("type", "string");
            if (key.empty() || !seenKeys.insert(key).second ||
                !kFieldTypes.count(type)) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_config_schema"},
                                      {"detail", "bad field: " + key}},
                                     rc.cors));
                return true;
            }
            if (!field.contains("label")) field["label"] = key;
        }
        auto existing = m_store.findTrainingAlgorithm(algId);
        const int64_t ts = nowMs();
        nlohmann::json doc = {
            {"id", algId},
            {"name", name},
            {"description", body.value("description", "")},
            {"task", task},
            {"framework", body.value("framework", "python")},
            {"runtime", body.value("runtime", "python_algorithm")},
            {"version", body.value("version", "v1")},
            {"source", source},
            {"configSchema", schema},
            {"createdAt", existing ? existing->value<int64_t>("createdAt", ts) : ts},
            {"updatedAt", ts},
        };
        if (!m_store.upsertTrainingAlgorithm(doc)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        (void)m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                     "training_algorithm.upsert", algId, "ok");
        rc.send(makeJsonResp(existing ? http::status::ok : http::status::created,
                             *m_store.findTrainingAlgorithm(algId), rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::delete_ && item) {
        if (!rc.requireScope("pipelines:write")) return true;
        const bool ok = m_store.deleteTrainingAlgorithm(id);
        rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                             rc.cors));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleTrainingRoutes(RequestContext& rc) {
    if (rc.req.method() == http::verb::get && rc.path == "/v1/training-experiments") {
        if (!rc.requireScope("pipelines:read")) return true;
        struct Group {
            int runCount = 0;
            nlohmann::json jobs = nlohmann::json::array();
            std::set<std::string> modelIds;
            std::set<std::string> datasetVersionIds;
            std::string latestStatus;
            int64_t updatedAt = 0;
        };
        std::map<std::string, Group> groups;
        for (const auto& j : m_store.listTrainingJobs()) {
            const std::string eid = j.value("experimentId", "");
            auto& g = groups[eid];
            g.runCount++;
            g.jobs.push_back({{"id", j.value("id", "")},
                              {"name", j.value("name", "")},
                              {"status", j.value("status", "")},
                              {"modelId", j.value("modelId", "")},
                              {"datasetId", j.value("datasetId", "")},
                              {"datasetVersionId", j.value("datasetVersionId", "")},
                              {"updatedAt", j.value<int64_t>("updatedAt", 0)}});
            if (!j.value("modelId", "").empty()) g.modelIds.insert(j.value("modelId", ""));
            if (!j.value("datasetVersionId", "").empty())
                g.datasetVersionIds.insert(j.value("datasetVersionId", ""));
            const int64_t u = j.value<int64_t>("updatedAt", 0);
            if (u >= g.updatedAt) {
                g.updatedAt = u;
                g.latestStatus = j.value("status", "");
            }
        }
        nlohmann::json arr = nlohmann::json::array();
        for (auto& [eid, g] : groups) {
            nlohmann::json modelIds = nlohmann::json::array();
            for (const auto& mid : g.modelIds) modelIds.push_back(mid);
            nlohmann::json datasetVersionIds = nlohmann::json::array();
            for (const auto& vid : g.datasetVersionIds) datasetVersionIds.push_back(vid);
            arr.push_back(nlohmann::json{
                {"id", eid},
                {"name", eid.empty() ? "default" : eid},
                {"runCount", g.runCount},
                {"jobs", std::move(g.jobs)},
                {"modelIds", std::move(modelIds)},
                {"datasetVersionIds", std::move(datasetVersionIds)},
                {"latestStatus", g.latestStatus},
                {"updatedAt", g.updatedAt},
            });
        }
        rc.send(makeJsonResp(http::status::ok, {{"experiments", std::move(arr)}}, rc.cors));
        return true;
    }
    static const std::regex jobRe(
        "^/v1/training-jobs(?:/([^/]+)(?:/(cancel|logs|artifacts|metrics-history))?)?$");
    std::smatch m;
    if (!std::regex_match(rc.path, m, jobRe)) return false;
    const bool item = m[1].matched;
    const std::string action = m[2].matched ? m[2].str() : "";
    if (rc.req.method() == http::verb::get && !item) {
        if (!rc.requireScope("pipelines:read")) return true;
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& j : m_store.listTrainingJobs()) arr.push_back(enrichTrainingJob(j));
        rc.send(makeJsonResp(http::status::ok, {{"jobs", std::move(arr)}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && item) {
        if (!rc.requireScope("pipelines:read")) return true;
        auto job = m_store.findTrainingJob(m[1].str());
        if (!job) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
            return true;
        }
        auto enriched = enrichTrainingJob(*job);
        if (action == "logs") {
            rc.send(makeJsonResp(http::status::ok,
                                 {{"id", enriched.value("id", "")},
                                  {"logs", enriched.value("logs", std::string())}},
                                 rc.cors));
            return true;
        }
        if (action == "metrics-history") {
            nlohmann::json history = nlohmann::json::array();
            const std::string dir = job->value("outputDir", "");
            std::error_code ec;
            const auto metricsFile = std::filesystem::path(dir) / "metrics.jsonl";
            if (!dir.empty() && std::filesystem::is_regular_file(metricsFile, ec)) {
                std::ifstream ifs(metricsFile);
                std::string line;
                while (std::getline(ifs, line)) {
                    if (line.empty()) continue;
                    auto obj = nlohmann::json::parse(line, nullptr, false);
                    if (obj.is_discarded() || !obj.is_object()) continue;
                    history.push_back(std::move(obj));
                    if (history.size() >= 5000) break;
                }
            }
            rc.send(makeJsonResp(http::status::ok,
                                 {{"id", enriched.value("id", "")},
                                  {"task", enriched.value("task", "classification")},
                                  {"primaryMetric", enriched.value("primaryMetric",
                                                                   nlohmann::json::object())},
                                  {"history", std::move(history)}},
                                 rc.cors));
            return true;
        }
        if (action == "artifacts") {
            nlohmann::json files = nlohmann::json::array();
            const std::string dir = job->value("outputDir", "");
            std::error_code ec;
            if (!dir.empty() && std::filesystem::is_directory(dir, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                    if (!entry.is_regular_file(ec)) continue;
                    std::error_code sizeEc;
                    const auto sz = entry.file_size(sizeEc);
                    files.push_back({{"name", entry.path().filename().string()},
                                     {"sizeBytes", sizeEc ? 0 : static_cast<int64_t>(sz)}});
                    if (files.size() >= 200) break;
                }
            }
            std::sort(files.begin(), files.end(), [](const nlohmann::json& a,
                                                     const nlohmann::json& b) {
                return a.value("name", "") < b.value("name", "");
            });
            rc.send(makeJsonResp(http::status::ok,
                                 {{"id", enriched.value("id", "")},
                                  {"outputDir", dir},
                                  {"artifacts", std::move(files)}},
                                 rc.cors));
            return true;
        }
        rc.send(makeJsonResp(http::status::ok, enriched, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && !item) {
        if (!rc.requireScope("pipelines:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string datasetId = body.value("datasetId", "");
        auto ds = m_store.findDataset(datasetId);
        if (!ds) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "dataset_not_found"}},
                                 rc.cors));
            return true;
        }
        std::string datasetVersionId = body.value("datasetVersionId", "");
        std::optional<nlohmann::json> dsVersion;
        if (!datasetVersionId.empty()) {
            dsVersion = m_store.findDatasetVersion(datasetVersionId, true);
            if (!dsVersion) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_not_found"}}, rc.cors));
                return true;
            }
            if (dsVersion->value("datasetId", "") != datasetId) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_mismatch"}}, rc.cors));
                return true;
            }
            if (dsVersion->value("status", "") != "frozen") {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_not_frozen"}}, rc.cors));
                return true;
            }
        } else {
            dsVersion = latestFrozenDatasetVersion(m_store, datasetId);
            if (!dsVersion) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "dataset_version_required"}}, rc.cors));
                return true;
            }
            datasetVersionId = dsVersion->value("id", "");
        }
        const std::string dsTask = dsVersion->value("task", "classification");
        const std::string experimentId = body.value("experimentId", "");
        std::string algorithmId = body.value("algorithmId", "");
        std::string algorithmVersion;
        std::string algorithmSourcePath;
        std::string packId = body.value("packId", "");
        std::string recipeId = body.value("recipeId", "");
        std::string packDir;
        std::string recipeEntry;
        std::string recipeBinary;
        std::string framework = body.value("framework", "python");
        std::string task = dsTask;
        nlohmann::json primaryMetric = nlohmann::json::object();
        nlohmann::json metricSpecs = nlohmann::json::array();
        nlohmann::json exportTargets = nlohmann::json::array();
        nlohmann::json resolvedExporters = nlohmann::json::array();

        const std::string id = body.value("id", "train_" + framedag_auth::randomHex(6));
        if (id.empty() || !std::regex_match(id, std::regex("^[A-Za-z0-9_.-]{1,80}$"))) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_job_id"}},
                                 rc.cors));
            return true;
        }
        if (m_store.findTrainingJob(id)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "job_exists"}}, rc.cors));
            return true;
        }
        nlohmann::json config = body.value("config", nlohmann::json::object());
        if (!config.is_object()) config = nlohmann::json::object();

        std::string trainerRuntime = body.value(
            "trainerRuntime",
            config.value("trainerRuntime", config.value("runtime", std::string())));

        if (!packId.empty()) {
            auto packOpt = m_store.findPack(packId);
            if (!packOpt) {
                rc.send(makeJsonResp(http::status::bad_request, {{"error", "pack_not_found"}},
                                     rc.cors));
                return true;
            }
            if (!packOpt->value("enabled", true)) {
                rc.send(makeJsonResp(http::status::bad_request, {{"error", "pack_disabled"}},
                                     rc.cors));
                return true;
            }
            packDir = packOpt->value("installDir", "");
            const auto& manifest = (*packOpt)["manifest"];
            nlohmann::json chosenRecipe;
            if (manifest.contains("recipes") && manifest["recipes"].is_array()) {
                for (const auto& rec : manifest["recipes"]) {
                    if (!rec.is_object()) continue;
                    if (recipeId.empty() || rec.value("id", "") == recipeId) {
                        chosenRecipe = rec;
                        break;
                    }
                }
            }
            if (!chosenRecipe.is_object() && manifest.contains("trainer") &&
                manifest["trainer"].is_object() &&
                (recipeId.empty() || recipeId == "default_classifier")) {
                const auto& tr = manifest["trainer"];
                chosenRecipe = {
                    {"id", "default_classifier"},
                    {"task", "classification"},
                    {"binary", tr.value("binary", "")},
                    {"runtime", tr.value("runtime", "libtorch")},
                    {"framework", tr.value("framework", tr.value("runtime", "libtorch"))},
                    {"primaryMetric", {{"key", "valAccuracy"}, {"label", "Val Accuracy"},
                                       {"direction", "max"}}},
                    {"configSchema", nlohmann::json::array()},
                };
            }
            if (!chosenRecipe.is_object()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "recipe_not_found"}, {"detail", recipeId}},
                                     rc.cors));
                return true;
            }
            recipeId = chosenRecipe.value("id", recipeId);
            const std::string recTask = chosenRecipe.value("task", dsTask);
            if (recTask != "any" && recTask != "custom" && recTask != dsTask) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "recipe_task_mismatch"},
                                      {"detail", "recipe expects " + recTask + ", dataset is " + dsTask}},
                                     rc.cors));
                return true;
            }
            recipeEntry = chosenRecipe.value("entry", "");
            recipeBinary = chosenRecipe.value("binary", "");
            framework = chosenRecipe.value("framework", "python");
            trainerRuntime = chosenRecipe.value("runtime",
                                                recipeBinary.empty() ? std::string("python_pack")
                                                                     : framework);
            if (chosenRecipe.contains("primaryMetric") && chosenRecipe["primaryMetric"].is_object()) {
                primaryMetric = chosenRecipe["primaryMetric"];
            }
            if (chosenRecipe.contains("metricSpecs") && chosenRecipe["metricSpecs"].is_array()) {
                metricSpecs = chosenRecipe["metricSpecs"];
            }
            // Merge defaultConfig (inline object or pack-relative JSON file)
            if (chosenRecipe.contains("defaultConfig")) {
                nlohmann::json defaultsObj;
                if (chosenRecipe["defaultConfig"].is_object()) {
                    defaultsObj = chosenRecipe["defaultConfig"];
                } else if (chosenRecipe["defaultConfig"].is_string() && !packDir.empty()) {
                    const std::string relCfg = chosenRecipe["defaultConfig"].get<std::string>();
                    std::error_code cfgEc;
                    const auto base = std::filesystem::weakly_canonical(packDir, cfgEc);
                    const auto target = std::filesystem::weakly_canonical(
                        std::filesystem::path(packDir) / relCfg, cfgEc);
                    if (!cfgEc && target.string().rfind(base.string(), 0) == 0) {
                        defaultsObj = readJsonObjectFile(target);
                    }
                }
                if (defaultsObj.is_object()) {
                    for (const auto& [dk, dv] : defaultsObj.items()) {
                        if (!config.contains(dk)) config[dk] = dv;
                    }
                }
            }
            if (chosenRecipe.contains("configSchema") && chosenRecipe["configSchema"].is_array()) {
                for (const auto& field : chosenRecipe["configSchema"]) {
                    if (!field.is_object()) continue;
                    const std::string key = field.value("key", "");
                    if (key.empty()) continue;
                    if (!config.contains(key) && field.contains("default")) {
                        config[key] = field["default"];
                    }
                    if (!config.contains(key) && field.value("required", false)) {
                        rc.send(makeJsonResp(http::status::bad_request,
                                             {{"error", "missing_config_field"}, {"detail", key}},
                                             rc.cors));
                        return true;
                    }
                }
            }
            const bool autoExport = body.value("autoExport", true);
            if (body.contains("exportTargets") && body["exportTargets"].is_array()) {
                exportTargets = body["exportTargets"];
            } else if (autoExport && chosenRecipe.contains("exporters") &&
                       chosenRecipe["exporters"].is_array()) {
                exportTargets = chosenRecipe["exporters"];
            }
            if (manifest.contains("exporters") && manifest["exporters"].is_array()) {
                for (const auto& targetIdVal : exportTargets) {
                    if (!targetIdVal.is_string()) continue;
                    const std::string tid = targetIdVal.get<std::string>();
                    for (const auto& exp : manifest["exporters"]) {
                        if (exp.is_object() && exp.value("id", "") == tid) {
                            resolvedExporters.push_back(exp);
                            break;
                        }
                    }
                }
            }
        }

        std::optional<nlohmann::json> algorithmDoc;
        if (!algorithmId.empty()) {
            algorithmDoc = m_store.findTrainingAlgorithm(algorithmId);
            if (!algorithmDoc) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "algorithm_not_found"}}, rc.cors));
                return true;
            }
            const std::string algTask = algorithmDoc->value("task", "classification");
            if (algTask != "any" && algTask != "custom" && algTask != dsTask) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "algorithm_task_mismatch"}}, rc.cors));
                return true;
            }
            algorithmVersion = algorithmDoc->value("version", "v1");
            for (const auto& field : algorithmDoc->value("configSchema", nlohmann::json::array())) {
                if (!field.is_object()) continue;
                const std::string key = field.value("key", "");
                if (key.empty()) continue;
                if (!config.contains(key) && field.contains("default")) {
                    config[key] = field["default"];
                }
                if (!config.contains(key) && field.value("required", false)) {
                    rc.send(makeJsonResp(http::status::bad_request,
                                         {{"error", "missing_config_field"},
                                          {"detail", key}}, rc.cors));
                    return true;
                }
            }
            trainerRuntime = "python_algorithm";
        }
        nlohmann::json workflow = body.contains("workflow") && body["workflow"].is_object()
                                      ? body["workflow"]
                                      : buildDefaultTrainingWorkflow(config);
        const std::string modelName =
            body.value("modelName", config.value("modelName", std::string("trained-model")));
        const std::string name = body.value("name", "Training Job " + id);
        const auto outDir = std::filesystem::absolute(
            std::filesystem::path(m_cfg.dataDir) / "training_jobs" / id);
        std::error_code ec;
        std::filesystem::create_directories(outDir, ec);
        if (ec) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "job_dir_failed"}, {"detail", ec.message()}},
                                 rc.cors));
            return true;
        }
        if (!algorithmId.empty()) {
            algorithmSourcePath = (outDir / "algorithm.py").string();
            if (!writeFileBytes(algorithmSourcePath,
                                algorithmDoc->value("source", "").data(),
                                algorithmDoc->value("source", "").size())) {
                rc.send(makeJsonResp(http::status::internal_server_error,
                                     {{"error", "write_algorithm_failed"}}, rc.cors));
                return true;
            }
            writeJsonObjectFile(outDir / "algorithm.json", *algorithmDoc);
        }
        nlohmann::json spec = {
            {"jobId", id},
            {"name", name},
            {"outputDir", outDir.string()},
            {"modelName", modelName},
            {"task", task},
            {"framework", framework},
            {"trainerRuntime", trainerRuntime},
            {"datasetId", datasetId},
            {"datasetVersionId", datasetVersionId},
            {"experimentId", experimentId},
            {"packId", packId},
            {"packDir", packDir},
            {"recipeId", recipeId},
            {"recipeEntry", recipeEntry},
            {"recipeBinary", recipeBinary},
            {"primaryMetric", primaryMetric},
            {"metricSpecs", metricSpecs},
            {"exporters", resolvedExporters},
            {"algorithmId", algorithmId},
            {"algorithmVersion", algorithmVersion},
            {"algorithmSourcePath", algorithmSourcePath},
            {"dataset", {{"task", dsTask},
                         {"labels", dsVersion->value("labels", nlohmann::json::array())},
                         {"samples", dsVersion->value("samples", nlohmann::json::array())},
                         {"metadata", dsVersion->value("metadata", nlohmann::json::object())}}},
            {"config", config},
            {"workflow", workflow},
        };
        if (!writeJsonObjectFile(outDir / "job.json", spec)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "write_job_failed"}}, rc.cors));
            return true;
        }
        const int64_t ts = nowMs();
        nlohmann::json job = {
            {"id", id},
            {"name", name},
            {"status", "queued"},
            {"datasetId", datasetId},
            {"datasetVersionId", datasetVersionId},
            {"experimentId", experimentId},
            {"packId", packId},
            {"recipeId", recipeId},
            {"task", task},
            {"primaryMetric", primaryMetric},
            {"exportTargets", exportTargets},
            {"checkpoints", nlohmann::json::array()},
            {"trainerRuntime", trainerRuntime},
            {"algorithmId", algorithmId},
            {"algorithmVersion", algorithmVersion},
            {"workflow", workflow},
            {"config", config},
            {"progress", {{"status", "queued"}}},
            {"metrics", nlohmann::json::object()},
            {"error", ""},
            {"modelId", ""},
            {"outputDir", outDir.string()},
            {"createdAt", ts},
            {"updatedAt", ts},
            {"startedAt", 0},
            {"finishedAt", 0},
        };
        if (!m_store.upsertTrainingJob(job)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                    "training_job.create", id, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        m_trainCv.notify_all();
        rc.send(makeJsonResp(http::status::created, job, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && item && action == "cancel") {
        if (!rc.requireScope("pipelines:write")) return true;
        auto jobOpt = m_store.findTrainingJob(m[1].str());
        if (!jobOpt) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
            return true;
        }
        auto job = *jobOpt;
        const std::string status = job.value("status", "");
        if (status == "queued") {
            const int64_t ts = nowMs();
            job["status"] = "cancelled";
            job["error"] = "cancelled";
            job["finishedAt"] = ts;
            job["updatedAt"] = ts;
            job["progress"] = {{"status", "cancelled"}};
            m_store.upsertTrainingJob(job);
        } else if (status == "running") {
            bool signalled = false;
            {
                std::lock_guard<std::mutex> lock(m_trainMutex);
                auto it = m_trainPids.find(job.value("id", ""));
                if (it != m_trainPids.end()) {
                    ::kill(it->second, SIGTERM);
                    m_trainCancelRequested.insert(job.value("id", ""));
                    signalled = true;
                }
            }
            if (!signalled) {
                const int64_t ts = nowMs();
                job["status"] = "cancelled";
                job["error"] = "cancelled";
                job["finishedAt"] = ts;
                job["updatedAt"] = ts;
                m_store.upsertTrainingJob(job);
            }
            job["cancelRequested"] = signalled;
            m_trainCv.notify_all();
        }
        rc.send(makeJsonResp(http::status::ok, enrichTrainingJob(job), rc.cors));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleDeploymentRoutes(RequestContext& rc) {
    // Deployments
    if (rc.req.method() == http::verb::get && rc.path == "/v1/deployments") {
        if (!rc.requireScope("deployments:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"deployments", m_store.listDeployments()}},
                          rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/deployments") {
        if (!rc.requireScope("deployments:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string pipeId = body.value("pipelineId", "");
        auto pipe = m_store.findPipeline(pipeId);
        if (!pipe) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "pipeline_not_found"}},
                              rc.cors));
            return true;
        }
        std::string pipelineVersionId = body.value("pipelineVersionId", "");
        nlohmann::json pipelineVersionDoc;
        if (!pipelineVersionId.empty()) {
            auto pv = m_store.findPipelineVersion(pipeId, pipelineVersionId);
            if (!pv) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "pipeline_version_not_found"}}, rc.cors));
                return true;
            }
            pipelineVersionDoc = *pv;
            pipelineVersionId = pipelineVersionDoc.value("id", "");
        } else {
            auto versions = m_store.listPipelineVersions(pipeId);
            if (versions.is_array() && !versions.empty()) {
                pipelineVersionDoc = versions[0];
                pipelineVersionId = pipelineVersionDoc.value("id", "");
            }
        }
        const std::string depId = body.value("id", "dep_" + framedag_auth::randomHex(6));
        const auto inputDefs = extractDeploymentInputs(body);
        std::string targetWorkerId;
        std::string workerErr;
        if (!resolveDeploymentWorkerId(body, inputDefs, targetWorkerId, workerErr)) {
            const bool mixed = workerErr.rfind("mixed_worker_inputs", 0) == 0;
            if (mixed) {
                rc.send(makeJsonResp(http::status::conflict,
                                     {{"error", "mixed_worker_inputs"},
                                      {"detail", workerErr}},
                                     rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::service_unavailable,
                                 {{"error", "no_worker_available"},
                                  {"detail", workerErr}},
                                 rc.cors));
            return true;
        }
        auto w = m_store.findWorker(targetWorkerId);
        const std::string streamId = inputDefs.empty() ? "" : inputDefs.front().second;
        nlohmann::json inputsJson = nlohmann::json::array();
        nlohmann::json sourceInputsJson = nlohmann::json::array();
        for (const auto& [name, sid] : inputDefs) {
            inputsJson.push_back({{"name", name}, {"streamId", sid}});
            sourceInputsJson.push_back({{"name", name}, {"stream_id", sid}});
        }
        const std::string policyId = body.value("policyId", "");
        auto dag = body.contains("dag")
                       ? body["dag"]
                       : (pipelineVersionDoc.is_object() ? pipelineVersionDoc["dag"]
                                                         : (*pipe)["dag"]);
        if (!inputDefs.empty() && dag.contains("nodes") && dag["nodes"].is_array()) {
            for (auto& n : dag["nodes"]) {
                if (n.value("type", "").rfind("source.", 0) == 0) {
                    n["type"] = "source.managed_stream";
                    n["inputs"] = {{"stream_id", streamId}};
                    if (inputDefs.size() > 1) {
                        n["inputs"]["inputs"] = sourceInputsJson;
                    }
                    break;
                }
            }
        }
        nlohmann::json polDoc = nlohmann::json::object();
        if (!policyId.empty()) {
            if (auto p = m_store.findPolicy(policyId)) polDoc = *p;
        }
        const auto initEval = m_policyEngine.evaluate(
            depId, polDoc, true, nlohmann::json::object(), nowMs());

        const std::string executionProfile =
            body.value("executionProfile",
                       dag.value("executionProfile", std::string("auto_best")));
        if (dag.is_object()) {
            dag["executionProfile"] = executionProfile;
        }
        nlohmann::json doc = {
            {"id", depId},
            {"name", body.value("name", pipe->value("name", depId))},
            {"pipelineId", pipeId},
            {"pipelineVersionId", pipelineVersionId},
            {"workerId", w->id},
            {"status", "stopped"},
            {"executionProfile", executionProfile},
            {"dag", dag},
            {"streamId", streamId},
            {"inputs", inputsJson},
            {"policyId", policyId},
            {"activationState", initEval.activationState},
            {"activationReason", initEval.reason},
        };
        if (!m_store.insertDeployment(doc)) {
            spdlog::warn("Persistence operation failed: {}", "insertDeployment");
        }
        if (body.value("autoStart", true)) {
            auto stub = getWorkerStub(w->host + ":" + std::to_string(w->grpcPort));
            grpc::ClientContext ctx;
            setRpcDeadline(ctx, std::chrono::seconds(10));
            framedag::worker::DeployRequest dreq;
            dreq.set_deployment_id(depId);
            dreq.set_pipeline_id(pipeId);
            dreq.set_pipeline_json(
                prepareDagForExecution(dag, m_store, w ? &(*w) : nullptr, executionProfile).dump());
            for (const auto& [mid, mp] : collectModelPaths()) {
                (*dreq.mutable_model_paths())[mid] = mp;
            }
            fillDeploymentInputsProto(body, &dreq);
            auto* ia = dreq.mutable_initial_activation();
            ia->set_deployment_id(depId);
            ia->set_active(initEval.active);
            ia->set_target_fps(initEval.targetFps);
            ia->set_alert_enabled(initEval.alertEnabled);
            ia->set_activation_state(initEval.activationState);
            ia->set_reason(initEval.reason);
            ia->set_motion_config_json(initEval.motionConfig.dump());

            framedag::common::StatusReply drep;
            auto st = stub->DeployPipeline(&ctx, dreq, &drep);
            if (st.ok() && drep.ok()) {
                if (!m_store.updateDeploymentStatus(depId, "running")) {
                    spdlog::warn("Persistence operation failed: {}", "updateDeploymentStatus");
                }
            } else {
                if (!m_store.updateDeploymentStatus(depId, "error")) {
                    spdlog::warn("Persistence operation failed: {}", "updateDeploymentStatus");
                }
            }
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "deployment.create",
                               depId, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created, *m_store.findDeployment(depId), rc.cors));
        return true;
    }
    {
        static const std::regex depRe("^/v1/deployments/([^/]+)$");
        static const std::regex depActRe("^/v1/deployments/([^/]+)/(start|stop)$");
        static const std::regex depPatchRe("^/v1/deployments/([^/]+)/nodes/([^/]+)$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, depRe)) {
            if (!rc.requireScope("deployments:read")) return true;
            auto d = m_store.findDeployment(m[1].str());
            if (!d) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *d, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, depRe)) {
            if (!rc.requireScope("deployments:write")) return true;
            auto d = m_store.findDeployment(m[1].str());
            if (d) {
                auto waddr = resolveWorkerAddress(d->value("workerId", ""));
                if (!waddr.empty()) {
                    auto stub = getWorkerStub(waddr);
                    grpc::ClientContext ctx;
                    setRpcDeadline(ctx, std::chrono::seconds(5));
                    framedag::worker::StopDeployRequest sreq;
                    sreq.set_deployment_id(m[1].str());
                    framedag::common::StatusReply srep;
                    stub->StopPipeline(&ctx, sreq, &srep);
                }
            }
            const bool ok = m_store.deleteDeployment(m[1].str());
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, depActRe)) {
            if (!rc.requireScope("deployments:write")) return true;
            const std::string depId = m[1].str();
            const std::string act = m[2].str();
            auto d = m_store.findDeployment(depId);
            if (!d) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            const auto depInputsForCheck = extractDeploymentInputs(*d);
            std::string checkedWorkerId;
            std::string workerErr;
            if (!resolveDeploymentWorkerId(*d, depInputsForCheck, checkedWorkerId, workerErr)) {
                if (workerErr.rfind("mixed_worker_inputs", 0) == 0) {
                    rc.send(makeJsonResp(http::status::conflict,
                                         {{"error", "mixed_worker_inputs"},
                                          {"detail", workerErr}},
                                         rc.cors));
                    return true;
                }
                rc.send(makeJsonResp(http::status::service_unavailable,
                                     {{"error", "no_worker_available"},
                                      {"detail", workerErr}},
                                     rc.cors));
                return true;
            }
            auto waddr = resolveWorkerAddress(checkedWorkerId);
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            setRpcDeadline(ctx, act == "start" ? std::chrono::seconds(10)
                                               : std::chrono::seconds(5));
            framedag::common::StatusReply rep;
            grpc::Status st;
            if (act == "start") {
                auto wOpt = m_store.findWorker(checkedWorkerId);
                const std::string depProfile =
                    d->value("executionProfile",
                             (*d)["dag"].is_object()
                                 ? (*d)["dag"].value("executionProfile", std::string("auto_best"))
                                 : std::string("auto_best"));
                framedag::worker::DeployRequest dreq;
                dreq.set_deployment_id(depId);
                dreq.set_pipeline_id(d->value("pipelineId", ""));
                dreq.set_pipeline_json(
                    prepareDagForExecution((*d)["dag"], m_store,
                                           wOpt ? &(*wOpt) : nullptr, depProfile)
                        .dump());
                for (const auto& [mid, mp] : collectModelPaths()) {
                    (*dreq.mutable_model_paths())[mid] = mp;
                }
                fillDeploymentInputsProto(*d, &dreq);
                if (d->contains("activationState") || d->contains("activationReason")) {
                    auto* ia = dreq.mutable_initial_activation();
                    ia->set_deployment_id(depId);
                    ia->set_active(d->value("activationState", "ACTIVE") == "ACTIVE");
                    ia->set_alert_enabled(true);
                    ia->set_activation_state(d->value("activationState", "ACTIVE"));
                    ia->set_reason(d->value("activationReason", "always_active"));
                }
                st = stub->DeployPipeline(&ctx, dreq, &rep);
                if (st.ok() && rep.ok()) m_store.updateDeploymentStatus(depId, "running");
            } else {
                framedag::worker::StopDeployRequest sreq;
                sreq.set_deployment_id(depId);
                st = stub->StopPipeline(&ctx, sreq, &rep);
                if (st.ok()) m_store.updateDeploymentStatus(depId, "stopped");
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "deployment." + act, depId,
                                   (st.ok() && rep.ok()) ? "ok" : "error")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            if (!st.ok() || !rep.ok()) {
                rc.send(makeJsonResp(
                    http::status::bad_gateway,
                    {{"error", act + "_failed"},
                     {"detail", st.ok() ? rep.message() : st.error_message()}},
                    rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::patch && std::regex_match(rc.path, m, depPatchRe)) {
            if (!rc.requireScope("deployments:write")) return true;
            const std::string depId = m[1].str();
            const std::string nodeId = m[2].str();
            auto d = m_store.findDeployment(depId);
            if (!d) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json patch;
            if (!rc.parseBody(patch)) return true;
            // Persist patched node config into deployment DAG
            auto dag = (*d)["dag"];
            if (dag.contains("nodes") && dag["nodes"].is_array()) {
                for (auto& n : dag["nodes"]) {
                    if (n.value("id", "") == nodeId) {
                        if (!n.contains("inputs") || !n["inputs"].is_object()) {
                            n["inputs"] = nlohmann::json::object();
                        }
                        for (auto it = patch.begin(); it != patch.end(); ++it) {
                            n["inputs"][it.key()] = it.value();
                        }
                    }
                }
                if (!m_store.updateDeploymentDag(depId, dag.dump())) {
                    spdlog::warn("Persistence operation failed: {}", "updateDeploymentDag");
                }
            }
            // Forward live hot-update to worker if running
            bool liveUpdated = false;
            std::string detail;
            if (d->value("status", "") == "running") {
                auto waddr = resolveWorkerAddress(d->value("workerId", ""));
                if (!waddr.empty()) {
                    auto stub = getWorkerStub(waddr);
                    grpc::ClientContext ctx;
                    setRpcDeadline(ctx, std::chrono::seconds(5));
                    framedag::worker::UpdateNodeConfigRequest ureq;
                    ureq.set_deployment_id(depId);
                    ureq.set_node_id(nodeId);
                    ureq.set_patch_json(patch.dump());
                    framedag::common::StatusReply urep;
                    auto st = stub->UpdateNodeConfig(&ctx, ureq, &urep);
                    liveUpdated = st.ok() && urep.ok();
                    detail = st.ok() ? urep.message() : st.error_message();
                }
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "deployment.node_patch", depId + "/" + nodeId, "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok,
                              {{"ok", true},
                               {"liveUpdated", liveUpdated},
                               {"detail", detail},
                               {"deployment", *m_store.findDeployment(depId)}},
                              rc.cors));
            return true;
        }
    }
    return false;
}

bool ControlPlaneServer::handleEventRoutes(RequestContext& rc) {
    // Events (unified Event v1 query, analytics, export, artifacts & subscriptions)
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events") {
        if (!rc.requireScope("events:read")) return true;
        framedag_cp::EventQuery q;
        q.deploymentId = rc.query.count("deploymentId") ? rc.query["deploymentId"] : "";
        q.pipelineId = rc.query.count("pipelineId") ? rc.query["pipelineId"] : "";
        q.kind = rc.query.count("kind") ? rc.query["kind"] : "";
        q.eventType = rc.query.count("eventType") ? rc.query["eventType"]
                                               : (rc.query.count("event_type") ? rc.query["event_type"] : "");
        q.category = rc.query.count("category") ? rc.query["category"] : "";
        q.severity = rc.query.count("severity") ? rc.query["severity"] : "";
        q.sourceRuntime = rc.query.count("sourceRuntime") ? rc.query["sourceRuntime"]
                                                       : (rc.query.count("source_runtime") ? rc.query["source_runtime"] : "");
        q.sourceBackend = rc.query.count("sourceBackend") ? rc.query["sourceBackend"]
                                                       : (rc.query.count("source_backend") ? rc.query["source_backend"] : "");
        q.operatorType = rc.query.count("operatorType") ? rc.query["operatorType"]
                                                     : (rc.query.count("operator_type") ? rc.query["operator_type"] : "");
        q.nodeId = rc.query.count("nodeId") ? rc.query["nodeId"] : (rc.query.count("node_id") ? rc.query["node_id"] : "");
        q.streamId = rc.query.count("streamId") ? rc.query["streamId"] : (rc.query.count("stream_id") ? rc.query["stream_id"] : "");
        q.label = rc.query.count("label") ? rc.query["label"] : "";
        q.groupKey = rc.query.count("groupKey") ? rc.query["groupKey"] : (rc.query.count("group_key") ? rc.query["group_key"] : "");
        q.search = rc.query.count("search") ? rc.query["search"] : (rc.query.count("q") ? rc.query["q"] : "");
        q.order = rc.query.count("order") ? rc.query["order"] : "desc";
        int64_t limitVal = 100, offsetVal = 0, fromMsVal = 0, toMsVal = 0;
        if (!rc.queryInt("limit", 100, 1, 5000, limitVal) ||
            !rc.queryInt("offset", 0, 0, 100000000, offsetVal) ||
            !rc.queryInt("fromMs", 0, 0, std::numeric_limits<int64_t>::max(), fromMsVal) ||
            !rc.queryInt("toMs", 0, 0, std::numeric_limits<int64_t>::max(), toMsVal)) {
            return true;
        }
        double minConf = -1.0;
        double maxConf = -1.0;
        if (!rc.queryDouble("minConfidence", -1.0, minConf) ||
            !rc.queryDouble("maxConfidence", -1.0, maxConf)) {
            return true;
        }
        q.limit = static_cast<int>(limitVal);
        q.offset = static_cast<int>(offsetVal);
        q.minConfidence = minConf;
        q.maxConfidence = maxConf;
        q.fromMs = fromMsVal;
        q.toMs = toMsVal;
        int total = 0;
        auto events = m_store.listEvents(q, &total);
        rc.send(makeJsonResp(http::status::ok,
                          {{"events", events},
                           {"total", total},
                           {"count", events.size()},
                           {"limit", q.limit},
                           {"offset", q.offset}},
                          rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/stats") {
        if (!rc.requireScope("events:read")) return true;
        framedag_cp::EventQuery q;
        q.deploymentId = rc.query.count("deploymentId") ? rc.query["deploymentId"] : "";
        q.pipelineId = rc.query.count("pipelineId") ? rc.query["pipelineId"] : "";
        q.kind = rc.query.count("kind") ? rc.query["kind"] : "";
        q.eventType = rc.query.count("eventType") ? rc.query["eventType"] : "";
        q.category = rc.query.count("category") ? rc.query["category"] : "";
        q.severity = rc.query.count("severity") ? rc.query["severity"] : "";
        q.sourceRuntime = rc.query.count("sourceRuntime") ? rc.query["sourceRuntime"] : "";
        q.sourceBackend = rc.query.count("sourceBackend") ? rc.query["sourceBackend"] : "";
        q.operatorType = rc.query.count("operatorType") ? rc.query["operatorType"] : "";
        q.nodeId = rc.query.count("nodeId") ? rc.query["nodeId"] : "";
        q.streamId = rc.query.count("streamId") ? rc.query["streamId"] : "";
        q.label = rc.query.count("label") ? rc.query["label"] : "";
        q.search = rc.query.count("search") ? rc.query["search"] : "";
        int64_t bucketMs = 60000;
        if (!rc.queryInt("bucketMs", 60000, 1000, 86400000, bucketMs)) return true;
        auto stats = m_store.queryEventStats(q, bucketMs);
        rc.send(makeJsonResp(http::status::ok, stats, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/export") {
        if (!rc.requireScope("events:read")) return true;
        framedag_cp::EventQuery q;
        q.deploymentId = rc.query.count("deploymentId") ? rc.query["deploymentId"] : "";
        q.eventType = rc.query.count("eventType") ? rc.query["eventType"] : "";
        q.kind = rc.query.count("kind") ? rc.query["kind"] : "";
        q.severity = rc.query.count("severity") ? rc.query["severity"] : "";
        q.search = rc.query.count("search") ? rc.query["search"] : "";
        int64_t fromMsVal = 0, toMsVal = 0, limitVal = 1000;
        if (!rc.queryInt("fromMs", 0, 0, std::numeric_limits<int64_t>::max(), fromMsVal) ||
            !rc.queryInt("toMs", 0, 0, std::numeric_limits<int64_t>::max(), toMsVal) ||
            !rc.queryInt("limit", 1000, 1, 5000, limitVal)) {
            return true;
        }
        q.fromMs = fromMsVal;
        q.toMs = toMsVal;
        q.limit = static_cast<int>(limitVal);
        const std::string fmt = rc.query.count("format") ? rc.query["format"] : "jsonl";
        if (fmt == "json") {
            int total = 0;
            auto events = m_store.listEvents(q, &total);
            rc.send(makeJsonResp(http::status::ok,
                              {{"events", events}, {"total", total}, {"format", "json"}}, rc.cors));
            return true;
        }
        auto events = m_store.listEvents(q, nullptr);
        std::ostringstream oss;
        for (const auto& ev : events) oss << ev.dump() << "\n";
        rc.send(makeBinaryResp(http::status::ok, "application/x-ndjson", oss.str(), "", rc.cors));
        return true;
    }
    // Event webhook subscriptions CRUD + delivery history
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/subscriptions") {
        if (!rc.requireScope("events:read")) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"subscriptions", m_store.listEventSubscriptions(false)}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/events/subscriptions") {
        if (!rc.requireScope("events:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string url = body.value("url", "");
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
            rc.send(makeJsonResp(http::status::bad_request,
                              {{"error", "invalid_url"},
                               {"detail", "url must start with http:// or https://"}},
                              rc.cors));
            return true;
        }
        const std::string id = body.value("id", "sub_" + framedag_auth::randomHex(6));
        body["id"] = id;
        if (!m_store.insertEventSubscription(body)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                              {{"error", "insert_failed"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                               "event.subscription_create", id, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created,
                          *m_store.findEventSubscription(id, false), rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/events/deliveries") {
        if (!rc.requireScope("events:read")) return true;
        const std::string evId = rc.query.count("eventId") ? rc.query["eventId"] : "";
        const std::string epId = rc.query.count("endpointId") ? rc.query["endpointId"] : "";
        int64_t limit = 100;
        if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"deliveries",
                            m_store.listEventDeliveries(evId, epId, static_cast<int>(limit))}},
                          rc.cors));
        return true;
    }
    {
        static const std::regex subItemRe("^/v1/events/subscriptions/([^/]+)$");
        static const std::regex subDeliveriesRe("^/v1/events/subscriptions/([^/]+)/deliveries$");
        static const std::regex subTestRe("^/v1/events/subscriptions/([^/]+)/test$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, subItemRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto sub = m_store.findEventSubscription(m[1].str(), false);
            if (!sub) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *sub, rc.cors));
            return true;
        }
        if ((rc.req.method() == http::verb::put || rc.req.method() == http::verb::patch) &&
            std::regex_match(rc.path, m, subItemRe)) {
            if (!rc.requireScope("events:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            if (body.contains("url") && body["url"].is_string()) {
                const std::string url = body["url"].get<std::string>();
                if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
                    rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_url"}},
                                      rc.cors));
                    return true;
                }
            }
            if (!m_store.updateEventSubscription(m[1].str(), body)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "event.subscription_update", m[1].str(), "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok,
                              *m_store.findEventSubscription(m[1].str(), false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, subItemRe)) {
            if (!rc.requireScope("events:write")) return true;
            const bool ok = m_store.deleteEventSubscription(m[1].str());
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                              {{"ok", ok}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, subDeliveriesRe)) {
            if (!rc.requireScope("events:read")) return true;
            int64_t limit = 100;
            if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
            rc.send(makeJsonResp(http::status::ok,
                              {{"deliveries", m_store.listEventDeliveries(
                                                   "", m[1].str(), static_cast<int>(limit))}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, subTestRe)) {
            if (!rc.requireScope("events:write")) return true;
            auto sub = m_store.findEventSubscription(m[1].str(), true);
            if (!sub) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            const std::string testEvId = "ev_test_" + framedag_auth::randomHex(4);
            nlohmann::json testEvent = {
                {"id", testEvId},
                {"schemaVersion", "1.0"},
                {"eventType", "system.webhook_test"},
                {"category", "system"},
                {"kind", "system.webhook_test"},
                {"severity", "info"},
                {"label", "webhook_test"},
                {"subject", "webhook_test"},
                {"confidence", 1.0},
                {"deploymentId", ""},
                {"pipelineId", ""},
                {"workerId", ""},
                {"timestampMs", nowMs()},
                {"notify", true},
                {"hasSnapshot", false},
                {"artifacts", nlohmann::json::array()},
                {"tags", nlohmann::json::array({"test"})},
                {"payload", {{"message", "FrameDAG webhook test"}}},
                {"source", {{"runtime", "system"}, {"operatorType", "event_subscription_test"}}},
            };
            const std::string deliveryId = "dl_" + framedag_auth::randomHex(8);
            const nlohmann::json payload =
                framedag_cp::buildWebhookPayload(testEvent, deliveryId, 1, nowMs());
            auto res = framedag_cp::postEventWebhook(
                sub->value("url", ""), payload.dump(), sub->value("secret", ""),
                sub->value("headers", nlohmann::json::object()),
                sub->value("timeoutMs", 3000), testEvId, "system.webhook_test", deliveryId);
            if (!m_store.insertEventDelivery({
                    {"id", deliveryId},
                    {"eventId", testEvId},
                    {"endpointId", sub->value("id", "")},
                    {"eventType", "system.webhook_test"},
                    {"status", res.ok ? "delivered" : "failed"},
                    {"attempts", 1},
                    {"httpStatus", res.httpStatus},
                    {"responseBody", res.responseBody},
                    {"error", res.error},
                    {"createdAtMs", nowMs()},
                    {"deliveredAtMs", res.ok ? nowMs() : 0},
                })) {
                spdlog::warn("Failed to persist webhook test delivery {}", deliveryId);
            }
            rc.send(makeJsonResp(res.ok ? http::status::ok : http::status::bad_gateway,
                              {{"ok", res.ok},
                               {"httpStatus", res.httpStatus},
                               {"responseBody", res.responseBody},
                               {"error", res.error}},
                              rc.cors));
            return true;
        }
    }
    {
        static const std::regex evItemRe("^/v1/events/([^/]+)$");
        static const std::regex evSnapRe("^/v1/events/([^/]+)/snapshot$");
        static const std::regex evFbRe("^/v1/events/([^/]+)/feedback$");
        static const std::regex evArtifactRe("^/v1/events/([^/]+)/artifacts/([^/]+)$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, evItemRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}}, rc.cors));
                return true;
            }
            auto out = *ev;
            out.erase("snapshotPath");
            rc.send(makeJsonResp(http::status::ok, out, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, evItemRe)) {
            if (!rc.requireScope("events:write")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}}, rc.cors));
                return true;
            }
            const std::string sp = ev->value("snapshotPath", "");
            const bool ok = m_store.deleteEvent(m[1].str());
            if (ok && !sp.empty()) {
                std::error_code dec;
                if (!std::filesystem::remove(sp, dec) && dec) {
                    spdlog::warn("Failed to remove event snapshot {}: {}", sp, dec.message());
                }
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found,
                              {{"ok", ok}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, evSnapRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev || ev->value("snapshotPath", "").empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "snapshot_not_found"}},
                                  rc.cors));
                return true;
            }
            auto bytes = readFileBytes(ev->value("snapshotPath", ""));
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "snapshot_missing"}},
                                  rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, evArtifactRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}}, rc.cors));
                return true;
            }
            const std::string kind = m[2].str();
            std::string artifactPath;
            std::string mime = "application/octet-stream";
            for (const auto& a : (*ev)["artifacts"]) {
                if (a.is_object() && a.value("kind", "") == kind) {
                    artifactPath = a.value("path", "");
                    if (!a.value("mimeType", "").empty()) mime = a.value("mimeType", "");
                    break;
                }
            }
            if (artifactPath.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "artifact_not_found"}},
                                  rc.cors));
                return true;
            }
            std::error_code pe;
            auto canon = std::filesystem::weakly_canonical(artifactPath, pe);
            auto rootAllows = [](const std::string& p, const std::string& root) {
                if (root.empty()) return false;
                if (p == root) return true;
                std::string prefix = root;
                if (prefix.back() != '/') prefix.push_back('/');
                return p.rfind(prefix, 0) == 0;
            };
            const std::string cp = pe ? artifactPath : canon.string();
            bool allowed = false;
            auto dataRoot = std::filesystem::weakly_canonical(m_cfg.dataDir, pe);
            if (!pe && rootAllows(cp, dataRoot.string())) allowed = true;
            if (!allowed && cp.rfind("/tmp/framedag_", 0) == 0) allowed = true;
            if (const char* envRoots = std::getenv("FRAMEDAG_ARTIFACT_ROOTS");
                !allowed && envRoots && *envRoots) {
                std::string roots = envRoots;
                size_t pos = 0;
                while (pos <= roots.size()) {
                    size_t sep = roots.find(':', pos);
                    std::string r = roots.substr(
                        pos, sep == std::string::npos ? std::string::npos : sep - pos);
                    if (!r.empty()) {
                        std::error_code re;
                        auto canonicalRoot = std::filesystem::weakly_canonical(r, re);
                        if (!re && rootAllows(cp, canonicalRoot.string())) {
                            allowed = true;
                            break;
                        }
                    }
                    if (sep == std::string::npos) break;
                    pos = sep + 1;
                }
            }
            if (!allowed) {
                rc.send(makeJsonResp(http::status::forbidden,
                                  {{"error", "artifact_outside_allowed_roots"}}, rc.cors));
                return true;
            }
            auto bytes = readFileBytes(cp);
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "artifact_missing"}},
                                  rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, mime, std::move(bytes), "", rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, evFbRe)) {
            if (!rc.requireScope("events:write")) return true;
            auto ev = m_store.findEvent(m[1].str());
            if (!ev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "event_not_found"}},
                                  rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string fb = body.value("feedback", "confirm");
            const bool addHard = (fb == "add_hard_example" || body.value("addHardExample", false));
            if (!m_store.updateEventFeedback(m[1].str(), fb, addHard)) {
                spdlog::warn("Failed to persist event feedback for {}", m[1].str());
            }
            if (addHard && !ev->value("snapshotPath", "").empty()) {
                const std::string hxId = "hx_" + framedag_auth::randomHex(6);
                const std::string dstPath =
                    (std::filesystem::path(m_cfg.dataDir) / "hard_examples" / (hxId + ".jpg"))
                        .string();
                std::error_code ec;
                if (!std::filesystem::copy_file(ev->value("snapshotPath", ""), dstPath,
                                                std::filesystem::copy_options::overwrite_existing,
                                                ec)) {
                    spdlog::warn("Failed to copy hard example snapshot to {}: {}", dstPath,
                                 ec.message());
                }
                if (!m_store.insertHardExample({
                        {"id", hxId},
                        {"eventId", m[1].str()},
                        {"pipelineId", ev->value("pipelineId", "")},
                        {"deploymentId", ev->value("deploymentId", "")},
                        {"label", ev->value("label", "unknown")},
                        {"confidence", ev->value("confidence", 0.0)},
                        {"imagePath", dstPath},
                        {"imageWidth", ev->value("imageWidth", 0)},
                        {"imageHeight", ev->value("imageHeight", 0)},
                        {"annotations", ev->value("payload", nlohmann::json::object())},
                        {"status", "curated"},
                        {"timestampMs", nowMs()},
                    })) {
                    spdlog::warn("Failed to persist hard example {}", hxId);
                }
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findEvent(m[1].str()), rc.cors));
            return true;
        }
    }
    return false;
}

bool ControlPlaneServer::handleHardExampleExportRoutes(RequestContext& rc) {
    // Hard examples & dataset export
    if (rc.req.method() == http::verb::get && rc.path == "/v1/hard-examples") {
        if (!rc.requireScope("events:read")) return true;
        const std::string st = rc.query.count("status") ? rc.query["status"] : "";
        int64_t limit = 200;
        if (!rc.queryInt("limit", 200, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"items", m_store.listHardExamples(st, static_cast<int>(limit))}},
                          rc.cors));
        return true;
    }
    {
        static const std::regex hxImgRe("^/v1/hard-examples/([^/]+)/image$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, hxImgRe)) {
            if (!rc.requireScope("events:read")) return true;
            auto hx = m_store.findHardExample(m[1].str());
            if (!hx) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            auto bytes = readFileBytes(hx->value("imagePath", ""));
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "image_missing"}}, rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", rc.cors));
            return true;
        }
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/hard-examples/export") {
        if (!rc.requireScope("datasets:export")) return true;
        const std::string fmt = rc.query.count("format") ? rc.query["format"] : "yolo";
        auto items = m_store.listHardExamples("", 500);
        framedag_core::ZipWriter zip;

        if (fmt == "coco") {
            nlohmann::json images = nlohmann::json::array();
            nlohmann::json annotations = nlohmann::json::array();
            std::unordered_map<std::string, int> catMap;
            nlohmann::json categories = nlohmann::json::array();
            int imgId = 1;
            int annId = 1;
            for (const auto& item : items) {
                auto full = m_store.findHardExample(item.value("id", ""));
                if (!full) continue;
                const std::string imgBytes = readFileBytes(full->value("imagePath", ""));
                if (imgBytes.empty()) continue;
                const std::string fname = item.value("id", "") + ".jpg";
                zip.addFile("images/" + fname,
                            reinterpret_cast<const uint8_t*>(imgBytes.data()), imgBytes.size());
                const int w = full->value("imageWidth", 640);
                const int h = full->value("imageHeight", 360);
                images.push_back(
                    {{"id", imgId}, {"file_name", fname}, {"width", w}, {"height", h}});
                auto anns = framedag_core::FramePacket::toCocoAnnotations(
                    imgId, (*full)["annotations"], w, h, annId);
                for (auto& a : anns) {
                    const std::string lbl = full->value("label", "object");
                    if (!catMap.count(lbl)) {
                        int cid = static_cast<int>(catMap.size()) + 1;
                        catMap[lbl] = cid;
                        categories.push_back({{"id", cid}, {"name", lbl}});
                    }
                    a["category_id"] = catMap[lbl];
                    annotations.push_back(std::move(a));
                }
                ++imgId;
            }
            if (categories.empty()) {
                categories.push_back({{"id", 1}, {"name", "object"}});
            }
            nlohmann::json coco = {
                {"images", images},
                {"annotations", annotations},
                {"categories", categories},
            };
            zip.addText("annotations/instances.json", coco.dump(2));
        } else {
            std::vector<std::string> classes;
            std::unordered_map<std::string, int> clsIdx;
            for (const auto& item : items) {
                auto full = m_store.findHardExample(item.value("id", ""));
                if (!full) continue;
                const std::string imgBytes = readFileBytes(full->value("imagePath", ""));
                if (imgBytes.empty()) continue;
                const std::string id = item.value("id", "");
                const std::string lbl = full->value("label", "object");
                if (!clsIdx.count(lbl)) {
                    clsIdx[lbl] = static_cast<int>(classes.size());
                    classes.push_back(lbl);
                }
                zip.addFile("images/train/" + id + ".jpg",
                            reinterpret_cast<const uint8_t*>(imgBytes.data()), imgBytes.size());
                const std::string txt = framedag_core::FramePacket::toYoloTxt(
                    (*full)["annotations"], full->value("imageWidth", 640),
                    full->value("imageHeight", 360));
                zip.addText("labels/train/" + id + ".txt", txt);
            }
            std::ostringstream yaml;
            yaml << "path: .\ntrain: images/train\nval: images/train\nnames:\n";
            for (size_t i = 0; i < classes.size(); ++i) {
                yaml << "  " << i << ": " << classes[i] << "\n";
            }
            zip.addText("data.yaml", yaml.str());
        }

        auto zipBytes = zip.finalize();
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "dataset.export", fmt,
                               "ok", std::to_string(items.size()) + " items")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        std::string body(reinterpret_cast<const char*>(zipBytes.data()), zipBytes.size());
        rc.send(makeBinaryResp(http::status::ok, "application/zip", std::move(body),
                            "attachment; filename=\"framedag_" + fmt + ".zip\"", rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/hard-examples/auto-collect") {
        if (!rc.requireScope("datasets:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }
        const std::string datasetId = body.value("datasetId", "");
        if (datasetId.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "dataset_id_required"}},
                                 rc.cors));
            return true;
        }
        auto ds = m_store.findDataset(datasetId);
        if (!ds) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "dataset_not_found"}},
                                 rc.cors));
            return true;
        }

        const std::string reqVersionId = body.value("versionId", "");
        nlohmann::json version;
        if (!reqVersionId.empty()) {
            auto v = m_store.findDatasetVersion(reqVersionId, true);
            if (!v || v->value("datasetId", "") != datasetId) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "version_not_found"}},
                                     rc.cors));
                return true;
            }
            if (v->value("status", "") != "draft") {
                rc.send(makeJsonResp(http::status::conflict, {{"error", "version_frozen"}},
                                     rc.cors));
                return true;
            }
            version = *v;
        } else {
            auto existingVers = m_store.listDatasetVersions(datasetId);
            int maxVer = 0;
            bool foundDraft = false;
            for (const auto& ev : existingVers) {
                if (!ev.is_object()) continue;
                maxVer = std::max(maxVer, ev.value("version", 0));
                if (!foundDraft && ev.value("status", "") == "draft") {
                    auto full = m_store.findDatasetVersion(ev.value("id", ""), true);
                    if (full) {
                        version = *full;
                        foundDraft = true;
                    }
                }
            }
            if (!foundDraft) {
                version = nlohmann::json({
                    {"id", "dsv_" + framedag_auth::randomHex(12)},
                    {"datasetId", datasetId},
                    {"version", maxVer + 1},
                    {"status", "draft"},
                    {"task", ds->value("task", "detection")},
                    {"labels", ds->value("labels", nlohmann::json::array())},
                    {"samples", nlohmann::json::array()},
                    {"source", "hard_example_loop"},
                    {"note", "Auto-collected hard examples"},
                    {"createdAt", nowMs()},
                });
            }
        }

        const std::string versionId = version.value("id", "");
        const std::filesystem::path samplesDir = std::filesystem::absolute(
            std::filesystem::path(m_cfg.dataDir) / "datasets" / datasetId / versionId / "samples");
        std::error_code ec;
        std::filesystem::create_directories(samplesDir, ec);
        if (ec) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "dataset_dir_failed"}}, rc.cors));
            return true;
        }

        nlohmann::json labels = version.value("labels", nlohmann::json::array());
        nlohmann::json samples = version.value("samples", nlohmann::json::array());
        std::unordered_set<std::string> labelSet;
        for (const auto& l : labels) {
            if (l.is_string()) labelSet.insert(l.get<std::string>());
        }

        std::unordered_set<std::string> filterIds;
        if (body.contains("hardExampleIds") && body["hardExampleIds"].is_array()) {
            for (const auto& idv : body["hardExampleIds"]) {
                if (idv.is_string()) filterIds.insert(idv.get<std::string>());
            }
        }
        const bool autoLabel = body.value("autoLabel", true);
        const std::string statusFilter =
            body.value("status", filterIds.empty() ? "pending" : "");
        const bool hasMinConf = body.contains("minConfidence") && body["minConfidence"].is_number();
        const bool hasMaxConf = body.contains("maxConfidence") && body["maxConfidence"].is_number();
        const double minConf = hasMinConf ? body["minConfidence"].get<double>() : 0.0;
        const double maxConf = hasMaxConf ? body["maxConfidence"].get<double>() : 1.0;

        auto allHx = m_store.listHardExamples(statusFilter, 500);
        int imported = 0;
        int skipped = 0;
        for (const auto& item : allHx) {
            if (!item.is_object()) continue;
            const std::string hxId = item.value("id", "");
            if (!filterIds.empty() && !filterIds.count(hxId)) continue;
            const double conf = item.value("confidence", 0.5);
            if (hasMinConf && conf < minConf) continue;
            if (hasMaxConf && conf > maxConf) continue;
            auto full = m_store.findHardExample(hxId);
            if (!full) {
                ++skipped;
                continue;
            }
            const std::string bytes = readFileBytes(full->value("imagePath", ""));
            if (bytes.empty()) {
                ++skipped;
                continue;
            }
            const size_t idx = samples.size();
            const auto dst = samplesDir / ("sample_" + std::to_string(idx) + ".img");
            if (!writeFileBytes(dst.string(), bytes.data(), bytes.size())) {
                ++skipped;
                continue;
            }
            std::string lbl = autoLabel ? full->value("label", "") : "unlabeled";
            if (lbl.empty() && autoLabel && full->contains("annotations") &&
                full->at("annotations").is_array() && !full->at("annotations").empty() &&
                full->at("annotations")[0].is_object()) {
                lbl = full->at("annotations")[0].value("label", "");
            }
            if (lbl.empty()) {
                lbl = labels.empty() ? "hard_example" : labels[0].get<std::string>();
            }
            if (!labelSet.count(lbl)) {
                labelSet.insert(lbl);
                labels.push_back(lbl);
            }
            nlohmann::json sampleDoc = {
                {"id", "s_" + std::to_string(idx)},
                {"imagePath", dst.string()},
                {"label", lbl},
                {"sourceType", "hard_example"},
                {"sourceId", hxId},
                {"autoLabeled", autoLabel},
                {"confidence", conf},
            };
            if (full->contains("annotations") && full->at("annotations").is_array()) {
                sampleDoc["annotations"] = full->at("annotations");
            }
            if (full->contains("imageWidth")) sampleDoc["width"] = (*full)["imageWidth"];
            if (full->contains("imageHeight")) sampleDoc["height"] = (*full)["imageHeight"];
            samples.push_back(std::move(sampleDoc));
            m_store.updateHardExampleStatus(hxId, "imported");
            ++imported;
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
                             {{"datasetId", datasetId},
                              {"versionId", versionId},
                              {"imported", imported},
                              {"skipped", skipped},
                              {"version", saved ? *saved : version}},
                             rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/hard-examples/from-debug") {
        if (!rc.requireScope("datasets:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }
        const std::string datasetId = body.value("datasetId", "");
        const std::string b64 = body.value("imageBase64", "");
        if (datasetId.empty() || b64.empty()) {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "dataset_and_image_required"}}, rc.cors));
            return true;
        }
        auto ds = m_store.findDataset(datasetId);
        if (!ds) {
            rc.send(makeJsonResp(http::status::not_found, {{"error", "dataset_not_found"}},
                                 rc.cors));
            return true;
        }
        auto decoded = framedag_auth::base64Decode(b64);
        if (!decoded || decoded->empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_base64"}},
                                 rc.cors));
            return true;
        }

        // Find or create draft dataset version
        nlohmann::json version;
        int maxVer = 0;
        bool foundDraft = false;
        for (const auto& ev : m_store.listDatasetVersions(datasetId)) {
            if (!ev.is_object()) continue;
            maxVer = std::max(maxVer, ev.value("version", 0));
            if (!foundDraft && ev.value("status", "") == "draft") {
                auto full = m_store.findDatasetVersion(ev.value("id", ""), true);
                if (full) {
                    version = *full;
                    foundDraft = true;
                }
            }
        }
        if (!foundDraft) {
            version = nlohmann::json({
                {"id", "dsv_" + framedag_auth::randomHex(12)},
                {"datasetId", datasetId},
                {"version", maxVer + 1},
                {"status", "draft"},
                {"task", ds->value("task", "detection")},
                {"labels", ds->value("labels", nlohmann::json::array())},
                {"samples", nlohmann::json::array()},
                {"source", "debug_feedback"},
                {"note", "Collected from Step Debug"},
                {"createdAt", nowMs()},
            });
        }

        const std::string versionId = version.value("id", "");
        const std::filesystem::path samplesDir = std::filesystem::absolute(
            std::filesystem::path(m_cfg.dataDir) / "datasets" / datasetId / versionId / "samples");
        const std::filesystem::path hxDir =
            std::filesystem::absolute(std::filesystem::path(m_cfg.dataDir) / "hard_examples");
        std::error_code ec;
        std::filesystem::create_directories(samplesDir, ec);
        std::filesystem::create_directories(hxDir, ec);

        const std::string hxId = "hx_" + framedag_auth::randomHex(12);
        const std::filesystem::path hxImg = hxDir / (hxId + ".jpg");
        writeFileBytes(hxImg.string(), decoded->data(), decoded->size());

        nlohmann::json labels = version.value("labels", nlohmann::json::array());
        nlohmann::json samples = version.value("samples", nlohmann::json::array());
        std::string lbl = body.value("label", "");
        nlohmann::json anns = body.contains("annotations") && body["annotations"].is_array()
                                  ? body["annotations"]
                                  : nlohmann::json::array();
        if (lbl.empty() && !anns.empty() && anns[0].is_object()) {
            lbl = anns[0].value("label", "");
        }
        if (lbl.empty()) {
            lbl = labels.empty() ? "hard_example" : labels[0].get<std::string>();
        }
        bool hasLbl = false;
        for (const auto& l : labels) {
            if (l.is_string() && l.get<std::string>() == lbl) hasLbl = true;
        }
        if (!hasLbl) labels.push_back(lbl);

        const size_t idx = samples.size();
        const auto dst = samplesDir / ("sample_" + std::to_string(idx) + ".img");
        if (!writeFileBytes(dst.string(), decoded->data(), decoded->size())) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "write_sample_failed"}}, rc.cors));
            return true;
        }

        m_store.insertHardExample({
            {"id", hxId},
            {"eventId", ""},
            {"pipelineId", body.value("pipelineId", "")},
            {"deploymentId", ""},
            {"label", lbl},
            {"confidence", body.value("confidence", 0.5)},
            {"imagePath", hxImg.string()},
            {"imageWidth", body.value("width", 640)},
            {"imageHeight", body.value("height", 360)},
            {"annotations", anns},
            {"status", "imported"},
            {"createdAt", nowMs()},
        });

        samples.push_back({
            {"id", "s_" + std::to_string(idx)},
            {"imagePath", dst.string()},
            {"label", lbl},
            {"annotations", anns},
            {"sourceType", "debug_feedback"},
            {"sourceId", hxId},
            {"autoLabeled", true},
        });
        version["labels"] = labels;
        version["samples"] = samples;
        if (!m_store.upsertDatasetVersion(version)) {
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "persist_failed"}}, rc.cors));
            return true;
        }
        auto saved = m_store.findDatasetVersion(versionId, false);
        rc.send(makeJsonResp(http::status::created,
                             {{"hardExampleId", hxId},
                              {"datasetId", datasetId},
                              {"versionId", versionId},
                              {"imported", 1},
                              {"version", saved ? *saved : version}},
                             rc.cors));
        return true;
    }
    return false;
}

bool ControlPlaneServer::handleStreamRoutes(RequestContext& rc) {
    // Streams Management
    if (rc.req.method() == http::verb::get && rc.path == "/v1/streams") {
        if (!rc.requireScope("streams:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"streams", m_store.listStreams(false)}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/framedag/local-video") {
        if (!rc.requireScope("streams:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        if (!body.is_object()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "invalid_json"}}, rc.cors));
            return true;
        }

        bool wantVideo = true;
        bool wantAudio = true;
        if (body.contains("tracks")) {
            if (!body["tracks"].is_object()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_tracks"}}, rc.cors));
                return true;
            }
            wantVideo = body["tracks"].value("video", true);
            wantAudio = body["tracks"].value("audio", true);
            if (!wantVideo && !wantAudio) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "tracks_required"}}, rc.cors));
                return true;
            }
        }

        std::string filename;
        if (body.contains("filename") && body["filename"].is_string()) {
            filename = body["filename"].get<std::string>();
        }
        std::string localPath;
        if (body.contains("localPath") && body["localPath"].is_string()) {
            localPath = body["localPath"].get<std::string>();
        }
        if (filename.empty() && !localPath.empty()) {
            filename = std::filesystem::path(localPath).filename().string();
        }
        if (filename.empty()) filename = "upload.webm";

        std::string contentBase64;
        std::string sourceUrl;
        if (body.contains("contentBase64") && body["contentBase64"].is_string() &&
            !body["contentBase64"].get<std::string>().empty()) {
            contentBase64 = body["contentBase64"].get<std::string>();
            if (contentBase64.starts_with("data:")) {
                const size_t comma = contentBase64.find(',');
                if (comma != std::string::npos) contentBase64 = contentBase64.substr(comma + 1);
            }
            auto decoded = framedag_auth::base64Decode(contentBase64);
            if (!decoded) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "invalid_base64"}}, rc.cors));
                return true;
            }
            if (decoded->empty()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "empty_video_content"}}, rc.cors));
                return true;
            }
            contentBase64 = framedag_auth::base64Encode(*decoded);
        } else if (!localPath.empty()) {
            const std::string bytes = readFileBytes(localPath);
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::bad_request,
                                     {{"error", "empty_video_content"}}, rc.cors));
                return true;
            }
            contentBase64 = framedag_auth::base64Encode(bytes);
        } else if (body.contains("url") && body["url"].is_string() &&
                   !body["url"].get<std::string>().empty()) {
            sourceUrl = body["url"].get<std::string>();
        } else {
            rc.send(makeJsonResp(http::status::bad_request,
                                 {{"error", "missing_video_source"}}, rc.cors));
            return true;
        }

        {
            std::string cfgErr;
            if (!ensureFramedagConfigured(cfgErr)) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                     {{"error", "framedag_not_configured"},
                                      {"detail", cfgErr}}, rc.cors));
                return true;
            }
        }

        const std::string displayName =
            body.value("name", filename.empty() ? std::string("Local video") : filename);
        std::string sessionId = body.value("sessionId", "");
        bool createdSession = false;
        int edgeStatus = 0;
        std::string edgeErr;
        if (sessionId.empty()) {
            auto session = framedagRequest("POST", "/v1/sessions", {{"name", displayName}},
                                           edgeStatus, edgeErr);
            if (edgeStatus < 200 || edgeStatus >= 300 || !session.is_object()) {
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", "framedag_session_failed"},
                                      {"detail", edgeErr}}, rc.cors));
                return true;
            }
            sessionId = session.value("_id", session.value("id", ""));
            if (sessionId.empty()) {
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", "framedag_session_failed"},
                                      {"detail", "missing session id"}}, rc.cors));
                return true;
            }
            createdSession = true;
        }

        std::string mediaStreamId;
        nlohmann::json streamingIn = nlohmann::json::object();
        auto cleanupEdge = [&](bool deleteOwnedSession) {
            int st = 0;
            std::string err;
            if (!mediaStreamId.empty()) {
                framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId) +
                                             "/media-streams/" + urlEncodePath(mediaStreamId),
                                nlohmann::json::object(), st, err);
            }
            if (deleteOwnedSession && createdSession) {
                framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(sessionId),
                                nlohmann::json::object(), st, err);
            }
        };

        nlohmann::json sinBody = {
            {"transportProtocol", body.value("transportProtocol", "tcp")},
        };
        if (!contentBase64.empty()) {
            sinBody["contentBase64"] = contentBase64;
            sinBody["filename"] = filename;
        } else {
            sinBody["url"] = sourceUrl;
        }
        streamingIn = framedagRequest(
            "POST", "/v1/sessions/" + urlEncodePath(sessionId) + "/streaming-ins",
            sinBody, edgeStatus, edgeErr);
        if (edgeStatus < 200 || edgeStatus >= 300 || !streamingIn.is_object() ||
            streamingIn.value("id", "").empty()) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::bad_gateway,
                                 {{"error", "framedag_streaming_in_failed"},
                                  {"detail", edgeErr}}, rc.cors));
            return true;
        }
        mediaStreamId = streamingIn.value("id", "");

        const std::string workerId = resolveWorkerId(body.value("workerId", ""));
        if (workerId.empty()) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::service_unavailable,
                                 {{"error", "no_platform_agent_available"}}, rc.cors));
            return true;
        }

        std::string streamId = body.value("id", body.value("streamId", ""));
        if (streamId.empty()) streamId = "str_" + framedag_auth::randomHex(6);
        if (m_store.findStream(streamId, false)) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::conflict, {{"error", "stream_exists"}}, rc.cors));
            return true;
        }

        const std::string instanceId = body.value("instanceId", "default");
        nlohmann::json source = {
            {"type", "framedag"},
            {"instanceId", instanceId},
            {"sessionId", sessionId},
            {"mediaStreamId", mediaStreamId},
            {"tracks", {{"video", wantVideo}, {"audio", wantAudio}}},
        };
        if (body.contains("selector") && body["selector"].is_object()) {
            source["selector"] = body["selector"];
        }
        nlohmann::json framedagExtra = source;
        framedagExtra["managedStreamingIn"] = true;
        framedagExtra["ownedSession"] = createdSession;
        framedagExtra["uploadedFilename"] = filename;
        nlohmann::json extra = {{"framedag", framedagExtra}};
        nlohmann::json tags = nlohmann::json::array({"framedag", "local-video"});
        if (body.contains("tags") && body["tags"].is_array()) tags = body["tags"];
        nlohmann::json streamDoc = {
            {"id", streamId},
            {"name", displayName},
            {"description", body.value("description", "Local video imported via FrameDAG streaming-in")},
            {"protocol", "framedag"},
            {"uri", "framedag://" + instanceId + "/" + sessionId + "/" + mediaStreamId},
            {"ingestMode", "gateway"},
            {"lifecycleMode", body.value("lifecycleMode", "always_on")},
            {"idleTimeoutSec", body.value("idleTimeoutSec", 0)},
            {"preRollSec", body.value("preRollSec", 0)},
            {"tags", tags},
            {"workerId", workerId},
            {"source", source},
            {"extra", extra},
        };
        if (!m_store.insertStream(streamDoc)) {
            cleanupEdge(true);
            rc.send(makeJsonResp(http::status::internal_server_error,
                                 {{"error", "store_failed"}}, rc.cors));
            return true;
        }

        if (body.value("autoStart", true)) {
            std::string startErr;
            if (!startFramedagStream(streamDoc, workerId, startErr)) {
                m_store.deleteStream(streamId);
                cleanupEdge(true);
                if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                            "framedag.local_video", streamId, "error")) {
                    spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
                }
                rc.send(makeJsonResp(http::status::bad_gateway,
                                     {{"error", "framedag_stream_start_failed"},
                                      {"detail", startErr}}, rc.cors));
                return true;
            }
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                    "framedag.local_video", streamId, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        nlohmann::json out = *m_store.findStream(streamId, false);
        rc.send(makeJsonResp(http::status::created,
                             {{"id", streamId},
                              {"stream", out},
                              {"sessionId", sessionId},
                              {"streamingInId", mediaStreamId},
                              {"mediaStreamId", mediaStreamId},
                              {"streamingIn", streamingIn},
                              {"createdSession", createdSession}},
                             rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/streams/ingest-hook") {
        if (!rc.requireScope("streams:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string action = body.value("action", "publish");
        const std::string sid = body.value("streamId", body.value("stream_id", ""));
        if (sid.empty()) {
            rc.send(makeJsonResp(http::status::bad_request, {{"error", "missing_stream_id"}}, rc.cors));
            return true;
        }
        if (action == "publish" || action == "online") {
            if (!m_store.findStream(sid, false)) {
                if (!m_store.insertStream({
                    {"id", sid},
                    {"name", body.value("name", sid)},
                    {"protocol", body.value("protocol", "rtsp")},
                    {"uri", body.value("uri", "")},
                    {"ingestMode", "push"},
                    {"lifecycleMode", body.value("lifecycleMode", "always_on")},
                    {"tags", body.value("tags", nlohmann::json::array({"push"}))},
                })) {
                    spdlog::warn("Persistence operation failed: {}", "insertStream");
                }
            }
            if (!m_store.updateStreamStatus(sid, "online", body.value("fps", 0.0),
                                       body.value<int64_t>("bitrateKbps", 0),
                                       body.value("width", 0), body.value("height", 0),
                                       body.value("codec", ""), "", nowMs())) {
                spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
            }
        } else {
            if (!m_store.updateStreamStatus(sid, "offline", 0, 0, 0, 0, "", "push_disconnected", 0)) {
                spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
            }
        }
        rc.send(makeJsonResp(http::status::ok, {{"ok", true}, {"streamId", sid}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/streams") {
        if (!rc.requireScope("streams:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        body = normalizeFramedagStreamBody(body);
        const std::string sid = body.value("id", "str_" + framedag_auth::randomHex(6));
        body["id"] = sid;
        const std::string proto = body.value("protocol", "rtsp");
        if (!m_store.insertStream(body)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "stream_exists"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "stream.create", sid,
                               "ok", body.value("protocol", "rtsp"))) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created, *m_store.findStream(sid, false), rc.cors));
        return true;
    }
    {
        static const std::regex strRe("^/v1/streams/([^/]+)$");
        static const std::regex strProbeRe("^/v1/streams/([^/]+)/probe$");
        static const std::regex strActRe("^/v1/streams/([^/]+)/(start|stop)$");
        static const std::regex strSnapRe("^/v1/streams/([^/]+)/snapshot$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, strRe)) {
            if (!rc.requireScope("streams:read")) return true;
            auto s = m_store.findStream(m[1].str(), false);
            if (!s) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *s, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::put && std::regex_match(rc.path, m, strRe)) {
            if (!rc.requireScope("streams:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            nlohmann::json existingExtra = nlohmann::json::object();
            if (auto existing = m_store.findStream(m[1].str(), true)) {
                existingExtra = existing->value("extra", nlohmann::json::object());
            }
            body = normalizeFramedagStreamBody(body, existingExtra);
            if (!m_store.updateStream(m[1].str(), body)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "stream.update",
                                   m[1].str(), "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findStream(m[1].str(), false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, strRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string sid = m[1].str();
            auto s = m_store.findStream(sid, true);
            if (s) {
                if (s->value("protocol", "") == "framedag") {
                    std::string serr;
                    stopFramedagStream(*s, serr);
                    nlohmann::json extra = s->value("extra", nlohmann::json::object());
                    nlohmann::json f = extra.is_object()
                                           ? extra.value("framedag", nlohmann::json::object())
                                           : nlohmann::json::object();
                    if (f.is_object() && f.value("managedStreamingIn", false)) {
                        const std::string fsid = f.value("sessionId", "");
                        const std::string fmsid = f.value("mediaStreamId", "");
                        int st = 0;
                        std::string ferr;
                        if (!fsid.empty() && !fmsid.empty()) {
                            framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(fsid) +
                                                         "/media-streams/" + urlEncodePath(fmsid),
                                            nlohmann::json::object(), st, ferr);
                        }
                        if (!fsid.empty() && f.value("ownedSession", false)) {
                            framedagRequest("DELETE", "/v1/sessions/" + urlEncodePath(fsid),
                                            nlohmann::json::object(), st, ferr);
                        }
                    }
                } else {
                    auto waddr = resolveWorkerAddress(s->value("workerId", ""));
                    if (!waddr.empty()) {
                        auto stub = getWorkerStub(waddr);
                        grpc::ClientContext ctx;
                        setRpcDeadline(ctx, std::chrono::seconds(5));
                        framedag::worker::StreamIdRequest sr;
                        sr.set_stream_id(sid);
                        framedag::common::StatusReply rep;
                        stub->StopStream(&ctx, sr, &rep);
                    }
                }
            }
            const bool ok = m_store.deleteStream(sid);
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "stream.delete", sid,
                                   ok ? "ok" : "not_found")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, strProbeRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string sid = m[1].str();
            auto s = m_store.findStream(sid, true);
            if (!s) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            auto waddr = resolveWorkerAddress(s->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(15));
            framedag::worker::ProbeStreamRequest preq;
            preq.set_stream_id(sid);
            preq.set_protocol(s->value("protocol", "test_pattern"));
            preq.set_uri(s->value("uri", ""));
            preq.set_auth_json(s->value("auth", nlohmann::json::object()).dump());
            preq.set_extra_json(s->value("extra", nlohmann::json::object()).dump());
            preq.set_timeout_ms(8000);
            framedag::worker::ProbeStreamReply prep;
            auto st = stub->ProbeStream(&ctx, preq, &prep);
            if (!st.ok() || !prep.ok()) {
                const std::string emsg = st.ok() ? prep.error() : st.error_message();
                if (!m_store.updateStreamStatus(sid, "error", 0, 0, 0, 0, "", emsg, 0)) {
                    spdlog::warn("Persistence operation failed: {}", "updateStreamStatus");
                }
                rc.send(makeJsonResp(http::status::bad_gateway,
                                  {{"ok", false}, {"error", "probe_failed"}, {"detail", emsg}},
                                  rc.cors));
                return true;
            }
            const auto& info = prep.info();
            if (!info.first_frame_jpeg().empty()) {
                const auto snapPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" /
                                       ("stream_" + sid + ".jpg"))
                                          .string();
                if (!writeFileBytes(snapPath, info.first_frame_jpeg().data(),
                                    info.first_frame_jpeg().size())) {
                    spdlog::warn("Failed to write stream probe snapshot {}", snapPath);
                }
            }
            nlohmann::json pinfo = {
                {"codec", info.codec()},
                {"width", info.width()},
                {"height", info.height()},
                {"fps", info.fps()},
                {"bitrateKbps", info.bitrate_kbps()},
                {"probedAtMs", nowMs()},
            };
            if (!m_store.updateStreamProbeInfo(sid, pinfo)) {
                spdlog::warn("Persistence operation failed: {}", "updateStreamProbeInfo");
            }
            rc.send(makeJsonResp(
                http::status::ok,
                {{"ok", true},
                 {"info", pinfo},
                 {"firstFrameJpegBase64", framedag_auth::base64Encode(info.first_frame_jpeg())},
                 {"stream", *m_store.findStream(sid, false)}},
                rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, strActRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string sid = m[1].str();
            const std::string act = m[2].str();
            auto s = m_store.findStream(sid, true);
            if (!s) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            std::string aerr;
            const bool ok = (act == "start") ? startStreamInternal(*s, aerr)
                                             : stopStreamInternal(sid, aerr);
            if (!ok) {
                const bool fdNotConfigured = aerr.rfind("framedag_not_configured", 0) == 0;
                rc.send(makeJsonResp(fdNotConfigured ? http::status::service_unavailable
                                                     : http::status::bad_gateway,
                                  fdNotConfigured
                                      ? nlohmann::json{{"error", "framedag_not_configured"},
                                                       {"detail", aerr}}
                                      : nlohmann::json{{"error", act + "_failed"},
                                                       {"detail", aerr}},
                                  rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findStream(sid, false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, strSnapRe)) {
            if (!rc.requireScope("streams:read")) return true;
            const auto snapPath = (std::filesystem::path(m_cfg.dataDir) / "snapshots" /
                                   ("stream_" + m[1].str() + ".jpg"))
                                      .string();
            auto bytes = readFileBytes(snapPath);
            if (bytes.empty()) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "snapshot_not_found"}},
                                  rc.cors));
                return true;
            }
            rc.send(makeBinaryResp(http::status::ok, "image/jpeg", std::move(bytes), "", rc.cors));
            return true;
        }
    }
    return false;
}

bool ControlPlaneServer::handlePolicyTriggerRoutes(RequestContext& rc) {
    // Activation Policies
    if (rc.req.method() == http::verb::get && rc.path == "/v1/policies") {
        if (!rc.requireScope("policies:read")) return true;
        rc.send(makeJsonResp(http::status::ok, {{"policies", m_store.listPolicies()}}, rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::post && rc.path == "/v1/policies") {
        if (!rc.requireScope("policies:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string pid = body.value("id", "pol_" + framedag_auth::randomHex(6));
        body["id"] = pid;
        if (!m_store.insertPolicy(body)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "policy_exists"}}, rc.cors));
            return true;
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "policy.create", pid,
                               "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        rc.send(makeJsonResp(http::status::created, *m_store.findPolicy(pid), rc.cors));
        return true;
    }
    {
        static const std::regex polRe("^/v1/policies/([^/]+)$");
        static const std::regex polSimRe("^/v1/policies/([^/]+)/simulate$");
        std::smatch m;
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, polRe)) {
            if (!rc.requireScope("policies:read")) return true;
            auto p = m_store.findPolicy(m[1].str());
            if (!p) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *p, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::put && std::regex_match(rc.path, m, polRe)) {
            if (!rc.requireScope("policies:write")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            if (!m_store.updatePolicy(m[1].str(), body)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            // Re-evaluate all running deployments bound to this policy
            for (const auto& d : m_store.listDeployments()) {
                if (d.value("status", "") == "running" && d.value("policyId", "") == m[1].str()) {
                    reconcileDeployment(d, true);
                }
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "policy.update",
                                   m[1].str(), "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findPolicy(m[1].str()), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, polRe)) {
            if (!rc.requireScope("policies:write")) return true;
            const bool ok = m_store.deletePolicy(m[1].str());
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::not_found, {{"ok", ok}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, polSimRe)) {
            if (!rc.requireScope("policies:read")) return true;
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            nlohmann::json pol;
            if (body.contains("policy") && body["policy"].is_object()) {
                pol = body["policy"];
            } else {
                auto found = m_store.findPolicy(m[1].str());
                if (!found) {
                    rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                    return true;
                }
                pol = *found;
            }
            const int64_t ts = body.value<int64_t>("epochMs", nowMs());
            std::vector<std::string> evTypes;
            if (body.contains("events") && body["events"].is_array()) {
                for (const auto& e : body["events"]) {
                    if (e.is_string()) evTypes.push_back(e.get<std::string>());
                }
            }
            const bool simMotion = body.value("motion", false);
            auto res = PolicyEngine::simulate(pol, ts, evTypes, simMotion);
            rc.send(makeJsonResp(http::status::ok,
                              {{"activationState", res.activationState},
                               {"active", res.active},
                               {"targetFps", res.targetFps},
                               {"alertEnabled", res.alertEnabled},
                               {"reason", res.reason},
                               {"matchedRules", res.matchedRules}},
                              rc.cors));
            return true;
        }
    }

    // Deployment policy binding & manual override
    {
        static const std::regex depPolRe("^/v1/deployments/([^/]+)/policy$");
        static const std::regex depOvRe("^/v1/deployments/([^/]+)/override$");
        std::smatch m;
        if (rc.req.method() == http::verb::patch && std::regex_match(rc.path, m, depPolRe)) {
            if (!rc.requireScope("policies:write")) return true;
            const std::string depId = m[1].str();
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            if (!m_store.updateDeploymentPolicy(depId, body.value("policyId", ""),
                                                body.value("streamId", ""))) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
            rc.send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, depOvRe)) {
            if (!rc.requireScope("policies:write")) return true;
            const std::string depId = m[1].str();
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string mode = body.value("mode", "clear"); // force_on | suppress | clear
            const int durSec = body.value("durationSec", 1800);
            nlohmann::json ov = nlohmann::json::object();
            if (mode != "clear") {
                ov = {
                    {"mode", mode},
                    {"expires_at_ms", durSec > 0 ? nowMs() + static_cast<int64_t>(durSec) * 1000 : 0},
                    {"actor", rc.principal.subject},
                };
            }
            if (!m_store.updateDeploymentOverride(depId, ov)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "deployment.override", depId, "ok", mode)) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, *m_store.findDeployment(depId), rc.cors));
            return true;
        }
    }

    // External Trigger API & History
    if (rc.req.method() == http::verb::post && rc.path == "/v1/triggers/fire") {
        if (!rc.requireScope("triggers:fire")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        ExternalTriggerEvent ev;
        ev.eventType = body.value("eventType", body.value("event_type", "manual.trigger"));
        ev.source = body.value("source", "api");
        ev.streamId = body.value("streamId", body.value("stream_id", ""));
        ev.deploymentId = body.value("deploymentId", body.value("deployment_id", ""));
        ev.payload = body.value("payload", nlohmann::json::object());
        ev.timestampMs = nowMs();

        auto deps = m_store.listDeployments();
        nlohmann::json polMap = nlohmann::json::object();
        for (const auto& p : m_store.listPolicies()) polMap[p.value("id", "")] = p;
        auto matched = m_policyEngine.fireExternalTrigger(ev, deps, polMap, ev.timestampMs);
        for (const auto& depId : matched) {
            if (auto d = m_store.findDeployment(depId)) reconcileDeployment(*d, true);
        }
        const std::string trgId = "trg_" + framedag_auth::randomHex(6);
        if (!m_store.insertTriggerLog({
                {"id", trgId},
                {"eventType", ev.eventType},
                {"source", ev.source},
                {"streamId", ev.streamId},
                {"deploymentId", ev.deploymentId},
                {"payload", ev.payload},
                {"matchedDeployments", matched},
                {"timestampMs", ev.timestampMs},
            })) {
            spdlog::warn("Failed to persist trigger log {}", trgId);
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"ok", true},
                           {"id", trgId},
                           {"eventType", ev.eventType},
                           {"matchedDeployments", matched}},
                          rc.cors));
        return true;
    }
    if (rc.req.method() == http::verb::get && rc.path == "/v1/triggers/history") {
        if (!rc.requireScope("policies:read")) return true;
        int64_t limit = 100;
        if (!rc.queryInt("limit", 100, 1, 1000, limit)) return true;
        rc.send(makeJsonResp(http::status::ok,
                          {{"triggers", m_store.listTriggerLogs(static_cast<int>(limit))}},
                          rc.cors));
        return true;
    }
    return false;
}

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


bool ControlPlaneServer::handleDeviceRoutes(RequestContext& rc) {
    // Device Management APIs
    if (rc.req.method() == http::verb::get && rc.path == "/v1/devices/gb28181/info") {
        if (!rc.requireScope("devices:read")) return true;
        nlohmann::json regArr = nlohmann::json::array();
        if (m_gbServer) {
            for (const auto& s : m_gbServer->listRegisteredDevices()) {
                auto existing = m_store.findDeviceByFingerprint("", "", s.gbDeviceId, false);
                nlohmann::json chs = nlohmann::json::array();
                for (const auto& c : s.channels) {
                    chs.push_back({
                        {"deviceId", c.deviceId},
                        {"name", c.name},
                        {"status", c.status},
                        {"ptzSupported", c.ptzSupported},
                    });
                }
                regArr.push_back({
                    {"gbDeviceId", s.gbDeviceId},
                    {"remoteIp", s.remoteIp},
                    {"remotePort", s.remotePort},
                    {"status", s.status},
                    {"lastRegisterMs", s.lastRegisterMs},
                    {"lastKeepaliveMs", s.lastKeepaliveMs},
                    {"channelCount", s.channels.size()},
                    {"channels", std::move(chs)},
                    {"adopted", existing.has_value()},
                    {"matchedDeviceId", existing ? existing->value("id", "") : ""},
                });
            }
        }
        rc.send(makeJsonResp(http::status::ok,
                          {{"enabled", m_gbServer != nullptr},
                           {"sipId", m_cfg.gb28181SipId},
                           {"realm", m_cfg.gb28181Realm},
                           {"host", m_cfg.gb28181Host},
                           {"port", m_gbServer ? m_gbServer->boundPort() : m_cfg.gb28181Port},
                           {"autoAdopt", m_cfg.gb28181AutoAdopt},
                           {"registeredDevices", std::move(regArr)}},
                          rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/devices/scan") {
        if (!rc.requireScope("devices:read")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string workerId = body.value("workerId", "");
        const std::string waddr = resolveWorkerAddress(workerId);
        if (waddr.empty()) {
            rc.send(makeJsonResp(http::status::service_unavailable,
                              {{"error", "no_worker_available"}}, rc.cors));
            return true;
        }
        const std::string scanId = "scan_" + framedag_auth::randomHex(5);
        auto stub = getWorkerStub(waddr);
        grpc::ClientContext ctx;
        const int64_t timeoutMs =
            std::clamp<int64_t>(jInt64(body, "timeoutMs", 2000), 100, 60000);
        ctx.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::milliseconds(timeoutMs + 4000));
        framedag::worker::ScanDevicesRequest sreq;
        if (body.contains("protocols") && body["protocols"].is_array()) {
            for (const auto& p : body["protocols"]) {
                if (p.is_string()) sreq.add_protocols(p.get<std::string>());
            }
        }
        sreq.set_cidr(jStr(body, "cidr", ""));
        sreq.set_timeout_ms(static_cast<int32_t>(timeoutMs));
        if (body.contains("extra") && body["extra"].is_object()) {
            sreq.set_extra_json(body["extra"].dump());
        }

        nlohmann::json items = nlohmann::json::array();
        auto reader = stub->ScanDevices(&ctx, sreq);
        framedag::common::DiscoveredDevice d;
        while (reader->Read(&d)) {
            nlohmann::json item = {
                {"protocol", d.protocol()},
                {"vendor", d.vendor()},
                {"model", d.model()},
                {"serialNumber", d.serial_number()},
                {"macAddress", d.mac_address()},
                {"host", d.host()},
                {"port", d.port()},
                {"rtspPort", d.rtsp_port()},
                {"xaddr", d.xaddr()},
                {"endpointUuid", d.endpoint_uuid()},
                {"firmwareVersion", d.firmware_version()},
                {"activated", d.activated()},
                {"channelCount", d.channel_count()},
                {"extra", parseJsonSafe(d.extra_json(), nlohmann::json::object())},
                {"workerId", workerId},
            };
            items.push_back(annotateDiscoveredDevice(item));
        }
        nlohmann::json session = {
            {"scanId", scanId},
            {"workerId", workerId},
            {"status", "completed"},
            {"devices", items},
            {"finishedAtMs", nowMs()},
        };
        {
            std::lock_guard<std::mutex> lock(m_scanMutex);
            constexpr size_t kMaxScanSessions = 128;
            while (m_scanSessions.size() >= kMaxScanSessions) {
                auto oldest = m_scanSessions.begin();
                for (auto it = m_scanSessions.begin(); it != m_scanSessions.end(); ++it) {
                    if (jInt64(it->second, "finishedAtMs", 0) <
                        jInt64(oldest->second, "finishedAtMs", 0)) {
                        oldest = it;
                    }
                }
                if (oldest == m_scanSessions.end()) break;
                m_scanSessions.erase(oldest);
            }
            m_scanSessions[scanId] = session;
        }
        rc.send(makeJsonResp(http::status::ok, session, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::get && rc.path == "/v1/devices") {
        if (!rc.requireScope("devices:read")) return true;
        auto list = m_store.listDevices(false);
        if (rc.query.count("protocol") && !rc.query["protocol"].empty()) {
            nlohmann::json filtered = nlohmann::json::array();
            for (auto& d : list) {
                if (d.value("protocol", "") == rc.query["protocol"]) filtered.push_back(std::move(d));
            }
            list = std::move(filtered);
        }
        rc.send(makeJsonResp(http::status::ok, {{"devices", std::move(list)}}, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/devices") {
        if (!rc.requireScope("devices:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const std::string id = body.value("id", "dev_" + framedag_auth::randomHex(5));
        body["id"] = id;
        if (!body.contains("name") || body.value("name", "").empty()) {
            body["name"] = body.value("host", body.value("gbDeviceId", id));
        }
        if (!m_store.insertDevice(body)) {
            rc.send(makeJsonResp(http::status::conflict, {{"error", "device_create_failed"}}, rc.cors));
            return true;
        }
        // Insert initial default channel so device can immediately map to streams
        const std::string proto = body.value("protocol", "onvif");
        const std::string host = body.value("host", "");
        const int rtspPort = body.value("rtspPort", 554);
        std::string mainUri;
        std::string subUri;
        if (proto == "hik_sadp") {
            mainUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/Streaming/Channels/101";
            subUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/Streaming/Channels/102";
        } else if (proto == "dahua_dhip") {
            mainUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=0";
            subUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=1";
        } else if (proto == "gb28181") {
            const std::string gid = body.value("gbDeviceId", "");
            mainUri = "gb28181://" + gid + "/" + gid;
        } else if (proto == "v4l2") {
            mainUri = host;
        } else {
            mainUri = "rtsp://" + host + ":" + std::to_string(rtspPort) + "/stream1";
        }
        nlohmann::json profs = nlohmann::json::array({
            {{"profile", "main"}, {"token", "main"}, {"codec", "h264"}, {"width", 1920}, {"height", 1080}, {"fps", 25}, {"uri", mainUri}},
        });
        if (!subUri.empty()) {
            profs.push_back({{"profile", "sub"}, {"token", "sub"}, {"codec", "h264"}, {"width", 640}, {"height", 360}, {"fps", 15}, {"uri", subUri}});
        }
        if (!m_store.replaceDeviceChannels(id, nlohmann::json::array({{
            {"channelNo", 1},
            {"externalId", proto == "gb28181" ? body.value("gbDeviceId", "1") : "1"},
            {"name", body.value("name", id) + " Channel 1"},
            {"status", "online"},
            {"ptzSupported", proto == "hik_sadp" || proto == "onvif" || proto == "gb28181"},
            {"profiles", profs},
        }}))) {
            spdlog::warn("Persistence operation failed: {}", "replaceDeviceChannels");
        }
        if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "device.create", id, "ok")) {
            spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
        }
        auto created = *m_store.findDevice(id, false);
        created["channels"] = m_store.listDeviceChannels(id);
        rc.send(makeJsonResp(http::status::created, created, rc.cors));
        return true;
    }

    if (rc.req.method() == http::verb::post && rc.path == "/v1/devices/batch-adopt") {
        if (!rc.requireScope("devices:write")) return true;
        nlohmann::json body;
        if (!rc.parseBody(body)) return true;
        const auto defaultAuth = body.value("auth", nlohmann::json::object());
        const bool createMainStream = body.value("createMainStream", true);
        const std::string workerId = body.value("workerId", "");
        nlohmann::json adopted = nlohmann::json::array();

        if (body.contains("devices") && body["devices"].is_array()) {
            for (const auto& item : body["devices"]) {
                const std::string mac = item.value("macAddress", "");
                const std::string sn = item.value("serialNumber", "");
                const std::string gbId = item.value("gbDeviceId", "");
                auto existing = m_store.findDeviceByFingerprint(mac, sn, gbId, false);
                std::string devId;
                if (existing) {
                    devId = existing->value("id", "");
                    const std::string oldHost = existing->value("host", "");
                    const std::string newHost = item.value("host", oldHost);
                    nlohmann::json patch = {{"host", newHost}, {"port", item.value("port", existing->value("port", 80))}};
                    if (defaultAuth.is_object() && !defaultAuth.empty()) patch["auth"] = defaultAuth;
                    if (!m_store.updateDevice(devId, patch)) {
                        spdlog::warn("Persistence operation failed: {}", "updateDevice");
                    }
                    if (!oldHost.empty() && !newHost.empty() && oldHost != newHost) {
                        m_store.syncDeviceHostToStreams(devId, oldHost, newHost);
                    }
                } else {
                    devId = "dev_" + framedag_auth::randomHex(5);
                    nlohmann::json doc = item;
                    doc["id"] = devId;
                    if (!doc.contains("name") || doc.value("name", "").empty()) {
                        const std::string mdl = doc.value("model", "");
                        const std::string h = doc.value("host", "");
                        doc["name"] = mdl.empty() ? h : (mdl + " (" + h + ")");
                    }
                    if (!workerId.empty() && doc.value("workerId", "").empty()) {
                        doc["workerId"] = workerId;
                    }
                    doc["auth"] = item.contains("auth") && item["auth"].is_object() && !item["auth"].empty()
                                      ? item["auth"]
                                      : defaultAuth;
                    if (!m_store.insertDevice(doc)) {
                        spdlog::warn("Persistence operation failed: {}", "insertDevice");
                    }

                    const std::string proto = doc.value("protocol", "onvif");
                    const std::string host = doc.value("host", "");
                    const int rtspPort = doc.value("rtspPort", 554);
                    std::string uri = proto == "hik_sadp"
                                          ? ("rtsp://" + host + ":" + std::to_string(rtspPort) + "/Streaming/Channels/101")
                                          : proto == "dahua_dhip"
                                                ? ("rtsp://" + host + ":" + std::to_string(rtspPort) + "/cam/realmonitor?channel=1&subtype=0")
                                                : proto == "gb28181"
                                                      ? ("gb28181://" + gbId + "/" + gbId)
                                                      : proto == "v4l2"
                                                            ? host
                                                            : ("rtsp://" + host + ":" + std::to_string(rtspPort) + "/stream1");
                    if (!m_store.replaceDeviceChannels(devId, nlohmann::json::array({{
                        {"channelNo", 1},
                        {"externalId", proto == "gb28181" ? gbId : "1"},
                        {"name", doc.value("name", devId) + " Channel 1"},
                        {"status", "online"},
                        {"ptzSupported", proto == "hik_sadp" || proto == "onvif" || proto == "gb28181"},
                        {"profiles", nlohmann::json::array({{
                            {"profile", "main"}, {"token", "main"}, {"codec", "h264"},
                            {"width", 1920}, {"height", 1080}, {"fps", 25}, {"uri", uri},
                        }})},
                    }}))) {
                        spdlog::warn("Persistence operation failed: {}", "replaceDeviceChannels");
                    }
                }

                if (createMainStream) {
                    auto chs = m_store.listDeviceChannels(devId);
                    if (!chs.empty()) {
                        const auto& ch = chs[0];
                        if (ch["streams"].empty() && !ch["profiles"].empty()) {
                            const auto& prof = ch["profiles"][0];
                            const std::string sid = "str_" + framedag_auth::randomHex(5);
                            const std::string proto = item.value("protocol", "rtsp");
                            const std::string sProto = (proto == "v4l2") ? "v4l2"
                                                       : (proto == "gb28181") ? "gb28181"
                                                                              : "rtsp";
                            if (!m_store.insertStream({
                                {"id", sid},
                                {"name", ch.value("name", sid) + " (Main Stream)"},
                                {"protocol", sProto},
                                {"uri", prof.value("uri", "")},
                                {"ingestMode", sProto == "gb28181" ? "push" : "pull"},
                                {"lifecycleMode", "on_demand"},
                                {"workerId", workerId},
                                {"deviceId", devId},
                                {"channelId", ch.value("id", "")},
                                {"streamProfile", "main"},
                                {"inheritDeviceAuth", true},
                            })) {
                                spdlog::warn("Persistence operation failed: {}", "insertStream");
                            }
                        }
                    }
                }
                if (auto d = m_store.findDevice(devId, false)) adopted.push_back(*d);
            }
        }
        rc.send(makeJsonResp(http::status::ok, {{"adopted", adopted}, {"count", adopted.size()}}, rc.cors));
        return true;
    }

    {
        static const std::regex scanGetRe("^/v1/devices/scan/([^/]+)$");
        static const std::regex devItemRe("^/v1/devices/([^/]+)$");
        static const std::regex devSyncChRe("^/v1/devices/([^/]+)/sync-channels$");
        static const std::regex devSyncStRe("^/v1/devices/([^/]+)/sync-streams$");
        static const std::regex devChCreateRe("^/v1/devices/([^/]+)/channels/([^/]+)/create-stream$");
        static const std::regex devPtzRe("^/v1/devices/([^/]+)/ptz$");
        static const std::regex devMaintRe("^/v1/devices/([^/]+)/maintenance$");
        std::smatch m;

        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, scanGetRe)) {
            if (!rc.requireScope("devices:read")) return true;
            std::optional<nlohmann::json> session;
            {
                std::lock_guard<std::mutex> lock(m_scanMutex);
                auto it = m_scanSessions.find(m[1].str());
                if (it != m_scanSessions.end()) session = it->second;
            }
            if (!session) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "scan_not_found"}}, rc.cors));
                return true;
            }
            rc.send(makeJsonResp(http::status::ok, *session, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::get && std::regex_match(rc.path, m, devItemRe)) {
            if (!rc.requireScope("devices:read")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, false);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            (*dev)["channels"] = m_store.listDeviceChannels(devId);
            (*dev)["streams"] = m_store.listStreamsByDevice(devId, false);
            rc.send(makeJsonResp(http::status::ok, *dev, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::put && std::regex_match(rc.path, m, devItemRe)) {
            if (!rc.requireScope("devices:write")) return true;
            const std::string devId = m[1].str();
            auto existing = m_store.findDevice(devId, false);
            if (!existing) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string oldHost = existing->value("host", "");
            if (!m_store.updateDevice(devId, body)) {
                spdlog::warn("Persistence operation failed: {}", "updateDevice");
            }
            const std::string newHost = body.value("host", oldHost);
            int syncedStreams = 0;
            if (!oldHost.empty() && !newHost.empty() && oldHost != newHost) {
                syncedStreams = m_store.syncDeviceHostToStreams(devId, oldHost, newHost);
            }
            auto updated = *m_store.findDevice(devId, false);
            updated["syncedStreams"] = syncedStreams;
            rc.send(makeJsonResp(http::status::ok, updated, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::delete_ && std::regex_match(rc.path, m, devItemRe)) {
            if (!rc.requireScope("devices:write")) return true;
            const std::string devId = m[1].str();
            const bool cascade = rc.query.count("cascadeStreams") && rc.query["cascadeStreams"] == "true";
            auto devStreams = m_store.listStreamsByDevice(devId, false);
            auto deps = m_store.listDeployments();
            for (const auto& s : devStreams) {
                for (const auto& d : deps) {
                    if (d.value("status", "") != "running") continue;
                    bool bound = false;
                    for (const auto& [_, depSid] : extractDeploymentInputs(d)) {
                        if (depSid == s.value("id", "")) {
                            bound = true;
                            break;
                        }
                    }
                    if (bound) {
                        rc.send(makeJsonResp(http::status::conflict,
                                          {{"error", "device_has_running_deployment"},
                                           {"deploymentId", d.value("id", "")}},
                                          rc.cors));
                        return true;
                    }
                }
            }
            if (!m_store.deleteDevice(devId, cascade)) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType, "device.delete", devId, "ok")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(http::status::ok, {{"deleted", true}, {"cascadeStreams", cascade}}, rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devSyncChRe)) {
            if (!rc.requireScope("devices:write")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, true);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            const std::string proto = dev->value("protocol", "onvif");
            if (proto == "gb28181") {
                if (!m_gbServer) {
                    rc.send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "gb28181_disabled"}}, rc.cors));
                    return true;
                }
                std::string err;
                const bool ok = m_gbServer->queryCatalog(dev->value("gbDeviceId", ""), err);
                rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                                  {{"ok", ok}, {"error", err}, {"channels", m_store.listDeviceChannels(devId)}},
                                  rc.cors));
                return true;
            }
            const std::string waddr = resolveWorkerAddress(dev->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(8));
            framedag::worker::ProbeDeviceRequest preq;
            preq.set_protocol(proto);
            preq.set_host(dev->value("host", ""));
            preq.set_port(dev->value("port", 80));
            preq.set_rtsp_port(dev->value("rtspPort", 554));
            preq.set_xaddr(dev->value("xaddr", ""));
            preq.set_auth_json(dev->value("auth", nlohmann::json::object()).dump());
            preq.set_timeout_ms(5000);
            framedag::worker::ProbeDeviceReply prep;
            auto st = stub->ProbeDevice(&ctx, preq, &prep);
            if (!st.ok() || !prep.ok()) {
                rc.send(makeJsonResp(http::status::bad_gateway,
                                  {{"ok", false},
                                   {"error", st.ok() ? prep.error() : st.error_message()}},
                                  rc.cors));
                return true;
            }
            nlohmann::json chArr = nlohmann::json::array();
            for (const auto& c : prep.channels()) {
                chArr.push_back({
                    {"channelNo", c.channel_no()},
                    {"externalId", c.external_id()},
                    {"name", c.name()},
                    {"status", c.status()},
                    {"ptzSupported", c.ptz_supported()},
                    {"profiles", parseJsonSafe(c.profiles_json(), nlohmann::json::array())},
                    {"extra", parseJsonSafe(c.extra_json(), nlohmann::json::object())},
                });
            }
            if (!m_store.replaceDeviceChannels(devId, chArr)) {
                spdlog::warn("Persistence operation failed: {}", "replaceDeviceChannels");
            }
            if (!m_store.updateDevice(devId, {
                {"vendor", prep.vendor().empty() ? dev->value("vendor", "") : prep.vendor()},
                {"model", prep.model().empty() ? dev->value("model", "") : prep.model()},
                {"serialNumber", prep.serial_number().empty() ? dev->value("serialNumber", "") : prep.serial_number()},
                {"macAddress", prep.mac_address().empty() ? dev->value("macAddress", "") : prep.mac_address()},
                {"firmwareVersion", prep.firmware_version().empty() ? dev->value("firmwareVersion", "") : prep.firmware_version()},
                {"capabilities", parseJsonSafe(prep.capabilities_json(), dev->value("capabilities", nlohmann::json::object()))},
                {"status", "online"},
                {"lastError", ""},
            })) {
                spdlog::warn("Persistence operation failed: {}", "updateDevice");
            }
            rc.send(makeJsonResp(http::status::ok,
                              {{"ok", true}, {"channels", m_store.listDeviceChannels(devId)}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devChCreateRe)) {
            if (!rc.requireScope("streams:write")) return true;
            const std::string devId = m[1].str();
            const std::string chId = m[2].str();
            auto dev = m_store.findDevice(devId, false);
            auto ch = m_store.findDeviceChannel(devId, chId);
            if (!dev || !ch) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "device_or_channel_not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string wantProfile = body.value("profile", "main");
            std::string uri;
            for (const auto& p : ch->value("profiles", nlohmann::json::array())) {
                if (p.value("profile", "") == wantProfile) {
                    uri = p.value("uri", "");
                    break;
                }
            }
            if (uri.empty() && !ch->value("profiles", nlohmann::json::array()).empty()) {
                uri = (*ch)["profiles"][0].value("uri", "");
            }
            const std::string devProto = dev->value("protocol", "rtsp");
            const std::string sProto = (devProto == "gb28181") ? "gb28181"
                                       : (devProto == "v4l2") ? "v4l2"
                                                              : "rtsp";
            const std::string sid = body.value("id", "str_" + framedag_auth::randomHex(5));
            const std::string sName = body.value(
                "name", ch->value("name", sid) + (wantProfile == "sub" ? " (Sub Stream)" : " (Main Stream)"));
            if (!m_store.insertStream({
                {"id", sid},
                {"name", sName},
                {"protocol", sProto},
                {"uri", uri},
                {"ingestMode", sProto == "gb28181" ? "push" : "pull"},
                {"lifecycleMode", body.value("lifecycleMode", "on_demand")},
                {"preRollSec", body.value("preRollSec", 2)},
                {"workerId", dev->value("workerId", "")},
                {"deviceId", devId},
                {"channelId", ch->value("id", "")},
                {"streamProfile", wantProfile},
                {"inheritDeviceAuth", true},
            })) {
                spdlog::warn("Persistence operation failed: {}", "insertStream");
            }
            rc.send(makeJsonResp(http::status::created, *m_store.findStream(sid, false), rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devPtzRe)) {
            if (!rc.requireScope("devices:control")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, true);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string action = body.value("action", "stop");
            const double speed = body.value("speed", 0.5);
            const int presetId = body.value("presetId", 1);
            const std::string proto = dev->value("protocol", "onvif");
            if (proto == "gb28181") {
                if (!m_gbServer) {
                    rc.send(makeJsonResp(http::status::service_unavailable,
                                      {{"error", "gb28181_disabled"}}, rc.cors));
                    return true;
                }
                std::string err;
                const bool ok = m_gbServer->sendPtzControl(
                    dev->value("gbDeviceId", ""), body.value("channelExternalId", ""),
                    action, speed, presetId, err);
                rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                                  {{"ok", ok}, {"message", ok ? "sent" : err}}, rc.cors));
                return true;
            }
            const std::string waddr = resolveWorkerAddress(dev->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(4));
            framedag::worker::PtzControlRequest preq;
            preq.set_protocol(proto);
            preq.set_host(dev->value("host", ""));
            preq.set_port(dev->value("port", 80));
            preq.set_xaddr(dev->value("capabilities", nlohmann::json::object()).value("ptzXAddr", dev->value("xaddr", "")));
            preq.set_channel_external_id(body.value("channelExternalId", "Profile_1"));
            preq.set_channel_no(body.value("channelNo", 1));
            preq.set_auth_json(dev->value("auth", nlohmann::json::object()).dump());
            preq.set_action(action);
            preq.set_speed(speed);
            preq.set_preset_id(presetId);
            framedag::common::StatusReply rep;
            auto st = stub->ControlDevicePtz(&ctx, preq, &rep);
            const bool ok = st.ok() && rep.ok();
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                              {{"ok", ok}, {"message", st.ok() ? rep.message() : st.error_message()}},
                              rc.cors));
            return true;
        }
        if (rc.req.method() == http::verb::post && std::regex_match(rc.path, m, devMaintRe)) {
            if (!rc.requireScope("devices:control")) return true;
            const std::string devId = m[1].str();
            auto dev = m_store.findDevice(devId, true);
            if (!dev) {
                rc.send(makeJsonResp(http::status::not_found, {{"error", "not_found"}}, rc.cors));
                return true;
            }
            nlohmann::json body;
            if (!rc.parseBody(body)) return true;
            const std::string action = body.value("action", "test_connection");
            const std::string waddr = resolveWorkerAddress(dev->value("workerId", ""));
            if (waddr.empty()) {
                rc.send(makeJsonResp(http::status::service_unavailable,
                                  {{"error", "no_worker_available"}}, rc.cors));
                return true;
            }
            auto stub = getWorkerStub(waddr);
            grpc::ClientContext ctx;
            ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(5));
            framedag::worker::DeviceMaintenanceRequest mreq;
            mreq.set_protocol(dev->value("protocol", "onvif"));
            mreq.set_host(dev->value("host", ""));
            mreq.set_port(dev->value("port", 80));
            mreq.set_xaddr(dev->value("xaddr", ""));
            mreq.set_auth_json(dev->value("auth", nlohmann::json::object()).dump());
            mreq.set_action(action);
            framedag::common::StatusReply rep;
            auto st = stub->DeviceMaintenance(&ctx, mreq, &rep);
            const bool ok = st.ok() && rep.ok();
            if (!m_store.appendAuditLog(rc.principal.subject, rc.principal.actorType,
                                   "device." + action, devId, ok ? "ok" : "error")) {
                spdlog::warn("Persistence operation failed: {}", "appendAuditLog");
            }
            rc.send(makeJsonResp(ok ? http::status::ok : http::status::bad_gateway,
                              {{"ok", ok}, {"message", st.ok() ? rep.message() : st.error_message()}},
                              rc.cors));
            return true;
        }
    }
    return false;
}

} // namespace framedag_cp
