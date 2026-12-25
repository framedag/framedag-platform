# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Edge-gradient defect detector implemented purely in NumPy (zero-copy SHM)."""
from __future__ import annotations

from typing import Any, Dict

import numpy as np

from framedag_sandbox.sdk import FrameView, operator


@operator("edge_defect_py")
def edge_defect_py(frame: FrameView, config: Dict[str, Any]) -> Dict[str, Any]:
    threshold = float(config.get("threshold", 45.0))
    min_region = int(config.get("min_region", 120))

    img = frame.array
    if img.ndim == 3:
        # BGR -> luminance
        gray = (
            0.114 * img[:, :, 0].astype(np.float32)
            + 0.587 * img[:, :, 1].astype(np.float32)
            + 0.299 * img[:, :, 2].astype(np.float32)
        )
    else:
        gray = img.astype(np.float32)

    gx = np.abs(np.diff(gray, axis=1, prepend=gray[:, :1]))
    gy = np.abs(np.diff(gray, axis=0, prepend=gray[:1, :]))
    mag = gx + gy
    mask = mag > threshold
    hot_count = int(mask.sum())

    ann = frame.annotations
    dets = ann.setdefault("detections", [])
    if hot_count >= min_region:
        ys, xs = np.nonzero(mask)
        x1, x2 = float(xs.min()), float(xs.max())
        y1, y2 = float(ys.min()), float(ys.max())
        score = min(0.99, round(hot_count / max(min_region * 8.0, 1.0), 3))
        dets.append(
            {
                "id": f"py_edge_{frame.frame_id}",
                "class_id": 1,
                "label": "py_edge_defect",
                "score": score,
                "bbox": [x1, y1, x2, y2],
                "track_id": -1,
                "hot_pixels": hot_count,
            }
        )
    return ann
