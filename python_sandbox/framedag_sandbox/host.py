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

from framedag_sandbox.sdk import (
    OUTPUT_IMAGE_KEY,
    AudioView,
    FrameView,
    InputView,
    get_operator,
    list_operators,
)


def _load_custom_operators(operator_dir: str) -> List[str]:
    """Load user custom operator .py files from operator_dir.

    Each file is executed as an isolated module; operators register themselves
    through the @operator decorator from framedag_sandbox.sdk.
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
        "operators.sam_segment_py",
        "operators.vggt_reconstruct_py",
        "operators.fourdgs_reconstruct_py",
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
    loaded_custom_dirs: Dict[str, List[str]] = {}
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

            if cmd == "configure":
                op_name = req.get("operator", "")
                cfg = req.get("config", {})
                if not isinstance(cfg, dict):
                    cfg = {}
                op_dir = str(cfg.get("operator_dir", "") or "")
                if op_dir:
                    try:
                        if op_dir not in loaded_custom_dirs:
                            loaded_custom_dirs[op_dir] = _load_custom_operators(op_dir)
                    except Exception as exc:  # noqa: BLE001
                        _send_json(sock, {"ok": False, "error": str(exc)})
                        continue
                if get_operator(op_name) is None:
                    _send_json(sock, {"ok": False, "error": f"Unknown python operator: {op_name}"})
                    continue
                active_cfg[op_name] = cfg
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
