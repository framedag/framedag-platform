// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "PolicyEngine.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <sstream>

namespace framedag_cp {

namespace {

int parseHHMM(const std::string& s) {
    int hh = 0;
    int mm = 0;
    if (std::sscanf(s.c_str(), "%d:%d", &hh, &mm) == 2) {
        return std::clamp(hh, 0, 23) * 60 + std::clamp(mm, 0, 59);
    }
    return -1;
}

bool containsStr(const nlohmann::json& arr, const std::string& val) {
    if (!arr.is_array()) return false;
    for (const auto& item : arr) {
        if (item.is_string() && item.get<std::string>() == val) return true;
    }
    return false;
}

std::string latchKey(const std::string& depId, const std::string& ruleId) {
    return depId + "::" + ruleId;
}

nlohmann::json extractMotionConfig(const nlohmann::json& policy) {
    if (!policy.is_object() || !policy.contains("rules") || !policy["rules"].is_array()) {
        return {{"enabled", false}};
    }
    for (const auto& r : policy["rules"]) {
        if (r.is_object() && r.value("type", "") == "motion_detect") {
            return {
                {"enabled", true},
                {"sensitivity", r.value("sensitivity", 0.15)},
                {"min_area_ratio", r.value("min_area_ratio", 0.01)},
                {"hold_sec", r.value("hold_sec", 15)},
                {"roi", r.value("roi", nlohmann::json::array())},
            };
        }
    }
    return {{"enabled", false}};
}

} // namespace

std::string PolicyEngine::maskUriCredentials(const std::string& uri) {
    const auto schemePos = uri.find("://");
    if (schemePos == std::string::npos) return uri;
    const auto afterScheme = schemePos + 3;
    const auto slashPos = uri.find('/', afterScheme);
    const auto atPos = uri.find('@', afterScheme);
    if (atPos == std::string::npos || (slashPos != std::string::npos && atPos > slashPos)) {
        return uri;
    }
    const std::string creds = uri.substr(afterScheme, atPos - afterScheme);
    if (creds.find(':') != std::string::npos) {
        return uri.substr(0, afterScheme) + "***:***" + uri.substr(atPos);
    }
    return uri.substr(0, afterScheme) + "***" + uri.substr(atPos);
}

int PolicyEngine::parseTimezoneOffsetMinutes(const std::string& tz) {
    if (tz.empty() || tz == "UTC" || tz == "GMT" || tz == "Europe/London") return 0;
    if (tz == "Asia/Shanghai" || tz == "Asia/Singapore" || tz == "Asia/Hong_Kong" ||
        tz == "Asia/Taipei" || tz == "PRC")
        return 8 * 60;
    if (tz == "Asia/Tokyo" || tz == "Asia/Seoul") return 9 * 60;
    if (tz == "America/Los_Angeles" || tz == "PST") return -8 * 60;
    if (tz == "America/New_York" || tz == "EST") return -5 * 60;
    if (tz == "Europe/Paris" || tz == "Europe/Berlin") return 60;
    if (tz.rfind("UTC", 0) == 0 && tz.size() >= 6) {
        const int sign = (tz[3] == '-') ? -1 : 1;
        int hh = 0;
        int mm = 0;
        if (std::sscanf(tz.c_str() + 4, "%d:%d", &hh, &mm) >= 1) {
            return sign * (hh * 60 + mm);
        }
    }
    return 0;
}

bool PolicyEngine::wildcardMatch(const std::string& pattern, const std::string& value) {
    if (pattern.empty() || pattern == "*") return true;
    const auto star = pattern.find('*');
    if (star == std::string::npos) return pattern == value;
    const std::string prefix = pattern.substr(0, star);
    const std::string suffix = pattern.substr(star + 1);
    if (value.size() < prefix.size() + suffix.size()) return false;
    return value.compare(0, prefix.size(), prefix) == 0 &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool PolicyEngine::matchTimeScheduleRule(const nlohmann::json& rule,
                                         const std::string& timezone,
                                         int64_t epochMs) {
    const int64_t validFrom = rule.value<int64_t>("valid_from", 0);
    const int64_t validTo = rule.value<int64_t>("valid_to", 0);
    if (validFrom > 0 && epochMs < validFrom) return false;
    if (validTo > 0 && epochMs > validTo) return false;

    const int offsetMin = parseTimezoneOffsetMinutes(timezone);
    const std::time_t localSec = static_cast<std::time_t>(epochMs / 1000) + offsetMin * 60;
    std::tm tmBuf{};
    gmtime_r(&localSec, &tmBuf);

    // ISO weekday: Mon=1 .. Sun=7
    const int isoDay = (tmBuf.tm_wday == 0) ? 7 : tmBuf.tm_wday;
    const int prevIsoDay = (isoDay == 1) ? 7 : (isoDay - 1);
    const int curMin = tmBuf.tm_hour * 60 + tmBuf.tm_min;

    char dateStr[32] = {};
    std::snprintf(dateStr, sizeof(dateStr), "%04d-%02d-%02d", tmBuf.tm_year + 1900,
                  tmBuf.tm_mon + 1, tmBuf.tm_mday);
    if (rule.contains("exclude_dates") && containsStr(rule["exclude_dates"], dateStr)) {
        return false;
    }

    if (!rule.contains("windows") || !rule["windows"].is_array() || rule["windows"].empty()) {
        return true;
    }

    for (const auto& w : rule["windows"]) {
        if (!w.is_object()) continue;
        const int startMin = parseHHMM(w.value("start", "00:00"));
        const int endMin = parseHHMM(w.value("end", "23:59"));
        if (startMin < 0 || endMin < 0) continue;

        auto dayAllowed = [&](int d) -> bool {
            if (!w.contains("days") || !w["days"].is_array() || w["days"].empty()) return true;
            for (const auto& item : w["days"]) {
                if (item.is_number_integer() && item.get<int>() == d) return true;
            }
            return false;
        };

        if (startMin <= endMin) {
            // Same-day window (e.g. 08:00 - 18:00)
            if (dayAllowed(isoDay) && curMin >= startMin && curMin <= endMin) {
                return true;
            }
        } else {
            // Overnight window (e.g. 20:00 - 07:30)
            if (dayAllowed(isoDay) && curMin >= startMin) return true;
            if (dayAllowed(prevIsoDay) && curMin <= endMin) return true;
        }
    }
    return false;
}

std::vector<std::string> PolicyEngine::fireExternalTrigger(const ExternalTriggerEvent& ev,
                                                           const nlohmann::json& deployments,
                                                           const nlohmann::json& policiesById,
                                                           int64_t nowMs) {
    std::vector<std::string> matched;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!deployments.is_array()) return matched;

    for (const auto& dep : deployments) {
        const std::string depId = dep.value("id", "");
        if (!ev.deploymentId.empty() && ev.deploymentId != depId) continue;
        if (!ev.streamId.empty() && dep.value("streamId", "") != ev.streamId) continue;

        const std::string polId = dep.value("policyId", "");
        if (polId.empty() || !policiesById.contains(polId)) continue;
        const auto& pol = policiesById[polId];
        if (!pol.contains("rules") || !pol["rules"].is_array()) continue;

        bool depMatched = false;
        for (const auto& rule : pol["rules"]) {
            if (rule.value("type", "") != "external_event") continue;
            if (rule.contains("event_types") && rule["event_types"].is_array() &&
                !rule["event_types"].empty() && !containsStr(rule["event_types"], ev.eventType)) {
                continue;
            }
            const std::string srcFilter = rule.value("source_filter", "*");
            if (!wildcardMatch(srcFilter, ev.source)) continue;

            const std::string ruleId = rule.value("id", "external");
            const int holdSec = std::max(1, rule.value("hold_sec", 30));
            const int cooldownSec = std::max(0, rule.value("cooldown_sec", 0));
            auto& ls = m_latches[latchKey(depId, ruleId)];
            if (nowMs < ls.cooldownUntilMs && nowMs >= ls.activeUntilMs) {
                continue; // Inside cooldown suppression window
            }
            const bool wasActive = nowMs < ls.activeUntilMs;
            ls.activeUntilMs = nowMs + static_cast<int64_t>(holdSec) * 1000;
            ls.cooldownUntilMs = ls.activeUntilMs + static_cast<int64_t>(cooldownSec) * 1000;
            if (!wasActive && rule.value("pre_roll_sec", 0) > 0) {
                ls.preRollPending = true;
            }
            ls.lastReason = "external_event:" + ev.eventType;
            depMatched = true;
        }
        if (depMatched) matched.push_back(depId);
    }
    return matched;
}

std::vector<std::string> PolicyEngine::onFrameDAGEvent(const std::string& sourceDeploymentId,
                                                     const std::string& eventKind,
                                                     double confidence,
                                                     const nlohmann::json& deployments,
                                                     const nlohmann::json& policiesById,
                                                     int64_t nowMs,
                                                     const std::string& eventType) {
    std::vector<std::string> matched;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!deployments.is_array()) return matched;

