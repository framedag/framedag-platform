# FrameDAG Inference Backends

FrameDAG supports inference runtimes exclusively as external operator plugins.
The DAG executor and control plane are runtime-agnostic: plugins expose the
stable C ABI from `sdk/cpp/include/framedag_sdk/framedag_operator.h` and optional exports
`framedag_plugin_capabilities` / `framedag_benchmark_model`. The C++ SDK also
provides shared inference helpers in `sdk/cpp/include/framedag_sdk/framedag_inference.h`
and the static library `libframedag_sdk.a`; pack plugins link this SDK instead
of duplicating helper code.

## Components

| Component | Purpose |
| --- | --- |
| `sdk/cpp` | C++ SDK: C ABI, typed adapter, inference helpers (`framedag_inference.h`) and `libframedag_sdk.a` |
| `plugins/builtin_cv` | Core `cv.*` operators (OpenCV) |
| `plugins/builtin_tracking` | Core `track.*` / `rule.*` / `sink.hard_example` nodes |
| `plugins/builtin_python_proxy` | Python sandbox bridge (`python.*`) |
| `framedag-example-packs`: `packs/onnx-inference/native` | `ort.yolo_detect`, `ort.classifier`; ONNX Runtime EP selection/fallback, capabilities + benchmark ABI |
| `framedag-example-packs`: `packs/openvino-inference/native` | `ov.yolo_detect`, `ov.classifier`; native Intel OpenVINO CPU/GPU/NPU, capabilities + benchmark ABI |
| `framedag-example-packs`: `packs/tensorrt-inference/native` | `trt.yolo_detect`, `trt.classifier`; NVIDIA TensorRT + CUDA engine cache, capabilities + benchmark ABI |
| `framedag-example-packs`: `packs/libtorch-training/native` | `torch.classifier` + `framedag_trainer`, capabilities + benchmark ABI |

The platform worker loads plugins from one or more `--plugin-dir` directories
(or `FRAMEDAG_PLUGIN_DIRS` colon-separated). The pack tool builds native pack
artifacts and exports `FRAMEDAG_PACK_MANIFESTS` before e2e:

```bash
python3 tools/framedag_pack.py build example.onnx-inference \
  --platform-root ../framedag-platform --build-dir ../framedag-platform/build
python3 tools/framedag_pack.py e2e --platform-root ../framedag-platform \
  --build-dir ../framedag-platform/build
```

## Model Metadata Binding (manifest-driven)

The control plane no longer contains operator-prefix branches such as `ort.` /
`ov.` / `trt.` / `torch.`. Instead each pack manifest declares a `modelBinding`
on native operators:

```json
"modelBinding": {
  "runtime": "onnxruntime",
  "framework": "onnx",
  "format": "onnx",
  "inputs": {
    "model_path": "$path",
    "backend": "$executionBackend",
    "precision": "$precision",
    "backend_options": "$backendOptions"
  }
}
```

At deploy/debug/restart time, for any node with `model_id` the control plane
loads manifests from `FRAMEDAG_PACK_MANIFESTS` and fills missing inputs from
model metadata tokens:

- `$path`, `$device`, `$precision`, `$runtime`, `$framework`, `$task`
- `$executionBackend` (`device` when model runtime matches the binding runtime,
  otherwise model runtime)
- `$backendOptions`, `$backendOptions.<key>`
- `$labels`, `$labelCount`

PNG/ONNX/PT file storage uses the uploaded model name extension (or `.bin`), and
model upload accepts arbitrary lower-case runtime identifiers matching
`^[a-z0-9][a-z0-9._-]{0,31}$`; no framework allow-list is compiled into the
platform.

## ONNX Runtime (pack: `example.onnx-inference`)

Built from `packs/onnx-inference/native/src` against ONNX Runtime SDK
(`FRAMEDAG_ORT_DIR`, platform build cache, or `scripts/setup_ort_sdk.sh`).
The plugin exports `framedag_plugin_capabilities` (EP-derived worker backends)
and `framedag_benchmark_model` (model benchmark endpoint). The platform
dispatches `POST /v1/models/:id/benchmark` to the loaded plugin whose
capabilities `provider` matches the model `runtime`, then forwards model
metadata (`device`, `precision`, `labels`, `backend_options`) to that plugin.
Benchmark calls perform real model executions (warmup + timed runs) and
validate outputs; `fps`/percentiles are computed from those measured samples.
`ort.*` operators
accept `backend`, `precision`, `backend_options` and `cache_dir`:

