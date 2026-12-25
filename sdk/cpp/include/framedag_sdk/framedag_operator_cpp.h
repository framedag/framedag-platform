// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// C++ helpers for typed FrameDAG plugins. TypedAdapter bridges Frame-centric
// plugin implementations to the typed FrameDAGValue ABI: it exposes scalar
// inputs as a configuration JSON to configure(), builds a multi-view
// FrameDAGFrameContext from all Frame inputs, and transfers Frame outputs back
// into typed output values.

#pragma once

#include <algorithm>
#include <cstdint>
#include <span>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <framedag_sdk/framedag_operator.h>


#define FRAMEDAG_PORT_FRAME_IN(name, label) \
    { name, "Frame", label, 1, 0, 0, nullptr, nullptr, nullptr }
#define FRAMEDAG_PORT_FRAME_OUT(name, label) \
    { name, "Frame", label, 0, 0, 0, nullptr, nullptr, nullptr }
#define FRAMEDAG_PORT_FRAME_VARIADIC_IN(name, label) \
    { name, "Frame", label, 1, 0, 1, nullptr, nullptr, nullptr }
#define FRAMEDAG_PORT_FRAME_VARIADIC_OUT(name, label) \
    { name, "Frame", label, 0, 0, 1, nullptr, nullptr, nullptr }
#define FRAMEDAG_PORT_PARAM(name, type, label, default_json, schema_json, ui_json) \
    { name, type, label, 0, 1, 0, default_json, schema_json, ui_json }

namespace framedag_sdk {

class OutputReleaseGuard {
public:
    explicit OutputReleaseGuard(FrameDAGFrameContext& ctx) noexcept : m_ctx(ctx) {}
    ~OutputReleaseGuard() {
        if (m_ctx.release_output) m_ctx.release_output(&m_ctx);
    }
    OutputReleaseGuard(const OutputReleaseGuard&) = delete;
    OutputReleaseGuard& operator=(const OutputReleaseGuard&) = delete;
    void releaseNow() noexcept {
        if (m_ctx.release_output) m_ctx.release_output(&m_ctx);
    }
private:
    FrameDAGFrameContext& m_ctx;
};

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

class OperatorInstance {
public:
    OperatorInstance() = default;
    OperatorInstance(const FrameDAGNodeDescriptor* desc, void* handle)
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
        if (m_handle && m_desc && m_desc->destroy) m_desc->destroy(m_handle);
        m_handle = replacement;
    }
private:
    const FrameDAGNodeDescriptor* m_desc = nullptr;
    void* m_handle = nullptr;
};

namespace detail {

struct AdapterState {
    const FrameDAGNodeDescriptor* desc = nullptr;
    void* handle = nullptr;
    std::string last_config;
    std::mutex mutex;
};

inline void copyErr(char* buf, size_t len, std::string_view msg) noexcept {
    if (!buf || len == 0) return;
    const size_t n = std::min(len - 1, msg.size());
    std::memcpy(buf, msg.data(), n);
    buf[n] = '\0';
}

inline std::string valueTypeFromPort(const char* type) {
    return type ? std::string(type) : std::string("Frame");
}

inline void appendFrameInputs(const FrameDAGValue* value,
                              const char* portName,
                              std::vector<FrameDAGInputView>& views)
{
    if (value->frames && value->frame_count > 0) {
        for (size_t i = 0; i < value->frame_count; ++i) {
            const auto& f = value->frames[i];
            FrameDAGInputView iv{};
            iv.name = (f.name && *f.name) ? f.name : portName;
            iv.stream_id = f.stream_id;
            iv.frame_id = f.frame_id;
            iv.timestamp_ns = f.timestamp_ns;
            iv.image = f.image;
            iv.annotations_json = f.annotations_json;
            views.push_back(iv);
        }
        return;
    }
    FrameDAGInputView iv{};
    iv.name = portName ? portName : "frame";
    iv.stream_id = value->stream_id;
    iv.frame_id = value->frame_id;
    iv.timestamp_ns = value->timestamp_ns;
    iv.image = value->image;
    iv.annotations_json = value->annotations_json;
    views.push_back(iv);
}

inline bool buildConfigJson(const FrameDAGNodeDescriptor* desc,
                            const FrameDAGValue* inputs,
                            size_t inputCount,
                            nlohmann::json& out,
                            std::string& err)
{
    if (!desc || !inputs) return true;
    out = nlohmann::json::object();
    const size_t n = std::min(inputCount, desc->input_count);
    for (size_t i = 0; i < n; ++i) {
        const auto* port = &desc->inputs[i];
        const auto& v = inputs[i];
        const std::string key = port->name ? port->name : "";
        if (key.empty()) continue;
        switch (v.type) {
            case FRAMEDAG_VALUE_FRAME:
            case FRAMEDAG_VALUE_MASK:
                break;
            case FRAMEDAG_VALUE_FLOAT:
                out[key] = v.float_value;
                break;
            case FRAMEDAG_VALUE_INT:
                out[key] = v.int_value;
                break;
            case FRAMEDAG_VALUE_BOOL:
                out[key] = (v.bool_value != 0);
                break;
            case FRAMEDAG_VALUE_STRING:
                out[key] = v.string_value ? std::string(v.string_value) : std::string();
                break;
            case FRAMEDAG_VALUE_JSON: {
                auto parsed = v.string_value
                                  ? nlohmann::json::parse(v.string_value, nullptr, false)
                                  : nlohmann::json();
                if (parsed.is_discarded()) {
                    err = "invalid JSON value on input '" + key + "'";
                    return false;
                }
                out[key] = std::move(parsed);
                break;
            }
            case FRAMEDAG_VALUE_COLOR:
                out[key] = nlohmann::json::array(
                    {v.color[0], v.color[1], v.color[2], v.color[3]});
                break;
            case FRAMEDAG_VALUE_TRANSFORM2D:
                out[key] = nlohmann::json::array(
                    {v.transform[0], v.transform[1], v.transform[2],
                     v.transform[3], v.transform[4], v.transform[5]});
                break;
        }
    }
    return true;
}

inline void releaseOutputs(FrameDAGValue* outputs, size_t outputCount)
{
    if (!outputs) return;
    for (size_t i = 0; i < outputCount; ++i) {
        if (outputs[i].annotations_json) {
            delete[] outputs[i].annotations_json;
            outputs[i].annotations_json = nullptr;
        }
        if (outputs[i].image.data) {
            delete[] outputs[i].image.data;
            outputs[i].image.data = nullptr;
        }
        if (outputs[i].string_value) {
            delete[] outputs[i].string_value;
            outputs[i].string_value = nullptr;
        }
    }
}

} // namespace detail
} // namespace framedag_sdk

