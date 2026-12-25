<p align="center">
  <img src="brand/framedag-mark.svg" alt="FrameDAG" width="76" height="76" />
</p>

# FrameDAG

**Frame-level Visual DAG Platform** · [framedag.com](https://framedag.com)

FrameDAG 是一个独立部署的帧级机器视觉 / 计算机视觉算法编排与推理平台，采用 **纯 C++20 核心执行引擎（OpenCV + 插件化 C ABI 算子）**、**独立 Python 共享内存算子沙箱（POSIX `/dev/shm` + UDS 零拷贝）**、**现代认证控制面（Ed25519 JWT / `HttpOnly` Refresh 轮换 / 前缀化 Scoped API Key / OIDC JWKS）** 与 **React Flow Web Studio（FrameDAG Studio）**。

> 可选集成：FrameDAG 支持独立运行（内置 `source.test_pattern`、`source.video_or_rtsp` 与 WebSocket 叠加预览），也可通过标准 WHIP/WHEP/REST 与 `framedag`（FrameDAG WebRTC 媒体服务器）对接。品牌标识与技术命名规范见 [`BRAND.md`](BRAND.md)。

## 架构总览

```text
framedag-platform/
├── BRAND.md                    # 品牌规范（FrameDAG 命名、配色、Logo 用法）
├── brand/framedag-mark.svg     # 品牌图形标识
├── proto/                      # gRPC / Protobuf 契约 (FrameDAGWorkerService / FrameDAGControlService)
├── sdk/
│   ├── cpp/                    # C++ 插件 SDK：<framedag_sdk/...>、framedag_inference、libframedag_sdk.a
│   └── python/                 # Python 插件 SDK：framedag_sdk (FrameView/@operator/Event v1)
├── libs/
│   ├── framedag_auth/          # Ed25519 JWT, scrypt, framedag_sk_ API Key, OIDC/JWKS, CredentialVault (AES-256-GCM)
│   └── framedag_core/          # ImageBuffer, FramePacket, Event v1, DagSpec (Kahn 拓扑排序), PluginLoader, ZipWriter
├── plugins/
│   ├── builtin_cv/             # cv.preprocess, cv.threshold_contour, cv.geometry_measure
│   ├── builtin_tracking/       # track.bytetrack, rule.polygon_zone, sink.hard_example
│   └── builtin_python_proxy/   # python.sandbox_op (UDS + /dev/shm 零拷贝代理, 超时熔断与自动拉起)
├── python_sandbox/             # Python 算子沙箱宿主与运行时 (framedag_sandbox: host + builtin operators)
├── services/
│   ├── engine_worker/          # C++20 DAG 执行引擎 + device/ (SADP/ISAPI/ONVIF/DHIP/mDNS/V4L2) + stream/ (MediaStreamHub/LiveStreamIn/WhepStreamIn/Gb28181StreamIn/MotionDetector)
│   └── control_plane/          # Boost.Beast HTTP/WS + SQLite WAL + gRPC + Gb28181SipServer + PolicyEngine 控制面
├── studio/                     # FrameDAG Studio: Vite + React 19 + TypeScript + Tailwind v4 + shadcn/ui + React Flow + Three.js 3D Viewer
├── tests/                      # GTest/CTest 单元、Python 沙箱、MediaStreamHub、WHEP、策略引擎、设备发现/ONVIF/ISAPI/GB28181 与集成测试
└── scripts/                    # setup_deps.sh, start_framedag.sh
```

## 快速构建与测试

### 0. 编译器要求

- 需要支持 C++20 `std::format` 的编译器：**最低 GCC 13+**（推荐并已验证 **GCC 14.3**）。
- GCC 12 及更早版本没有 `<format>`，配置阶段会直接报错。
- Ubuntu 22.04 如默认仍为 GCC 12，可安装新工具链并切换默认编译器：

```bash
sudo add-apt-repository -y ppa:ubuntu-toolchain-r/test
sudo apt-get update && sudo apt-get install -y gcc-14 g++-14
sudo update-alternatives --install /usr/bin/gcc gcc /usr/bin/gcc-14 140
sudo update-alternatives --install /usr/bin/g++ g++ /usr/bin/g++-14 140
sudo update-alternatives --install /usr/bin/c++ c++ /usr/bin/g++-14 140
g++ --version   # 应显示 14.x
```

### 1. 准备依赖

```bash
# 安装系统依赖（Ubuntu/Debian）；推理/训练框架插件由独立示例 pack 构建
./scripts/setup_deps.sh
```

### 2. 编译与运行 CTest

```bash
cmake -S . -B build -G Ninja
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure --verbose --timeout 60
```

> 测试中的 H.264 回环（`whep_native_client` / `gb28181_native_sip_and_ps`）优先使用
> `libopenh264`。若本机 FFmpeg 为 GPL 构建且仅提供 `libx264`，运行测试时可临时设置
> `FRAMEDAG_ALLOW_GPL_ENCODERS=1`；生产构建/分发请使用 LGPL-only FFmpeg（见 `scripts/build_ffmpeg_lgpl.sh`）。

平台核心不直接链接 ONNX Runtime、OpenVINO、TensorRT 或 LibTorch：所有框架推理/训练实现均由独立
示例 pack 使用平台 SDK（C++ `sdk/cpp` / Python `sdk/python`）从零实现并构建。
Worker 支持多个 `--plugin-dir`（或 `FRAMEDAG_PLUGIN_DIRS`）加载外部插件；控制面从 pack manifest
（`FRAMEDAG_PACK_MANIFESTS`）读取 `modelBinding` 元数据注入规则与 `trainer` 声明（可用
`FRAMEDAG_TRAINER_BIN` 覆盖）。插件 SDK 说明见 [`docs/PLUGIN_SDK.md`](docs/PLUGIN_SDK.md)。

包含 11 个核心测试套件（覆盖核心认证/图执行、Worker gRPC 与设备能力、Python 沙箱/自定义算子、类型化图像节点图及控制面集成；所有推理/训练框架端到端测试位于独立示例 pack 仓库）：
- `framedag_core_and_auth`：scrypt / `framedag_sk_` API Key / Ed25519 & HS256 JWT / `ImageBuffer` / `DagSpec` 拓扑与环检测 / `ZipWriter`
- `engine_and_worker`：完整 DAG（OpenCV 轮廓/测量 → ByteTrack → ROI 区域规则 → 难点收集）、Event v1 派生/来源归因/`event_policy` 开关、Worker 设备探测与 gRPC 预览/多流同步
- `image_graph`：类型化图像节点图（曝光/灰度/通道提取/缩放/旋转/遮罩/参数 socket/自定义 Python 图像算子）、标签坐标同步变换、检测插件混排与 per-port 调试输出
- `python_shm_sandbox`：1080p BGR8 POSIX `/dev/shm` 零拷贝 IPC、`SIGKILL` 后自动拉起恢复与动态算子切换
- `media_stream_hub_and_ffmpeg`：FFmpeg 探测、`MediaStreamHub` 1-to-N 零拷贝扇出、`pre_roll_sec` 预录环形缓冲与 `on_demand` 空闲释放
- `whep_native_client`：RFC 6184 H.264 解包与完整回环端到端测试（`libopenh264` 或显式 `FRAMEDAG_ALLOW_GPL_ENCODERS=1` 下的 `libx264` → SRTP → `libnice` ICE → OpenSSL DTLS → FFmpeg 解码 + `HTTP DELETE` 释放）
- `policy_engine_and_triggers`：跨零点时间窗 / 时区 / 排除日期 / 外部事件锁存与冷却 / 上游级联 / `MotionDetector` 静态与运动检测
- `device_discovery_and_vault`：`CredentialVault` AES-256-GCM 静态加解密与篡改拒绝 / 回环多协议扫描（SADP / ONVIF WS-Discovery / DHIP / CIDR）与指纹去重
- `onvif_and_isapi_clients`：Mock 海康 ISAPI HTTP MD5 Digest 与 ONVIF SOAP `WS-UsernameToken` SHA-1 Digest（含探测、通道/Profile、PTZ 与校时/重启）
- `gb28181_native_sip_and_ps`：内置 `Gb28181SipServer` 全链路（`REGISTER` 401 MD5 Digest / `Catalog` / `DeviceControl` PTZ / `INVITE` / `Gb28181StreamIn` RTP MPEG-PS H.264 解复用与解码 / `BYE`）
- `control_plane_integration`：登录 / Refresh 轮换重放防护 / Scoped Key `403` / 设备管理与通道流联动 / 视频流 CRUD 与凭据脱敏 / 策略 CRUD 与 Dry-Run 仿真 / 触发历史 / 热更新 / 统一事件检索统计与 NDJSON 导出 / WebSocket 事件流 / HMAC Webhook 投递 / YOLO & COCO ZIP 导出

[`framedag-example-packs`](https://github.com/framedag/framedag-example-packs) 中包含从零实现并构建的完整示例 pack（插件源码、构建脚本、训练器、测试用例与证据）：
- `packs/onnx-inference`：C++ ONNX Runtime 插件源码（`ort.yolo_detect` / `ort.classifier` + benchmark/capabilities 扩展 ABI）、模型上传/压测/元数据注入、完整推理 DAG 与 Event v1
- `packs/openvino-inference`：C++ OpenVINO 插件源码（`ov.yolo_detect` / `ov.classifier`）、manifest `modelBinding` 元数据注入与推理 e2e
- `packs/tensorrt-inference`：C++ TensorRT 插件源码（`trt.yolo_detect` / `trt.classifier`）、Engine 缓存/元数据注入与推理 e2e
- `packs/libtorch-training`：C++ LibTorch 插件与独立训练器源码（`torch.classifier` / `framedag_trainer`）、数据集上传 → GPU 训练任务 → 模型自动注册 → 推理部署 → 分类事件；含原生 C++ workflow 测试与 Playwright UI 实测记录

pack 工具会先在 `packs/<pack>/build` 构建 native 插件/训练器，再由平台 Worker/Control Plane 加载执行 e2e：
```bash
python3 tools/framedag_pack.py build example.onnx-inference --platform-root ../framedag-platform --build-dir ../framedag-platform/build
python3 tools/framedag_pack.py e2e --platform-root ../framedag-platform --build-dir ../framedag-platform/build
python3 tools/framedag_pack.py e2e example.onnx-inference example.openvino-inference example.tensorrt-inference example.libtorch-training \
  --platform-root ../framedag-platform --build-dir ../framedag-platform/build
```

### 3. 启动服务与 Studio

```bash
# 启动控制面 (:4000 / gRPC :50081 / GB28181 UDP :5060) 与引擎节点 (:50080)
./scripts/start_framedag.sh

# 启动 Web Studio (Vite + /framedag-api 同源代理)
cd studio && npm install && npm run dev
```

Studio 与算子目录元数据支持 **English / 简体中文** 双语：默认英文，界面与登录页均提供语言切换，选择持久化在 `localStorage`（`framedag_locale`）。所有 `t(...)` 文案位于 `studio/src/i18n/zh.ts`。

## 扩展示例 Pack 仓库（非核心内置）

平台核心只提供通用 C ABI 原生插件加载（`framedag_register_operators`、可选
`framedag_plugin_capabilities` / `framedag_benchmark_model`）、Python 沙箱、`python.custom_op` /
`python.sandbox_op`、`operator_dir` 加载、控制面自定义算子注册表以及 `params` 参数透传。
**SAM / VGGT / 4DGS 属于 Python 扩展示例，ONNX Runtime / OpenVINO / TensorRT / LibTorch 属于 native 扩展示例**，
它们均不内置在平台核心，独立维护在
[`framedag-example-packs`](https://github.com/framedag/framedag-example-packs) 仓库中：

- `packs/sam`：SlimSAM/SAM ONNX 分割示例（`sam_segment_py`）。
- `packs/vggt`：VGGT-1B 多帧/多视图三维重建示例（`vggt_reconstruct_py`）。
- `packs/fourdgs`：4D 高斯泼溅单视图/多视图动态重建示例（`fourdgs_reconstruct_py`）。
- `packs/onnx-inference`：从零实现的 ONNX Runtime native 插件源码、构建脚本与推理 e2e。
- `packs/openvino-inference`：从零实现的 OpenVINO native 插件源码、构建脚本与推理 e2e。
- `packs/tensorrt-inference`：从零实现的 TensorRT native 插件源码、构建脚本与推理 e2e。
- `packs/libtorch-training`：从零实现的 LibTorch native 插件与 `framedag_trainer` 源码、训练/推理 e2e。
- 包格式：`framedag.pack.v1` manifest（`framedag-pack.json`）；通过 `tools/framedag_pack.py validate/register` 校验与注册，或 Studio 自定义算子 / `python.custom_op` 的 `operator_dir` + `params` 加载。
- 示例文档、依赖、演示与许可证均在外部仓库：
  - [`framedag-example-packs/README.md`](https://github.com/framedag/framedag-example-packs/blob/main/README.md)
  - [`docs/FOUNDATION_MODELS.md`](https://github.com/framedag/framedag-example-packs/blob/main/docs/FOUNDATION_MODELS.md)
  - [`docs/4D_GAUSSIAN_SPLATTING.md`](https://github.com/framedag/framedag-example-packs/blob/main/docs/4D_GAUSSIAN_SPLATTING.md)

## 图像处理节点与自定义算法节点

DAG 编排现已支持类型化图像节点图：节点之间通过 `Frame` / `Mask` / 标量 / `Color` /
`Transform2D` 等类型化 socket 连接，参数也是可连接的 socket（未连接时填写内联字面值）。

- **内置图像节点**：曝光补偿（线性光 EV）、灰度（Rec.601/709）、颜色通道提取、像素格式转换、
  缩放（stretch/fit/fill）、旋转（扩展画布）、裁剪、翻转、矩形/椭圆/多边形/阈值遮罩、
  遮罩反转/合并/羽化/应用/合成、高斯模糊、阈值二值化、参数节点（数值/数学/比较/条件选择）
  与图像尺寸查询。
- **几何与标注一致性**：缩放/旋转/裁剪/翻转会同步变换检测框、分割/OCR bbox、区域/关键点
  坐标；可选的 Mask 输入会随同一变换重采样，空间不一致时明确报错。
- **按需求值**：以 sink 为根拉取上游，扇出共享不可变输出，未连接分支不执行；支持字面值
  热更新和单帧 per-port 预览调试。
- **自定义算法节点**：Python 侧 `python.custom_op` 从 `operator_dir` 动态加载用户 `@operator`
  文件；C++ 侧可通过 `sdk/cpp/include/framedag_sdk/framedag_operator.h` 实现独立 `.so` 插件并由 Worker
  `--plugin-dir` 加载（完整从零示例见 `framedag-example-packs` 的 ONNX / OpenVINO / TensorRT / LibTorch pack）。
  现有 C++ 推理/CV 插件无需修改即可与图像节点混排。
- **Studio 节点编辑器**：多端口类型化节点、按类型着色/形状的句柄、节点内联参数控件、类型
  连线校验、分类搜索节点库、节点位置持久化以及调试端口切换。
- 详细格式、节点清单与示例见 [`docs/IMAGE_NODE_GRAPH.md`](docs/IMAGE_NODE_GRAPH.md)。

## 训练工作流与外部训练器

平台同时支持推理工作流和训练工作流，二者共享类型化节点模型、模型注册表与 Studio：

- **训练工作流**：数据集 → 训练/评估 → 模型注册。平台核心提供训练任务 API、作业目录、
  状态/进度/指标/日志、取消与模型自动注册；训练器进程由外部 pack 的 `trainer` 声明提供
  （控制面从 `FRAMEDAG_PACK_MANIFESTS` 解析，`FRAMEDAG_TRAINER_BIN` 可覆盖；LibTorch 参考实现见
  `packs/libtorch-training/native/trainer`），支持 `auto/cuda/cpu` 设备选择。
- **数据集 API**：`GET/POST /v1/datasets`、`GET/DELETE /v1/datasets/:id`；当前支持图像分类
  数据集上传（图像 + 标签）。
- **训练任务 API**：`POST/GET /v1/training-jobs`、`GET /v1/training-jobs/:id`、
  `POST /v1/training-jobs/:id/cancel`；详情包含进度、指标、日志、模型 ID 和输出目录。
- **推理节点**：`torch.classifier` 由 `packs/libtorch-training` 构建的 native 插件提供，
  加载训练产出的原生 LibTorch/TorchScript 分类模型，输出分类 annotations 和统一事件；
  模型路径、标签、架构、输入尺寸、设备由控制面按照 pack manifest 的 `modelBinding` 自动注入。
- **Studio「模型训练」页面**：创建/浏览数据集、提交训练任务、实时查看进度和指标、取消任务，
  训练完成后模型自动出现在模型库并可用于 `torch.classifier` 节点（需加载 libtorch-training pack 插件）。
- Studio 算法开发信息架构与「模型训练 → 模型库 → 推理编排」核心研发闭环设计见
  [`docs/ALGORITHM_DEV_LOOP.md`](./docs/ALGORITHM_DEV_LOOP.md)。
- **自定义训练算法**：Studio「模型训练 → 新建训练算法」可创建/保存自定义 Python 训练算法（源码 + 动态配置 schema），控制面以外部进程按 trainer 协议执行并自动注册模型；详见 [`docs/CUSTOM_TRAINING_ALGORITHMS.md`](./docs/CUSTOM_TRAINING_ALGORITHMS.md)。
- 详细设计与实现状态见 [`docs/TRAINING_WORKFLOWS.md`](docs/TRAINING_WORKFLOWS.md)。

## 多流与多输入编排

- **部署多流绑定**：`POST /v1/deployments` 支持 `inputs: [{name, streamId}, ...]`（兼容 `streamId` / `streamIds`），一个部署可同时订阅多路 MediaStreamHub 视频流，Worker gRPC `DeployRequest.inputs` 传递完整绑定。
- **引擎同步与多输入 ABI**：`DagExecutor::bindStreams()` 对多流做 barrier/latest 同步，输出携带命名 `inputs` 的 `FramePacket`；`FrameDAGFrameContext` 追加 `inputs` / `input_count`，Python 沙箱通过多 SHM 槽位向 `FrameView.inputs` 提供多输入视图（`max_inputs` 可配置）。
- **多视角扩展示例**：外部示例 VGGT pack（[`framedag-example-packs/packs/vggt`](https://github.com/framedag/framedag-example-packs/tree/main/packs/vggt)）可通过 `python.custom_op` 接收多路命名视图并联合重建，输出 `views` / `stream_ids` / `input_names` 与多相机 camera JSON。
- 详细设计、API、算子 ABI 与验证说明见 [`docs/MULTI_STREAM_MULTI_INPUT.md`](docs/MULTI_STREAM_MULTI_INPUT.md)。

## 推理运行时与加速

FrameDAG 将全部推理/训练后端作为外部插件接入，平台核心仅保留通用 C ABI/SDK、插件加载器、模型/训练编排 API 与 manifest 驱动的元数据规则：

- **`ort.*`（ONNX Runtime）**：源码在 [`packs/onnx-inference/native`](https://github.com/framedag/framedag-example-packs/tree/main/packs/onnx-inference/native)，构建为独立 `.so`，支持多 Execution Provider 与 CPU 回退，并实现 capabilities/benchmark 扩展 ABI。
- **`ov.*`（Intel OpenVINO）**：源码在 [`packs/openvino-inference/native`](https://github.com/framedag/framedag-example-packs/tree/main/packs/openvino-inference/native)，支持 `cpu` / `gpu` / `npu` / `auto`、FP16 与模型缓存。
- **`trt.*`（NVIDIA TensorRT）**：源码在 [`packs/tensorrt-inference/native`](https://github.com/framedag/framedag-example-packs/tree/main/packs/tensorrt-inference/native)，支持 ONNX → TensorRT Engine、FP16/FP32、Engine 缓存与 CUDA Runtime。
- 模型 API 支持任意 `runtime` 标识、`device` / `precision` / `backendOptions` 元数据与确定性 `cacheKey`；`BenchmarkModel` 由插件实现的 `framedag_benchmark_model` ABI 提供。
- 控制面不再按 `ort.` / `ov.` / `trt.` / `torch.` 等前缀写死元数据注入：改为从 `FRAMEDAG_PACK_MANIFESTS` 中每个算子的 `modelBinding` 声明解析输入映射（`$path`、`$device`、`$precision`、`$executionBackend`、`$backendOptions` 等）。
- 所有 native pack 通过 `scripts/build_native.sh` 构建并链接平台 C++ SDK（`libframedag_sdk.a`），Worker 通过重复 `--plugin-dir`（或 `FRAMEDAG_PLUGIN_DIRS`）加载。

详细配置、算子配置示例、构建选项与缓存策略见 [`docs/INFERENCE_BACKENDS.md`](docs/INFERENCE_BACKENDS.md)。

## 扩展示例演示：4D 高斯泼溅（4DGS）

- 示例位置：独立仓库 [`framedag-example-packs/packs/fourdgs`](https://github.com/framedag/framedag-example-packs/tree/main/packs/fourdgs)（不属于平台核心）。
- 单视图演示：D-NeRF `bouncingballs` 单目序列，预览 [fourdgs_demo_single_view_preview.mp4](https://github.com/framedag/framedag-example-packs/blob/main/packs/fourdgs/demo/outputs/fourdgs_demo_single_view_preview.mp4)；
- 多视图演示：MV4DBench `rabbit_rigged` 4 视角同步视频，预览 [fourdgs_demo_multi_view_preview.mp4](https://github.com/framedag/framedag-example-packs/blob/main/packs/fourdgs/demo/outputs/fourdgs_demo_multi_view_preview.mp4)；
- 复现脚本位于外部仓库 `packs/fourdgs/scripts/prepare_fourdgs_demo.py` 与 `run_fourdgs_demo.py`；演示配置使用 `python.custom_op` + `params`，Studio 重建页对事件中的 `preview_video` Artifact 做通用视频预览。
- 详见 [`framedag-example-packs/docs/4D_GAUSSIAN_SPLATTING.md`](https://github.com/framedag/framedag-example-packs/blob/main/docs/4D_GAUSSIAN_SPLATTING.md)。

## 浏览器三维重建查看器

Studio 内置「三维重建」页面，可直接在浏览器查看 **PLY 点云 / GLB 模型 / 镜头位姿**：

- 示例重建算子可输出 `point_cloud` (PLY)、`glb` (glTF 2.0 binary)、`camera_poses` (JSON) 与 `preview_video` (MP4) 等 Artifact；
  Studio 对事件中的视频 Artifact 提供通用预览播放。
- 浏览器端基于 Three.js 解析 PLY / GLB，绘制相机中心、视锥、帧号与运动轨迹，支持自动适配、
  旋转/平移/缩放、点大小、网格/坐标轴开关与 PNG 截图。
- 支持从重建事件列表或事件卡片「3D 查看」进入，也支持拖拽本地 `.ply` / `.glb` / `.json` 文件预览。
- 详细说明见 [`docs/3D_VIEWER.md`](docs/3D_VIEWER.md)。

## 媒体资产、录像与事件联动

- 设计基线见 [`docs/MEDIA_ASSET_VOD_DESIGN.md`](docs/MEDIA_ASSET_VOD_DESIGN.md)：
  媒体采集与分段封装位于 framedag 媒体面（RecordingAgent），资产目录、回放/点播、事件联动与 Studio 交互位于 framedag-platform 控制面，媒体文件存储于本地缓存/MinIO/S3，元数据存储于 SQLite/PostgreSQL。
- 已实现基础链路：framedag HLS 分段录制 -> platform `/v1/recordings`、`/v1/assets`、`/v1/clips` API -> 资产化与签名 HLS 播放 -> Studio「Media Library」页面 -> Event v1 事件标记与 PolicyEngine `media_action` 自动剪辑 -> 保留策略清理与 Prometheus 指标。

## 统一事件模型 (Event v1)

FrameDAG 将外部 native 插件（ONNX Runtime / OpenVINO / TensorRT / LibTorch）与 Python 沙箱自定义算子等推理输出，
以及 OpenCV/规则等检测算法输出统一为 **Event v1** 事件：

- **结构化 Envelope**：`schemaVersion / eventType / category / severity / source{runtime,backend,precision,operatorType,nodeId,modelId} / frameId / groupKey / tags / artifacts / payload / notify`。
- **自动事件提取**：节点新增 `detections` / `classifications` / `segmentations` / `reconstruction` / `measurements` / `judgement` / `ocr` 自动转为规范事件；支持 `event_policy` 阈值、类型过滤、节流与 `emit_events` 开关。
- **持久化与查询分析**：SQLite `events` 扩展结构化列与索引；`GET /v1/events` 支持多条件过滤/分页，`GET /v1/events/stats` 提供置信度、分类、来源、节点分布与时间趋势，`GET /v1/events/export` 导出 NDJSON。
- **实时与外部通知**：`WS /v1/ws/events` 实时推送；Webhook 订阅支持类型通配符、级别过滤、HMAC-SHA256 签名、失败重试与投递历史。
- **Studio 集成**：事件中心支持筛选、统计分析、Webhook 订阅管理与难例闭环，历史/实时叠加帧均携带事件。

详细事件定义、策略配置、API、Webhook 签名与验证说明见 [`docs/EVENTS.md`](docs/EVENTS.md)。

## 关键特性

- **多协议设备管理与局域网发现**：
  - **海康 SADP + ISAPI**：`SADPScanner`（UDP `239.255.255.250:37020`）发现设备与未激活状态，`IsapiClient` 实现 RFC 2617 HTTP MD5 Digest 探测、通道同步、PTZ 与运维（校时/重启/测连）。
  - **ONVIF**：`OnvifClient` 实现 WS-Discovery（UDP `239.255.255.250:3702`）与 SOAP `WS-UsernameToken` SHA-1 Digest 鉴权（自动对齐设备时钟），支持 Profile/RTSP URI 拉取、PTZ 与运维。
  - **原生 GB/T 28181**：控制面内置纯 C++20 `Gb28181SipServer`（`REGISTER` 401 MD5 Digest、`Keepalive`、`Catalog`、`Alarm`、`INVITE`/`ACK`/`BYE`、8 字节校验和 `DeviceControl` PTZ），Worker 侧 `Gb28181StreamIn` 支持 UDP 与 TCP-Passive (RFC 4571) RTP MPEG-PS 自定义 FFmpeg `AVIOContext` 无阻塞解复用（含无 PSM 场景 Annex-B H.264/HEVC 嗅探）直入 `MediaStreamHub`。
  - **扩展发现协议**：支持大华 DHIP（UDP `239.255.255.251:37810`）、mDNS（`_rtsp._tcp.local` / `_onvif._tcp.local`）、本地 USB/V4L2（`/dev/video*`）与受控 CIDR 网段探测（上限 `/24` / 254 主机）。
  - **Device → Channel → Stream 映射与凭据金库**：MAC/SN/GB-ID 指纹去重与 DHCP IP 变更自动同步关联视频流；设备离线级联挂起 `PolicyEngine`（`SUSPENDED_OFFLINE`）；所有设备密码通过 `CredentialVault`（AES-256-GCM）静态加密存储，接口绝不回显明文；实时监控页针对支持 PTZ 的绑定流自动提供快捷云台控制卡片。
- **多协议视频流管理 (`MediaStreamHub`)**：
  - 对齐 `framedag` 的 `FrameSource → MediaFrameMulticaster` 架构，实现 1-to-N 零拷贝 `shared_ptr<const ImageBuffer>` 分发、独立订阅者限频队列、`pre_roll_sec` 预录缓冲与 `on_demand` 空闲自动释放。
  - **FFmpeg `LiveStreamIn`**：支持 RTSP、RTMP、HTTP-FLV、HLS、SRT、MJPEG、V4L2、本地文件与 `test_pattern` 合成测试流，内置超时中断（`TimeoutHandler`）、指数退避重连与首帧探测。
  - **原生 C++20 `WhepStreamIn`**：基于 `libnice` + OpenSSL memory-BIO DTLS-SRTP + `libsrtp2` + RFC 6184 H.264 / RFC 7741 VP8 解包 + RTCP PLI，零 `libwebrtc` 重依赖。
  - **推流/网关钩子**：支持 `POST /v1/streams/ingest-hook` 对接推流服务或外部 GB28181 网关；列表/日志中所有凭据自动脱敏为 `***`。
  - **FrameDAG 可选运行时集成**：不再区分 `local` / `framedag_only` / `hybrid` 运行模式；本地源始终可用，FrameDAG 可在 Settings / `PUT /v1/settings/framedag` 中运行时启用、停用、修改 Edge URL 与 API Key（加密存储、不回显明文），并与本地流同时接入同一个 DAG。详见 [`docs/FRAMEDAG_RUNTIME_INTEGRATION.md`](docs/FRAMEDAG_RUNTIME_INTEGRATION.md)。
  - **本地视频经 FrameDAG 导入**：`POST /v1/framedag/local-video`（Studio「导入本地视频」）将本地视频上传到 FrameDAG `streaming-ins`（自动创建/复用 session），注册 `protocol=framedag` 流并创建 `platform-sources` 订阅；支持 `contentBase64`、`localPath`（转发字节）或共享路径 `url`。
  - **裸流 WS 预览**：通过 `WS /v1/ws/streams/:id/preview` 在挂载算法前即可实时预览与探测。
- **算法生效策略引擎 (`PolicyEngine`)**：
  - 支持 **7×24 跨零点时间窗**（时区 + `exclude_dates` 节假日排除）、**Webhook/PLC 外部事件**（`POST /v1/triggers/fire`，支持 `hold_sec`/`cooldown_sec`/`pre_roll_sec`）、**Worker 轻量运动侦测预触发**（`MotionDetector`）及 **跨流视觉事件级联**。
  - 支持 `ANY` / `ALL` / `NOT` 组合逻辑、`compute_gate` / `fps_profile` / `alert_gate` 三种门控模式，以及人工覆写（`MANUAL_FORCE_ON` / `MANUAL_SUPPRESSED` / 清除覆写）与 **Dry-Run 仿真评估器**。
- **多流多输入编排**：一个部署可绑定多路 MediaStreamHub 流，引擎按输入名 barrier 同步为多输入帧包，Python 沙箱与 C ABI 插件可同时读取多路图像，多视角扩展示例可联合重建。
- **双执行模式**：`realtime_stream`（`drop_oldest` 有界队列保低延迟）与 `strict_deterministic`（`block_and_preserve` 无丢帧保质检完整性）。
- **单帧步进调试**：Studio 中一键执行 `DebugSingleFrame`，查看每个节点的耗时、预览图与标注 JSON。
- **在线热更新**：在监控页鼠标绘制 ROI 多边形，通过 `PATCH /v1/deployments/:id/nodes/:nodeId` 不断流生效。
- **统一事件与通知**：推理框架/检测算法输出自动生成结构化 Event v1（事件类型/来源/节点/帧/置信度/Artifacts），控制面 SQLite 落库并提供多条件检索、统计分析、NDJSON 导出、`WS /v1/ws/events` 实时推送与带 HMAC 签名的 Webhook 订阅通知。
- **浏览器三维重建查看**：重建类事件输出 PLY / GLB 点云与 `framedag.cameras.v1` 镜头位姿 JSON，Studio 内置 Three.js 查看器支持事件 Artifact 与本地文件预览、相机视锥/轨迹可视化与截图，并通用支持事件视频 Artifact 预览。
- **难例数据闭环**：支持置信度区间自动回流（`sink.hard_example`）与告警人工标注（确认/误报/加难例），一键导出标准 **YOLO** / **COCO** ZIP 包。
- **安全认证**：访问令牌仅驻留内存，Refresh Token 经 `HttpOnly` Cookie 轮换与家族吊销；服务间调用使用 `framedag_sk_<id>.<secret>` 前缀化 Scoped API Key。

## 环境变量

| 变量 | 说明 | 默认值 |
| --- | --- | --- |
| `FRAMEDAG_ADMIN_USER` | 初始管理员用户名 | `admin` |
| `FRAMEDAG_ADMIN_PASSWORD` | 初始管理员密码（必须显式设置；`scripts/start_framedag.sh` 未设置时会生成随机密码并打印） | — |
| `FRAMEDAG_DATA_DIR` | SQLite DB、密钥、模型、快照与难例目录 | `./framedag_data` |
| `FRAMEDAG_CREDENTIAL_KEY` | 可选 `CredentialVault` AES-256-GCM 主密钥（默认自动生成 `<dataDir>/device_master.key`） | — |
| `FRAMEDAG_OIDC_ISSUER` | 可选 OIDC Issuer URL | — |
| `FRAMEDAG_OIDC_CLIENT_ID` | 可选 OIDC Client ID | — |

GB/T 28181 SIP 服务默认关闭，需显式 `--gb28181-enable` 并配置 `--gb28181-password`（或 `FRAMEDAG_GB28181_PASSWORD`）。相关 CLI：`--gb28181-enable`、`--gb28181-disable`、`--gb28181-host`、`--gb28181-port`、`--gb28181-sip-id`、`--gb28181-realm`、`--gb28181-password`、`--gb28181-auto-adopt`。

## 许可证

Apache-2.0（见 [`LICENSE`](LICENSE)、[`NOTICE`](NOTICE)）。

- 第三方组件与依赖许可证汇总：见 [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md)。
- **扩展示例模型与演示数据不适用 Apache-2.0**：SAM / VGGT / 4DGS 示例 pack 及其模型/演示数据独立维护在 [`framedag-example-packs`](https://github.com/framedag/framedag-example-packs)，各自遵循上游许可证（例如 VGGT-1B 为 CC-BY-NC-4.0，MV4DBench 为 CC-BY-4.0）；不随本平台仓库分发，详见外部仓库 `NOTICE.md` 与 `THIRD_PARTY_NOTICES.md`。
- **FFmpeg / libnice / GLib**：本仓库动态链接系统库；二进制分发请使用 LGPL-only FFmpeg（`--disable-gpl`，不含 libx264/libx265），可使用 `scripts/build_ffmpeg_lgpl.sh` 构建并校验，并随分发附带 `LICENSE`、`NOTICE`、`THIRD_PARTY_NOTICES.md`、`LICENSES/` 及 LGPL 许可文本。
- **可选专有依赖**：TensorRT / CUDA 为 NVIDIA 专有许可，须由用户自行安装，不得随 FrameDAG 分发；OpenVINO 为 Apache-2.0。LibTorch（BSD-3-Clause）与 ONNX Runtime（MIT）由外部示例 pack 使用，不在平台核心分发。
