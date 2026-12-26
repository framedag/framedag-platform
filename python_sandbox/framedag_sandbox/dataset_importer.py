# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Dataset archive importer for FrameDAG (folder, YOLO, and COCO ZIPs).

Pure Python standard library only (with optional Pillow fallback for image
dimensions). Validates ZIP paths against ZipSlip traversal and size limits,
extracts images into ``<output-dir>/samples``, and emits a normalized manifest.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import struct
import zipfile
from collections import Counter
from pathlib import Path, PurePosixPath
from typing import Any, Dict, List, Optional, Tuple

IMAGE_EXTS = {".png", ".jpg", ".jpeg", ".bmp", ".webp"}
MAX_FILES = 20000
MAX_UNCOMPRESSED_BYTES = 2 * 1024 * 1024 * 1024  # 2 GiB
SPLIT_NAMES = {"train", "val", "valid", "validation", "test"}


def _write_json_atomic(path: Path, payload: Dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False, indent=2), encoding="utf-8")
    os.replace(tmp, path)


def _normalize_split(parts: Tuple[str, ...]) -> str:
    for part in parts:
        low = part.lower()
        if low in ("val", "valid", "validation"):
            return "val"
        if low == "train":
            return "train"
        if low == "test":
            return "test"
    return "train"


def _safe_filename(name: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9_.-]+", "_", name).strip("_.")
    return cleaned or "sample"


def _is_ignored_member(raw_name: str) -> bool:
    if not raw_name or raw_name.endswith("/"):
        return True
    norm = raw_name.replace("\\", "/")
    parts = norm.split("/")
    if any(p == "__MACOSX" or p == ".DS_Store" or p.startswith("._") for p in parts):
        return True
    return False


def _validate_zip_member(info: zipfile.ZipInfo) -> str:
    norm = info.filename.replace("\\", "/")
    p = PurePosixPath(norm)
    if p.is_absolute() or re.match(r"^[A-Za-z]:", norm):
        raise ValueError(f"unsafe absolute path in archive: {info.filename}")
    if ".." in p.parts:
        raise ValueError(f"path traversal detected in archive: {info.filename}")
    return str(p)


def _image_dimensions(path: Path) -> Tuple[int, int]:
    try:
        data = path.read_bytes()
    except OSError:
        return 0, 0
    # PNG
    if len(data) >= 24 and data[:8] == b"\x89PNG\r\n\x1a\n" and data[12:16] == b"IHDR":
        w, h = struct.unpack(">II", data[16:24])
        return int(w), int(h)
    # BMP
    if len(data) >= 26 and data[:2] == b"BM":
        w, h = struct.unpack("<ii", data[18:26])
        return int(abs(w)), int(abs(h))
    # JPEG
    if len(data) >= 4 and data[:2] == b"\xff\xd8":
        i = 2
        n = len(data)
        while i + 9 < n:
            if data[i] != 0xFF:
                i += 1
                continue
            marker = data[i + 1]
            i += 2
            if marker in (0xD8, 0xD9, 0x01) or (0xD0 <= marker <= 0xD7):
                continue
            if i + 2 > n:
                break
            seg_len = struct.unpack(">H", data[i : i + 2])[0]
            if seg_len < 2 or i + seg_len > n:
                break
            if marker in (
                0xC0,
                0xC1,
                0xC2,
                0xC3,
                0xC5,
                0xC6,
                0xC7,
                0xC9,
                0xCA,
                0xCB,
                0xCD,
                0xCE,
                0xCF,
            ):
                if i + 7 <= n:
                    h, w = struct.unpack(">HH", data[i + 3 : i + 7])
                    return int(w), int(h)
                break
            i += seg_len
    # Fallback to Pillow if installed
    try:
        from PIL import Image  # type: ignore

        with Image.open(path) as img:
            return int(img.width), int(img.height)
    except Exception:  # noqa: BLE001
        return 0, 0


