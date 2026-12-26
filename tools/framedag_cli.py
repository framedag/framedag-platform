#!/usr/bin/env python3
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Unified `framedag` CLI for local pack validation, uv-isolated training,
pipeline YAML/JSON validation & conversion, and control-plane queries.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
import urllib.request
import zipfile
from pathlib import Path
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent


def _resolve_pack_dir(pack_arg: str) -> Path:
    p = Path(pack_arg)
    if (p / "framedag-pack.json").is_file():
        return p.resolve()
    candidate = REPO_ROOT.parent / "framedag-example-packs" / "packs" / pack_arg.lstrip("./")
    if (candidate / "framedag-pack.json").is_file():
        return candidate.resolve()
    if pack_arg.startswith("./"):
        trimmed = pack_arg[2:]
        for base in (Path.cwd(), REPO_ROOT.parent / "framedag-example-packs" / "packs"):
            c = base / trimmed
            if (c / "framedag-pack.json").is_file():
                return c.resolve()
            if trimmed.startswith("example."):
                c2 = base / trimmed.split(".", 1)[1]
                if (c2 / "framedag-pack.json").is_file():
                    return c2.resolve()
    raise FileNotFoundError(f"Pack manifest not found for '{pack_arg}'")


def _load_manifest(pack_dir: Path) -> dict[str, Any]:
    mf = pack_dir / "framedag-pack.json"
    return json.loads(mf.read_text(encoding="utf-8"))


def _validate_pack(pack_dir: Path) -> tuple[bool, list[str]]:
    errors: list[str] = []
    mf_path = pack_dir / "framedag-pack.json"
    if not mf_path.is_file():
        return False, [f"Missing {mf_path}"]
    try:
        manifest = json.loads(mf_path.read_text(encoding="utf-8"))
    except Exception as exc:
        return False, [f"Invalid JSON in {mf_path}: {exc}"]

    for req in ("id", "name", "version"):
        if not isinstance(manifest.get(req), str) or not manifest[req].strip():
            errors.append(f"Missing or empty required field '{req}'")

    for idx, rec in enumerate(manifest.get("recipes") or []):
        entry = rec.get("entry")
        if not isinstance(entry, str) or ":" not in entry:
            errors.append(f"recipes[{idx}].entry must be 'file.py:Symbol'")
            continue
        rel = entry.split(":", 1)[0]
        if not (pack_dir / rel).is_file():
            errors.append(f"recipes[{idx}] entry file not found: {rel}")

    for idx, exp in enumerate(manifest.get("exporters") or []):
        entry = exp.get("entry")
        if not isinstance(entry, str) or ":" not in entry:
            errors.append(f"exporters[{idx}].entry must be 'file.py:Symbol'")
            continue
        rel = entry.split(":", 1)[0]
        if not (pack_dir / rel).is_file():
            errors.append(f"exporters[{idx}] entry file not found: {rel}")

    for idx, op in enumerate(manifest.get("operators") or []):
        entry = op.get("entry")
        impls = op.get("implementations") or []
        if not entry and not impls:
            errors.append(f"operators[{idx}] must define 'entry' or 'implementations'")
        if isinstance(entry, str) and ":" in entry:
            rel = entry.split(":", 1)[0]
            if not (pack_dir / rel).is_file():
                errors.append(f"operators[{idx}] entry file not found: {rel}")
        for i_idx, impl in enumerate(impls):
            if impl.get("kind") == "python":
                ientry = impl.get("entry", "")
                if ":" not in ientry or not (pack_dir / ientry.split(":", 1)[0]).is_file():
                    errors.append(f"operators[{idx}].implementations[{i_idx}] missing python file")

    return len(errors) == 0, errors


def _cmd_pack_validate(args: argparse.Namespace) -> int:
    pack_dir = _resolve_pack_dir(args.pack)
    ok, errors = _validate_pack(pack_dir)
    if ok:
        mf = _load_manifest(pack_dir)
        print(f"[OK] {mf['id']}@{mf['version']} ({pack_dir})")
        return 0
    for e in errors:
        print(f"[ERROR] {e}", file=sys.stderr)
    return 1


def _cmd_pack_info(args: argparse.Namespace) -> int:
    pack_dir = _resolve_pack_dir(args.pack)
    mf = _load_manifest(pack_dir)
    print(json.dumps({
        "id": mf.get("id"),
        "name": mf.get("name"),
        "version": mf.get("version"),
        "recipes": [r.get("id") for r in mf.get("recipes") or []],
        "exporters": [e.get("id") for e in mf.get("exporters") or []],
        "operators": [o.get("id") for o in mf.get("operators") or []],
    }, indent=2, ensure_ascii=False))
    return 0


