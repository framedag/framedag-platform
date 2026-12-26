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

const std::vector<std::string>& allAdminScopes() {
    static const std::vector<std::string> kScopes = {
    "pipelines:read",   "pipelines:write",  "models:read",       "models:write",
    "devices:read",     "devices:write",    "devices:control",
    "streams:read",     "streams:write",    "policies:read",     "policies:write",
    "triggers:fire",    "deployments:read", "deployments:write", "events:read",
    "events:write",     "datasets:export",  "workers:read",      "keys:manage",
    "audit:read",       "media:read",       "media:write",       "settings:manage",
};

    return kScopes;
}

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

std::string queryValue(const QueryMap& query, std::string_view key, std::string fallback) {
    const auto it = query.find(std::string(key));
    if (it == query.end()) return fallback;
    return it->second;
}

std::string jStr(const nlohmann::json& j, const char* key, const std::string& fallback) {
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

nlohmann::json parseJsonSafe(const std::string& s, nlohmann::json fallback) {
    if (s.empty()) return fallback;
    auto j = nlohmann::json::parse(s, nullptr, false);
    return j.is_discarded() ? std::move(fallback) : std::move(j);
}

http::response<http::string_body> makeJsonResp(http::status status,
                                               const nlohmann::json& body,
                                               const std::string& corsOrigin,
                                               const std::string& setCookie) {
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
                                                 const std::string& disposition,
                                                 const std::string& corsOrigin) {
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
                                           const nlohmann::json& existingExtra) {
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


} // namespace framedag_cp::cp_detail