    for (const auto& dep : deployments) {
        const std::string depId = dep.value("id", "");
        if (depId == sourceDeploymentId) continue;
        const std::string polId = dep.value("policyId", "");
        if (polId.empty() || !policiesById.contains(polId)) continue;
        const auto& pol = policiesById[polId];
        if (!pol.contains("rules") || !pol["rules"].is_array()) continue;

        bool depMatched = false;
        for (const auto& rule : pol["rules"]) {
            if (rule.value("type", "") != "upstream_framedag_event") continue;
            const std::string reqSrc = rule.value("source_deployment_id", "");
            if (!reqSrc.empty() && reqSrc != sourceDeploymentId) continue;
            if (rule.contains("event_kinds") && rule["event_kinds"].is_array() &&
                !rule["event_kinds"].empty() &&
                !containsStr(rule["event_kinds"], eventKind) &&
                (eventType.empty() || !containsStr(rule["event_kinds"], eventType))) {
                continue;
            }
            if (confidence < rule.value("min_confidence", 0.0)) continue;

            const std::string ruleId = rule.value("id", "cascade");
            const int holdSec = std::max(1, rule.value("hold_sec", 60));
            auto& ls = m_latches[latchKey(depId, ruleId)];
            ls.activeUntilMs = nowMs + static_cast<int64_t>(holdSec) * 1000;
            ls.preRollPending = true;
            ls.lastReason = "cascade:" + sourceDeploymentId + ":" + eventKind;
            depMatched = true;
        }
        if (depMatched) matched.push_back(depId);
    }
    return matched;
}

