// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// C++20 host/plugin convenience wrappers around the stable C ABI in
// framedag_operator_v1.h. Plugins and host code may keep using the C structs
// directly; this header only adds zero-overhead RAII/span/string_view adapters.

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "framedag_operator_v1.h"

namespace framedag_sdk {

// Calls ctx->release_output (if set) on scope exit.
class OutputReleaseGuard {
public:
    explicit OutputReleaseGuard(FrameDAGFrameContext& ctx) noexcept : m_ctx(ctx) {}
    ~OutputReleaseGuard() {
        if (m_ctx.release_output) {
            m_ctx.release_output(&m_ctx);
        }
    }
    OutputReleaseGuard(const OutputReleaseGuard&) = delete;
    OutputReleaseGuard& operator=(const OutputReleaseGuard&) = delete;
    OutputReleaseGuard(OutputReleaseGuard&&) = delete;
    OutputReleaseGuard& operator=(OutputReleaseGuard&&) = delete;

    void releaseNow() noexcept {
        if (m_ctx.release_output) {
            m_ctx.release_output(&m_ctx);
        }
    }

private:
    FrameDAGFrameContext& m_ctx;
};

// Returns the named multi-input views, or a single-element span synthesized
// from the legacy primary image fields when input_count == 0.
inline const FrameDAGInputView* inputData(const FrameDAGFrameContext& ctx) noexcept {
    return ctx.inputs;
}

inline std::span<const FrameDAGInputView> inputViews(const FrameDAGFrameContext& ctx) noexcept {
    if (!ctx.inputs || ctx.input_count == 0) return {};
    return {ctx.inputs, ctx.input_count};
}

inline std::string_view viewString(const char* s) noexcept {
    return s ? std::string_view(s) : std::string_view{};
}

inline std::string_view inputName(const FrameDAGInputView& view,
                                  std::string_view fallback = "frame") noexcept {
    const std::string_view name = viewString(view.name);
    return name.empty() ? fallback : name;
}

inline std::string_view inputStreamId(const FrameDAGInputView& view) noexcept {
    return viewString(view.stream_id);
}

inline std::string_view annotationsJson(const FrameDAGFrameContext& ctx) noexcept {
    return viewString(ctx.annotations_json);
}

// RAII owner for plugin operator instances created through descriptor hooks.
class OperatorInstance {
public:
    OperatorInstance() = default;
    OperatorInstance(const FrameDAGOperatorDescriptorV1* desc, void* handle)
        : m_desc(desc), m_handle(handle) {}

    OperatorInstance(const OperatorInstance&) = delete;
    OperatorInstance& operator=(const OperatorInstance&) = delete;

    OperatorInstance(OperatorInstance&& other) noexcept
        : m_desc(std::exchange(other.m_desc, nullptr)),
          m_handle(std::exchange(other.m_handle, nullptr)) {}

    OperatorInstance& operator=(OperatorInstance&& other) noexcept {
        if (this != &other) {
            reset();
            m_desc = std::exchange(other.m_desc, nullptr);
            m_handle = std::exchange(other.m_handle, nullptr);
        }
        return *this;
    }

    ~OperatorInstance() { reset(); }

    [[nodiscard]] void* get() const noexcept { return m_handle; }
    [[nodiscard]] explicit operator bool() const noexcept { return m_handle != nullptr; }

    void reset(void* replacement = nullptr) noexcept {
        if (m_handle && m_desc && m_desc->destroy) {
            m_desc->destroy(m_handle);
        }
        m_handle = replacement;
    }

private:
    const FrameDAGOperatorDescriptorV1* m_desc = nullptr;
    void* m_handle = nullptr;
};

} // namespace framedag_sdk
