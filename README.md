# VisionFlow — C++20 机器视觉与深度学习算法平台

VisionFlow 是一个独立部署的机器视觉 / 计算机视觉算法编排与推理平台，采用 **纯 C++20 核心执行引擎（OpenCV + ONNX Runtime）**、**独立 Python 共享内存算子沙箱（POSIX `/dev/shm` + UDS 零拷贝）**、**现代认证控制面（Ed25519 JWT / `HttpOnly` Refresh 轮换 / 前缀化 Scoped API Key / OIDC JWKS）** 与 **React Flow Web Studio**。

> 可选集成：VisionFlow 支持独立运行（内置 `source.test_pattern`、`source.video_or_rtsp` 与 WebSocket 叠加预览），也可通过标准 WHIP/WHEP/REST 与 `owt-server` 对接。

## 架构总览

```text
vision-platform/
├── proto/                      # gRPC / Protobuf 契约 (VisionWorkerService / VisionControlService)
├── libs/
│   ├── vision_sdk/             # 稳定 C ABI v1 算子插件接口 (vision_register_operators)
│   ├── vision_auth/            # Ed25519 JWT, scrypt, vis_sk_ API Key, OIDC/JWKS 客户端
│   └── vision_core/            # ImageBuffer, FramePacket, DagSpec (Kahn 拓扑排序), PluginLoader, ZipWriter
├── plugins/
│   ├── builtin_cv/             # cv.preprocess, cv.threshold_contour, cv.geometry_measure
│   ├── builtin_ort/            # ort.yolo_detect, ort.classifier (ONNX Runtime C++ SDK)
│   ├── builtin_tracking/       # track.bytetrack, rule.polygon_zone, sink.hard_example
│   └── builtin_python_proxy/   # python.sandbox_op (UDS + /dev/shm 零拷贝代理, 超时熔断与自动拉起)
├── python_sandbox/             # 独立 Python 算子宿主与 SDK (@operator, edge_defect_py, color_anomaly_py)
├── services/
│   ├── engine_worker/          # 高性能 C++20 DAG 执行引擎 + stream/ (StreamHub / LiveStreamIn / WhepStreamIn / MotionDetector)
│   └── control_plane/          # Boost.Beast HTTP/WS + SQLite WAL + gRPC + PolicyEngine 控制面
├── studio/                     # Vite + React 19 + TypeScript + Tailwind v4 + shadcn/ui + React Flow
├── tests/                      # GTest/CTest 单元、ORT、Python 沙箱、StreamHub、原生 WHEP、策略引擎与端到端集成测试
└── scripts/                    # setup_deps.sh, start_vision.sh
```

## 快速构建与测试

### 1. 准备依赖

```bash
# 安装系统依赖（Ubuntu/Debian）与 ONNX Runtime C++ SDK
./scripts/setup_deps.sh
```

### 2. 编译与运行 CTest

```bash
cmake -S . -B build -G Ninja
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure --verbose --timeout 60
```

包含 7 个测试套件：
- `vision_core_and_auth`：scrypt / `vis_sk_` API Key / Ed25519 & HS256 JWT / `ImageBuffer` / `DagSpec` 拓扑与环检测 / `ZipWriter`
- `engine_and_ort`：完整 DAG（OpenCV → ORT YOLO → 分类 → ByteTrack → ROI 区域规则 → 几何测量 → 难例收集）与 `BenchmarkModel`
- `python_shm_sandbox`：1080p BGR8 POSIX `/dev/shm` 零拷贝 IPC、`SIGKILL` 后自动拉起恢复与动态算子切换
- `stream_hub_and_ffmpeg`：FFmpeg 探测、`StreamHub` 1-to-N 零拷贝扇出、`pre_roll_sec` 预录环形缓冲与 `on_demand` 空闲释放
- `whep_native_client`：RFC 6184 H.264 解包与完整回环端到端测试（`libx264` → SRTP → `libnice` ICE → OpenSSL DTLS → FFmpeg 解码 + `HTTP DELETE` 释放）
- `policy_engine_and_triggers`：跨零点时间窗 / 时区 / 排除日期 / 外部事件锁存与冷却 / 上游级联 / `MotionDetector` 静态与运动检测
- `control_plane_integration`：登录 / Refresh 轮换重放防护 / Scoped Key `403` / 视频流 CRUD 与凭据脱敏 / 策略 CRUD 与 Dry-Run 仿真 / 触发历史 / 模型压测 / 热更新 / YOLO & COCO ZIP 导出