def _strip_common_root(paths: List[str]) -> Dict[str, str]:
    split_parts = [PurePosixPath(p).parts for p in paths]
    if split_parts and all(len(parts) > 1 for parts in split_parts):
        first = split_parts[0][0]
        if first.lower() not in SPLIT_NAMES and first.lower() not in ("images", "labels", "annotations"):
            if all(parts[0] == first for parts in split_parts):
                return {p: str(PurePosixPath(*PurePosixPath(p).parts[1:])) for p in paths}
    return {p: p for p in paths}


def _parse_yaml_names(text: str) -> List[str]:
    """Minimal stdlib parser for YOLO data.yaml ``names`` field."""
    lines = text.splitlines()
    for idx, raw in enumerate(lines):
        line = raw.strip()
        if not line.startswith("names:"):
            continue
        rest = line.split(":", 1)[1].strip()
        # Inline JSON/flow list: names: ['a', 'b'] or names: ["a", "b"]
        if rest.startswith("[") and rest.endswith("]"):
            inner = rest[1:-1].strip()
            if not inner:
                return []
            items: List[str] = []
            for token in inner.split(","):
                cleaned = token.strip().strip('"').strip("'")
                if cleaned:
                    items.append(cleaned)
            return items
        # Block list or index mapping on subsequent indented lines
        block_list: List[str] = []
        block_map: Dict[int, str] = {}
        base_indent = len(raw) - len(raw.lstrip())
        for sub in lines[idx + 1 :]:
            if not sub.strip() or sub.strip().startswith("#"):
                continue
            indent = len(sub) - len(sub.lstrip())
            if indent <= base_indent:
                break
            s = sub.strip()
            if s.startswith("- "):
                block_list.append(s[2:].strip().strip('"').strip("'"))
            elif ":" in s:
                k_str, v_str = s.split(":", 1)
                try:
                    block_map[int(k_str.strip())] = v_str.strip().strip('"').strip("'")
                except ValueError:
                    continue
        if block_list:
            return block_list
        if block_map:
            return [block_map[k] for k in sorted(block_map)]
    return []


def _parse_coco_json(zf: zipfile.ZipFile, member: str) -> Optional[Dict[str, Any]]:
    try:
        data = json.loads(zf.read(member).decode("utf-8"))
    except Exception:  # noqa: BLE001
        return None
    if not isinstance(data, dict):
        return None
    if (
        isinstance(data.get("images"), list)
        and isinstance(data.get("annotations"), list)
        and isinstance(data.get("categories"), list)
    ):
        return data
    return None


def _detect_format(
    zf: zipfile.ZipFile,
    members: List[str],
    rel_map: Dict[str, str],
) -> Tuple[str, List[str]]:
    coco_jsons: List[str] = []
    for m in members:
        if m.lower().endswith(".json"):
            if _parse_coco_json(zf, m) is not None:
                coco_jsons.append(m)
    if coco_jsons:
        return "coco", coco_jsons

    has_yolo_meta = any(
        PurePosixPath(rel_map[m]).name.lower() in ("data.yaml", "data.yml", "classes.txt", "labels.txt")
        for m in members
    )
    has_label_txts = any(
        PurePosixPath(rel_map[m]).suffix.lower() == ".txt"
        and any(p.lower() == "labels" for p in PurePosixPath(rel_map[m]).parts)
        for m in members
    )
    image_stems = {
        PurePosixPath(rel_map[m]).stem
        for m in members
        if PurePosixPath(rel_map[m]).suffix.lower() in IMAGE_EXTS
    }
    paired_txt = any(
        PurePosixPath(rel_map[m]).suffix.lower() == ".txt"
        and PurePosixPath(rel_map[m]).stem in image_stems
        and PurePosixPath(rel_map[m]).name.lower() not in ("classes.txt", "labels.txt", "readme.txt")
        for m in members
    )
    if has_yolo_meta or has_label_txts or paired_txt:
        return "yolo", []

    return "folder", []


