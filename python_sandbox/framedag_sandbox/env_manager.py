# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Isolated Python environment manager for FrameDAG algorithm packs.

Uses ``uv`` when available (falling back to ``python -m venv``) to provision
and reuse content-addressed virtual environments keyed by ``envHash``.
Pure Python standard library only so it can run on any host interpreter.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SENTINEL_NAME = ".framedag_env_ready.json"


def _write_json_atomic(path: Path, payload: Dict[str, Any]) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    os.replace(tmp, path)


def _safe_pack_file(pack_dir: Path, rel: str) -> Path:
    if not rel or not isinstance(rel, str):
        raise ValueError("path must be a non-empty string")
    p = Path(rel)
    if p.is_absolute():
        raise ValueError(f"path must be relative to pack dir: {rel}")
    resolved_pack = pack_dir.resolve()
    full = (resolved_pack / p).resolve()
    try:
        full.relative_to(resolved_pack)
    except ValueError as exc:
        raise ValueError(f"path escapes pack dir: {rel}") from exc
    return full


def _parse_requirements(path: Optional[Path]) -> List[str]:
    if path is None or not path.is_file():
        return []
    lines: List[str] = []
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        lines.append(line)
    return lines


def _sha256_file(path: Optional[Path]) -> str:
    if path is None or not path.is_file():
        return ""
    h = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _detect_python_version(base_python: str) -> str:
    try:
        proc = subprocess.run(
            [base_python, "-c", "import sys; print(f'{sys.version_info.major}.{sys.version_info.minor}')"],
            text=True,
            capture_output=True,
            check=True,
            timeout=15,
        )
        ver = proc.stdout.strip()
        if ver:
            return ver
    except Exception:  # noqa: BLE001
        pass
    return f"{sys.version_info.major}.{sys.version_info.minor}"


def find_uv_binary() -> Optional[str]:
    env_bin = os.environ.get("FRAMEDAG_UV_BIN", "").strip()
    if env_bin and Path(env_bin).is_file() and os.access(env_bin, os.X_OK):
        return env_bin
    on_path = shutil.which("uv")
    if on_path:
        return on_path
    for candidate in (
        Path("/opt/pipx/bin/uv"),
        Path.home() / ".local" / "bin" / "uv",
        Path.home() / ".cargo" / "bin" / "uv",
    ):
        if candidate.is_file() and os.access(str(candidate), os.X_OK):
            return str(candidate)
    return None


def compute_env_spec(
    pack_dir: Path,
    base_python: str,
) -> Tuple[str, Optional[Path], Optional[Path], List[str], bool]:
    manifest_path = pack_dir / "framedag-pack.json"
    if not manifest_path.is_file():
        raise FileNotFoundError(f"missing framedag-pack.json in {pack_dir}")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if not isinstance(manifest, dict):
        raise ValueError("framedag-pack.json must be a JSON object")

    runtime_env = manifest.get("runtimeEnv") if isinstance(manifest.get("runtimeEnv"), dict) else {}
    py_env = runtime_env.get("python") if isinstance(runtime_env.get("python"), dict) else {}
    legacy_py = manifest.get("python") if isinstance(manifest.get("python"), dict) else {}

    req_rel = py_env.get("requirements") or legacy_py.get("requirements") or ""
    lock_rel = py_env.get("lockfile") or ""

    req_path: Optional[Path] = None
    if req_rel:
        req_path = _safe_pack_file(pack_dir, req_rel)
        if not req_path.is_file():
            raise FileNotFoundError(f"requirements file not found: {req_rel}")

    lock_path: Optional[Path] = None
    if lock_rel:
        lock_path = _safe_pack_file(pack_dir, lock_rel)
        if not lock_path.is_file():
            raise FileNotFoundError(f"lockfile not found: {lock_rel}")

    requirements = _parse_requirements(req_path)
    lock_sha = _sha256_file(lock_path)
    system_site_packages = bool(py_env.get("systemSitePackages", False)) or (
        os.environ.get("FRAMEDAG_UV_SYSTEM_SITE_PACKAGES", "") == "1"
    )
    py_ver = _detect_python_version(base_python)
    canonical = json.dumps(
        {
            "pythonVersion": py_ver,
            "requirements": requirements,
            "lockfileSha256": lock_sha,
            "systemSitePackages": system_site_packages,
        },
        sort_keys=True,
        separators=(",", ":"),
    )
    env_hash = hashlib.sha256(canonical.encode("utf-8")).hexdigest()[:16]
    return env_hash, req_path, lock_path, requirements, system_site_packages


def _venv_python_path(venv_dir: Path) -> Path:
    if os.name == "nt":
        return venv_dir / "Scripts" / "python.exe"
    return venv_dir / "bin" / "python"


def _write_platform_pth(venv_dir: Path, extra_paths: List[str]) -> None:
    cleaned: List[str] = []
    for raw in extra_paths:
        if not raw:
            continue
        p = Path(raw).resolve()
        if p.is_dir():
            s = str(p)
            if s not in cleaned:
                cleaned.append(s)
    if not cleaned:
        return
    site_dirs = list((venv_dir / "lib").glob("python*/site-packages"))
    if not site_dirs:
        win_site = venv_dir / "Lib" / "site-packages"
        if win_site.is_dir():
            site_dirs = [win_site]
    for site_dir in site_dirs:
        if site_dir.is_dir():
            pth_file = site_dir / "framedag_platform.pth"
            pth_file.write_text("\n".join(cleaned) + "\n", encoding="utf-8")