def _cmd_train_local(args: argparse.Namespace) -> int:
    pack_dir = _resolve_pack_dir(args.pack)
    ok, errors = _validate_pack(pack_dir)
    if not ok:
        for e in errors:
            print(f"[ERROR] {e}", file=sys.stderr)
        return 1

    mf = _load_manifest(pack_dir)
    recipes = {r["id"]: r for r in mf.get("recipes") or [] if isinstance(r, dict) and "id" in r}
    if args.recipe not in recipes:
        print(f"[ERROR] Recipe '{args.recipe}' not found in {mf['id']}. Available: {list(recipes)}",
              file=sys.stderr)
        return 1
    recipe = recipes[args.recipe]

    dataset_path = Path(args.dataset).resolve()
    if not dataset_path.exists():
        print(f"[ERROR] Dataset not found: {dataset_path}", file=sys.stderr)
        return 1

    output_dir = Path(args.output or f"./framedag_train_{args.recipe}").resolve()
    output_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="framedag_cli_train_") as tmp:
        tmp_path = Path(tmp)
        ds_dir = dataset_path
        if dataset_path.is_file() and dataset_path.suffix.lower() == ".zip":
            ds_dir = tmp_path / "dataset"
            with zipfile.ZipFile(dataset_path, "r") as zf:
                zf.extractall(ds_dir)

        cfg = dict(recipe.get("defaultConfig") or {})
        if args.epochs is not None:
            cfg["epochs"] = args.epochs
        if args.img_size is not None:
            cfg["img_size"] = args.img_size
        if args.device is not None:
            cfg["device"] = args.device

        entry = recipe["entry"]
        mod_rel, sym = entry.split(":", 1)
        importer_path = REPO_ROOT / "services" / "control_plane" / "scripts" / "dataset_importer.py"
        if not importer_path.is_file():
            importer_path = REPO_ROOT / "tools" / "dataset_importer.py"
        runner = f"""
import importlib.util, json, sys
from pathlib import Path

pack_dir = Path({str(pack_dir)!r})
entry_file = pack_dir / {mod_rel!r}
sys.path.insert(0, str(pack_dir))
sys.path.insert(0, str(entry_file.parent))

# Build dataset dict from directory (YOLO/COCO/folder)
ds_root = Path({str(ds_dir)!r})
labels = []
samples = []
data_yaml = ds_root / "data.yaml"
if data_yaml.is_file():
    for ln in data_yaml.read_text(encoding="utf-8").splitlines():
        if ln.strip().startswith("names:"):
            raw_names = ln.split(":", 1)[1].strip()
            if raw_names.startswith("[") and raw_names.endswith("]"):
                labels = [x.strip().strip("'\\\"") for x in raw_names[1:-1].split(",") if x.strip()]
for img_p in sorted(ds_root.rglob("*")):
    if img_p.suffix.lower() not in (".png", ".jpg", ".jpeg", ".bmp", ".webp"):
        continue
    anns = []
    lbl_txt = ds_root / "labels" / "train" / (img_p.stem + ".txt")
    if lbl_txt.is_file():
        for row in lbl_txt.read_text(encoding="utf-8").splitlines():
            parts = row.strip().split()
            if len(parts) >= 5:
                cid = int(parts[0])
                lbl = labels[cid] if 0 <= cid < len(labels) else f"class_{{cid}}"
                if lbl not in labels:
                    labels.append(lbl)
                anns.append({{"label": lbl, "bboxNormalized": [float(parts[1]), float(parts[2]), float(parts[3]), float(parts[4])]}})
    samples.append({{"imagePath": str(img_p), "label": anns[0]["label"] if anns else (labels[0] if labels else "object"), "annotations": anns}})
dataset = {{"labels": labels or ["object"], "samples": samples}}

class LocalCtx:
    def __init__(self, out_dir: Path):
        self.out_dir = out_dir
        self.metrics = dict()
    def path(self, name: str) -> str:
        p = self.out_dir / name
        p.parent.mkdir(parents=True, exist_ok=True)
        return str(p)
    def log(self, msg: str) -> None:
        print(msg)
    def emit_metric(self, *args, **kwargs) -> None:
        if len(args) == 2 and isinstance(args[0], str):
            self.metrics[args[0]] = args[1]
        self.metrics.update(kwargs)
    def log_metrics(self, metrics=None, *args, **kwargs) -> None:
        if isinstance(metrics, dict):
            self.metrics.update(metrics)
        self.metrics.update(kwargs)
    def save_checkpoint(self, *args, **kwargs) -> None:
        pass
    def set_progress(self, *args, **kwargs) -> None:
        pass
    def report_progress(self, *args, **kwargs) -> None:
        pass

spec = importlib.util.spec_from_file_location("pack_recipe", str(entry_file))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
fn = getattr(mod, {sym!r})
ctx = LocalCtx(Path({str(output_dir)!r}))
res = fn(dataset, {json.dumps(cfg)}, ctx)
(Path({str(output_dir)!r}) / "train_result.json").write_text(json.dumps(res, ensure_ascii=False, indent=2), encoding="utf-8")
print(json.dumps(res if isinstance(res, dict) else {{"result": str(res)}}, ensure_ascii=False))
"""
        proc = subprocess.run([sys.executable, "-c", runner], capture_output=True, text=True)
        if proc.stdout:
            print(proc.stdout.strip())
        if proc.returncode != 0:
            if proc.stderr:
                print(proc.stderr.strip(), file=sys.stderr)
            return proc.returncode

        if args.export:
            exporters = {e["id"]: e for e in mf.get("exporters") or [] if isinstance(e, dict)}
            if args.export not in exporters:
                print(f"[ERROR] Exporter '{args.export}' not found", file=sys.stderr)
                return 1
            exp = exporters[args.export]
            emod_rel, esym = exp["entry"].split(":", 1)
            export_dir = output_dir / "exported" / args.export
            export_dir.mkdir(parents=True, exist_ok=True)
            exp_runner = f"""
import importlib.util, json, sys
from pathlib import Path
pack_dir = Path({str(pack_dir)!r})
entry_file = pack_dir / {emod_rel!r}
sys.path.insert(0, str(pack_dir))
sys.path.insert(0, str(entry_file.parent))
train_res = json.loads((Path({str(output_dir)!r}) / "train_result.json").read_text(encoding="utf-8"))
class LocalCtx:
    def __init__(self, out_dir: Path):
        self.out_dir = out_dir
    def path(self, name: str) -> str:
        p = self.out_dir / name
        p.parent.mkdir(parents=True, exist_ok=True)
        return str(p)
spec = importlib.util.spec_from_file_location("pack_exporter", str(entry_file))
mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mod)
fn = getattr(mod, {esym!r})
res = fn(train_res.get("model", train_res), {{}}, {json.dumps(cfg)}, LocalCtx(Path({str(export_dir)!r})))
print(json.dumps(res if isinstance(res, dict) else {{"exported": str(res)}}, ensure_ascii=False))
"""
            eproc = subprocess.run([sys.executable, "-c", exp_runner], capture_output=True, text=True)
            if eproc.stdout:
                print(eproc.stdout.strip())
            if eproc.returncode != 0:
                if eproc.stderr:
                    print(eproc.stderr.strip(), file=sys.stderr)
                return eproc.returncode

    print(f"[OK] Training artifacts saved to {output_dir}")
    return 0


