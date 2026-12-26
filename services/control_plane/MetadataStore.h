// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "CredentialVault.h"

struct sqlite3;
struct sqlite3_stmt;

namespace framedag_cp {

// Non-copyable, movable RAII wrapper around a sqlite3 connection.
class SqliteDb {
public:
    SqliteDb() = default;
    ~SqliteDb();

    SqliteDb(const SqliteDb&) = delete;
    SqliteDb& operator=(const SqliteDb&) = delete;
    SqliteDb(SqliteDb&& other) noexcept;
    SqliteDb& operator=(SqliteDb&& other) noexcept;

    bool open(const std::string& path, std::string& errorOut);
    void close() noexcept;
    sqlite3* get() const noexcept { return m_db; }
    operator sqlite3*() const noexcept { return m_db; }
    explicit operator bool() const noexcept { return m_db != nullptr; }

private:
    sqlite3* m_db = nullptr;
};

// Non-copyable, movable RAII wrapper around a prepared sqlite3 statement.
class SqliteStmt {
public:
    SqliteStmt() = default;
    explicit SqliteStmt(sqlite3_stmt* stmt) noexcept;
    ~SqliteStmt();

    SqliteStmt(const SqliteStmt&) = delete;
    SqliteStmt& operator=(const SqliteStmt&) = delete;
    SqliteStmt(SqliteStmt&& other) noexcept;
    SqliteStmt& operator=(SqliteStmt&& other) noexcept;

    bool prepare(sqlite3* db, std::string_view sql);
    bool bindText(int idx, std::string_view value);
    bool bindInt(int idx, int value);
    bool bindInt64(int idx, int64_t value);
    bool bindDouble(int idx, double value);
    int step() noexcept;
    bool exec() noexcept; // returns true when step() yields SQLITE_DONE
    sqlite3_stmt* get() const noexcept { return m_stmt; }
    explicit operator bool() const noexcept { return m_stmt != nullptr; }
    operator sqlite3_stmt*() const noexcept { return m_stmt; }
    bool resetForReuse() noexcept;
    bool clearBindings() noexcept;
    void reset() noexcept;

private:
    sqlite3_stmt* m_stmt = nullptr;
};

// RAII transaction: rolls back automatically unless commit() succeeds.
class SqliteTransaction {
public:
    explicit SqliteTransaction(sqlite3* db, bool immediate = true);
    ~SqliteTransaction();

    SqliteTransaction(const SqliteTransaction&) = delete;
    SqliteTransaction& operator=(const SqliteTransaction&) = delete;

    bool begin();
    bool commit();
    void rollback() noexcept;
    explicit operator bool() const noexcept { return m_active; }

private:
    sqlite3* m_db = nullptr;
    bool m_immediate = true;
    bool m_active = false;
};

struct AdminUserRecord {
    std::string id;
    std::string username;
    std::string passwordHash;
    std::string role;
    int64_t createdAt = 0;
};

struct RefreshSessionRecord {
    std::string id;
    std::string userId;
    std::string tokenHash;
    std::string familyId;
    bool revoked = false;
    int64_t expiresAt = 0;
    int64_t createdAt = 0;
};

struct ApiKeyRecord {
    std::string id;
    std::string name;
    std::string prefix;
    std::string secretHash;
    std::vector<std::string> scopes;
    int64_t expiresAt = 0; // 0 = never
    bool revoked = false;
    int64_t lastUsedAt = 0;
    std::string createdBy;
    int64_t createdAt = 0;
};

struct WorkerRecord {
    std::string id;
    std::string host;
    uint32_t grpcPort = 0;
    uint32_t cpuCores = 0;
    uint64_t memoryTotalMb = 0;
    std::string gpuInfo;
    nlohmann::json backends = nlohmann::json::array();
    nlohmann::json operators = nlohmann::json::array();
    double cpuLoad = 0.0;
    int activeDeployments = 0;
    double totalFps = 0.0;
    int64_t uptimeSec = 0;
    std::string status = "online";
    int64_t lastSeenMs = 0;
};

struct EventQuery {
    std::string deploymentId;
    std::string pipelineId;
    std::string kind;
    std::string eventType;
    std::string category;
    std::string severity;
    std::string sourceRuntime;
    std::string sourceBackend;
    std::string operatorType;
    std::string nodeId;
    std::string streamId;
    std::string label;
    std::string groupKey;
    std::string search;
    double minConfidence = -1.0;
    double maxConfidence = -1.0;
    int64_t fromMs = 0;
    int64_t toMs = 0;
    int limit = 100;
    int offset = 0;
    std::string order = "desc";
};

class MetadataStore {
public:
    explicit MetadataStore(std::string dbPath);
    ~MetadataStore();

