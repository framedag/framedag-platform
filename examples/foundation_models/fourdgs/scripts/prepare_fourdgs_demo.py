#!/usr/bin/env python3
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Prepare frame clips and camera files for the FrameDAG 4DGS demos.

Sources (both are public benchmark datasets used by dynamic 3DGS / 4DGS papers):

* Single-view: D-NeRF ``bouncingballs`` (monocular 800x800 RGB frames +
  ``transforms_train.json``).  Downloadable from ModelScope
  ``Damo_XR_Lab/D_NeRF_Dataset`` (``data.zip``, Apache-2.0 per dataset metadata).
* Multi-view: MV4DBench ``rabbit_rigged`` (4 synchronized 1024x1024 videos +
  ``meta.json`` with 8 camera matrices).  Downloadable from
  ``https://huggingface.co/datasets/SnoopyFan/MV4DBench`` (CC-BY-4.0,
  attribution: MV4DBench / SnoopyFan).

The single-view clip is generated from 16 evenly spaced frames of the D-NeRF
training sequence with matching ``framedag.cameras.v1`` poses/times.  The
multi-view clips and ``meta.json`` are copied verbatim.

Use ``--download`` to fetch the datasets when --dnerf-root/--mv4d-root are not
present locally, and ``--verify-only`` to verify the committed demo input
checksums in ``inputs/SHA256SUMS``. See ``../NOTICE.md`` and ``LICENSES/`` for
licenses and attribution.

The generated configs are external ``python.custom_op`` node configs: the
algorithm parameters live under ``params`` and the operator source is installed
from ``examples/foundation_models/operators`` (via the custom operator registry
or an explicit ``operator_dir``).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import sys
import urllib.request
import zipfile

DNERF_DEFAULT_URL = (
    "https://www.modelscope.cn/datasets/Damo_XR_Lab/D_NeRF_Dataset/resolve/master/data.zip"
)
MV4D_REPO_ID = "SnoopyFan/MV4DBench"


def prepare_single_view(dnerf_root: str, out_dir: str) -> None:
    import cv2
    import numpy as np

    transforms_path = os.path.join(dnerf_root, "transforms_train.json")
    if not os.path.isfile(transforms_path):
        raise FileNotFoundError(transforms_path)
    trans = json.load(open(transforms_path, "r", encoding="utf-8"))
    frames = trans.get("frames", [])
    if not frames:
        raise RuntimeError("D-NeRF transforms_train.json has no frames")
    T = 16
    idxs = np.linspace(0, len(frames) - 1, T).round().astype(int)
    son = os.path.join(out_dir, "single_view_bouncingballs.mp4")
    vw = cv2.VideoWriter(son, cv2.VideoWriter_fourcc(*"mp4v"), 12.0, (256, 256))
    S = np.diag([1.0, -1.0, -1.0, 1.0])
    extr, times = [], []
    first_hw = None
    for i in idxs:
        fr = frames[int(i)]
        img_path = os.path.join(dnerf_root, str(fr["file_path"]) + ".png")
        im = cv2.imread(img_path)
        if im is None:
            raise FileNotFoundError(img_path)
        if first_hw is None:
            first_hw = (int(im.shape[0]), int(im.shape[1]))
        vw.write(cv2.resize(im, (256, 256), interpolation=cv2.INTER_AREA))
        M = np.asarray(fr["transform_matrix"], dtype=np.float64)
        w2c = np.linalg.inv(M @ S)
        extr.append(w2c[:3, :].tolist())
        times.append(float(fr.get("time", i / max(1, len(frames) - 1))))
    vw.release()
    H, W = first_hw
    fov = float(trans["camera_angle_x"])
    f = 0.5 * W / np.tan(fov / 2.0)
    K = [[f, 0.0, W / 2.0], [0.0, f, H / 2.0], [0.0, 0.0, 1.0]]
    cameras = {
        "schema": "framedag.cameras.v1",
        "coordinateSystem": "opencv-world-to-camera",
        "frameIds": idxs.tolist(),
        "extrinsics": extr,
        "intrinsics": [K for _ in range(T)],
        "imageSize": [H, W],
        "convention": "pinhole",
        "times": times,
    }
    json.dump(
        cameras,
        open(os.path.join(out_dir, "single_view_bouncingballs_cameras.json"), "w", encoding="utf-8"),
        indent=2,
    )
    print(f"single-view clip: {son} ({T} frames)")


def prepare_multi_view(mv4d_root: str, out_dir: str) -> None:
    meta_src = os.path.join(mv4d_root, "rabbit_meta.json")
    if not os.path.isfile(meta_src):
        meta_src = os.path.join(mv4d_root, "meta.json")
    if not os.path.isfile(meta_src):
        raise FileNotFoundError(meta_src)
    shutil.copy2(meta_src, os.path.join(out_dir, "multi_view_rabbit_meta.json"))
    for az in ("000", "090", "180", "270"):
        src = os.path.join(mv4d_root, f"rabbit_az{az}.mp4")
        if not os.path.isfile(src):
            src = os.path.join(mv4d_root, f"view_az{az}.mp4")
        if not os.path.isfile(src):
            raise FileNotFoundError(f"missing MV4D rabbit video az{az}")
        shutil.copy2(src, os.path.join(out_dir, f"multi_view_rabbit_az{az}.mp4"))
    print(f"multi-view clips copied to {out_dir}")


