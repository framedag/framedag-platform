# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

"""SAM (Segment Anything) prompt-based segmentation operator.

This operator runs exported SAM ONNX models through ONNX Runtime:
  - vision encoder: pixel_values [1,3,1024,1024] -> image_embeddings + image_positional_embeddings
  - prompt/mask decoder: points/box prompts + embeddings -> 3 candidate masks + IoU scores

It supports point prompts, box prompts, and automatic box prompts from existing
``annotations["detections"]``. Results are appended to
``annotations["segmentations"]`` with bbox/area/mask RLE and optional PNG masks.

Optional dependencies are imported lazily so the base Python sandbox (NumPy only)
continues to work without ONNX Runtime or Pillow installed.
"""

from __future__ import annotations

import os
from typing import Any, Dict, List, Optional, Tuple

import numpy as np

from framedag_sandbox.sdk import emit_event, operator

_IMAGE_MEAN = np.array([0.485, 0.456, 0.406], dtype=np.float32)
_IMAGE_STD = np.array([0.229, 0.224, 0.225], dtype=np.float32)
_MODEL_CACHE: Dict[str, "SamOnnxModel"] = {}


def _bgr_to_rgb(arr: np.ndarray) -> np.ndarray:
    if arr.ndim == 2:
        return np.stack([arr, arr, arr], axis=-1).astype(np.uint8)
    if arr.ndim != 3:
        raise ValueError(f"unsupported image shape: {arr.shape}")
    if arr.shape[2] == 1:
        return np.repeat(arr.astype(np.uint8), 3, axis=2)
    if arr.shape[2] >= 3:
        # FrameDAG shared memory frames are BGR8; SAM expects RGB.
        return np.ascontiguousarray(arr[:, :, :3][:, :, ::-1])
    raise ValueError(f"unsupported channel count: {arr.shape[2]}")


def _rle_encode(mask: np.ndarray) -> List[int]:
    flat = np.asarray(mask, dtype=np.uint8).reshape(-1, order="F")
    counts: List[int] = []
    prev = 0
    run = 0
    for value in flat:
        v = 1 if value else 0
        if v == prev:
            run += 1
        else:
            counts.append(run)
            prev = v
            run = 1
    counts.append(run)
    return counts


