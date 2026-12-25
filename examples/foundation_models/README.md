# FrameDAG Foundation Model Examples (External, Not Core)

This directory intentionally sits outside `python_sandbox/` and the platform
C++ node schema. It contains **integration examples** that demonstrate how the
platform's generic extension points can host heavyweight algorithm/model packages:

| Example | Operator source | Dependencies | Docs |
| --- | --- | --- | --- |
| SAM segmentation | `operators/sam_segment_py.py` | `requirements/sam.txt` | `docs/FOUNDATION_MODELS.md` |
| VGGT 3D reconstruction | `operators/vggt_reconstruct_py.py` | `requirements/vggt.txt` | `docs/FOUNDATION_MODELS.md` |
| 4D Gaussian Splatting | `operators/fourdgs_reconstruct_py.py` | `requirements/fourdgs.txt` | `docs/4D_GAUSSIAN_SPLATTING.md` |

## Why these are not built-in

The platform core provides:

- isolated Python sandbox execution (UDS control + POSIX `/dev/shm` zero-copy),
- generic `python.custom_op` / `python.sandbox_op` nodes with `operator`,
  `operator_dir`, `timeout_ms`, `max_inputs`, `state_key` and generic `params` JSON,
- custom operator registry (`/v1/custom-operators`) that bundles source into DAGs,
- Event v1, artifact serving, 3D viewer and generic video-artifact preview.

Anything model- or algorithm-specific (SAM/VGGT/4DGS parameter names, model
weights, torch/gsplat/onnxruntime dependencies, CUDA requirements, non-commercial
licenses) belongs in optional packs like this directory, not in the platform
runtime, node schema, core Python package or default CTest suite.

## How to use

1. Install the dependencies of the chosen example, e.g.:

   ```bash
   uv pip install --python /opt/framedag-python/bin/python \
     -r examples/foundation_models/requirements/fourdgs.txt
   ```

2. Register the operator source with the control plane (Studio → Pipeline Studio →
   Custom Python Operator, or `POST /v1/custom-operators`) so the control plane
   bundles it into deployed `python.custom_op` DAGs. For local runs/tests, point
   the node's `operator_dir` at `examples/foundation_models/operators` instead.

3. Put algorithm parameters under `params` on the `python.custom_op` node, e.g.:

   ```json
   {
     "operator": "fourdgs_reconstruct_py",
     "operator_dir": "examples/foundation_models/operators",
     "timeout_ms": 300000,
     "params": { "mode": "single_view", "video_path": "...", "iterations": 300 }
   }
   ```

4. Optional example tests are OFF by default and use the same generic
   `python.custom_op` path:

   ```bash
   cmake -S . -B build -G Ninja -DFRAMEDAG_ENABLE_FOUNDATION_EXAMPLES_TESTS=ON
   cmake --build build -j$(nproc)
   # External model tests are additionally gated at runtime:
   FRAMEDAG_ENABLE_RESEARCH_MODELS=1 \
     ctest --test-dir build -L examples --output-on-failure
   ```

   VGGT-1B weights are CC-BY-NC-4.0 (non-commercial). Enabling the VGGT test
   additionally requires `FRAMEDAG_ACCEPT_NONCOMMERCIAL_MODELS=1`, confirming
   non-commercial/research use only. Commercial builds/CI must leave both
   variables unset and exclude this directory from the release.

Model weights/datasets are not included here; download instructions and data
licenses are in the per-example docs, [`NOTICE.md`](NOTICE.md) and the
repository-level `LICENSES/` directory. Demo inputs can be regenerated or
verified with:
```bash
python examples/foundation_models/fourdgs/scripts/prepare_fourdgs_demo.py --download
python examples/foundation_models/fourdgs/scripts/prepare_fourdgs_demo.py --verify-only
```
