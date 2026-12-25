# 以 FrameDAG Agent 方式接入 framedag：详细设计（v2）

> 状态：设计稿（v2），仅设计，不含实现代码
>
> 关系：本文替代 [FRAMEDAG_SOURCE_INTEGRATION.md](./FRAMEDAG_SOURCE_INTEGRATION.md) 中“独立 Source Gateway / 平台自建 WHEP 接入”的目标架构；上一版中的 MediaStreamHub 音频模型、pre-roll、策略/测试思路可继续复用。

## 1. 结论与边界建议

**方向可行，而且比“新增 Source Gateway 自定义协议”更契合 framedag 现有架构。** framedag 的 `framedag_recording_agent` / `framedag_streaming_agent` 已经演示了标准模式：

1. Agent 启动时通过 `ClusterWorkerClient` 向 Cluster Manager 注册 `purpose + ip + grpcPort`，由心跳维持存活与负载；
2. 需要媒体的服务调用 `MediaHub::AddServerSideMediaSubscription`；
3. MediaHub 解析目标 stream 的内部媒体源地址，调度/调用对应 Agent 的 gRPC `Start*`；
4. Agent 用 `framedag_base::InternalClient` 直连 MediaHub/音频/视频 Agent 的 `InternalServer`，按 `Frame` 收压缩音视频，复用 `FFmpegFrameDecoder` / `AudioDecoder` 解码；
5. `DeleteMediaSubscription` → MediaHub 调 Agent `Stop*`，资源回收。

把平台的 **C++ 引擎侧** 做成一个 `framedag_platform_agent`（`purpose="platform"`），可以完全复用这条已经存在的控制面与内部分发链路，**不再需要**：

- 平台自建 WHEP 客户端/会话 JWT/端点会话；
- 上一版设计的 `source_gateway.proto`、自定义 gRPC 媒体线协议、租约/幂等/媒体流分块协议；
- 平台自己的 WHEP/H.264/Opus depacketizer 与 `FFmpegAudioDecoder` 重写（可直接用 framedag 的 `FFmpegFrameDecoder`/`framedag_audio::AudioDecoder`）；
- 在 framedag 中解析平台会话状态（MediaHub 的 `m_mediaSubscriptions` 就是订阅状态）。

但建议**不要把平台整个控制面塞进同一个 Agent 进程**：

- **`framedag_platform_agent`（新建，framedag 形态的 Agent）**：承载平台引擎侧——`MediaStreamHub`、`DagExecutor`、`TypedGraph`、插件加载器、Python 沙箱代理、本地/直连流组件（保留）+ 新增的 `PlatformAgent` gRPC 服务与 `FrameDAGWorkerService`（供平台控制面下发 DAG/部署/策略）。可横向扩展，由 Cluster Manager 调度/上报负载。
- **`framedag_control_plane`（保持独立进程）**：平台业务控制面（Studio HTTP/WS、SQLite、认证/审计、模型/训练管理、策略、事件存储）。它是“平台领域”的有状态控制面，不适合作为 Cluster Manager 的媒体 worker 被调度/驱逐；但可以作为普通服务与 framedag 通过 Edge API/gRPC 交互。
- **`framedag-trainer` 与 `python_sandbox`** 保持独立进程/子进程，不进入 Agent。
- 如果需要一个“单机一体化”部署，可提供一个 supervisor/Compose 把 `framedag_cluster_manager + media_hub + platform_agent + platform_control_plane + python_sandbox` 一起启动；但生产仍建议控制面与 Agent 分离。

> 可选进阶：未来希望 framedag Edge API/Console 统一管理平台，可把平台控制面注册为 `purpose="platform-control"` 的服务或通过 framedag Portal 反向代理 `/platform-api`；这属于管理面集成，不影响本文媒体链路。

---

## 2. 目标架构

```text
                          ┌──────────────────────── framedag cluster ────────────────────────┐
  WHIP/WHEP/RTSP/SIP ──►  │ Portal · MediaHub · WebRTC/Audio/Video Agent · SIP        │
  MediaStreaming-in / 摄像头    │         │  AddServerSideMediaSubscription(type="platform")           │
                          │         │  - resolve audio/video InternalSource                   │
                          │         │  - schedule/resolve platform agent (Cluster Manager)    │
                          │         ▼                                                         │
                          │  ┌──────────────────── framedag_platform_agent ────────────────┐ │
                          │  │ PlatformAgent gRPC  ◄──── MediaHub (Start/Stop/Get)      │ │
                          │  │ FrameDAGWorkerService gRPC ◄──── platform_control_plane     │ │
                          │  │                                                             │ │
                          │  │ FramedagInternalMediaStreamIn (IMediaStreamIn)                        │ │
                          │  │   └─ InternalClient(TCP/TLS) ◄── MediaHub/音视频 Internal │ │
                          │  │        ├─ FFmpegFrameDecoder → ImageBuffer                  │ │
                          │  │        └─ AudioDecoder → PCM AudioFrame                     │ │
                          │  │ MediaStreamHub（1-to-N 零拷贝 / 限频 / pre-roll / 音频订阅）      │ │
                          │  │ DagExecutor + 插件 + Python 沙箱代理 + 本地流组件（保留）    │ │
                          │  └───────────────────────────▲─────────────────────────────────┘ │
                          └──────────────────────────────┼───────────────────────────────────┘
                                                         │ Worker gRPC (deploy/status/events)
                          ┌──────────────────────────────┴───────────────────────────────────┐
                          │            framedag-platform control_plane（独立）                │
                          │ Studio REST/WS · SQLite · PolicyEngine · 模型/训练 · 事件 · 审计 │
                          │ FramedagControlClient ──► framedag Edge API (平台源订阅)   │
                          └──────────────────────────────────────────────────────────────────┘
```

### 2.1 关键角色对应

| framedag 现有角色 | 平台对应角色 |
| --- | --- |
| `framedag_recording_agent` / `framedag_streaming_agent`（`purpose="recording"` / `"streaming"`） | `framedag_platform_agent`（`purpose="platform"`，可复用平台现有 50080 端口） |
| `RecordingAgent` / `StreamingAgent` gRPC `Start*` / `Stop*` / `List*` | `PlatformAgent` gRPC `StartMediaSession/StopMediaSession/ListMediaSessions` |
| `RecordingAgent` / `StreamingAgent` 用 `InternalClient` 拉流并解码 | `FramedagInternalMediaStreamIn` 用 `InternalClient` 拉流并解码 |
| `MediaHub::AddServerSideMediaSubscription("recording"` / `"streaming")` | `AddServerSideMediaSubscription("platform")` / `DeleteMediaSubscription` |
| `ManagementApiServer` `/v1/sessions/:session/{recordings\|streaming-outs}` | `/v1/sessions/:session/platform-sources` |
| `ClusterWorkerClient` 注册与心跳 | 同一套 `ClusterWorkerClient`，`purpose="platform"` |
| `InternalClient` + `Frame(format,payload,length,timeStamp,additionalInfo)` | 平台适配层直接接收，转成 `ImageBuffer` / `AudioFrame` 后送入 MediaStreamHub |

### 2.2 与上一版方案的关键差异