def _parse_simple_pipeline_yaml(text: str) -> dict[str, Any]:
    """Lightweight parser for framedag.pipeline YAML & JSON documents."""
    stripped = text.strip()
    if stripped.startswith("{"):
        return json.loads(stripped)

    doc: dict[str, Any] = {"nodes": [], "edges": []}
    section: str | None = None
    cur_node: dict[str, Any] | None = None
    in_with = False

    def parse_scalar(val: str) -> Any:
        v = val.strip()
        if not v or v in ("null", "~"):
            return None
        if v == "true":
            return True
        if v == "false":
            return False
        if v.startswith('"') and v.endswith('"'):
            return json.loads(v)
        if v.startswith("'") and v.endswith("'"):
            return v[1:-1]
        try:
            return int(v)
        except ValueError:
            pass
        try:
            return float(v)
        except ValueError:
            pass
        if v.startswith("[") or v.startswith("{"):
            try:
                return json.loads(v)
            except Exception:
                return v
        return v

    for raw_line in text.splitlines():
        line = raw_line.split("#", 1)[0].rstrip()
        if not line.strip() or line.strip() in ("---", "..."):
            continue
        indent = len(line) - len(line.lstrip(" "))
        s = line.strip()
        if indent == 0:
            cur_node = None
            in_with = False
            if ":" in s:
                k, v = s.split(":", 1)
                k = k.strip()
                v = v.strip()
                if k in ("nodes", "edges"):
                    section = k
                    if v == "[]":
                        doc[k] = []
                elif k in ("ui", "groups"):
                    section = k
                    doc[k] = {}
                else:
                    section = None
                    doc[k] = parse_scalar(v)
        elif section == "nodes":
            if s.startswith("- "):
                cur_node = {"inputs": {}}
                doc["nodes"].append(cur_node)
                in_with = False
                rest = s[2:].strip()
                if ":" in rest:
                    k, v = rest.split(":", 1)
                    k, v = k.strip(), v.strip()
                    if k in ("op", "type"):
                        cur_node["type"] = parse_scalar(v)
                    else:
                        cur_node[k] = parse_scalar(v)
            elif cur_node is not None and ":" in s:
                k, v = s.split(":", 1)
                k, v = k.strip(), v.strip()
                if k in ("with", "inputs") and not v:
                    in_with = True
                elif in_with and indent >= 6:
                    cur_node["inputs"][k] = parse_scalar(v)
                elif k in ("op", "type"):
                    in_with = False
                    cur_node["type"] = parse_scalar(v)
                else:
                    in_with = False
                    cur_node[k] = parse_scalar(v)
        elif section == "edges":
            if s.startswith("- "):
                item = parse_scalar(s[2:].strip())
                if isinstance(item, str) and "->" in item:
                    a, b = item.split("->", 1)
                    doc["edges"].append({"from": a.strip(), "to": b.strip()})
                elif isinstance(item, dict):
                    doc["edges"].append(item)
    return doc


