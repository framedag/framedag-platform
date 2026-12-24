#!/usr/bin/env python3
"""Run the FrameDAG 4DGS demo configs end-to-end and copy outputs to docs.

Usage (from the repository root):
    /opt/framedag-python/bin/python scripts/run_fourdgs_demo.py

The script invokes the same Python sandbox operator function used by
``python.sandbox_op`` (``fourdgs_reconstruct_py``) for both configs:
``single_view_dnerf_bouncingballs.json`` and ``multi_view_mv4d_rabbit.json``.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
import time

import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SANDBOX = os.path.join(ROOT, "python_sandbox")
if SANDBOX not in sys.path:
    sys.path.insert(0, SANDBOX)

from framedag_sandbox.sdk import FrameView  # noqa: E402
from operators.fourdgs_reconstruct_py import fourdgs_reconstruct_py  # noqa: E402


def _resolve_config(cfg: dict) -> dict:
    resolved = dict(cfg)
    for key in ("video_path", "cameras_path", "output_dir", "init_ply"):
        if isinstance(resolved.get(key), str) and not os.path.isabs(resolved[key]):
            resolved[key] = os.path.abspath(os.path.join(os.getcwd(), resolved[key]))
    if isinstance(resolved.get("video_paths"), list):
        resolved["video_paths"] = [
            p if os.path.isabs(p) else os.path.abspath(os.path.join(os.getcwd(), p))
            for p in resolved["video_paths"]
        ]
    return resolved


def run_config(config_path: str, copy_to: str) -> None:
    cfg = _resolve_config(json.load(open(config_path, "r", encoding="utf-8")))
    out_dir = cfg["output_dir"]
    os.makedirs(out_dir, exist_ok=True)
    fv = FrameView(frame_id=0, array=np.zeros((8, 8, 3), dtype=np.uint8), annotations={})
    t0 = time.time()
    ann = fourdgs_reconstruct_py(fv, cfg)
    rec = ann.get("reconstruction", {})
    print(
        f"[{os.path.basename(config_path)}] mode={rec.get('mode')} "
        f"gaussians={rec.get('num_gaussians')} loss={rec.get('loss')} "
        f"elapsed_ms={rec.get('elapsed_ms')} wall={time.time() - t0:.2f}s"
    )
    prefix = cfg.get("output_prefix")
    os.makedirs(copy_to, exist_ok=True)
    for name in sorted(os.listdir(out_dir)):
        if prefix and name.startswith(prefix):
            shutil.copy2(os.path.join(out_dir, name), os.path.join(copy_to, name))
    # Also save the canonical event JSON for inspection.
    if ann.get("events"):
        ev_path = os.path.join(copy_to, f"{prefix}_event.json")
        json.dump(ann["events"][-1], open(ev_path, "w", encoding="utf-8"), indent=2)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--configs",
        default=os.path.join(ROOT, "docs/demo/fourdgs/configs"),
        help="Directory with demo config JSON files",
    )
    ap.add_argument(
        "--copy-to",
        default=os.path.join(ROOT, "docs/demo/fourdgs/outputs"),
    )
    args = ap.parse_args()
    configs = [
        "single_view_dnerf_bouncingballs.json",
        "multi_view_mv4d_rabbit.json",
    ]
    for name in configs:
        run_config(os.path.join(args.configs, name), args.copy_to)
    return 0


if __name__ == "__main__":
    sys.exit(main())