| 维度 | v1（Source Gateway / WHEP） | v2（平台 Agent 化） |
| --- | --- | --- |
| 媒体协议 | 新定义 `source_gateway.proto` + 分轨 gRPC 媒体流 | 复用 framedag `InternalClient`/`InternalServer` 二进制 TCP/TLS 帧协议 |
| 编解码 | 平台自己扩展 WHEP 解包/解码 | 复用 framedag `FFmpegFrameDecoder`、`framedag_audio::AudioDecoder` |
| 订阅控制 | 平台控制面自己调网关开/关会话 | MediaHub `AddServerSideMediaSubscription("platform")` 统一编排；订阅列表在 MediaHub 可见 |
| 集群调度 | 平台自建 worker 选择 | 复用 Cluster Manager：`Schedule(purpose="platform")` / `GetWorkerAttr`、负载心跳 |
| 流类型 | 需自行处理 forward/mixed/selector | MediaHub `resolveMediaStreamInternalSourceLocked` 已统一处理 forward 与 mixed view |
| 音视频同步/关键帧反馈 | 自定义时间戳/关键帧 RPC | 复用 `Frame.timeStamp` + `FrameDestination::deliverFeedbackMsg(REQUEST_KEY_FRAME)` |
| 控制面 | 平台控制面 + 网关两套生命周期 | 平台控制面仍管流/部署/策略；framedag 管会话订阅生命周期；需在平台控制面加少量 reconciler |
| 本地组件 | 保留 | 保留；Agent 二进制在未配置 cluster 时仍可独立本地运行 |

---

## 3. Agent 进程内部设计

### 3.1 现有平台引擎代码的拆分

将 `services/engine_worker` 中可复用逻辑抽成 CMake 库（名字建议 `framedag_engine_core`）：

- 复用：`MediaStreamHub`、`MediaStreamTypes`、`IMediaStreamIn`、`LiveMediaStreamIn`、`WhepMediaStreamIn`、`Gb28181MediaStreamIn`、`MediaSource`、`FFmpegVideoDecoder`、`MotionDetector`、`DagExecutor`、`TypedGraph`、`PluginLoader`、`WorkerService`、`device/*`。
- 新增/改造：
  - `FramedagInternalMediaStreamIn.{h,cpp}`（新的 `IMediaStreamIn` 实现）；
  - `PlatformAgentService.{h,cpp}`（framedag `PlatformAgent` gRPC 服务）；
  - `AudioFrame`/`AudioSubscriber`/`MediaStreamHub` 音频支持（复用 v1 设计第 6.4/6.5 节思路）；
  - `MediaInputPolicy` 运行时策略检查（`local` / `framedag_only` / `hybrid`）；
  - `FramedagMediaBridge`：把 `Frame` 格式解码并转换到 `ImageBuffer`/`AudioFrame`。
- 两个可执行目标：
  1. `framedag_worker`：现有独立 Worker，不依赖 framedag 库，用于 `local` 模式/兼容部署；
  2. `framedag_platform_agent`：链接 `framedag_engine_core` + framedag 的 `framedag_base`、`framedag_protos`、`framedag_cluster_client`（以及 `framedag_audio_agent_lib` 的音频解码器；如音频解码放平台侧则链接平台解码器），同时注册两个 gRPC 服务。未提供 `--cluster` 时也可作为独立 worker 运行。

> 构建依赖建议：Agent 主体代码留在 `framedag-platform` 仓库，framedag 提供可被外部消费的 CMake 目标/头文件/proto 生成产物，或采用 framedag 可选 `FRAMEDAG_ENABLE_PLATFORM_AGENT` 把平台作为子项目引入。避免把平台大量依赖（OpenCV/ORT/LibTorch/Python）塞进 framedag 默认构建；Agent 目标默认关闭/单独构建。

### 3.2 Agent 启动配置与注册

`framedag_platform_agent` 新增参数（与现有 Agent 习惯一致）：

```text
--ip <ip>                    gRPC 监听 IP（默认 127.0.0.1）
--grpc-port <port>           统一 gRPC 端口（默认沿用 50080；同时注册 FrameDAGWorkerService 与 PlatformAgent）
--cluster <addr>             Cluster Manager 地址（如 127.0.0.1:10080；未设置则纯本地模式）
--worker-id <id>             Cluster Worker ID（如 platform-1）
--region / --isp             上报 Cluster Manager 的 CapacityInfo
--control <addr>             平台控制面 gRPC（上报心跳/状态/事件）
--plugin-dir <dir>           算子插件目录
--python-bin <path>          Python 沙箱解释器路径（沿用现有 FRAMEDAG_PYTHON_BIN）
--media-input-policy <mode>  local | framedag_only | hybrid（默认 local，生产建议 framedag_only）
--metrics-port <port>        复用 framedag MetricsHttpServer / 平台指标
--tls-ca <path>              InternalClient 访问 framedag 内部 TLS 的 CA（若开启）
```

- 注册：`ClusterWorkerClient` `purpose="platform"`、`ip=cfg.grpcIp`、`grpcPort=cfg.grpcPort`、`workerId`、`loadProvider` 返回 Agent 负载（active deployments、active media sessions、CPU/GPU 用量或归一化值）。`CapacityInfo` 上报支持的 video decode 编解码器（从实际解码能力生成）以及 region/isp。
- 与平台控制面：保留现有 `WorkerService` 向控制面的 `registerWorker/heartbeat/reportEvent/reportMediaStreamStatus` 逻辑；`WorkerInfo` 增加字段：`sourceProviders=["framedag"]`、`framedagWorkerId`、`clusterRegistered`、`mediaInputPolicy`、`capacity`（GPU/编解码）。
- 双注册关系：
  - Cluster Manager 负责 framedag 侧发现与 MediaHub `Schedule("platform", ...)`；
  - 平台控制面负责流/部署编排与选择目标 Agent（见第 6 节 placement 规则）；
  - Agent 必须是两者都能看到的同一 `id`/`ip:grpcPort`（建议 `workerId == cluster workerId`，控制面持久化 `streams.workerId` 即 Cluster Worker ID）。

### 3.3 `PlatformAgent` gRPC 服务设计

在独立 `framedag-contracts` 仓库中维护 `proto/platform_agent.proto`（`framedag.platform_agent` 包）：

```proto
syntax = "proto3";
package framedag.platform_agent;
import "access_agent.proto";

// 与其他 Agent 的 InternalSource 对齐；建议后续抽到公共 proto
message MediaSource {
  string id = 1;
  string ip = 2;
  int32 port = 3;
  bool useTls = 4;
  string tlsCaFile = 5;
}

message StartMediaSessionRequest {
  string id = 1;                  // MediaHub subscription id (subId)
  string platform_stream_id = 2;  // 平台 streams.id，作为 MediaStreamHub mediaStreamId
  string session_id = 3;
  string from_media_stream_id = 4;      // framedag 解析出的具体 mediaStreamId（forward/mixed）
  MediaSource audio_source = 5;
  MediaSource video_source = 6;
  bool enable_audio = 7;
  bool enable_video = 8;
  uint64 generation = 9;          // 平台源解析代际，防旧会话覆盖新会话
  string options_json = 10;       // 平台附加配置（jitter/pre_roll/selector 元数据等，白名单解析）
}

message MediaSessionInfo {
  string id = 1;
  string platform_stream_id = 2;
  string session_id = 3;
  string from_media_stream_id = 4;
  string status = 5;              // connecting | online | reconnecting | stopped | error
  bool has_audio = 6;
  bool has_video = 7;
  uint64 frames_video = 8;
  uint64 frames_audio = 9;
  string last_error = 10;
  string worker_id = 11;
  int64 timestamp_ms = 12;
}

message MediaSessionList { repeated MediaSessionInfo sessions = 1; }

service PlatformAgent {
  rpc StartMediaSession(StartMediaSessionRequest) returns (MediaSessionInfo) {}
  rpc StopMediaSession(framedag.IdRequest) returns (framedag.SimpleReply) {}
  rpc GetMediaSession(framedag.IdRequest) returns (MediaSessionInfo) {}
  rpc ListMediaSessions(framedag.Empty) returns (MediaSessionList) {}
}
```

