"""VisionFlow Python Operator Sandbox SDK."""
from __future__ import annotations

from dataclasses import dataclass
from typing import Any, Callable, Dict

import numpy as np


@dataclass
class FrameView:
    frame_id: int
    array: np.ndarray  # Zero-copy numpy view over POSIX /dev/shm
    annotations: Dict[str, Any]


OperatorFn = Callable[[FrameView, Dict[str, Any]], Dict[str, Any]]
_REGISTRY: Dict[str, OperatorFn] = {}


def operator(name: str) -> Callable[[OperatorFn], OperatorFn]:
    def decorator(fn: OperatorFn) -> OperatorFn:
        _REGISTRY[name] = fn
        return fn

    return decorator


def get_operator(name: str) -> OperatorFn | None:
    return _REGISTRY.get(name)


def list_operators() -> list[str]:
    return sorted(_REGISTRY.keys())
