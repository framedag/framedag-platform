// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CONTROL_PLANE_POLICY_ENGINE_H_
#define FRAMEDAG_CONTROL_PLANE_POLICY_ENGINE_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace framedag_cp {

struct PolicyEvalResult {
    std::string activationState = "ACTIVE"; // ACTIVE | COOLDOWN | STANDBY | MANUAL_FORCE_ON | MANUAL_SUPPRESSED | SUSPENDED_OFFLINE
    bool active = true;
    int targetFps = 15;
    bool alertEnabled = true;
    std::string reason = "always_active";
    bool flushPreRoll = false;
    nlohmann::json motionConfig = nlohmann::json::object();
    std::vector<std::string> matchedRules;
};

struct ExternalTriggerEvent {
    std::string eventType;
    std::string source;
    std::string streamId;
    std::string deploymentId;
    nlohmann::json payload = nlohmann::json::object();
    int64_t timestampMs = 0;
};

class PolicyEngine {
public:
    PolicyEngine() = default;

    // Records an external event (Webhook/PLC/MQTT) and latches matching rules across deployments.
    // Returns list of deployment IDs matched & woken.
    std::vector<std::string> fireExternalTrigger(const ExternalTriggerEvent& ev,
                                                 const nlohmann::json& deployments,
                                                 const nlohmann::json& policiesById,
                                                 int64_t nowMs);

    // Evaluates upstream FrameDAG event cascading against all deployments.
    // Returns list of downstream deployment IDs matched & woken.
    std::vector<std::string> onFrameDAGEvent(const std::string& sourceDeploymentId,
                                           const std::string& eventKind,
                                           double confidence,
                                           const nlohmann::json& deployments,
                                           const nlohmann::json& policiesById,
                                           int64_t nowMs,
                                           const std::string& eventType = "");

    PolicyEvalResult evaluate(const std::string& deploymentId,
                              const nlohmann::json& policy,
                              bool streamOnline,
                              const nlohmann::json& manualOverride,
                              int64_t nowMs);

    // Pure Dry-Run simulator (does not mutate live latches).
    static PolicyEvalResult simulate(const nlohmann::json& policy,
                                     int64_t epochMs,
                                     const std::vector<std::string>& simulatedEventTypes,
                                     bool simulatedMotion = false);

    // Helper exposed for unit tests and timezone parsing.
    static int parseTimezoneOffsetMinutes(const std::string& tz);
    static bool matchTimeScheduleRule(const nlohmann::json& rule,
                                      const std::string& timezone,
                                      int64_t epochMs);
    static bool wildcardMatch(const std::string& pattern, const std::string& value);
    static std::string maskUriCredentials(const std::string& uri);

private:
    enum class ActivationState { Active, Cooldown, Standby, ManualForceOn, ManualSuppressed, SuspendedOffline };
    enum class ActionMode { ComputeGate, FpsProfile, AlertGate };

    struct LatchState {
        int64_t activeUntilMs = 0;
        int64_t cooldownUntilMs = 0;
        bool preRollPending = false;
        std::string lastReason;
    };

    struct LatchKey {
        std::string deploymentId;
        std::string ruleId;

        bool operator==(const LatchKey&) const = default;
    };

    struct LatchKeyHash {
        size_t operator()(const LatchKey& key) const noexcept;
    };

    void pruneLatchesLocked(int64_t nowMs);

    std::mutex m_mutex;
    std::unordered_map<LatchKey, LatchState, LatchKeyHash> m_latches;
};

} // namespace framedag_cp

#endif // FRAMEDAG_CONTROL_PLANE_POLICY_ENGINE_H_