- `StartMediaSession` 语义：幂等（按 `id` 或 `platform_stream_id` 键）；若同 `id` 已存在且参数一致返回现有 info；若 `generation` 更高则平滑替换；若 `platform_stream_id` 已被另一活动会话占用且 generation 不高于现有则返回 `ALREADY_EXISTS`。启动异步连接，`Start` 成功返回即注册 MediaStreamHub 会话（状态 `connecting`，后续经状态回调和 `GetMediaSession` 查询）。
- `StopMediaSession`：移除 `InternalClient`、停止 MediaStreamHub 会话、join 线程，幂等；用于 MediaHub `DeleteMediaSubscription`。
- 注意：**平台部署/策略/事件仍走 `FrameDAGWorkerService`**（DeployPipeline/StopPipeline/UpdateNodeConfig/SetDeploymentActivation/ReportEvent/MediaStreamPreview 等），`PlatformAgent` 只负责媒体会话生命周期，避免两个协议职责混在一起。

### 3.4 MediaHub 改动

严格复用现有 `recording/streaming` 模式：

1. `MediaAgentBridge` 新增：
   - `resolvePlatformAgent(taskOrId, endpointOut, err)`：优先按 `targetAgentId` 用 Cluster Manager `GetWorkerAttr` 查询 `purpose="platform"` 的 worker 地址；否则调 `Schedule(purpose="platform", task=platformMediaStreamId)`；若配置了固定地址（`MediaHubConfig::platformAgentAddress`，用于单机/测试）则回退直接地址。与现有 `resolveRecordingAgent` / `resolveStreamingAgent` 同构。
   - `startPlatformMediaSession(endpoint, StartMediaSessionRequest, infoOut, err)`。
   - `stopPlatformMediaSession(endpoint, subId, err)`。
2. `ServerMediaSubscriptionRequest` / `AddServerSideMediaSubscription` 新增 `subType == "platform"` 分支：
   - 解析 `info.media().audio().from` / `video().from` 的内部源地址（现有 `resolveMediaStreamInternalSourceLocked` 已支持 forward 和 mixed view）；
   - 解析 `targetAgentId`（从 `subInfo.connection`/新增字段透传）与 `platformMediaStreamId`、`generation`、`options`（通过小幅扩展 `media_hub.proto` 的 `ServerMediaSubscriptionRequest` 或放在 `subInfo.attributes` JSON，建议显式字段更清晰、向后兼容）；
   - 调用 `PlatformAgent.StartMediaSession`；把返回的 session info/agent endpoint 写入 `MediaSubscriptionEntry`（`serverSubType="platform"`, `serverSubEndpoint=endpoint`）；
   - 在 `MediaSubscription` proto 中新增 `PlatformMediaSubscriptionInfo` message 字段，承载平台订阅信息。
3. `DeleteMediaSubscription` 分支：`serverType == "platform"` → `stopPlatformMediaSession(serverEp, id)`；失败也移除本地订阅并返回错误信息/日志。
4. `GetMediaSubscriptions`（当前实现忽略 `TypeRequest.type()`，可顺手按 type 过滤，保持其他调用方兼容）；`GetMediaSubscriptionInfo` 返回订阅详情。
5. 订阅生命周期注意：`m_mediaSubscriptions` 当前只在 MediaHub 内存中；MediaHub 重启会丢订阅。由平台控制面复活 reconciler 负责重建（见第 6 节），后续可选在 MediaHub 持久化 subscriptions 或加入管理面查询重建接口。

### 3.5 Edge API 新增路由

沿用并扩展现有 `/v1/sessions/:session/{recordings|streaming-outs}` 模式，新增 `platform-sources`：

- `POST /v1/sessions/:session/platform-sources`
  ```json
  {
    "id": "str_cam_front",              // 可选；用于幂等/平台 streamId 映射
    "platformMediaStreamId": "str_cam_front",
    "media": {
      "video": { "from": "sid_xxx" },
      "audio": { "from": "sid_xxx" }
    },
    "targetAgentId": "platform-1",      // 平台控制面指定，可缺省走 Schedule
    "generation": 3,
    "options": { "jitterBufferMs": 120, "tracks": {"video": true, "audio": true} }
  }
  ```
  内部转为 MediaHub `AddServerSideMediaSubscription(type="platform", sessionId, subInfo)`；返回 `{id, type:"platform", platformMediaStreamId, agentId, status, media, ...}`。
- `GET /v1/sessions/:session/platform-sources`：列出带 type=platform 的订阅（含 agent/state）。
- `GET /v1/sessions/:session/platform-sources/:id`：查询 `GetMediaSubscriptionInfo`。
- `DELETE /v1/sessions/:session/platform-sources/:id`：调用 MediaHub `DeleteMediaSubscription`，触发 Agent 停止。
- 复用现有会话/流/端点查询接口给平台控制面解析 selector：
  - `GET /v1/sessions`、`GET /v1/sessions/:session`
  - `GET /v1/sessions/:session/media-streams`、`GET .../media-streams/:sid`
  - `GET /v1/sessions/:session/endpoints`
  - 未来可加 OAM `WatchMediaSessionMediaStreams` server-stream 事件，减少轮询延迟（首版用轮询 + Agent 状态回调已可用）。
- 鉴权：这些路由走 framedag Edge API 认证；为平台服务账号签发 scoped API Key/JWT（权限至少 `sessions:read`、新增 `platform:subscribe` 或复用 `endpoints:manage`；按最小权限原则新增专用 scope 更好），审计日志记录平台服务身份、session、from stream、platformMediaStreamId、agentId。

---

## 4. 平台侧适配层：`FramedagInternalMediaStreamIn`

### 4.1 职责与结构

`FramedagInternalMediaStreamIn` 实现现有 `IMediaStreamIn`，但**不负责** framedag 订阅协商（这是 MediaHub + PlatformAgentService 的事）：

```text
PlatformAgentService::StartMediaSession(req)
  └─ 创建/替换 FramedagInternalMediaStreamIn(cfg=req, mediaStreamHub 回调)
        ├─ 若 audioSource == videoSource：一个 InternalClient（同时 addAudioDestination/addVideoDestination）
        │   否则：两个 InternalClient（audio/video 各一）
        ├─ Sink(FrameDestination)：
        │    ├─ onFrame(Frame) → 格式判定（isVideoFrame/isAudioFrame）
        │    ├─ 拷贝 payload 到分包有界队列（不阻塞传输线程）
        │    ├─ video worker: FFmpegFrameDecoder → I420 → BGR8 ImageBuffer
        │    ├─ audio worker: AudioDecoder → 48k stereo S16 PCM → AudioFrame
        │    └─ 推送至 MediaStreamHub::onFrame / onAudio
        ├─ 关键帧请求：FrameDestination::deliverFeedbackMsg(REQUEST_KEY_FRAME) → InternalClient 上行
        └─ 状态：Connecting → Online（首帧） / Reconnecting / Error / Stopped
```

