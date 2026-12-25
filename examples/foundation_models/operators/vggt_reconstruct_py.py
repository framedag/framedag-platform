# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""VGGT multi-view 3D reconstruction operator.

Buffers ``num_frames`` frames from the DAG stream, runs the VGGT-1B vision
geometry model (PyTorch / CUDA), then writes camera parameters, depth
statistics and a sampled point cloud (PLY) into
``annotations["reconstruction"]``. Until enough frames are buffered the
operator returns ``annotations["reconstruction_pending"]``.

Heavy optional dependencies (torch, torchvision, safetensors, vggt source)
are imported lazily so the base NumPy-only sandbox continues to work without
them.
"""

from __future__ import annotations

import contextlib
import json
import os
import struct
import sys
import time
from typing import Any, Dict, List, Optional, Tuple

import numpy as np

from framedag_sandbox.sdk import emit_event, operator

_STATE: Dict[str, Dict[str, Any]] = {}
_MODEL_CACHE: Dict[str, Any] = {}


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


def _resolve_model_path(config: Dict[str, Any]) -> str:
    path = (
        config.get("model_path")
        or os.environ.get("FRAMEDAG_VGGT_MODEL_PATH")
        or "/opt/framedag-models/vggt-1b/model.safetensors"
    )
    if not os.path.isfile(path):
        raise FileNotFoundError(f"VGGT checkpoint not found: {path}")
    return path


def _resolve_code_dir(config: Dict[str, Any]) -> str:
    code_dir = (
        config.get("code_dir")
        or os.environ.get("FRAMEDAG_VGGT_CODE_DIR")
        or "/opt/framedag-models/vggt-src"
    )
    if not os.path.isdir(code_dir):
        raise FileNotFoundError(f"VGGT source directory not found: {code_dir}")
    if code_dir not in sys.path:
        sys.path.insert(0, code_dir)
    return code_dir


def _resolve_device_dtype(config: Dict[str, Any]):
    import torch

    requested_device = str(config.get("device", "auto")).lower()
    if requested_device == "auto":
        device = "cuda" if torch.cuda.is_available() else "cpu"
    elif requested_device.startswith("cuda") and not torch.cuda.is_available():
        device = "cpu"
    else:
        device = requested_device

    requested_dtype = str(config.get("dtype", "auto")).lower()
    if requested_dtype == "auto":
        if device.startswith("cuda") and torch.cuda.get_device_capability()[0] >= 8:
            requested_dtype = "bf16"
        elif device.startswith("cuda"):
            requested_dtype = "fp16"
        else:
            requested_dtype = "fp32"
    dtype_map = {
        "bf16": torch.bfloat16,
        "bfloat16": torch.bfloat16,
        "fp16": torch.float16,
        "float16": torch.float16,
        "fp32": torch.float32,
        "float32": torch.float32,
    }
    if requested_dtype not in dtype_map:
        raise ValueError(f"Unsupported VGGT dtype: {requested_dtype}")
    return device, dtype_map[requested_dtype], requested_dtype


def _load_vggt(config: Dict[str, Any]):
    import torch

    model_path = _resolve_model_path(config)
    code_dir = _resolve_code_dir(config)
    device, dtype, dtype_name = _resolve_device_dtype(config)
    cache_key = f"{model_path}|{code_dir}|{device}|{dtype_name}"
    cached = _MODEL_CACHE.get(cache_key)
    if cached is not None:
        return cached

    from vggt.models.vggt import VGGT

    model = VGGT()
    if model_path.endswith(".safetensors"):
        from safetensors.torch import load_file

        state = load_file(model_path, device="cpu")
    else:
        state = torch.load(model_path, map_location="cpu", weights_only=True)
    if isinstance(state, dict) and "state_dict" in state and isinstance(state["state_dict"], dict):
        state = state["state_dict"]
    if isinstance(state, dict):
        cleaned = {}
        for k, v in state.items():
            if k.startswith("module."):
                k = k[len("module.") :]
            elif k.startswith("model.") and k[len("model.") :].split(".", 1)[0] in {
                "aggregator",
                "camera_head",
                "point_head",
                "depth_head",
                "track_head",
            }:
                k = k[len("model.") :]
            cleaned[k] = v
        state = cleaned
    try:
        model.load_state_dict(state, strict=True)
    except RuntimeError:
        missing, unexpected = model.load_state_dict(state, strict=False)
        missing_params = [k for k in missing if not k.endswith(".running_mean") and "num_batches_tracked" not in k]
        if missing_params:
            raise RuntimeError(
                f"VGGT checkpoint missing {len(missing_params)} parameters, e.g. {missing_params[:5]}"
            )
        del unexpected
    # Keep VGGT weights in fp32 (heads disable autocast internally); autocast handles compute dtype.
    model = model.to(device=device)
    model.eval()
    # Keep only one large model resident to bound GPU memory usage.
    _MODEL_CACHE.clear()
    _MODEL_CACHE[cache_key] = (model, device, dtype, dtype_name, model_path)
    return _MODEL_CACHE[cache_key]


def _write_ply(path: str, points: np.ndarray, colors: Optional[np.ndarray]) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    n = int(points.shape[0])
    with open(path, "w", encoding="utf-8") as f:
        f.write("ply\nformat ascii 1.0\n")
        f.write(f"element vertex {n}\n")
        f.write("property float x\nproperty float y\nproperty float z\n")
        f.write("property uchar red\nproperty uchar green\nproperty uchar blue\n")
        f.write("end_header\n")
        for i in range(n):
            x, y, z = points[i]
            r, g, b = colors[i] if colors is not None else (128, 128, 128)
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
        cols = np.clip(cols / 255.0, 0.0, 1.0)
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
    if n > 0:
        min_v = [float(v) for v in pts.min(axis=0)]
        max_v = [float(v) for v in pts.max(axis=0)]
    else:
        min_v = [0.0, 0.0, 0.0]
        max_v = [0.0, 0.0, 0.0]
    gltf = {
        "asset": {"version": "2.0", "generator": "FrameDAG VGGT"},
        "scene": 0,
        "scenes": [{"name": "VGGT Reconstruction", "nodes": [0]}],
        "nodes": [{"name": "vggt_point_cloud", "mesh": 0}],
        "meshes": [
            {
                "name": "point_cloud",
                "primitives": [
                    {
                        "attributes": {"POSITION": 0, "COLOR_0": 1},
                        "mode": 0,
                    }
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
            {
                "buffer": 0,
                "byteOffset": 0,
                "byteLength": len(pos_bytes),
                "target": 34962,
            },
            {
                "buffer": 0,
                "byteOffset": len(pos_bytes),
                "byteLength": len(col_bytes),
                "target": 34962,
            },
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
    frame_ids: List[int],
    extrinsics: Any,
    intrinsics: Any,
    input_h: int,
    input_w: int,
    view_meta: Optional[List[Dict[str, Any]]] = None,
) -> None:
    os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
    payload = {
        "schema": "framedag.cameras.v1",
        "coordinateSystem": "opencv-world-to-camera",
        "frameIds": list(frame_ids),
        "extrinsics": extrinsics,
        "intrinsics": intrinsics,
        "imageSize": [int(input_h), int(input_w)],
        "convention": "pinhole",
    }
    if view_meta:
        payload["inputNames"] = [str(m.get("name", "")) for m in view_meta]
        payload["streamIds"] = [str(m.get("stream_id", "")) for m in view_meta]
    with open(path, "w", encoding="utf-8") as f:
        json.dump(payload, f, ensure_ascii=False, indent=2)


def _frame_views(frame) -> List[Dict[str, Any]]:
    """Return named views carried by a FrameView (multi-input or legacy single)."""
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


def _reconstruct(
    frames: List[np.ndarray],
    frame_ids: List[int],
    config: Dict[str, Any],
    view_meta: Optional[List[Dict[str, Any]]] = None,
) -> Dict[str, Any]:
    import torch
    from PIL import Image

    _resolve_code_dir(config)
    from vggt.utils.load_fn import load_and_preprocess_images
    from vggt.utils.pose_enc import pose_encoding_to_extri_intri

    t0 = time.perf_counter()
    model, device, dtype, dtype_name, model_path = _load_vggt(config)
    mode = str(config.get("preprocess_mode", "pad"))
    if mode not in ("pad", "crop"):
        mode = "pad"

    with contextlib.ExitStack() as stack:
        tmp_dir = None
        if config.get("keep_preprocess_images", False):
            tmp_dir = config.get("output_dir") or "/tmp/framedag_vggt"
            os.makedirs(tmp_dir, exist_ok=True)
            paths = []
            for i, arr in enumerate(frames):
                p = os.path.join(tmp_dir, f"view_{frame_ids[i]}_{i}.png")
                Image.fromarray(_bgr_to_rgb(arr), mode="RGB").save(p)
                paths.append(p)
        else:
            import tempfile

            tmp_dir = stack.enter_context(tempfile.TemporaryDirectory(prefix="framedag_vggt_"))
            paths = []
            for i, arr in enumerate(frames):
                p = os.path.join(tmp_dir, f"view_{i}.png")
                Image.fromarray(_bgr_to_rgb(arr), mode="RGB").save(p)
                paths.append(p)

        images = load_and_preprocess_images(paths, mode=mode).to(device=device)
        if images.ndim == 3:
            images = images.unsqueeze(0)
        input_h, input_w = int(images.shape[-2]), int(images.shape[-1])
        # Preserve preprocessed RGB images for coloring the point cloud before freeing GPU tensors.
        images_cpu = images.detach().to("cpu", dtype=torch.float32)

        autocast_ctx = contextlib.nullcontext()
        if device.startswith("cuda") and dtype != torch.float32:
            autocast_ctx = torch.amp.autocast(device_type="cuda", dtype=dtype)
        with torch.inference_mode(), autocast_ctx:
            preds = model(images)

        pose_enc = preds["pose_enc"].float().cpu()
        extrinsics, intrinsics = pose_encoding_to_extri_intri(
            pose_enc, image_size_hw=(input_h, input_w)
        )
        depth = preds.get("depth")
        depth_conf = preds.get("depth_conf")
        world_points = preds.get("world_points")
        world_conf = preds.get("world_points_conf")

        frame_count = len(frames)
        depth_stats: List[Dict[str, Any]] = []
        if depth is not None:
            d = depth.float().cpu()
            if d.ndim == 5:
                d = d[..., 0]
            dc = depth_conf.float().cpu() if depth_conf is not None else None
            if dc is not None and dc.ndim == 4 and dc.shape[1] == frame_count:
                pass
            for i in range(d.shape[1]):
                di = d[0, i]
                finite = torch.isfinite(di)
                if finite.any():
                    vals = di[finite]
                    entry = {
                        "frame": i,
                        "min": round(float(vals.min()), 4),
                        "max": round(float(vals.max()), 4),
                        "mean": round(float(vals.mean()), 4),
                    }
                else:
                    entry = {"frame": i, "min": None, "max": None, "mean": None}
                if dc is not None:
                    ci = dc[0, i]
                    cfinite = torch.isfinite(ci)
                    if cfinite.any():
                        entry["confidence_mean"] = round(float(ci[cfinite].mean()), 4)
                depth_stats.append(entry)

        output_dir = (
            config.get("output_dir")
            or os.environ.get("FRAMEDAG_VGGT_OUTPUT_DIR")
            or "/tmp/framedag_vggt_output"
        )
        os.makedirs(output_dir, exist_ok=True)
        max_points = int(config.get("max_points", 12000) or 12000)
        max_points = max(100, min(max_points, 200000))
        ply_path = os.path.join(output_dir, f"vggt_recon_{frame_ids[0]}.ply")
        glb_path = os.path.join(output_dir, f"vggt_recon_{frame_ids[0]}.glb")
        camera_path = os.path.join(output_dir, f"vggt_cameras_{frame_ids[0]}.json")
        sampled_points = 0
        total_source_points = 0
        sampled_xyz = None
        sampled_rgb = None
        glb_written = False
        if world_points is not None:
            wp = world_points.float().cpu()
            if wp.ndim != 5:
                raise RuntimeError(f"Unexpected VGGT world_points shape: {tuple(wp.shape)}")
            wc = world_conf.float().cpu() if world_conf is not None else None
            pts_all = wp[0]  # [S,H,W,3]
            s_count, ph, pw = int(pts_all.shape[0]), int(pts_all.shape[1]), int(pts_all.shape[2])
            pts_flat = pts_all.reshape(-1, 3)
            finite_mask = torch.isfinite(pts_flat).all(dim=1)
            total_source_points = int(finite_mask.sum().item())
            if wc is not None:
                conf_flat = wc[0].reshape(-1)
                score = torch.where(finite_mask, conf_flat, torch.full_like(conf_flat, -1e9))
            else:
                score = torch.where(
                    finite_mask,
                    torch.ones_like(finite_mask, dtype=torch.float32),
                    torch.full_like(finite_mask, -1e9, dtype=torch.float32),
                )
            take = min(max_points, total_source_points)
            if take > 0:
                top_idx = torch.topk(score, k=take, largest=True, sorted=False).indices
                pts = pts_flat[top_idx]
                colors = None
                try:
                    # Match world point grid to preprocessed RGB image resolution/indices.
                    img_s = images_cpu.permute(0, 2, 3, 1)  # [S,3,H,W] -> [S,H,W,3]
                    if img_s.shape[1] != ph or img_s.shape[2] != pw:
                        img_s = torch.nn.functional.interpolate(
                            img_s.permute(0, 3, 1, 2),
                            size=(ph, pw),
                            mode="bilinear",
                            align_corners=False,
                        ).permute(0, 2, 3, 1)
                    rgb_flat = (img_s.clamp(0.0, 1.0) * 255.0).to(torch.uint8).reshape(-1, 3)
                    colors = rgb_flat[top_idx].numpy()
                except Exception:
                    colors = None
                sampled_xyz = pts.numpy()
                sampled_rgb = colors
                _write_ply(ply_path, sampled_xyz, sampled_rgb)
                sampled_points = int(pts.shape[0])
        if config.get("export_glb", True) and sampled_points > 0 and sampled_xyz is not None:
            _write_glb(glb_path, sampled_xyz, sampled_rgb)
            glb_written = True
        camera_written = False
        try:
            if extrinsics is not None:
                _write_cameras_json(
                    camera_path,
                    frame_ids,
                    extrinsics[0].tolist(),
                    intrinsics[0].tolist() if intrinsics is not None else None,
                    input_h,
                    input_w,
                    view_meta,
                )
                camera_written = True
        except Exception:
            camera_written = False
        elapsed_ms = int((time.perf_counter() - t0) * 1000)
        views = view_meta or [
            {"name": "frame", "stream_id": "", "frame_id": fid, "timestamp_ns": 0}
            for fid in frame_ids
        ]
        result = {
            "model": os.path.basename(model_path),
            "frame_count": frame_count,
            "frame_ids": list(frame_ids),
            "views": views,
            "stream_ids": [str(v.get("stream_id", "")) for v in views],
            "input_names": [str(v.get("name", "")) for v in views],
            "preprocess_mode": mode,
            "input_size": [input_h, input_w],
            "extrinsics": extrinsics[0].tolist(),
            "intrinsics": intrinsics[0].tolist() if intrinsics is not None else None,
            "depth_stats": depth_stats,
            "point_cloud": {
                "path": ply_path,
                "glb_path": glb_path if glb_written else "",
                "sampled_points": sampled_points,
                "total_valid_points": total_source_points,
                "max_points": max_points,
            },
            "camera_poses": {
                "path": camera_path if camera_written else "",
                "schema": "framedag.cameras.v1",
                "frame_count": frame_count,
            },
            "device": device,
            "dtype": dtype_name,
            "elapsed_ms": elapsed_ms,
        }
        # Release large intermediate tensors promptly.
        del preds, images, images_cpu, pose_enc, extrinsics, intrinsics
        if device.startswith("cuda"):
            torch.cuda.empty_cache()
        return result


@operator("vggt_reconstruct_py")
def vggt_reconstruct_py(frame, config: Dict[str, Any]) -> Dict[str, Any]:
    annotations: Dict[str, Any] = frame.annotations if isinstance(frame.annotations, dict) else {}
    state_key = str(config.get("state_key", "default"))
    state = _STATE.setdefault(
        state_key, {"frames": [], "frame_ids": [], "view_meta": []}
    )
    state.setdefault("view_meta", [])
    num_frames = max(1, int(config.get("num_frames", 2) or 2))

    # Copy all zero-copy SHM views because sandbox slots are reused next frame.
    for view in _frame_views(frame):
        state["frames"].append(view["array"])
        state["frame_ids"].append(int(view["frame_id"]))
        state["view_meta"].append(
            {
                "name": view["name"],
                "stream_id": view["stream_id"],
                "frame_id": int(view["frame_id"]),
                "timestamp_ns": int(view["timestamp_ns"]),
            }
        )

    if len(state["frames"]) < num_frames:
        annotations["reconstruction_pending"] = {
            "buffered_frames": len(state["frames"]),
            "required_frames": num_frames,
            "frame_ids": list(state["frame_ids"]),
            "views": list(state["view_meta"]),
        }
        return annotations

    frames = state["frames"][:num_frames]
    frame_ids = state["frame_ids"][:num_frames]
    view_meta = state["view_meta"][:num_frames]
    state["frames"] = state["frames"][num_frames:]
    state["frame_ids"] = state["frame_ids"][num_frames:]
    state["view_meta"] = state["view_meta"][num_frames:]
    try:
        recon = _reconstruct(frames, frame_ids, config, view_meta=view_meta)
        annotations["reconstruction"] = recon
        annotations.pop("reconstruction_pending", None)
        pc = recon.get("point_cloud", {}) or {}
        artifacts = []
        if pc.get("path"):
            artifacts.append(
                {
                    "kind": "point_cloud",
                    "path": pc["path"],
                    "mimeType": "application/x-ply",
                    "metadata": {"sampled_points": pc.get("sampled_points", 0)},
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
        cam = recon.get("camera_poses", {}) or {}
        if cam.get("path"):
            artifacts.append(
                {
                    "kind": "camera_poses",
                    "path": cam["path"],
                    "mimeType": "application/json",
                    "metadata": {"frame_count": cam.get("frame_count", 0)},
                }
            )
        emit_event(
            annotations,
            "inference.reconstruction",
            label="3d_reconstruction",
            subject="multi_view_reconstruction",
            confidence=1.0,
            severity="info",
            object_count=int(recon.get("frame_count", 0)),
            value=float(pc.get("sampled_points", 0)),
            unit="points",
            tags=["reconstruction", "3d", "multi_view", "vggt"],
            source={
                "runtime": "python",
                "backend": recon.get("device", "cpu"),
                "precision": recon.get("dtype", ""),
                "operatorType": "vggt_reconstruct_py",
                "modelId": recon.get("model", ""),
            },
            group_key=f"vggt:{frame_ids[0]}:{frame_ids[-1]}",
            payload={
                "model": recon.get("model", ""),
                "frame_count": recon.get("frame_count", 0),
                "frame_ids": recon.get("frame_ids", []),
                "views": recon.get("views", []),
                "stream_ids": recon.get("stream_ids", []),
                "input_names": recon.get("input_names", []),
                "input_size": recon.get("input_size", []),
                "extrinsics": recon.get("extrinsics"),
                "intrinsics": recon.get("intrinsics"),
                "depth_stats": recon.get("depth_stats", []),
                "point_cloud": pc,
                "camera_poses": recon.get("camera_poses", {}),
                "device": recon.get("device", ""),
                "dtype": recon.get("dtype", ""),
                "elapsed_ms": recon.get("elapsed_ms", 0),
            },
            artifacts=artifacts,
        )
        return annotations
    except Exception:
        state["frames"].clear()
        state["frame_ids"].clear()
        state["view_meta"].clear()
        raise