def _extract_image(zf: zipfile.ZipFile, member: str, samples_dir: Path, idx: int) -> Path:
    src = PurePosixPath(member)
    ext = src.suffix.lower()
    if ext not in IMAGE_EXTS:
        ext = ".img"
    safe_stem = _safe_filename(src.stem)[:64]
    digest = hashlib.sha1(member.encode("utf-8")).hexdigest()[:6]
    dest = samples_dir / f"s_{idx}_{safe_stem}_{digest}{ext}"
    with zf.open(member, "r") as in_f, dest.open("wb") as out_f:
        while True:
            chunk = in_f.read(1 << 20)
            if not chunk:
                break
            out_f.write(chunk)
    return dest


def _import_coco(
    zf: zipfile.ZipFile,
    members: List[str],
    rel_map: Dict[str, str],
    coco_jsons: List[str],
    samples_dir: Path,
    requested_task: str,
) -> Tuple[str, List[str], List[Dict[str, Any]]]:
    labels: List[str] = []
    label_to_idx: Dict[str, int] = {}
    samples: List[Dict[str, Any]] = []
    has_seg = False

    # Index image members by full relative path and basename fallback
    by_rel: Dict[str, str] = {}
    by_name: Dict[str, List[str]] = {}
    for m in members:
        rel = rel_map[m]
        if PurePosixPath(rel).suffix.lower() in IMAGE_EXTS:
            by_rel[rel.lower()] = m
            by_name.setdefault(PurePosixPath(rel).name.lower(), []).append(m)

    for json_member in sorted(coco_jsons):
        doc = _parse_coco_json(zf, json_member)
        if doc is None:
            continue
        json_rel = PurePosixPath(rel_map[json_member])
        split = _normalize_split(json_rel.parts)
        cat_id_to_name: Dict[Any, str] = {}
        for cat in doc.get("categories", []):
            if not isinstance(cat, dict):
                continue
            cname = str(cat.get("name", "")).strip()
            if not cname:
                continue
            cat_id_to_name[cat.get("id")] = cname
            if cname not in label_to_idx:
                label_to_idx[cname] = len(labels)
                labels.append(cname)

        anns_by_img: Dict[Any, List[Dict[str, Any]]] = {}
        for ann in doc.get("annotations", []):
            if not isinstance(ann, dict):
                continue
            anns_by_img.setdefault(ann.get("image_id"), []).append(ann)

        for img_entry in doc.get("images", []):
            if not isinstance(img_entry, dict):
                continue
            fname = str(img_entry.get("file_name", "")).replace("\\", "/")
            if not fname:
                continue
            candidate_rels = [
                fname.lower(),
                str(json_rel.parent / fname).lower(),
            ]
            member = None
            for cr in candidate_rels:
                if cr in by_rel:
                    member = by_rel[cr]
                    break
            if member is None:
                base = PurePosixPath(fname).name.lower()
                if by_name.get(base):
                    member = by_name[base][0]
            if member is None:
                continue

            dest = _extract_image(zf, member, samples_dir, len(samples))
            iw = int(img_entry.get("width") or 0)
            ih = int(img_entry.get("height") or 0)
            if iw <= 0 or ih <= 0:
                iw, ih = _image_dimensions(dest)

            norm_anns: List[Dict[str, Any]] = []
            for ann in anns_by_img.get(img_entry.get("id"), []):
                cname = cat_id_to_name.get(ann.get("category_id"), "")
                if not cname:
                    continue
                lidx = label_to_idx[cname]
                bbox = ann.get("bbox")
                entry: Dict[str, Any] = {"label": cname, "labelIndex": lidx}
                if isinstance(bbox, list) and len(bbox) == 4:
                    x, y, bw, bh = (float(bbox[0]), float(bbox[1]), float(bbox[2]), float(bbox[3]))
                    entry["bbox"] = [x, y, bw, bh]
                    if iw > 0 and ih > 0:
                        entry["bboxNormalized"] = [
                            (x + bw * 0.5) / iw,
                            (y + bh * 0.5) / ih,
                            bw / iw,
                            bh / ih,
                        ]
                seg = ann.get("segmentation")
                if isinstance(seg, list) and seg and isinstance(seg[0], list) and len(seg[0]) >= 6:
                    has_seg = True
                    pts = seg[0]
                    entry["polygon"] = [
                        [float(pts[k]), float(pts[k + 1])] for k in range(0, len(pts) - 1, 2)
                    ]
                norm_anns.append(entry)

            samples.append(
                {
                    "id": f"s_{len(samples)}",
                    "imagePath": str(dest.resolve()),
                    "filename": PurePosixPath(fname).name,
                    "split": split,
                    "width": iw,
                    "height": ih,
                    "annotations": norm_anns,
                }
            )

    task = requested_task if requested_task != "auto" else ("segmentation" if has_seg else "detection")
    return task, labels, samples


