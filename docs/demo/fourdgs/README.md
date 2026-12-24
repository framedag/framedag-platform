# FrameDAG 4DGS Demo Assets

- `inputs/single_view_bouncingballs.mp4` + `..._cameras.json`: 16-frame monocular clip generated from the
  D-NeRF `bouncingballs` benchmark (ModelScope `Damo_XR_Lab/D_NeRF_Dataset`).
- `inputs/multi_view_rabbit_az{000,090,180,270}.mp4` + `..._meta.json`: 4 synchronized views copied from
  MV4DBench `rabbit_rigged` (`SnoopyFan/MV4DBench`, CC-BY-4.0).
- `configs/`: ready-to-run `python.sandbox_op` (`fourdgs_reconstruct_py`) configurations.
- `outputs/`: committed demo outputs (PLY/GLB, `framedag.4dgs.v1` JSON, cameras, preview MP4, contact sheet,
  event JSON) produced by `scripts/run_fourdgs_demo.py`.

Regenerate inputs/configs: `python scripts/prepare_fourdgs_demo.py` (requires the datasets under
`/opt/framedag-models/datasets/`). Regenerate outputs: `python scripts/run_fourdgs_demo.py`.
