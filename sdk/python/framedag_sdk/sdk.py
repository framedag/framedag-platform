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
ModelRef = str

_REGISTRY: Dict[str, Any] = {}
_DESCRIPTORS: Dict[str, Dict[str, Any]] = {}

# Reserved annotations key consumed by the host: custom Python operators may
# return an image by using with_image(annotations, np_array, "BGR8").
OUTPUT_IMAGE_KEY = "__framedag_output_image__"


def _normalize_param_type(raw_type: str, has_options: bool = False) -> str:
    t = str(raw_type or "String").strip()
    tl = t.lower()
    if tl in ("modelref", "model", "model_ref"):
        return "ModelRef"
    if has_options or tl in ("enum", "select"):
        return "Enum"
    if tl in ("int", "integer"):
        return "Int"
    if tl in ("float", "double", "number"):
        return "Float"
    if tl in ("bool", "boolean"):
        return "Bool"
    if tl in ("json", "object", "dict", "list", "array"):
        return "Json"
    return "String"


def _coerce_param_value(param_type: str, value: Any) -> Any:
    if value is None:
        return None
    norm = _normalize_param_type(param_type)
    if norm == "Int":
        return int(value)
    if norm == "Float":
        return float(value)
    if norm == "Bool":
        if isinstance(value, bool):
            return value
        if isinstance(value, str):
            return value.strip().lower() in ("1", "true", "yes", "on")
        return bool(value)
    if norm in ("String", "ModelRef", "Enum"):
        return str(value)
    return value


@dataclass
class Param:
    """Declarative parameter definition for BaseOperator subclasses."""

    type: str = "String"
    default: Any = None
    label: str = ""
    description: str = ""
    required: bool = False
    min: Optional[float] = None
    max: Optional[float] = None
    step: Optional[float] = None
    options: Optional[List[str]] = None
    hot_patch: bool = False
    task: str = ""
    pack_id: str = ""
    widget: str = ""
    group: str = "basic"

    def to_port_spec(self, name: str) -> Dict[str, Any]:
        norm = _normalize_param_type(self.type, has_options=bool(self.options))
        ui: Dict[str, Any] = {"group": self.group or "basic"}
        value_schema: Dict[str, Any] = {}
        port_type = norm

        if norm == "ModelRef":
            port_type = "String"
            ui["widget"] = self.widget or "model_select"
            if self.task:
                ui["task"] = self.task
            if self.pack_id:
                ui["packId"] = self.pack_id
        elif norm == "Enum":
            port_type = "Enum"
            if self.options:
                value_schema["enum"] = [str(o) for o in self.options]
            if self.widget:
                ui["widget"] = self.widget
        elif norm in ("Int", "Float"):
            if self.min is not None:
                value_schema["minimum"] = self.min
            if self.max is not None:
                value_schema["maximum"] = self.max
            if self.step is not None:
                ui["step"] = self.step
            if self.widget:
                ui["widget"] = self.widget
        else:
            if self.widget:
                ui["widget"] = self.widget

        if self.hot_patch:
            ui["hotPatch"] = True
        if self.description:
            ui["description"] = self.description

        spec: Dict[str, Any] = {
            "name": name,
            "type": port_type,
            "label": self.label or name,
            "required": bool(self.required),
            "literal": True,
        }
        if self.default is not None:
            spec["defaultValue"] = self.default
        if value_schema:
            spec["valueSchema"] = value_schema
        if ui:
            spec["ui"] = ui
        return spec


@dataclass
class OperatorContext:
    """Lifecycle context passed to BaseOperator.setup() and on_param_update()."""

    operator_id: str
    config: Dict[str, Any] = field(default_factory=dict)
    pack_dir: str = ""
    model_id: str = ""
    model_path: str = ""
    model_labels: List[str] = field(default_factory=list)
    preprocess_contract: Dict[str, Any] = field(default_factory=dict)
    model_artifacts: List[Dict[str, Any]] = field(default_factory=list)
    model_task: str = ""

    def artifact_path(self, fmt: str = "") -> str:
        if fmt:
            for art in self.model_artifacts:
                if isinstance(art, dict) and str(art.get("format", "")) == fmt:
                    p = str(art.get("path", "") or "")
                    if p:
                        return p
        return self.model_path

    @classmethod
    def from_config(cls, operator_id: str, config: Dict[str, Any]) -> "OperatorContext":
        merged = dict(config or {})
        nested = merged.get("params")
        if isinstance(nested, dict):
            for k, v in nested.items():
                if k not in merged:
                    merged[k] = v
        labels = merged.get("model_labels") or merged.get("labels") or []
        if not isinstance(labels, list):
            labels = []
        contract = merged.get("preprocess_contract") or merged.get("preprocessContract") or {}
        if not isinstance(contract, dict):
            contract = {}
        artifacts = merged.get("model_artifacts") or merged.get("artifacts") or []
        if not isinstance(artifacts, list):
            artifacts = []
        return cls(
            operator_id=operator_id,
            config=merged,
            pack_dir=str(merged.get("pack_dir", "") or ""),
            model_id=str(merged.get("model_id", "") or merged.get("model", "") or ""),
            model_path=str(merged.get("model_path", "") or ""),
            model_labels=[str(l) for l in labels],
            preprocess_contract=dict(contract),
            model_artifacts=[dict(a) for a in artifacts if isinstance(a, dict)],
            model_task=str(merged.get("model_task", "") or ""),
        )


