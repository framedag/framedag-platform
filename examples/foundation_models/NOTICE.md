# Foundation Model Examples — Licenses, Provenance and Notices

This directory contains **external examples** integrating third-party models
and public datasets. They are not part of the `framedag-platform` core
Apache-2.0 license. Each model, checkpoint, reference implementation and
dataset remains under its own upstream license; this file records provenance
and redistribution constraints.

## SAM / SlimSAM

- FrameDAG operator: `examples/foundation_models/operators/sam_segment_py.py`
  (FrameDAG, Apache-2.0; ONNX Runtime execution only).
- Tested model: `Xenova/slimsam-77-uniform` ONNX
  (`https://huggingface.co/Xenova/slimsam-77-uniform`), derived from
  Segment Anything (SAM) / SlimSAM.
- License: SAM code/weights are published under Apache-2.0 by Meta; SlimSAM
  code is from the SlimSAM project and the converted ONNX model is distributed
  by `Xenova`. Verify the model card and upstream repository license for the
  exact artifacts used, especially for commercial redistribution.
- Model files are **not** included in this repository; users download them
  (`FOUNDATION_MODELS.md`).

## VGGT-1B

- FrameDAG operator: `examples/foundation_models/operators/vggt_reconstruct_py.py`
  (FrameDAG, Apache-2.0).
- Checkpoint: `facebook/VGGT-1B` (`model.safetensors`), downloaded from Hugging
  Face or ModelScope.
- Checkpoint license: **CC-BY-NC-4.0 (non-commercial)**. Commercial use
  requires a commercial-use checkpoint/terms from the upstream authors; do not
  bundle this checkpoint with commercial products or services.
- Reference Python package: `https://github.com/facebookresearch/vggt`. The
  upstream repository updated its license in July 2025 to permit commercial use
  (excluding military applications); pin and review the exact commit's LICENSE
  before distribution. The reference package is cloned at runtime by the user
  and is **not** vendored here.
- Model weights are **not** included in this repository.
- Warning: ensure deployments that use VGGT respect CC-BY-NC-4.0 and any
  upstream use restrictions.

## 4DGS demo data and outputs

`examples/foundation_models/fourdgs/demo/` contains small demo clips and
derived outputs:

- **MV4DBench** `rabbit_rigged` (4 synchronized views, 11 frames):
  - Source: `SnoopyFan/MV4DBench` (`https://github.com/SnoopyFan/MV4DBench`)
  - License: **CC-BY-4.0**. Attribution required: MV4DBench / SnoopyFan.
  - Demo files: `demo/inputs/multi_view_rabbit_az{000,090,180,270}.mp4`,
    `demo/inputs/multi_view_rabbit_meta.json`.
- **D-NeRF** `bouncingballs` (16-frame monocular clip):
  - Source dataset: ModelScope `Damo_XR_Lab/D_NeRF_Dataset`
    (`https://www.modelscope.cn/datasets/Damo_XR_Lab/D_NeRF_Dataset`), which
    declares **Apache License 2.0** in its dataset metadata.
  - Original work: *D-NeRF: Neural Radiance Fields for Dynamic Scenes*
    (Pumarola et al., CVPR 2021). Retain attribution to D-NeRF and the
    ModelScope dataset page; include the Apache-2.0 license text when
    redistributing this clip.
  - Demo files: `demo/inputs/single_view_bouncingballs.mp4`,
    `demo/inputs/single_view_bouncingballs_cameras.json`.
- **Derived outputs** (`demo/outputs/*`, including contact sheets containing GT
  frames, preview MP4s, PLY/GLB/4DGS JSON): generated from the datasets above
  and remain subject to the corresponding dataset licenses and attribution
  requirements.
- Demo scripts/operators (`prepare_fourdgs_demo.py`, `run_fourdgs_demo.py`,
  `fourdgs_reconstruct_py.py`): FrameDAG, Apache-2.0.
- If redistributing this repository, include a CC-BY-4.0 attribution notice
  for MV4DBench and the D-NeRF/ModelScope attribution above.

## Python runtime dependencies used by these examples (not vendored)

| Package | License | Notes |
| --- | --- | --- |
| numpy | BSD-3-Clause | |
| Pillow | HPND | |
| onnxruntime | MIT | |
| torch / torchvision | BSD-3-Clause | |
| safetensors | Apache-2.0 | |
| einops | MIT | |
| huggingface_hub | Apache-2.0 | |
| gsplat | Apache-2.0 | CUDA rasterizer |
| opencv-python-headless | Apache-2.0 | |
| imageio | BSD-2-Clause | |
| imageio-ffmpeg | BSD-2-Clause | Its bundled FFmpeg binary may be GPL; review before redistribution |
| plyfile | MIT | |

These packages are installed by users and are not shipped in this repository.
Pin/verify exact versions and include license texts for any bundled runtime.
