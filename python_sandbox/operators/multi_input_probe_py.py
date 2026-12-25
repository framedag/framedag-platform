# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Diagnostic multi-input probe operator for StreamHub multi-stream sync."""
from __future__ import annotations

from typing import Any, Dict

from framedag_sandbox.sdk import emit_event, operator


@operator("multi_input_probe_py")
def multi_input_probe_py(frame, config: Dict[str, Any]) -> Dict[str, Any]:
    annotations = frame.annotations if isinstance(frame.annotations, dict) else {}
    inputs = getattr(frame, "inputs", None) or []
    views = []
    for idx, iv in enumerate(inputs):
        arr = iv.array
        if arr.ndim == 3:
            channels = int(arr.shape[2])
            means = [round(float(arr[:, :, c].mean()), 3) for c in range(channels)]
            height = int(arr.shape[0])
            width = int(arr.shape[1])
        else:
            channels = 1
            means = [round(float(arr.mean()), 3)]
            height = int(arr.shape[0])
            width = int(arr.shape[1])
        step_y = max(1, height // 8)
        step_x = max(1, width // 8)
        checksum = int(arr[::step_y, ::step_x].sum())
        views.append(
            {
                "name": str(getattr(iv, "name", "") or f"input{idx}"),
                "stream_id": str(getattr(iv, "stream_id", "") or ""),
                "frame_id": int(getattr(iv, "frame_id", 0)),
                "timestamp_ns": int(getattr(iv, "timestamp_ns", 0) or 0),
                "width": width,
                "height": height,
                "channels": channels,
                "mean_bgr": means,
                "checksum": checksum,
            }
        )

    result = {
        "input_count": len(views),
        "mode": "multi_input" if len(views) > 1 else "single",
        "inputs": views,
    }
    annotations["multi_input_probe"] = result
    emit_event(
        annotations,
        "algorithm.multi_input",
        label=str(config.get("label", "multi_input_probe")),
        subject=str(config.get("label", "multi_input_probe")),
        confidence=1.0,
        severity="info",
        object_count=len(views),
        value=float(len(views)),
        unit="inputs",
        tags=["multi_input", "probe"],
        source={
            "runtime": "python",
            "backend": "python_sandbox",
            "operatorType": "multi_input_probe_py",
        },
        group_key="multi_input_probe:" + str(getattr(frame, "stream_id", "") or "frame"),
        payload=result,
    )
    return annotations
