# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Generic Python training runner for FrameDAG algorithm packs and custom scripts.

Drives both pack-declared multi-file training recipes (``recipeEntry`` in
``packDir``) and standalone single-file custom training algorithms
(``algorithmSourcePath``). Also executes optional post-training exporters to
produce deployment artifacts and preprocess contracts.

    python trainer.py --job-file <job_dir>/job.json

Recipe/algorithm entrypoint contract:

    def train(dataset, config, ctx):
        ...
        return {"metrics": {...}, "model": {...}}

Exporter entrypoint contract:

    def export(model, dataset, config, ctx):
        ...
        return {"path": "<inside output_dir>", "format": "onnx",
                "precision": "fp32", "preprocessContract": {...}}
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import signal
import sys
import time
import traceback
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple


class TrainingCancelled(RuntimeError):
    pass


def _write_json_atomic(path: Path, payload: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    os.replace(tmp, path)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _resolve_inside(base: Path, raw_path: str, label: str) -> Path:
    resolved_base = base.resolve()
    target = Path(raw_path)
    if not target.is_absolute():
        target = resolved_base / target
    target = target.resolve()
    try:
        target.relative_to(resolved_base)
    except ValueError as exc:
        raise RuntimeError(f"{label} escapes allowed directory: {raw_path}") from exc
    return target


def _parse_entry_spec(entry: str, default_fn: str) -> Tuple[str, str]:
    text = entry.strip()
    if ":" in text:
        file_part, fn_part = text.rsplit(":", 1)
        return file_part.strip(), fn_part.strip() or default_fn
    return text, default_fn


def _load_callable(path: Path, fn_name: str, module_prefix: str) -> Callable[..., Any]:
    if not path.is_file():
        raise RuntimeError(f"entrypoint source not found: {path}")
    module_name = f"{module_prefix}_{int(time.time() * 1_000_000)}"
    spec = importlib.util.spec_from_file_location(module_name, str(path))
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load entrypoint source: {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    spec.loader.exec_module(module)
    fn = getattr(module, fn_name, None)
    if not callable(fn):
        raise RuntimeError(f"{path.name} must define callable {fn_name}(...)")
    return fn


def _load_algorithm(path: Path) -> Callable[..., Any]:
    return _load_callable(path, "train", "framedag_training_algorithm")


def _ensure_pack_sys_path(pack_dir: Path) -> None:
    candidates = [pack_dir.resolve()]
    src_dir = (pack_dir / "src").resolve()
    if src_dir.is_dir():
        candidates.append(src_dir)
    for cand in reversed(candidates):
        s = str(cand)
        if s not in sys.path:
            sys.path.insert(0, s)


class TrainingContext:
    def __init__(self, job: Dict[str, Any], output_dir: Path):
        self.job = job
        self.output_dir = output_dir
        self.pack_dir = Path(job["packDir"]).resolve() if job.get("packDir") else None
        self.dataset = job.get("dataset", {})
        self.config = job.get("config", {})
        self.task = str(job.get("task") or self.dataset.get("task") or "classification")
        self.labels = list(self.dataset.get("labels", []))
        self.cancelled = False
        self.metrics: Dict[str, Any] = {}
        self.checkpoints: List[Dict[str, Any]] = []
        self.metrics_history_path = output_dir / "metrics.jsonl"
        self.checkpoints_path = output_dir / "checkpoints.json"
        self._state: Dict[str, Any] = {
            "status": "running",
            "epoch": 0,
            "totalEpochs": 0,
            "step": 0,
            "totalSteps": 0,
        }

    def path(self, name: str) -> str:
        target = Path(name)
        if not target.is_absolute():
            target = self.output_dir / target
        target.parent.mkdir(parents=True, exist_ok=True)
        return str(target)

    def log(self, message: Any) -> None:
        with (self.output_dir / "log.txt").open("a", encoding="utf-8") as handle:
            handle.write(str(message) + "\n")
            handle.flush()

    def load_dataset(self) -> Dict[str, Any]:
        """Return a normalized view of the frozen dataset snapshot."""
        return {
            "task": self.task,
            "labels": list(self.dataset.get("labels", [])),
            "samples": list(self.dataset.get("samples", [])),
            "metadata": dict(self.dataset.get("metadata", {}) or {}),
        }

    def _append_metrics_line(
        self,
        *,
        step: Optional[int],
        epoch: Optional[int],
        split: str,
        numeric_metrics: Dict[str, float],
    ) -> None:
        if not numeric_metrics:
            return
        record: Dict[str, Any] = {
            "ts": int(time.time() * 1000),
            "split": split,
            "metrics": numeric_metrics,
        }
        if step is not None:
            record["step"] = int(step)
        if epoch is not None:
            record["epoch"] = int(epoch)
        with self.metrics_history_path.open("a", encoding="utf-8") as handle:
            handle.write(json.dumps(record, ensure_ascii=False) + "\n")
            handle.flush()

    def log_metrics(
        self,
        *,
        step: Optional[int] = None,
        epoch: Optional[int] = None,
        split: str = "train",
        **kwargs: Any,
    ) -> None:
        numeric: Dict[str, float] = {}
        for key, value in kwargs.items():
            if isinstance(value, bool):
                continue
            if isinstance(value, (int, float)):
                fval = float(value)
                numeric[key] = fval
                self.metrics[key] = fval
                self._state[key] = fval
        if epoch is not None:
            self._state["epoch"] = int(epoch)
        if step is not None:
            self._state["step"] = int(step)
        self._state["status"] = "running"
        self._append_metrics_line(step=step, epoch=epoch, split=split, numeric_metrics=numeric)
        _write_json_atomic(self.output_dir / "progress.json", self._state)

    def report_progress(self, **kwargs: Any) -> None:
        mapping = {
            "total_epochs": "totalEpochs",
            "train_loss": "trainLoss",
            "val_loss": "valLoss",
            "val_accuracy": "valAccuracy",
            "total_steps": "totalSteps",
        }
        numeric_for_history: Dict[str, float] = {}
        for key, value in kwargs.items():
            if key == "metrics" and isinstance(value, dict):
                self.metrics.update(value)
                for mk, mv in value.items():
                    if not isinstance(mv, bool) and isinstance(mv, (int, float)):
                        numeric_for_history[mk] = float(mv)
                        self._state[mk] = mv
                continue
            mapped = mapping.get(key, key)
            self._state[mapped] = value
            if key not in mapping and key not in ("epoch", "step"):
                self.metrics[key] = value
            if key in ("train_loss", "val_loss", "val_accuracy") or (
                key not in mapping and key not in ("epoch", "step")
            ):
                if not isinstance(value, bool) and isinstance(value, (int, float)):
                    numeric_for_history[mapped] = float(value)
        self._state["status"] = "running"
        _write_json_atomic(self.output_dir / "progress.json", self._state)
        if numeric_for_history:
            ep = self._state.get("epoch")
            st = self._state.get("step")
            self._append_metrics_line(
                step=st if isinstance(st, int) and st > 0 else None,
                epoch=ep if isinstance(ep, int) and ep > 0 else None,
                split="train",
                numeric_metrics=numeric_for_history,
            )

    def save_checkpoint(
        self,
        path: str,
        *,
        step: int = 0,
        epoch: int = 0,
        metrics: Optional[Dict[str, Any]] = None,
        is_best: bool = False,
    ) -> Dict[str, Any]:
        ckpt_path = _resolve_inside(self.output_dir, path, "checkpoint path")
        if not ckpt_path.is_file():
            raise RuntimeError(f"checkpoint file does not exist: {ckpt_path}")
        if is_best:
            for existing in self.checkpoints:
                existing["isBest"] = False
        rec: Dict[str, Any] = {
            "path": str(ckpt_path),
            "name": ckpt_path.name,
            "step": int(step),
            "epoch": int(epoch),
            "sizeBytes": int(ckpt_path.stat().st_size),
            "sha256": _sha256_file(ckpt_path),
            "metrics": dict(metrics or {}),
            "isBest": bool(is_best),
            "createdAt": int(time.time() * 1000),
        }
        self.checkpoints.append(rec)
        _write_json_atomic(self.checkpoints_path, self.checkpoints)
        return rec


def _run_exporters(
    job: Dict[str, Any],
    model: Dict[str, Any],
    dataset: Dict[str, Any],
    ctx: TrainingContext,
    output_dir: Path,
) -> None:
    exporters = job.get("exporters") or []
    if not isinstance(exporters, list) or not exporters:
        return
    if ctx.pack_dir is None:
        return
    artifacts = model.setdefault("artifacts", [])
    if not isinstance(artifacts, list):
        artifacts = []
        model["artifacts"] = artifacts
    for exp in exporters:
        if not isinstance(exp, dict):
            continue
        exp_id = str(exp.get("id", "exporter"))
        entry = str(exp.get("entry", "")).strip()
        if not entry:
            continue
        rel_file, fn_name = _parse_entry_spec(entry, "export")
        entry_path = _resolve_inside(ctx.pack_dir, rel_file, f"exporter {exp_id} entry")
        ctx.log(f"running exporter {exp_id} ({entry})")
        export_fn = _load_callable(entry_path, fn_name, f"framedag_exporter_{exp_id}")
        exp_cfg = dict(job.get("config", {}) or {})
        if isinstance(exp.get("config"), dict):
            exp_cfg.update(exp["config"])
        out = export_fn(model, dataset, exp_cfg, ctx)
        if not isinstance(out, dict):
            raise RuntimeError(f"exporter {exp_id} must return a dict")
        raw_path = str(out.get("path") or out.get("modelPath") or "")
        if not raw_path:
            raise RuntimeError(f"exporter {exp_id} result missing path")
        art_path = _resolve_inside(output_dir, raw_path, f"exporter {exp_id} output")
        if not art_path.is_file():
            raise RuntimeError(f"exporter {exp_id} output does not exist: {art_path}")
        to_format = str(out.get("format") or exp.get("toFormat") or art_path.suffix.lstrip(".") or "bin")
        art_record = {
            "id": exp_id,
            "format": to_format,
            "path": str(art_path),
            "sha256": _sha256_file(art_path),
            "sizeBytes": int(art_path.stat().st_size),
            "precision": str(out.get("precision", model.get("precision", "fp32"))),
            "primary": False,
        }
        if out.get("metadata") and isinstance(out["metadata"], dict):
            art_record["metadata"] = out["metadata"]
        artifacts.append(art_record)
        contract = out.get("preprocessContract")
        if isinstance(contract, dict) and contract:
            merged = dict(model.get("preprocessContract") or {})
            merged.update(contract)
            model["preprocessContract"] = merged
        if out.get("preferred") or to_format == "onnx":
            model["exportedPrimary"] = {
                "id": exp_id,
                "format": to_format,
                "path": str(art_path),
            }
        if out.get("replacePrimary"):
            model["modelPath"] = str(art_path)
            model["format"] = to_format
        ctx.log(f"exporter {exp_id} produced {art_path.name} ({to_format})")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--job-file", required=True)
    args = parser.parse_args()

    job_path = Path(args.job_file).resolve()
    raw_job = json.loads(job_path.read_text(encoding="utf-8"))
    output_dir = Path(raw_job.get("outputDir", "")).resolve()
    result_path = output_dir / "result.json"
    progress_path = output_dir / "progress.json"
    log_path = output_dir / "log.txt"
    output_dir.mkdir(parents=True, exist_ok=True)

    def on_signal(_signum, _frame):
        raise TrainingCancelled("cancelled")

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)

    try:
        job = json.loads(job_path.read_text(encoding="utf-8"))
        job["outputDir"] = str(output_dir)
        ctx = TrainingContext(job, output_dir)
        label = job.get("recipeId") or job.get("algorithmId") or job.get("packId") or ""
        ctx.log(f"starting training job {job.get('jobId', '')} ({label}, task={ctx.task})")
        _write_json_atomic(progress_path, ctx._state)

        recipe_entry = str(job.get("recipeEntry", "") or "").strip()
        if ctx.pack_dir is not None and ctx.pack_dir.is_dir():
            _ensure_pack_sys_path(ctx.pack_dir)

        if recipe_entry:
            if ctx.pack_dir is None:
                raise RuntimeError("recipeEntry requires packDir in job.json")
            rel_file, fn_name = _parse_entry_spec(recipe_entry, "train")
            source_path = _resolve_inside(ctx.pack_dir, rel_file, "recipeEntry")
            train_fn = _load_callable(source_path, fn_name, "framedag_pack_recipe")
        else:
            source_path = Path(job.get("algorithmSourcePath") or (output_dir / "algorithm.py"))
            if not source_path.is_absolute():
                source_path = output_dir / source_path
            train_fn = _load_algorithm(source_path)

        dataset = job.get("dataset", {})
        config = job.get("config", {})
        result = train_fn(dataset, config, ctx)
        if not isinstance(result, dict):
            raise RuntimeError("train() must return a dict with metrics and model metadata")

        metrics = dict(ctx.metrics)
        if isinstance(result.get("metrics"), dict):
            metrics.update(result["metrics"])
        model = dict(result.get("model") or {})
        labels = model.get("labels")
        if labels is None:
            labels = dataset.get("labels", [])

        model_path = model.get("modelPath") or model.get("path") or ""
        if model_path:
            mp = _resolve_inside(output_dir, str(model_path), "modelPath")
            if not mp.is_file():
                raise RuntimeError(f"modelPath does not exist: {mp}")
            model["modelPath"] = str(mp)
        else:
            raise RuntimeError("model.modelPath is required to register a model artifact")

        default_runtime = "python_algorithm" if job.get("algorithmId") else (
            str(job.get("trainerRuntime") or "python_pack")
        )
        default_framework = str(job.get("framework") or "python")
        model.setdefault("name", job.get("modelName", job.get("name", "trained-model")))
        model.setdefault("task", ctx.task)
        model.setdefault("runtime", default_runtime)
        model.setdefault("framework", default_framework)
        model.setdefault("labels", labels)
        if "numClasses" not in model and labels:
            model["numClasses"] = len(labels)
        if "inputSize" not in model and ("input_size" in config or "inputSize" in config):
            model["inputSize"] = int(config.get("input_size", config.get("inputSize", 32)))
        model.setdefault("device", str(config.get("device", "cpu")))
        model.setdefault("precision", str(config.get("precision", "fp32")))
        model.setdefault(
            "architecture",
            str(job.get("recipeId") or job.get("algorithmId") or default_runtime),
        )
        if job.get("packId"):
            model.setdefault("packId", str(job["packId"]))
        if job.get("recipeId"):
            model.setdefault("recipeId", str(job["recipeId"]))

        mp = Path(model["modelPath"])
        primary_format = str(model.get("format") or mp.suffix.lstrip(".") or "bin")
        model["format"] = primary_format
        if not isinstance(model.get("artifacts"), list) or not model["artifacts"]:
            model["artifacts"] = [
                {
                    "id": "primary",
                    "format": primary_format,
                    "path": str(mp),
                    "sha256": _sha256_file(mp),
                    "sizeBytes": int(mp.stat().st_size),
                    "precision": str(model.get("precision", "fp32")),
                    "primary": True,
                }
            ]

        _run_exporters(job, model, dataset, ctx, output_dir)

        if isinstance(result.get("checkpoints"), list) and not ctx.checkpoints:
            ctx.checkpoints = list(result["checkpoints"])

        payload = {
            "ok": True,
            "metrics": metrics,
            "model": model,
            "checkpoints": ctx.checkpoints,
        }
        _write_json_atomic(result_path, payload)
        ctx._state["status"] = "succeeded"
        ctx._state.update(
            {k: v for k, v in metrics.items() if not isinstance(v, bool) and isinstance(v, (int, float))}
        )
        _write_json_atomic(progress_path, ctx._state)
        ctx.log("training finished")
        return 0
    except TrainingCancelled:
        payload = {"ok": False, "error": "cancelled", "cancelled": True}
        _write_json_atomic(result_path, payload)
        _write_json_atomic(progress_path, {"status": "cancelled"})
        try:
            with log_path.open("a", encoding="utf-8") as handle:
                handle.write("CANCELLED\n")
        except OSError:
            pass
        return 3
    except Exception as exc:  # noqa: BLE001
        message = str(exc) or exc.__class__.__name__
        payload = {"ok": False, "error": message}
        _write_json_atomic(result_path, payload)
        _write_json_atomic(progress_path, {"status": "failed", "error": message})
        try:
            with log_path.open("a", encoding="utf-8") as handle:
                handle.write(f"FAILED: {message}\n")
                handle.write(traceback.format_exc())
        except OSError:
            pass
        print(message, file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