PolicyEvalResult PolicyEngine::evaluate(const std::string& deploymentId,
                                        const nlohmann::json& policy,
                                        bool streamOnline,
                                        const nlohmann::json& manualOverride,
                                        int64_t nowMs) {
    PolicyEvalResult out;
    const std::string actionMode = policy.value("action_mode", "compute_gate");
    const int activeFps = std::max(1, policy.value("active_fps", 15));
    const int standbyFps = std::max(0, policy.value("standby_fps", 0));
    out.motionConfig = extractMotionConfig(policy);

    auto applyMode = [&](bool triggered) {
        if (actionMode == "fps_profile") {
            out.active = true;
            out.targetFps = triggered ? activeFps : std::max(1, standbyFps > 0 ? standbyFps : 1);
            out.alertEnabled = triggered;
        } else if (actionMode == "alert_gate") {
            out.active = true;
            out.targetFps = activeFps;
            out.alertEnabled = triggered;
        } else {
            // compute_gate
            out.active = triggered;
            out.targetFps = triggered ? activeFps : std::max(1, standbyFps > 0 ? standbyFps : 2);
            out.alertEnabled = triggered;
        }
    };

    // 1. Stream offline check
    if (!streamOnline) {
        out.activationState = "SUSPENDED_OFFLINE";
        out.active = false;
        out.alertEnabled = false;
        out.targetFps = 1;
        out.reason = "stream_offline";
        return out;
    }

    // 2. Highest priority: manual override (force_on / suppress) with optional TTL
    if (manualOverride.is_object()) {
        const std::string mode = manualOverride.value("mode", "");
        const int64_t expMs = manualOverride.value<int64_t>("expires_at_ms", 0);
        if (!mode.empty() && mode != "clear" && (expMs == 0 || nowMs < expMs)) {
            if (mode == "force_on") {
                out.activationState = "MANUAL_FORCE_ON";
                out.active = true;
                out.targetFps = activeFps;
                out.alertEnabled = true;
                out.reason = "manual_force_on";
                return out;
            }
            if (mode == "suppress") {
                out.activationState = "MANUAL_SUPPRESSED";
                out.active = (actionMode == "alert_gate");
                out.targetFps = std::max(1, standbyFps > 0 ? standbyFps : 1);
                out.alertEnabled = false;
                out.reason = "manual_suppressed";
                return out;
            }
        }
    }

    // 3. No policy or empty rules -> always active
    if (!policy.is_object() || !policy.contains("rules") || !policy["rules"].is_array() ||
        policy["rules"].empty()) {
        out.activationState = "ACTIVE";
        out.reason = "always_active";
        applyMode(true);
        return out;
    }

    const std::string tz = policy.value("timezone", "UTC");
    const std::string logic = policy.value("logic", "ANY");

    bool anyTrue = false;
    bool allTrue = true;
    bool hasMotionOnlyRule = false;
    std::string firstReason;
    bool flushPreRoll = false;

    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& rule : policy["rules"]) {
        if (!rule.is_object()) continue;
        const std::string rtype = rule.value("type", "");
        const std::string rid = rule.value("id", rtype);
        bool rMatch = false;
        std::string rReason;

        if (rtype == "time_schedule") {
            rMatch = matchTimeScheduleRule(rule, tz, nowMs);
            if (rMatch) rReason = "schedule:" + rid;
        } else if (rtype == "external_event" || rtype == "upstream_framedag_event") {
            auto it = m_latches.find(latchKey(deploymentId, rid));
            if (it != m_latches.end() && nowMs < it->second.activeUntilMs) {
                rMatch = true;
                rReason = it->second.lastReason;
                if (it->second.preRollPending) {
                    flushPreRoll = true;
                    it->second.preRollPending = false;
                }
            }
        } else if (rtype == "motion_detect") {
            // Motion evaluation happens locally in Worker with zero network latency.
            // For ALL logic we treat motion_detect as gated at Worker; for ANY we wait on Worker.
            hasMotionOnlyRule = true;
            rMatch = (logic == "ALL");
            if (rMatch) rReason = "worker_motion_gate";
        }

        if (rMatch) {
            anyTrue = true;
            if (firstReason.empty()) firstReason = rReason;
            out.matchedRules.push_back(rid);
        } else {
            allTrue = false;
        }
    }

    bool triggered = false;
    if (logic == "ALL") {
        triggered = allTrue;
    } else if (logic == "NOT") {
        triggered = !anyTrue;
    } else {
        triggered = anyTrue;
    }

    // If ALL logic includes a worker-side motion rule and all control-plane rules matched,
    // keep active=false at control plane so worker wakes locally on motion only during schedule!
    if (logic == "ALL" && allTrue && hasMotionOnlyRule) {
        out.activationState = "STANDBY";
        out.active = false;
        out.targetFps = std::max(1, activeFps);
        out.alertEnabled = true;
        out.reason = "awaiting_motion_in_window";
        return out;
    }

    if (triggered) {
        out.activationState = "ACTIVE";
        out.reason = firstReason.empty() ? "policy_matched" : firstReason;
        out.flushPreRoll = flushPreRoll;
        applyMode(true);
    } else {
        out.activationState = "STANDBY";
        out.reason = hasMotionOnlyRule ? "awaiting_motion_or_trigger" : "outside_policy";
        applyMode(false);
    }
    return out;
}

