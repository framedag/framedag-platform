// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "ControlPlaneServer.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/http.hpp>
#include <grpcpp/grpcpp.h>
#include <nlohmann/json.hpp>

namespace framedag_cp {

struct ControlPlaneServer::RequestContext {
    boost::beast::http::request<boost::beast::http::string_body>& req;
    boost::asio::ip::tcp::socket& socket;
    const std::string& path;
    QueryMap& query;
    const std::string& cors;
    const std::string& cookieHeader;
    AuthPrincipal principal;

    void send(boost::beast::http::response<boost::beast::http::string_body> res);
    bool parseBody(nlohmann::json& out);
    bool queryInt(std::string_view key, int64_t fallback, int64_t minVal, int64_t maxVal,
                  int64_t& out);
    bool queryDouble(std::string_view key, double fallback, double& out);
    bool requireScope(const std::string& scope);
};

namespace cp_detail {

// ---- ControlPlaneHelpers.cpp ----
const std::vector<std::string>& allAdminScopes();
int64_t nowSec();
int64_t nowMs();
nlohmann::json readJsonObjectFile(const std::filesystem::path& path);
bool writeJsonObjectFile(const std::filesystem::path& path, const nlohmann::json& j);
nlohmann::json readJsonArrayFile(const std::filesystem::path& path);
bool isPathContainedIn(const std::filesystem::path& candidate,
                       const std::filesystem::path& base);
bool isValidTaskName(const std::string& task);
std::string urlDecode(std::string_view s);
QueryMap parseQuery(std::string_view query);
std::string extractCookie(std::string_view cookieHeader, std::string_view name);
std::string queryValue(const QueryMap& query, std::string_view key, std::string fallback = {});
std::string jStr(const nlohmann::json& j, const char* key, const std::string& fallback = {});
int jInt(const nlohmann::json& j, const char* key, int fallback);
int64_t jInt64(const nlohmann::json& j, const char* key, int64_t fallback);
ControlPlaneConfig finalizeConfig(ControlPlaneConfig cfg);
void setRpcDeadline(grpc::ClientContext& ctx, std::chrono::milliseconds timeout);
std::string readFileBytes(const std::string& path);
bool writeFileBytes(const std::string& path, const void* data, size_t size);
nlohmann::json parseJsonSafe(const std::string& s,
                             nlohmann::json fallback = nlohmann::json::object());
boost::beast::http::response<boost::beast::http::string_body> makeJsonResp(
    boost::beast::http::status status,
    const nlohmann::json& body,
    const std::string& corsOrigin = "",
    const std::string& setCookie = "");
boost::beast::http::response<boost::beast::http::string_body> makeBinaryResp(
    boost::beast::http::status status,
    const std::string& contentType,
    std::string data,
    const std::string& disposition = "",
    const std::string& corsOrigin = "");
std::string buildCorsOrigin(const ControlPlaneConfig& cfg, const std::string& originHeader);
nlohmann::json operatorProtoToJson(const framedag::common::OperatorDescriptor& op);
nlohmann::json protoEventToPublicJson(const framedag::common::FrameDAGEvent& e);
std::string urlEncodePath(std::string_view in);
nlohmann::json normalizeFramedagStreamBody(const nlohmann::json& body,
                                           const nlohmann::json& existingExtra = {});

struct FrameDagHttpUrl {
    bool valid = false;
    bool tls = false;
    std::string host;
    std::string port;
    std::string target;
};
FrameDagHttpUrl parseFrameDagUrl(const std::string& base, const std::string& path);

// ---- ControlPlaneDagRouting.cpp ----
struct PackManifestDoc {
    std::filesystem::path path;
    std::filesystem::path packDir;
    nlohmann::json json;
};
std::vector<PackManifestDoc> loadPackManifestDocs();
nlohmann::json buildPackOperatorDescriptor(const nlohmann::json& pack,
                                           const nlohmann::json& op);
nlohmann::json prepareDagForExecution(nlohmann::json dag,
                                      MetadataStore& store,
                                      const WorkerRecord* targetWorker = nullptr,
                                      const std::string& executionProfile = "",
                                      nlohmann::json* resolvedRoutesOut = nullptr);
std::vector<std::pair<std::string, std::string>> extractDeploymentInputs(
    const nlohmann::json& j);

// ---- ControlPlanePackRuntime.cpp ----
nlohmann::json buildDefaultTrainingWorkflow(const nlohmann::json& cfg);
nlohmann::json enrichTrainingJob(nlohmann::json job);
std::optional<nlohmann::json> ensureLegacyDatasetVersion(MetadataStore& store,
                                                         const std::string& datasetId);
std::optional<nlohmann::json> latestFrozenDatasetVersion(MetadataStore& store,
                                                         const std::string& datasetId);
std::string resolvePythonTrainerRunner();
std::string resolvePythonEnvManager();
std::string resolveDatasetImporter();
std::string resolvePythonSdkDir();
std::string resolvePythonSandboxDir();
std::string resolvePythonInterpreter();
bool runCommandCapture(const std::vector<std::string>& argvStorage,
                       std::string& stdoutOut,
                       std::string& stderrOut,
                       int& exitCodeOut);
bool packHasPythonRuntime(const nlohmann::json& manifest);
void probePackEnvStatus(const std::filesystem::path& packDir,
                        const std::filesystem::path& venvRoot,
                        std::string& envHashOut,
                        std::string& envStatusOut,
                        std::string& envPythonOut);
std::string lastJsonObjectLine(const std::string& text);

} // namespace cp_detail

} // namespace framedag_cp