// Generates typed ABI wrappers around a Frame-centric operator implementation.
// The wrapped functions keep the historical low-level signatures:
//   void* Create();
//   int Configure(void*, const char*, char*, size_t);
//   int Process(void*, FrameDAGFrameContext*, char*, size_t);
//   void Destroy(void*);
#define FRAMEDAG_TYPED_WRAPPER(prefix, CreateFn, ConfigureFn, ProcessFn, DestroyFn)                 \
    static void* prefix##TypedCreate(const FrameDAGNodeDescriptor* desc) {                         \
        try {                                                                                      \
            auto* st = new framedag_sdk::detail::AdapterState();                                  \
            st->desc = desc;                                                                       \
            st->handle = CreateFn();                                                               \
            if (!st->handle) {                                                                     \
                delete st;                                                                         \
                return nullptr;                                                                    \
            }                                                                                      \
            return st;                                                                             \
        } catch (...) {                                                                            \
            return nullptr;                                                                        \
        }                                                                                          \
    }                                                                                              \
    static int prefix##TypedConfigure(void* p, const char* json, char* err, size_t len) {          \
        try {                                                                                      \
            auto* st = static_cast<framedag_sdk::detail::AdapterState*>(p);                        \
            if (!st || !st->handle) {                                                              \
                framedag_sdk::detail::copyErr(err, len, "null operator state");                    \
                return -1;                                                                         \
            }                                                                                      \
            std::lock_guard<std::mutex> lock(st->mutex);                                           \
            const int rc = ConfigureFn(st->handle, json ? json : "{}", err, len);                  \
            if (rc == 0) st->last_config = json ? json : "{}";                                     \
            return rc;                                                                             \
        } catch (const std::exception& ex) {                                                       \
            framedag_sdk::detail::copyErr(err, len, ex.what());                                    \
            return -1;                                                                             \
        } catch (...) {                                                                            \
            framedag_sdk::detail::copyErr(err, len, "operator configure failed");                  \
            return -1;                                                                             \
        }                                                                                          \
    }                                                                                              \
    static int prefix##TypedProcess(void* p, const FrameDAGValue* inputs, size_t inputCount,       \
                                    FrameDAGValue* outputs, size_t outputCount,                    \
                                    char* err, size_t len) {                                       \
        try {                                                                                      \
            auto* st = static_cast<framedag_sdk::detail::AdapterState*>(p);                        \
            if (!st || !st->handle) {                                                              \
                framedag_sdk::detail::copyErr(err, len, "null operator state");                    \
                return -1;                                                                         \
            }                                                                                      \
            std::lock_guard<std::mutex> lock(st->mutex);                                           \
            nlohmann::json cfg;                                                                    \
            std::string cfgErr;                                                                    \
            if (!framedag_sdk::detail::buildConfigJson(st->desc, inputs, inputCount, cfg, cfgErr)) {\
                framedag_sdk::detail::copyErr(err, len, cfgErr);                                   \
                return -1;                                                                         \
            }                                                                                      \
            const std::string cfgStr = cfg.dump();                                                 \
            if (cfgStr != st->last_config) {                                                       \
                const int crc = ConfigureFn(st->handle, cfgStr.c_str(), err, len);                 \
                if (crc != 0) return crc;                                                          \
                st->last_config = cfgStr;                                                          \
            }                                                                                      \
            std::vector<FrameDAGInputView> views;                                                  \
            if (st->desc && inputs) {                                                              \
                const size_t n = std::min(inputCount, st->desc->input_count);                      \
                for (size_t i = 0; i < n; ++i) {                                                   \
                    if (inputs[i].type == FRAMEDAG_VALUE_FRAME) {                                  \
                        framedag_sdk::detail::appendFrameInputs(                                 \
                            &inputs[i], st->desc->inputs[i].name, views);                          \
                    }                                                                              \
                }                                                                                  \
            }                                                                                      \
            const FrameDAGAudioView* audioView = nullptr;                                          \
            if (st->desc && inputs) {                                                              \
                const size_t n = std::min(inputCount, st->desc->input_count);                      \
                for (size_t i = 0; i < n; ++i) {                                                   \
                    if (inputs[i].type == FRAMEDAG_VALUE_FRAME && inputs[i].audio) {               \
                        audioView = inputs[i].audio;                                               \
                        break;                                                                     \
                    }                                                                              \
                }                                                                                  \
            }                                                                                      \
            FrameDAGFrameContext ctx{};                                                            \
            ctx.audio = audioView;                                                                 \
            if (!views.empty()) {                                                                  \
                ctx.frame_id = views[0].frame_id;                                                  \
                ctx.timestamp_ns = views[0].timestamp_ns;                                          \
                ctx.stream_id = views[0].stream_id;                                                \
                ctx.image = views[0].image;                                                        \
                ctx.annotations_json = views[0].annotations_json;                                  \
                ctx.inputs = views.data();                                                         \
                ctx.input_count = views.size();                                                    \
            }                                                                                      \
            const int rc = ProcessFn(st->handle, &ctx, err, len);                                  \
            if (rc != 0) {                                                                         \
                if (ctx.release_output) ctx.release_output(&ctx);                                  \
                return rc;                                                                         \
            }                                                                                      \
            if (outputs && outputCount > 0 && st->desc && st->desc->output_count > 0 &&            \
                std::string_view(st->desc->outputs[0].type ? st->desc->outputs[0].type : "") ==     \
                    "Frame") {                                                                     \
                auto& out = outputs[0];                                                            \
                out.type = FRAMEDAG_VALUE_FRAME;                                                   \
                if (ctx.out_image_data && ctx.out_width > 0 && ctx.out_height > 0) {               \
                    out.image.data = ctx.out_image_data;                                           \
                    out.image.width = ctx.out_width;                                               \
                    out.image.height = ctx.out_height;                                             \
                    out.image.channels = ctx.out_channels;                                         \
                    out.image.stride = ctx.out_stride;                                             \
                    out.image.format = ctx.out_format;                                             \
                    ctx.out_image_data = nullptr;                                                  \
                }                                                                                  \
                out.annotations_json = ctx.out_annotations_json;                                   \
                ctx.out_annotations_json = nullptr;                                                \
                out.frame_id = ctx.frame_id;                                                       \
                out.timestamp_ns = ctx.timestamp_ns;                                               \
                out.stream_id = ctx.stream_id;                                                     \
            }                                                                                      \
            if (ctx.release_output) ctx.release_output(&ctx);                                      \
            return 0;                                                                              \
        } catch (const std::exception& ex) {                                                       \
            framedag_sdk::detail::copyErr(err, len, ex.what());                                    \
            return -1;                                                                             \
        } catch (...) {                                                                            \
            framedag_sdk::detail::copyErr(err, len, "operator process failed");                    \
            return -1;                                                                             \
        }                                                                                          \
    }                                                                                              \
    static void prefix##TypedDestroy(void* p) {                                                    \
        try {                                                                                      \
            auto* st = static_cast<framedag_sdk::detail::AdapterState*>(p);                        \
            if (!st) return;                                                                       \
            if (st->handle) DestroyFn(st->handle);                                                 \
            delete st;                                                                             \
        } catch (...) {                                                                            \
        }                                                                                          \
    }                                                                                              \
    static void prefix##TypedRelease(FrameDAGValue* outputs, size_t outputCount) {                 \
        framedag_sdk::detail::releaseOutputs(outputs, outputCount);                                \
    }