PolicyEvalResult PolicyEngine::simulate(const nlohmann::json& policy,
                                        int64_t epochMs,
                                        const std::vector<std::string>& simulatedEventTypes,
                                        bool simulatedMotion) {
    PolicyEvalResult out;
    if (!policy.is_object() || !policy.contains("rules") || !policy["rules"].is_array() ||
        policy["rules"].empty()) {
        out.activationState = "ACTIVE";
        out.active = true;
        out.targetFps = policy.value("active_fps", 15);
        out.alertEnabled = true;
        out.reason = "always_active";
        return out;
    }
    const std::string tz = policy.value("timezone", "UTC");
    const std::string logic = policy.value("logic", "ANY");
    const std::string actionMode = policy.value("action_mode", "compute_gate");
    const int activeFps = std::max(1, policy.value("active_fps", 15));
    const int standbyFps = std::max(0, policy.value("standby_fps", 0));

    bool anyTrue = false;
    bool allTrue = true;
    for (const auto& rule : policy["rules"]) {
        if (!rule.is_object()) continue;
        const std::string rtype = rule.value("type", "");
        const std::string rid = rule.value("id", rtype);
        bool match = false;
        if (rtype == "time_schedule") {
            match = matchTimeScheduleRule(rule, tz, epochMs);
        } else if (rtype == "external_event") {
            for (const auto& et : simulatedEventTypes) {
                if (!rule.contains("event_types") || rule["event_types"].empty() ||
                    containsStr(rule["event_types"], et)) {
                    match = true;
                    break;
                }
            }
        } else if (rtype == "upstream_framedag_event") {
            for (const auto& et : simulatedEventTypes) {
                if (!rule.contains("event_kinds") || rule["event_kinds"].empty() ||
                    containsStr(rule["event_kinds"], et)) {
                    match = true;
                    break;
                }
            }
        } else if (rtype == "motion_detect") {
            match = simulatedMotion;
        }
        if (match) {
            anyTrue = true;
            out.matchedRules.push_back(rid);
            if (out.reason == "always_active") out.reason = rtype + ":" + rid;
        } else {
            allTrue = false;
        }
    }
    const bool triggered = (logic == "ALL") ? allTrue : (logic == "NOT" ? !anyTrue : anyTrue);
    out.activationState = triggered ? "ACTIVE" : "STANDBY";
    if (!triggered) out.reason = "not_matched";
    if (actionMode == "fps_profile") {
        out.active = true;
        out.targetFps = triggered ? activeFps : std::max(1, standbyFps > 0 ? standbyFps : 1);
        out.alertEnabled = triggered;
    } else if (actionMode == "alert_gate") {
        out.active = true;
        out.targetFps = activeFps;
        out.alertEnabled = triggered;
    } else {
        out.active = triggered;
        out.targetFps = triggered ? activeFps : std::max(1, standbyFps > 0 ? standbyFps : 2);
        out.alertEnabled = triggered;
    }
    return out;
}

} // namespace framedag_cp