```json
{
  "model_path": "/data/models/yolo.onnx",
  "backend": "onnxruntime_tensorrt",
  "precision": "fp16",
  "backend_options": {"device_id": 0, "trt_engine_cache_enable": 1},
  "conf": 0.35,
  "iou": 0.5
}
```

Supported `backend` aliases: `cpu` / `onnxruntime_cpu` / `ort_cpu`, `cuda` /
`onnxruntime_cuda` / `ort_cuda`, `tensorrt` / `onnxruntime_tensorrt` /
`ort_tensorrt`, `openvino` / `onnxruntime_openvino` / `ort_openvino`,
`directml` / `onnxruntime_directml`, `rocm` / `onnxruntime_rocm`, `coreml` /
`onnxruntime_coreml`. Provider unavailable/initialization failure logs a warning
and falls back to CPU.

## OpenVINO (pack: `example.openvino-inference`)

Built from `packs/openvino-inference/native/src` against the OpenVINO runtime
SDK (`FRAMEDAG_OPENVINO_DIR`, platform build cache, or `/opt/openvino`).
`ov.*` operators read ONNX via `ov::Core::read_model()`:

```json
{
  "model_path": "/data/models/yolo.onnx",
  "device": "gpu",
  "precision": "fp16",
  "backend_options": {"PERFORMANCE_HINT": "LATENCY"},
  "cache_dir": "/var/cache/framedag/openvino"
}
```

`device`: `cpu` | `gpu` | `npu` | `auto`. `backend_options` become OpenVINO
`compile_model` string properties; `cache_dir` maps to `CACHE_DIR`.

## TensorRT (pack: `example.tensorrt-inference`)

Built from `packs/tensorrt-inference/native/src` against TensorRT/CUDA SDKs
(`FRAMEDAG_TENSORRT_DIR`, platform build cache, or `/opt/tensorrt`).
`trt.*` operators parse ONNX with `nvonnxparser`, cache TensorRT engines and
execute with CUDA staging buffers:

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

Engine cache names include model path, precision, input shape, workspace,
device id and TensorRT major version. Engine plans are not portable across GPU
architectures/driver/TensorRT majors; keep the cache worker-local. TensorRT
currently expects float32 static-shape I/O tensors.

## Worker Capability Reporting

Worker registration reports capabilities advertised by loaded plugins via
`framedag_plugin_capabilities()` (`backends` array), e.g. `opencv`,
`python_shm`, `ort_cpu`, `ort_cuda`, `ort_tensorrt`, `ort_openvino`, `openvino`,
`tensorrt`, `libtorch_cpu`, `libtorch_cuda`. No framework prefix scanning is
done in the worker.

## Local SDK Setup Tested

- OpenVINO runtime at `/opt/openvino` (`include/`, `libs/libopenvino.so`)
- TensorRT 11.4 + CUDA 13.4 at `/opt/tensorrt` (`include/`, `lib/`)
- ONNX Runtime 1.32 at platform `third_party/onnxruntime`
- LibTorch at `/home/laplaceliu/Source/libtorch`
- TensorRT builder-resource libraries (`libnvinfer_builder_resource_sm*.so`)
  must be discoverable in the loader path; `/opt/tensorrt/lib` and
  `/usr/local/cuda/lib64` are registered via `/etc/ld.so.conf.d/framedag-sdk.conf`.

## Model Benchmarks

Every native example pack exports `framedag_benchmark_model`:

- ONNX Runtime: warmup + timed `Ort::Session::Run`, real output validation.
- OpenVINO: compiled-model `InferRequest::infer`, real output validation.
- TensorRT: real CUDA staging + `enqueueV3` + stream synchronization.
- LibTorch: warmup + timed classifier forward passes (`torch::cuda::synchronize`
  on CUDA), real finite-output validation.

The deterministic ONNX fixture generators build small Conv/MatMul graphs whose
outputs depend on the input tensor, so the Model Library benchmark shows
representative latencies rather than sub-microsecond Constant-node timings.
The Studio latency display uses ms/µs/ns units according to magnitude.