    MetadataStore(const MetadataStore&) = delete;
    MetadataStore& operator=(const MetadataStore&) = delete;

    bool init(const std::string& seedAdminUser,
              const std::string& seedAdminPassword,
              std::string& errorOut,
              const std::string& credentialKeyPath = "");

    // Auth users & refresh sessions
    std::optional<AdminUserRecord> findUserByUsername(const std::string& username);
    std::optional<AdminUserRecord> findUserById(const std::string& id);
    bool upsertUser(const std::string& id,
                    const std::string& username,
                    const std::string& passwordHash,
                    const std::string& role);

    bool insertRefreshSession(const RefreshSessionRecord& rec);
    std::optional<RefreshSessionRecord> findRefreshSessionByHash(const std::string& tokenHash);
    bool revokeRefreshSession(const std::string& id);
    bool revokeRefreshFamily(const std::string& familyId);

    // API Keys
    bool insertApiKey(const ApiKeyRecord& rec);
    std::optional<ApiKeyRecord> findApiKeyById(const std::string& id);
    std::vector<ApiKeyRecord> listApiKeys();
    bool touchApiKeyLastUsed(const std::string& id, int64_t ts);
    bool revokeApiKey(const std::string& id);

    // Audit logs
    bool appendAuditLog(const std::string& actor,
                        const std::string& actorType,
                        const std::string& action,
                        const std::string& resource,
                        const std::string& result,
                        const std::string& detail = "");
    nlohmann::json listAuditLogs(int limit = 100);

    // Workers
    bool upsertWorker(const WorkerRecord& w);
    bool updateWorkerHeartbeat(const std::string& workerId,
                               double cpuLoad,
                               int activeDeployments,
                               double totalFps,
                               int64_t uptimeSec,
                               int64_t nowMs);
    std::vector<WorkerRecord> listWorkers();
    std::optional<WorkerRecord> findWorker(const std::string& workerId);
    std::optional<WorkerRecord> pickActiveWorker();

    // Models & Benchmarks
    bool insertModel(const nlohmann::json& m);
    std::optional<nlohmann::json> findModel(const std::string& id);
    nlohmann::json listModels();
    bool deleteModel(const std::string& id);
    int nextModelVersionSeq(const std::string& familyId);
    bool setModelStage(const std::string& id, const std::string& stage);
    bool insertModelBenchmark(const nlohmann::json& b);
    nlohmann::json listModelBenchmarks(const std::string& modelId);

    // Datasets & training jobs
    bool upsertDataset(const nlohmann::json& d);
    std::optional<nlohmann::json> findDataset(const std::string& id);
    nlohmann::json listDatasets();
    bool deleteDataset(const std::string& id);
    bool upsertDatasetVersion(const nlohmann::json& v);
    std::optional<nlohmann::json> findDatasetVersion(const std::string& id,
                                                     bool includeSamples = true);
    nlohmann::json listDatasetVersions(const std::string& datasetId);
    bool upsertEvaluation(const nlohmann::json& e);
    std::optional<nlohmann::json> findEvaluation(const std::string& id);
    nlohmann::json listEvaluations();
    bool upsertTrainingAlgorithm(const nlohmann::json& a);
    std::optional<nlohmann::json> findTrainingAlgorithm(const std::string& id);
    nlohmann::json listTrainingAlgorithms();
    bool deleteTrainingAlgorithm(const std::string& id);
    bool upsertTrainingJob(const nlohmann::json& j);
    std::optional<nlohmann::json> findTrainingJob(const std::string& id);
    nlohmann::json listTrainingJobs();

    // Algorithm Packs
    bool upsertPack(const nlohmann::json& p);
    std::optional<nlohmann::json> findPack(const std::string& id);
    nlohmann::json listPacks();
    bool deletePack(const std::string& id);
    bool updatePackEnv(const std::string& id,
                       const std::string& envHash,
                       const std::string& envStatus,
                       const std::string& envPython,
                       const std::string& envError);
    bool setPackEnabled(const std::string& id, bool enabled);

