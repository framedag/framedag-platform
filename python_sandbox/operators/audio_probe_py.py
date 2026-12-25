# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""Audio sidecar probe operator (reads FrameView.audio PCM)."""
from __future__ import annotations

import math
from typing import Any, Dict

from framedag_sandbox.sdk import emit_event, operator


@operator("audio_probe_py")
def audio_probe_py(frame, config: Dict[str, Any]) -> Dict[str, Any]:
    annotations = frame.annotations if isinstance(frame.annotations, dict) else {}
    audio = getattr(frame, "audio", None)
    if audio is None:
        annotations["audio_probe"] = {"has_audio": False}
        return annotations
    pcm = audio.pcm
    if pcm.size == 0:
        annotations["audio_probe"] = {"has_audio": True, "samples_per_channel": 0}
        return annotations
    samples = pcm.astype("float64") / 32768.0
    rms = float(math.sqrt(float((samples * samples).mean())))
    peak = float(abs(samples).max())
    result = {
        "has_audio": True,
        "sample_rate": int(audio.sample_rate),
        "channels": int(audio.channels),
        "samples_per_channel": int(audio.samples_per_channel),
        "rms": round(rms, 6),
        "peak": round(peak, 6),
        "timestamp_ns": int(getattr(audio, "timestamp_ns", 0) or 0),
        "discontinuity": bool(getattr(audio, "discontinuity", False)),
    }
    annotations["audio_probe"] = result
    emit_event(
        annotations,
        "algorithm.audio_energy",
        label=str(config.get("label", "audio_probe")),
        subject=str(config.get("label", "audio_probe")),
        confidence=1.0,
        severity="info",
        value=rms,
        unit="rms",
        tags=["audio", "probe"],
        source={
            "runtime": "python",
            "backend": "python_sandbox",
            "operatorType": "audio_probe_py",
        },
        group_key="audio_probe:" + str(getattr(frame, "stream_id", "") or "frame"),
        payload=result,
    )
    return annotations