- **复用 framedag 解码器**：
  - 视频：`framedag_base::FFmpegFrameDecoder`（FFmpeg 解码链路已支持 H264/H265/VP8/VP9/AV1/I420），输出 `I420Buffer`；通过 libswscale/libyuv（或 OpenCV `cvtColor`）转 BGR8 `framedag_core::ImageBuffer`。若 Input 已是 `FRAME_FORMAT_I420` 直接转换；`FRAME_FORMAT_MSDK` 等不支持格式 → `error unsupported_video_format`。
  - 音频：`framedag_audio::AudioDecoder`（`framedag_audio_agent_lib` 已在 framedag 中提供）将 Opus/PCMU/PCMA/AAC/G722 解码为 48 kHz 双声道 S16；`FRAME_FORMAT_PCM_48000_2` 直接拷贝；输出 `AudioFrame`。
  - 这样不再需要上一版计划为平台新增的 WHEP 音频 depacketizer 与独立 `FFmpegAudioDecoder` 重写（`local` 模式下平台原有 `FFmpegVideoDecoder` 仍保留）。
- **帧格式判断**：使用 `framedag_base::isVideoFrame/isAudioFrame`；不依赖具体流 codec；格式变化时重建解码器并标记 `discontinuity/new epoch`。
- **时间戳**：`Frame.timeStamp` 是源 RTP 时间戳（`uint32`）。适配器按轨道维护时间戳展开（wrap-around）与 timescale（视频 90 kHz、音频 48 kHz，或从流元数据获取），映射到平台单调 `ptsNs`/`timestampMs`；同源音视频共享会话起始墙钟锚点。首个版本可用本地接收时间做锚点 + RTP 差值校正；如后续需要严格音画同步，可在 framedag `Frame`/内部分发协议增加 `captureUnixNs` 或 metadata 扩展（向后兼容），无需新增 RPC。
- **队列与线程**：
  - `InternalClient::onData` 在传输线程回调，`Frame.payload` 仅在回调期间有效，必须拷贝到有界队列（可使用对象池/共享缓冲），不能把指针直接塞进异步队列，也不能在回调里做耗时视频解码。
  - 视频有界队列按时间/包数限制（默认约 500ms）；溢出丢至下一关键帧，记录 `droppedVideoFrames/keyframeAgeMs`；视频解码线程每会话一个（或受控线程池）。
  - 音频独立有界队列（默认 200ms PCM/包）；溢出丢最旧并标记 `discontinuity`，绝不被视频解码阻塞。
  - 解码完成的 `shared_ptr<const ImageBuffer>`/`AudioFrame` 交给 MediaStreamHub 做 1-to-N 零拷贝扇出；MediaStreamHub 下游慢消费者不反压 InternalClient 线程。
- **停止**：`stop()` 先从 FrameSource 移除 destination、销毁 `InternalClient`（关闭 TCP/TLS 连接）、取消/join 解码线程并确保不再回调 MediaStreamHub；严格满足 `IMediaStreamIn::stop()` 语义。

### 4.2 与 MediaStreamHub 的配合

沿用 v1 设计中的 MediaStreamHub 音频扩展，并针对 Agent 模式简化：

- 视频路径保持 `VideoFrameCallback`/`VideoFrame`/`VideoSubscriber` 不变；`MediaStreamHub::createIngest` 新增 `protocol=="framedag"` 分支创建由 PlatformAgent 会话管理的 `FramedagInternalMediaStreamIn`（或直接由 `StartMediaSession` 把已构造实例注册到 MediaStreamHub Session）。
- 音频：新增 `AudioFrame`（`pcm`、`sampleRate=48000`、`channels=2`、`samplesPerChannel`、`ptsNs`、`sequence`、`discontinuity`）、`IMediaStreamIn::setAudioFrameCallback()` 可选回调、`AudioSubscriber`（有界时长队列、非 FPS 限频）、`MediaStreamHub::subscribeAudio()`、音频/视频分别 pre-roll 及 `copyPreRollMedia(streamId, fromMs, toMs)`。
- `MediaStreamStatusUpdate`/`MediaStreamSnapshot`/`ProbeMediaStream` 增加音频/轨道/上游信息（`hasAudio/audioCodec/sampleRate/channels`、`fromMediaStreamId`、`framedagSubId`、`agentId`、`generation`、`reconnectCount`、`droppedAudio` 等），仍兼容旧字段。
- `FramePacket` 可选 `audio` 字段与 `hasVideo/hasAudio`，现有视频算子/插件/Python 沙箱无需改动；音频-only/音视频混合图在后续阶段扩展；多输入 barrier/latest 语义保持（多路 framedag 流各自一个 MediaStreamHub streamId，Agent 本地同步）。
- 多流/多输入：一个部署绑定多路 framedag 流时，平台控制面必须把这几路媒体会话都调度到同一 Agent（见 6.3），使 MediaStreamHub 在本地做 barrier 同步；同一 `platformMediaStreamId` 只创建一个 framedag 订阅，多部署共用 MediaStreamHub 扇出。

### 4.3 `on_demand` / 生命周期边界

- framedag 订阅的生命周期由 **平台控制面 orchestrator** 与 MediaHub 订阅记录共同决定：
  - `always_on`：`/v1/streams/:id/start`（或部署需要）时创建 `platform-source`，`stop` 时删除；Agent 媒体会话一直存在。
  - `on_demand`：控制面在首个绑定部署启动时创建订阅；无活跃部署/订阅者时（依据 Agent 上报的 subscriberCount/MediaStreamHub 状态或控制面部署状态）调用 Edge API 删除订阅；Agent 的 MediaStreamHub 对“外部托管会话”不自行销毁 framedag 订阅（避免越过控制面改 framedag 状态），空闲时向控制面报告 `idle` 由控制面回收。
  - 首版可先简化为：`on_demand` 流在控制面层面等价“部署启动时 start、全部部署停止后 stop”，保留配置字段与后续细粒度空闲超时的兼容。
- `probe`：
  1. 控制面通过 Edge API 校验会话/流/轨道与编解码支持；
  2. 如需首帧 JPEG：创建临时的 `platform-source`（`probe=true` / TTL 约 3s，目标 Agent 已选），等待 Agent 上报首帧或通过现有 `MediaStreamPreview`/snapshot 取图，再调用 DELETE 释放；或后续在 `PlatformAgent` 增加 `ProbeMediaSource` 原子接口。探针会话必须保证异常时也被清理（控制面 finally + reconciler 清理孤儿订阅）。

---

## 5. 平台控制面改造

### 5.1 数据模型与配置

- `streams` 表/返回对象新增：
  - `source_json`（结构化源配置：`{type:"framedag", instanceId, sessionId, selector, tracks, options}`）；
  - `framedag_subscription_id`（MediaHub 返回的 `platform_<n>` subId）；
  - `source_generation`（每次解析/重建递增，传给 `StartMediaSession` 防旧覆盖新）；
  - `source_resolved_json`（最近解析的 `fromMediaStreamId`、tracks、agentId、解析时间/状态）；
  - `workerId` 复用为“承载该流媒体会话的目标 Platform Agent ID”，保证部署与流共置。
- `framedag` 实例配置（配置文件/环境变量或 `framedag_instances` 表）：`id`、`managementBaseUrl`、`portalBaseUrl`（可选展示）、TLS/CA、服务账号凭据/Key 引用（`CredentialVault` 加密存储/不返回给 Studio）、区域/标签。支持多实例（多集群/多区域），流通过 `instanceId` 绑定。
- 输入策略：`media.inputPolicy = local | framedag_only | hybrid` 下发给 Agent 并在控制面校验（与 v1 一致；`framedag_only` 拒绝本地 RTSP/RTMP/FLV/HLS/SRT/MJPEG/V4L2/file/GB28181/WHEP 直连及 `source.video_or_rtsp`/设备直连流）。

### 5.2 `FramedagControlClient`

