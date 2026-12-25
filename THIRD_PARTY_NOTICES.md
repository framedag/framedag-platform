# FrameDAG Platform Third-Party Notices

This document summarizes third-party software and assets used by
`framedag-platform`, together with the license obligations that apply when
distributing source or binary artifacts. It supplements (and does not replace)
each upstream project's license text.

## C++ / build dependencies

| Component | License | Notes |
| --- | --- | --- |
| OpenCV | Apache-2.0 | Core image processing |
| OpenSSL | Apache-2.0 | Crypto/TLS |
| SQLite3 | Public Domain | Control-plane persistence |
| zlib | Zlib | Zip export |
| nlohmann_json | MIT | JSON |
| Boost (system) | Boost Software License 1.0 | Asio / Beast HTTP |
| gRPC | Apache-2.0 | Worker/control-plane RPC |
| protobuf | BSD-3-Clause | gRPC serialization |
| spdlog | MIT | Logging |
| FFmpeg (libavformat/libavcodec/libswscale/libavutil) | LGPL-2.1+ or GPL depending on build | See FFmpeg warning below |
| libnice | LGPL-2.1-or-later / MPL-1.1 (dual) | WHEP/ICE, dynamically linked |
| libsrtp2 | BSD-3-Clause | SRTP |
| GLib / GObject 2.0 | LGPL-2.1-or-later | Dynamically linked, required by libnice |
| GoogleTest | BSD-3-Clause | Tests only |
| ONNX Runtime (downloaded by `scripts/setup_deps.sh`) | MIT | `third_party/onnxruntime/` is gitignored; its `LICENSE` and `ThirdPartyNotices.txt` must be included in any binary distribution |
| LibTorch (optional, user-provided) | BSD-3-Clause | Not bundled |
| OpenVINO (optional, user-provided) | Apache-2.0 | Not bundled |
| TensorRT / CUDA (optional, user-provided) | NVIDIA proprietary EULA | **Do not redistribute** in FrameDAG packages/containers; users must install separately |

## Frontend (studio/)

Direct and transitive dependencies are recorded in `studio/package-lock.json`.
The audited set is predominantly MIT, ISC, Apache-2.0, BSD-3-Clause, 0BSD and
BlueOak-1.0.0. `lightningcss` / `lightningcss-linux-x64-gnu` (build-time native
dependency of Tailwind/Vite) are MPL-2.0; retain their copyright/license notice
and do not modify their source without complying with MPL-2.0. When shipping the
built frontend, include this file and the applicable MPL-2.0 license text.

## Python sandbox / optional runtime dependencies (not vendored)

| Package | License |
| --- | --- |
| numpy | BSD-3-Clause |
| Pillow | HPND |
| onnxruntime | MIT |
| torch / torchvision | BSD-3-Clause |
| safetensors | Apache-2.0 |
| einops | MIT |
| huggingface_hub | Apache-2.0 |
| gsplat | Apache-2.0 |
| opencv-python-headless | Apache-2.0 |
| imageio | BSD-2-Clause |
| imageio-ffmpeg | BSD-2-Clause (check bundled FFmpeg binary's GPL/LGPL status before redistribution) |
| plyfile | MIT |

Package versions are not pinned in this repository; verify the license of the
exact installed versions and generate an SBOM before commercial distribution.
Model-specific dependencies and their licenses are declared per pack in the
separate `framedag-example-packs` repository.

## External example packs

SAM / VGGT / 4DGS example operators, model manifests, demo data and their
third-party notices are maintained in the separate
[`framedag-example-packs`](https://github.com/framedag/framedag-example-packs) repository (not included in this
repository). Those models and datasets have separate licenses, including the
non-commercial VGGT-1B checkpoint (CC-BY-NC-4.0); see that repository's
`NOTICE.md` and `THIRD_PARTY_NOTICES.md`. Nothing in this repository grants
rights beyond those upstream model/dataset licenses.

## Studio design-system inspiration

FrameDAG Studio's light/dark surface tokens, hairline shadows, segmented
controls, empty states and pixel-grid loading state are adapted from the visual
language of [Beautiful UI](https://www.beautifului.dev/) (MIT License,
Copyright (c) 2026 Shane Levine). No upstream component source is vendored; the
theme is implemented locally in `studio/src/index.css` and
`studio/src/components/`.

## FFmpeg license boundary

`services/engine_worker` & `libs/framedag_core` dynamically link against system
FFmpeg (`libavformat`, `libavcodec`, `libswscale`, `libavutil`). Ubuntu's
`libavcodec60` package is built with GPL components (`--enable-gpl`, including
libx264/libx265). Distributing FrameDAG binaries/containers linked to
GPL-enabled FFmpeg may require satisfying GPL obligations; the project itself is
Apache-2.0 (Apache-2.0 is compatible with GPLv3 but not GPLv2-only).

- Use an **LGPL-only** FFmpeg build (`--disable-gpl --disable-nonfree`, without
  libx264/libx265) for Apache-2.0 binary redistribution, or isolate GPL
  components in a separately distributed optional package/process.
  `scripts/build_ffmpeg_lgpl.sh` builds a pinned FFmpeg 6.1.2 LGPL-only prefix
  and verifies that no `--enable-gpl` / libx264 / libx265 is present.
- Include the applicable FFmpeg license text (LGPL-2.1+ or GPL) with any
  distribution.

## Redistribution checklist

Include in any binary build, installer or container image:

- `LICENSE`
- `NOTICE`
- `THIRD_PARTY_NOTICES.md`
- ONNX Runtime `LICENSE` and `ThirdPartyNotices.txt` (from the downloaded SDK)
- LGPL-2.1 license text for libnice / GLib, and the FFmpeg license text used
- MPL-2.0 license text if the compiled Studio bundle includes `lightningcss`

Note: `third_party/onnxruntime/` and `studio/node_modules/` are gitignored and
not present in a clean source checkout; generate the notice bundle at packaging
time.