def _validate_pipeline_doc(doc: dict[str, Any]) -> list[str]:
    errs: list[str] = []
    nodes = doc.get("nodes")
    if not isinstance(nodes, list) or len(nodes) == 0:
        errs.append("Pipeline must contain a non-empty 'nodes' list")
        return errs
    node_ids: set[str] = set()
    for idx, n in enumerate(nodes):
        if not isinstance(n, dict):
            errs.append(f"nodes[{idx}] must be an object")
            continue
        nid = n.get("id")
        ntype = n.get("type") or n.get("op")
        if not isinstance(nid, str) or not nid.strip():
            errs.append(f"nodes[{idx}] missing 'id'")
        elif nid in node_ids:
            errs.append(f"Duplicate node id '{nid}'")
        else:
            node_ids.add(nid)
        if not isinstance(ntype, str) or not ntype.strip():
            errs.append(f"nodes[{idx}] missing 'type'/'op'")

    for idx, e in enumerate(doc.get("edges") or []):
        if not isinstance(e, dict):
            errs.append(f"edges[{idx}] must be an object")
            continue
        fref = str(e.get("from", ""))
        tref = str(e.get("to", ""))
        fn = fref.split(":", 1)[0]
        tn = tref.split(":", 1)[0]
        if fn not in node_ids:
            errs.append(f"edges[{idx}] unknown source node '{fn}'")
        if tn not in node_ids:
            errs.append(f"edges[{idx}] unknown target node '{tn}'")
    return errs


def _cmd_pipeline_validate(args: argparse.Namespace) -> int:
    p = Path(args.file)
    if not p.is_file():
        print(f"[ERROR] File not found: {p}", file=sys.stderr)
        return 1
    doc = _parse_simple_pipeline_yaml(p.read_text(encoding="utf-8"))
    errs = _validate_pipeline_doc(doc)
    if errs:
        for e in errs:
            print(f"[ERROR] {e}", file=sys.stderr)
        return 1
    print(f"[OK] Pipeline valid: {len(doc['nodes'])} nodes, {len(doc.get('edges') or [])} edges")
    return 0


def _cmd_pipeline_convert(args: argparse.Namespace) -> int:
    p = Path(args.file)
    doc = _parse_simple_pipeline_yaml(p.read_text(encoding="utf-8"))
    if args.to == "json":
        out = json.dumps(doc, indent=2, ensure_ascii=False) + "\n"
    else:
        lines = ["schema: framedag.pipeline"]
        if doc.get("name"):
            lines.append(f"name: {doc['name']}")
        if doc.get("executionProfile"):
            lines.append(f"executionProfile: {doc['executionProfile']}")
        lines.append("\nnodes:")
        for n in doc.get("nodes") or []:
            lines.append(f"  - id: {n['id']}")
            lines.append(f"    op: {n.get('type') or n.get('op')}")
            if n.get("inputs"):
                lines.append("    with:")
                for k, v in n["inputs"].items():
                    lines.append(f"      {k}: {json.dumps(v, ensure_ascii=False)}")
        lines.append("\nedges:")
        for e in doc.get("edges") or []:
            lines.append(f'  - "{e["from"]} -> {e["to"]}"')
        out = "\n".join(lines) + "\n"
    if args.output:
        Path(args.output).write_text(out, encoding="utf-8")
    else:
        sys.stdout.write(out)
    return 0


