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


} // namespace framedag_cp
