# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""FrameDAG Python Sandbox Host (UDS control + POSIX /dev/shm zero-copy)."""
from __future__ import annotations

import argparse
import base64
import importlib
import importlib.util
import json
import mmap
import os
import socket
import struct
import sys
import time
from typing import Any, Dict, List, Optional

import numpy as np

from framedag_sdk import (
    OUTPUT_IMAGE_KEY,
    AudioView,
    BaseOperator,
    FrameView,
    InputView,
    OperatorContext,
    get_operator,
    list_operator_descriptors,
    list_operators,
    operator,
)


def _ensure_pack_sys_path(pack_dir: str) -> None:
    if not pack_dir:
        return
    base = os.path.abspath(pack_dir)
    if not os.path.isdir(base):
        return
    candidates = [base]
    src_dir = os.path.join(base, "src")
    if os.path.isdir(src_dir):
        candidates.append(src_dir)
    for cand in reversed(candidates):
        if cand not in sys.path:
            sys.path.insert(0, cand)


def _parse_entry_spec(entry_spec: str) -> tuple[str, str]:
    raw = str(entry_spec or "").strip()
    if not raw:
        return "", ""
    if ":" in raw:
        left, right = raw.rsplit(":", 1)
        if right.isidentifier():
            return left.strip(), right.strip()
    return raw, ""


