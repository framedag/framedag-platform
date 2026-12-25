# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Color anomaly detector implemented purely in NumPy (zero-copy SHM)."""
from __future__ import annotations

from typing import Any, Dict

import numpy as np

from framedag_sandbox.sdk import FrameView, operator


@operator("color_anomaly_py")
def color_anomaly_py(frame: FrameView, config: Dict[str, Any]) -> Dict[str, Any]:
    threshold = float(config.get("threshold", 60.0))
    min_region = int(config.get("min_region", 100))

    img = frame.array
    ann = frame.annotations
    if img.ndim != 3 or img.shape[2] < 3:
        return ann

    # Detect strong red-dominant anomaly regions in BGR input
    b = img[:, :, 0].astype(np.float32)
    g = img[:, :, 1].astype(np.float32)
    r = img[:, :, 2].astype(np.float32)
    redness = r - 0.5 * (g + b)
    mask = redness > threshold
    hot_count = int(mask.sum())

    if hot_count >= min_region:
        ys, xs = np.nonzero(mask)
        dets = ann.setdefault("detections", [])
        dets.append(
            {
                "id": f"py_color_{frame.frame_id}",
                "class_id": 2,
                "label": "py_color_anomaly",
                "score": min(0.99, round(hot_count / max(min_region * 6.0, 1.0), 3)),
                "bbox": [float(xs.min()), float(ys.min()), float(xs.max()), float(ys.max())],
                "track_id": -1,
                "hot_pixels": hot_count,
            }
        )
    return ann