def _find_file(root: str, predicate) -> str | None:
    for d, _, fs in os.walk(root):
        for f in fs:
            if predicate(os.path.join(d, f)):
                return os.path.join(d, f)
    return None


def download_dnerf(cache_dir: str, url: str = DNERF_DEFAULT_URL) -> str:
    """Download and extract the D-NeRF dataset (Apache-2.0 per ModelScope)."""
    os.makedirs(cache_dir, exist_ok=True)
    archive = os.path.join(cache_dir, "d_nerf_data.zip")
    if not os.path.isfile(archive):
        print(f"[download] D-NeRF dataset -> {archive}")
        urllib.request.urlretrieve(url, archive)
    extract_dir = os.path.join(cache_dir, "d_nerf_extracted")
    if not os.path.isdir(extract_dir) or not os.listdir(extract_dir):
        print(f"[download] extracting {archive} -> {extract_dir}")
        os.makedirs(extract_dir, exist_ok=True)
        with zipfile.ZipFile(archive) as zf:
            zf.extractall(extract_dir)
    target = _find_file(
        extract_dir,
        lambda p: p.endswith("bouncingballs/transforms_train.json")
        or p.endswith("transforms_train.json") and "bouncingballs" in p,
    )
    if not target:
        target = _find_file(extract_dir, lambda p: p.endswith("transforms_train.json"))
    if not target:
        raise RuntimeError(f"D-NeRF transforms_train.json not found under {extract_dir}")
    return os.path.dirname(target)


def download_mv4d(cache_dir: str) -> str:
    """Download MV4DBench via huggingface_hub (CC-BY-4.0, attribute SnoopyFan)."""
    try:
        from huggingface_hub import snapshot_download
    except Exception as exc:  # pragma: no cover - optional dependency
        raise SystemExit(
            "MV4DBench download needs huggingface_hub (pip install huggingface_hub) "
            "or a local --mv4d-root containing rabbit_meta.json/meta.json and "
            f"rabbit_az*.mp4; upstream: https://huggingface.co/datasets/{MV4D_REPO_ID} ({exc})"
        ) from exc
    os.makedirs(cache_dir, exist_ok=True)
    print(f"[download] MV4DBench {MV4D_REPO_ID} -> {cache_dir}")
    try:
        snapshot = snapshot_download(
            repo_id=MV4D_REPO_ID,
            repo_type="dataset",
            cache_dir=cache_dir,
            allow_patterns=["*rabbit*", "*meta*"],
        )
    except Exception as exc:
        raise SystemExit(
            f"Failed to download MV4DBench ({MV4D_REPO_ID}); run with a local "
            f"--mv4d-root instead. Error: {exc}"
        ) from exc
    video = _find_file(
        snapshot,
        lambda p: os.path.basename(p) in ("rabbit_az000.mp4", "view_az000.mp4"),
    )
    if not video:
        # Broader fallback if the dataset uses a nested archive layout.
        video = _find_file(snapshot, lambda p: p.endswith("az000.mp4"))
        if not video:
            raise SystemExit(
                f"MV4DBench rabbit videos not found in snapshot {snapshot}; "
                "extract rabbit_rigged locally and pass --mv4d-root"
            )
    root = os.path.dirname(video)
    meta = None
    for candidate in ("rabbit_meta.json", "meta.json"):
        if os.path.isfile(os.path.join(root, candidate)):
            meta = os.path.join(root, candidate)
            break
    if not meta:
        meta = _find_file(snapshot, lambda p: os.path.basename(p) in ("rabbit_meta.json", "meta.json"))
        if meta:
            print(f"[download] WARNING: MV4DBench meta found at {meta}, not next to videos")
    if not meta:
        raise SystemExit(
            f"MV4DBench rabbit meta.json not found in snapshot {snapshot}; "
            "pass a local --mv4d-root containing both meta.json and rabbit_az*.mp4"
        )
    return root


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def verify_inputs(inputs_dir: str) -> bool:
    manifest = os.path.join(inputs_dir, "SHA256SUMS")
    if not os.path.isfile(manifest):
        print(f"[verify] missing manifest: {manifest}")
        return False
    ok = True
    for line in open(manifest, "r", encoding="utf-8"):
        line = line.strip()
        if not line:
            continue
        expected, name = line.split(None, 1)
        path = os.path.join(inputs_dir, name.strip())
        actual = sha256_file(path) if os.path.isfile(path) else "<missing>"
        if actual != expected:
            ok = False
            print(f"[verify] MISMATCH {name}: expected {expected}, got {actual}")
    print(f"[verify] {'OK' if ok else 'FAILED'} for {manifest}")
    return ok