    // Custom Python operator definitions
    bool upsertCustomOperator(const nlohmann::json& op);
    std::optional<nlohmann::json> findCustomOperator(const std::string& id);
    nlohmann::json listCustomOperators();
    bool deleteCustomOperator(const std::string& id);

    // Pipelines & Versions
    bool insertPipeline(const nlohmann::json& p, const std::string& note = "initial");
    bool updatePipeline(const std::string& id,
                        const std::string& name,
                        const std::string& description,
                        const std::string& dagJson,
                        const std::string& note = "update");
    std::optional<nlohmann::json> findPipeline(const std::string& id);
    nlohmann::json listPipelines();
    nlohmann::json listPipelineVersions(const std::string& pipelineId);
    std::optional<nlohmann::json> findPipelineVersion(const std::string& pipelineId,
                                                      const std::string& versionId);
    bool deletePipeline(const std::string& id);

    // Deployments
    bool insertDeployment(const nlohmann::json& d);
    bool updateDeploymentStatus(const std::string& id, const std::string& status);
    bool updateDeploymentDag(const std::string& id, const std::string& dagJson);
    bool updateDeploymentPolicy(const std::string& id,
                                const std::string& policyId,
                                const std::string& streamId);
    bool updateDeploymentOverride(const std::string& id, const nlohmann::json& overrideJson);
    bool updateDeploymentActivation(const std::string& id,
                                    const std::string& state,
                                    const std::string& reason);
    std::optional<nlohmann::json> findDeployment(const std::string& id);
    nlohmann::json listDeployments();
    bool deleteDeployment(const std::string& id);

    // Streams
    bool insertStream(const nlohmann::json& s);
    bool updateStream(const std::string& id, const nlohmann::json& patch);
    bool updateStreamStatus(const std::string& id,
                            const std::string& status,
                            double fps,
                            int64_t bitrateKbps,
                            int width,
                            int height,
                            const std::string& codec,
                            const std::string& lastError,
                            int64_t lastFrameMs);
    bool updateStreamProbeInfo(const std::string& id, const nlohmann::json& probeInfo);
    std::optional<nlohmann::json> findStream(const std::string& id, bool includeSecrets = false);
    nlohmann::json listStreams(bool includeSecrets = false);
    bool deleteStream(const std::string& id);

    // Activation Policies
    bool insertPolicy(const nlohmann::json& p);
    bool updatePolicy(const std::string& id, const nlohmann::json& patch);
    std::optional<nlohmann::json> findPolicy(const std::string& id);
    nlohmann::json listPolicies();
    bool deletePolicy(const std::string& id);

    // Trigger History
    bool insertTriggerLog(const nlohmann::json& t);
    nlohmann::json listTriggerLogs(int limit = 100);

    // Events (unified Event v1 envelope persistence + query + analytics)
    bool insertEvent(const nlohmann::json& ev);
    std::optional<nlohmann::json> findEvent(const std::string& id);
    nlohmann::json listEvents(const std::string& deploymentId = "",
                              const std::string& kind = "",
                              int limit = 100);
    nlohmann::json listEvents(const EventQuery& q, int* totalOut = nullptr);
    nlohmann::json queryEventStats(const EventQuery& q, int64_t bucketMs = 60000);
    bool deleteEvent(const std::string& id);
    bool updateEventFeedback(const std::string& id,
                             const std::string& feedback,
                             bool markHardExample);

    // Event notification subscriptions (webhooks) & delivery records
    bool insertEventSubscription(const nlohmann::json& sub);
    std::optional<nlohmann::json> findEventSubscription(const std::string& id,
                                                        bool includeSecret = false);
    nlohmann::json listEventSubscriptions(bool includeSecret = false);
    bool updateEventSubscription(const std::string& id, const nlohmann::json& patch);
    bool deleteEventSubscription(const std::string& id);
    bool insertEventDelivery(const nlohmann::json& d);
    bool updateEventDelivery(const std::string& id,
                             const std::string& status,
                             int attempts,
                             int httpStatus,
                             const std::string& responseBody,
                             const std::string& error,
                             int64_t deliveredAtMs);
    nlohmann::json listEventDeliveries(const std::string& eventId = "",
                                       const std::string& endpointId = "",
                                       int limit = 100);

