# FrameDAG Brand Guide

<p align="center">
  <img src="brand/framedag-mark.svg" alt="FrameDAG mark" width="88" height="88" />
</p>

## Identity

| Item | Value |
| --- | --- |
| Product name | **FrameDAG** |
| Website | [framedag.com](https://framedag.com) |
| Studio product name | **FrameDAG Studio** |
| Tagline | **Frame-level Visual DAG Platform** |
| 中文定位 | 帧级视觉 DAG 编排与推理平台 |
| Repositories | [`framedag-platform`](https://github.com/framedag/framedag-platform) (this platform), [`framedag`](https://github.com/framedag/framedag) (WebRTC & media server) |

FrameDAG is written as one word with a capital `F` and `DAG`: `FrameDAG`.
Do not write `Framedag`, `Frame-DAG`, or `Frame Dag` in user-facing copy.

## Logo

- Primary mark: [`brand/framedag-mark.svg`](brand/framedag-mark.svg)
- Studio favicon: [`studio/public/favicon.svg`](studio/public/favicon.svg)
- The mark combines a viewfinder frame with a three-node directed acyclic graph,
  representing frame-level inference and DAG orchestration.

### Palette

| Token | Hex | Usage |
| --- | --- | --- |
| Frame Ink | `#18181B` | Mark background, primary text, dark UI surfaces |
| Frame Signal | `#10B981` | Primary accent, active/healthy state |
| Frame Mint | `#34D399` | Secondary graph node / highlights |
| Frame Mist | `#A7F3D0` | Light graph node / soft accents |
| Frame Paper | `#FAFAFA` | Mark strokes, light UI surfaces |

Use the mark on light or dark neutral surfaces with clear space of at least 25%
of the mark width. Do not recolor, stretch, or add effects to the mark.

## Naming and Technical Identifiers

The project was formerly branded **VisionFlow**. The FrameDAG rebrand uses a
clean break across user-facing and technical identifiers:

| Surface | FrameDAG value |
| --- | --- |
| CMake project | `framedag` |
| Control-plane binary | `framedag_control_plane` |
| Worker binary | `framedag_worker` |
| CMake option | `FRAMEDAG_BUILD_TESTS` |
| Environment variables | `FRAMEDAG_*` (e.g. `FRAMEDAG_DATA_DIR`, `FRAMEDAG_ADMIN_PASSWORD`) |
| Default data directory | `./framedag_data` |
| Default database | `<dataDir>/framedag.db` |
| Default admin password | `framedag-admin-change-me` |
| API key prefix | `framedag_sk_` |
| Refresh cookie | `framedag_refresh` |
| JWT issuer / audience | `framedag-control-plane` / `framedag-studio` |
| Studio API proxy prefix | `/framedag-api` |
| Python sandbox package | `framedag_sandbox` |
| Plugin C ABI symbol | `framedag_register_operators` |
| Protobuf packages | `framedag.common`, `framedag.worker` |
| gRPC services | `FrameDAGWorkerService`, `FrameDAGControlService` |
| Prometheus metric prefix | `framedag_` |
| Start script | `scripts/start_framedag.sh` |

## Voice

- Direct, technical, and concrete.
- Prefer “FrameDAG” over “the platform” in headings and product copy.
- Keep generic computer-vision terminology such as “machine vision” /
  “机器视觉” unchanged where it describes the domain rather than the brand.
- Third-party names such as Hikvision, ONVIF, GB/T 28181, and OWT remain intact.
