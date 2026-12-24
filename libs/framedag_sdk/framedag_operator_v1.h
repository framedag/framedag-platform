// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0
//
// Stable C ABI v1 plugin interface isolating dynamic operator plugins (.so)
// from host STL / OpenCV / compiler ABI differences.

#ifndef FRAMEDAG_SDK_OPERATOR_V1_H_
#define FRAMEDAG_SDK_OPERATOR_V1_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include <type_traits>
extern "C" {
#endif

#define FRAMEDAG_OPERATOR_ABI_VERSION 1

typedef enum FrameDAGPixelFormat {
    FRAMEDAG_PIX_BGR8 = 0,
    FRAMEDAG_PIX_RGB8 = 1,
    FRAMEDAG_PIX_GRAY8 = 2,
    FRAMEDAG_PIX_NV12 = 3,
    FRAMEDAG_PIX_I420 = 4,
    FRAMEDAG_PIX_FLOAT32_CHW = 5,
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
    // Optional POSIX shared memory metadata for zero-copy IPC
    const char* shm_name;
    uint64_t shm_offset;
    uint64_t data_size;
} FrameDAGImageView;

typedef struct FrameDAGInputView {
    // Stable logical input name (e.g. "cam0" / "frame").
    const char* name;
    // Source stream id when the input originates from StreamHub.
    const char* stream_id;
    uint64_t frame_id;
    int64_t timestamp_ns;
    FrameDAGImageView image;
    // Input annotations JSON (UTF-8, NUL-terminated); may alias ctx annotations.
    const char* annotations_json;
} FrameDAGInputView;

typedef struct FrameDAGFrameContext {
    uint64_t frame_id;
    int64_t timestamp_ns;
    const char* stream_id;
    FrameDAGImageView image;
    // Input annotations JSON (UTF-8, NUL-terminated)
    const char* annotations_json;
    // Host-allocated or plugin-owned output JSON (freed via release_buffer if non-null)
    char* out_annotations_json;
    // Optional transformed image written by plugin (BGR8 packed or same layout)
    uint8_t* out_image_data;
    int32_t out_width;
    int32_t out_height;
    int32_t out_channels;
    int32_t out_stride;
    FrameDAGPixelFormat out_format;
    // Callback to free plugin-allocated out_annotations_json / out_image_data
    void (*release_output)(struct FrameDAGFrameContext* ctx);
    void* plugin_private;
    // Multi-input views (multi-stream / multi-port). When input_count == 0,
    // treat the primary `image`/`stream_id` fields above as one implicit
    // input named "frame". When input_count > 0, inputs[0] mirrors the
    // primary image for backward-compatible plugins.
    const FrameDAGInputView* inputs;
    size_t input_count;
} FrameDAGFrameContext;

typedef struct FrameDAGOperatorPort {
    const char* name;
    const char* type;
} FrameDAGOperatorPort;

typedef struct FrameDAGOperatorDescriptorV1 {
    uint32_t abi_version;
    const char* type_id;
    const char* display_name;
    const char* category;   // source | preprocess | cv_classic | ai_infer | postprocess | logic | sink
    const char* runtime;    // cpp | python
    const char* description;
    const char* config_json_schema;
    const FrameDAGOperatorPort* input_ports;
    size_t input_port_count;
    const FrameDAGOperatorPort* output_ports;
    size_t output_port_count;

    void* (*create)(void);
    int (*configure)(void* instance, const char* config_json, char* err_buf, size_t err_buf_len);
    int (*hot_update)(void* instance, const char* patch_json, char* err_buf, size_t err_buf_len);
    int (*process)(void* instance, FrameDAGFrameContext* ctx, char* err_buf, size_t err_buf_len);
    void (*destroy)(void* instance);
} FrameDAGOperatorDescriptorV1;

// Unique C ABI symbol exported by every FrameDAG plugin shared library (.so)
typedef const FrameDAGOperatorDescriptorV1* (*FrameDAGRegisterOperatorsFn)(size_t* out_count);

#if defined(_WIN32)
#define FRAMEDAG_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define FRAMEDAG_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define FRAMEDAG_PLUGIN_EXPORT
#endif

#ifdef __cplusplus
} // extern "C"
static_assert(FRAMEDAG_OPERATOR_ABI_VERSION == 1, "Unexpected FrameDAG operator ABI version");
static_assert(std::is_standard_layout_v<FrameDAGImageView>);
static_assert(std::is_standard_layout_v<FrameDAGInputView>);
static_assert(std::is_standard_layout_v<FrameDAGFrameContext>);
static_assert(std::is_standard_layout_v<FrameDAGOperatorDescriptorV1>);
static_assert(std::is_standard_layout_v<FrameDAGOperatorPort>);
#endif

#endif // FRAMEDAG_SDK_OPERATOR_V1_H_
