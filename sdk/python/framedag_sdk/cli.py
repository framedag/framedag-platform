# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""FrameDAG developer CLI for algorithm packs and local training."""
from __future__ import annotations

import argparse
import base64
import json
import os
import re
import subprocess
import sys
import tempfile
import urllib.error
import urllib.request
import zipfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

PACK_ID_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{1,63}$")
SEMVER_RE = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+(?:[-+][0-9A-Za-z.-]+)?$")
ALLOWED_SCHEMAS = {"framedag.pack", "framedag.pack.v1"}
FORBIDDEN_WEIGHT_SUFFIXES = {".safetensors", ".pt", ".pth", ".ckpt", ".onnx", ".gguf"}
EXCLUDE_DIRS = {".git", "__pycache__", "build", ".venv", "node_modules", ".pytest_cache"}


def _find_platform_paths() -> Tuple[Optional[Path], Optional[Path]]:
    # sdk/python/framedag_sdk/cli.py -> parents[3] is framedag-platform root
    repo_root = Path(__file__).resolve().parents[3]
    sdk_dir = repo_root / "sdk" / "python"
    sandbox_dir = repo_root / "python_sandbox"
    return (sdk_dir if sdk_dir.is_dir() else None, sandbox_dir if sandbox_dir.is_dir() else None)


def _safe_rel(pack_dir: Path, rel: str) -> Path:
    p = Path(rel)
    if p.is_absolute():
        raise ValueError(f"path must be relative: {rel}")
    full = (pack_dir.resolve() / p).resolve()
    full.relative_to(pack_dir.resolve())
    return full


def validate_pack_dir(pack_dir: Path) -> Tuple[List[str], Dict[str, Any]]:
    errors: List[str] = []
    manifest_path = pack_dir / "framedag-pack.json"
    if not manifest_path.is_file():
        return [f"missing framedag-pack.json in {pack_dir}"], {}
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except Exception as exc:  # noqa: BLE001
        return [f"invalid manifest JSON: {exc}"], {}
    if not isinstance(manifest, dict):
        return ["manifest must be a JSON object"], {}

    if manifest.get("schema") not in ALLOWED_SCHEMAS:
        errors.append(f"schema must be one of {sorted(ALLOWED_SCHEMAS)}")
    for key in ("id", "name", "version", "description", "license"):
        if not isinstance(manifest.get(key), str) or not manifest[key].strip():
            errors.append(f"missing required field '{key}'")
    pid = manifest.get("id", "")
    if isinstance(pid, str) and pid and not PACK_ID_RE.match(pid):
        errors.append(f"invalid pack id: {pid}")
    ver = manifest.get("version", "")
    if isinstance(ver, str) and ver and not SEMVER_RE.match(ver):
        errors.append(f"invalid semantic version: {ver}")

    def check_entry(raw_entry: str, label: str) -> None:
        file_part = raw_entry.split(":", 1)[0].strip()
        try:
            target = _safe_rel(pack_dir, file_part)
            if not target.is_file():
                errors.append(f"{label}: referenced file does not exist: {file_part}")
        except Exception:  # noqa: BLE001
            errors.append(f"{label}: invalid or escaping path: {file_part}")

    for rec in manifest.get("recipes") or []:
        if not isinstance(rec, dict):
            errors.append("recipes entries must be objects")
            continue
        if rec.get("entry"):
            check_entry(str(rec["entry"]), f"recipe:{rec.get('id', '?')}")
        elif not rec.get("binary"):
            errors.append(f"recipe:{rec.get('id', '?')} requires 'entry' or 'binary'")

    for exp in manifest.get("exporters") or []:
        if isinstance(exp, dict) and exp.get("entry"):
            check_entry(str(exp["entry"]), f"exporter:{exp.get('id', '?')}")

    for op in manifest.get("operators") or []:
        if isinstance(op, dict) and op.get("entry"):
            check_entry(str(op["entry"]), f"operator:{op.get('id', '?')}")

    for tpl in manifest.get("templates") or []:
        if isinstance(tpl, dict) and tpl.get("path"):
            check_entry(str(tpl["path"]), f"template:{tpl.get('id', '?')}")

    rt_py = ((manifest.get("runtimeEnv") or {}).get("python") or {})
    req = rt_py.get("requirements") or ((manifest.get("python") or {}).get("requirements") or "")
    if req:
        check_entry(str(req), "requirements")

    for p in sorted(pack_dir.rglob("*")):
        if not p.is_file():
            continue
        if any(part in EXCLUDE_DIRS for part in p.parts):
            continue
        if p.suffix.lower() in FORBIDDEN_WEIGHT_SUFFIXES:
            errors.append(f"forbidden model weight file in pack: {p.relative_to(pack_dir)}")

    return errors, manifest