def _load_operator_entry(entry_spec: str, op_name: str, pack_dir: str) -> str:
    file_part, symbol_name = _parse_entry_spec(entry_spec)
    if not file_part:
        raise RuntimeError(f"invalid operator_entry: {entry_spec}")
    path = file_part
    if not os.path.isabs(path) and pack_dir:
        path = os.path.join(pack_dir, path)
    path = os.path.abspath(path)
    if not os.path.isfile(path):
        raise RuntimeError(f"operator_entry file does not exist: {path}")
    if pack_dir:
        _ensure_pack_sys_path(pack_dir)
    else:
        _ensure_pack_sys_path(os.path.dirname(path))
    mod_name = "framedag_pack_op_" + str(abs(hash(path + "::" + op_name)))
    spec = importlib.util.spec_from_file_location(mod_name, path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load operator_entry file: {path}")
    module = importlib.util.module_from_spec(spec)
    try:
        spec.loader.exec_module(module)
    except Exception as exc:  # noqa: BLE001
        raise RuntimeError(f"failed to load operator_entry {entry_spec}: {exc}") from exc
    if symbol_name:
        if not hasattr(module, symbol_name):
            raise RuntimeError(f"symbol '{symbol_name}' not found in {path}")
        sym = getattr(module, symbol_name)
        if get_operator(op_name) is None or (
            isinstance(sym, type) and issubclass(sym, BaseOperator)
        ) or callable(sym):
            if get_operator(op_name) is None:
                operator(op_name)(sym)
    return path


def _merge_effective_config(cfg: Dict[str, Any]) -> Dict[str, Any]:
    merged = dict(cfg or {})
    nested = merged.get("params")
    if isinstance(nested, dict):
        for k, v in nested.items():
            if k not in merged:
                merged[k] = v
    return merged


def _load_custom_operators(operator_dir: str) -> List[str]:
    """Load user custom operator .py files from operator_dir.

    Each file is executed as an isolated module; operators register themselves
    through the @operator decorator from framedag_sdk.
    """
    loaded: List[str] = []
    if not operator_dir:
        return loaded
    if not os.path.isdir(operator_dir):
        raise RuntimeError(f"operator_dir does not exist: {operator_dir}")
    for name in sorted(os.listdir(operator_dir)):
        if not name.endswith(".py") or name.startswith("_"):
            continue
        path = os.path.join(operator_dir, name)
        if not os.path.isfile(path):
            continue
        mod_name = "framedag_custom_" + str(abs(hash(path)))
        spec = importlib.util.spec_from_file_location(mod_name, path)
        if spec is None or spec.loader is None:
            raise RuntimeError(f"cannot load custom operator file: {path}")
        module = importlib.util.module_from_spec(spec)
        try:
            spec.loader.exec_module(module)
        except Exception as exc:  # noqa: BLE001
            raise RuntimeError(f"failed to load custom operator {name}: {exc}") from exc
        loaded.append(name)
    return loaded


def _load_builtin_operators() -> None:
    for mod_name in (
        "operators.edge_defect_py",
        "operators.color_anomaly_py",
        "operators.multi_input_probe_py",
        "operators.audio_probe_py",
    ):
        importlib.import_module(mod_name)


def _read_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("socket closed")
        buf.extend(chunk)
    return bytes(buf)


def _recv_json(sock: socket.socket) -> Dict[str, Any]:
    hdr = _read_exact(sock, 4)
    (length,) = struct.unpack("!I", hdr)
    body = _read_exact(sock, length)
    return json.loads(body.decode("utf-8"))


def _send_json(sock: socket.socket, obj: Dict[str, Any]) -> None:
    data = json.dumps(obj, separators=(",", ":")).encode("utf-8")
    sock.sendall(struct.pack("!I", len(data)) + data)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", required=True)
    parser.add_argument("--shm", required=True)
    parser.add_argument("--shm-size", type=int, required=True)
    parser.add_argument("--shm-slot-size", type=int, default=0)
    args = parser.parse_args()

    _load_builtin_operators()

    shm_path = "/dev/shm/" + args.shm.lstrip("/")
    fd = os.open(shm_path, os.O_RDWR)
    shm_map = mmap.mmap(fd, args.shm_size, mmap.MAP_SHARED, mmap.PROT_READ | mmap.PROT_WRITE)

    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(args.socket)

    active_cfg: Dict[str, Any] = {}
    active_instances: Dict[str, BaseOperator] = {}
    active_contexts: Dict[str, OperatorContext] = {}
    loaded_custom_dirs: Dict[str, List[str]] = {}
    loaded_entries: set[tuple[str, str]] = set()
    try:
        while True:
            try:
                req = _recv_json(sock)
            except EOFError:
                break

            cmd = req.get("cmd", "")
            if cmd == "list":
                _send_json(sock, {"ok": True, "operators": list_operators()})
                continue

            if cmd == "describe":
                _send_json(sock, {"ok": True, "descriptors": list_operator_descriptors()})
                continue

            if cmd == "configure":
                op_name = req.get("operator", "")
                cfg = req.get("config", {})
                if not isinstance(cfg, dict):
                    cfg = {}
                effective = _merge_effective_config(cfg)
                pack_dir = str(effective.get("pack_dir", "") or "")
                if pack_dir:
                    _ensure_pack_sys_path(pack_dir)
                op_entry = str(effective.get("operator_entry", "") or "")
                if op_entry:
                    entry_key = (op_entry, op_name)
                    if entry_key not in loaded_entries:
                        try:
                            _load_operator_entry(op_entry, op_name, pack_dir)
                            loaded_entries.add(entry_key)
                        except Exception as exc:  # noqa: BLE001
                            _send_json(sock, {"ok": False, "error": str(exc)})
                            continue
                op_dir = str(effective.get("operator_dir", "") or "")
                if op_dir:
                    try:
                        if op_dir not in loaded_custom_dirs:
                            loaded_custom_dirs[op_dir] = _load_custom_operators(op_dir)
                    except Exception as exc:  # noqa: BLE001
                        _send_json(sock, {"ok": False, "error": str(exc)})
                        continue
                op_obj = get_operator(op_name)
                if op_obj is None:
                    _send_json(sock, {"ok": False, "error": f"Unknown python operator: {op_name}"})
                    continue

                if isinstance(op_obj, type) and issubclass(op_obj, BaseOperator):
                    ctx = OperatorContext.from_config(op_name, effective)
                    existing = active_instances.get(op_name)
                    old_ctx = active_contexts.get(op_name)
                    try:
                        need_setup = existing is None or type(existing) is not op_obj
                        if not need_setup and old_ctx is not None:
                            if (
                                old_ctx.model_id != ctx.model_id
                                or old_ctx.model_path != ctx.model_path
                                or old_ctx.pack_dir != ctx.pack_dir
                            ):
                                need_setup = True
                        if not need_setup and existing is not None:
                            specs = op_obj.param_specs()
                            for pname, pspec in specs.items():
                                new_val = effective.get(pname, pspec.default)
                                old_val = getattr(existing, pname, None)
                                if old_val != new_val and not pspec.hot_patch:
                                    need_setup = True
                                    break
                        if need_setup:
                            if existing is not None:
                                try:
                                    existing.teardown()
                                except Exception:  # noqa: BLE001
                                    pass
                            inst = op_obj()
                            inst.apply_params(effective)
                            inst.setup(ctx)
                            active_instances[op_name] = inst
                            active_contexts[op_name] = ctx
                        else:
                            assert existing is not None
                            changed = existing.apply_params(effective)
                            if changed:
                                existing.on_param_update(changed, ctx)
                            active_contexts[op_name] = ctx
                    except Exception as exc:  # noqa: BLE001
                        _send_json(sock, {"ok": False, "error": str(exc)})
                        continue
                else:
                    old_inst = active_instances.pop(op_name, None)
                    active_contexts.pop(op_name, None)
                    if old_inst is not None:
                        try:
                            old_inst.teardown()
                        except Exception:  # noqa: BLE001
                            pass

                active_cfg[op_name] = effective
                _send_json(sock, {"ok": True, "loaded_custom_files": sorted(
                    {f for files in loaded_custom_dirs.values() for f in files}
                )})
                continue

            if cmd == "process":
                t0 = time.perf_counter()
                op_name = req.get("operator", "")
                op_fn = get_operator(op_name)
                if op_fn is None:
                    _send_json(sock, {"ok": False, "error": f"Unknown python operator: {op_name}"})
                    continue

                top_annotations = dict(req.get("annotations", {}))
                audio_view = None
                audio_req = req.get("audio")
                if isinstance(audio_req, dict) and audio_req.get("data_b64"):
                    try:
                        raw_pcm = base64.b64decode(audio_req["data_b64"])
                        pcm = np.frombuffer(raw_pcm, dtype=np.int16).copy()
                        ach = int(audio_req.get("channels", 2) or 2)
                        if ach <= 0:
                            ach = 1
                        spc = int(audio_req.get("samples_per_channel", 0) or 0)
                        if spc <= 0:
                            spc = int(pcm.size // ach)
                        usable = spc * ach
                        pcm = pcm[:usable].reshape((spc, ach))
                        audio_view = AudioView(
                            pcm=pcm,
                            sample_rate=int(audio_req.get("sample_rate", 48000) or 48000),
                            channels=ach,
                            timestamp_ns=int(audio_req.get("timestamp_ns", 0) or 0),
                            discontinuity=bool(audio_req.get("discontinuity", False)),
                        )
                    except Exception:
                        audio_view = None
                raw_inputs = req.get("inputs") or []
                input_views = []
                if raw_inputs:
                    for idx, item in enumerate(raw_inputs):
                        iw = int(item["width"])
                        ih = int(item["height"])
                        ich = int(item["channels"])
                        offset = int(item.get("offset", 0))
                        idata_size = int(item["data_size"])
                        iarr = np.frombuffer(
                            shm_map, dtype=np.uint8, count=idata_size, offset=offset
                        )
                        iimg = iarr.reshape((ih, iw, ich)) if ich > 1 else iarr.reshape((ih, iw))
                        input_views.append(
                            InputView(
                                name=str(item.get("name", f"input{idx}")),
                                stream_id=str(item.get("stream_id", "")),
                                frame_id=int(item.get("frame_id", req.get("frame_id", 0))),
                                timestamp_ns=int(item.get("timestamp_ns", 0)),
                                array=iimg,
                                annotations=dict(item.get("annotations", top_annotations)),
                            )
                        )
                    primary = input_views[0]
                    fv = FrameView(
                        frame_id=int(req.get("frame_id", primary.frame_id)),
                        array=primary.array,
                        annotations=top_annotations,
                        stream_id=str(req.get("stream_id", primary.stream_id)),
                        timestamp_ns=int(req.get("timestamp_ns", 0)),
                        inputs=input_views,
                        audio=audio_view,
                    )
                else:
                    w = int(req["width"])
                    h = int(req["height"])
                    ch = int(req["channels"])
                    data_size = int(req["data_size"])
                    arr = np.frombuffer(shm_map, dtype=np.uint8, count=data_size)
                    img = arr.reshape((h, w, ch)) if ch > 1 else arr.reshape((h, w))
                    fid = int(req.get("frame_id", 0))
                    ts = int(req.get("timestamp_ns", 0))
                    sid = str(req.get("stream_id", ""))
                    fv = FrameView(
                        frame_id=fid,
                        array=img,
                        annotations=top_annotations,
                        stream_id=sid,
                        timestamp_ns=ts,
                        inputs=[
                            InputView(
                                name=str(req.get("input_name", "frame")),
                                stream_id=sid,
                                frame_id=fid,
                                timestamp_ns=ts,
                                array=img,
                                annotations=top_annotations,
                            )
                        ],
                        audio=audio_view,
                    )
                try:
                    if op_name in active_instances:
                        out_ann = active_instances[op_name].process(fv)
                    else:
                        out_ann = op_fn(fv, active_cfg.get(op_name, {}))
                    if out_ann is None:
                        out_ann = {}
                    if not isinstance(out_ann, dict):
                        raise TypeError("operator must return an annotations dict")
                    out_ann = dict(out_ann)
                    output_image = None
                    image_payload = out_ann.pop(OUTPUT_IMAGE_KEY, None)
                    if image_payload is not None:
                        if not isinstance(image_payload, dict):
                            raise TypeError("with_image payload must be a dict")
                        arr = np.asarray(image_payload.get("data"))
                        fmt = str(image_payload.get("format", "BGR8")).upper()
                        if fmt not in ("BGR8", "RGB8", "GRAY8"):
                            raise ValueError(f"unsupported output image format: {fmt}")
                        if arr.dtype != np.uint8:
                            raise TypeError("output image must be uint8")
                        if fmt == "GRAY8":
                            if arr.ndim != 2:
                                raise ValueError("GRAY8 output image must be HxW")
                            h, w = int(arr.shape[0]), int(arr.shape[1])
                            ch = 1
                        else:
                            if arr.ndim != 3 or int(arr.shape[2]) != 3:
                                raise ValueError(f"{fmt} output image must be HxWx3")
                            h, w, ch = int(arr.shape[0]), int(arr.shape[1]), 3
                        if h <= 0 or w <= 0:
                            raise ValueError("output image has invalid dimensions")
                        out_offset = int(req.get("output_offset", -1))
                        out_capacity = int(req.get("output_capacity", 0))
                        if out_offset < 0 or out_capacity <= 0:
                            raise RuntimeError("sandbox output slot is not configured")
                        contiguous = np.ascontiguousarray(arr)
                        raw = contiguous.tobytes()
                        if len(raw) > out_capacity:
                            raise ValueError(
                                f"output image exceeds slot capacity ({len(raw)} > {out_capacity})"
                            )
                        if out_offset + len(raw) > len(shm_map):
                            raise RuntimeError("output image exceeds shared memory bounds")
                        shm_map[out_offset:out_offset + len(raw)] = raw
                        output_image = {
                            "offset": out_offset,
                            "width": w,
                            "height": h,
                            "channels": ch,
                            "format": fmt,
                            "data_size": len(raw),
                        }
                    elapsed_us = int((time.perf_counter() - t0) * 1_000_000)
                    resp = {"ok": True, "annotations": out_ann, "timing_us": elapsed_us}
                    if output_image is not None:
                        resp["output_image"] = output_image
                    _send_json(sock, resp)
                except Exception as exc:
                    _send_json(sock, {"ok": False, "error": str(exc)})
                continue

            _send_json(sock, {"ok": False, "error": f"Unknown cmd: {cmd}"})
    finally:
        for inst in list(active_instances.values()):
            try:
                inst.teardown()
            except Exception:
                pass
        active_instances.clear()
        try:
            sock.close()
        except Exception:
            pass
        # Numpy zero-copy views may still reference the mmap at interpreter
        # shutdown; ignore BufferError while tearing down a killed sandbox.
        try:
            shm_map.close()
        except Exception:
            pass
        try:
            os.close(fd)
        except Exception:
            pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
