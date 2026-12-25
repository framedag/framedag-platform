# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Generic Python training algorithm runner (framedag-trainer-v1 compatible).

The control plane snapshots a user-supplied Python algorithm to the training
job directory (`algorithm.py`) and launches this runner as an external process:

    python trainer.py --job-file <job_dir>/job.json

The algorithm module must define:

    def train(dataset, config, ctx):
        ...
        return {"metrics": {...}, "model": {...}}

`dataset` is the frozen dataset version payload (`labels`, `samples`).
`config` is the user's training form values.
`ctx` provides:
  - ctx.output_dir / ctx.path(name)
  - ctx.report_progress(epoch=..., total_epochs=..., train_loss=..., ...)
  - ctx.log(message)
  - ctx.metrics (dict updated via report_progress)
  - ctx.cancelled (bool checked periodically)

The returned `model` dict should describe the trained artifact:
  {"modelPath": "<path inside output_dir>", "labels": [...], "inputSize": 32,
   "device": "cpu", "precision": "fp32", ...}
"""
from __future__ import annotations

import argparse
import importlib.util
import json
import os
import signal
import sys
import time
import traceback
from pathlib import Path
from typing import Any, Dict


class TrainingCancelled(RuntimeError):
    pass


def _write_json_atomic(path: Path, payload: Dict[str, Any]) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    os.replace(tmp, path)


def _load_algorithm(path: Path):
    if not path.is_file():
        raise RuntimeError(f"algorithm source not found: {path}")
    module_name = "framedag_training_algorithm_" + str(int(time.time() * 1000))
    spec = importlib.util.spec_from_file_location(module_name, str(path))
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load algorithm source: {path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[module_name] = module
    spec.loader.exec_module(module)
    train_fn = getattr(module, "train", None)
    if not callable(train_fn):
        raise RuntimeError("algorithm source must define callable train(dataset, config, ctx)")
    return train_fn


class TrainingContext:
    def __init__(self, job: Dict[str, Any], output_dir: Path):
        self.job = job
        self.output_dir = output_dir
        self.dataset = job.get("dataset", {})
        self.config = job.get("config", {})
        self.labels = list(self.dataset.get("labels", []))
        self.cancelled = False
        self.metrics: Dict[str, Any] = {}
        self._state: Dict[str, Any] = {
            "status": "running",
            "epoch": 0,
            "totalEpochs": 0,
            "trainLoss": 0.0,
            "valLoss": 0.0,
            "valAccuracy": 0.0,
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

    def report_progress(self, **kwargs: Any) -> None:
        mapping = {
            "total_epochs": "totalEpochs",
            "train_loss": "trainLoss",
            "val_loss": "valLoss",
            "val_accuracy": "valAccuracy",
            "total_steps": "totalSteps",
        }
        for key, value in kwargs.items():
            if key == "metrics" and isinstance(value, dict):
                self.metrics.update(value)
                continue
            self._state[mapping.get(key, key)] = value
            if key not in mapping and key not in ("epoch", "step"):
                self.metrics[key] = value
        self._state["status"] = "running"
        self._state.update(self.metrics)
        _write_json_atomic(self.output_dir / "progress.json", self._state)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--job-file", required=True)
    args = parser.parse_args()

    job_path = Path(args.job_file).resolve()
    output_dir = Path(json.loads(job_path.read_text(encoding="utf-8")).get("outputDir", "")).resolve()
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
        source_path = Path(job.get("algorithmSourcePath") or (output_dir / "algorithm.py"))
        if not source_path.is_absolute():
            source_path = output_dir / source_path
        ctx = TrainingContext(job, output_dir)
        ctx.log(f"starting algorithm job {job.get('jobId', '')} ({job.get('algorithmId', '')})")
        _write_json_atomic(progress_path, ctx._state)
        train_fn = _load_algorithm(source_path)
        result = train_fn(job.get("dataset", {}), job.get("config", {}), ctx)
        if not isinstance(result, dict):
            raise RuntimeError("train() must return a dict with metrics and model metadata")

        metrics = dict(ctx.metrics)
        if isinstance(result.get("metrics"), dict):
            metrics.update(result["metrics"])
        model = dict(result.get("model") or {})
        labels = model.get("labels") or job.get("dataset", {}).get("labels", [])
        config = job.get("config", {})
        model_path = model.get("modelPath") or model.get("path") or ""
        if model_path:
            mp = Path(model_path)
            if not mp.is_absolute():
                mp = output_dir / mp
            mp = mp.resolve()
            if not str(mp).startswith(str(output_dir)):
                raise RuntimeError("modelPath must be inside the job output directory")
            if not mp.is_file():
                raise RuntimeError(f"modelPath does not exist: {mp}")
            model["modelPath"] = str(mp)
        else:
            raise RuntimeError("model.modelPath is required to register a model artifact")

        model.setdefault("name", job.get("modelName", job.get("name", "trained-model")))
        model.setdefault("task", "classification")
        model.setdefault("runtime", "python_algorithm")
        model.setdefault("framework", "python")
        model.setdefault("labels", labels)
        model.setdefault("numClasses", len(labels))
        model.setdefault("inputSize", int(config.get("input_size", config.get("inputSize", 32))))
        model.setdefault("device", str(config.get("device", "cpu")))
        model.setdefault("precision", str(config.get("precision", "fp32")))
        model.setdefault("architecture", str(job.get("algorithmId", "python_algorithm")))

        payload = {"ok": True, "metrics": metrics, "model": model}
        _write_json_atomic(result_path, payload)
        ctx._state["status"] = "succeeded"
        ctx._state["epoch"] = ctx._state.get("epoch", 0)
        ctx._state.update({k: v for k, v in metrics.items() if isinstance(v, (int, float))})
        _write_json_atomic(progress_path, ctx._state)
        ctx.log("training finished")
        return 0
    except TrainingCancelled as exc:
        payload = {"ok": False, "error": "cancelled", "cancelled": True}
        _write_json_atomic(result_path, payload)
        _write_json_atomic(progress_path, {"status": "cancelled"})
        try:
            log_path.open("a", encoding="utf-8").write("CANCELLED\n")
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
