# FrameDAG Inference Backends

FrameDAG supports multiple inference runtimes as peer operator plugins. The DAG
executor is runtime-agnostic: operator plugins expose the stable C ABI from
`libs/framedag_sdk/framedag_operator.h` (optional exports:
`framedag_plugin_capabilities` and `framedag_benchmark_model`). ONNX Runtime
and LibTorch implementations live in the external `framedag-example-packs`
repository and are built as native plugins from pack source.

## Components

| Component | Purpose |
| --- | --- |
| `libs/framedag_sdk` | Stable typed C ABI headers (`framedag_operator.h`, `framedag_operator_cpp.h`) |
| `libs/framedag_infer` | Shared pre/post helpers used by the packed OpenVINO/TensorRT plugins |
| `plugins/builtin_openvino` | `ov.yolo_detect`, `ov.classifier` (native Intel OpenVINO CPU/GPU/NPU) |
| `plugins/builtin_tensorrt` | `trt.yolo_detect`, `trt.classifier` (native NVIDIA TensorRT + CUDA runtime) |
| `packs/onnx-inference/native` (external) | `ort.yolo_detect`, `ort.classifier` self-contained ONNX Runtime plugin source, CMake build, benchmark/capabilities ABI |
| `packs/libtorch-training/native` (external) | `torch.classifier` plugin + `framedag_trainer` source, CMake build |

The platform worker loads plugins from one or more `--plugin-dir` directories
(or `FRAMEDAG_PLUGIN_DIRS` colon-separated). The pack tool builds native pack
artifacts automatically before `e2e`:

```bash
python3 tools/framedag_pack.py build example.onnx-inference \
  --platform-root ../framedag-platform --build-dir ../framedag-platform/build
```

## ONNX Runtime Execution Providers (pack: `example.onnx-inference`)

The `ort.*` plugin is compiled from
`framedag-example-packs/packs/onnx-inference/native/src` against the ONNX
Runtime SDK (`FRAMEDAG_ORT_DIR` or `scripts/setup_ort_sdk.sh`). The plugin
exports `framedag_plugin_capabilities` (available EP-derived worker backends)
and `framedag_benchmark_model`; platform core has no ONNX Runtime dependency.

`ort.*` operators accept `backend`, `precision`, `backend_options` and `cache_dir`:

```json
{
  "model_path": "/data/models/yolo.onnx",
  "backend": "onnxruntime_tensorrt",
  "precision": "fp16",
  "backend_options": {
    "device_id": 0,
    "trt_engine_cache_enable": 1,
    "trt_engine_cache_path": "/var/cache/framedag/trt"
  },
  "cache_dir": "/var/cache/framedag/trt",
  "conf": 0.35,
  "iou": 0.5
}
```

Supported `backend` aliases:

- `cpu` / `onnxruntime_cpu` / `ort_cpu`
- `cuda` / `onnxruntime_cuda` / `ort_cuda`
- `tensorrt` / `onnxruntime_tensorrt` / `ort_tensorrt` (ONNX Runtime TensorRT EP)
- `openvino` / `onnxruntime_openvino` / `ort_openvino` (ONNX Runtime OpenVINO EP)
- `directml` / `onnxruntime_directml`
- `rocm` / `onnxruntime_rocm`
- `coreml` / `onnxruntime_coreml`

The provider is checked against `Ort::GetAvailableProviders()` before use. If the
provider binary is not in the ONNX Runtime build, or provider initialisation
fails, FrameDAG logs a warning and falls back to CPU instead of failing the
pipeline. Unknown backend names fail configuration with a clear error.

## Native OpenVINO Backend

`ov.*` operators read ONNX models directly through `ov::Core::read_model()` and
compile for the selected device.

```json
{
  "model_path": "/data/models/yolo.onnx",
  "device": "gpu",
  "precision": "fp16",
  "backend_options": {
    "PERFORMANCE_HINT": "LATENCY"
  },
  "cache_dir": "/var/cache/framedag/openvino"
}
```

`device`: `cpu` | `gpu` | `npu` | `auto`. `backend_options` are passed to
OpenVINO `compile_model` as string properties. `cache_dir` maps to OpenVINO
`CACHE_DIR`.

## Native TensorRT Backend

`trt.*` operators parse ONNX with `nvonnxparser`, build a serialized TensorRT
engine, optionally cache the plan, and execute with CUDA runtime staging buffers.