def _import_yolo(
    zf: zipfile.ZipFile,
    members: List[str],
    rel_map: Dict[str, str],
    samples_dir: Path,
    requested_task: str,
) -> Tuple[str, List[str], List[Dict[str, Any]]]:
    labels: List[str] = []
    for m in members:
        name = PurePosixPath(rel_map[m]).name.lower()
        if name in ("data.yaml", "data.yml"):
            parsed = _parse_yaml_names(zf.read(m).decode("utf-8", errors="replace"))
            if parsed:
                labels = parsed
                break
    if not labels:
        for m in members:
            name = PurePosixPath(rel_map[m]).name.lower()
            if name in ("classes.txt", "labels.txt"):
                labels = [
                    ln.strip()
                    for ln in zf.read(m).decode("utf-8", errors="replace").splitlines()
                    if ln.strip()
                ]
                if labels:
                    break

    label_files_by_key: Dict[str, str] = {}
    label_files_by_stem: Dict[str, str] = {}
    for m in members:
        rp = PurePosixPath(rel_map[m])
        if rp.suffix.lower() != ".txt":
            continue
        if rp.name.lower() in ("classes.txt", "labels.txt", "readme.txt"):
            continue
        parts = [p.lower() for p in rp.parts]
        # Replace "labels" directory segment with "images" for canonical pairing
        key_parts = ["images" if p == "labels" else p for p in parts]
        key = str(PurePosixPath(*key_parts).with_suffix(""))
        label_files_by_key[key] = m
        label_files_by_stem[rp.stem.lower()] = m

    has_seg = False
    raw_images = [
        m for m in sorted(members) if PurePosixPath(rel_map[m]).suffix.lower() in IMAGE_EXTS
    ]
    samples: List[Dict[str, Any]] = []
    max_class_seen = -1

    for img_member in raw_images:
        rp = PurePosixPath(rel_map[img_member])
        split = _normalize_split(rp.parts)
        dest = _extract_image(zf, img_member, samples_dir, len(samples))
        iw, ih = _image_dimensions(dest)

        key = str(PurePosixPath(*[p.lower() for p in rp.parts]).with_suffix(""))
        lbl_member = label_files_by_key.get(key) or label_files_by_stem.get(rp.stem.lower())
        norm_anns: List[Dict[str, Any]] = []
        if lbl_member:
            text = zf.read(lbl_member).decode("utf-8", errors="replace")
            for raw_line in text.splitlines():
                parts = raw_line.strip().split()
                if len(parts) < 5:
                    continue
                try:
                    cls_idx = int(float(parts[0]))
                    nums = [float(x) for x in parts[1:]]
                except ValueError:
                    continue
                max_class_seen = max(max_class_seen, cls_idx)
                while cls_idx >= len(labels):
                    labels.append(f"class_{len(labels)}")
                if len(nums) == 4:
                    cx, cy, bw, bh = nums
                    x = (cx - bw * 0.5) * iw if iw > 0 else (cx - bw * 0.5)
                    y = (cy - bh * 0.5) * ih if ih > 0 else (cy - bh * 0.5)
                    px_w = bw * iw if iw > 0 else bw
                    px_h = bh * ih if ih > 0 else bh
                    norm_anns.append(
                        {
                            "label": labels[cls_idx],
                            "labelIndex": cls_idx,
                            "bbox": [round(x, 3), round(y, 3), round(px_w, 3), round(px_h, 3)],
                            "bboxNormalized": [cx, cy, bw, bh],
                        }
                    )
                elif len(nums) >= 6 and len(nums) % 2 == 0:
                    has_seg = True
                    pts = [
                        [
                            round(nums[k] * iw if iw > 0 else nums[k], 3),
                            round(nums[k + 1] * ih if ih > 0 else nums[k + 1], 3),
                        ]
                        for k in range(0, len(nums), 2)
                    ]
                    xs = [p[0] for p in pts]
                    ys = [p[1] for p in pts]
                    min_x, max_x = min(xs), max(xs)
                    min_y, max_y = min(ys), max(ys)
                    entry: Dict[str, Any] = {
                        "label": labels[cls_idx],
                        "labelIndex": cls_idx,
                        "bbox": [
                            round(min_x, 3),
                            round(min_y, 3),
                            round(max_x - min_x, 3),
                            round(max_y - min_y, 3),
                        ],
                        "polygon": pts,
                    }
                    if iw > 0 and ih > 0:
                        entry["bboxNormalized"] = [
                            round((min_x + max_x) * 0.5 / iw, 6),
                            round((min_y + max_y) * 0.5 / ih, 6),
                            round((max_x - min_x) / iw, 6),
                            round((max_y - min_y) / ih, 6),
                        ]
                    norm_anns.append(entry)

        samples.append(
            {
                "id": f"s_{len(samples)}",
                "imagePath": str(dest.resolve()),
                "filename": rp.name,
                "split": split,
                "width": iw,
                "height": ih,
                "annotations": norm_anns,
            }
        )

    if not labels and max_class_seen >= 0:
        labels = [f"class_{i}" for i in range(max_class_seen + 1)]
    task = requested_task if requested_task != "auto" else ("segmentation" if has_seg else "detection")
    return task, labels, samples


