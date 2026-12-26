# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Pure-stdlib training data structures and result helpers for algorithm packs."""
from __future__ import annotations

from dataclasses import asdict, dataclass, field
from typing import Any, Dict, List, Optional


@dataclass
class PreprocessContract:
    """Normalization and resize contract shared between training and inference."""

    color_space: str = "RGB"
    resize_mode: str = "letterbox"
    input_size: List[int] = field(default_factory=lambda: [640, 640])
    scale: float = 1.0 / 255.0
    mean: List[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    std: List[float] = field(default_factory=lambda: [1.0, 1.0, 1.0])

    def to_dict(self) -> Dict[str, Any]:
        return {
            "colorSpace": self.color_space,
            "resizeMode": self.resize_mode,
            "inputSize": list(self.input_size),
            "normalize": {
                "scale": float(self.scale),
                "mean": list(self.mean),
                "std": list(self.std),
            },
        }


@dataclass
class ExportArtifact:
    """A single deployable model artifact produced by training or an exporter."""

    id: str
    format: str
    path: str
    precision: str = "fp32"
    primary: bool = False
    sha256: str = ""
    size_bytes: int = 0
    metadata: Dict[str, Any] = field(default_factory=dict)

    def to_dict(self) -> Dict[str, Any]:
        out: Dict[str, Any] = {
            "id": self.id,
            "format": self.format,
            "path": self.path,
            "precision": self.precision,
            "primary": self.primary,
        }
        if self.sha256:
            out["sha256"] = self.sha256
        if self.size_bytes:
            out["sizeBytes"] = int(self.size_bytes)
        if self.metadata:
            out["metadata"] = dict(self.metadata)
        return out


@dataclass
class DatasetSample:
    """Normalized sample record from a frozen dataset version manifest."""

    id: str
    image_path: str
    split: str = "train"
    label: str = ""
    label_index: int = -1
    width: int = 0
    height: int = 0
    annotations: List[Dict[str, Any]] = field(default_factory=list)

    @classmethod
    def from_dict(cls, raw: Dict[str, Any]) -> "DatasetSample":
        return cls(
            id=str(raw.get("id", "")),
            image_path=str(raw.get("imagePath") or raw.get("image_path") or ""),
            split=str(raw.get("split", "train")),
            label=str(raw.get("label", "")) if raw.get("label") is not None else "",
            label_index=int(raw.get("labelIndex", -1)) if raw.get("labelIndex") is not None else -1,
            width=int(raw.get("width", 0) or 0),
            height=int(raw.get("height", 0) or 0),
            annotations=list(raw.get("annotations") or []),
        )

    def to_dict(self) -> Dict[str, Any]:
        return asdict(self)


@dataclass
class DatasetView:
    """Task-agnostic view over a dataset version payload passed to recipes."""

    task: str
    labels: List[str]
    samples: List[DatasetSample]
    metadata: Dict[str, Any] = field(default_factory=dict)

    @classmethod
    def from_dict(cls, raw: Dict[str, Any]) -> "DatasetView":
        samples = [
            DatasetSample.from_dict(s) for s in (raw.get("samples") or []) if isinstance(s, dict)
        ]
        return cls(
            task=str(raw.get("task", "classification")),
            labels=[str(l) for l in (raw.get("labels") or [])],
            samples=samples,
            metadata=dict(raw.get("metadata") or {}),
        )

    def split(self, name: str) -> List[DatasetSample]:
        return [s for s in self.samples if s.split == name]


def build_model_result(
    model_path: str,
    *,
    task: str,
    labels: Optional[List[str]] = None,
    metrics: Optional[Dict[str, Any]] = None,
    format: str = "",
    device: str = "cpu",
    precision: str = "fp32",
    input_size: Optional[int] = None,
    input_shapes: Optional[List[List[int]]] = None,
    output_shapes: Optional[List[List[int]]] = None,
    preprocess_contract: Optional[PreprocessContract | Dict[str, Any]] = None,
    artifacts: Optional[List[ExportArtifact | Dict[str, Any]]] = None,
    extra: Optional[Dict[str, Any]] = None,
) -> Dict[str, Any]:
    """Construct the canonical dict returned by a training recipe entrypoint."""
    model: Dict[str, Any] = {
        "modelPath": str(model_path),
        "task": task,
        "device": device,
        "precision": precision,
    }
    if labels is not None:
        model["labels"] = list(labels)
    if format:
        model["format"] = format
    if input_size is not None:
        model["inputSize"] = int(input_size)
    if input_shapes is not None:
        model["inputShapes"] = input_shapes
    if output_shapes is not None:
        model["outputShapes"] = output_shapes
    if preprocess_contract is not None:
        model["preprocessContract"] = (
            preprocess_contract.to_dict()
            if isinstance(preprocess_contract, PreprocessContract)
            else dict(preprocess_contract)
        )
    if artifacts is not None:
        model["artifacts"] = [
            a.to_dict() if isinstance(a, ExportArtifact) else dict(a) for a in artifacts
        ]
    if extra:
        model.update(extra)
    return {"metrics": dict(metrics or {}), "model": model}
