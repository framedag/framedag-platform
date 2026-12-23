// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Modeled after owt-server LiveStreamIn TimeoutHandler for AVFormatContext::interrupt_callback.

#ifndef FRAMEDAG_STREAM_TIMEOUT_HANDLER_H_
#define FRAMEDAG_STREAM_TIMEOUT_HANDLER_H_

#include <atomic>
#include <chrono>
#include <cstdint>

namespace framedag_engine {

class TimeoutHandler {
public:
    TimeoutHandler() = default;

    void reset(int timeoutMs) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               deadline.time_since_epoch())
                               .count();
        m_deadlineNs.store(ns, std::memory_order_release);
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
        const int64_t deadline = self->m_deadlineNs.load(std::memory_order_acquire);
        if (deadline <= 0) return 0;
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        return now > deadline ? 1 : 0;
    }

private:
    std::atomic<int64_t> m_deadlineNs{0};
    std::atomic<bool> m_stopped{false};
};

} // namespace framedag_engine

#endif // FRAMEDAG_STREAM_TIMEOUT_HANDLER_H_