def write_configs(config_dir: str, inputs_dir: str) -> None:
    single = {
        "operator": "fourdgs_reconstruct_py",
        "timeout_ms": 300000,
        "params": {
            "mode": "single_view",
            "video_path": os.path.join(inputs_dir, "single_view_bouncingballs.mp4"),
            "cameras_path": os.path.join(inputs_dir, "single_view_bouncingballs_cameras.json"),
            "temporal_frames": 16,
            "train_size": 128,
            "iterations": 300,
            "num_gaussians": 4000,
            "init_mode": "auto",
            "scene_bounds": [[-1.3, -1.3, -0.05], [1.3, 1.3, 1.25]],
            "floor_fraction": 0.55,
            "background": "black",
            "preview_size": 256,
            "preview_fps": 16,
            "preview_seconds": 3.0,
            "export_keyframes": 16,
            "output_prefix": "fourdgs_demo_single_view",
            "output_dir": "/tmp/framedag_4dgs_demo_output",
        },
    }
    multi = {
        "operator": "fourdgs_reconstruct_py",
        "timeout_ms": 300000,
        "params": {
            "mode": "multi_view",
            "video_paths": [
                os.path.join(inputs_dir, "multi_view_rabbit_az000.mp4"),
                os.path.join(inputs_dir, "multi_view_rabbit_az090.mp4"),
                os.path.join(inputs_dir, "multi_view_rabbit_az180.mp4"),
                os.path.join(inputs_dir, "multi_view_rabbit_az270.mp4"),
            ],
            "view_names": ["az000", "az090", "az180", "az270"],
            "cameras_path": os.path.join(inputs_dir, "multi_view_rabbit_meta.json"),
            "focal_px": 1120.0,
            "focal_ref_width": 1024,
            "temporal_frames": 11,
            "train_size": 128,
            "iterations": 300,
            "num_gaussians": 4000,
            "init_mode": "auto",
            "background": "white",
            "preview_size": 256,
            "preview_fps": 16,
            "preview_seconds": 4.0,
            "preview_time_cycles": 2.0,
            "export_keyframes": 16,
            "output_prefix": "fourdgs_demo_multi_view",
            "output_dir": "/tmp/framedag_4dgs_demo_output",
        },
    }
    json.dump(single, open(os.path.join(config_dir, "single_view_dnerf_bouncingballs.json"), "w", encoding="utf-8"), indent=2)
    json.dump(multi, open(os.path.join(config_dir, "multi_view_mv4d_rabbit.json"), "w", encoding="utf-8"), indent=2)
    print(f"configs written to {config_dir}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dnerf-root", default="/opt/framedag-models/datasets/dnerf/data/bouncingballs")
    ap.add_argument("--mv4d-root", default="/opt/framedag-models/datasets/mv4d/rabbit")
    ap.add_argument("--download", action="store_true", help="download datasets when local roots are missing")
    ap.add_argument("--cache-dir", default="/opt/framedag-models/datasets/download_cache")
    ap.add_argument("--dnerf-url", default=DNERF_DEFAULT_URL)
    ap.add_argument("--verify-only", action="store_true", help="verify inputs/SHA256SUMS and exit")
    ap.add_argument(
        "--out-dir",
        default="examples/foundation_models/fourdgs/demo/inputs",
    )
    ap.add_argument(
        "--config-dir",
        default="examples/foundation_models/fourdgs/demo/configs",
    )
    args = ap.parse_args()

    if args.verify_only:
        return 0 if verify_inputs(args.out_dir) else 1

    dnerf_root = args.dnerf_root
    if not os.path.isfile(os.path.join(dnerf_root, "transforms_train.json")):
        if args.download:
            dnerf_root = download_dnerf(args.cache_dir, args.dnerf_url)
        else:
            raise FileNotFoundError(
                f"{dnerf_root}/transforms_train.json not found; pass --download or --dnerf-root"
            )
    mv4d_root = args.mv4d_root
    if not (os.path.isfile(os.path.join(mv4d_root, "meta.json"))
            or os.path.isfile(os.path.join(mv4d_root, "rabbit_meta.json"))):
        if args.download:
            mv4d_root = download_mv4d(args.cache_dir)
        else:
            raise FileNotFoundError(
                f"{mv4d_root}/meta.json not found; pass --download or --mv4d-root"
            )

    os.makedirs(args.out_dir, exist_ok=True)
    os.makedirs(args.config_dir, exist_ok=True)
    prepare_single_view(dnerf_root, args.out_dir)
    prepare_multi_view(mv4d_root, args.out_dir)
    # Paths in the committed configs are relative to the repository root.
    inputs_rel = os.path.relpath(os.path.abspath(args.out_dir), os.getcwd())
    write_configs(args.config_dir, inputs_rel)
    return 0


if __name__ == "__main__":
    sys.exit(main())
