#!/usr/bin/env python3
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Prepare frame clips and camera files for the FrameDAG 4DGS demos.

Sources (both are public benchmark datasets used by dynamic 3DGS / 4DGS papers):

* Single-view: D-NeRF ``bouncingballs`` (monocular 800x800 RGB frames +
  ``transforms_train.json``).  Downloadable from ModelScope
  ``Damo_XR_Lab/D_NeRF_Dataset`` (``data.zip``).
* Multi-view: MV4DBench ``rabbit_rigged`` (4 synchronized 1024x1024 videos +
  ``meta.json`` with 8 camera matrices).  Downloadable from
  ``https://huggingface.co/datasets/SnoopyFan/MV4DBench``.

The single-view clip is generated from 16 evenly spaced frames of the D-NeRF
training sequence with matching ``framedag.cameras.v1`` poses/times.  The
multi-view clips and ``meta.json`` are copied verbatim.

The generated configs are external ``python.custom_op`` node configs: the
algorithm parameters live under ``params`` and the operator source is installed
from ``examples/foundation_models/operators`` (via the custom operator registry
or an explicit ``operator_dir``).
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import sys

import cv2
import numpy as np


def prepare_single_view(dnerf_root: str, out_dir: str) -> None:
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
    ap.add_argument(
        "--out-dir",
        default="examples/foundation_models/fourdgs/demo/inputs",
    )
    ap.add_argument(
        "--config-dir",
        default="examples/foundation_models/fourdgs/demo/configs",
    )
    args = ap.parse_args()
    os.makedirs(args.out_dir, exist_ok=True)
    os.makedirs(args.config_dir, exist_ok=True)
    prepare_single_view(args.dnerf_root, args.out_dir)
    prepare_multi_view(args.mv4d_root, args.out_dir)
    # Paths in the committed configs are relative to the repository root.
    inputs_rel = os.path.relpath(os.path.abspath(args.out_dir), os.getcwd())
    write_configs(args.config_dir, inputs_rel)
    return 0


if __name__ == "__main__":
    sys.exit(main())
