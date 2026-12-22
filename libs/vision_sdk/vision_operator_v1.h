// Copyright (C) <2026> VisionFlow Platform
// SPDX-License-Identifier: Apache-2.0
//
// Stable C ABI v1 plugin interface isolating dynamic operator plugins (.so)
// from host STL / OpenCV / compiler ABI differences.

#ifndef VISION_SDK_OPERATOR_V1_H_
#define VISION_SDK_OPERATOR_V1_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VISION_OPERATOR_ABI_VERSION 1

typedef enum VisionPixelFormat {
    VISION_PIX_BGR8 = 0,
    VISION_PIX_RGB8 = 1,
    VISION_PIX_GRAY8 = 2,
    VISION_PIX_NV12 = 3,
    VISION_PIX_I420 = 4,
    VISION_PIX_FLOAT32_CHW = 5,
} VisionPixelFormat;

typedef enum VisionMemoryType {
    VISION_MEM_HOST_CPU = 0,
    VISION_MEM_POSIX_SHM = 1,
    VISION_MEM_CUDA_DEVICE = 2,
    VISION_MEM_DMA_BUF = 3,
} VisionMemoryType;

typedef struct VisionImageView {
    uint8_t* data;
    int32_t width;
    int32_t height;
    int32_t channels;
    int32_t stride;
    VisionPixelFormat format;
    VisionMemoryType memory_type;
    // Optional POSIX shared memory metadata for zero-copy IPC
    const char* shm_name;
    uint64_t shm_offset;
    uint64_t data_size;
} VisionImageView;

typedef struct VisionFrameContext {
    uint64_t frame_id;
    int64_t timestamp_ns;
    const char* stream_id;
    VisionImageView image;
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
    VisionPixelFormat out_format;
    // Callback to free plugin-allocated out_annotations_json / out_image_data
    void (*release_output)(struct VisionFrameContext* ctx);
    void* plugin_private;
} VisionFrameContext;

typedef struct VisionOperatorPort {
    const char* name;
    const char* type;
} VisionOperatorPort;

typedef struct VisionOperatorDescriptorV1 {
    uint32_t abi_version;
    const char* type_id;
    const char* display_name;
    const char* category;   // source | preprocess | cv_classic | ai_infer | postprocess | logic | sink
    const char* runtime;    // cpp | python
    const char* description;
    const char* config_json_schema;
    const VisionOperatorPort* input_ports;
    size_t input_port_count;
    const VisionOperatorPort* output_ports;
    size_t output_port_count;

    void* (*create)(void);
    int (*configure)(void* instance, const char* config_json, char* err_buf, size_t err_buf_len);
    int (*hot_update)(void* instance, const char* patch_json, char* err_buf, size_t err_buf_len);
    int (*process)(void* instance, VisionFrameContext* ctx, char* err_buf, size_t err_buf_len);
    void (*destroy)(void* instance);
} VisionOperatorDescriptorV1;

// Unique C ABI symbol exported by every VisionFlow plugin shared library (.so)
typedef const VisionOperatorDescriptorV1* (*VisionRegisterOperatorsFn)(size_t* out_count);

#define VISION_PLUGIN_EXPORT __attribute__((visibility("default")))

#ifdef __cplusplus
} // extern "C"
#endif

#endif // VISION_SDK_OPERATOR_V1_H_
