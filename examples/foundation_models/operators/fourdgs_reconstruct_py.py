# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""4D Gaussian Splatting (4DGS) dynamic reconstruction operator.

Supports two input modes on top of the isolated Python sandbox:

* ``single_view``: a monocular video (moving or fixed camera).  Camera poses
  come from a ``cameras_path`` file, inline ``cameras`` or VGGT pose
  estimation (``pose_mode = "vggt"``).
* ``multi_view``: two or more synchronized camera videos (or multi-stream DAG
  input views).  Poses come from a calibrated dataset file or VGGT.

The operator optimizes a set of Gaussians with time-conditioned Fourier
trajectories (positions + colors) using the differentiable CUDA Gaussian
rasterizer from ``gsplat``.  It writes a static point cloud/GLB (canonical
time), an animated 4D Gaussian artifact (``framedag.4dgs.v1``), camera poses
JSON, a novel-view preview MP4 and a GT-vs-render contact sheet, emits a
canonical Event v1 ``inference.reconstruction`` event and returns
``annotations["reconstruction"]`` compatible with the 3D/4D Studio viewer.

Heavy optional dependencies (torch, gsplat, opencv, imageio, plyfile) are
imported lazily so the base NumPy-only sandbox still works without them.
"""

from __future__ import annotations

import base64
import contextlib
import json
import math
import os
import struct
import sys
import time
from typing import Any, Dict, List, Optional, Sequence, Tuple

import numpy as np

from framedag_sandbox.sdk import emit_event, operator

_STATE: Dict[str, Dict[str, Any]] = {}


# ---------------------------------------------------------------------------
# Small utility helpers
# ---------------------------------------------------------------------------

def _bgr_to_rgb(arr: np.ndarray) -> np.ndarray:
    if arr.ndim == 2:
        return np.stack([arr, arr, arr], axis=-1).astype(np.uint8)
    if arr.ndim != 3:
        raise ValueError(f"unsupported image shape: {arr.shape}")
    if arr.shape[2] == 1:
        return np.repeat(arr.astype(np.uint8), 3, axis=2)
    if arr.shape[2] >= 3:
        return np.ascontiguousarray(arr[:, :, :3][:, :, ::-1])
    raise ValueError(f"unsupported channel count: {arr.shape[2]}")


def _resolve_device(config: Dict[str, Any]) -> str:
    import torch

    requested = str(config.get("device", "auto")).lower()
    if requested == "auto":
        return "cuda" if torch.cuda.is_available() else "cpu"
    if requested.startswith("cuda") and not torch.cuda.is_available():
        raise RuntimeError("4DGS requires CUDA for the gsplat rasterizer but CUDA is unavailable")
    return requested


def _resolve_output_dir(config: Dict[str, Any]) -> str:
    out = (
        config.get("output_dir")
        or os.environ.get("FRAMEDAG_4DGS_OUTPUT_DIR")
        or "/tmp/framedag_4dgs_output"
    )
    os.makedirs(out, exist_ok=True)
    return out


def _sanitize(value: str) -> str:
    return "".join(c if c.isalnum() or c in "-_." else "_" for c in str(value))


def _look_at_target(viewmats: np.ndarray) -> np.ndarray:
    """Least-squares intersection of camera optical axes (world coords)."""
    A = np.zeros((3, 3), dtype=np.float64)
    b = np.zeros(3, dtype=np.float64)
    eye = np.eye(3, dtype=np.float64)
    for vm in viewmats.reshape(-1, 4, 4):
        R = vm[:3, :3].astype(np.float64)
        t = vm[:3, 3].astype(np.float64)
        C = -R.T @ t
        f = R.T @ np.array([0.0, 0.0, 1.0])  # camera +z axis in world
        n = np.linalg.norm(f)
        if n < 1e-8:
            continue
        f /= n
        P = eye - np.outer(f, f)
        A += P
        b += P @ C
    try:
        target = np.linalg.solve(A + 1e-6 * eye, b)
        if not np.isfinite(target).all():
            raise np.linalg.LinAlgError
    except np.linalg.LinAlgError:
        centers = [-vm[:3, :3].T @ vm[:3, 3] for vm in viewmats.reshape(-1, 4, 4)]
        target = np.mean(centers, axis=0)
    return target.astype(np.float32)


def _write_ply(path: str, points: np.ndarray, colors: Optional[np.ndarray]) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    pts = np.asarray(points, dtype=np.float32).reshape(-1, 3)
    n = int(pts.shape[0])
    cols = np.asarray(colors) if colors is not None else None
    if cols is not None:
        cols = cols.reshape(-1, 3)
        if cols.shape[0] != n:
            cols = None
    with open(path, "w", encoding="utf-8") as f:
        f.write("ply\nformat ascii 1.0\n")
        f.write(f"element vertex {n}\n")
        f.write("property float x\nproperty float y\nproperty float z\n")
        f.write("property uchar red\nproperty uchar green\nproperty uchar blue\n")
        f.write("end_header\n")
        for i in range(n):
            x, y, z = pts[i]
            if cols is not None:
                r, g, b = cols[i]
            else:
                r, g, b = 168, 168, 168
            f.write(f"{float(x):.6f} {float(y):.6f} {float(z):.6f} {int(r)} {int(g)} {int(b)}\n")


def _write_glb(path: str, points: np.ndarray, colors: Optional[np.ndarray]) -> None:
    """Write a self-contained glTF 2.0 binary (GLB) point-cloud scene."""
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    pts = np.asarray(points, dtype=np.float32).reshape(-1, 3)
    n = int(pts.shape[0])
    if colors is not None:
        cols = np.asarray(colors, dtype=np.float32).reshape(-1, 3)
        if cols.shape[0] != n:
            cols = np.full((n, 3), 168.0, dtype=np.float32)
        if cols.max() > 1.5:
            cols = cols / 255.0
        cols = np.clip(cols, 0.0, 1.0)
    else:
        cols = np.full((n, 3), 0.65, dtype=np.float32)
    pts = np.ascontiguousarray(pts, dtype="<f4")
    cols = np.ascontiguousarray(cols, dtype="<f4")
    pos_bytes = pts.tobytes()
    col_bytes = cols.tobytes()
    bin_data = pos_bytes + col_bytes
    bin_pad = (-len(bin_data)) % 4
    if bin_pad:
        bin_data += b"\x00" * bin_pad
    min_v = [float(v) for v in pts.min(axis=0)] if n else [0.0, 0.0, 0.0]
    max_v = [float(v) for v in pts.max(axis=0)] if n else [0.0, 0.0, 0.0]
    gltf = {
        "asset": {"version": "2.0", "generator": "FrameDAG 4DGS"},
        "scene": 0,
        "scenes": [{"name": "4DGS Reconstruction", "nodes": [0]}],
        "nodes": [{"name": "fourdgs_point_cloud", "mesh": 0}],
        "meshes": [
            {
                "name": "point_cloud",
                "primitives": [
                    {"attributes": {"POSITION": 0, "COLOR_0": 1}, "mode": 0}
                ],
            }
        ],
        "accessors": [
            {
                "bufferView": 0,
                "componentType": 5126,
                "count": n,
                "type": "VEC3",
                "min": min_v,
                "max": max_v,
            },
            {"bufferView": 1, "componentType": 5126, "count": n, "type": "VEC3"},
        ],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": len(pos_bytes), "target": 34962},
            {"buffer": 0, "byteOffset": len(pos_bytes), "byteLength": len(col_bytes), "target": 34962},
        ],
        "buffers": [{"byteLength": len(bin_data)}],
        "extras": {"frameDAGPointCount": n},
    }
    json_bytes = json.dumps(gltf, separators=(",", ":")).encode("utf-8")
    json_pad = (-len(json_bytes)) % 4
    if json_pad:
        json_bytes += b" " * json_pad
    total_len = 12 + 8 + len(json_bytes) + 8 + len(bin_data)
    with open(path, "wb") as f:
        f.write(struct.pack("<4sII", b"glTF", 2, total_len))
        f.write(struct.pack("<II", len(json_bytes), 0x4E4F534A))
        f.write(json_bytes)
        f.write(struct.pack("<II", len(bin_data), 0x004E4942))
        f.write(bin_data)


def _write_cameras_json(
    path: str,
    frame_ids: Sequence[int],
    extrinsics: Any,
    intrinsics: Any,
    input_h: int,
    input_w: int,
    view_meta: Optional[List[Dict[str, Any]]] = None,
    times: Optional[Sequence[float]] = None,
    extra: Optional[Dict[str, Any]] = None,
) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    payload: Dict[str, Any] = {
        "schema": "framedag.cameras.v1",
        "coordinateSystem": "opencv-world-to-camera",
        "frameIds": list(frame_ids),
        "extrinsics": extrinsics,
        "intrinsics": intrinsics,
        "imageSize": [int(input_h), int(input_w)],
        "convention": "pinhole",
    }
    if times is not None:
        payload["times"] = [float(t) for t in times]
    if view_meta:
        payload["inputNames"] = [str(m.get("name", "")) for m in view_meta]
        payload["streamIds"] = [str(m.get("stream_id", "")) for m in view_meta]
    if extra:
        payload.update(extra)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(payload, f, ensure_ascii=False, indent=2)


# ---------------------------------------------------------------------------
# Video loading and camera parsing
# ---------------------------------------------------------------------------

def _read_video_frames(
    path: str,
    num_frames: int,
    target_hw: Tuple[int, int],
) -> Tuple[np.ndarray, Tuple[int, int], float]:
    """Sample evenly spaced RGB frames from a video file.

    Returns ``(frames [T,H,W,3] float32 in [0,1], source_hw, fps)``.
    """
    import cv2

    if not os.path.isfile(path):
        raise FileNotFoundError(f"4DGS video not found: {path}")
    cap = cv2.VideoCapture(path)
    if not cap.isOpened():
        raise RuntimeError(f"cannot open video: {path}")
    frames: List[np.ndarray] = []
    try:
        while True:
            ok, frame = cap.read()
            if not ok:
                break
            frames.append(frame)
    finally:
        cap.release()
    if not frames:
        raise RuntimeError(f"video has no decodable frames: {path}")
    src_h, src_w = int(frames[0].shape[0]), int(frames[0].shape[1])
    fps = 24.0
    try:
        cap = cv2.VideoCapture(path)
        fps_v = float(cap.get(cv2.CAP_PROP_FPS) or 0.0)
        cap.release()
        if fps_v > 0.5:
            fps = fps_v
    except Exception:
        pass
    total = len(frames)
    count = max(1, min(int(num_frames), total))
    if total == count:
        indices = list(range(total))
    else:
        indices = np.linspace(0, total - 1, count).round().astype(int).tolist()
    out_h, out_w = int(target_hw[0]), int(target_hw[1])
    sampled = []
    for idx in indices:
        im = _bgr_to_rgb(frames[idx])
        if im.shape[0] != out_h or im.shape[1] != out_w:
            im = cv2.resize(im, (out_w, out_h), interpolation=cv2.INTER_AREA)
        sampled.append(im.astype(np.float32) / 255.0)
    return np.stack(sampled), (src_h, src_w), fps


def _temporal_frames(config: Dict[str, Any], default: int = 12) -> int:
    raw = config.get("temporal_frames")
    if raw is None or int(raw or 0) <= 0:
        raw = config.get("num_frames", default)
    return max(1, int(raw or default))


def _has_video_config(config: Dict[str, Any]) -> bool:
    vps = config.get("video_paths")
    if isinstance(vps, dict) and len(vps) > 0:
        return True
    if isinstance(vps, (list, tuple)) and len(vps) > 0:
        return True
    if isinstance(vps, str) and vps.strip():
        return True
    vp = config.get("video_path")
    return isinstance(vp, str) and bool(vp.strip())


def _frames_from_videos(config: Dict[str, Any], mode: str) -> Tuple[np.ndarray, List[Tuple[int, int]], List[float], List[str]]:
    video_paths = config.get("video_paths")
    if isinstance(video_paths, (list, tuple, dict)) and len(video_paths) == 0:
        video_paths = None
    if isinstance(video_paths, str) and not video_paths.strip():
        video_paths = None
    video_path = config.get("video_path")
    if isinstance(video_path, str) and not video_path.strip():
        video_path = None
    if video_paths is None and video_path is not None:
        if isinstance(video_path, str):
            video_paths = [video_path]
        elif isinstance(video_path, (list, tuple)):
            video_paths = list(video_path)
    if video_paths is None:
        raise ValueError("video_path or video_paths is required in offline demo mode")
    if isinstance(video_paths, str):
        video_paths = [video_paths]
    if isinstance(video_paths, dict):
        view_order = config.get("view_order") or list(video_paths.keys())
        view_names = [str(k) for k in view_order]
        video_paths = [str(video_paths[k]) for k in view_order]
    else:
        video_paths = [str(p) for p in video_paths]
        view_names = [str(x) for x in (config.get("view_names") or [f"view{i}" for i in range(len(video_paths))])]
    if mode == "single_view" and len(video_paths) != 1:
        raise ValueError("single_view mode expects exactly one video path")
    if mode == "multi_view" and len(video_paths) < 2:
        raise ValueError("multi_view mode expects at least two video paths")
    num_frames = max(1, _temporal_frames(config, 12))
    train_size = config.get("train_size") or config.get("image_size") or 128
    if isinstance(train_size, (list, tuple)):
        H, W = int(train_size[0]), int(train_size[1])
    else:
        H = W = int(train_size)
    per_view = []
    source_sizes: List[Tuple[int, int]] = []
    fpses: List[float] = []
    for p in video_paths:
        arr, src_hw, fps = _read_video_frames(p, num_frames, (H, W))
        per_view.append(arr)
        source_sizes.append(src_hw)
        fpses.append(fps)
    T = min(a.shape[0] for a in per_view)
    V = len(per_view)
    if T < 2:
        raise ValueError("4DGS needs at least 2 temporal frames")
    # [T,V,H,W,3]
    frames = np.stack([a[:T] for a in per_view], axis=1)
    return frames, source_sizes, fpses, view_names


def _normalize_k(K: np.ndarray, src_hw: Tuple[int, int], dst_hw: Tuple[int, int]) -> np.ndarray:
    src_h, src_w = src_hw
    dst_h, dst_w = dst_hw
    sx = float(dst_w) / max(1.0, float(src_w))
    sy = float(dst_h) / max(1.0, float(src_h))
    out = K.astype(np.float64).copy()
    out[0, :] *= sx
    out[1, :] *= sy
    return out.astype(np.float32)


def _fill_w2c_4x4(extr_3x4: np.ndarray) -> np.ndarray:
    out = np.tile(np.eye(4, dtype=np.float32)[None], (extr_3x4.shape[0], 1, 1))
    out[:, :3, :] = extr_3x4.astype(np.float32)
    return out


def _blender_c2w_to_cv_w2c(c2w: np.ndarray) -> np.ndarray:
    conv = np.diag([1.0, -1.0, -1.0, 1.0]).astype(np.float64)
    c2w_cv = c2w.astype(np.float64) @ conv
    w2c = np.linalg.inv(c2w_cv)
    return w2c.astype(np.float32)


def _parse_framedag_cameras(
    data: Dict[str, Any],
    T: int,
    V: int,
    mode: str,
    dst_hw: Tuple[int, int],
) -> Tuple[np.ndarray, np.ndarray, Optional[List[float]]]:
    extr = np.asarray(data.get("extrinsics"), dtype=np.float32)
    if extr.ndim == 2:
        extr = extr[None]
    if extr.shape[-2:] == (4, 4):
        extr = extr[:, :3, :]
    if extr.shape[-2:] != (3, 4):
        raise ValueError(f"framedag.cameras.v1 extrinsics must be [S,3,4], got {extr.shape}")
    S = extr.shape[0]
    intr_raw = data.get("intrinsics")
    if intr_raw is None:
        raise ValueError("framedag.cameras.v1 requires intrinsics")
    intr = np.asarray(intr_raw, dtype=np.float32)
    if intr.ndim == 2:
        intr = intr[None]
    img_size = data.get("imageSize")
    if isinstance(img_size, (list, tuple)) and len(img_size) >= 2:
        src_hw = (int(img_size[0]), int(img_size[1]))
    else:
        src_hw = dst_hw
    Ks = np.stack([_normalize_k(intr[i], src_hw, dst_hw) for i in range(intr.shape[0])], axis=0)
    # Broadcast K if only one provided.
    if Ks.shape[0] == 1 and S > 1:
        Ks = np.repeat(Ks, S, axis=0)
    times_raw = data.get("times") if isinstance(data.get("times"), list) else None
    sampled_times: Optional[List[float]] = None
    if mode == "single_view" and V == 1 and S > 0 and S != T:
        idxs = np.linspace(0, S - 1, T).round().astype(int).tolist()
        extr = extr[idxs]
        if Ks.shape[0] == S:
            Ks = Ks[idxs]
        if times_raw is not None and len(times_raw) == S:
            sampled_times = [float(times_raw[i]) for i in idxs]
        S = T
    if S == T * V and T * V > 0:
        viewmats = _fill_w2c_4x4(extr).reshape(T, V, 4, 4)
        Kout = Ks.reshape(T, V, 3, 3) if Ks.shape[0] == T * V else np.broadcast_to(Ks[0], (T, V, 3, 3)).copy()
    elif S == V and mode == "multi_view":
        vm_v = _fill_w2c_4x4(extr)
        viewmats = np.broadcast_to(vm_v[None], (T, V, 4, 4)).copy()
        Kout = np.broadcast_to(Ks[:V][None], (T, V, 3, 3)).copy()
    elif S == T and T > 1 and (V == 1 or mode == "single_view"):
        vm_t = _fill_w2c_4x4(extr)
        viewmats = np.broadcast_to(vm_t[:, None], (T, V, 4, 4)).copy()
        Kout = np.broadcast_to(Ks[:T, None], (T, V, 3, 3)).copy()
    elif S == V:
        vm_v = _fill_w2c_4x4(extr)
        viewmats = np.broadcast_to(vm_v[None], (T, V, 4, 4)).copy()
        Kout = np.broadcast_to(Ks[:V][None], (T, V, 3, 3)).copy()
    elif S == T:
        vm_t = _fill_w2c_4x4(extr)
        viewmats = np.broadcast_to(vm_t[:, None], (T, V, 4, 4)).copy()
        Kout = np.broadcast_to(Ks[:T, None], (T, V, 3, 3)).copy()
    else:
        raise ValueError(
            f"camera count {S} cannot be mapped to T={T} frames and V={V} views"
        )
    times = sampled_times
    if times is None and isinstance(data.get("times"), list) and len(data["times"]) == T:
        times = [float(x) for x in data["times"]]
    return viewmats.astype(np.float32), Kout.astype(np.float32), times


def _parse_nerf_transforms(
    data: Dict[str, Any],
    T: int,
    V: int,
    dst_hw: Tuple[int, int],
    source_sizes: List[Tuple[int, int]],
    config: Dict[str, Any],
) -> Tuple[np.ndarray, np.ndarray, Optional[List[float]]]:
    frames = data.get("frames")
    if not isinstance(frames, list) or not frames:
        raise ValueError("NeRF transforms file has no frames")
    Nf = len(frames)
    idx_cfg = config.get("camera_frame_indices")
    if isinstance(idx_cfg, list) and len(idx_cfg) == T:
        idxs = [int(i) for i in idx_cfg]
    elif Nf == T:
        idxs = list(range(T))
    else:
        idxs = np.linspace(0, Nf - 1, T).round().astype(int).tolist()
    fov_x = data.get("camera_angle_x")
    if fov_x is None:
        fov_x = config.get("camera_angle_x")
    if fov_x is None:
        raise ValueError("NeRF transforms require camera_angle_x")
    fov_x = float(fov_x)
    src_hw = source_sizes[0] if source_sizes else dst_hw
    src_h, src_w = src_hw
    f0 = 0.5 * float(src_w) / math.tan(0.5 * fov_x)
    K0 = np.array([[f0, 0.0, src_w / 2.0], [0.0, f0, src_h / 2.0], [0.0, 0.0, 1.0]], dtype=np.float32)
    K = _normalize_k(K0, src_hw, dst_hw)
    extr = []
    for i in idxs:
        fr = frames[i]
        M = np.asarray(fr.get("transform_matrix"), dtype=np.float32)
        if M.shape != (4, 4):
            raise ValueError("NeRF transform_matrix must be 4x4")
        extr.append(_blender_c2w_to_cv_w2c(M)[:3, :])
    extr = np.stack(extr, axis=0)
    viewmats = np.broadcast_to(_fill_w2c_4x4(extr)[:, None], (T, V, 4, 4)).copy()
    Kout = np.broadcast_to(K[None, None], (T, V, 3, 3)).copy()
    times = None
    if config.get("use_dataset_time", True) and isinstance(frames[idxs[0]].get("time"), (int, float)):
        raw = [float(frames[i].get("time", 0.0)) for i in idxs]
        lo, hi = min(raw), max(raw)
        if hi > lo:
            times = [(x - lo) / (hi - lo) for x in raw]
        else:
            times = list(np.linspace(0.0, 1.0, T))
    return viewmats.astype(np.float32), Kout.astype(np.float32), times


def _parse_multiview_meta(
    data: Dict[str, Any],
    T: int,
    V: int,
    dst_hw: Tuple[int, int],
    source_sizes: List[Tuple[int, int]],
    config: Dict[str, Any],
) -> Tuple[np.ndarray, np.ndarray, Optional[List[float]]]:
    mats = data.get("camera_matrices")
    if not isinstance(mats, list) or len(mats) < V:
        raise ValueError("multi-view meta requires at least V camera_matrices")
    az8 = data.get("azimuths_8")
    vid_az = data.get("video_view_azimuths")
    selected: List[np.ndarray] = []
    if isinstance(az8, list) and isinstance(vid_az, list) and len(vid_az) == V and len(mats) == len(az8):
        for az in vid_az:
            try:
                idx = int(az8.index(az))
            except ValueError:
                idx = 0
            selected.append(np.asarray(mats[idx], dtype=np.float32))
    else:
        selected = [np.asarray(mats[i], dtype=np.float32) for i in range(V)]
    extr = np.stack([_blender_c2w_to_cv_w2c(M)[:3, :] for M in selected], axis=0)
    src_hw = source_sizes[0] if source_sizes else dst_hw
    src_h, src_w = src_hw
    focal_px = config.get("focal_px")
    if focal_px is not None and float(focal_px) <= 0:
        focal_px = None
    fov_deg = config.get("fov_deg")
    if focal_px is not None:
        # focal_px is expressed at the source video resolution (or focal_ref_width when provided).
        ref_w = float(config.get("focal_ref_width", src_w) or src_w)
        f_src = float(focal_px) * (float(src_w) / ref_w)
    elif fov_deg is not None:
        f_src = 0.5 * float(src_w) / math.tan(math.radians(float(fov_deg)) / 2.0)
    elif data.get("fx") is not None:
        f_src = float(data["fx"])
    else:
        f_src = 1.1 * float(src_w)
    K0 = np.array([[f_src, 0.0, src_w / 2.0], [0.0, f_src, src_h / 2.0], [0.0, 0.0, 1.0]], dtype=np.float32)
    K = _normalize_k(K0, src_hw, dst_hw)
    viewmats = np.broadcast_to(_fill_w2c_4x4(extr)[None], (T, V, 4, 4)).copy()
    Kout = np.broadcast_to(K[None, None], (T, V, 3, 3)).copy()
    times = None
    if times is None and isinstance(data.get("times"), list) and len(data["times"]) == T:
        times = [float(x) for x in data["times"]]
    return viewmats.astype(np.float32), Kout.astype(np.float32), times


def _estimate_cameras_vggt(
    frames: np.ndarray,
    mode: str,
    config: Dict[str, Any],
) -> Tuple[np.ndarray, np.ndarray]:
    """Estimate pinhole cameras with VGGT (single-view sequence or multi-view time 0)."""
    import torch
    from PIL import Image

    model_path = (
        config.get("vggt_model_path")
        or os.environ.get("FRAMEDAG_VGGT_MODEL_PATH")
        or "/opt/framedag-models/vggt-1b/model.safetensors"
    )
    code_dir = (
        config.get("vggt_code_dir")
        or os.environ.get("FRAMEDAG_VGGT_CODE_DIR")
        or "/opt/framedag-models/vggt-src"
    )
    if not os.path.isfile(model_path):
        raise FileNotFoundError(f"VGGT checkpoint not found for pose estimation: {model_path}")
    if not os.path.isdir(code_dir):
        raise FileNotFoundError(f"VGGT source directory not found: {code_dir}")
    if code_dir not in sys.path:
        sys.path.insert(0, code_dir)
    from safetensors.torch import load_file
    from vggt.models.vggt import VGGT
    from vggt.utils.load_fn import load_and_preprocess_images
    from vggt.utils.pose_enc import pose_encoding_to_extri_intri

    T, V, H, W, _ = frames.shape
    if mode == "multi_view":
        imgs = [frames[0, v] for v in range(V)]
    else:
        imgs = [frames[t, 0] for t in range(T)]
    with contextlib.ExitStack() as stack:
        tmp_dir = stack.enter_context(__import__("tempfile").TemporaryDirectory(prefix="framedag_4dgs_vggt_"))
        paths = []
        for i, im in enumerate(imgs):
            p = os.path.join(tmp_dir, f"view_{i}.png")
            Image.fromarray((np.clip(im, 0, 1) * 255).astype(np.uint8), mode="RGB").save(p)
            paths.append(p)
        device = _resolve_device(config)
        model = VGGT()
        state = load_file(model_path, device="cpu")
        if isinstance(state, dict) and "state_dict" in state:
            state = state["state_dict"]
        model.load_state_dict(state, strict=True)
        model = model.to(device).eval()
        images = load_and_preprocess_images(paths, mode=str(config.get("vggt_preprocess_mode", "pad"))).to(device)
        if images.ndim == 3:
            images = images.unsqueeze(0)
        autocast_ctx = contextlib.nullcontext()
        if device.startswith("cuda"):
            autocast_ctx = torch.amp.autocast(device_type="cuda", dtype=torch.bfloat16)
        with torch.inference_mode(), autocast_ctx:
            preds = model(images)
        extr, intr = pose_encoding_to_extri_intri(preds["pose_enc"].float().cpu(), image_size_hw=(518, 518))
        extr = extr[0].numpy()  # [S,3,4]
        intr = intr[0].numpy()  # [S,3,3]
        del preds, images
        if device.startswith("cuda"):
            torch.cuda.empty_cache()
    Ks = np.stack([_normalize_k(intr[i], (518, 518), (H, W)) for i in range(intr.shape[0])], axis=0).astype(np.float32)
    if mode == "multi_view":
        viewmats = np.broadcast_to(_fill_w2c_4x4(extr)[None], (T, V, 4, 4)).copy()
        Kout = np.broadcast_to(Ks[None], (T, V, 3, 3)).copy()
    else:
        viewmats = np.broadcast_to(_fill_w2c_4x4(extr)[:, None], (T, 1, 4, 4)).copy()
        Kout = np.broadcast_to(Ks[:, None], (T, 1, 3, 3)).copy()
    return viewmats.astype(np.float32), Kout.astype(np.float32)


def _load_cameras(
    config: Dict[str, Any],
    frames: np.ndarray,
    mode: str,
    source_sizes: List[Tuple[int, int]],
) -> Tuple[np.ndarray, np.ndarray, Optional[List[float]]]:
    T, V, H, W, _ = frames.shape
    dst_hw = (H, W)
    cams = config.get("cameras")
    cams_path = config.get("cameras_path")
    data = None
    if isinstance(cams, dict):
        data = cams
    elif cams_path:
        if not os.path.isfile(str(cams_path)):
            raise FileNotFoundError(f"4DGS cameras file not found: {cams_path}")
        with open(str(cams_path), "r", encoding="utf-8") as f:
            data = json.load(f)
    if isinstance(data, dict):
        try:
            if data.get("schema") == "framedag.cameras.v1":
                return _parse_framedag_cameras(data, T, V, mode, dst_hw)
            if isinstance(data.get("frames"), list):
                return _parse_nerf_transforms(data, T, V, dst_hw, source_sizes, config)
            if isinstance(data.get("camera_matrices"), list):
                return _parse_multiview_meta(data, T, V, dst_hw, source_sizes, config)
            raise ValueError("unrecognized cameras JSON layout")
        except Exception as exc:
            if str(config.get("pose_mode", "auto")).lower() == "vggt":
                pass
            else:
                raise ValueError(f"failed to parse 4DGS cameras: {exc}") from exc
    pose_mode = str(config.get("pose_mode", "auto")).lower()
    if pose_mode in ("auto", "vggt"):
        viewmats, Ks = _estimate_cameras_vggt(frames, mode, config)
        return viewmats, Ks, None
    raise ValueError("no cameras supplied; provide cameras_path/cameras or use pose_mode='vggt'")


# ---------------------------------------------------------------------------
# Gaussian initialization
# ---------------------------------------------------------------------------

def _auto_scene_bounds(viewmats: np.ndarray, config: Dict[str, Any]) -> Tuple[np.ndarray, np.ndarray]:
    sb = config.get("scene_bounds")
    if isinstance(sb, (list, tuple)) and len(sb) == 2:
        mn = np.asarray(sb[0], dtype=np.float32).reshape(3)
        mx = np.asarray(sb[1], dtype=np.float32).reshape(3)
        return np.minimum(mn, mx), np.maximum(mn, mx)
    target = _look_at_target(viewmats)
    centers = []
    for vm in viewmats.reshape(-1, 4, 4):
        R = vm[:3, :3]
        t = vm[:3, 3]
        centers.append(-R.T @ t)
    dists = [float(np.linalg.norm(c - target)) for c in centers]
    dist = float(np.median(dists)) if dists else 2.0
    half = max(0.25, 0.55 * dist)
    return (target - half).astype(np.float32), (target + half).astype(np.float32)


def _foreground_masks(frames: np.ndarray, bg: np.ndarray, threshold: float) -> np.ndarray:
    diff = np.abs(frames - bg.reshape(1, 1, 1, 1, 3)).max(axis=-1)
    return diff > float(threshold)


def _init_visual_hull(
    frames: np.ndarray,
    viewmats: np.ndarray,
    Ks: np.ndarray,
    bg: np.ndarray,
    config: Dict[str, Any],
    device: str,
) -> Tuple[np.ndarray, np.ndarray, float]:
    import torch
    import torch.nn.functional as F

    T, V, H, W, _ = frames.shape
    threshold = float(config.get("foreground_threshold", 0.08))
    masks = _foreground_masks(frames, bg, threshold)  # [T,V,H,W]
    ti = int(config.get("init_time_index", 0) or 0)
    ti = max(0, min(T - 1, ti))
    frame_t = torch.from_numpy(frames[ti]).to(device)  # [V,H,W,3]
    mask_t = torch.from_numpy(masks[ti]).to(device)
    vm_t = torch.from_numpy(viewmats[ti]).to(device)
    K_t = torch.from_numpy(Ks[ti]).to(device)
    R = vm_t[:, :3, :3]
    tv = vm_t[:, :3, 3]

    def carve(bmin: np.ndarray, bmax: np.ndarray, G: int):
        xs = np.linspace(float(bmin[0]), float(bmax[0]), G)
        ys = np.linspace(float(bmin[1]), float(bmax[1]), G)
        zs = np.linspace(float(bmin[2]), float(bmax[2]), G)
        grid = np.stack(np.meshgrid(xs, ys, zs, indexing="ij"), axis=-1).reshape(-1, 3)
        pts = torch.from_numpy(grid.astype(np.float32)).to(device)
        occ = torch.ones(pts.shape[0], dtype=torch.bool, device=device)
        chunk = 160000
        for start in range(0, pts.shape[0], chunk):
            p = pts[start : start + chunk]
            pc = torch.einsum("vij,pj->vpi", R, p) + tv[:, None, :]  # [V,P,3]
            z = pc[..., 2]
            uvh = torch.einsum("vij,vpj->vpi", K_t, pc)
            uv = uvh[..., :2] / torch.where(z.abs() > 1e-6, z, torch.ones_like(z))[..., None]
            u = uv[..., 0]
            v = uv[..., 1]
            valid = (z > 0.01) & (u >= 0) & (u <= W - 1) & (v >= 0) & (v <= H - 1)
            ui = u.round().long().clamp(0, W - 1)
            vi = v.round().long().clamp(0, H - 1)
            ok_chunk = torch.ones(p.shape[0], dtype=torch.bool, device=device)
            for vv in range(V):
                ok_chunk &= mask_t[vv][vi[vv], ui[vv]] & valid[vv]
            occ[start : start + chunk] = ok_chunk
        occ_grid = occ.reshape(G, G, G)
        return grid, occ, occ_grid

    sb = config.get("scene_bounds")
    if isinstance(sb, (list, tuple)) and len(sb) == 2:
        bmin = np.asarray(sb[0], dtype=np.float32)
        bmax = np.asarray(sb[1], dtype=np.float32)
    else:
        bmin, bmax = _auto_scene_bounds(viewmats[ti], config)
    # Coarse pass to find occupied bbox.
    coarse_G = int(config.get("hull_coarse_grid", 40) or 40)
    grid_c, occ_c, occ_cg = carve(bmin, bmax, coarse_G)
    if int(occ_cg.sum().item()) < 8:
        # Fall back to volume initialization if carving collapses.
        return _init_volume(frames, viewmats, Ks, bg, config, device)
    occupied_pts = grid_c[occ_c.reshape(-1).cpu().numpy()]
    lo = occupied_pts.min(axis=0)
    hi = occupied_pts.max(axis=0)
    pad = np.maximum((hi - lo) * 0.12, (bmax - bmin) / max(8, coarse_G) * 0.5)
    bmin2 = np.maximum(bmin, lo - pad).astype(np.float32)
    bmax2 = np.minimum(bmax, hi + pad).astype(np.float32)
    fine_G = int(config.get("hull_grid", 64) or 64)
    grid_f, occ_f, occ_fg = carve(bmin2, bmax2, fine_G)
    if int(occ_fg.sum().item()) < 8:
        return _init_volume(frames, viewmats, Ks, bg, config, device)
    occ_f = occ_f.reshape(fine_G, fine_G, fine_G)
    kernel = torch.ones((1, 1, 3, 3, 3), device=device)
    cnt = F.conv3d(occ_f.float()[None, None], kernel, padding=1)[0, 0]
    surface = occ_f & (cnt < 27)
    if int(surface.sum().item()) < 8:
        surface = occ_f
    idx = surface.reshape(-1).nonzero().squeeze(1)
    max_n = int(config.get("num_gaussians", 4000) or 4000)
    if idx.numel() > max_n:
        gen = torch.Generator(device=device).manual_seed(int(config.get("seed", 0) or 0))
        idx = idx[torch.randperm(idx.numel(), device=device, generator=gen)[:max_n]]
    init = grid_f[idx.cpu().numpy()].astype(np.float32)

    # Colors sampled from every view where the point projects onto the foreground mask.
    with torch.no_grad():
        pt = torch.from_numpy(init).to(device)
        rgbs = []
        vals = []
        gen = torch.Generator(device=device).manual_seed(1)
        for vv in range(V):
            Rm = vm_t[vv, :3, :3]
            tvv = vm_t[vv, :3, 3]
            Kk = K_t[vv]
            pc = pt @ Rm.T + tvv
            uvh = pc @ Kk.T
            z = pc[:, 2]
            u = uvh[:, 0] / z.clamp(min=1e-6)
            v = uvh[:, 1] / z.clamp(min=1e-6)
            ui = u.round().long().clamp(0, W - 1)
            vi = v.round().long().clamp(0, H - 1)
            inside = (z > 0.01) & (u >= 0) & (u < W - 1) & (v >= 0) & (v < H - 1)
            ok = inside & (mask_t[vv][vi, ui] > 0)
            c = frame_t[vv][vi, ui]
            rgbs.append(c)
            vals.append(ok)
        rgbs_t = torch.stack(rgbs)  # [V,N,3]
        valid_t = torch.stack(vals)  # [V,N]
        wsum = valid_t.float().sum(0).clamp(min=1.0)
        col = (rgbs_t * valid_t.float()[..., None]).sum(0) / wsum[:, None]
        fg_mask = mask_t
        if int(fg_mask.sum().item()) > 0:
            fg_col = (frame_t * fg_mask[..., None].float()).sum((0, 1, 2)) / fg_mask.sum()
        else:
            fg_col = torch.tensor([0.6, 0.6, 0.6], device=device)
        col = torch.where((wsum > 0)[:, None], col, fg_col[None])
    spacing = float(np.mean([(bmax2[i] - bmin2[i]) / max(1, fine_G - 1) for i in range(3)]))
    init_scale = spacing * float(config.get("init_scale_factor", 1.5) or 1.5)
    return init, col.cpu().numpy().astype(np.float32), init_scale


def _init_volume(
    frames: np.ndarray,
    viewmats: np.ndarray,
    Ks: np.ndarray,
    bg: np.ndarray,
    config: Dict[str, Any],
    device: str,
) -> Tuple[np.ndarray, np.ndarray, float]:
    import torch

    T, V, H, W, _ = frames.shape
    seed = int(config.get("seed", 0) or 0)
    rng = np.random.default_rng(seed)
    bmin, bmax = _auto_scene_bounds(viewmats, config)
    extent = np.maximum(bmax - bmin, 1e-3)
    center = 0.5 * (bmin + bmax)
    half_x, half_y = 0.5 * extent[0], 0.5 * extent[1]
    N = int(config.get("num_gaussians", 4000) or 4000)
    floor_frac = float(config.get("floor_fraction", 0.0) or 0.0)
    parts = []
    if floor_frac > 0:
        n_floor = int(N * min(0.95, max(0.0, floor_frac)))
        r = np.sqrt(rng.random(n_floor)) * 0.94 * min(half_x, half_y)
        th = rng.random(n_floor) * 2.0 * math.pi
        floor_z = config.get("floor_z")
        z = np.full(n_floor, float(bmin[2] if floor_z is None else floor_z))
        parts.append(np.stack([center[0] + r * np.cos(th), center[1] + r * np.sin(th), z], axis=-1))
        N_vol = N - n_floor
    else:
        N_vol = N
    if N_vol > 0:
        r = np.sqrt(rng.random(N_vol)) * 0.78 * min(half_x, half_y)
        th = rng.random(N_vol) * 2.0 * math.pi
        z_lo = bmin[2] + 0.04 * extent[2]
        z_hi = bmin[2] + 0.92 * extent[2]
        z = z_lo + rng.random(N_vol) * max(1e-4, z_hi - z_lo)
        parts.append(np.stack([center[0] + r * np.cos(th), center[1] + r * np.sin(th), z], axis=-1))
    init = np.concatenate(parts, axis=0).astype(np.float32)

    frames_t = torch.from_numpy(frames).to(device)
    vm_t = torch.from_numpy(viewmats).to(device)
    K_t = torch.from_numpy(Ks).to(device)
    masks = _foreground_masks(frames, bg, float(config.get("foreground_threshold", 0.06)))
    fg_frames = torch.from_numpy(masks).to(device)
    with torch.no_grad():
        pt = torch.from_numpy(init).to(device)
        cols_sum = torch.zeros((pt.shape[0], 3), device=device)
        wsum = torch.zeros((pt.shape[0],), device=device)
        for ti in range(T):
            for vv in range(V):
                Rm = vm_t[ti, vv, :3, :3]
                tvv = vm_t[ti, vv, :3, 3]
                Kk = K_t[ti, vv]
                pc = pt @ Rm.T + tvv
                uvh = pc @ Kk.T
                z = pc[:, 2]
                u = uvh[:, 0] / z.clamp(min=1e-6)
                v = uvh[:, 1] / z.clamp(min=1e-6)
                ui = u.round().long().clamp(0, W - 1)
                vi = v.round().long().clamp(0, H - 1)
                inside = (z > 0.01) & (u >= 0) & (u < W - 1) & (v >= 0) & (v < H - 1)
                c = frames_t[ti, vv][vi, ui]
                # Weight bright/foreground colors; dark background samples are ignored.
                bright = c.max(dim=-1).values > 0.18
                ok = inside & bright & (fg_frames[ti, vv][vi, ui] > 0)
                cols_sum += c * ok.float()[:, None]
                wsum += ok.float()
        fallback = torch.tensor([0.75, 0.78, 0.82], device=device)
        if int((wsum > 0).sum().item()) > 0:
            # Mean of sampled foreground colors and a light neutral fallback blend.
            mean_fg = (cols_sum / wsum.clamp(min=1)[:, None])[wsum > 0].mean(0)
        else:
            mean_fg = fallback
        col = cols_sum / wsum.clamp(min=1)[:, None]
        col = torch.where((wsum > 0)[:, None], col, mean_fg[None])
    init_scale = float(config.get("init_scale") or max(0.01, float(np.max(extent)) * 0.013))
    return init, col.cpu().numpy().astype(np.float32), init_scale


def _read_init_ply(path: str) -> Tuple[np.ndarray, np.ndarray]:
    try:
        from plyfile import PlyData

        ply = PlyData.read(path)
        v = ply["vertex"].data
        pts = np.stack([v["x"], v["y"], v["z"]], axis=-1).astype(np.float32)
        if "red" in v.dtype.names:
            cols = np.stack([v["red"], v["green"], v["blue"]], axis=-1).astype(np.float32) / 255.0
        else:
            cols = np.full_like(pts, 0.6)
        return pts, cols
    except Exception:
        pass
    pts = []
    cols = []
    with open(path, "r", encoding="utf-8") as f:
        header = True
        has_color = False
        for line in f:
            if header:
                if line.startswith("property uchar red"):
                    has_color = True
                if line.strip() == "end_header":
                    header = False
                continue
            parts = line.split()
            if len(parts) < 3:
                continue
            pts.append([float(parts[0]), float(parts[1]), float(parts[2])])
            if has_color and len(parts) >= 6:
                cols.append([float(parts[3]) / 255.0, float(parts[4]) / 255.0, float(parts[5]) / 255.0])
            else:
                cols.append([0.6, 0.6, 0.6])
    return np.asarray(pts, dtype=np.float32), np.asarray(cols, dtype=np.float32)


# ---------------------------------------------------------------------------
# 4D Gaussian training / rendering
# ---------------------------------------------------------------------------

def _time_basis(t: Any, device: str):
    import torch

    tt = torch.as_tensor(t, dtype=torch.float32, device=device)
    return torch.stack(
        [
            tt - 0.5,
            (tt - 0.5) ** 2 - 1.0 / 12.0,
            torch.sin(2.0 * math.pi * tt),
            torch.cos(2.0 * math.pi * tt),
            torch.sin(4.0 * math.pi * tt),
            torch.cos(4.0 * math.pi * tt),
        ],
        dim=-1,
    )


class _FourDGaussianModel:
    """Lightweight container for base + time-conditioned Gaussian attributes."""

    def __init__(self, init_xyz: np.ndarray, init_colors: np.ndarray, init_scale: float, device: str):
        import torch

        self.n = int(init_xyz.shape[0])
        self.means = torch.nn.Parameter(torch.from_numpy(init_xyz).to(device).float())
        self.log_scales = torch.nn.Parameter(
            torch.full((self.n, 3), math.log(max(1e-4, float(init_scale))), device=device)
        )
        q = torch.zeros((self.n, 4), device=device)
        q[:, 0] = 1.0
        self.quats = torch.nn.Parameter(q)
        self.opacities = torch.nn.Parameter(torch.full((self.n,), 1.5, device=device))
        safe_col = np.clip(init_colors, 0.02, 0.98)
        self.colors = torch.nn.Parameter(torch.logit(torch.from_numpy(safe_col).to(device)))
        self.dxyz = torch.nn.Parameter(torch.zeros((self.n, 6, 3), device=device))
        self.dcolor = torch.nn.Parameter(torch.zeros((self.n, 6, 3), device=device))

    def parameters(self):
        return [
            self.means,
            self.log_scales,
            self.quats,
            self.opacities,
            self.colors,
            self.dxyz,
            self.dcolor,
        ]

    def evaluate(self, basis_vec):
        import torch

        xyz = self.means + torch.einsum("k,nkc->nc", basis_vec, self.dxyz)
        rgb = (self.colors + torch.einsum("k,nkc->nc", basis_vec, self.dcolor)).sigmoid()
        scales = self.log_scales.exp()
        opacities = self.opacities.sigmoid()
        return xyz, rgb, scales, opacities


def _render_views(
    xyz,
    quats,
    scales,
    opacities,
    colors,
    viewmats,
    Ks,
    W: int,
    H: int,
    bg_tensor,
):
    from gsplat import rasterization

    V = int(viewmats.shape[0])
    col = colors[None].expand(V, colors.shape[0], 3).contiguous()
    img, alpha, _ = rasterization(
        xyz,
        quats,
        scales,
        opacities,
        col,
        viewmats,
        Ks,
        int(W),
        int(H),
        packed=True,
        render_mode="RGB",
    )
    return img + (1.0 - alpha) * bg_tensor.view(1, 1, 1, 3)


def _train_4dgs(
    frames: np.ndarray,
    viewmats: np.ndarray,
    Ks: np.ndarray,
    times: List[float],
    bg: np.ndarray,
    init_xyz: np.ndarray,
    init_cols: np.ndarray,
    init_scale: float,
    config: Dict[str, Any],
    device: str,
):
    import torch

    T, V, H, W, _ = frames.shape
    frames_t = torch.from_numpy(frames).to(device)
    vm_t = torch.from_numpy(viewmats).to(device)
    K_t = torch.from_numpy(Ks).to(device)
    bg_t = torch.from_numpy(bg.astype(np.float32)).to(device)
    model = _FourDGaussianModel(init_xyz, init_cols, init_scale, device)
    basis = _time_basis(times, device)  # [T,6]
    iterations = max(1, int(config.get("iterations", 240) or 240))
    lr_cfg = config.get("learning_rates") if isinstance(config.get("learning_rates"), dict) else {}
    lrs = {
        "means": float(lr_cfg.get("means", 1.0e-3)),
        "scales": float(lr_cfg.get("scales", 5.0e-3)),
        "quats": float(lr_cfg.get("quats", 2.0e-3)),
        "opacities": float(lr_cfg.get("opacities", 0.05)),
        "colors": float(lr_cfg.get("colors", 0.03)),
        "deform_xyz": float(lr_cfg.get("deform_xyz", 0.015)),
        "deform_color": float(lr_cfg.get("deform_color", 0.03)),
    }
    opt = torch.optim.Adam(
        [
            {"params": [model.means], "lr": lrs["means"]},
            {"params": [model.log_scales], "lr": lrs["scales"]},
            {"params": [model.quats], "lr": lrs["quats"]},
            {"params": [model.opacities], "lr": lrs["opacities"]},
            {"params": [model.colors], "lr": lrs["colors"]},
            {"params": [model.dxyz], "lr": lrs["deform_xyz"]},
            {"params": [model.dcolor], "lr": lrs["deform_color"]},
        ]
    )
    max_supervise = int(config.get("max_supervise_times", 16) or 16)
    verbose = bool(config.get("verbose", False))
    t0 = time.time()
    loss_curve: List[Dict[str, Any]] = []
    last_loss = 0.0
    for it in range(iterations):
        if T <= max_supervise:
            tis = list(range(T))
        else:
            tis = sorted(torch.randperm(T)[:max_supervise].tolist())
        total = 0.0
        for ti in tis:
            xyz, rgb, scales, opacities = model.evaluate(basis[ti])
            pred = _render_views(
                xyz,
                model.quats,
                scales,
                opacities,
                rgb,
                vm_t[ti],
                K_t[ti],
                W,
                H,
                bg_t,
            )
            loss = (pred - frames_t[ti]).abs().mean()
            total = total + loss
        loss = total / max(1, len(tis))
        reg_w = float(config.get("deform_regularization", 1.0e-4) or 0.0)
        if reg_w > 0:
            loss = loss + reg_w * (model.dxyz.pow(2).mean() + model.dcolor.pow(2).mean())
        opt.zero_grad(set_to_none=True)
        loss.backward()
        opt.step()
        last_loss = float(loss.detach().item())
        if it == 0 or (it + 1) % max(1, iterations // 6) == 0 or it == iterations - 1:
            loss_curve.append(
                {
                    "iteration": it,
                    "loss": round(last_loss, 6),
                    "elapsed_ms": int((time.time() - t0) * 1000),
                }
            )
            if verbose:
                print(f"[4dgs] iter={it} loss={last_loss:.6f}", flush=True)
    return model, basis, loss_curve, last_loss, int((time.time() - t0) * 1000)


def _encode_b64(arr: np.ndarray) -> str:
    return base64.b64encode(np.ascontiguousarray(arr).tobytes()).decode("ascii")


def _export_four_d_json(
    model: _FourDGaussianModel,
    times_train: List[float],
    bounds: Tuple[np.ndarray, np.ndarray],
    bg: np.ndarray,
    mode: str,
    path: str,
    config: Dict[str, Any],
    T: int,
    V: int,
) -> Dict[str, Any]:
    import torch

    device = str(model.means.device)
    keyframes = max(2, int(config.get("export_keyframes", 16) or 16))
    k_times = np.linspace(0.0, 1.0, keyframes)
    kf_payload = []
    with torch.no_grad():
        _, _, scales, opacities = model.evaluate(torch.zeros(6, device=device))
        for t in k_times:
            b = _time_basis(float(t), device)
            xyz, rgb, _, _ = model.evaluate(b)
            pos_f32 = xyz.detach().cpu().numpy().astype("<f4")
            col_u8 = np.clip(rgb.detach().cpu().numpy() * 255.0, 0, 255).astype(np.uint8)
            kf_payload.append(
                {
                    "time": round(float(t), 6),
                    "positions": _encode_b64(pos_f32),
                    "colors": _encode_b64(col_u8),
                }
            )
        scales_np = scales.detach().cpu().numpy().astype("<f4")
        opac_np = opacities.detach().cpu().numpy().astype("<f4")
    payload = {
        "schema": "framedag.4dgs.v1",
        "mode": mode,
        "frame_count": int(T),
        "view_count": int(V),
        "num_gaussians": int(model.n),
        "keyframe_count": int(keyframes),
        "times": [round(float(x), 6) for x in k_times],
        "sourceTimes": [round(float(x), 6) for x in times_train],
        "bounds": [[float(x) for x in bounds[0]], [float(x) for x in bounds[1]]],
        "background": [float(x) for x in bg],
        "encoding": {
            "positions": "base64-float32-le",
            "colors": "base64-uint8",
            "scales": "base64-float32-le",
            "opacities": "base64-float32-le",
        },
        "scales": _encode_b64(scales_np),
        "opacities": _encode_b64(opac_np),
        "keyframes": kf_payload,
    }
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:
        json.dump(payload, f, separators=(",", ":"))
    return {"schema": "framedag.4dgs.v1", "num_gaussians": int(model.n), "keyframes": int(keyframes)}


def _look_at_opencv(eye: np.ndarray, target: np.ndarray, up: np.ndarray) -> np.ndarray:
    fwd = target - eye
    fn = np.linalg.norm(fwd)
    if fn < 1e-8:
        fwd = np.array([0.0, 0.0, 1.0])
    else:
        fwd = fwd / fn
    right = np.cross(fwd, up)
    rn = np.linalg.norm(right)
    if rn < 1e-6:
        right = np.array([1.0, 0.0, 0.0])
    else:
        right = right / rn
    down = np.cross(fwd, right)
    R = np.stack([right, down, fwd], axis=0)
    t = -R @ eye
    vm = np.eye(4, dtype=np.float32)
    vm[:3, :3] = R.astype(np.float32)
    vm[:3, 3] = t.astype(np.float32)
    return vm


def _write_video(path: str, frames_rgb: List[np.ndarray], fps: int) -> bool:
    if not frames_rgb:
        return False
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    try:
        import imageio.v2 as imageio

        # Prefer LGPL/permissive encoders. libx264 is GPL and only used when
        # explicitly opted in via FRAMEDAG_ALLOW_GPL_ENCODERS=1.
        codecs = []
        gpl = os.environ.get("FRAMEDAG_ALLOW_GPL_ENCODERS", "").lower()
        if gpl in ("1", "true", "yes", "on"):
            codecs.append("libx264")
        codecs.extend(["libopenh264", "mpeg4"])
        for codec in codecs:
            try:
                with imageio.get_writer(
                    path,
                    fps=int(fps),
                    codec=codec,
                    quality=8,
                    macro_block_size=1,
                    pixelformat="yuv420p",
                ) as writer:
                    for fr in frames_rgb:
                        writer.append_data(np.ascontiguousarray(fr))
                return True
            except Exception:
                continue
    except Exception:
        pass
    try:
        import cv2

        h, w = frames_rgb[0].shape[:2]
        fourcc = cv2.VideoWriter_fourcc(*"mp4v")
        writer = cv2.VideoWriter(path, fourcc, float(fps), (w, h))
        if not writer.isOpened():
            return False
        for fr in frames_rgb:
            writer.write(cv2.cvtColor(np.ascontiguousarray(fr), cv2.COLOR_RGB2BGR))
        writer.release()
        return True
    except Exception:
        return False


def _render_preview_and_contact(
    model: _FourDGaussianModel,
    frames: np.ndarray,
    viewmats: np.ndarray,
    Ks: np.ndarray,
    times: List[float],
    bg: np.ndarray,
    output_dir: str,
    prefix: str,
    mode: str,
    config: Dict[str, Any],
    device: str,
) -> Tuple[str, str, Dict[str, Any]]:
    import torch

    T, V, H, W, _ = frames.shape
    frames_t = torch.from_numpy(frames).to(device)
    bg_t = torch.from_numpy(bg.astype(np.float32)).to(device)
    vm_t = torch.from_numpy(viewmats).to(device)
    K_t = torch.from_numpy(Ks).to(device)
    preview_path = os.path.join(output_dir, f"{prefix}_preview.mp4")
    contact_path = os.path.join(output_dir, f"{prefix}_contact.jpg")
    stats: Dict[str, Any] = {}

    # Contact sheet: GT vs prediction at representative times and views.
    try:
        import cv2

        chosen_t = sorted({0, T // 2, T - 1})
        rows = []
        with torch.no_grad():
            for ti in chosen_t:
                b = _time_basis(times[ti], device)
                xyz, rgb, scales, opacities = model.evaluate(b)
                pred = _render_views(
                    xyz, model.quats, scales, opacities, rgb, vm_t[ti], K_t[ti], W, H, bg_t
                )
                gt = frames_t[ti]
                # Show up to 4 views, each as (GT on top, prediction below).
                vv = min(V, 4)
                cells_gt = [gt[i] for i in range(vv)]
                cells_pr = [pred[i].clamp(0, 1) for i in range(vv)]
                if V > vv:
                    # For single-view / many time samples this branch is not used.
                    pass
                row_gt = torch.cat(cells_gt, dim=1)
                row_pr = torch.cat(cells_pr, dim=1)
                rows.append(torch.cat([row_gt, row_pr], dim=0))
        grid = torch.cat(rows, dim=1).clamp(0, 1).cpu().numpy()
        grid_u8 = (grid * 255).astype(np.uint8)
        cv2.imwrite(contact_path, cv2.cvtColor(grid_u8, cv2.COLOR_RGB2BGR))
        stats["contact_sheet"] = contact_path
    except Exception as exc:
        stats["contact_error"] = str(exc)

    # Preview video: single-view replays the source camera trajectory; multi-view
    # renders all synchronized views in a tiled grid while time is interpolated.
    # An additional novel-view orbit preview can be enabled when desired.
    try:
        import cv2

        preview_size = int(config.get("preview_size", 256) or 256)
        preview_fps = int(config.get("preview_fps", 16) or 16)
        preview_seconds = float(config.get("preview_seconds", 4.0) or 4.0)
        num_preview = max(8, int(preview_seconds * preview_fps))
        time_cycles = float(config.get("preview_time_cycles", 1.0) or 1.0)
        target = _look_at_target(viewmats)
        centers = []
        for vm in viewmats.reshape(-1, 4, 4):
            Rm = vm[:3, :3]
            tm = vm[:3, 3]
            centers.append(-Rm.T @ tm)
        centers = np.stack(centers)
        ups = [-vm[1, :3] for vm in viewmats.reshape(-1, 4, 4)]
        up = np.mean(np.stack(ups), axis=0).astype(np.float64)
        un = np.linalg.norm(up)
        up = np.array([0.0, 0.0, 1.0]) if un < 1e-6 else up / un
        preview_frames: List[np.ndarray] = []
        preview_kind = "multi_view_grid"
        with torch.no_grad():
            if mode == "single_view":
                preview_kind = "source_frames"
                # Replay each monocular training frame rendered by the 4D Gaussians.
                repeats = max(1, int(math.ceil(num_preview / max(1, T))))
                for i in range(num_preview):
                    ti = (i // repeats) % T
                    b = _time_basis(float(times[ti]), device)
                    xyz, rgb, scales, opacities = model.evaluate(b)
                    img = _render_views(
                        xyz,
                        model.quats,
                        scales,
                        opacities,
                        rgb,
                        vm_t[ti],
                        K_t[ti],
                        W,
                        H,
                        bg_t,
                    )
                    cell = img[0].clamp(0, 1).cpu().numpy()
                    cell = cv2.resize((cell * 255).astype(np.uint8), (preview_size, preview_size), interpolation=cv2.INTER_AREA)
                    preview_frames.append(cell)
            else:
                preview_kind = "multi_view_grid"
                tile = preview_size
                subset = list(range(min(V, 4)))
                cols = 2 if len(subset) > 1 else 1
                rows = max(1, int(math.ceil(len(subset) / cols)))
                for i in range(num_preview):
                    t_norm = ((i / num_preview) * time_cycles) % 1.0
                    b = _time_basis(float(t_norm), device)
                    xyz, rgb, scales, opacities = model.evaluate(b)
                    img = _render_views(
                        xyz,
                        model.quats,
                        scales,
                        opacities,
                        rgb,
                        vm_t[0],
                        K_t[0],
                        W,
                        H,
                        bg_t,
                    )
                    bg_u8 = np.clip(bg * 255.0, 0, 255).astype(np.uint8)
                    canvas = np.zeros((rows * tile, cols * tile, 3), dtype=np.uint8)
                    canvas[:, :] = bg_u8[None, None, :]
                    for j, v in enumerate(subset):
                        cell = img[v].clamp(0, 1).cpu().numpy()
                        cell = cv2.resize((cell * 255).astype(np.uint8), (tile, tile), interpolation=cv2.INTER_AREA)
                        rr, cc = divmod(j, cols)
                        canvas[rr * tile : (rr + 1) * tile, cc * tile : (cc + 1) * tile] = cell
                    preview_frames.append(canvas)
        ok = _write_video(preview_path, preview_frames, preview_fps)
        stats["preview_written"] = bool(ok)
        stats["preview_frames"] = num_preview
        stats["preview_fps"] = preview_fps
        stats["preview_size"] = preview_size
        stats["preview_kind"] = preview_kind

        # Optional novel-view orbit preview.
        if bool(config.get("generate_orbit_preview", False)):
            radii = np.linalg.norm(centers - target[None], axis=1)
            radius = float(config.get("preview_radius") or max(float(np.median(radii)), 0.2))
            elev = config.get("preview_elevation_deg")
            if elev is None:
                rel = centers - target[None]
                zcomp = rel @ up
                elevs = np.degrees(np.arcsin(np.clip(zcomp / np.maximum(radii, 1e-6), -1.0, 1.0)))
                elev = float(np.clip(np.median(elevs), 10.0, 75.0))
            else:
                elev = float(elev)
            elev_rad = math.radians(elev)
            e1 = np.cross(up, np.array([1.0, 0.0, 0.0]))
            if np.linalg.norm(e1) < 1e-3:
                e1 = np.cross(up, np.array([0.0, 1.0, 0.0]))
            e1 = e1 / np.linalg.norm(e1)
            e2 = np.cross(up, e1)
            K0 = Ks[0, 0]
            f_prev = float(K0[0, 0]) / max(1.0, float(W)) * preview_size
            K_prev = torch.tensor(
                [[f_prev, 0.0, preview_size / 2.0], [0.0, f_prev, preview_size / 2.0], [0.0, 0.0, 1.0]],
                dtype=torch.float32,
                device=device,
            )[None]
            orbit_frames: List[np.ndarray] = []
            with torch.no_grad():
                for i in range(num_preview):
                    theta = 2.0 * math.pi * i / num_preview
                    eye = (
                        target.astype(np.float64)
                        + radius * math.cos(elev_rad) * (math.cos(theta) * e1 + math.sin(theta) * e2)
                        + radius * math.sin(elev_rad) * up
                    )
                    vm_prev = _look_at_opencv(eye, target.astype(np.float64), up)
                    vm_tensor = torch.from_numpy(vm_prev[None]).to(device)
                    t_norm = ((i / num_preview) * time_cycles) % 1.0
                    b = _time_basis(float(t_norm), device)
                    xyz, rgb, scales, opacities = model.evaluate(b)
                    img = _render_views(
                        xyz,
                        model.quats,
                        scales,
                        opacities,
                        rgb,
                        vm_tensor,
                        K_prev,
                        preview_size,
                        preview_size,
                        bg_t,
                    )
                    orbit_frames.append((img[0].clamp(0, 1).cpu().numpy() * 255).astype(np.uint8))
            orbit_path = os.path.join(output_dir, f"{prefix}_orbit.mp4")
            if _write_video(orbit_path, orbit_frames, preview_fps):
                stats["orbit_video"] = orbit_path
                stats["orbit_frames"] = num_preview
    except Exception as exc:
        stats["preview_error"] = str(exc)
        preview_path = preview_path if os.path.exists(preview_path) else ""
    return preview_path, contact_path if os.path.exists(contact_path) else "", stats


# ---------------------------------------------------------------------------
# Main reconstruction orchestration
# ---------------------------------------------------------------------------

def _detect_background(frames: np.ndarray, config: Dict[str, Any]) -> np.ndarray:
    bg_cfg = config.get("background", "auto")
    if isinstance(bg_cfg, (list, tuple)) and len(bg_cfg) >= 3:
        return np.asarray(bg_cfg[:3], dtype=np.float32)
    if isinstance(bg_cfg, str):
        low = bg_cfg.lower()
        if low == "white":
            return np.ones(3, dtype=np.float32)
        if low == "black":
            return np.zeros(3, dtype=np.float32)
    # Auto: sample image border pixels' median color.
    border = np.concatenate(
        [
            frames[:, :, 0, :, :].reshape(-1, 3),
            frames[:, :, -1, :, :].reshape(-1, 3),
            frames[:, :, :, 0, :].reshape(-1, 3),
            frames[:, :, :, -1, :].reshape(-1, 3),
        ],
        axis=0,
    )
    med = np.median(border, axis=0).astype(np.float32)
    if float(med.mean()) > 0.85:
        return np.ones(3, dtype=np.float32)
    if float(med.mean()) < 0.12:
        return np.zeros(3, dtype=np.float32)
    return med


def _reconstruct_frames(
    frames: np.ndarray,
    view_meta: List[Dict[str, Any]],
    frame_ids: List[int],
    config: Dict[str, Any],
    mode: str,
    source_sizes: List[Tuple[int, int]],
    fps_list: Optional[List[float]] = None,
) -> Tuple[Dict[str, Any], Dict[str, Any]]:
    """Run 4DGS on ``frames [T,V,H,W,3]`` and export artifacts/events."""
    import torch

    t0 = time.perf_counter()
    T, V, H, W, _ = frames.shape
    if mode == "single_view" and V != 1:
        raise ValueError(f"single_view expects V=1, got {V}")
    if mode == "multi_view" and V < 2:
        raise ValueError(f"multi_view expects V>=2, got {V}")
    device = _resolve_device(config)
    if not device.startswith("cuda"):
        raise RuntimeError("4DGS needs a CUDA device (gsplat rasterizer); set device='cuda'")
    torch.manual_seed(int(config.get("seed", 0) or 0))
    np.random.seed(int(config.get("seed", 0) or 0))

    viewmats, Ks, camera_times = _load_cameras(config, frames, mode, source_sizes)
    bg = _detect_background(frames, config)
    if camera_times is not None:
        times = [float(x) for x in camera_times]
    elif isinstance(config.get("times"), list) and len(config["times"]) == T:
        times = [float(x) for x in config["times"]]
    else:
        times = [float(x) for x in np.linspace(0.0, 1.0, T)]
    # Normalize time to [0,1].
    tmin, tmax = min(times), max(times)
    if tmax > tmin:
        times = [(x - tmin) / (tmax - tmin) for x in times]
    else:
        times = list(np.linspace(0.0, 1.0, T))

    init_mode = str(config.get("init_mode", "auto")).lower()
    num_gaussians = int(config.get("num_gaussians", 4000) or 4000)
    if init_mode == "ply" or (init_mode == "auto" and config.get("init_ply")):
        ply_path = config.get("init_ply")
        if not ply_path or not os.path.isfile(str(ply_path)):
            raise FileNotFoundError(f"init_ply not found: {ply_path}")
        init_xyz, init_cols = _read_init_ply(str(ply_path))
        if init_xyz.shape[0] > num_gaussians:
            idx = np.random.choice(init_xyz.shape[0], size=num_gaussians, replace=False)
            init_xyz, init_cols = init_xyz[idx], init_cols[idx]
        init_scale = float(config.get("init_scale") or 0.02)
    elif init_mode in ("visual_hull", "auto") and mode == "multi_view":
        init_xyz, init_cols, init_scale = _init_visual_hull(frames, viewmats, Ks, bg, config, device)
    else:
        if init_mode == "auto" and mode == "single_view" and float(config.get("floor_fraction", 0.0) or 0.0) <= 0.0:
            # Default single-view init uses floor + volume sampling if bounds hint is absent.
            config = dict(config)
            if "floor_fraction" not in config and "scene_bounds" in config:
                config["floor_fraction"] = 0.55
        init_xyz, init_cols, init_scale = _init_volume(frames, viewmats, Ks, bg, config, device)
    if init_xyz.shape[0] < 32:
        raise RuntimeError("4DGS initialization produced too few Gaussians")
    if int(config.get("num_gaussians", 0) or 0) > 0 and init_xyz.shape[0] > num_gaussians:
        idx = np.random.choice(init_xyz.shape[0], size=num_gaussians, replace=False)
        init_xyz, init_cols = init_xyz[idx], init_cols[idx]

    model, basis, loss_curve, final_loss, train_ms = _train_4dgs(
        frames, viewmats, Ks, times, bg, init_xyz, init_cols, init_scale, config, device
    )

    output_dir = _resolve_output_dir(config)
    prefix_cfg = config.get("output_prefix")
    if prefix_cfg:
        prefix = _sanitize(str(prefix_cfg))
    else:
        id0 = frame_ids[0] if frame_ids else 0
        prefix = f"fourdgs_{mode}_{id0}"
    ply_path = os.path.join(output_dir, f"{prefix}.ply")
    glb_path = os.path.join(output_dir, f"{prefix}.glb")
    cam_path = os.path.join(output_dir, f"{prefix}_cameras.json")
    json_path = os.path.join(output_dir, f"{prefix}_4d.json")

    # Static canonical point cloud at middle time for existing 3D viewer.
    with torch.no_grad():
        mid_b = _time_basis(0.5, device)
        mid_xyz, mid_rgb, _, _ = model.evaluate(mid_b)
        mid_xyz_np = mid_xyz.detach().cpu().numpy().astype(np.float32)
        mid_rgb_u8 = np.clip(mid_rgb.detach().cpu().numpy() * 255.0, 0, 255).astype(np.uint8)
    _write_ply(ply_path, mid_xyz_np, mid_rgb_u8)
    glb_written = False
    if config.get("export_glb", True):
        _write_glb(glb_path, mid_xyz_np, mid_rgb_u8)
        glb_written = True

    bounds = _auto_scene_bounds(viewmats if mode == "single_view" else viewmats[0], config)
    four_d_info = _export_four_d_json(model, times, bounds, bg, mode, json_path, config, T, V)

    # Camera poses JSON (all source views/times; [T*V,3,4] flattened with explicit metadata).
    extr_flat = viewmats[:, :, :3, :].reshape(-1, 3, 4)
    K_flat = Ks.reshape(-1, 3, 3)
    cam_extras = {
        "mode": mode,
        "frameCount": int(T),
        "viewCount": int(V),
        "viewNames": [
            str(view_meta[v].get("name", f"view{v}")) if v < len(view_meta) else f"view{v}"
            for v in range(V)
        ],
        "sourceTimes": [round(float(x), 6) for x in times],
        "cameraLayout": "time_major",
    }
    _write_cameras_json(
        cam_path,
        [int(x) for x in range(extr_flat.shape[0])],
        extr_flat.tolist(),
        K_flat.tolist(),
        H,
        W,
        view_meta,
        times=times,
        extra=cam_extras,
    )

    preview_path = ""
    contact_path = ""
    preview_stats: Dict[str, Any] = {}
    if config.get("generate_preview", True):
        preview_path, contact_path, preview_stats = _render_preview_and_contact(
            model, frames, viewmats, Ks, times, bg, output_dir, prefix, mode, config, device
        )
    if config.get("save_checkpoint", False):
        try:
            torch.save(
                {"state": {k: v.detach().cpu() for k, v in model.__dict__.items() if isinstance(v, torch.nn.Parameter)}, "times": times, "mode": mode},
                os.path.join(output_dir, f"{prefix}_ckpt.pt"),
            )
        except Exception:
            pass

    elapsed_ms = int((time.perf_counter() - t0) * 1000)
    views = view_meta
    if len(views) != V:
        views = [
            {"name": f"view{v}", "stream_id": "", "frame_id": int(frame_ids[0] if frame_ids else 0), "timestamp_ns": 0}
            for v in range(V)
        ]
    result: Dict[str, Any] = {
        "algorithm": "4dgs",
        "model": "4dgs-gsplat-fourier",
        "mode": mode,
        "frame_count": int(T),
        "view_count": int(V),
        "frame_ids": [int(x) for x in frame_ids],
        "views": views,
        "stream_ids": [str(v.get("stream_id", "")) for v in views],
        "input_names": [str(v.get("name", "")) for v in views],
        "input_size": [int(H), int(W)],
        "times": [round(float(x), 6) for x in times],
        "num_gaussians": int(model.n),
        "point_cloud": {
            "path": ply_path,
            "glb_path": glb_path if glb_written else "",
            "sampled_points": int(model.n),
            "total_valid_points": int(model.n),
            "canonical_time": 0.5,
        },
        "camera_poses": {
            "path": cam_path,
            "schema": "framedag.cameras.v1",
            "frame_count": int(T * V),
            "mode": mode,
            "view_count": int(V),
            "frame_count_time": int(T),
        },
        "four_d_gaussians": {
            "path": json_path,
            "schema": four_d_info["schema"],
            "keyframes": int(four_d_info["keyframes"]),
            "num_gaussians": int(four_d_info["num_gaussians"]),
        },
        "preview_video": {
            "path": preview_path,
            "mime_type": "video/mp4",
            "fps": int(preview_stats.get("preview_fps", 0) or 0),
            "frames": int(preview_stats.get("preview_frames", 0) or 0),
            "size": int(preview_stats.get("preview_size", 0) or 0),
            "kind": str(preview_stats.get("preview_kind", "")),
            "orbit_path": str(preview_stats.get("orbit_video", "")),
        },
        "contact_sheet": contact_path,
        "background": [float(x) for x in bg],
        "scene_bounds": [[float(x) for x in bounds[0]], [float(x) for x in bounds[1]]],
        "loss": round(float(final_loss), 6),
        "loss_curve": loss_curve,
        "device": device,
        "dtype": "fp32",
        "training_ms": int(train_ms),
        "elapsed_ms": int(elapsed_ms),
        "iterations": int(config.get("iterations", 240) or 240),
        "init_mode": init_mode,
        "extrinsics": viewmats[0, :, :3, :].tolist(),
        "intrinsics": Ks[0].tolist(),
    }
    # Also provide view-0 first-frame 3x4/3x3 for Deck/UI compatibility.
    result["depth_stats"] = []
    # Clean up large GPU tensors.
    del model
    if device.startswith("cuda"):
        torch.cuda.empty_cache()
    return result, preview_stats


def _event_from_result(
    annotations: Dict[str, Any],
    result: Dict[str, Any],
    prefix_key: str,
) -> None:
    pc = result.get("point_cloud", {}) or {}
    cam = result.get("camera_poses", {}) or {}
    fd = result.get("four_d_gaussians", {}) or {}
    prev = result.get("preview_video", {}) or {}
    artifacts: List[Dict[str, Any]] = []
    if pc.get("path"):
        artifacts.append(
            {
                "kind": "point_cloud",
                "path": pc["path"],
                "mimeType": "application/x-ply",
                "metadata": {"sampled_points": pc.get("sampled_points", 0), "canonical_time": 0.5},
            }
        )
    if pc.get("glb_path"):
        artifacts.append(
            {
                "kind": "glb",
                "path": pc["glb_path"],
                "mimeType": "model/gltf-binary",
                "metadata": {"sampled_points": pc.get("sampled_points", 0)},
            }
        )
    if cam.get("path"):
        artifacts.append(
            {
                "kind": "camera_poses",
                "path": cam["path"],
                "mimeType": "application/json",
                "metadata": {"frame_count": cam.get("frame_count", 0), "mode": result.get("mode", "")},
            }
        )
    if fd.get("path"):
        artifacts.append(
            {
                "kind": "four_d_gaussians",
                "path": fd["path"],
                "mimeType": "application/json",
                "metadata": {
                    "schema": fd.get("schema", ""),
                    "keyframes": fd.get("keyframes", 0),
                    "num_gaussians": fd.get("num_gaussians", 0),
                    "mode": result.get("mode", ""),
                },
            }
        )
    if prev.get("path"):
        artifacts.append(
            {
                "kind": "preview_video",
                "path": prev["path"],
                "mimeType": "video/mp4",
                "metadata": {
                    "fps": prev.get("fps", 0),
                    "frames": prev.get("frames", 0),
                    "mode": result.get("mode", ""),
                },
            }
        )
    if result.get("contact_sheet"):
        artifacts.append(
            {
                "kind": "contact_sheet",
                "path": result["contact_sheet"],
                "mimeType": "image/jpeg",
                "metadata": {"mode": result.get("mode", "")},
            }
        )
    mode = str(result.get("mode", "single_view"))
    tags = ["reconstruction", "4d", "4dgs", mode]
    emit_event(
        annotations,
        "inference.reconstruction",
        label=f"4dgs_{mode}",
        subject="dynamic_4d_reconstruction",
        confidence=1.0,
        severity="info",
        object_count=int(result.get("frame_count", 0)) * int(result.get("view_count", 1)),
        value=float(result.get("num_gaussians", 0)),
        unit="gaussians",
        tags=tags,
        source={
            "runtime": "python",
            "backend": str(result.get("device", "cuda")),
            "precision": str(result.get("dtype", "fp32")),
            "operatorType": "fourdgs_reconstruct_py",
            "modelId": str(result.get("model", "4dgs")),
        },
        group_key=f"fourdgs:{mode}:{prefix_key}",
        payload={
            "mode": mode,
            "frame_count": result.get("frame_count", 0),
            "view_count": result.get("view_count", 0),
            "frame_ids": result.get("frame_ids", []),
            "views": result.get("views", []),
            "stream_ids": result.get("stream_ids", []),
            "input_names": result.get("input_names", []),
            "num_gaussians": result.get("num_gaussians", 0),
            "loss": result.get("loss", 0.0),
            "elapsed_ms": result.get("elapsed_ms", 0),
            "training_ms": result.get("training_ms", 0),
            "point_cloud": pc,
            "camera_poses": cam,
            "four_d_gaussians": fd,
            "preview_video": prev,
            "contact_sheet": result.get("contact_sheet", ""),
        },
        artifacts=artifacts,
    )


def _frame_views(frame) -> List[Dict[str, Any]]:
    views: List[Dict[str, Any]] = []
    inputs = getattr(frame, "inputs", None) or []
    for idx, iv in enumerate(inputs):
        arr = getattr(iv, "array", None)
        if arr is None:
            continue
        views.append(
            {
                "name": str(getattr(iv, "name", "") or f"input{idx}"),
                "stream_id": str(getattr(iv, "stream_id", "") or ""),
                "frame_id": int(getattr(iv, "frame_id", frame.frame_id)),
                "timestamp_ns": int(getattr(iv, "timestamp_ns", 0) or 0),
                "array": np.array(arr, copy=True),
            }
        )
    if not views:
        views.append(
            {
                "name": "frame",
                "stream_id": str(getattr(frame, "stream_id", "") or ""),
                "frame_id": int(frame.frame_id),
                "timestamp_ns": int(getattr(frame, "timestamp_ns", 0) or 0),
                "array": np.array(frame.array, copy=True),
            }
        )
    return views


def _resolve_mode(config: Dict[str, Any], n_views_hint: int = 0) -> str:
    mode = str(config.get("mode", "auto")).lower()
    if mode in ("single_view", "single", "monocular", "mono"):
        return "single_view"
    if mode in ("multi_view", "multi", "multiview"):
        return "multi_view"
    # auto
    vp = config.get("video_paths")
    if isinstance(vp, (list, tuple, dict)) and len(vp) > 0:
        return "multi_view" if len(vp) >= 2 else "single_view"
    if isinstance(vp, str) and vp.strip():
        return "multi_view" if "," in vp else "single_view"
    video_path = config.get("video_path")
    if isinstance(video_path, str) and video_path.strip() and n_views_hint <= 1:
        return "single_view"
    return "multi_view" if n_views_hint >= 2 else "single_view"


def _run_offline(config: Dict[str, Any], annotations: Dict[str, Any]) -> Dict[str, Any]:
    mode = _resolve_mode(config)
    frames, source_sizes, fps_list, view_names = _frames_from_videos(config, mode)
    T, V = int(frames.shape[0]), int(frames.shape[1])
    view_meta = [
        {"name": str(view_names[v]), "stream_id": "", "frame_id": 0, "timestamp_ns": 0}
        for v in range(V)
    ]
    frame_ids = list(range(T))
    result, _ = _reconstruct_frames(
        frames,
        view_meta,
        frame_ids,
        config,
        mode,
        source_sizes,
        fps_list=fps_list,
    )
    annotations["reconstruction"] = result
    prefix_key = str(config.get("output_prefix") or f"{mode}_{T}x{V}")
    _event_from_result(annotations, result, prefix_key)
    return annotations


@operator("fourdgs_reconstruct_py")
def fourdgs_reconstruct_py(frame, config: Dict[str, Any]) -> Dict[str, Any]:
    annotations: Dict[str, Any] = frame.annotations if isinstance(frame.annotations, dict) else {}
    state_key = str(config.get("state_key", "default"))
    state = _STATE.setdefault(state_key, {})
    sig = json.dumps(
        {
            k: config.get(k)
            for k in (
                "video_path",
                "video_paths",
                "cameras_path",
                "mode",
                "output_prefix",
                "iterations",
                "temporal_frames",
                "num_frames",
                "num_gaussians",
                "train_size",
            )
        },
        sort_keys=True,
        default=str,
    )
    if state.get("config_sig") != sig:
        state.clear()
        state["config_sig"] = sig
    offline = _has_video_config(config)
    if offline:
        if state.get("offline_done"):
            cached = state.get("offline_result")
            if isinstance(cached, dict):
                annotations["reconstruction"] = cached
                annotations["fourdgs_cached"] = True
            return annotations
        _run_offline(config, annotations)
        state["offline_done"] = True
        state["offline_result"] = json.loads(json.dumps(annotations.get("reconstruction", {})))
        return annotations

    # Stream window mode: accumulate frames (single-view) or synchronized views per time step.
    views = _frame_views(frame)
    n_views = len(views)
    mode = _resolve_mode(config, n_views)
    num_frames = max(2, _temporal_frames(config, 8))
    if state.get("mode") and state.get("mode") != mode:
        state.clear()
        state["mode"] = mode
    state["mode"] = mode
    if mode == "single_view" and n_views != 1:
        raise ValueError(f"single_view stream expects 1 input view, got {n_views}")
    if mode == "multi_view":
        if n_views < 2:
            raise ValueError(
                "multi_view stream needs at least 2 named inputs bound in deployment inputs"
            )
        if state.get("view_count") and state.get("view_count") != n_views:
            raise ValueError("number of input views changed inside a 4DGS window")
        state["view_count"] = n_views
        state.setdefault("times", [])
        state["times"].append(views)
        state.setdefault("frame_ids", []).append(int(views[0]["frame_id"]))
        state.setdefault("view_meta", views[0].copy())
        # Pop arrays out of metadata copies.
        state["view_meta"] = [
            {
                "name": str(v.get("name", "")),
                "stream_id": str(v.get("stream_id", "")),
                "frame_id": int(v.get("frame_id", 0)),
                "timestamp_ns": int(v.get("timestamp_ns", 0)),
            }
            for v in views
        ]
        if len(state["times"]) < num_frames:
            annotations["four_dgs_pending"] = {
                "mode": mode,
                "buffered_times": len(state["times"]),
                "required_times": num_frames,
                "view_count": n_views,
            }
            return annotations
        times_list = state["times"][:num_frames]
        frame_ids = state["frame_ids"][:num_frames]
        vmeta = state["view_meta"]
        state["times"] = state["times"][num_frames:]
        state["frame_ids"] = state["frame_ids"][num_frames:]
        import cv2

        train_size = config.get("train_size") or config.get("image_size") or 128
        if isinstance(train_size, (list, tuple)):
            out_h, out_w = int(train_size[0]), int(train_size[1])
        else:
            out_h = out_w = int(train_size)
        source_sizes = [
            (int(times_list[0][v]["array"].shape[0]), int(times_list[0][v]["array"].shape[1]))
            for v in range(n_views)
        ]
        sampled_times = []
        for tv in times_list:
            row = []
            for v in range(n_views):
                rgb = _bgr_to_rgb(tv[v]["array"])
                if rgb.shape[0] != out_h or rgb.shape[1] != out_w:
                    rgb = cv2.resize(rgb, (out_w, out_h), interpolation=cv2.INTER_AREA)
                row.append(rgb.astype(np.float32) / 255.0)
            sampled_times.append(np.stack(row, axis=0))
        frames = np.stack(sampled_times, axis=0)
    else:
        state.setdefault("frames", []).append(views[0]["array"])
        state.setdefault("frame_ids", []).append(int(views[0]["frame_id"]))
        state.setdefault("view_meta", [
            {
                "name": str(views[0].get("name", "frame")),
                "stream_id": str(views[0].get("stream_id", "")),
                "frame_id": int(views[0].get("frame_id", 0)),
                "timestamp_ns": int(views[0].get("timestamp_ns", 0)),
            }
        ])
        vmeta = state["view_meta"]
        if len(state["frames"]) < num_frames:
            annotations["four_dgs_pending"] = {
                "mode": mode,
                "buffered_frames": len(state["frames"]),
                "required_frames": num_frames,
                "view_count": 1,
            }
            return annotations
        arrs = state["frames"][:num_frames]
        frame_ids = state["frame_ids"][:num_frames]
        state["frames"] = state["frames"][num_frames:]
        state["frame_ids"] = state["frame_ids"][num_frames:]
        import cv2

        train_size = config.get("train_size") or config.get("image_size") or 128
        if isinstance(train_size, (list, tuple)):
            out_h, out_w = int(train_size[0]), int(train_size[1])
        else:
            out_h = out_w = int(train_size)
        source_sizes = [(int(arrs[0].shape[0]), int(arrs[0].shape[1]))]
        sampled_frames = []
        for a in arrs:
            rgb = _bgr_to_rgb(a)
            if rgb.shape[0] != out_h or rgb.shape[1] != out_w:
                rgb = cv2.resize(rgb, (out_w, out_h), interpolation=cv2.INTER_AREA)
            sampled_frames.append(rgb.astype(np.float32) / 255.0)
        frames = np.stack(sampled_frames, axis=0)[:, None, :, :, :]
    result, _ = _reconstruct_frames(
        frames, vmeta, frame_ids, config, mode, source_sizes
    )
    annotations["reconstruction"] = result
    stream_key = str(config.get("output_prefix") or f"stream_{mode}_{frame_ids[0] if frame_ids else 0}")
    _event_from_result(annotations, result, stream_key)
    return annotations
