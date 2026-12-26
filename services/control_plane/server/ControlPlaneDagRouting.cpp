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

namespace framedag_cp::cp_detail {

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
                                      const WorkerRecord* targetWorker,
                                      const std::string& executionProfile,
                                      nlohmann::json* resolvedRoutesOut) {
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



} // namespace framedag_cp::cp_detail
