// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#include "PolicyEngine.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <functional>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string_view>

namespace framedag_cp {

namespace {

using namespace std::chrono;

constexpr int kSecondsPerDay = 86400;

std::string jsonStr(const nlohmann::json& j, const char* key, const char* fallback = "") {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

int jsonInt(const nlohmann::json& j, const char* key, int fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int>();
}

int64_t jsonInt64(const nlohmann::json& j, const char* key, int64_t fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return fallback;
    return it->get<int64_t>();
}

double jsonDouble(const nlohmann::json& j, const char* key, double fallback) {
    if (!j.is_object()) return fallback;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    return it->get<double>();
}


std::optional<int> parseNumber(std::string_view s, int minValue, int maxValue) {
    if (s.empty()) return std::nullopt;
    int value = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value, 10);
    if (ec != std::errc{} || ptr != s.data() + s.size()) return std::nullopt;
    if (value < minValue || value > maxValue) return std::nullopt;
    return value;
}

int parseHHMM(std::string_view s) {
    const auto colon = s.find(':');
    if (colon == std::string_view::npos) return -1;
    const auto hh = parseNumber(s.substr(0, colon), 0, 99);
    const auto mm = parseNumber(s.substr(colon + 1), 0, 99);
    if (!hh || !mm) return -1;
    return std::clamp(*hh, 0, 23) * 60 + std::clamp(*mm, 0, 59);
}

bool containsStr(const nlohmann::json& arr, const std::string& val) {
    if (!arr.is_array()) return false;
    for (const auto& item : arr) {
        if (item.is_string() && item.get_ref<const std::string&>() == val) return true;
    }
    return false;
}

nlohmann::json extractMotionConfig(const nlohmann::json& policy) {
    if (!policy.is_object() || !policy.contains("rules") || !policy["rules"].is_array()) {
        return {{"enabled", false}};
    }
    for (const auto& r : policy["rules"]) {
        if (r.is_object() && jsonStr(r, "type") == "motion_detect") {
            return {
                {"enabled", true},
                {"sensitivity", jsonDouble(r, "sensitivity", 0.15)},
                {"min_area_ratio", jsonDouble(r, "min_area_ratio", 0.01)},
                {"hold_sec", jsonInt(r, "hold_sec", 15)},
                {"roi", r.contains("roi") ? r["roi"] : nlohmann::json::array()},
            };
        }
    }
    return {{"enabled", false}};
}

enum class ActionMode { ComputeGate, FpsProfile, AlertGate };
enum class ActivationState { Active, Cooldown, Standby, ManualForceOn, ManualSuppressed, SuspendedOffline };

ActionMode parseActionMode(std::string_view mode) {
    if (mode == "fps_profile") return ActionMode::FpsProfile;
    if (mode == "alert_gate") return ActionMode::AlertGate;
    return ActionMode::ComputeGate;
}

std::string_view activationStateString(ActivationState state) {
    switch (state) {
        case ActivationState::Active: return "ACTIVE";
        case ActivationState::Cooldown: return "COOLDOWN";
        case ActivationState::Standby: return "STANDBY";
        case ActivationState::ManualForceOn: return "MANUAL_FORCE_ON";
        case ActivationState::ManualSuppressed: return "MANUAL_SUPPRESSED";
        case ActivationState::SuspendedOffline: return "SUSPENDED_OFFLINE";
    }
    return "ACTIVE";
}

// ---- Timezone / DST helpers (works on libstdc++ without tzdb) ----

enum class DstRule { None, US, EU };

struct TzInfo {
    int standardOffsetMin = 0;
    DstRule dst = DstRule::None;
};

sys_days makeDay(int y, unsigned m, int dayOfMonth) {
    return sys_days{year_month_day{std::chrono::year{y}, std::chrono::month{m},
                                   std::chrono::day{static_cast<unsigned>(dayOfMonth)}}};
}

int daysInMonth(int y, unsigned m) {
    const year_month_day_last ymdl{std::chrono::year{y},
                                   std::chrono::month_day_last{std::chrono::month{m}}};
    return static_cast<int>(static_cast<unsigned>(year_month_day{ymdl}.day()));
}

int weekdayIndex(sys_days d) {
    return weekday{d}.c_encoding(); // Sunday = 0
}

sys_days nthWeekdayOfMonth(int year, unsigned month, int targetWeekday, int nth) {
    const sys_days first = makeDay(year, month, 1);
    const int delta = (targetWeekday - weekdayIndex(first) + 7) % 7;
    return first + days{delta + 7 * (nth - 1)};
}

sys_days lastWeekdayOfMonth(int year, unsigned month, int targetWeekday) {
    const int dim = daysInMonth(year, month);
    const sys_days last = makeDay(year, month, dim);
    const int delta = (weekdayIndex(last) - targetWeekday + 7) % 7;
    return last - days{delta};
}

int64_t daysToEpochSeconds(sys_days d) {
    return static_cast<int64_t>(d.time_since_epoch().count()) * kSecondsPerDay;
}

int64_t floorDiv(int64_t a, int64_t b) {
    const int64_t q = a / b;
    const int64_t r = a % b;
    return (r != 0 && ((r < 0) != (b < 0))) ? q - 1 : q;
}

int monthDayYearToCivilYear(int64_t epochSeconds) {
    const sys_days utcDay{days{floorDiv(epochSeconds, kSecondsPerDay)}};
    const year_month_day ymd{utcDay};
    return static_cast<int>(ymd.year());
}

int parseFixedUtcOffset(std::string_view tz) {
    // Supports UTC+HH:MM, UTC-HH:MM, UTC+HH, UTC-HH.
    if (tz.size() < 4 || (tz[3] != '+' && tz[3] != '-')) return 0;
    const int sign = (tz[3] == '-') ? -1 : 1;
    const std::string_view rest = tz.substr(4);
    const auto colon = rest.find(':');
    const auto hhOpt = parseNumber(colon == std::string_view::npos ? rest : rest.substr(0, colon),
                                   0, 23);
    if (!hhOpt) return 0;
    int mm = 0;
    if (colon != std::string_view::npos) {
        const auto mmOpt = parseNumber(rest.substr(colon + 1), 0, 59);
        if (!mmOpt) return 0;
        mm = *mmOpt;
    }
    return sign * (*hhOpt * 60 + mm);
}

TzInfo resolveTimezone(std::string_view tz) {
    if (tz.empty() || tz == "UTC" || tz == "GMT" || tz == "Z") return {0, DstRule::None};
    if (tz == "Europe/London") return {0, DstRule::EU};
    if (tz == "Europe/Paris" || tz == "Europe/Berlin") return {60, DstRule::EU};
    if (tz == "Asia/Shanghai" || tz == "Asia/Singapore" || tz == "Asia/Hong_Kong" ||
        tz == "Asia/Taipei" || tz == "PRC") {
        return {8 * 60, DstRule::None};
    }
    if (tz == "Asia/Tokyo" || tz == "Asia/Seoul") return {9 * 60, DstRule::None};
    if (tz == "America/Los_Angeles") return {-8 * 60, DstRule::US};
    if (tz == "America/New_York") return {-5 * 60, DstRule::US};
    if (tz == "PST") return {-8 * 60, DstRule::None};
    if (tz == "EST") return {-5 * 60, DstRule::None};
    if (tz.rfind("UTC", 0) == 0 || tz.rfind("GMT", 0) == 0) {
        const std::string_view rest = tz.size() > 3 ? tz.substr(3) : std::string_view{};
        if (!rest.empty() && (rest[0] == '+' || rest[0] == '-')) {
            const std::string_view prefixed = tz.substr(0, 3);
            (void)prefixed;
            const int sign = (rest[0] == '-') ? -1 : 1;
            const std::string_view body = rest.substr(1);
            const auto colon = body.find(':');
            const auto hh = parseNumber(colon == std::string_view::npos ? body : body.substr(0, colon),
                                        0, 23);
            if (!hh) return {0, DstRule::None};
            int mm = 0;
            if (colon != std::string_view::npos) {
                const auto mmOpt = parseNumber(body.substr(colon + 1), 0, 59);
                if (!mmOpt) return {0, DstRule::None};
                mm = *mmOpt;
            }
            return {sign * (*hh * 60 + mm), DstRule::None};
        }
    }
    return {parseFixedUtcOffset(tz), DstRule::None};
}

bool isDstActive(const TzInfo& info, int64_t epochSeconds) {
    if (info.dst == DstRule::None) return false;
    const int year = monthDayYearToCivilYear(epochSeconds);
    if (info.dst == DstRule::EU) {
        // EU: last Sunday of March 01:00 UTC -> last Sunday of October 01:00 UTC.
        const int64_t start = daysToEpochSeconds(lastWeekdayOfMonth(year, 3, 0)) + 3600;
        const int64_t end = daysToEpochSeconds(lastWeekdayOfMonth(year, 10, 0)) + 3600;
        return epochSeconds >= start && epochSeconds < end;
    }
    // US (since 2007): second Sunday of March 02:00 local standard,
    // first Sunday of November 02:00 local daylight.
    const int64_t start = daysToEpochSeconds(nthWeekdayOfMonth(year, 3, 0, 2)) + 2 * 3600 -
                          static_cast<int64_t>(info.standardOffsetMin) * 60;
    const int64_t end = daysToEpochSeconds(nthWeekdayOfMonth(year, 11, 0, 1)) + 2 * 3600 -
                        static_cast<int64_t>(info.standardOffsetMin + 60) * 60;
    return epochSeconds >= start && epochSeconds < end;
}

int localOffsetMinutesAt(std::string_view tz, int64_t epochSeconds) {
    const TzInfo info = resolveTimezone(tz);
    return info.standardOffsetMin + (isDstActive(info, epochSeconds) ? 60 : 0);
}

std::string formatDate(year_month_day ymd) {
    std::ostringstream oss;
    oss << std::setfill('0') << std::setw(4) << static_cast<int>(ymd.year()) << '-'
        << std::setw(2) << static_cast<unsigned>(ymd.month()) << '-' << std::setw(2)
        << static_cast<unsigned>(ymd.day());
    return oss.str();
}

void applyActionMode(ActionMode mode,
                     bool triggered,
                     int activeFps,
                     int standbyFps,
                     PolicyEvalResult& out) {
    switch (mode) {
        case ActionMode::FpsProfile:
            out.active = true;
            out.targetFps = triggered ? activeFps
                                      : std::max(1, standbyFps > 0 ? standbyFps : 1);
            out.alertEnabled = triggered;
            break;
        case ActionMode::AlertGate:
            out.active = true;
            out.targetFps = activeFps;
            out.alertEnabled = triggered;
            break;
        case ActionMode::ComputeGate:
            out.active = triggered;
            out.targetFps = triggered ? activeFps
                                      : std::max(1, standbyFps > 0 ? standbyFps : 2);
            out.alertEnabled = triggered;
            break;
    }
}

using ExternalMatcher =
    std::function<bool(const nlohmann::json& rule, std::string& reason, bool& flushPreRoll)>;
using MotionMatcher = std::function<bool(const nlohmann::json& rule, std::string_view logic)>;

PolicyEvalResult evaluatePolicyUnified(const nlohmann::json& policy,
                                       bool streamOnline,
                                       const nlohmann::json* manualOverride,
                                       int64_t nowMs,
                                       const ExternalMatcher& externalMatcher,
                                       const MotionMatcher& motionMatcher,
                                       bool simulateMode) {
    PolicyEvalResult out;
    out.motionConfig = extractMotionConfig(policy);

    const ActionMode actionMode = parseActionMode(jsonStr(policy, "action_mode", "compute_gate"));
    const int activeFps = std::max(1, jsonInt(policy, "active_fps", 15));
    const int standbyFps = std::max(0, jsonInt(policy, "standby_fps", 0));

    // 1. Stream offline check (live evaluation only).
    if (!simulateMode && !streamOnline) {
        out.activationState = std::string(activationStateString(ActivationState::SuspendedOffline));
        out.active = false;
        out.alertEnabled = false;
        out.targetFps = 1;
        out.reason = "stream_offline";
        return out;
    }

    // 2. Highest priority: manual override (force_on / suppress) with optional TTL.
    if (!simulateMode && manualOverride && manualOverride->is_object()) {
        const std::string mode = jsonStr(*manualOverride, "mode");
        const int64_t expMs = jsonInt64(*manualOverride, "expires_at_ms", 0);
        if (!mode.empty() && mode != "clear" && (expMs == 0 || nowMs < expMs)) {
            if (mode == "force_on") {
                out.activationState =
                    std::string(activationStateString(ActivationState::ManualForceOn));
                out.active = true;
                out.targetFps = activeFps;
                out.alertEnabled = true;
                out.reason = "manual_force_on";
                return out;
            }
            if (mode == "suppress") {
                out.activationState =
                    std::string(activationStateString(ActivationState::ManualSuppressed));
                out.active = (actionMode == ActionMode::AlertGate);
                out.targetFps = std::max(1, standbyFps > 0 ? standbyFps : 1);
                out.alertEnabled = false;
                out.reason = "manual_suppressed";
                return out;
            }
        }
    }

    // 3. No policy or empty rules -> always active.
    if (!policy.is_object() || !policy.contains("rules") || !policy["rules"].is_array() ||
        policy["rules"].empty()) {
        out.activationState = std::string(activationStateString(ActivationState::Active));
        out.reason = "always_active";
        applyActionMode(actionMode, true, activeFps, standbyFps, out);
        return out;
    }

    const std::string tz = jsonStr(policy, "timezone", "UTC");
    const std::string logic = jsonStr(policy, "logic", "ANY");

    bool anyTrue = false;
    bool allTrue = true;
    bool hasMotionOnlyRule = false;
    bool flushPreRoll = false;
    std::string firstReason;

    for (const auto& rule : policy["rules"]) {
        if (!rule.is_object()) continue;
        const std::string rtype = jsonStr(rule, "type");
        const std::string rid = jsonStr(rule, "id", rtype.c_str());
        bool rMatch = false;
        std::string rReason;
        bool ruleFlush = false;

        if (rtype == "time_schedule") {
            rMatch = PolicyEngine::matchTimeScheduleRule(rule, tz, nowMs);
            if (rMatch) rReason = "schedule:" + rid;
        } else if (rtype == "external_event" || rtype == "upstream_framedag_event") {
            rMatch = externalMatcher ? externalMatcher(rule, rReason, ruleFlush) : false;
        } else if (rtype == "motion_detect") {
            hasMotionOnlyRule = true;
            rMatch = motionMatcher ? motionMatcher(rule, logic) : false;
            if (rMatch) rReason = simulateMode ? (rtype + ":" + rid) : "worker_motion_gate";
        }

        if (rMatch) {
            anyTrue = true;
            if (firstReason.empty()) firstReason = rReason;
            out.matchedRules.push_back(rid);
            if (ruleFlush) flushPreRoll = true;
        } else {
            allTrue = false;
        }
    }

    const bool triggered = (logic == "ALL") ? allTrue : (logic == "NOT" ? !anyTrue : anyTrue);

    // Live evaluation: if ALL logic includes a worker-side motion rule and all
    // control-plane rules matched, keep active=false so the worker wakes locally
    // on motion only during the schedule window.
    if (!simulateMode && logic == "ALL" && allTrue && hasMotionOnlyRule) {
        out.activationState = std::string(activationStateString(ActivationState::Standby));
        out.active = false;
        out.targetFps = std::max(1, activeFps);
        out.alertEnabled = true;
        out.reason = "awaiting_motion_in_window";
        return out;
    }

    if (triggered) {
        out.activationState = std::string(activationStateString(ActivationState::Active));
        if (!firstReason.empty()) {
            out.reason = firstReason;
        } else {
            out.reason = simulateMode ? "always_active" : "policy_matched";
        }
        out.flushPreRoll = !simulateMode && flushPreRoll;
        applyActionMode(actionMode, true, activeFps, standbyFps, out);
    } else {
        out.activationState = std::string(activationStateString(ActivationState::Standby));
        if (simulateMode) {
            out.reason = "not_matched";
        } else {
            out.reason = hasMotionOnlyRule ? "awaiting_motion_or_trigger" : "outside_policy";
        }
        applyActionMode(actionMode, false, activeFps, standbyFps, out);
    }
    return out;
}

} // namespace

size_t PolicyEngine::LatchKeyHash::operator()(const LatchKey& key) const noexcept {
    const size_t h1 = std::hash<std::string>{}(key.deploymentId);
    const size_t h2 = std::hash<std::string>{}(key.ruleId);
    return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
}

void PolicyEngine::pruneLatchesLocked(int64_t nowMs) {
    for (auto it = m_latches.begin(); it != m_latches.end();) {
        const auto& ls = it->second;
        const bool expired = nowMs >= ls.activeUntilMs && nowMs >= ls.cooldownUntilMs &&
                             !ls.preRollPending;
        if (expired) {
            it = m_latches.erase(it);
        } else {
            ++it;
        }
    }
}

std::string PolicyEngine::maskUriCredentials(const std::string& uri) {
    const std::string_view view(uri);
    const auto schemePos = view.find("://");
    if (schemePos == std::string_view::npos) return uri;
    const auto afterScheme = schemePos + 3;
    const auto slashPos = view.find('/', afterScheme);
    const auto atPos = view.find('@', afterScheme);
    if (atPos == std::string_view::npos ||
        (slashPos != std::string_view::npos && atPos > slashPos)) {
        return uri;
    }
    const std::string_view creds = view.substr(afterScheme, atPos - afterScheme);
    const std::string_view prefix = view.substr(0, afterScheme);
    const std::string_view suffix = view.substr(atPos);
    if (creds.find(':') != std::string_view::npos) {
        return std::string(prefix) + "***:***" + std::string(suffix);
    }
    return std::string(prefix) + "***" + std::string(suffix);
}

int PolicyEngine::parseTimezoneOffsetMinutes(const std::string& tz) {
    return resolveTimezone(tz).standardOffsetMin;
}

bool PolicyEngine::wildcardMatch(const std::string& pattern, const std::string& value) {
    if (pattern.empty() || pattern == "*") return true;
    const auto star = pattern.find('*');
    if (star == std::string::npos) return pattern == value;
    const std::string_view p(pattern);
    const std::string_view v(value);
    const std::string_view prefix = p.substr(0, star);
    const std::string_view suffix = p.substr(star + 1);
    if (v.size() < prefix.size() + suffix.size()) return false;
    return v.compare(0, prefix.size(), prefix) == 0 &&
           v.compare(v.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool PolicyEngine::matchTimeScheduleRule(const nlohmann::json& rule,
                                         const std::string& timezone,
                                         int64_t epochMs) {
    const int64_t validFrom = jsonInt64(rule, "valid_from", 0);
    const int64_t validTo = jsonInt64(rule, "valid_to", 0);
    if (validFrom > 0 && epochMs < validFrom) return false;
    if (validTo > 0 && epochMs > validTo) return false;

    const int64_t utcSeconds = floorDiv(epochMs, 1000);
    const int offsetMin = localOffsetMinutesAt(timezone, utcSeconds);
    const int64_t localSeconds = utcSeconds + static_cast<int64_t>(offsetMin) * 60;
    const int64_t localDays = floorDiv(localSeconds, kSecondsPerDay);
    const int64_t secondsOfDay = localSeconds - localDays * kSecondsPerDay;

    const sys_days localDay{days{localDays}};
    const year_month_day ymd{localDay};
    const int isoDay = weekday{localDay}.iso_encoding(); // Mon=1 .. Sun=7
    const int prevIsoDay = (isoDay == 1) ? 7 : (isoDay - 1);
    const int curMin = static_cast<int>(secondsOfDay / 60);

    const std::string dateStr = formatDate(ymd);
    if (rule.contains("exclude_dates") && containsStr(rule["exclude_dates"], dateStr)) {
        return false;
    }

    if (!rule.contains("windows") || !rule["windows"].is_array() || rule["windows"].empty()) {
        return true;
    }

    for (const auto& w : rule["windows"]) {
        if (!w.is_object()) continue;
        const int startMin = parseHHMM(jsonStr(w, "start", "00:00"));
        const int endMin = parseHHMM(jsonStr(w, "end", "23:59"));
        if (startMin < 0 || endMin < 0) continue;

        auto dayAllowed = [&](int d) -> bool {
            if (!w.contains("days") || !w["days"].is_array() || w["days"].empty()) return true;
            for (const auto& item : w["days"]) {
                if (item.is_number_integer() && item.get<int>() == d) return true;
            }
            return false;
        };

        if (startMin <= endMin) {
            if (dayAllowed(isoDay) && curMin >= startMin && curMin <= endMin) {
                return true;
            }
        } else {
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
    if (!deployments.is_array()) return matched;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pruneLatchesLocked(nowMs);
    }

    for (const auto& dep : deployments) {
        const std::string depId = jsonStr(dep, "id");
        if (!ev.deploymentId.empty() && ev.deploymentId != depId) continue;
        if (!ev.streamId.empty() && jsonStr(dep, "streamId") != ev.streamId) continue;

        const std::string polId = jsonStr(dep, "policyId");
        if (polId.empty() || !policiesById.contains(polId)) continue;
        const auto& pol = policiesById[polId];
        if (!pol.contains("rules") || !pol["rules"].is_array()) continue;

        bool depMatched = false;
        for (const auto& rule : pol["rules"]) {
            if (jsonStr(rule, "type") != "external_event") continue;
            if (rule.contains("event_types") && rule["event_types"].is_array() &&
                !rule["event_types"].empty() &&
                !containsStr(rule["event_types"], ev.eventType)) {
                continue;
            }
            const std::string srcFilter = jsonStr(rule, "source_filter", "*");
            if (!wildcardMatch(srcFilter, ev.source)) continue;

            const std::string ruleId = jsonStr(rule, "id", "external");
            const int holdSec = std::max(1, jsonInt(rule, "hold_sec", 30));
            const int cooldownSec = std::max(0, jsonInt(rule, "cooldown_sec", 0));
            const bool wantPreRoll = jsonInt(rule, "pre_roll_sec", 0) > 0;

            std::lock_guard<std::mutex> lock(m_mutex);
            auto& ls = m_latches[LatchKey{depId, ruleId}];
            if (nowMs < ls.cooldownUntilMs && nowMs >= ls.activeUntilMs) {
                continue; // Inside cooldown suppression window
            }
            const bool wasActive = nowMs < ls.activeUntilMs;
            ls.activeUntilMs = nowMs + static_cast<int64_t>(holdSec) * 1000;
            ls.cooldownUntilMs = ls.activeUntilMs + static_cast<int64_t>(cooldownSec) * 1000;
            if (!wasActive && wantPreRoll) {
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
    if (!deployments.is_array()) return matched;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pruneLatchesLocked(nowMs);
    }

    for (const auto& dep : deployments) {
        const std::string depId = jsonStr(dep, "id");
        if (depId == sourceDeploymentId) continue;
        const std::string polId = jsonStr(dep, "policyId");
        if (polId.empty() || !policiesById.contains(polId)) continue;
        const auto& pol = policiesById[polId];
        if (!pol.contains("rules") || !pol["rules"].is_array()) continue;

        bool depMatched = false;
        for (const auto& rule : pol["rules"]) {
            if (jsonStr(rule, "type") != "upstream_framedag_event") continue;
            const std::string reqSrc = jsonStr(rule, "source_deployment_id");
            if (!reqSrc.empty() && reqSrc != sourceDeploymentId) continue;
            if (rule.contains("event_kinds") && rule["event_kinds"].is_array() &&
                !rule["event_kinds"].empty() &&
                !containsStr(rule["event_kinds"], eventKind) &&
                (eventType.empty() || !containsStr(rule["event_kinds"], eventType))) {
                continue;
            }
            if (confidence < jsonDouble(rule, "min_confidence", 0.0)) continue;

            const std::string ruleId = jsonStr(rule, "id", "cascade");
            const int holdSec = std::max(1, jsonInt(rule, "hold_sec", 60));

            std::lock_guard<std::mutex> lock(m_mutex);
            auto& ls = m_latches[LatchKey{depId, ruleId}];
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
    ExternalMatcher externalMatcher = [&](const nlohmann::json& rule, std::string& reason,
                                          bool& flushPreRoll) -> bool {
        const std::string rtype = jsonStr(rule, "type");
        const char* defaultId = (rtype == "upstream_framedag_event") ? "cascade" : "external";
        const std::string ruleId = jsonStr(rule, "id", defaultId);
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_latches.find(LatchKey{deploymentId, ruleId});
        if (it == m_latches.end() || nowMs >= it->second.activeUntilMs) return false;
        reason = it->second.lastReason;
        if (it->second.preRollPending) {
            flushPreRoll = true;
            it->second.preRollPending = false;
        }
        return true;
    };
    MotionMatcher motionMatcher = [](const nlohmann::json&, std::string_view logic) {
        // Motion evaluation happens locally in Worker. For ALL logic the
        // control-plane rule matches as a schedule gate; ANY logic waits on Worker.
        return logic == "ALL";
    };
    return evaluatePolicyUnified(policy, streamOnline, &manualOverride, nowMs, externalMatcher,
                                 motionMatcher, false);
}

PolicyEvalResult PolicyEngine::simulate(const nlohmann::json& policy,
                                        int64_t epochMs,
                                        const std::vector<std::string>& simulatedEventTypes,
                                        bool simulatedMotion) {
    ExternalMatcher externalMatcher = [&](const nlohmann::json& rule, std::string& reason,
                                          bool& /*flushPreRoll*/) -> bool {
        const std::string rtype = jsonStr(rule, "type");
        const std::string listKey = (rtype == "upstream_framedag_event") ? "event_kinds" : "event_types";
        bool matched = false;
        for (const auto& et : simulatedEventTypes) {
            if (!rule.contains(listKey) || !rule[listKey].is_array() ||
                rule[listKey].empty() || containsStr(rule[listKey], et)) {
                matched = true;
                break;
            }
        }
        if (matched) {
            const std::string rid = jsonStr(rule, "id", rtype.c_str());
            reason = rtype + ":" + rid;
        }
        return matched;
    };
    MotionMatcher motionMatcher = [simulatedMotion](const nlohmann::json&, std::string_view) {
        return simulatedMotion;
    };
    return evaluatePolicyUnified(policy, true, nullptr, epochMs, externalMatcher, motionMatcher,
                                 true);
}

} // namespace framedag_cp
