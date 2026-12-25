# FrameDAG Foundation Model Examples (SAM / VGGT)

> **External examples, not platform core.** SAM and VGGT are integration
> examples that validate the platform's generic Python extension capability.
> Their source lives in `examples/foundation_models/operators/`, outside the
> sandbox runtime; operator-specific parameters are passed through the generic
> `params` JSON port, and dependencies are installed per example.
>
> Load an operator by registering it through the Studio Custom Python Operator
> editor / `POST /v1/custom-operators` (the control plane bundles the source to
> workers), or configure a `python.custom_op` node with
> `operator_dir = examples/foundation_models/operators` and `params = {...}`.

FrameDAG's Python sandbox provides an isolated process, POSIX shared memory
zero-copy input and UDS control channel. Foundation model examples are
implemented as stateful Python operators on top of this generic sandbox so
they can be scheduled by the worker like any other custom operator.

## Why two operator patterns

| Model | Input | Output | FrameDAG integration |
| --- | --- | --- | --- |
| SAM (Segment Anything) | Single frame + point/box prompts or detection boxes | Per-object masks (bbox, area, RLE, optional PNG mask) | Stateless single-frame operator `sam_segment_py` |
| VGGT-1B (Visual Geometry Grounded Transformer) | Multiple views / frames from one stream or multiple streams | Camera extrinsics/intrinsics, depth statistics, sampled 3D point cloud (PLY/GLB), camera poses JSON | Stateful multi-frame/multi-input window operator `vggt_reconstruct_py` |

## Operator configuration (`python.custom_op`)

### SAM: `operator = sam_segment_py`

```json
{
  "operator": "sam_segment_py",
  "operator_dir": "examples/foundation_models/operators",
  "timeout_ms": 120000,
  "params": {
    "model_dir": "/opt/framedag-models/slimsam",
    "encoder_path": "/opt/framedag-models/slimsam/vision_encoder.onnx",
    "decoder_path": "/opt/framedag-models/slimsam/prompt_encoder_mask_decoder.onnx",
    "device": "cpu",
    "box": [180, 110, 460, 330],
    "label": "widget",
    "mask_output_dir": "/var/lib/framedag/sam_masks"
  }
}
```

Prompt modes:

- `box`: `[x1, y1, x2, y2]`
- `points`: `[[x, y], [x, y, label], ...]` (`1` foreground, `0` background)
- `prompts_from_detections: true`: runs one box prompt per existing
  `annotations.detections[*].bbox` (for example chaining `ort.yolo_detect` →
  `python.custom_op`).

Output is appended to `annotations.segmentations`:

```json
{
  "id": "sam_11_0",
  "label": "widget",
  "score": 0.987,
  "area": 53120,
  "bbox": [181, 111, 459, 329],
  "mask_rle": {"size": [480, 640], "counts": [..]},
  "mask_path": "/var/lib/framedag/sam_masks/sam_11_0.png",
  "backend": "onnxruntime"
}
```

Tested model: `Xenova/slimsam-77-uniform` ONNX (`vision_encoder.onnx` ~22 MB,
`prompt_encoder_mask_decoder.onnx` ~16 MB). Larger SAM ViT-B/L/H checkpoints
use the same encoder/decoder input/output convention and can be substituted via
`encoder_path`/`decoder_path`.

### VGGT: `operator = vggt_reconstruct_py`

```json
{
  "operator": "vggt_reconstruct_py",
  "operator_dir": "examples/foundation_models/operators",
  "max_inputs": 2,
  "timeout_ms": 240000,
  "params": {
    "model_path": "/opt/framedag-models/vggt-1b/model.safetensors",
    "code_dir": "/opt/framedag-models/vggt-src",
    "device": "cuda",
    "dtype": "bf16",
    "num_frames": 2,
    "preprocess_mode": "pad",
    "max_points": 12000,
    "output_dir": "/var/lib/framedag/vggt_output"
  }
}
```

- While fewer than `num_frames` views have arrived, the operator returns
  `annotations.reconstruction_pending`.