class BaseOperator:
    """Object-oriented base class for stateful FrameDAG Python operators."""

    operator_id: str = ""
    display_name: str = ""
    category: str = "ai_infer"
    description: str = ""
    task: str = ""
    inputs: Optional[List[Dict[str, Any]]] = None
    outputs: Optional[List[Dict[str, Any]]] = None

    def __init__(self) -> None:
        for name, spec in self.param_specs().items():
            setattr(self, name, spec.default)

    @classmethod
    def param_specs(cls) -> Dict[str, Param]:
        specs: Dict[str, Param] = {}
        for base in reversed(cls.__mro__):
            for attr_name, attr_val in base.__dict__.items():
                if isinstance(attr_val, Param):
                    specs[attr_name] = attr_val
        return specs

    @classmethod
    def describe(cls, operator_id: Optional[str] = None) -> Dict[str, Any]:
        op_id = operator_id or cls.operator_id or cls.__name__
        data_inputs = (
            [dict(p) for p in cls.inputs]
            if cls.inputs
            else [{"name": "frame", "type": "Frame", "label": "Frame", "required": True}]
        )
        param_ports = [spec.to_port_spec(name) for name, spec in cls.param_specs().items()]
        data_outputs = (
            [dict(p) for p in cls.outputs]
            if cls.outputs
            else [{"name": "frame", "type": "Frame", "label": "Frame"}]
        )
        return {
            "typeId": op_id,
            "displayName": cls.display_name or op_id,
            "category": cls.category or "ai_infer",
            "runtime": "python",
            "description": cls.description or "",
            "task": cls.task or "",
            "inputPorts": data_inputs + param_ports,
            "outputPorts": data_outputs,
        }

    def apply_params(self, config: Dict[str, Any]) -> Dict[str, Any]:
        merged = dict(config or {})
        nested = merged.get("params")
        if isinstance(nested, dict):
            for k, v in nested.items():
                if k not in merged:
                    merged[k] = v
        changed: Dict[str, Any] = {}
        for name, spec in self.param_specs().items():
            if name in merged and merged[name] is not None:
                new_val = _coerce_param_value(spec.type, merged[name])
            else:
                new_val = spec.default
            old_val = getattr(self, name, None)
            if old_val != new_val:
                setattr(self, name, new_val)
                changed[name] = new_val
            elif not hasattr(self, name):
                setattr(self, name, new_val)
        return changed

    def setup(self, ctx: OperatorContext) -> None:
        """Called once on initialization or when non-hot-patch params/model change."""

    def on_param_update(self, changed: Dict[str, Any], ctx: OperatorContext) -> None:
        """Called when only hot_patch=True parameters change."""

    def process(self, frame: FrameView) -> Dict[str, Any]:
        raise NotImplementedError("BaseOperator subclasses must implement process(frame)")

    def teardown(self) -> None:
        """Called when the operator instance is replaced or the sandbox exits."""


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


def operator(
    name: str,
    *,
    display_name: str = "",
    category: str = "",
    description: str = "",
    task: str = "",
) -> Callable[[Any], Any]:
    def decorator(target: Any) -> Any:
        if isinstance(target, type) and issubclass(target, BaseOperator):
            target.operator_id = name
            if display_name:
                target.display_name = display_name
            if category:
                target.category = category
            if description:
                target.description = description
            if task:
                target.task = task
            _REGISTRY[name] = target
            _DESCRIPTORS[name] = target.describe(name)
        else:
            _REGISTRY[name] = target
            _DESCRIPTORS[name] = {
                "typeId": name,
                "displayName": display_name or name,
                "category": category or "image.custom",
                "runtime": "python",
                "description": description or (getattr(target, "__doc__", "") or "").strip(),
                "task": task or "",
                "inputPorts": [
                    {"name": "frame", "type": "Frame", "label": "Frame", "required": True}
                ],
                "outputPorts": [{"name": "frame", "type": "Frame", "label": "Frame"}],
            }
        return target

    return decorator


def get_operator(name: str) -> Any:
    return _REGISTRY.get(name)


def list_operators() -> list[str]:
    return sorted(_REGISTRY.keys())


def get_operator_descriptor(name: str) -> Optional[Dict[str, Any]]:
    desc = _DESCRIPTORS.get(name)
    return dict(desc) if desc is not None else None


def list_operator_descriptors() -> List[Dict[str, Any]]:
    return [dict(_DESCRIPTORS[k]) for k in sorted(_DESCRIPTORS.keys())]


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