def _import_folder(
    zf: zipfile.ZipFile,
    members: List[str],
    rel_map: Dict[str, str],
    samples_dir: Path,
    requested_task: str,
) -> Tuple[str, List[str], List[Dict[str, Any]]]:
    labels: List[str] = []
    label_to_idx: Dict[str, int] = {}
    samples: List[Dict[str, Any]] = []

    raw_images = [
        m for m in sorted(members) if PurePosixPath(rel_map[m]).suffix.lower() in IMAGE_EXTS
    ]
    for img_member in raw_images:
        rp = PurePosixPath(rel_map[img_member])
        parts = rp.parts
        split = _normalize_split(parts[:-1])
        label = "unlabeled"
        if len(parts) >= 2:
            parent = parts[-2]
            if parent.lower() not in SPLIT_NAMES:
                label = parent
        if label not in label_to_idx:
            label_to_idx[label] = len(labels)
            labels.append(label)
        dest = _extract_image(zf, img_member, samples_dir, len(samples))
        iw, ih = _image_dimensions(dest)
        samples.append(
            {
                "id": f"s_{len(samples)}",
                "imagePath": str(dest.resolve()),
                "filename": rp.name,
                "label": label,
                "labelIndex": label_to_idx[label],
                "split": split,
                "width": iw,
                "height": ih,
            }
        )
    task = requested_task if requested_task != "auto" else "classification"
    return task, labels, samples