控制面新增客户端封装 framedag Edge API：

- `listMediaSessions`, `getMediaSession`, `listMediaStreams(session)`, `listEndpoints(session)`：Studio 源选择器与 selector 解析。
- `createPlatformSource(session, request)`、`deletePlatformSource(session, subId)`、`get/listPlatformSources(session)`。
- 健康检查/版本能力（Edge API `/health` 或新增 `/v1/platform/capabilities` 返回 framedag version、是否支持 platform subscription）。
- 超时、重试、脱敏日志、幂等键（`platformMediaStreamId + generation`）；失败映射为平台错误码（`framedag_unavailable`、`source_not_found`、`source_not_published`、`agent_unavailable`、`unauthorized` 等）。
- 认证：服务账号 API Key/JWT（scoped），不在 URI 中带 token；TLS 可配置。

### 5.3 本地视频经 FrameDAG 导入

控制面提供 `POST /v1/framedag/local-video`（scope `streams:write`）并已在 Studio 视频流页面提供“导入本地视频”入口：

1. 接收本地视频（`contentBase64`，Studio 文件选择器使用；或 `localPath` 由控制面读取后转发；或 `url` 直接交给 Edge API）。
2. 若未提供 `sessionId`，调用 Edge API `POST /v1/sessions` 创建会话并标记 `ownedSession=true`。
3. 调用 Edge API `POST /v1/sessions/:session/streaming-ins`；`contentBase64` 会由 Edge API 保存到 `upload_dir`（默认 `<db 目录>/uploads`）并作为本地文件启动 StreamingAgent。
4. 创建 `protocol=framedag` 的平台流（`source.type=framedag`、`sessionId`、`mediaStreamId`、`tracks`），默认 `autoStart=true` 调用 `startFramedagStream` 建立 `platform-sources` 订阅。
5. 任何失败步骤都会回滚：删除已创建的 streaming-in / media stream，以及平台拥有的 session；`DELETE /v1/streams/:id` 会清理带 `managedStreamingIn` 标记的 media stream 和平台创建的 session。
6. 校验错误：缺少视频源返回 `400 missing_video_source`，无效 base64 返回 `400 invalid_base64`，空内容返回 `400 empty_video_content`，无可用 Platform Agent 返回 `503 no_platform_agent_available`，Edge 失败返回 `502 framedag_*_failed`。

### 5.4 控制面流程改造

- **流 CRUD**：`POST/PUT /v1/streams` 校验 `source` schema、instance 存在、严格模式协议检查；可选调用 `listMediaStreams` 预校验；`GET /v1/streams/:id` 返回 `source`、`sourceStatus`（订阅 ID、Agent、解析流、轨道、错误）。
- **源发现/Studio**：`GET /v1/framedag/instances`、`GET /v1/framedag/instances/:id/sessions`、`.../sessions/:session/media-streams`、`.../endpoints` 代理；Studio 新增“FrameDAG 媒体源”选择器，默认 production 类型；本地协议收起到本地模式。
- **启动流 `startMediaStreamInternal`（framedag 分支）**：
  1. 解析 selector → 当前 `fromMediaStreamId` + tracks（从 Edge API `media-streams`）；
  2. 选择/校验目标 Agent（`streams.workerId`，若无则从平台 worker 表按能力/负载/GPU/region 选，且需 `sourceProviders` 含 `framedag`、clusterRegistered 为真；并可通过 Cluster Manager `GetWorkerAttr` 校验）；
  3. 调 Edge API `POST /v1/sessions/:session/platform-sources`，传 `platformMediaStreamId`、`media.audio/video.from`、`targetAgentId`、`generation`、options；
  4. 保存返回的 subId/agent/解析信息；等待 Agent 流在线（可用 GetMediaSession/Worker 状态/超时回退，超时则失败并清理订阅）；
  5. **不再调用 Worker `StartMediaStream`**（避免与 framedag 会话冲突）；`stream_config` 传给部署时对 framedag 流仅作标记/传递必要参数，Worker 从已注册的 MediaStreamHub 会话读取。
- **停止/删除流**：调用 Edge API DELETE platform-source → MediaHub 停止 Agent 会话；更新状态；若 DELETE 失败，reconciler 后续重试，避免孤儿。
- **Probe**：见 4.3。
- **部署**：沿用现有 `DeployPipeline`；对 `source.managed_stream` 绑定，控制面确保所有绑定流属于同一目标 Agent（否则迁移/报错）；部署请求中给 worker 的 `MediaStreamConfig` 对 framedag 流可仅传最小信息（不触发本地采集）。
- **Reconciler（关键新增组件）`FramedagSourceReconciler`**：
  - 运行于控制面后台线程（单控制面实例即可；如未来 HA 用 SQLite 租约选主）；
  - 周期（如 1–2s 或事件驱动）对比期望状态与外部实际：
    - DB 中 running 且 `source.type=framedag` 的流 → 通过 `GET /v1/sessions/:session/platform-sources` 与 Agent `GetMediaSession` 检查：缺失则重建；subId/fromMediaStreamId/generation 不符则替换；Agent 不在线则重新选 Agent 创建；
    - selector 解析（endpoint/owner/mixed）对应的 `fromMediaStreamId` 变化（发布者重连/重发布）→ 释放旧订阅（旧 generation），用新 `fromMediaStreamId` +新 generation 创建；保证 Agent `StartMediaSession` 以 generation 原子替换；
    - 孤儿订阅（有 platform-source 但平台无对应 running 流/不是本次实例）→ 谨慎清理，仅清理标记 `managedBy=framedag-platform` 或平台元数据匹配的订阅；
    - 流进入 terminal error（会话删除/无权限/编解码不支持）时更新状态并通过策略决定是否继续等待/告警；
  - 重启恢复：控制面重启后根据 SQLite 重建/核对订阅；Agent 重启后为空，reconciler 重建媒体会话并按现有 worker 恢复逻辑重新下发部署（或标记需重新部署）。

### 5.4 Worker/Agent 管理与能力路由

- `WorkerInfo` 扩展：`source_providers`、`framedag_worker_id`、`cluster_registered`、`media_input_policy`、`capacity`（GPU/解码格式/region）。
- 控制面 worker 选择：framedag 流只调度到具备 capability 且能与目标 framedag 实例连通的 Agent；部署绑定多流时要求共置；流 owner Agent 变化时先迁移流再迁移部署（现有 worker 故障恢复逻辑可复用/加强）。
- 心跳：Agent 同时向平台控制面心跳（现有）与 Cluster Manager 心跳（`ClusterWorkerClient`）；`loadProvider` 上报部署/流负载；控制面 UI 显示 Agent 状态。
- 若 Agent 控制面连接断开：现有事件/状态上报队列继续本地缓冲/有界丢弃；媒体会话仍由 framedag 订阅维持，控制面恢复后 reconciler 对齐。

---

## 6. 流选择器解析、放置与故障处理

### 6.1 源标识与 selector

- `source = { type:"framedag", instanceId, sessionId, selector, tracks, options }`。
- `selector`：
  - `{"kind":"stream","streamId":"sid_xxx"}`：固定流（可由 Studio 从 Edge API 列表选择）；
  - `{"kind":"endpoint","endpointId":"..."}` / `{"kind":"owner","owner":"..."}`：按发布者跟踪 forward 流，重连后由控制面 reconciler 解析到新 `mediaStreamId` 并替换订阅；
  - `{"kind":"mixed"}`：订阅会话混合流（MediaHub `resolveMediaStreamInternalSourceLocked` 已支持 mixed view）。
