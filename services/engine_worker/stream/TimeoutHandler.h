// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Modeled after owt-server LiveStreamIn TimeoutHandler for AVFormatContext::interrupt_callback.

#ifndef FRAMEDAG_STREAM_TIMEOUT_HANDLER_H_
#define FRAMEDAG_STREAM_TIMEOUT_HANDLER_H_

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

namespace framedag_engine {

class TimeoutHandler {
public:
    TimeoutHandler() = default;

    void reset(std::chrono::milliseconds timeout) {
        // A reset starts a new operation: any previous stop request must not
        // immediately interrupt the new blocking call.
        m_stopped.store(false, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() +
                              std::max(timeout, std::chrono::milliseconds::zero());
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            deadline.time_since_epoch())
                            .count();
        m_deadlineNs.store(ns, std::memory_order_release);
    }

    void reset(int timeoutMs) {
        reset(std::chrono::milliseconds(timeoutMs));
    }

    void stop() {
        m_stopped.store(true, std::memory_order_release);
    }

    bool stopped() const {
        return m_stopped.load(std::memory_order_acquire);
    }

    static int checkInterrupt(void* opaque) {
        if (!opaque) return 0;
        auto* self = static_cast<TimeoutHandler*>(opaque);
        if (self->m_stopped.load(std::memory_order_acquire)) {
            return 1;
        }
        const int64_t deadlineNs = self->m_deadlineNs.load(std::memory_order_acquire);
        if (deadlineNs <= 0) return 0;
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        return nowNs > deadlineNs ? 1 : 0;
    }

private:
    std::atomic<int64_t> m_deadlineNs{0};
    std::atomic<bool> m_stopped{false};
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_TIMEOUT_HANDLER_H_
