// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

#ifndef FRAMEDAG_CONTROL_PLANE_EVENT_NOTIFIER_H_
#define FRAMEDAG_CONTROL_PLANE_EVENT_NOTIFIER_H_

#include <cstdint>
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

namespace framedag_cp {

struct WebhookPostResult {
    bool ok = false;
    int httpStatus = 0;
    std::string responseBody;
    std::string error;
};

// Returns true if a stored subscription matches the canonical event JSON.
bool eventSubscriptionMatches(const nlohmann::json& subscription,
                              const nlohmann::json& event);

// Builds the signed webhook payload delivered to subscribers.
nlohmann::json buildWebhookPayload(const nlohmann::json& event,
                                   const std::string& deliveryId,
                                   int attempt,
                                   int64_t nowMs);

// Performs a synchronous HTTP/HTTPS POST of a JSON payload with optional
// HMAC-SHA256 signature headers. Designed to be called from the dispatcher
// worker thread. The optional shouldCancel callback is checked between phases.
WebhookPostResult postEventWebhook(const std::string& url,
                                   const std::string& body,
                                   const std::string& secret,
                                   const nlohmann::json& extraHeaders,
                                   int timeoutMs,
                                   const std::string& eventId,
                                   const std::string& eventType,
                                   const std::string& deliveryId,
                                   const std::function<bool()>& shouldCancel = {});

} // namespace framedag_cp

#endif // FRAMEDAG_CONTROL_PLANE_EVENT_NOTIFIER_H_