- After the window is full it runs VGGT and returns
  `annotations.reconstruction` containing:
  - `extrinsics`: `[S, 3, 4]` camera extrinsics
  - `intrinsics`: `[S, 3, 3]` camera intrinsics
  - `depth_stats`: per-frame min/max/mean/confidence
  - `point_cloud`: `{path, glb_path, sampled_points, total_valid_points, max_points}`
    (ASCII PLY with XYZ + RGB and GLB scene)
  - `camera_poses`: `{path, schema, frame_count}`
  - `views`: `[{name, stream_id, frame_id, timestamp_ns}, ...]`
  - `stream_ids` / `input_names`: source stream and logical input for each view
- Multi-stream deployments are supported: bind multiple streams with
  `inputs: [{name, streamId}, ...]` and the engine barrier-syncs one frame per
  input into a single multi-input call (`frame.inputs`).  With two streams and
  `num_frames: 2`, one synchronized call fills the whole reconstruction window.
  See `../../../docs/MULTI_STREAM_MULTI_INPUT.md`.
- The buffered frames are cleared after a window is processed; subsequent
  frames start a new reconstruction window.
- `max_inputs` (1..16, generic `python.custom_op` port) controls how many SHM
  input slots the Python sandbox allocates; set it to the number of views when
  using multi-input deployments.
- Model/source are loaded lazily and cached per sandbox process; GPU memory is
  released after each window. No standalone VGGT service is required.

Tested model: `facebook/VGGT-1B` (`model.safetensors` ~5.0 GB), available from
ModelScope as `facebook/VGGT-1B`. The original checkpoint license is
CC-BY-NC-4.0 (non-commercial); see the upstream VGGT README for commercial-use
checkpoint options.

> **License warning:** VGGT-1B weights are non-commercial (CC-BY-NC-4.0) and
> are not bundled in this repository. Do not redistribute them with commercial
> products. The `facebookresearch/vggt` reference repository updated its license
> in July 2025 to permit commercial use (excluding military applications); pin
> and review the exact commit's LICENSE before use. See
> [`../NOTICE.md`](../NOTICE.md) for the full provenance and licensing summary
> of SAM/SlimSAM, VGGT and the 4DGS demo datasets.
>
> Optional example tests are OFF by default (`-DFRAMEDAG_ENABLE_FOUNDATION_EXAMPLES_TESTS=ON`);
> they are additionally gated at runtime by `FRAMEDAG_ENABLE_RESEARCH_MODELS=1`, and
> the VGGT test requires `FRAMEDAG_ACCEPT_NONCOMMERCIAL_MODELS=1`. Commercial
> builds must not enable these gates.

## Runtime environment installation

The default system Python only has NumPy. Install a dedicated Python
environment for foundation operators and point the sandbox at it:

```bash
uv venv --python /usr/bin/python3.10 /opt/framedag-python
uv pip install --python /opt/framedag-python/bin/python \
  -i https://pypi.tuna.tsinghua.edu.cn/simple \
  numpy pillow onnxruntime torch torchvision safetensors einops huggingface_hub
```

`PythonProxyPlugin` prefers `FRAMEDAG_PYTHON_BIN`, and falls back to
`/opt/framedag-python/bin/python` when present (then `/usr/bin/python3`).

Model download examples:

```bash
# SAM (ONNX) via HuggingFace mirror
mkdir -p /opt/framedag-models/slimsam
for f in onnx/vision_encoder.onnx onnx/prompt_encoder_mask_decoder.onnx; do
  curl -fL -o "/opt/framedag-models/slimsam/$(basename $f)" \
    "https://hf-mirror.com/Xenova/slimsam-77-uniform/resolve/main/$f"
done

# VGGT checkpoint via ModelScope
mkdir -p /opt/framedag-models/vggt-1b
curl -fL -o /opt/framedag-models/vggt-1b/model.safetensors \
  "https://www.modelscope.cn/models/facebook/VGGT-1B/resolve/master/model.safetensors"

# VGGT reference Python package
git clone --depth 1 https://github.com/facebookresearch/vggt.git /opt/framedag-models/vggt-src
```