def _scaffold_pack(target_dir: Path, name: str, task: str) -> None:
    slug = re.sub(r"[^a-z0-9._-]+", "-", name.lower()).strip("-._") or "custom-pack"
    if not slug[0].isalnum():
        slug = "p-" + slug
    pack_id = f"custom.{slug}" if "." not in slug else slug
    recipe_id = f"{slug.replace('-', '_').replace('.', '_')}_recipe"
    op_id = f"{slug.replace('-', '_').replace('.', '_')}_py"

    (target_dir / "src").mkdir(parents=True, exist_ok=True)
    primary_metric = (
        {"key": "val_mAP50", "label": "Val mAP@0.5", "direction": "max"}
        if task == "detection"
        else {"key": "valAccuracy", "label": "Val Accuracy", "direction": "max"}
    )
    metric_specs = (
        [
            {"key": "train_loss", "label": "Train Loss", "group": "loss"},
            {"key": "val_mAP50", "label": "Val mAP@0.5", "group": "score"},
        ]
        if task == "detection"
        else [
            {"key": "trainLoss", "label": "Train Loss", "group": "loss"},
            {"key": "valAccuracy", "label": "Val Accuracy", "group": "score"},
        ]
    )
    manifest = {
        "schema": "framedag.pack",
        "id": pack_id,
        "name": name,
        "version": "0.1.0",
        "description": f"Custom FrameDAG {task} algorithm pack.",
        "license": "Apache-2.0",
        "requires": {
            "framedag": ">=0.1.0",
            "sdk": "framedag-sdk>=0.1.0",
            "python": ">=3.10",
        },
        "runtimeEnv": {
            "python": {
                "version": ">=3.10",
                "requirements": "requirements.txt",
                "systemSitePackages": True,
            }
        },
        "recipes": [
            {
                "id": recipe_id,
                "name": f"{name} ({task})",
                "description": f"Starter {task} training recipe.",
                "task": task,
                "datasetFormats": ["yolo", "coco"] if task == "detection" else ["folder"],
                "entry": "src/train.py:train",
                "runtime": "python_pack",
                "framework": "python",
                "primaryMetric": primary_metric,
                "metricSpecs": metric_specs,
                "configSchema": [
                    {"key": "epochs", "label": "Epochs", "type": "int", "default": 5, "min": 1, "max": 500, "group": "basic"},
                    {"key": "input_size", "label": "Input Size", "type": "int", "default": 320 if task == "detection" else 64, "min": 16, "max": 2048, "group": "basic"},
                    {"key": "learning_rate", "label": "Learning Rate", "type": "float", "default": 0.001, "min": 0.000001, "max": 1.0, "step": 0.0005, "group": "advanced"},
                    {"key": "seed", "label": "Random Seed", "type": "int", "default": 42, "min": 0, "group": "advanced"},
                ],
                "exporters": ["export_bundle"],
            }
        ],
        "exporters": [
            {
                "id": "export_bundle",
                "name": "Export Deployment Bundle",
                "fromFormat": "json",
                "toFormat": "bundle",
                "entry": "src/export.py:export",
                "emitsContract": True,
            }
        ],
        "operators": [
            {
                "id": op_id,
                "entry": "src/operator.py",
                "name": name,
                "description": f"Inference operator for {name}.",
                "task": task,
                "capabilities": ["single_frame", task],
            }
        ],
    }
    (target_dir / "framedag-pack.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )
    (target_dir / "requirements.txt").write_text(
        "# Declare Python dependencies installed by uv for this pack.\n", encoding="utf-8"
    )
    (target_dir / "src" / "train.py").write_text(
        f'''# SPDX-License-Identifier: Apache-2.0
"""Starter training recipe for {pack_id}."""
import json


def train(dataset, config, ctx):
    epochs = int(config.get("epochs", 5))
    labels = list(dataset.get("labels", []))
    samples = list(dataset.get("samples", []))
    for epoch in range(1, epochs + 1):
        loss = round(1.0 / (epoch + 0.5), 4)
        score = round(min(0.99, epoch / float(epochs + 1)), 4)
        if ctx.task == "detection":
            ctx.log_metrics(epoch=epoch, totalEpochs=epochs, train_loss=loss, val_mAP50=score)
        else:
            ctx.log_metrics(epoch=epoch, totalEpochs=epochs, trainLoss=loss, valAccuracy=score)
        ctx.log(f"epoch {{epoch}}/{{epochs}} loss={{loss}} score={{score}}")

    out_path = ctx.path("model.json")
    with open(out_path, "w", encoding="utf-8") as handle:
        json.dump({{"task": ctx.task, "labels": labels, "sampleCount": len(samples)}}, handle, indent=2)

    ctx.save_checkpoint(out_path, epoch=epochs, metrics=dict(ctx.metrics), is_best=True)
    return {{
        "metrics": dict(ctx.metrics),
        "model": {{
            "modelPath": out_path,
            "format": "json",
            "task": ctx.task,
            "labels": labels,
            "inputSize": int(config.get("input_size", 64)),
        }},
    }}
''',
        encoding="utf-8",
    )
    (target_dir / "src" / "export.py").write_text(
        '''# SPDX-License-Identifier: Apache-2.0
"""Starter post-training exporter."""
import json
from pathlib import Path


def export(model, dataset, config, ctx):
    size = int(config.get("input_size", model.get("inputSize", 64)))
    bundle_path = Path(ctx.path("exported_bundle.json"))
    payload = {
        "task": model.get("task"),
        "labels": model.get("labels", []),
        "sourceModel": Path(model["modelPath"]).name,
    }
    bundle_path.write_text(json.dumps(payload, indent=2), encoding="utf-8")
    return {
        "path": str(bundle_path),
        "format": "bundle",
        "precision": str(model.get("precision", "fp32")),
        "preprocessContract": {
            "colorSpace": "RGB",
            "resizeMode": "letterbox",
            "inputSize": [size, size],
            "normalize": {"scale": 1.0 / 255.0, "mean": [0.0, 0.0, 0.0], "std": [1.0, 1.0, 1.0]},
        },
    }
''',
        encoding="utf-8",
    )
    (target_dir / "src" / "operator.py").write_text(
        f'''# SPDX-License-Identifier: Apache-2.0
"""Starter inference operator for {pack_id}."""
from framedag_sdk import BaseOperator, FrameView, ModelRef, OperatorContext, Param, operator, with_image


@operator("{op_id}", display_name="{name} Inference", category="ai_infer", task="{task}")
class {op_id.title().replace("_", "")}Op(BaseOperator):
    model_id: ModelRef = Param(type="ModelRef", task="{task}", pack_id="{pack_id}", label="Model", required=False)
    conf: float = Param(type="Float", default=0.35, min=0.05, max=0.95, step=0.05, label="Confidence", hot_patch=True)

    def setup(self, ctx: OperatorContext) -> None:
        self.model_path = ctx.artifact_path("bundle") or ctx.model_path
        self.labels = list(ctx.model_labels)

    def process(self, frame: FrameView):
        ann = dict(frame.annotations)
        ann["pack_operator"] = "{op_id}"
        ann["model_path"] = self.model_path
        return with_image(ann, frame.array, "BGR8")
''',
        encoding="utf-8",
    )
    (target_dir / "README.md").write_text(
        f"# {name}\n\nPack ID: `{pack_id}`\nTask: `{task}`\n", encoding="utf-8"
    )


def _cmd_pack_init(args: argparse.Namespace) -> int:
    target = Path(args.dir).resolve() / args.name
    if target.exists() and any(target.iterdir()):
        print(f"error: target directory is not empty: {target}", file=sys.stderr)
        return 1
    _scaffold_pack(target, args.name, args.task)
    print(f"created pack at {target}")
    return 0


def _cmd_pack_validate(args: argparse.Namespace) -> int:
    pack_dir = Path(args.pack_dir).resolve()
    errors, manifest = validate_pack_dir(pack_dir)
    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    print(f"OK: {manifest['id']}@{manifest['version']} ({pack_dir})")
    return 0


def _cmd_pack_push(args: argparse.Namespace) -> int:
    pack_dir = Path(args.pack_dir).resolve()
    errors, manifest = validate_pack_dir(pack_dir)
    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    with tempfile.TemporaryDirectory(prefix="framedag_pack_push_") as td:
        zip_path = Path(td) / f"{manifest['id']}.zip"
        with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for item in sorted(pack_dir.rglob("*")):
                if not item.is_file():
                    continue
                rel = item.relative_to(pack_dir)
                if any(part in EXCLUDE_DIRS for part in rel.parts):
                    continue
                zf.write(item, arcname=str(rel))
        payload = {
            "archiveBase64": base64.b64encode(zip_path.read_bytes()).decode("ascii"),
            "syncEnv": not args.no_sync_env,
        }
    url = args.url.rstrip("/") + "/v1/packs/install"
    headers = {"Content-Type": "application/json"}
    if args.token:
        headers["Authorization"] = f"Bearer {args.token}"
    elif args.api_key:
        headers["X-API-Key"] = args.api_key
    req = urllib.request.Request(
        url, data=json.dumps(payload).encode("utf-8"), headers=headers, method="POST"
    )
    try:
        with urllib.request.urlopen(req, timeout=180) as resp:
            print(resp.read().decode("utf-8"))
        return 0
    except urllib.error.HTTPError as exc:
        print(exc.read().decode("utf-8", errors="replace"), file=sys.stderr)
        return 1


def _cmd_train_local(args: argparse.Namespace) -> int:
    pack_dir = Path(args.pack).resolve()
    errors, manifest = validate_pack_dir(pack_dir)
    if errors:
        for err in errors:
            print(f"ERROR: {err}", file=sys.stderr)
        return 1
    recipe = next(
        (r for r in (manifest.get("recipes") or []) if isinstance(r, dict) and r.get("id") == args.recipe),
        None,
    )
    if recipe is None:
        print(f"ERROR: recipe '{args.recipe}' not found in {manifest.get('id')}", file=sys.stderr)
        return 1
    sdk_dir, sandbox_dir = _find_platform_paths()
    if sandbox_dir is None:
        print("ERROR: python_sandbox directory not found", file=sys.stderr)
        return 1
    env_mgr = sandbox_dir / "framedag_sandbox" / "env_manager.py"
    trainer_py = sandbox_dir / "framedag_sandbox" / "trainer.py"
    importer_py = sandbox_dir / "framedag_sandbox" / "dataset_importer.py"

    out_dir = Path(args.output).resolve() if args.output else Path.cwd() / "framedag_local_run"
    out_dir.mkdir(parents=True, exist_ok=True)
    venv_root = Path(args.venv_root).resolve() if args.venv_root else out_dir / ".venvs"

    ensure_cmd = [
        sys.executable,
        str(env_mgr),
        "ensure",
        "--pack-dir",
        str(pack_dir),
        "--venv-root",
        str(venv_root),
        "--base-python",
        sys.executable,
    ]
    if sdk_dir:
        ensure_cmd.extend(["--sdk-dir", str(sdk_dir)])
    ensure_cmd.extend(["--sandbox-dir", str(sandbox_dir)])
    proc = subprocess.run(ensure_cmd, text=True, capture_output=True, check=False)
    env_res = json.loads(proc.stdout or "{}") if proc.stdout.strip().startswith("{") else {}
    if proc.returncode != 0 or not env_res.get("ok"):
        print(f"ERROR: env provisioning failed: {env_res.get('error') or proc.stderr}", file=sys.stderr)
        return 1
    py_bin = env_res["pythonPath"]

    ds_path = Path(args.dataset).resolve()
    if ds_path.suffix.lower() == ".zip":
        imp = subprocess.run(
            [
                sys.executable,
                str(importer_py),
                "--archive",
                str(ds_path),
                "--output-dir",
                str(out_dir / "dataset"),
            ],
            text=True,
            capture_output=True,
            check=False,
        )
        if imp.returncode != 0:
            print(f"ERROR: dataset import failed: {imp.stdout} {imp.stderr}", file=sys.stderr)
            return 1
        dataset = json.loads(imp.stdout)
    else:
        dataset = json.loads(ds_path.read_text(encoding="utf-8"))

    config: Dict[str, Any] = {}
    for field in recipe.get("configSchema") or []:
        if isinstance(field, dict) and "key" in field and "default" in field:
            config[field["key"]] = field["default"]
    if args.config:
        cfg_arg = Path(args.config)
        user_cfg = json.loads(cfg_arg.read_text(encoding="utf-8")) if cfg_arg.is_file() else json.loads(args.config)
        config.update(user_cfg)

    exp_map = {e["id"]: e for e in (manifest.get("exporters") or []) if isinstance(e, dict) and "id" in e}
    exporters = [exp_map[eid] for eid in (recipe.get("exporters") or []) if eid in exp_map]
    job = {
        "jobId": "local_run",
        "packId": manifest["id"],
        "packDir": str(pack_dir),
        "recipeId": recipe["id"],
        "recipeEntry": recipe.get("entry", ""),
        "task": recipe.get("task", dataset.get("task", "classification")),
        "trainerRuntime": recipe.get("runtime", "python_pack"),
        "framework": recipe.get("framework", "python"),
        "outputDir": str(out_dir),
        "dataset": dataset,
        "config": config,
        "exporters": exporters,
    }
    job_file = out_dir / "job.json"
    job_file.write_text(json.dumps(job, ensure_ascii=False, indent=2), encoding="utf-8")
    run = subprocess.run([py_bin, str(trainer_py), "--job-file", str(job_file)], check=False)
    result_file = out_dir / "result.json"
    if result_file.is_file():
        print(result_file.read_text(encoding="utf-8"))
    return run.returncode


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(prog="framedag", description="FrameDAG Algorithm Pack CLI")
    sub = parser.add_subparsers(dest="group", required=True)

    pack_p = sub.add_parser("pack", help="Algorithm pack authoring commands")
    pack_sub = pack_p.add_subparsers(dest="cmd", required=True)

    p_init = pack_sub.add_parser("init", help="Scaffold a new algorithm pack")
    p_init.add_argument("name")
    p_init.add_argument("--task", default="detection")
    p_init.add_argument("--dir", default=".")
    p_init.set_defaults(func=_cmd_pack_init)

    p_val = pack_sub.add_parser("validate", help="Validate a pack directory")
    p_val.add_argument("pack_dir")
    p_val.set_defaults(func=_cmd_pack_validate)

    p_push = pack_sub.add_parser("push", help="Archive and push a pack to FrameDAG")
    p_push.add_argument("pack_dir")
    p_push.add_argument("--url", required=True)
    p_push.add_argument("--token", default=os.environ.get("FRAMEDAG_TOKEN", ""))
    p_push.add_argument("--api-key", default=os.environ.get("FRAMEDAG_API_KEY", ""))
    p_push.add_argument("--no-sync-env", action="store_true")
    p_push.set_defaults(func=_cmd_pack_push)

    train_p = sub.add_parser("train", help="Training commands")
    train_sub = train_p.add_subparsers(dest="cmd", required=True)

    p_local = train_sub.add_parser("local", help="Run a pack recipe locally using uv isolation")
    p_local.add_argument("--pack", required=True)
    p_local.add_argument("--recipe", required=True)
    p_local.add_argument("--dataset", required=True)
    p_local.add_argument("--config", default="")
    p_local.add_argument("--output", default="")
    p_local.add_argument("--venv-root", default="")
    p_local.set_defaults(func=_cmd_train_local)

    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
