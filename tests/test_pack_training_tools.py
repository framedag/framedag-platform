#!/usr/bin/env python3
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
"""Unit tests for pack env manager, dataset archive importer, trainer, and CLI."""
from __future__ import annotations

import json
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
import zlib
from pathlib import Path

PLATFORM_ROOT = Path(__file__).resolve().parents[1]
SANDBOX_DIR = PLATFORM_ROOT / "python_sandbox"
SDK_DIR = PLATFORM_ROOT / "sdk" / "python"
ENV_MANAGER = SANDBOX_DIR / "framedag_sandbox" / "env_manager.py"
DATASET_IMPORTER = SANDBOX_DIR / "framedag_sandbox" / "dataset_importer.py"
TRAINER = SANDBOX_DIR / "framedag_sandbox" / "trainer.py"


def make_tiny_png(width: int = 8, height: int = 6, color=(255, 0, 0)) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw_rows = b"".join(b"\x00" + bytes(color) * width for _ in range(height))
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", zlib.compress(raw_rows))
        + chunk(b"IEND", b"")
    )


class PackTrainingToolsTest(unittest.TestCase):
    def test_env_manager_ensure_and_reuse(self) -> None:
        with tempfile.TemporaryDirectory(prefix="fd_env_test_") as td:
            root = Path(td)
            pack_dir = root / "pack"
            pack_dir.mkdir()
            (pack_dir / "requirements.txt").write_text("# empty\n", encoding="utf-8")
            (pack_dir / "framedag-pack.json").write_text(
                json.dumps(
                    {
                        "schema": "framedag.pack",
                        "id": "test.env-pack",
                        "name": "Env Pack",
                        "version": "0.1.0",
                        "description": "test env",
                        "license": "Apache-2.0",
                        "runtimeEnv": {
                            "python": {
                                "version": ">=3.10",
                                "requirements": "requirements.txt",
                                "systemSitePackages": True,
                            }
                        },
                    }
                ),
                encoding="utf-8",
            )
            venv_root = root / "venvs"
            status_before = subprocess.run(
                [sys.executable, str(ENV_MANAGER), "status", "--pack-dir", str(pack_dir), "--venv-root", str(venv_root)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(status_before.returncode, 0, status_before.stderr + status_before.stdout)
            sb = json.loads(status_before.stdout)
            self.assertTrue(sb["ok"])
            self.assertEqual(sb["status"], "not_built")

            ensure1 = subprocess.run(
                [
                    sys.executable,
                    str(ENV_MANAGER),
                    "ensure",
                    "--pack-dir",
                    str(pack_dir),
                    "--venv-root",
                    str(venv_root),
                    "--sdk-dir",
                    str(SDK_DIR),
                    "--sandbox-dir",
                    str(SANDBOX_DIR),
                ],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(ensure1.returncode, 0, ensure1.stderr + ensure1.stdout)
            e1 = json.loads(ensure1.stdout)
            self.assertTrue(e1["ok"])
            self.assertFalse(e1["reused"])
            self.assertTrue(Path(e1["pythonPath"]).is_file())

            # Verify SDK is importable inside the isolated venv via .pth injection
            imp = subprocess.run(
                [e1["pythonPath"], "-c", "import framedag_sdk; print(framedag_sdk.PreprocessContract().color_space)"],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(imp.returncode, 0, imp.stderr)
            self.assertEqual(imp.stdout.strip(), "RGB")

            ensure2 = subprocess.run(
                [
                    sys.executable,
                    str(ENV_MANAGER),
                    "ensure",
                    "--pack-dir",
                    str(pack_dir),
                    "--venv-root",
                    str(venv_root),
                    "--sdk-dir",
                    str(SDK_DIR),
                    "--sandbox-dir",
                    str(SANDBOX_DIR),
                ],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(ensure2.returncode, 0, ensure2.stderr + ensure2.stdout)
            e2 = json.loads(ensure2.stdout)
            self.assertTrue(e2["ok"])
            self.assertTrue(e2["reused"])
            self.assertEqual(e1["envHash"], e2["envHash"])

    def test_dataset_importer_folder_yolo_coco_and_zipslip(self) -> None:
        png = make_tiny_png(100, 80)
        with tempfile.TemporaryDirectory(prefix="fd_ds_test_") as td:
            root = Path(td)

            # 1. Folder classification archive
            folder_zip = root / "folder.zip"
            with zipfile.ZipFile(folder_zip, "w") as zf:
                zf.writestr("dataset/train/ok/a.png", png)
                zf.writestr("dataset/val/ng/b.png", png)
            p1 = subprocess.run(
                [sys.executable, str(DATASET_IMPORTER), "--archive", str(folder_zip), "--output-dir", str(root / "out_folder")],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(p1.returncode, 0, p1.stderr + p1.stdout)
            r1 = json.loads(p1.stdout)
            self.assertEqual(r1["format"], "folder")
            self.assertEqual(r1["task"], "classification")
            self.assertEqual(set(r1["labels"]), {"ok", "ng"})
            self.assertEqual(r1["stats"]["total"], 2)
            self.assertEqual(r1["samples"][0]["width"], 100)
            self.assertEqual(r1["samples"][0]["height"], 80)

            # 2. YOLO detection archive
            yolo_zip = root / "yolo.zip"
            with zipfile.ZipFile(yolo_zip, "w") as zf:
                zf.writestr("data.yaml", "names: ['scratch', 'dent']\n")
                zf.writestr("images/train/img1.png", png)
                zf.writestr("labels/train/img1.txt", "0 0.5 0.5 0.4 0.25\n1 0.2 0.3 0.1 0.2\n")
                zf.writestr("images/val/img2.png", png)
                zf.writestr("labels/val/img2.txt", "")
            p2 = subprocess.run(
                [sys.executable, str(DATASET_IMPORTER), "--archive", str(yolo_zip), "--output-dir", str(root / "out_yolo")],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(p2.returncode, 0, p2.stderr + p2.stdout)
            r2 = json.loads(p2.stdout)
            self.assertEqual(r2["format"], "yolo")
            self.assertEqual(r2["task"], "detection")
            self.assertEqual(r2["labels"], ["scratch", "dent"])
            self.assertEqual(r2["stats"]["annotationCount"], 2)
            self.assertEqual(len(r2["samples"][0]["annotations"]), 2)
            self.assertAlmostEqual(r2["samples"][0]["annotations"][0]["bbox"][2], 40.0, places=2)
            self.assertAlmostEqual(r2["samples"][0]["annotations"][0]["bbox"][3], 20.0, places=2)

            # 3. COCO detection archive
            coco_zip = root / "coco.zip"
            coco_doc = {
                "images": [{"id": 1, "file_name": "c1.png", "width": 100, "height": 80}],
                "categories": [{"id": 10, "name": "bolt"}],
                "annotations": [{"id": 1, "image_id": 1, "category_id": 10, "bbox": [10, 20, 30, 40]}],
            }
            with zipfile.ZipFile(coco_zip, "w") as zf:
                zf.writestr("annotations/instances_train.json", json.dumps(coco_doc))
                zf.writestr("images/c1.png", png)
            p3 = subprocess.run(
                [sys.executable, str(DATASET_IMPORTER), "--archive", str(coco_zip), "--output-dir", str(root / "out_coco")],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(p3.returncode, 0, p3.stderr + p3.stdout)
            r3 = json.loads(p3.stdout)
            self.assertEqual(r3["format"], "coco")
            self.assertEqual(r3["task"], "detection")
            self.assertEqual(r3["labels"], ["bolt"])
            self.assertEqual(r3["samples"][0]["annotations"][0]["bbox"], [10.0, 20.0, 30.0, 40.0])

            # 4. ZipSlip traversal rejection
            bad_zip = root / "evil.zip"
            with zipfile.ZipFile(bad_zip, "w") as zf:
                zf.writestr("../escape.png", png)
            p4 = subprocess.run(
                [sys.executable, str(DATASET_IMPORTER), "--archive", str(bad_zip), "--output-dir", str(root / "out_bad")],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertNotEqual(p4.returncode, 0)
            r4 = json.loads(p4.stdout)
            self.assertFalse(r4["ok"])
            self.assertIn("traversal", r4["error"])

    def test_cli_init_validate_and_trainer_multifile_exporter(self) -> None:
        with tempfile.TemporaryDirectory(prefix="fd_cli_test_") as td:
            root = Path(td)
            env = dict(**__import__("os").environ, PYTHONPATH=str(SDK_DIR))
            init_p = subprocess.run(
                [sys.executable, "-m", "framedag_sdk.cli", "pack", "init", "pcb-det", "--task", "detection", "--dir", str(root)],
                env=env,
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(init_p.returncode, 0, init_p.stderr + init_p.stdout)
            pack_dir = root / "pcb-det"
            val_p = subprocess.run(
                [sys.executable, "-m", "framedag_sdk.cli", "pack", "validate", str(pack_dir)],
                env=env,
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(val_p.returncode, 0, val_p.stderr + val_p.stdout)

            # Run trainer directly against example vision-detection-demo pack (multi-file import + exporter)
            demo_pack = PLATFORM_ROOT.parent / "framedag-example-packs" / "packs" / "vision-detection-demo"
            out_dir = root / "job_out"
            out_dir.mkdir()
            job = {
                "jobId": "test_det_job",
                "packId": "example.vision-detection-demo",
                "packDir": str(demo_pack),
                "recipeId": "box_template_detector",
                "recipeEntry": "src/train.py:train",
                "task": "detection",
                "trainerRuntime": "python_pack",
                "framework": "python",
                "outputDir": str(out_dir),
                "dataset": {
                    "task": "detection",
                    "labels": ["scratch"],
                    "samples": [
                        {
                            "id": "s_0",
                            "imagePath": "dummy.png",
                            "split": "train",
                            "width": 100,
                            "height": 100,
                            "annotations": [
                                {"label": "scratch", "labelIndex": 0, "bbox": [20, 20, 40, 40], "bboxNormalized": [0.4, 0.4, 0.4, 0.4]}
                            ],
                        }
                    ],
                },
                "config": {"epochs": 4, "input_size": 320, "learning_rate": 0.05},
                "exporters": [
                    {
                        "id": "export_detector_bundle",
                        "entry": "src/export.py:export",
                        "fromFormat": "json",
                        "toFormat": "bundle",
                    }
                ],
            }
            job_file = out_dir / "job.json"
            job_file.write_text(json.dumps(job), encoding="utf-8")
            run_p = subprocess.run(
                [sys.executable, str(TRAINER), "--job-file", str(job_file)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(run_p.returncode, 0, run_p.stderr + run_p.stdout)
            result = json.loads((out_dir / "result.json").read_text(encoding="utf-8"))
            self.assertTrue(result["ok"])
            self.assertEqual(result["model"]["task"], "detection")
            self.assertEqual(len(result["model"]["artifacts"]), 2)
            self.assertIn("preprocessContract", result["model"])
            self.assertEqual(len(result["checkpoints"]), 4)
            lines = (out_dir / "metrics.jsonl").read_text(encoding="utf-8").strip().splitlines()
            self.assertEqual(len(lines), 4)
            last_pt = json.loads(lines[-1])
            self.assertIn("val_mAP50", last_pt["metrics"])
            self.assertIn("train_loss", last_pt["metrics"])

    def test_sdk_base_operator_descriptor_and_lifecycle(self) -> None:
        try:
            import numpy as np
        except ImportError:
            self.skipTest("numpy not installed in current Python interpreter")
        if str(SDK_DIR) not in sys.path:
            sys.path.insert(0, str(SDK_DIR))
        from framedag_sdk import (
            BaseOperator,
            FrameView,
            ModelRef,
            OperatorContext,
            Param,
            get_operator_descriptor,
            operator,
        )

        events_seen: list[str] = []

        @operator(
            "unit_test_base_op",
            display_name="Unit Test Detector",
            category="ai_infer",
            description="Verifies BaseOperator lifecycle",
            task="detection",
        )
        class UnitTestOp(BaseOperator):
            model_id: ModelRef = Param(
                type="ModelRef",
                task="detection",
                pack_id="unit.pack",
                label="Model",
                required=True,
            )
            conf: float = Param(
                type="Float",
                default=0.4,
                min=0.1,
                max=0.9,
                step=0.05,
                hot_patch=True,
            )
            mode: str = Param(
                type="Enum",
                default="fast",
                options=["fast", "accurate"],
                group="advanced",
            )

            def setup(self, ctx: OperatorContext) -> None:
                events_seen.append(f"setup:{ctx.artifact_path('bundle')}:{self.mode}")

            def on_param_update(self, changed, ctx: OperatorContext) -> None:
                del ctx
                events_seen.append(f"update:{sorted(changed.keys())}:{self.conf}")

            def process(self, frame: FrameView):
                return {
                    "conf": self.conf,
                    "mode": self.mode,
                    "shape": list(frame.array.shape[:2]),
                }

            def teardown(self) -> None:
                events_seen.append("teardown")

        desc = get_operator_descriptor("unit_test_base_op")
        self.assertIsNotNone(desc)
        assert desc is not None
        self.assertEqual(desc["displayName"], "Unit Test Detector")
        self.assertEqual(desc["category"], "ai_infer")
        self.assertEqual(desc["task"], "detection")
        port_map = {p["name"]: p for p in desc["inputPorts"]}
        self.assertEqual(port_map["model_id"]["ui"]["widget"], "model_select")
        self.assertEqual(port_map["model_id"]["ui"]["task"], "detection")
        self.assertEqual(port_map["model_id"]["ui"]["packId"], "unit.pack")
        self.assertTrue(port_map["conf"]["ui"]["hotPatch"])
        self.assertEqual(port_map["mode"]["valueSchema"]["enum"], ["fast", "accurate"])
        self.assertEqual(port_map["mode"]["ui"]["group"], "advanced")

        inst = UnitTestOp()
        ctx = OperatorContext.from_config(
            "unit_test_base_op",
            {
                "model_id": "mdl_1",
                "model_artifacts": [{"format": "bundle", "path": "/tmp/fake.bundle"}],
                "preprocessContract": {"colorSpace": "RGB"},
            },
        )
        self.assertEqual(ctx.artifact_path("bundle"), "/tmp/fake.bundle")
        self.assertEqual(ctx.preprocess_contract["colorSpace"], "RGB")
        inst.apply_params({"model_id": "mdl_1", "conf": 0.5, "mode": "accurate"})
        inst.setup(ctx)
        frame = FrameView(frame_id=1, array=np.zeros((16, 24, 3), dtype=np.uint8), annotations={})
        self.assertEqual(inst.process(frame), {"conf": 0.5, "mode": "accurate", "shape": [16, 24]})

        changed = inst.apply_params({"model_id": "mdl_1", "conf": 0.75, "mode": "accurate"})
        self.assertEqual(changed, {"conf": 0.75})
        inst.on_param_update(changed, ctx)
        self.assertEqual(inst.process(frame)["conf"], 0.75)
        inst.teardown()

        self.assertEqual(
            events_seen,
            [
                "setup:/tmp/fake.bundle:accurate",
                "update:['conf']:0.75",
                "teardown",
            ],
        )

    def test_framedag_cli_pack_pipeline_and_local_train(self) -> None:
        cli = PLATFORM_ROOT / "tools" / "framedag_cli.py"
        demo_pack = PLATFORM_ROOT.parent / "framedag-example-packs" / "packs" / "vision-detection-demo"
        val_p = subprocess.run(
            [sys.executable, str(cli), "pack", "validate", str(demo_pack)],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(val_p.returncode, 0, val_p.stderr + val_p.stdout)
        self.assertIn("[OK]", val_p.stdout)

        with tempfile.TemporaryDirectory(prefix="fd_m4_cli_") as td:
            root = Path(td)
            yaml_file = root / "cascade.pipeline.yaml"
            yaml_file.write_text(
                "schema: framedag.pipeline\n"
                "name: cli-demo\n"
                "executionProfile: auto_best\n"
                "nodes:\n"
                "  - id: src\n"
                "    op: io.frame_source\n"
                "  - id: crop\n"
                "    op: vision.crop_by_detections\n"
                "edges:\n"
                '  - "src:frame -> crop:frame"\n',
                encoding="utf-8",
            )
            pval = subprocess.run(
                [sys.executable, str(cli), "pipeline", "validate", str(yaml_file)],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(pval.returncode, 0, pval.stderr + pval.stdout)
            self.assertIn("2 nodes, 1 edges", pval.stdout)

            # Create minimal YOLO dataset dir and run `framedag train local`
            ds_dir = root / "ds"
            (ds_dir / "images" / "train").mkdir(parents=True)
            (ds_dir / "labels" / "train").mkdir(parents=True)
            from PIL import Image
            Image.new("RGB", (32, 32), (10, 20, 30)).save(ds_dir / "images" / "train" / "0.png")
            (ds_dir / "labels" / "train" / "0.txt").write_text("0 0.5 0.5 0.4 0.4\n", encoding="utf-8")
            (ds_dir / "data.yaml").write_text("names: [defect]\n", encoding="utf-8")

            out_dir = root / "train_out"
            tr_p = subprocess.run(
                [
                    sys.executable,
                    str(cli),
                    "train",
                    "local",
                    "--pack",
                    str(demo_pack),
                    "--recipe",
                    "box_template_detector",
                    "--dataset",
                    str(ds_dir),
                    "--epochs",
                    "2",
                    "--output",
                    str(out_dir),
                    "--export",
                    "export_detector_bundle",
                ],
                text=True,
                capture_output=True,
                check=False,
            )
            self.assertEqual(tr_p.returncode, 0, tr_p.stderr + tr_p.stdout)
            self.assertTrue((out_dir / "exported" / "export_detector_bundle").is_dir())


if __name__ == "__main__":
    unittest.main()