### 3. 启动服务与 Studio

```bash
# 启动控制面 (:4000 / gRPC :50081) 与引擎节点 (:50080)
./scripts/start_vision.sh

# 启动 Web Studio (Vite + /vision-api 同源代理)
cd studio && npm install && npm run dev
```

## 关键特性

- **多协议视频流管理 (`StreamHub`)**：
  - 对齐 `owt-server` 的 `FrameSource → MediaFrameMulticaster` 架构，实现 1-to-N 零拷贝 `shared_ptr<const ImageBuffer>` 分发、独立订阅者限频队列、`pre_roll_sec` 预录缓冲与 `on_demand` 空闲自动释放。
  - **FFmpeg `LiveStreamIn`**：支持 RTSP、RTMP、HTTP-FLV、HLS、SRT、MJPEG、V4L2、本地文件与 `test_pattern` 合成测试流，内置超时中断（`TimeoutHandler`）、指数退避重连与首帧探测。
  - **原生 C++20 `WhepStreamIn`**：基于 `libnice` + OpenSSL memory-BIO DTLS-SRTP + `libsrtp2` + RFC 6184 H.264 / RFC 7741 VP8 解包 + RTCP PLI，零 `libwebrtc` 重依赖。
  - **推流/网关钩子**：支持 `POST /v1/streams/ingest-hook` 对接推流服务或 GB28181 网关；列表/日志中所有凭据自动脱敏为 `***`。
  - **裸流 WS 预览**：通过 `WS /v1/ws/streams/:id/preview` 在挂载算法前即可实时预览与探测。
- **算法生效策略引擎 (`PolicyEngine`)**：
  - 支持 **7×24 跨零点时间窗**（时区 + `exclude_dates` 节假日排除）、**Webhook/PLC 外部事件**（`POST /v1/triggers/fire`，支持 `hold_sec`/`cooldown_sec`/`pre_roll_sec`）、**Worker 轻量运动侦测预触发**（`MotionDetector`）及 **跨流视觉事件级联**。
  - 支持 `ANY` / `ALL` / `NOT` 组合逻辑、`compute_gate` / `fps_profile` / `alert_gate` 三种门控模式，以及人工覆写（`MANUAL_FORCE_ON` / `MANUAL_SUPPRESSED` / 清除覆写）与 **Dry-Run 仿真评估器**。
- **双执行模式**：`realtime_stream`（`drop_oldest` 有界队列保低延迟）与 `strict_deterministic`（`block_and_preserve` 无丢帧保质检完整性）。
- **单帧步进调试**：Studio 中一键执行 `DebugSingleFrame`，查看每个节点的耗时、预览图与标注 JSON。
- **在线热更新**：在监控页鼠标绘制 ROI 多边形，通过 `PATCH /v1/deployments/:id/nodes/:nodeId` 不断流生效。
- **难例数据闭环**：支持置信度区间自动回流（`sink.hard_example`）与告警人工标注（确认/误报/加难例），一键导出标准 **YOLO** / **COCO** ZIP 包。
- **安全认证**：访问令牌仅驻留内存，Refresh Token 经 `HttpOnly` Cookie 轮换与家族吊销；服务间调用使用 `vis_sk_<id>.<secret>` 前缀化 Scoped API Key。

## 环境变量

| 变量 | 说明 | 默认值 |
| --- | --- | --- |
| `VISION_ADMIN_USER` | 初始管理员用户名 | `admin` |
| `VISION_ADMIN_PASSWORD` | 初始管理员密码 | `vision-admin-change-me` |
| `VISION_DATA_DIR` | SQLite DB、密钥、模型、快照与难例目录 | `./vision_data` |
| `VISION_OIDC_ISSUER` | 可选 OIDC Issuer URL | — |
| `VISION_OIDC_CLIENT_ID` | 可选 OIDC Client ID | — |