class SamOnnxModel:
    def __init__(self, encoder_path: str, decoder_path: str, providers: Optional[List[str]] = None):
        try:
            import onnxruntime as ort
        except Exception as exc:  # pragma: no cover - optional dependency error path
            raise RuntimeError(
                "sam_segment_py requires Python 'onnxruntime' and 'Pillow' in the sandbox Python environment"
            ) from exc
        try:
            from PIL import Image  # noqa: F401
        except Exception as exc:  # pragma: no cover
            raise RuntimeError("sam_segment_py requires Pillow in the sandbox Python environment") from exc

        available = set(ort.get_available_providers())
        requested = providers or ["CPUExecutionProvider"]
        selected = [p for p in requested if p in available]
        if not selected:
            selected = ["CPUExecutionProvider"] if "CPUExecutionProvider" in available else list(available)[:1]
        self.providers = selected
        self.encoder = ort.InferenceSession(encoder_path, providers=selected)
        self.decoder = ort.InferenceSession(decoder_path, providers=selected)
        self.encoder_input = self.encoder.get_inputs()[0].name
        dec_names = [i.name for i in self.decoder.get_inputs()]

        def pick(*candidates: str) -> str:
            for c in candidates:
                if c in dec_names:
                    return c
            for n in dec_names:
                for c in candidates:
                    if c in n:
                        return n
            raise RuntimeError(f"SAM decoder missing expected input {candidates}, got {dec_names}")

        self.points_name = pick("input_points", "point_coords")
        self.labels_name = pick("input_labels", "point_labels")
        self.embed_name = pick("image_embeddings", "image_embed")
        self.pos_name = pick("image_positional_embeddings", "image_pe")

    def encode(self, rgb: np.ndarray) -> Tuple[np.ndarray, np.ndarray, float, Tuple[int, int]]:
        from PIL import Image

        h, w = rgb.shape[:2]
        scale = 1024.0 / float(max(w, h))
        nw = max(1, int(round(w * scale)))
        nh = max(1, int(round(h * scale)))
        resized = Image.fromarray(rgb, mode="RGB").resize(
            (nw, nh), Image.Resampling.BILINEAR
        )
        arr = np.asarray(resized, dtype=np.float32) / 255.0
        arr = (arr - _IMAGE_MEAN) / _IMAGE_STD  # normalize first, then zero-pad like original SAM
        canvas = np.zeros((1024, 1024, 3), dtype=np.float32)
        canvas[:nh, :nw, :] = arr
        pixel_values = np.ascontiguousarray(np.transpose(canvas, (2, 0, 1))[None, :, :, :])
        outputs = self.encoder.run(None, {self.encoder_input: pixel_values})
        if len(outputs) < 2:
            raise RuntimeError(f"SAM encoder returned {len(outputs)} outputs, expected embeddings + positional embeddings")
        return outputs[0], outputs[1], scale, (nh, nw)

    def decode(
        self,
        image_embeddings: np.ndarray,
        positional_embeddings: np.ndarray,
        points_xy: List[Tuple[float, float, int]],
        scale: float,
        original_hw: Tuple[int, int],
        resized_hw: Tuple[int, int],
    ) -> Dict[str, Any]:
        from PIL import Image

        coords = np.array(
            [[[[float(x) * scale, float(y) * scale] for (x, y, _) in points_xy]]],
            dtype=np.float32,
        )
        labels = np.array([[[int(lbl) for (_, _, lbl) in points_xy]]], dtype=np.int64)
        scores, masks = self.decoder.run(
            None,
            {
                self.points_name: coords,
                self.labels_name: labels,
                self.embed_name: image_embeddings,
                self.pos_name: positional_embeddings,
            },
        )
        iou_scores = np.asarray(scores[0, 0], dtype=np.float32)
        mask_logits = np.asarray(masks[0, 0], dtype=np.float32)  # [num_masks, 256, 256]
        orig_h, orig_w = original_hw
        resized_h, resized_w = resized_hw

        candidates = []
        for idx in range(mask_logits.shape[0]):
            logits = mask_logits[idx]
            # Upsample 256x256 -> 1024x1024 padded canvas, crop resized area, then resize to original.
            padded = Image.fromarray(logits, mode="F").resize(
                (1024, 1024), Image.Resampling.BILINEAR
            )
            arr = np.asarray(padded, dtype=np.float32)[:resized_h, :resized_w]
            arr_img = Image.fromarray(arr, mode="F").resize(
                (orig_w, orig_h), Image.Resampling.BILINEAR
            )
            full_logits = np.asarray(arr_img, dtype=np.float32)
            full_mask = full_logits > 0.0
            area = int(full_mask.sum())
            if area > 0:
                ys, xs = np.nonzero(full_mask)
                bbox = [int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1]
            else:
                bbox = [0, 0, 0, 0]
            candidates.append(
                {
                    "index": idx,
                    "score": float(iou_scores[idx]) if idx < iou_scores.shape[0] else 0.0,
                    "area": area,
                    "bbox": bbox,
                    "mask": full_mask,
                }
            )
        non_empty = [c for c in candidates if c["area"] > 0]
        pool = non_empty if non_empty else candidates
        best = max(pool, key=lambda c: c["score"])
        return best


def _resolve_paths(config: Dict[str, Any]) -> Tuple[str, str]:
    model_dir = config.get("model_dir") or os.environ.get("FRAMEDAG_SAM_MODEL_DIR") or "/opt/framedag-models/slimsam"
    enc = config.get("encoder_path") or os.path.join(model_dir, "vision_encoder.onnx")
    dec = config.get("decoder_path") or os.path.join(model_dir, "prompt_encoder_mask_decoder.onnx")
    if not os.path.isfile(enc):
        raise FileNotFoundError(f"SAM encoder not found: {enc}")
    if not os.path.isfile(dec):
        raise FileNotFoundError(f"SAM decoder not found: {dec}")
    return enc, dec


def _get_model(config: Dict[str, Any]) -> SamOnnxModel:
    enc, dec = _resolve_paths(config)
    providers = config.get("providers")
    if not providers:
        device = str(config.get("device", "cpu")).lower()
        providers = ["CUDAExecutionProvider", "CPUExecutionProvider"] if device == "cuda" else ["CPUExecutionProvider"]
    key = enc + "|" + dec + "|" + ",".join(providers)
    model = _MODEL_CACHE.get(key)
    if model is None:
        model = SamOnnxModel(enc, dec, providers)
        _MODEL_CACHE.clear()
        _MODEL_CACHE[key] = model
    return model


