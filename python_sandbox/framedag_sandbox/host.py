"""FrameDAG Python Sandbox Host (UDS control + POSIX /dev/shm zero-copy)."""
from __future__ import annotations

import argparse
import importlib
import json
import mmap
import os
import socket
import struct
import sys
import time
from typing import Any, Dict

import numpy as np

from framedag_sandbox.sdk import FrameView, get_operator, list_operators


def _load_builtin_operators() -> None:
    for mod_name in (
        "operators.edge_defect_py",
        "operators.color_anomaly_py",
        "operators.sam_segment_py",
        "operators.vggt_reconstruct_py",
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
    args = parser.parse_args()

    _load_builtin_operators()

    shm_path = "/dev/shm/" + args.shm.lstrip("/")
    fd = os.open(shm_path, os.O_RDWR)
    shm_map = mmap.mmap(fd, args.shm_size, mmap.MAP_SHARED, mmap.PROT_READ)

    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(args.socket)

    active_cfg: Dict[str, Any] = {}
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
                if get_operator(op_name) is None:
                    _send_json(sock, {"ok": False, "error": f"Unknown python operator: {op_name}"})
                    continue
                active_cfg[op_name] = req.get("config", {})
                _send_json(sock, {"ok": True})
                continue

            if cmd == "process":
                t0 = time.perf_counter()
                op_name = req.get("operator", "")
                op_fn = get_operator(op_name)
                if op_fn is None:
                    _send_json(sock, {"ok": False, "error": f"Unknown python operator: {op_name}"})
                    continue

                w = int(req["width"])
                h = int(req["height"])
                ch = int(req["channels"])
                data_size = int(req["data_size"])
                arr = np.frombuffer(shm_map, dtype=np.uint8, count=data_size)
                img = arr.reshape((h, w, ch)) if ch > 1 else arr.reshape((h, w))

                fv = FrameView(
                    frame_id=int(req.get("frame_id", 0)),
                    array=img,
                    annotations=dict(req.get("annotations", {})),
                )
                try:
                    out_ann = op_fn(fv, active_cfg.get(op_name, {}))
                    elapsed_us = int((time.perf_counter() - t0) * 1_000_000)
                    _send_json(sock, {"ok": True, "annotations": out_ann, "timing_us": elapsed_us})
                except Exception as exc:
                    _send_json(sock, {"ok": False, "error": str(exc)})
                continue

            _send_json(sock, {"ok": False, "error": f"Unknown cmd: {cmd}"})
    finally:
        sock.close()
        shm_map.close()
        os.close(fd)
    return 0


if __name__ == "__main__":
    sys.exit(main())
