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


} // namespace framedag_cp