- 解析出的具体 `(audioFrom, videoFrom)` 以 Edge API `GET media-streams` 的 tracks/type/owner/endpoint 字段为准；解析结果缓存并记录来源时间；解析变化触发 generation+1 替换。

### 6.2 放置（Placement）规则

- **流与部署共置**：平台控制面是流→Agent 归属的决策者（因为部署必须与流同 Agent 才能本地 MediaStreamHub 连接）。优先使用 `streams.workerId` 指定的 `targetAgentId` 传给 Edge API；MediaHub 用 Cluster Manager `GetWorkerAttr` 校验并直连该 Agent，不随机调度。
- **未指定 Agent**：控制面按 worker 表/Cluster Manager `GetWorkers(purpose="platform")` 选择；选择后持久化到 `streams.workerId`；Edge API 返回的 agentId 若与预期不符则告警/校正。
- **多输入部署**：部署的多个 `MediaStreamBinding` 中所有 framedag 流的 `workerId` 必须解析为同一 Agent；若当前分布不同，控制面应先迁移（删旧订阅→在新 Agent 创建）再下发部署，避免跨 Agent barrier 失效。
- **容量与调度**：Agent 向 Cluster Manager 上报 `loadProvider` 与能力（decode codec/GPU/region）；集群策略为 purpose `platform` 配置策略（least-used/round-robin 等，建议 least-used 并按容量权重）；平台控制面仍可按 GPU/模型需求做二次筛选。
- **资源约束**：每 Agent 可配置最大媒体会话/部署/解码并发；超限时 Edge API/Agent 返回 `RESOURCE_EXHAUSTED`，控制面换 Agent 或报错。

### 6.3 生命周期状态与故障矩阵

| 故障 | 检测 | 处理 |
| --- | --- | --- |
| 会话/流暂未发布 | Edge API `media-streams` 无匹配 / MediaHub NOT_FOUND | 流状态 `offline/waiting_source`，reconciler 退避重试，不影响其他流 |
| 编解码不受支持 | 探针/Agent `StartMediaSession` 返回 UNSUPPORTED 或首帧超时 | 终态 `error`，Studio 显示支持列表；不无限重试 |
| `InternalClient` 断开（发布者/音视频 Agent 重启） | Sink/Listener `onDisconnected`、状态回调 | 同端点短退避重连；若流身份/端点可能变化，上报控制面触发重新解析替换订阅（generation+1） |
| Agent 进程崩溃/重启 | 平台心跳 + Cluster Manager 心跳过期 | 控制面标记流/部署 offline；reconciler 重新创建订阅并选择 Agent（优先原 Agent，恢复后重建）及重新下发部署 |
| MediaHub 重启 | Edge API/订阅查询失败、Agent 断连 | reconciler 重建全部期望中的 platform-source 订阅 |
| 控制面重启 | Agent 心跳/事件投递失败 | Agent 继续运行；控制面启动后从 SQLite 恢复并对账，必要时重建订阅/部署 |
| Edge API 不可用 | 调用超时/5xx | 流保持期望状态 + `reconciling` 状态；退避重试，超时告警；不静默回退本地源（严格模式） |
| 订阅残留/orphan | 周期对账（DB vs platform-sources） | 删除带平台标记的孤儿订阅；DELETE 失败重试 |
| 解码错误/丢关键帧 | 解码统计/等待关键帧超时 | 请求关键帧（FeedbackMsg）；超阈值重建解码器并标 discontinuity；持续失败上报错误 |
| 多流重复订阅 | 同一 platformMediaStreamId 多次 Open | Agent 幂等/generation 校验；MediaHub 订阅 ID 唯一；控制面冲突校验 |

---

## 7. 安全设计

- **平台控制面 → framedag Edge API**：使用服务账号 scoped API Key/JWT（建议新增 `platform:subscribe`、保留 `sessions:read`），TLS 校验；凭据存 `CredentialVault`/Worker 配置，拒绝在 Studio/日志/URI 暴露；审计两端记录。
- **MediaHub → PlatformAgent gRPC**：沿用 agents 内网部署；可复用/扩展 framedag TLS 配置，限制监听内网/防火墙白名单；校验 `platformMediaStreamId`/target 合法性，避免任意调用。若逐步加固所有 agent gRPC，可统一加内部 token/mTLS。
- **PlatformAgent → MediaHub/音频/视频 Agent InternalClient**：使用现有 `InternalClient` TLS 参数（`useTls`/`tlsCaFile`，如 `InternalSource` 支持则透传；否则 Agent 侧配置默认 CA/证书）和 `TransportSecret` 机制（如部署启用）；不再需要 WHEP session JWT 或向 Portal 签发长期 token。
- **最小权限**：平台服务账号只能读指定会话/流并创建/删除 platform 类型订阅；不能发布/删除会话/录制/其他订阅；Agent 仅接收 MediaHub 下发的 InternalSource，不直接监听公网；严格模式禁止本地直连采集绕过 framedag。
- **数据校验**：`options_json` 白名单解析；限制会话数/帧队列/包大小；`MediaStreamHub` 入口复用现有鉴权/控制面授权；状态与错误日志脱敏（session/stream/agent id 可记录，token/key 不记录）。

---

## 8. 可观测性

- Agent 指标（可同时暴露平台 `/metrics` gRPC/HTTP 与 framedag `MetricsHttpServer`）：
  - `platform_agent_sessions_active{state}`、`media_frames_video/audio_total`、`decode_errors_total`、`internal_client_disconnects_total`、`video_queue_depth`、`audio_queue_drops_total`、`av_skew_ms`、`keyframe_wait_ms`、`active_deployments`、load；
  - 关联字段：`platformMediaStreamId`、`framedagMediaSessionId`、`fromMediaStreamId`、`subId`、`agentId`、`generation`、`track`、`sessionId`。
- 平台控制面：订阅创建/删除/重建计数与耗时、reconcile 结果、Agent 选择耗时、源解析延迟、严格模式拒绝计数；Studio 流详情显示“来源：FrameDAG 会话/流、Agent ID、订阅 ID、状态、最近帧、音画偏差、最后错误”。
- framedag 侧：复用 subscription/agent metrics；Edge API 审计日志记录平台订阅操作；MediaHub 日志记录 platform 分支调度/失败。
- 日志级别与限流：不要逐帧打印；状态变化与秒级聚合；错误携带 error code 便于排障。

---

## 9. 与现有本地组件的兼容

- `local` 模式保持现状：`framedag_worker` 与原 `LiveMediaStreamIn`/`WhepMediaStreamIn`/`Gb28181MediaStreamIn`/`MediaSource`/设备发现全部可用；Agent 二进制未配置 `--cluster` 也可跑本地能力。
- `framedag_only` 模式：只允许 `protocol=framedag` 的源进入 MediaStreamHub；Worker/Agent 侧强制拒绝本地直连协议（防绕过）；平台控制面拒绝本地流创建/设备直连/ingest-hook 直入；GB28181 SIP 由 framedag `framedag_sip_gateway` 接入会话；`source.video_or_rtsp` 禁用（调试用 `test_pattern` 需显式管理员开关）。
- `hybrid` 模式：两者并存，本地源打 legacy 标记并告警，便于迁移。
- 旧版 `WhepMediaStreamIn` 保留用于任意 WHEP 源；不再作为 framedag 集成的必需通道（如需要也可保留通用 WHEP 能力）。

---

## 10. 测试与验收

### 10.1 单元/组件

