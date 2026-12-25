// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Stable C ABI plugin interface for typed FrameDAG nodes. Plugins export
// framedag_register_operators() returning descriptors with typed input/output
// sockets and a process function over FrameDAGValue arrays.

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include <type_traits>
extern "C" {
#endif

typedef enum FrameDAGPixelFormat {
    FRAMEDAG_PIX_BGR8 = 0,
    FRAMEDAG_PIX_RGB8 = 1,
    FRAMEDAG_PIX_GRAY8 = 2,
    FRAMEDAG_PIX_NV12 = 3,
    FRAMEDAG_PIX_I420 = 4,
    FRAMEDAG_PIX_FLOAT32_CHW = 5
} FrameDAGPixelFormat;

typedef enum FrameDAGMemoryType {
    FRAMEDAG_MEM_HOST_CPU = 0,
    FRAMEDAG_MEM_POSIX_SHM = 1,
    FRAMEDAG_MEM_CUDA_DEVICE = 2,
    FRAMEDAG_MEM_DMA_BUF = 3,
} FrameDAGMemoryType;

typedef struct FrameDAGImageView {
    uint8_t* data;
    int32_t width;
    int32_t height;
    int32_t channels;
    int32_t stride;
    FrameDAGPixelFormat format;
    FrameDAGMemoryType memory_type;
    const char* shm_name;
    uint64_t shm_offset;
    uint64_t data_size;
} FrameDAGImageView;

// Named multi-view frame input used by the low-level processing context.
typedef struct FrameDAGInputView {
    const char* name;
    const char* stream_id;
    uint64_t frame_id;
    int64_t timestamp_ns;
    FrameDAGImageView image;
    const char* annotations_json;
} FrameDAGInputView;

// Optional audio sidecar aligned to the primary frame (interleaved S16 PCM).
typedef struct FrameDAGAudioView {
    const int16_t* data;
    size_t sample_count;
    int32_t sample_rate;
    int32_t channels;
    size_t samples_per_channel;
    int64_t timestamp_ns;
    int32_t discontinuity;
} FrameDAGAudioView;

// Low-level per-frame context used by plugin implementations. The typed ABI
// passes typed values into process(); plugins that only handle Frame data may
// keep using this convenience context through the adapter helpers in
// framedag_operator_cpp.h.
typedef struct FrameDAGFrameContext {
    uint64_t frame_id;
    int64_t timestamp_ns;
    const char* stream_id;
    FrameDAGImageView image;
    const char* annotations_json;
    char* out_annotations_json;
    uint8_t* out_image_data;
    int32_t out_width;
    int32_t out_height;
    int32_t out_channels;
    int32_t out_stride;
    FrameDAGPixelFormat out_format;
    void (*release_output)(struct FrameDAGFrameContext* ctx);
    void* plugin_private;
    const FrameDAGInputView* inputs;
    size_t input_count;
    const FrameDAGAudioView* audio;
} FrameDAGFrameContext;

// Typed socket values shared between the runtime and plugins.
typedef enum FrameDAGValueType {
    FRAMEDAG_VALUE_FRAME = 0,
    FRAMEDAG_VALUE_MASK = 1,
    FRAMEDAG_VALUE_FLOAT = 2,
    FRAMEDAG_VALUE_INT = 3,
    FRAMEDAG_VALUE_BOOL = 4,
    FRAMEDAG_VALUE_STRING = 5,
    FRAMEDAG_VALUE_JSON = 6,
    FRAMEDAG_VALUE_COLOR = 7,
    FRAMEDAG_VALUE_TRANSFORM2D = 8
} FrameDAGValueType;

typedef struct FrameDAGFrameInput {
    const char* name;
    const char* stream_id;
    uint64_t frame_id;
    int64_t timestamp_ns;
    FrameDAGImageView image;
    const char* annotations_json;
} FrameDAGFrameInput;

typedef struct FrameDAGValue {
    FrameDAGValueType type;
    // Frame / Mask payload. For Frame outputs, image.data == null means the
    // runtime should pass through the primary Frame input image.
    FrameDAGImageView image;
    const char* annotations_json;
    // Frame metadata (inputs) / variadic frame list (inputs; type Frame).
    uint64_t frame_id;
    int64_t timestamp_ns;
    const char* stream_id;
    const FrameDAGFrameInput* frames;
    size_t frame_count;
    // Scalar payloads.
    double float_value;
    int64_t int_value;
    int bool_value;
    const char* string_value; // String or JSON text
    double color[4];
    double transform[6]; // a,b,tx,c,d,ty
    const FrameDAGAudioView* audio;
} FrameDAGValue;

typedef struct FrameDAGNodePort {
    const char* name;
    const char* type; // Frame | Mask | Float | Int | Bool | String | Enum | Json | Color | Transform2D
    const char* label;
    int required;
    int literal;
    int variadic;
    const char* default_json;
    const char* value_schema_json;
    const char* ui_json;
} FrameDAGNodePort;

typedef struct FrameDAGNodeDescriptor FrameDAGNodeDescriptor;

struct FrameDAGNodeDescriptor {
    const char* type_id;
    const char* display_name;
    const char* category;
    const char* runtime;
    const char* description;
    const char* spatial_effect; // none | transform | opaque
    const FrameDAGNodePort* inputs;
    size_t input_count;
    const FrameDAGNodePort* outputs;
    size_t output_count;
    void* (*create)(const FrameDAGNodeDescriptor* descriptor);
    int (*configure)(void* instance, const char* inputs_json, char* err_buf, size_t err_buf_len);
    int (*hot_update)(void* instance, const char* inputs_json, char* err_buf, size_t err_buf_len);
    int (*process)(void* instance,
                   const FrameDAGValue* inputs,
                   size_t input_count,
                   FrameDAGValue* outputs,
                   size_t output_count,
                   char* err_buf,
                   size_t err_buf_len);
    void (*destroy)(void* instance);
    void (*release_outputs)(FrameDAGValue* outputs, size_t output_count);
};

typedef const FrameDAGNodeDescriptor* (*FrameDAGRegisterOperatorsFn)(size_t* out_count);

// Optional ABI extensions exported by a plugin shared library.
// framedag_plugin_capabilities(): returns a static JSON string describing the
// plugin runtime capabilities, e.g. {"backends":["ort_cpu","ort_cuda"]}.
// framedag_benchmark_model(): runs a model benchmark; requestJson carries the
// model path/backend/input shape and responseJson receives a JSON object with
// fps, p50Ms/p95Ms/p99Ms, resolvedBackend and tensor names/shapes.
typedef const char* (*FrameDAGPluginCapabilitiesFn)(void);
typedef int (*FrameDAGBenchmarkModelFn)(const char* request_json,
                                        char* response_json,
                                        size_t response_json_size,
                                        char* err_buf,
                                        size_t err_buf_len);

#if defined(_WIN32)
#define FRAMEDAG_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define FRAMEDAG_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define FRAMEDAG_PLUGIN_EXPORT
#endif

#ifdef __cplusplus
} // extern "C"
static_assert(std::is_standard_layout_v<FrameDAGImageView>);
static_assert(std::is_standard_layout_v<FrameDAGInputView>);
static_assert(std::is_standard_layout_v<FrameDAGFrameContext>);
static_assert(std::is_standard_layout_v<FrameDAGValue>);
static_assert(std::is_standard_layout_v<FrameDAGNodePort>);
static_assert(std::is_standard_layout_v<FrameDAGNodeDescriptor>);
#endif
