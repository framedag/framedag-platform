# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Example user-defined Python image algorithm node for FrameDAG.

Drop .py files like this into a directory and configure a `python.custom_op`
node with ``operator_dir`` pointing at that directory and ``operator`` set to
the registered name. The operator receives the current BGR8/GRAY8 frame and
may return annotations, a processed image via with_image(), or both.
"""
from __future__ import annotations

from typing import Any, Dict

import numpy as np

from framedag_sandbox.sdk import FrameView, operator, with_image


@operator("custom_example_py")
def custom_example_py(frame: FrameView, config: Dict[str, Any]) -> Dict[str, Any]:
    """Simple per-channel gain + notes annotation example."""
    gain = float(config.get("gain", 1.2))
    img = np.asarray(frame.array)
    out = np.clip(img.astype(np.float32) * gain, 0, 255).astype(np.uint8)
    ann = dict(frame.annotations)
    ann["custom_example"] = {
        "operator": "custom_example_py",
        "gain": gain,
        "width": int(out.shape[1]),
        "height": int(out.shape[0]),
    }
    fmt = "GRAY8" if out.ndim == 2 else "BGR8"
    return with_image(ann, out, fmt)