```json
{
  "model_path": "/data/models/yolo.onnx",
  "precision": "fp16",
  "workspace_mb": 1024,
  "device_id": 0,
  "cache_dir": "/var/cache/framedag/trt",
  "conf": 0.35,
  "iou": 0.5
}
```

Engine cache filenames include model path, precision, input shape, workspace,
device id and TensorRT major version. TensorRT plans are not portable across
different GPU architectures/driver/TensorRT major versions; the cache should
live in worker-local storage. Native TensorRT currently expects float32 I/O
tensors and static output shapes.

## Build Options

The native plugins are optional and auto-detected at CMake configure time:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DFRAMEDAG_ENABLE_OPENVINO=ON \
  -DFRAMEDAG_ENABLE_TENSORRT=ON
```

Useful hints:

- `OpenVINO_DIR` / `FRAMEDAG_OPENVINO_DIR` — OpenVINO runtime SDK location
- `FRAMEDAG_TENSORRT_DIR` — unpacked TensorRT SDK (`include/`, `lib/`)
- `CUDA_HOME` — CUDA toolkit location (defaults include `/usr/local/cuda`)

If an SDK is not found, CMake prints a status message and skips only that
plugin; the rest of FrameDAG continues to build and test.

## Model Metadata and Benchmark

Model upload (`POST /v1/models`) accepts optional inference metadata:

```json
{
  "name": "yolo.onnx",
  "task": "detect",
  "runtime": "tensorrt",
  "device": "cuda",
  "precision": "fp16",
  "backendOptions": {"workspace_mb": 1024},
  "contentBase64": "..."
}
```

Valid `runtime`: `onnxruntime`, `tensorrt`, `openvino`, `libtorch`, `executorch`,
`tflite`, `ncnn`, `mnn`, `tvm`, `other`.

Valid `precision`: `fp32`, `fp16`, `bf16`, `int8`, `int4`, `auto`.

Metadata responses include `runtime`, `device`, `precision`, `backendOptions`
and a deterministic `cacheKey` derived from model SHA-256 + runtime + device +
precision + options.

`POST /v1/models/:id/benchmark` defaults `backend` from the model metadata when
the request body omits it, forwards `backendOptions` to the worker, and records
both `backend` (resolved after fallback) and `requestedBackend`.

When deploying, debugging, or restarting a pipeline, the control plane also
injects model metadata into DAG nodes that reference `model_id` without
explicit runtime fields:

- `ort.*`: fills `backend` from `runtime`/`device`, plus `precision` and `backend_options`
- `ov.*`: fills `device`, `precision` and `backend_options`
- `trt.*`: fills `precision`, `backend_options`, `device_id`, `workspace_mb`, `cache_dir`

## Worker Capability Reporting

Worker registration reports loaded inference capabilities in `backends`, e.g.:

- `opencv`
- `ort_cpu`, `ort_cuda`, `ort_tensorrt`, `ort_openvino`, `ort_directml`
- `tensorrt`, `openvino`
- `python_shm`

Capabilities are derived from loaded plugins and ONNX Runtime's available
providers, so deployments only advertise what the worker can actually load.

## Verified Local SDK Setup

The native backends were built and tested with real runtimes on this workstation
(RTX 4080, CUDA 13.4, Ubuntu 22.04):

- **OpenVINO 2026.4.1 runtime** unpacked to `/opt/openvino` (`include/` and
  `libs/`, with `libs/libopenvino.so` symlink). Configure with
  `-DFRAMEDAG_OPENVINO_DIR=/opt/openvino`.
- **TensorRT 11.4.0.106 (CUDA 13.4)** headers/runtime under `/opt/tensorrt`
  (`include/`, `lib/`). Configure with `-DFRAMEDAG_TENSORRT_DIR=/opt/tensorrt`.
- Added `/opt/tensorrt/lib`, `/opt/openvino/libs` and
  `/usr/local/cuda/lib64` to `/etc/ld.so.conf.d/framedag-sdk.conf`.
- TensorRT loads builder-resource libraries by bare filename
  (`libnvinfer_builder_resource_smXX.so.11.4.0`), so those artifacts are
  symlinked into the system library directory and `ldconfig` refreshed.
- Tested operators: `ov.yolo_detect` / `ov.classifier` on OpenVINO CPU and
  `trt.yolo_detect` / `trt.classifier` on NVIDIA GPU, including TensorRT engine
  plan caching.
