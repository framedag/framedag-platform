# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""FrameDAG Python Plugin SDK (typed frame views, @operator, Event v1 helpers)."""
from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Callable, Dict, List, Optional

import numpy as np


@dataclass
class InputView:
    """A named input view from one stream/port in a multi-input frame."""
    name: str
    stream_id: str
    frame_id: int
    timestamp_ns: int
    array: np.ndarray  # Zero-copy numpy view over POSIX /dev/shm slot
    annotations: Dict[str, Any]


@dataclass
class AudioView:
    """Decoded S16 interleaved PCM aligned to the primary frame (optional)."""
    pcm: np.ndarray  # shape (samples_per_channel, channels), dtype int16
    sample_rate: int = 48000
    channels: int = 2
    timestamp_ns: int = 0
    discontinuity: bool = False

    @property
    def samples_per_channel(self) -> int:
        return int(self.pcm.shape[0]) if self.pcm.ndim >= 1 else 0


@dataclass
class FrameView:
    frame_id: int
    array: np.ndarray  # Primary input (inputs[0]) zero-copy view over POSIX /dev/shm
    annotations: Dict[str, Any]
    stream_id: str = ""
    timestamp_ns: int = 0
    inputs: List[InputView] = field(default_factory=list)
    audio: Optional[AudioView] = None


OperatorFn = Callable[[FrameView, Dict[str, Any]], Dict[str, Any]]
_REGISTRY: Dict[str, OperatorFn] = {}

# Reserved annotations key consumed by the host: custom Python operators may
# return an image by using with_image(annotations, np_array, "BGR8").
OUTPUT_IMAGE_KEY = "__framedag_output_image__"


def with_image(
    annotations: Optional[Dict[str, Any]],
    image: np.ndarray,
    format: str = "BGR8",
) -> Dict[str, Any]:
    """Attach a processed image to an operator's annotations return value.

    The host copies ``image`` into the shared-memory output slot and strips
    this reserved key before persisting annotations. Supported formats are
    BGR8, RGB8 and GRAY8 (uint8 arrays with HxW or HxWx3 shape).
    """
    out = dict(annotations) if isinstance(annotations, dict) else {}
    out[OUTPUT_IMAGE_KEY] = {"data": image, "format": str(format).upper()}
    return out


def operator(name: str) -> Callable[[OperatorFn], OperatorFn]:
    def decorator(fn: OperatorFn) -> OperatorFn:
        _REGISTRY[name] = fn
        return fn

    return decorator


def get_operator(name: str) -> OperatorFn | None:
    return _REGISTRY.get(name)


def list_operators() -> list[str]:
    return sorted(_REGISTRY.keys())


def make_event(
    event_type: str,
    *,
    label: str = "",
    subject: str = "",
    confidence: float = 0.0,
    severity: str = "info",
    kind: str = "",
    category: str = "",
    payload: Optional[Dict[str, Any]] = None,
    artifacts: Optional[List[Dict[str, Any]]] = None,
    source: Optional[Dict[str, Any]] = None,
    object_count: int = 0,
    value: Optional[float] = None,
    unit: str = "",
    tags: Optional[List[str]] = None,
    group_key: str = "",
    notify: bool = True,
) -> Dict[str, Any]:
    """Build a canonical FrameDAG Event v1 envelope for annotations["events"]."""
    src = dict(source or {})
    ev: Dict[str, Any] = {
        "schemaVersion": "1.0",
        "eventType": event_type,
        "category": category or event_type.split(".", 1)[0],
        "kind": kind or event_type,
        "severity": severity,
        "label": label,
        "subject": subject or label,
        "confidence": float(confidence),
        "objectCount": int(object_count),
        "unit": unit,
        "notify": bool(notify),
        "source": src,
        "payload": payload or {},
        "artifacts": artifacts or [],
        "tags": tags or [],
    }
    if value is not None:
        ev["value"] = float(value)
    if group_key:
        ev["groupKey"] = group_key
    return ev


def emit_event(annotations: Dict[str, Any], event_type: str, **kwargs: Any) -> Dict[str, Any]:
    """Append a canonical event to annotations["events"] and return it."""
    events = annotations.get("events")
    if not isinstance(events, list):
        events = []
        annotations["events"] = events
    ev = make_event(event_type, **kwargs)
    events.append(ev)
    return ev