def import_archive(
    archive_path: Path,
    output_dir: Path,
    requested_task: str = "auto",
    requested_format: str = "auto",
    out_manifest: Optional[Path] = None,
) -> Dict[str, Any]:
    if not archive_path.is_file():
        raise FileNotFoundError(f"archive not found: {archive_path}")

    samples_dir = output_dir / "samples"
    samples_dir.mkdir(parents=True, exist_ok=True)

    with zipfile.ZipFile(archive_path, "r") as zf:
        infos = [i for i in zf.infolist() if not _is_ignored_member(i.filename)]
        if len(infos) > MAX_FILES:
            raise ValueError(f"archive exceeds max file count ({MAX_FILES})")
        total_size = 0
        members: List[str] = []
        for info in infos:
            _validate_zip_member(info)
            total_size += int(info.file_size or 0)
            if total_size > MAX_UNCOMPRESSED_BYTES:
                raise ValueError("archive exceeds max uncompressed size (2 GiB)")
            members.append(info.filename)

        if not members:
            raise ValueError("archive is empty")

        rel_map = _strip_common_root(members)
        detected_format, coco_jsons = _detect_format(zf, members, rel_map)
        fmt = detected_format if requested_format == "auto" else requested_format

        if fmt == "coco":
            if not coco_jsons:
                coco_jsons = [m for m in members if m.lower().endswith(".json")]
            if not coco_jsons:
                raise ValueError("no COCO annotation JSON found in archive")
            task, labels, samples = _import_coco(
                zf, members, rel_map, coco_jsons, samples_dir, requested_task
            )
        elif fmt == "yolo":
            task, labels, samples = _import_yolo(
                zf, members, rel_map, samples_dir, requested_task
            )
        elif fmt == "folder":
            task, labels, samples = _import_folder(
                zf, members, rel_map, samples_dir, requested_task
            )
        else:
            raise ValueError(f"unsupported dataset format: {fmt}")

    if not samples:
        raise ValueError("no image samples found in archive")

    by_split: Counter[str] = Counter()
    by_label: Counter[str] = Counter()
    ann_count = 0
    for s in samples:
        by_split[str(s.get("split", "train"))] += 1
        if "label" in s and s["label"]:
            by_label[str(s["label"])] += 1
        anns = s.get("annotations")
        if isinstance(anns, list):
            ann_count += len(anns)
            for ann in anns:
                if isinstance(ann, dict) and ann.get("label"):
                    by_label[str(ann["label"])] += 1

    stats = {
        "total": len(samples),
        "bySplit": dict(by_split),
        "byLabel": dict(by_label),
        "annotationCount": ann_count,
    }
    payload = {
        "ok": True,
        "format": fmt,
        "task": task,
        "labels": labels,
        "samples": samples,
        "stats": stats,
    }
    manifest_path = out_manifest if out_manifest is not None else (output_dir / "manifest.json")
    _write_json_atomic(manifest_path, payload)
    return payload


def main() -> int:
    parser = argparse.ArgumentParser(description="Import folder/YOLO/COCO ZIP datasets into FrameDAG")
    parser.add_argument("--archive", required=True)
    parser.add_argument("--output-dir", required=True)
    parser.add_argument("--task", default="auto")
    parser.add_argument("--format", default="auto")
    parser.add_argument("--out-manifest", default="")
    args = parser.parse_args()

    try:
        out_manifest = Path(args.out_manifest).resolve() if args.out_manifest else None
        result = import_archive(
            Path(args.archive).resolve(),
            Path(args.output_dir).resolve(),
            requested_task=args.task,
            requested_format=args.format,
            out_manifest=out_manifest,
        )
        print(json.dumps(result, ensure_ascii=False))
        return 0
    except Exception as exc:  # noqa: BLE001
        print(json.dumps({"ok": False, "error": str(exc)}, ensure_ascii=False))
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