def _build_prompts(config: Dict[str, Any], annotations: Dict[str, Any], width: int, height: int):
    prompts: List[Dict[str, Any]] = []
    if config.get("prompts_from_detections", False):
        dets = annotations.get("detections", [])
        max_prompts = int(config.get("max_prompts", 0) or 0)
        for det in dets if isinstance(dets, list) else []:
            if not isinstance(det, dict):
                continue
            bbox = det.get("bbox")
            if isinstance(bbox, (list, tuple)) and len(bbox) == 4:
                prompts.append(
                    {
                        "kind": "box",
                        "box": [float(v) for v in bbox],
                        "label": det.get("label", "object"),
                        "prompt_source": "detection",
                    }
                )
                if max_prompts and len(prompts) >= max_prompts:
                    break

    box = config.get("box")
    points = config.get("points")
    if isinstance(box, (list, tuple)) and len(box) == 4:
        pts: List[Tuple[float, float, int]] = []
        if isinstance(points, list):
            for p in points:
                if isinstance(p, (list, tuple)) and len(p) >= 2:
                    lbl = int(p[2]) if len(p) >= 3 else 1
                    pts.append((float(p[0]), float(p[1]), lbl))
        pts.extend([(float(box[0]), float(box[1]), 2), (float(box[2]), float(box[3]), 3)])
        prompts.append({"kind": "points", "points": pts, "label": config.get("label", "object")})
    elif isinstance(points, list) and points:
        pts = []
        for p in points:
            if isinstance(p, (list, tuple)) and len(p) >= 2:
                lbl = int(p[2]) if len(p) >= 3 else 1
                pts.append((float(p[0]), float(p[1]), lbl))
        if pts:
            prompts.append({"kind": "points", "points": pts, "label": config.get("label", "object")})

    if not prompts:
        if config.get("auto_center_box", True):
            prompts.append(
                {
                    "kind": "box",
                    "box": [width * 0.25, height * 0.25, width * 0.75, height * 0.75],
                    "label": config.get("label", "object"),
                }
            )
        else:
            raise ValueError("sam_segment_py requires box, points, or prompts_from_detections")
    return prompts


@operator("sam_segment_py")
def sam_segment_py(frame, config: Dict[str, Any]) -> Dict[str, Any]:
    from PIL import Image

    annotations: Dict[str, Any] = frame.annotations if isinstance(frame.annotations, dict) else {}
    annotations.setdefault("segmentations", [])
    if not isinstance(annotations["segmentations"], list):
        annotations["segmentations"] = []
    h, w = int(frame.array.shape[0]), int(frame.array.shape[1])
    rgb = _bgr_to_rgb(frame.array)
    model = _get_model(config)
    image_embeddings, positional_embeddings, scale, resized_hw = model.encode(rgb)
    prompts = _build_prompts(config, annotations, w, h)

    output_dir = config.get("mask_output_dir", "")
    if output_dir:
        os.makedirs(output_dir, exist_ok=True)

    for idx, prompt in enumerate(prompts):
        if prompt["kind"] == "box":
            x1, y1, x2, y2 = prompt["box"]
            pts = [(x1, y1, 2), (x2, y2, 3)]
        else:
            pts = prompt["points"]
        result = model.decode(
            image_embeddings,
            positional_embeddings,
            pts,
            scale,
            (h, w),
            resized_hw,
        )
        mask = result["mask"]
        seg: Dict[str, Any] = {
            "id": f"sam_{frame.frame_id}_{idx}",
            "label": prompt.get("label", "object"),
            "score": round(float(result["score"]), 4),
            "area": int(result["area"]),
            "bbox": result["bbox"],
            "mask_rle": {"size": [h, w], "counts": _rle_encode(mask)},
            "prompt": {"kind": prompt["kind"], "source": prompt.get("prompt_source", "config")},
            "backend": "onnxruntime",
            "model": os.path.basename(_resolve_paths(config)[0]),
            "providers": model.providers,
        }
        if output_dir:
            mask_path = os.path.join(output_dir, f"sam_{frame.frame_id}_{idx}.png")
            Image.fromarray((mask.astype(np.uint8) * 255), mode="L").save(mask_path)
            seg["mask_path"] = mask_path
        annotations["segmentations"].append(seg)
        artifacts = []
        if seg.get("mask_path"):
            artifacts.append(
                {
                    "kind": "mask",
                    "path": seg["mask_path"],
                    "mimeType": "image/png",
                }
            )
        emit_event(
            annotations,
            "inference.segmentation",
            label=seg["label"],
            subject=seg["label"],
            confidence=float(seg["score"]),
            severity="info",
            object_count=1,
            value=float(seg["area"]),
            unit="px",
            tags=["segmentation", "sam"],
            source={
                "runtime": "onnxruntime",
                "backend": model.providers[0] if model.providers else "cpu",
                "operatorType": "sam_segment_py",
                "modelId": seg["model"],
            },
            group_key=f"sam:{seg['label']}:{seg['id']}",
            payload={
                "id": seg["id"],
                "label": seg["label"],
                "score": seg["score"],
                "area": seg["area"],
                "bbox": seg["bbox"],
                "mask_path": seg.get("mask_path", ""),
                "prompt": seg["prompt"],
                "backend": seg["backend"],
                "model": seg["model"],
                "providers": seg["providers"],
            },
            artifacts=artifacts,
        )
        if config.get("add_detection", False) and seg["area"] > 0:
            annotations.setdefault("detections", []).append(
                {
                    "id": seg["id"],
                    "class_id": 0,
                    "label": seg["label"],
                    "score": seg["score"],
                    "bbox": seg["bbox"],
                    "track_id": -1,
                }
            )
    return annotations