- `PlatformAgentService`：Start/Stop/Get/List 幂等、generation 替换、重复 platformMediaStreamId 拒绝、资源上限、状态机、崩溃后重启清理。
- `FramedagInternalMediaStreamIn`：同源/异源 `InternalClient` 创建与清理、帧复制边界（回调后 payload 失效安全）、格式切换重建解码器、I420→BGR8、音频解码 48k stereo、关键帧反馈、队列背压与音频不阻塞。
- MediaStreamHub：视频行为不回归；音频订阅/有界队列/丢旧标记/pre-roll 音视频、慢订阅者隔离；`protocol=framedag` 路由与策略守卫。
- 控制面：selector 解析、generation、reconciler（漂移修复/孤儿清理/发布者重连切换）、placement 共置、multi-input 共置、probe 清理、错误映射。

### 10.2 端到端

1. framedag 全套（cluster_manager/media_hub/audio/video/webrtc/streaming-in 或 WHIP）启动 + `framedag_platform_agent` + 平台控制面；会话发布视频+音频；平台创建 framedag 流、启动订阅、部署 DAG → 收到帧/事件，音频进入 AudioSubscriber/pre-roll。
2. 参考 framedag 现有 `framedag_recording_agent` / `framedag_streaming_agent` 的 `AddServerSideMediaSubscription` 机制验证 platform path；`platform` 订阅出现在 Edge API 列表；DELETE 后 Agent 列表与 MediaStreamHub 资源清空。
3. 故障注入：杀 Agent、杀 MediaHub、杀 Edge API、杀发布者/音视频 Agent、断内部 TCP、重启控制面，验证 reconcile/重连/无重复订阅/无泄漏/状态正确；多部署共享同一流只开一个订阅。
4. 多输入/多视角 VGGT 两路 framedag 流共置同一 Agent，barrier 同步正常。
5. 严格模式拒绝所有本地协议/直连节点；`local` 模式原测试全绿；Agent 无 cluster 配置时本地模式可用。
6. 权限/脱敏/审计、OTA/版本兼容（旧 Agent 不识别 platform scope 等）、性能基准（1080p30 视频+48k 音频多路、fanout 零拷贝、端到端延迟/CPU/内存）。

### 10.3 验收标准

- production 严格模式下所有媒体帧经 `MediaHub platform subscription → PlatformAgent InternalClient → MediaStreamHub`，无 Portal 端点/WHEP 会话、无自定义媒体网关。
- 本地组件与现有全部测试不回归。
- 订阅与流/部署状态在控制面可观测、可恢复；故障下无重复订阅/资源泄漏；多输入部署共置约束生效。

---

## 11. 分期实施

| 阶段 | 内容 | 依赖 |
| --- | --- | --- |
| Phase 0 | 抽 `framedag_engine_core`；冻结 `platform_agent.proto`；MediaHub/Edge API 增加 `platform` 订阅类型与路由；Agent 骨架注册 Cluster Manager + 现有 WorkerService 双服务 | framedag 小改 + 平台重构 |
| Phase 1 | `FramedagInternalMediaStreamIn` 视频通路（InternalClient + 复用 `FFmpegFrameDecoder`）→ MediaStreamHub；平台控制面 `FramedagControlClient` + source JSON/CRUD/start/stop/probe + Studio FrameDAG 源选择；单流视频推理跑通 | Phase 0 |
| Phase 2 | 音频通路（`AudioDecoder` + `AudioFrame`/`AudioSubscriber`/pre-roll/FramePacket 可选音频）；故障恢复与 reconciler；placement 共置；多输入；严格模式 | Phase 1 |
| Phase 3 | 平台管理面可选统一入口（framedag Portal 代理/注册）、音频算子 ABI/Python 扩展、事件桥接（`upstream_framedag_event`）、WatchMediaStreams 事件化 | Phase 2 |

---

## 12. 风险与待确认项

1. **框架依赖与构建耦合**：Agent 同时依赖平台重依赖（OpenCV/ORT/LibTorch/Python）与 framedag 库（framedag_base/proto/cluster/audio）；需要确认构建方式（平台仓库 target 链接 framedag 安装包，还是 framedag superbuild 引入平台子项目），以及版本/ABI 对齐策略。
2. **进程/端口模型**：`PlatformAgent` 与 `FrameDAGWorkerService` 共用一个 gRPC 端口（推荐）还是拆两个端口；Cluster Manager 注册地址与平台控制面 worker 地址需要一致；Agent 重启/升级的端口与连接排空策略。
3. **控制面与 MediaHub 状态一致性**：MediaHub `m_mediaSubscriptions` 是内存态；reconciler 的第一版轮询间隔/清理边界、孤儿判断、多处并发启动的幂等策略需敲定；是否要给 MediaHub 增加订阅持久化/WatchMediaStreams。
4. **InternalClient 音画时间戳**：当前 `Frame.timeStamp` 为 RTP 时间戳且内部协议无 capture wallclock；若业务需要严格音画同步/跨机精度，需评估在 framedag `Frame`/metadata/内部协议增加接收/采集时间戳（兼容扩展）。
5. **调度与共置**：Cluster Manager 调度可能将不同流的会话分配到不同 Agent；必须由平台控制面 pin `targetAgentId` 并校验，Cluster Manager 仅作能力/负载参考或兜底；多输入部署共置与故障迁移策略需与产品确认。
6. **本地组件边界**：严格模式是否允许 `test_pattern` 调试、设备发现是否仅用于向 framedag 导入（streaming-in/SIP）、平台控制面是否进一步嵌入 framedag Edge API 统一管理，待确认。
7. **音频产品范围**：Agent 先承载音视频解码与 MediaStreamHub 音频缓存/订阅；音频-only 流与音频算子是否本期纳入 Phase 2/3 需确认。

---

## 13. 首轮实现与实测记录

### 13.1 已实现

- **framedag 侧**
  - `framedag-contracts/proto/platform_agent.proto`：`PlatformAgent` gRPC 服务（`StartMediaSession` / `StopMediaSession` / `GetMediaSession` / `ListMediaSessions`）。
  - `media_hub.proto` 扩展：`MediaSubscription.PlatformSubInfo`、`ServerMediaSubscriptionRequest.SubscribeInfo.platform_stream_id/agent_id/generation/options_json`。
  - `MediaHubService`：`AddServerSideMediaSubscription("platform")` 解析音视频 InternalSource、通过 Cluster Manager/直连地址定位 PlatformAgent 并下发媒体会话；`DeleteMediaSubscription` 回收；`MediaAgentBridge` 新增 `resolvePlatformAgent/startPlatformMediaSession/stopPlatformMediaSession`；支持 `--platform <addr>`/`[media].platform_address` 直连测试。
  - `ManagementApiServer`：新增 `/v1/sessions/:session/platform-sources`（POST/GET/GET :id/DELETE），透传 `platformMediaStreamId/targetAgentId/generation/options`。
  - `scripts/start_framedag.sh`（framedag 媒体核心）+ `framedag-edge/scripts/start_edge.sh`（Portal + Edge API + Console）：支持 `FRAMEDAG_BOOTSTRAP_API_KEY` 和可选 `FRAMEDAG_PLATFORM_AGENT_BIN` 启动/停止 Agent。