Environment overrides used by the operators:

- `FRAMEDAG_SAM_MODEL_DIR`
- `FRAMEDAG_VGGT_MODEL_PATH`
- `FRAMEDAG_VGGT_CODE_DIR`
- `FRAMEDAG_VGGT_OUTPUT_DIR`
- `FRAMEDAG_PYTHON_BIN`

## Testing (optional examples)

`examples/foundation_models/tests/test_foundation_models.cpp` is an optional
example test, not part of the default platform CTest suite. Enable it with
`-DFRAMEDAG_ENABLE_FOUNDATION_EXAMPLES_TESTS=ON`. It runs:

1. `sam_segment_py` on a synthetic 640×480 image with a box prompt, verifying
   non-empty masks, bbox/area, mask RLE and saved PNG mask.
2. `vggt_reconstruct_py` on two shifted synthetic views, verifying the
   pending-frame buffering, 2 camera extrinsics/intrinsics, depth stats and a
   valid PLY point cloud.

The tests skip gracefully if the model files are not installed, so CI without
large checkpoints still passes.

## Verified Local Run

Environment applied on this workstation:

- Python runtime: `/opt/framedag-python` (Python 3.10, PyTorch 2.14.1+cu130,
  torchvision 0.29.2, ONNX Runtime 1.23.2, NumPy 2.2.6, Pillow 12.3.0).
- SAM ONNX model: `/opt/framedag-models/slimsam` (SlimSAM-77-uniform).
- VGGT checkpoint: `/opt/framedag-models/vggt-1b/model.safetensors`
  downloaded from ModelScope (`facebook/VGGT-1B`).
- VGGT reference package: `/opt/framedag-models/vggt-src` (from
  `github.com/facebookresearch/vggt`).

Measured results:

- `python_shm_sandbox` (platform core CTest) / `foundation_models` (optional example CTest): **passed**
- `sam_segment_py` on a 640×480 frame (box prompt, CPU ONNX Runtime):
  ~2.4 s end-to-end, non-empty mask + bbox + RLE + PNG written.
- `vggt_reconstruct_py` on two 518×518 views (VGGT-1B, CUDA bf16 autocast):
  ~6.6 s inference + ~1.2 s model load, 2 camera extrinsics/intrinsics,
  depth stats and a valid PLY/GLB point cloud + camera-poses JSON with sampled points.

## 事件输出

SAM / VGGT 示例算子同样通过通用 Python SDK `emit_event` 输出规范 Event v1 事件：

- `sam_segment_py` → `inference.segmentation`（bbox/area/score、`mask_path` 作为 `mask` artifact）
- `vggt_reconstruct_py` → `inference.reconstruction`（相机内外参/深度统计、`point_cloud` PLY、`glb` 场景、`camera_poses` JSON artifacts；多流场景携带 `views` / `stream_ids` / `input_names`）

事件由 `DagExecutor` 归一化并附带节点/运行时来源信息后上报控制面，可查询、分析、WebSocket/Webhook 通知，详见 [`../../../docs/EVENTS.md`](../../../docs/EVENTS.md)。

三维结果的浏览器查看方式、GLB 与镜头位姿 JSON 格式见 [`../../../docs/3D_VIEWER.md`](../../../docs/3D_VIEWER.md)。

## 4D 高斯泼溅（4DGS）：`fourdgs_reconstruct_py`

在 SAM / VGGT 之外，Python 沙箱新增 4D 高斯泼溅动态重建算子 `fourdgs_reconstruct_py`，
支持单视图（单目视频）与多视图（同步多相机视频/多流输入）两种模式，基于 `gsplat`
可微高斯栅格化与时间基高斯轨迹优化，输出 PLY/GLB、`framedag.4dgs.v1` 动态高斯 JSON、
相机 JSON、预览 MP4 与 GT 对比图，并发出 `inference.reconstruction` Event v1 事件。
配置、产物格式、可行性分析与单视图/多视图演示见
[`4D_GAUSSIAN_SPLATTING.md`](4D_GAUSSIAN_SPLATTING.md)。