def _api_get(url: str, path: str, token: str | None) -> Any:
    headers: dict[str, str] = {}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    req = urllib.request.Request(f"{url.rstrip('/')}{path}", headers=headers)
    with urllib.request.urlopen(req, timeout=10) as resp:
        return json.loads(resp.read().decode("utf-8"))


def _cmd_workers_list(args: argparse.Namespace) -> int:
    data = _api_get(args.url, "/v1/workers", args.token)
    print(json.dumps(data, indent=2, ensure_ascii=False))
    return 0


def _cmd_jobs_list(args: argparse.Namespace) -> int:
    data = _api_get(args.url, "/v1/training-jobs", args.token)
    print(json.dumps(data, indent=2, ensure_ascii=False))
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="framedag", description="FrameDAG Platform CLI")
    sub = parser.add_subparsers(dest="group", required=True)

    # pack
    p_pack = sub.add_parser("pack", help="Algorithm pack utilities")
    p_pack_sub = p_pack.add_subparsers(dest="action", required=True)
    p_pv = p_pack_sub.add_parser("validate", help="Validate a pack manifest and entrypoints")
    p_pv.add_argument("pack")
    p_pv.set_defaults(func=_cmd_pack_validate)
    p_pi = p_pack_sub.add_parser("info", help="Show pack recipes, exporters, and operators")
    p_pi.add_argument("pack")
    p_pi.set_defaults(func=_cmd_pack_info)

    # train
    p_train = sub.add_parser("train", help="Run recipe-driven training")
    p_train_sub = p_train.add_subparsers(dest="action", required=True)
    p_tl = p_train_sub.add_parser("local", help="Execute a pack training recipe locally")
    p_tl.add_argument("--pack", required=True)
    p_tl.add_argument("--recipe", required=True)
    p_tl.add_argument("--dataset", required=True)
    p_tl.add_argument("--epochs", type=int, default=None)
    p_tl.add_argument("--img-size", type=int, default=None)
    p_tl.add_argument("--device", default=None)
    p_tl.add_argument("--output", default=None)
    p_tl.add_argument("--export", default=None)
    p_tl.set_defaults(func=_cmd_train_local)

    # pipeline
    p_pipe = sub.add_parser("pipeline", help="Pipeline YAML/JSON utilities")
    p_pipe_sub = p_pipe.add_subparsers(dest="action", required=True)
    p_piv = p_pipe_sub.add_parser("validate", help="Validate a pipeline YAML or JSON file")
    p_piv.add_argument("file")
    p_piv.set_defaults(func=_cmd_pipeline_validate)
    p_pic = p_pipe_sub.add_parser("convert", help="Convert pipeline between YAML and JSON")
    p_pic.add_argument("file")
    p_pic.add_argument("--to", choices=("yaml", "json"), required=True)
    p_pic.add_argument("--output", default=None)
    p_pic.set_defaults(func=_cmd_pipeline_convert)

    # workers
    p_workers = sub.add_parser("workers", help="Query registered workers")
    p_workers_sub = p_workers.add_subparsers(dest="action", required=True)
    p_wl = p_workers_sub.add_parser("list", help="List online/offline workers")
    p_wl.add_argument("--url", default=os.environ.get("FRAMEDAG_URL", "http://127.0.0.1:4000"))
    p_wl.add_argument("--token", default=os.environ.get("FRAMEDAG_TOKEN"))
    p_wl.set_defaults(func=_cmd_workers_list)

    # jobs
    p_jobs = sub.add_parser("jobs", help="Query training jobs")
    p_jobs_sub = p_jobs.add_subparsers(dest="action", required=True)
    p_jl = p_jobs_sub.add_parser("list", help="List training jobs")
    p_jl.add_argument("--url", default=os.environ.get("FRAMEDAG_URL", "http://127.0.0.1:4000"))
    p_jl.add_argument("--token", default=os.environ.get("FRAMEDAG_TOKEN"))
    p_jl.set_defaults(func=_cmd_jobs_list)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