    // Hard Examples
    bool insertHardExample(const nlohmann::json& ex);
    std::optional<nlohmann::json> findHardExample(const std::string& id);
    nlohmann::json listHardExamples(const std::string& status = "", int limit = 200);
    bool updateHardExampleStatus(const std::string& id, const std::string& status);

    // Devices & Channels
    bool insertDevice(const nlohmann::json& d);
    bool updateDevice(const std::string& id, const nlohmann::json& patch);
    bool updateDeviceStatus(const std::string& id,
                            const std::string& status,
                            int64_t lastSeenMs,
                            const std::string& lastError = "");
    std::optional<nlohmann::json> findDevice(const std::string& id, bool includeSecrets = false);
    std::optional<nlohmann::json> findDeviceByFingerprint(const std::string& mac,
                                                          const std::string& sn,
                                                          const std::string& gbDeviceId,
                                                          bool includeSecrets = false);
    nlohmann::json listDevices(bool includeSecrets = false);
    bool deleteDevice(const std::string& id, bool cascadeStreams = false);
    bool replaceDeviceChannels(const std::string& deviceId, const nlohmann::json& channels);
    nlohmann::json listDeviceChannels(const std::string& deviceId);
    std::optional<nlohmann::json> findDeviceChannel(const std::string& deviceId,
                                                    const std::string& channelId);
    nlohmann::json listStreamsByDevice(const std::string& deviceId, bool includeSecrets = false);
    int syncDeviceHostToStreams(const std::string& deviceId,
                                const std::string& oldHost,
                                const std::string& newHost);
    nlohmann::json getEffectiveStreamAuth(const nlohmann::json& streamDocWithSecrets);

    // Media assets, recordings, segments, event markers & clip jobs
    bool upsertMediaRecording(const nlohmann::json& r);
    std::optional<nlohmann::json> findMediaRecording(const std::string& id);
    nlohmann::json listMediaRecordings(const std::string& status = "",
                                       const std::string& sessionId = "",
                                       int limit = 100);
    bool deleteMediaRecording(const std::string& id);

    bool upsertMediaAsset(const nlohmann::json& a);
    std::optional<nlohmann::json> findMediaAsset(const std::string& id);
    nlohmann::json listMediaAssets(const std::string& kind = "",
                                   const std::string& recordingId = "",
                                   const std::string& search = "",
                                   int limit = 200);
    bool deleteMediaAsset(const std::string& id);

    bool upsertMediaSegment(const nlohmann::json& seg);
    nlohmann::json listMediaSegments(const std::string& recordingId);
    bool deleteMediaSegmentsForRecording(const std::string& recordingId);

    bool upsertMediaEventMarker(const nlohmann::json& m);
    nlohmann::json listMediaEventMarkers(const std::string& assetId,
                                         const std::string& recordingId = "");
    bool deleteMediaEventMarkersForAsset(const std::string& assetId);
    bool deleteMediaEventMarkersForRecording(const std::string& recordingId);

    bool upsertMediaClipJob(const nlohmann::json& j);
    std::optional<nlohmann::json> findMediaClipJob(const std::string& id);
    nlohmann::json listMediaClipJobs(const std::string& status = "",
                                     const std::string& recordingId = "",
                                     int limit = 100);

    // Summary counters
    nlohmann::json getStats();

    // Runtime key/value settings (JSON persisted in SQLite)
    std::optional<nlohmann::json> getSetting(const std::string& key);
    bool setSetting(const std::string& key, const nlohmann::json& value,
                    const std::string& updatedBy = "");

    const framedag_auth::CredentialVault& vault() const { return m_vault; }

private:
    bool execSql(const char* sql, std::string& errorOut);
    SqliteStmt prepareSql(std::string_view sql, std::string* errOut = nullptr) const;
    void seedDemoPipelinesIfEmpty();
    void seedDemoStreamsAndPoliciesIfEmpty();
    void seedDemoDevicesIfEmpty();
    std::optional<std::string> encryptJsonAuth(const nlohmann::json& authObj) const;
    nlohmann::json decryptJsonAuth(const std::string& stored,
                                   std::string_view context = {}) const;
    std::optional<nlohmann::json> findDeviceLocked(const std::string& id, bool includeSecrets);
    nlohmann::json listStreamsFiltered(const std::string* deviceId, bool includeSecrets);

    std::string m_dbPath;
    SqliteDb m_db;
    framedag_auth::CredentialVault m_vault;
    mutable std::mutex m_mutex;
};

} // namespace framedag_cp