- **framedag-platform 侧**
  - `services/platform_agent/framedag_platform_agent`：单进程同时注册 `FrameDAGWorkerService` + `PlatformAgent`，通过 `ClusterWorkerClient(purpose="platform")` 注册集群，复用平台插件/MediaStreamHub/DagExecutor。
  - `FramedagInternalMediaStreamIn`：使用 `framedag_base::InternalClient` 接收音视频压缩帧，复用 `FFmpegFrameDecoder`（I420→BGR8 ImageBuffer）与 `framedag_audio::AudioDecoder`（48k stereo S16 PCM），支持同源共享 InternalClient。
  - `MediaStreamHub`：新增外部 ingest 注册入口 `startMediaStreamWithIngest`、音频回调/计数、状态中的音频信息；原有本地 ingest 路径保持不变。
  - 平台控制面：新增 `--framedag-management` / `--framedag-api-key` / `--media-input-policy`（环境变量 `FRAMEDAG_MGMT_URL` / `FRAMEDAG_MGMT_API_KEY` / `FRAMEDAG_MEDIA_INPUT_POLICY`）；`/v1/streams` 支持结构化 `source`（持久化于 `extra.framedag` 并回显 `source`）与 `protocol=framedag`；启动时调用 Edge API 创建 `platform-sources` 订阅，停止/删除时删除订阅；`framedag_only` 下拒绝本地协议；部署不再对 framedag 流下发离线 `stream_config`，并按绑定流的 `workerId` 选择 Agent。
  - 使用说明/复现脚本：`scripts/e2e_framedag_agent.sh`。

### 13.2 构建与实测（本机已验证）

构建 platform agent（在已有 framedag 构建产物基础上）：

```bash
cmake -S /home/laplaceliu/Source/laplaceliu/framedag-platform \
  -B /home/laplaceliu/Source/laplaceliu/framedag-platform/build -G Ninja \
  -DFRAMEDAG_AGENT_ROOT=/home/laplaceliu/Source/laplaceliu/framedag \
  -DFRAMEDAG_AGENT_BUILD=/home/laplaceliu/Source/laplaceliu/framedag/build
cmake --build /home/laplaceliu/Source/laplaceliu/framedag-platform/build --target framedag_platform_agent
```

实测端到端脚本结果（实际运行 framedag 11 个服务 + platform agent + platform control plane，经 Edge API 创建会话/streaming-in 推送 VP8+Opus 文件，平台启动 framedag 源订阅并部署 `cv.preprocess → cv.threshold_contour`）：

```text
[5/8] stream online: online 320 x 240
[6/8] event: algorithm.measurement stream=str_fd_e2e deploy=dep_fd_e2e size=320 x 240
[6b/8] audio_probe: rate=48000 ch=2 samples=12480 rms=0.062286
[7/8] str_fd_e2e video=113 audio=383 status=online
[8/8] reconciler replaced platform-source subscription (sin_1 -> sin_3)
[8/8] local source rejected (422); subscription removed after stop
PASS: framedag PlatformAgent -> MediaStreamHub video+audio -> DAG/events end-to-end
```

回归测试：

- framedag `ctest`：28/28 通过。
- framedag-platform 已运行回归：`framedag_core_and_auth`、`engine_and_ort`、`image_graph`、`media_stream_hub_and_ffmpeg`、`policy_engine_and_triggers`、`python_shm_sandbox`、`whep_native_client`、`device_discovery_and_vault`、`onvif_and_isapi_clients`、`gb28181_native_sip_and_ps`、`control_plane_integration` 全部通过。

### 13.3 第二轮补齐（已完成）

- **异步有界解码流水线**：`FramedagInternalMediaStreamIn` 改为 `InternalClient` 回调只做 payload 拷贝入有界队列，视频/音频各一个独立解码线程；视频队列满时保留关键帧策略并丢弃非关键帧，音频队列按 256 包上限丢弃最旧并标记 `discontinuity`；新增 `droppedVideoFrames()`/`droppedAudioFrames()`。
- **关键帧等待与 Feedback**：解码器初始化/格式切换时进入等待关键帧状态，通过 `FrameDestination::deliverFeedbackMsg(REQUEST_KEY_FRAME)` 周期性向 framedag 请求关键帧，等待期间不再把 interframe 送进解码器产生错误日志；超时有界放行兜底。
- **MediaStreamHub 音频订阅与 pre-roll**：新增 `AudioSubscriber`（时长+数量双上限、丢弃旧块并标记 gap）、`MediaStreamHub::subscribeAudio/unsubscribeAudio`、`onAudio` 扇出、音频 pre-roll 环形缓冲、`copyPreRollAudio()`、`copyPreRollMedia()`、`audioSubscriberCount()`；`on_demand` 回收同时考虑音频订阅者。
- **FramePacket.audio 与音频算子 ABI**：
  - `framedag_core::AudioFrame` + `FramePacket.audio`；
  - `DagExecutor` 为源流订阅 MediaStreamHub 音频、按视频帧时间窗聚合 PCM 并挂载到 `FramePacket.audio`，多输入同样支持；
  - C ABI 新增 `FrameDAGAudioView`，`FrameDAGFrameContext.audio` / `FrameDAGValue.audio` 透传；
  - Python 沙箱新增 `AudioView`（`FrameView.audio`），`python.sandbox_op` 将 PCM 以 base64 随控制消息传给沙箱；内置 `audio_probe_py` 算子读取 PCM 计算 RMS/peak 并产生 `algorithm.audio_energy` 事件（端到端脚本已实测 `rate=48000 ch=2 samples=12480 rms=0.062286`）。
- **source_json 持久化**：`streams` 表新增 `source_json` 列（含 ALTER 迁移），`insertMediaStream/updateMediaStream/findMediaStream/listMediaStreams` 读写并回显 `source`，旧数据从 `extra.framedag` 兼容。
- **Reconciler 与故障恢复**：控制面新增 `framedagReconcileLoop`（2s 周期）与 `resolveFramedagSource` 抽取；检测订阅缺失、selector/所有者解析出的 `fromMediaStreamId` 漂移、目标 Agent 变化/离线、以及在线流超过 10s 无新帧（代理会话丢失/Agent 重启）时，自动删除旧订阅并按新 generation 重建；端到端脚本已验证源从一个 publisher 切换到另一个 publisher 时平台订阅自动替换。
- **严格模式 Worker 侧兜底**：`WorkerService::StartMediaStream` 在 `framedag_only` 策略下拒绝本地协议且拒绝经普通 StartMediaStream 启动 framedag 流；`MediaStreamHub::createIngest` 永不把 `framedag` 协议回退到本地 ingest。

### 13.4 仍存在的工程化限制

- Agent 构建仍依赖已构建的 framedag 产物（`FRAMEDAG_AGENT_ROOT` / `FRAMEDAG_AGENT_BUILD`）；未改为 framedag 安装包/闭包消费。
- 多 Agent 负载均衡、GPU/解码能力精确调度与普通部署自动迁移共置策略仍为最小实现（当前按流 `workerId` 固定 Agent；离线时仅做兜底重选）。
- 音频仅支持随主 Frame 附带的对齐侧车与 Python/C ABI 读取；音频-only 流与产出音频的算子/写回机制尚未实现。
- MediaHub 订阅表仍为内存态，断连/重启恢复依赖控制面 reconciler + 10s 无帧检测；尚无 MediaHub 持久化/WatchMediaStreams 事件化。
- 认证方面仍然沿用内网明文 gRPC/InternalClient（支持但未强制启用 TLS 双向校验）；Studio UI 已支持本地视频经 FrameDAG 导入，但完整 FrameDAG 会话/已有媒体源选择器与状态页仍待补充。
- 本地视频导入当前是一次性播放（StreamingDemuxer 不在 EOF 自动循环）；`local` 模式本地 `protocol=file` 流仍仅视频、`Local Video File` 与 `framedag` 导入入口并存。