def cmd_status(args: argparse.Namespace) -> int:
    pack_dir = Path(args.pack_dir).resolve()
    venv_root = Path(args.venv_root).resolve()
    base_python = args.base_python or sys.executable
    env_hash = ""
    try:
        env_hash, _req, _lock, requirements, _sys_sp = compute_env_spec(pack_dir, base_python)
        venv_dir = venv_root / env_hash
        py_path = _venv_python_path(venv_dir)
        sentinel = venv_dir / SENTINEL_NAME
        ready = sentinel.is_file() and py_path.is_file()
        manager = ""
        if ready:
            try:
                meta = json.loads(sentinel.read_text(encoding="utf-8"))
                manager = str(meta.get("manager", ""))
            except Exception:  # noqa: BLE001
                pass
        print(
            json.dumps(
                {
                    "ok": True,
                    "envHash": env_hash,
                    "status": "ready" if ready else "not_built",
                    "venvDir": str(venv_dir),
                    "pythonPath": str(py_path) if ready else "",
                    "requirementsCount": len(requirements),
                    "manager": manager,
                },
                ensure_ascii=False,
            )
        )
        return 0
    except Exception as exc:  # noqa: BLE001
        print(json.dumps({"ok": False, "envHash": env_hash, "error": str(exc)}, ensure_ascii=False))
        return 1


def cmd_ensure(args: argparse.Namespace) -> int:
    pack_dir = Path(args.pack_dir).resolve()
    venv_root = Path(args.venv_root).resolve()
    base_python = args.base_python or sys.executable
    env_hash = ""
    try:
        env_hash, req_path, _lock_path, requirements, system_site_packages = compute_env_spec(
            pack_dir, base_python
        )
        venv_dir = venv_root / env_hash
        py_path = _venv_python_path(venv_dir)
        sentinel = venv_dir / SENTINEL_NAME
        extra_paths = [p for p in (args.sdk_dir or "", args.sandbox_dir or "") if p]

        if not args.force and sentinel.is_file() and py_path.is_file():
            _write_platform_pth(venv_dir, extra_paths)
            manager = "uv"
            try:
                meta = json.loads(sentinel.read_text(encoding="utf-8"))
                manager = str(meta.get("manager", "uv"))
            except Exception:  # noqa: BLE001
                pass
            print(
                json.dumps(
                    {
                        "ok": True,
                        "envHash": env_hash,
                        "venvDir": str(venv_dir),
                        "pythonPath": str(py_path),
                        "reused": True,
                        "manager": manager,
                        "requirementsCount": len(requirements),
                    },
                    ensure_ascii=False,
                )
            )
            return 0

        venv_root.mkdir(parents=True, exist_ok=True)
        if args.force and venv_dir.exists():
            shutil.rmtree(venv_dir, ignore_errors=True)

        uv_bin = find_uv_binary()
        if uv_bin:
            manager = "uv"
            cmd = [uv_bin, "venv", str(venv_dir), "--python", base_python]
            if system_site_packages:
                cmd.append("--system-site-packages")
        else:
            manager = "venv"
            cmd = [base_python, "-m", "venv"]
            if system_site_packages:
                cmd.append("--system-site-packages")
            cmd.append(str(venv_dir))

        proc = subprocess.run(cmd, text=True, capture_output=True, check=False, timeout=180)
        if proc.returncode != 0:
            raise RuntimeError(
                f"failed to create venv ({manager}): {(proc.stderr or proc.stdout).strip()}"
            )

        if not py_path.is_file():
            raise RuntimeError(f"venv python not created at {py_path}")

        _write_platform_pth(venv_dir, extra_paths)

        if requirements and req_path is not None:
            if uv_bin:
                inst_cmd = [uv_bin, "pip", "install", "--python", str(py_path), "-r", str(req_path)]
            else:
                inst_cmd = [str(py_path), "-m", "pip", "install", "-r", str(req_path)]
            inst = subprocess.run(
                inst_cmd, text=True, capture_output=True, check=False, timeout=600
            )
            if inst.returncode != 0:
                raise RuntimeError(
                    f"failed to install pack requirements ({manager}): "
                    f"{(inst.stderr or inst.stdout).strip()}"
                )

        _write_json_atomic(
            sentinel,
            {
                "envHash": env_hash,
                "manager": manager,
                "basePython": base_python,
                "requirementsCount": len(requirements),
                "systemSitePackages": system_site_packages,
            },
        )
        print(
            json.dumps(
                {
                    "ok": True,
                    "envHash": env_hash,
                    "venvDir": str(venv_dir),
                    "pythonPath": str(py_path),
                    "reused": False,
                    "manager": manager,
                    "requirementsCount": len(requirements),
                },
                ensure_ascii=False,
            )
        )
        return 0
    except Exception as exc:  # noqa: BLE001
        print(json.dumps({"ok": False, "envHash": env_hash, "error": str(exc)}, ensure_ascii=False))
        return 1


def main() -> int:
    parser = argparse.ArgumentParser(description="FrameDAG Pack Python Environment Manager")
    sub = parser.add_subparsers(dest="command", required=True)

    p_status = sub.add_parser("status", help="Inspect pack venv status without modifying disk")
    p_status.add_argument("--pack-dir", required=True)
    p_status.add_argument("--venv-root", required=True)
    p_status.add_argument("--base-python", default="")
    p_status.set_defaults(func=cmd_status)

    p_ensure = sub.add_parser("ensure", help="Provision or reuse the pack venv")
    p_ensure.add_argument("--pack-dir", required=True)
    p_ensure.add_argument("--venv-root", required=True)
    p_ensure.add_argument("--sdk-dir", default="")
    p_ensure.add_argument("--sandbox-dir", default="")
    p_ensure.add_argument("--base-python", default="")
    p_ensure.add_argument("--force", action="store_true")
    p_ensure.set_defaults(func=cmd_ensure)

    args = parser.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
