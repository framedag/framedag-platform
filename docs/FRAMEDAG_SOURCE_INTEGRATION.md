# FrameDAG 媒体源接入与 MediaStreamHub 协同详细设计

> 状态：设计稿（v1），**目标架构已被 [FRAMEDAG_AGENT_INTEGRATION.md](./FRAMEDAG_AGENT_INTEGRATION.md)（v2，Agent 化设计）替代**，保留作背景与 MediaStreamHub 音频/策略/测试细节参考
>
> 目标仓库：`framedag-platform`（本仓库）与 `framedag`（`/home/laplaceliu/Source/laplaceliu/framedag`）

## 1. 背景与目标

### 1.1 背景

- `framedag` 是 C++20 WebRTC / 音视频媒体服务器（Portal WHIP/WHEP、MediaHub、SIP Gateway、MediaStreaming Agent、Recording/MediaStreaming/Analytics Agent 等），负责会话、端点、推拉流、混流、SIP、录制与媒体分发。
- `framedag-platform` 是帧级视觉算法编排与推理平台：
  - 控制面：`services/control_plane`（HTTP/WS + SQLite + gRPC + 策略引擎 + GB28181 SIP）。
  - 引擎：`services/engine_worker`，内部通过 `MediaStreamHub` 做 1-to-N 零拷贝分发、背压/限频、pre-roll 环形缓冲和 `on_demand` 回收。
  - 算法只通过 DAG 源节点读取帧：`source.managed_stream`（订阅 MediaStreamHub）、`source.video_or_rtsp`（`MediaSource` 直连）、`source.test_pattern`。
- 当前 `MediaStreamHub` 已有一套“本地/独立运行”的采集实现（需保留）：
  - `LiveMediaStreamIn`：FFmpeg `libavformat/libavcodec` 直接拉 RTSP/RTMP/HTTP-FLV/HLS/SRT/MJPEG/V4L2/本地文件/test_pattern。
  - `WhepMediaStreamIn`：原生 C++20 WHEP 客户端（libnice + OpenSSL DTLS + libsrtp2 + FFmpeg 解码），**目前只处理视频**（offer 仅 `m=video`，H.264/VP8 depacketizer，无音频轨道）。
  - `Gb28181MediaStreamIn`：内置 GB28181 RTP/MPEG-PS 接收。
  - `MediaSource`：OpenCV/FFmpeg 直连 URL/文件/测试图。
  - 设备发现：SADP/ONVIF/ISAPI/DHIP/mDNS/V4L2/CIDR，用于发现摄像机并生成 RTSP 地址。
- 平台目前**没有音频帧模型**：`FrameCallback`/`HubFrame`/`FramePacket`/DAG 算子契约都只承载 `ImageBuffer` 视频帧。

### 1.2 目标

1. **生产模式下 framedag 是平台唯一的音视频输入源**：摄像头上云、WebRTC 推流、SIP、RTMP/RTSP 拉流等统一由 framedag 接入、编排；平台不再直接连接摄像机或外部媒体流。
2. **保留本地组件**：`LiveMediaStreamIn`/`WhepMediaStreamIn`/`Gb28181MediaStreamIn`/`MediaSource` 等继续存在，作为 `local` / `hybrid` 模式、离线开发、测试与降级能力，不被删除或破坏。
3. **让 framedag 与 MediaStreamHub 优雅配合**：
   - MediaStreamHub 仍然是算法侧唯一媒体入口和 1-to-N 零拷贝扇出层；算法层对媒体来源无感知。
   - 引入稳定的 `framedag -> MediaStreamHub` 适配层：源解析、鉴权、会话租约、断线重连、音视频轨道接入、解码与时间轴对齐、背压隔离、可观测性。
   - 音视频统一：视频路径保持兼容；音频作为独立、不被视频背压阻塞的轨道进入 MediaStreamHub，并可被后续音频算子消费。
4. **明确、可执行的接口契约**：控制面、Worker、framedag 网关、数据库、Proto、Studio 各自的职责与数据结构。
5. **渐进落地**：先复用 framedag 现有 WHEP/REST 能力形成第一阶段可用链路；目标态由 framedag 增加服务端媒体出口网关，获得租约、事件、音视频和重连恢复能力。

### 1.3 非目标

- 不把平台算法 DAG 或策略引擎迁入 framedag；不改变 `PolicyEngine`/`NodeEventProcessor` 的事件契约（`upstream_framedag_event` 已有级联语义，后续可复用，不在本期展开）。
- 不淘汰本地采集实现；不改变现有 `source.managed_stream` 多流 barrier/latest 语义。
- 本期不设计音频算法插件细节（ASR/VAD 等），但把音频传输、解码、缓存与订阅接口定好。

---

## 2. 现状约束与关键差距

| 方面 | 现状 | 接入 framedag 的差距 |
| --- | --- | --- |
| 媒体入口 | `MediaStreamHub::createIngest()` 按 `protocol` 创建 `LiveMediaStreamIn`/`WhepMediaStreamIn`/`Gb28181MediaStreamIn` | 缺少 `framedag` 协议与 `FramedagMediaStreamIn`；缺少统一上游源抽象 |
| 配置模型 | `MediaStreamConfig` 为 `streamId/protocol/uri/auth/ingestMode/extra/reconnect/...`；控制面存 SQLite `streams`，`auth` 用 `CredentialVault` 加密；Worker 通过 `MediaStreamConfigRequest` 接收 | 需要结构化的 `framedag` 源描述（实例、会话、流选择器、轨道、传输方式、租约/重试），并防止凭据明文进入 `extra`/UI/日志 |
| 控制面 | `/v1/streams` CRUD/probe/start/stop；设备/通道可生成 rtsp 流；GB28181 SIP server 在控制面 | 需要 framedag 实例/会话/流发现代理、源绑定校验、`framedag_only` 策略、按能力路由 Worker |
| WHEP 客户端 | `WhepMediaStreamIn` 仅视频、仅 H.264/VP8、无音频 depacketizer/解码、无流选择（`extra` 里最多自定义 URI） | WHEP 接入 framedag 需支持 `?stream=`、会话 JWT、音频 SDP 与 Opus/AAC/PCMU/PCMA 解码；且 WHEP 无会话事件/租约恢复 |
| 音频 | 无音频模型 | 需要 `FFmpegAudioDecoder`、`IMediaStreamIn` 音频回调、MediaStreamHub 音频订阅/缓冲/pre-roll、审计和状态 |
| 生命周期 | 每个流本地采集器自管重连；`on_demand` 由 MediaStreamHub 在无订阅时回收 | 需与 framedag 会话租约、上游流切换、发布者重连、网关重启协调；需保证崩溃后资源自动释放 |
| 多流 | 一个部署可绑定多个 `streamId`，每路订阅 MediaStreamHub 后 barrier 同步 | 多路可分别绑定不同 framedag 会话/流；相同上游源应去重，避免重复占用 framedag 订阅与带宽 |
| 观测 | `MediaStreamStatusUpdate`/`ProbeMediaStream`/日志；无上游会话级指标 | 需要源解析、租约、重连、丢帧、音画同步、网关 RTT 等指标与关联 ID |

---

## 3. 架构决策

### ADR-01：framedag 是上游媒体源，MediaStreamHub 是平台内部媒体总线

```text
外部媒体源（摄像头/WHIP/SIP/RTMP/RTSP/WebRTC）
        │
        ▼
┌──────────────────────── framedag ────────────────────────┐
│ Portal(WHIP/WHEP) · MediaHub/SFU · SIP · MediaStreaming     │
│ Recording/Analytics · 新 Source Gateway（媒体出口）       │
└───────────────────────────┬──────────────────────────────┘
                            │ 受控媒体订阅（gRPC，音视频分轨）
                            ▼
┌──────────────── framedag-platform engine_worker ─────────┐
│ FramedagMediaStreamIn（适配器）                                 │
│   ├─ SourceResolver / LeaseManager / TrackPipeline        │
│   ├─ FFmpegVideoDecoder → ImageBuffer（现有）              │
│   └─ FFmpegAudioDecoder → PCM AudioFrame（新增）           │
│                            │                              │
│                            ▼                              │
│ MediaStreamHub（保持不变：1-to-N 零拷贝、限频、pre-roll、回收）  │
│   ├─ VideoSubscriber → FramePacket → DAG 算子（现有）      │
│   └─ AudioSubscriber → FramePacket.audio / 音频算子（新增）│
└───────────────────────────────────────────────────────────┘
```

- framedag 拥有媒体接入与会话/流拓扑；平台拥有算法图、订阅者、策略与事件。
- `source.managed_stream` 及所有算法节点仍只依赖 MediaStreamHub，不直接依赖 framedag 客户端，保证本地模式与 framedag 模式共用同一执行路径。

### ADR-02：媒体数据面采用“原生 Source Gateway 为目标 + WHEP 为第一阶段/兼容通道”

| 方案 | 优点 | 缺点 | 结论 |
| --- | --- | --- | --- |
| A. 复用 framedag Portal WHEP (`POST /whep/{session}?stream={id}`，会话 JWT) | framedag 无需改动；标准协议；现有 `WhepMediaStreamIn` 可扩展；支持音频 SDP | 平台伪装成 viewer 端点；流选择/拓扑变化需自行轮询 Management API；Portal 的 `WhipWhepResource` 在内存中，进程崩溃可能遗留资源；无服务端事件与断点恢复；现有客户端只支持 H.264/VP8 视频 | **Phase 1 / 兼容回退**：让平台立即能接入当前 framedag；补齐音频与流选择 |
| B. 经 framedag MediaStreaming Agent 转 RTSP/RTMP/HLS/FLV 再 FFmpeg 拉流 | 平台几乎零改动；音频易带出 | 转封装/可能转码增加延迟与 CPU；需要额外代理会话；无帧级源事件/租约；并非 framedag 原生媒体出口 | **不推荐为主路径**；仅作为外部旧设备/第三方系统兼容手段 |
| C. framedag 新增 server-side media egress（Source Gateway + 新订阅类型） | 直接复用 framedag 内部 `AddServerSideMediaSubscription` 机制（类似 Analytics/Recording/MediaStreaming）；音视频原始压缩帧直出、无需转码；可做租约、幂等、事件、恢复、关键帧请求 | 需要改动 framedag：新服务/协议 + MediaHub 新订阅类型 | **目标态生产路径** |

设计让 `FramedagMediaStreamIn` 内部通过 `transport` 选择 `gateway`（C）或 `whep`（A），对 MediaStreamHub 暴露同一个 `IMediaStreamIn` 与相同状态语义；控制面无需感知具体传输。配置 `transport: auto` 时优先 `gateway`，探测失败可按策略回退 `whep`（`framedag_only` 严格模式仍只允许这两个 framedag 来源之一，不允许回退本地协议）。

### ADR-03：使用稳定源标识与“流选择器”，不把临时 streamId 写死为身份

framedag 中 `MediaSession -> MediaStream -> Track` 的 `streamId` 在发布者重连、SIP/streaming 会话重建后可能变化；而平台 `streams.id` 是用户管理对象。设计：

- 平台流保存 `FramedagSourceRef`：
  - `instanceId`：framedag 实例标识（支持多实例/多集群/就近接入）。
  - `sessionId`：会话。
  - `selector`：
    - `{"kind":"stream","streamId":"..."}`：绑定固定 framedag 流（适合 mixed 流或明确流）。
    - `{"kind":"endpoint","endpointId":"..."}` 或 `{"kind":"owner","owner":"..."}`：按发布者身份跟踪其 forward 流（重连后自动重新解析到新 streamId）。
    - `{"kind":"mixed"}`：订阅会话混合流。
  - `trackSelection`：`{video:true, audio:true}` 与编解码偏好。
- `FramedagMediaStreamIn` 通过 `ResolveSource`/`ListSources`（gateway）或 Management API `GET /v1/sessions/:session/media-streams` + `GetMediaStreams`（WHEP 阶段）解析出当前 `streamId`、轨道列表与编解码；缓存解析结果，并在流事件/轮询发现变化时重订。
- 平台持久化 `selector` 与最近一次解析结果（`resolvedMediaStreamId`、轨道摘要、解析时间），解析结果不参与用户期望状态判定，只用于诊断/快速恢复。

### ADR-04：视频保持现有丢帧语义，音频独立队列不被视频背压阻塞

- 视频：保持 MediaStreamHub 现有 `MediaStreamSubscriber` 语义（`targetFps` 限频、有界队列、`dropOldest`）与 `HubFrame` 不变。
- 音频：不能用 FPS 限频或“丢最旧帧”随视频路径处理。设计独立 `AudioSubscriber`：
  - 固定时长环形队列（默认 200 ms 上限，按 PCM 采样帧计），不因视频解码/DAG 拥塞而阻塞采集线程。
  - 溢出时丢弃最旧 chunk 并记录 `audioDropouts`/连续性缺口标记；不静默拼接时间轴。
  - 携带 `ptsNs`、`sequence`、`trackId`、`sampleRate`、`channels`、`discontinuity`。
- 生产线程模型：网络收包、视频解码、音频解码、MediaStreamHub 分发彼此隔离；任何下游慢消费者不能反压 framedag 网关（否则会拖垮整个会话订阅）。

### ADR-05：平台支持 `local` / `framedag_only` / `hybrid` 输入策略

- Worker 侧配置 `FRAMEDAG_MEDIA_INPUT_POLICY`（权威执行点），控制面同步展示/校验：
  - `local`：完全保持当前行为；不启用 framedag 适配器。
  - `framedag_only`：生产模式。`MediaStreamHub::createIngest()` 仅接受 `protocol == "framedag"`；拒绝 `rtsp/rtmp/http_flv/hls/srt/mjpeg/whep/v4l2/file/gb28181` 直连；`source.video_or_rtsp` 节点禁用（`test_pattern` 仅允许显式管理员调试开关且带标签）；控制面禁用/隐藏设备直连采集、GB28181 SIP Server 与 ingest-hook 推流直入。
  - `hybrid`：迁移/过渡模式；允许 framedag 源与本地源并存，但控制面对本地源打 `legacy/local` 标签并告警。
- 策略在控制面与 Worker 两侧一致校验（Worker 防绕过 gRPC 直调），保证“framedag 唯一源”可审计。

---

## 4. 总体组件与职责

### 4.1 framedag 侧新增/调整

| 组件 | 位置（建议） | 职责 |
| --- | --- | --- |
| `framedag_source_gateway` | 新二进制 `source/source_gateway/cpp/` | 面向可信上游的媒体出口：源发现、解析、会话租约、音视频子系统订阅、媒体流、源事件流；不承担算法，不做默认转码 |
| `source_gateway.proto` | `source/protos/` | 控制面 API + 媒体流 API 契约 |
| MediaHub 扩展 | `source/agent/media_hub/cpp/` | `AddServerSideMediaSubscription` 支持新 `serverSubType="platform"`（或 `"egress"`）；沿用 Analytics/MediaStreaming/Recording 相同的内部订阅机制；`DeleteMediaSubscription` 时释放并通知 gateway |
| InternalClient 复用 | `source/core` / internal | gateway 作为内部客户端连接 MediaHub 的内部分发端口，接收压缩视频帧与音频帧（含时间戳/格式/附加信息）；不经过 Portal WHEP/端点路径 |
| 认证/审计 | `frame management_api`/auth 库 | 为 gateway 增加 scoped API Key 校验或内部 mTLS；记录源订阅审计 |

> 说明：framedag 现有 `AnalyticsAgentService` / `MediaStreamingAgentService` 已展示如何通过 `AddServerSideMediaSubscription` 获得 `InternalSource{ip,port}` 再用 `InternalClient` 接收 `Frame`，gateway 应复用该模式，避免直接解析 MediaHub 私有状态。`Frame` 包含 `format`、`timeStamp`、`additionalInfo.audio` 与压缩/解码格式（H264/H265/VP8/VP9/AV1/Opus/PCMU/PCMA/PCM_48000_2 等），可作为透传基础。

### 4.2 framedag-platform 侧新增/调整

| 模块 | 变更 |
| --- | --- |
| `services/control_plane/FramedagSourceClient.{h,cpp}` | 访问 framedag Management API / Source Gateway 的管理客户端：实例健康、会话/流列表、源校验、token 签发（WHEP 过渡期） |
| `ControlPlaneConfig` | framedag 实例注册表（可配置文件或新增 SQLite 表）：`id`、`displayName`、`gatewayEndpoint`、`managementEndpoint`、`portalEndpoint`、`region/zone`、`tls`、`authMode`、`capabilities`；密钥只存环境/密钥文件/CredentialVault |
| `ControlPlaneServer` | 新增 `/v1/framedag/instances`、`/v1/framedag/sources` 发现代理；扩展 `/v1/streams` 校验与 `source` 字段；严格模式拒绝本地协议；probe 传递源描述；删除/停止时释放上游会话（由 Worker 执行） |
| `MetadataStore` | `streams` 表新增 `source_json`（或 `framedag_source_json`）与 `source_status_json`；迁移兼容旧行；`auth` 仍走 `CredentialVault` 加密；脱敏输出不泄露 token |
| `proto/framedag_worker.proto` | `MediaStreamConfigRequest` 追加 `string source_json = 11;`（向后兼容，旧 Worker 忽略/旧控制面不发送）；`WorkerInfo` 追加 `repeated string source_providers = 12;`（如 `framedag`）用于按能力路由；`MediaStreamStatusUpdate`/`ProbeMediaStreamReply` 追加可选音视频轨道信息 |
| `services/engine_worker/FramedagConnectorConfig` | Worker 启动参数/环境变量：实例、网关地址、mTLS/凭据文件、租约 TTL、抖动缓冲、最大并发上游会话等 |
| `services/engine_worker/stream/FramedagMediaStreamIn.{h,cpp}` | 新 `IMediaStreamIn` 实现：解析源、租约、媒体流、音视频解码、时间对齐、状态与重试；内部可切换 `GatewayTransport` / `WhepTransport` |
| `services/engine_worker/stream/WhepMediaStreamIn` | 抽取通用 WebRTC/DTLS-SRTP/SDP 传输能力；补齐音频轨道 SDP、Opus/AAC/PCMU/PCMA depacketizer、流选择 URL 与资源 DELETE；保留通用 `whep` 协议行为 |
| `services/engine_worker/stream/FFmpegAudioDecoder.{h,cpp}` | 新音频解码/重采样（libavcodec + libswresample）→ PCM S16LE/48k/stereo（或保持源格式并带元数据） |
| `services/engine_worker/stream/MediaStreamHub` | 支持音频回调/订阅、`AudioSubscriber`、音视频 pre-roll、上游源去重/别名、扩展状态与快照；视频路径不变 |
| `services/engine_worker/stream/MediaStreamTypes.h` | 新增 `FramedagSourceConfig`、音频配置/状态、`MediaTrackInfo`；`MediaStreamConfig` 增加结构化 source |
| `libs/framedag_core/FramePacket` | 可选 `audio` 视图/时间戳与 `hasVideo/hasAudio`；向后兼容现有单视频帧；`DagExecutor` 支持音频-only/音视频混合（按算子能力） |
| `DagExecutor` / `TypedGraph` | `source.managed_stream` 可声明消费视频/音频；`FramePacket` 可携带对齐后的音频块；纯视频图行为不变 |
| Studio `MediaStreamsPage` | 默认新增 “FrameDAG 媒体源”：选择实例→会话→流/发布者→轨道（视频/音频）；展示上游会话/租约/重连/同步状态；本地协议收起到“本地/独立模式” |

---

## 5. 接口与数据模型详细设计

### 5.1 framedag Source Gateway 契约（目标态）

Proto 包名 `framedag.source.v1`，独立 gRPC 服务 `SourceGateway`（监听内网/ mTLS 端口）。示意接口（设计层，不绑定最终字段编号）：

```proto
service SourceGateway {
  rpc GetCapabilities(Empty) returns (Capabilities);
  rpc ListSources(ListSourcesRequest) returns (ListSourcesReply);
  rpc ResolveSource(ResolveSourceRequest) returns (ResolvedSource);
  rpc OpenMediaSession(OpenMediaSessionRequest) returns (MediaLease);
  rpc RenewMediaSession(RenewMediaSessionRequest) returns (MediaLease);
  rpc CloseMediaSession(CloseMediaSessionRequest) returns (Empty);
  rpc AttachTrack(AttachTrackRequest) returns (stream MediaPacket);
  rpc RequestKeyFrame(TrackKeyRequest) returns (Empty);
  rpc WatchSourceEvents(WatchSourceEventsRequest) returns (stream SourceEvent);
}
```

数据结构要点：

```text
Capabilities:
  gatewayVersion, framedagVersion
  transports: ["gateway.grpc"]
  videoCodecs: [h264, h265, vp8, vp9, av1]      // 实际能力协商
  audioCodecs: [opus, aac, pcmu, pcma, pcm_s16le]
  maxSessions, maxTracksPerSession
  leaseMinTtlSec, leaseMaxTtlSec

ListSourcesRequest: instance/session 过滤；返回：
SourceDescriptor {
  sourceKey            // 稳定键，见 5.2
  sessionId
  streams: [{
    streamId, type(forward|mixed), owner/endpointId, user, label,
    status, activeInput,
    tracks: [{trackId, kind(video|audio), codec, mid, width, height, fps,
              sampleRate, channels, codecExtradata(base64), status}]
  }]
}

OpenMediaSessionRequest {
  clientSessionKey     // 幂等键：hash(platformInstanceId + streamId + generation)
  sessionId
  selector            // stream | endpoint | owner | mixed
  tracks: {video: bool, audio: bool}
  codecPreferences: {video: [...], audio: [...]}
  ttlSec
}
MediaLease {
  sessionId, leaseToken, expiresAtUnixMs, generation
  resolvedMediaStreamId, tracks: [{trackId, kind, codec, extradata, ...}]
  mediaEndpointHint / transport
}

AttachTrackRequest { sessionId, leaseToken, trackId, resumeFromSequence, maxInFlight }
MediaPacket {
  sessionId, trackId, kind, codec, generation, sequence,
  mediaTimestamp, timescale, captureUnixNs,
  keyframe, config, discontinuity,
  chunkIndex, chunkCount, payload(bytes)
}
```

媒体协议设计：

- **分轨独立流**：每个轨道一条 `AttachTrack` server-stream。音频流与视频流互不共享 HTTP/2 流控；视频拥塞/丢弃不会卡住音频。
- **透传压缩帧**：gateway 从 MediaHub 内部订阅拿到压缩帧（H.264/H.265/VP8/VP9/AV1、Opus/PCMU/PCMA/PCM_48k_2 等）后直接封装；不做默认转码。`codecExtradata` 随 lease/首个包下发（H.264 SPS/PPS、HEVC VPS/SPS/PPS、OpusHead、AAC AudioSpecificConfig）；若上游只有 in-band 参数集，gateway 在首个关键帧前显式附带 `config=true` 包。
- **时间戳**：保留原始媒体时间戳（视频 90 kHz、音频 48 kHz 等）与 `timescale`，并附 `captureUnixNs` 或 NTP 对应值；同一 session 内视频/音频使用同一时钟锚点以便平台对齐。
- **关键帧恢复**：平台解码器初始化或发现丢帧/不连续时调用 `RequestKeyFrame`；gateway 向 MediaHub/上游触发 PLI/FIR（framedag 已具备 RTCP PLI/关键帧请求能力），并返回最近关键帧前的丢弃策略。
- **版本协商**：`GetCapabilities` 返回版本；控制面/Worker 对不兼容 gateway 拒绝启用并给出明确错误。媒体包 payload 分块上限（如 1 MiB）保证大关键帧可用 `chunkIndex/chunkCount` 重组。
- **背压**：每个 `AttachTrack` 有服务端每会话有界队列；视频在慢消费者下按“非关键帧优先丢弃、等待下一关键帧”策略释放，并上报 `overrun`；音频有独立有界队列，溢出产生 `discontinuity` 而不是无限积压内存。不要求平台对每次丢包 ACK；可在流控层用 `resumeFromSequence` 恢复诊断。

`WatchSourceEvents` 事件：

```text
SourceEvent {
  sessionId, sourceKey, revision, timestampMs
  type: STREAM_ADDED | STREAM_REMOVED | STREAM_CHANGED
        | TRACK_ADDED | TRACK_REMOVED | TRACK_CHANGED
        | PUBLISHER_RECONNECTED | KEYFRAME_READY | STREAM_ENDED
  streamId, trackId, codec, ...
}
```

### 5.2 平台源模型与稳定键

```json
{
  "id": "str_cam_front",
  "name": "前门摄像头",
  "protocol": "framedag",
  "ingestMode": "gateway",
  "lifecycleMode": "always_on",
  "source": {
    "type": "framedag",
    "instanceId": "default",
    "sessionId": "session-42",
    "selector": { "kind": "endpoint", "endpointId": "pub_123" },
    "tracks": {
      "video": true,
      "audio": true,
      "videoCodecPreference": ["h264", "h265", "vp8", "vp9", "av1"],
      "audioCodecPreference": ["opus", "pcm_s16le", "aac"]
    },
    "transport": "auto",
    "streamPolicy": "follow_owner",
    "leaseSec": 15,
    "jitterBufferMs": 120
  },
  "auth": { "bearerToken": "..." }
}
```

- `source.type` 固定为 `framedag` 时，`protocol` 统一填 `framedag`，`uri` 仅作为展示/兼容字段（可生成 `framedag://<instanceId>/<sessionId>/<selector>`，不作为权威配置）。
- `ingestMode`：`gateway`（目标态）或 `webrtc`（WHEP 阶段）。Worker 以 `source.transport` 为准，`ingestMode` 用于现有 UI/过滤兼容。
- **`sourceKey`**（用于解析与去重）：
  `sourceKey = sha256(instanceId + "\0" + sessionId + "\0" + canonical(selector))`
  - 固定 stream 选择器包含 `streamId`；`endpoint/owner/mixed` 不包含临时 streamId，因此上游重连后 `sourceKey` 不变。
  - 可用明文 `framedag:<instanceId>:<sessionId>:<selector>` 作为日志键（不含秘密）。
- **Worker 内去重**：`MediaStreamHub` 增加 `IngestPool`：以 `sourceKey + trackDigest` 为键共享一个上游 `FramedagMediaStreamIn`，多个平台 `Session` 引用计数；停止最后一个引用时才关闭租约。控制面同时对两个平台流绑定同一 `sourceKey` 给出提示/冲突校验（若媒体/轨道配置不同则拒绝或要求显式别名）。
- 凭据：`auth.bearerToken` 或 mTLS 私钥等只允许存在于 `CredentialVault` 加密的 `auth_json` 或 Worker 本地密钥文件/环境变量；控制面对外响应沿用 `hasAuth` + 脱敏；`extra`/URI/日志禁止携带长期密钥。WHEP 过渡期的短期会话 JWT 由 Worker 用服务凭据向 Management API 交换，或控制面预签发（TTL 默认 600s，Worker 负责续签/重连），不在数据库持久化。

### 5.3 平台控制面 API 设计

1. **实例管理/发现（代理）**
   - `GET /v1/framedag/instances`：返回已配置实例及健康摘要（不返回密钥）。
   - `GET /v1/framedag/instances/:id/health`：调用 gateway/Management API 健康检查，带缓存与超时。
   - `GET /v1/framedag/instances/:id/sessions` / `GET .../sessions/:session/media-streams`：代理 framedag 会话/流/轨道列表，供 Studio 选择与预校验；返回字段归一化为平台 `SourceDescriptor`，不暴露 framedag 内部管理 token。
   - 权限：`streams:read` 查看；`streams:write` 导入/创建。

2. **流创建/更新校验**
   - `POST /v1/streams` / `PUT /v1/streams/:id`：
     - 校验 `source` JSON schema、实例存在、`selector` 合法。
     - 严格模式（`framedag_only`）下若 `protocol` 非 `framedag`（或开启 `source.type` 校验）返回 `422 {error:"local_input_disabled", policy:"framedag_only"}`。
     - 可选在线校验（`validate=true`）：调用 gateway `ResolveSource` 确认会话/流/轨道存在、编解码受平台解码器支持；失败不阻止草稿保存但标记 `source.status=unresolved`。
     - `source` 与 `auth` 分列存储；`extra` 保留给通用配置/旧字段兼容。
   - `GET /v1/streams`/`:id` 返回 `source`、`hasAuth`、`sourceStatus`（最近解析结果、轨道摘要、上游状态、租约到期、lastError）。
   - `DELETE /v1/streams/:id`：先 stop worker（现有流程），确认上游会话释放；对平台在 framedag 中自动创建的资源，仅清理带有平台归属标签（如 session/stream metadata `managedBy=framedag-platform`）的对象，绝不误删用户会话。

3. **探测 `POST /v1/streams/:id/probe`**
   - 控制面构造 `ProbeMediaStreamRequest`（追加 `source_json`）发给 Worker。
   - `FramedagMediaStreamIn::probe`：gateway 模式调用 `ResolveSource` + 短时 `OpenMediaSession`（约 1–3 秒，产出首帧/轨道信息后立即 `CloseMediaSession`）或 gateway 专用轻量 `Probe`；WHEP 模式按流解析 + WHEP 握手取首帧。
   - 返回扩展的 probeInfo：`codec/width/height/fps/bitrateKbps` 不变，追加 `tracks:[{kind,codec,sampleRate,channels}]`、`sourceKey`、`resolvedMediaStreamId`、首帧 JPEG。控制面落库并保存探针快照，沿用现有快照路径。

4. **启动/停止**
   - `POST /v1/streams/:id/start|stop` 现有路径不变；控制面将 `source_json` 序列化进 `MediaStreamConfigRequest.source_json`。
   - 按 `WorkerInfo.source_providers` 选择支持 `framedag` 的 Worker；未显式指定 `workerId` 时优先同 region/zone、负载低的 Worker。无可用 capability 返回 `503 no_capable_worker`。
   - 状态回报：Worker `reportMediaStreamStatusAsync` 扩展字段（音视频轨道、上游会话/租约、重连次数、queue drops）写入 `streams.source_status_json`；保持现有 `status/fps/size/codec/lastError` 兼容。

5. **策略与审计**
   - 控制面读取自身配置 `media.inputPolicy` 与 Worker 上报策略，二者不一致时拒绝启动并告警。
   - 审计日志记录 `stream.create/update/delete/start/stop` 中的 `sourceType/instanceId/sessionId/selector`（无密钥），与现有 `appendAuditLog` 风格一致。

### 5.4 Proto 向后兼容扩展

- `MediaStreamConfigRequest` 追加 `string source_json = 11;`。
- `ProbeMediaStreamRequest` 追加 `string source_json = 7;`。
- `MediaStreamStatusUpdate`（`framedag_common.proto`）追加可选字段：`has_audio`、`audio_codec`、`audio_sample_rate`、`has_video`、`upstream_session_id`、`upstream_state`、`reconnect_count`、`dropped_video_frames`、`dropped_audio_chunks`、`av_skew_ms`。
- `ProbeMediaStreamReply` / `MediaStreamProbeInfo` 追加 `repeated MediaTrackInfo tracks`、`resolved_stream_id`。
- `WorkerInfo` 追加 `repeated string source_providers`、`string media_input_policy`。
- 所有新字段均为 optional/默认值，旧控制面/Worker 互通时退化为“仅 protocol/uri/extra”路径；`FramedagMediaStreamIn` 在缺少 `source_json` 时可用 `protocol=framedag` + `uri=framedag://...` 兼容解析，但推荐结构化字段。

---

## 6. 引擎侧详细设计

### 6.1 模块划分（engine_worker）

```text
services/engine_worker/stream/
  FramedagMediaStreamIn.h/.cpp        // IMediaStreamIn 实现，对外统一生命周期
  framedag/
    SourceResolver.h/.cpp        // 5.2 选择器解析、缓存、事件/轮询更新
    LeaseManager.h/.cpp          // 幂等 open/renew/close、租约 TTL、重试
    GatewayTransport.h/.cpp      // SourceGateway gRPC 控制 + 分轨媒体流
    WhepTransport.h/.cpp         // 复用并扩展 WhepMediaStreamIn 的传输/解码（阶段1）
    TrackPipeline.h/.cpp         // 单轨接收、有界队列、解码、统计
    AudioTrackPipeline.h/.cpp    // 音频解包/FFmpegAudioDecoder/重采样
    FramedagProtoCodec.h/.cpp    // 线协议分块/重组/版本检查
  FFmpegAudioDecoder.h/.cpp
  MediaStreamHub.h/.cpp               // 音频订阅、IngestPool 去重、pre-roll 扩展
  MediaStreamTypes.h                  // FramedagSourceConfig、AudioFrame、TrackInfo
```

`FramedagMediaStreamIn` 不直接引用控制面类型；只依赖 `MediaStreamConfig` + 本地 `FramedagConnectorConfig` + `IMediaStreamIn` 回调。

### 6.2 内部处理流水线

```text
SourceResolver ── resolvedSource(streamId, tracks) ──┐
LeaseManager ── MediaLease(sessionId, token, exp) ───┤
                                                     ▼
WatchSourceEvents（拓扑/发布者/轨道变化） ──► 重解析/重建轨道
                                                     │
                        ┌────────────────────────────┼───────────────────────────┐
                        ▼                            ▼                           ▼
               GatewayTransport(video)      GatewayTransport(audio)      Control RPC
                        │                            │                   (renew/keyframe)
                        ▼                            ▼
             视频有界包队列(≤N包)          音频有界包队列(≤200ms)
                        │                            │
                        ▼                            ▼
              FFmpegVideoDecoder             FFmpegAudioDecoder + swresample
                        │                            │
                        ▼                            ▼
              ImageBuffer + meta             PCM AudioFrame + meta
                        └────────────┬───────────────┘
                                     ▼
                        MediaStreamHub 分发（视频 HubFrame / 音频 HubAudioFrame）
```

线程与队列：

- **每条上游媒体会话**：1 个控制/事件协程或线程（租约续期、事件、重解析），视频与音频各 1 个独立接收/解码流水线（可线程池按流分配，按 `max_concurrent_sessions` 限流）。
- **有界队列**：
  - 视频：接收→解码队列按包数或时长上限（默认 ≈ 500 ms）；溢出时丢弃至下一个关键帧再恢复解码，记录 `droppedVideoFrames`/`keyframeAgeMs`。绝不阻塞网络线程。
  - 音频：接收→解码队列按 200 ms 上限；溢出丢最旧 chunk 并打 `discontinuity`，记录 `audioDropouts`；音频不参与视频帧率节流。
  - 解码→MediaStreamHub：`MediaStreamHub::onFrame/onAudio` 只做 `shared_ptr` 分发与队列 push（非阻塞/有界），不做耗时 I/O。
- **停止语义**：遵循 `IMediaStreamIn::stop()` 约定，必须中断阻塞 gRPC/网络 I/O、取消续租与事件任务、join 所有线程后才返回；`start()` 失败返回明确错误且不遗留租约。
- **会话代数（generation）**：每次重新打开/重连生成新 generation；帧 ID、PTS epoch、连续性标记携带 generation，避免旧会话残余包污染新流。

### 6.3 解码与格式归一化

- 视频解码复用 `FFmpegVideoDecoder`；需要扩展/确认支持 gateway 协商出的 HEVC/AV1/VP9（现有 WHEP 路径支持 H.264/VP8；若当前 `FFmpegVideoDecoder` 能力不足，需在 `TrackPipeline` 初始化前用 `GetCapabilities`/本地能力做交集，不支持则在 probe/start 阶段返回 `unsupported_video_codec`）。
- 音频解码新增 `FFmpegAudioDecoder`：
  - 输入：Opus/AAC/PCMU/PCMA（packet）或 `PCM_48000_2`（已是 PCM）。
  - 输出：统一定义 `AudioFrame`：`std::vector<int16_t> pcm`（或共享缓冲）、`sampleRate=48000`、`channels=2`、`samplesPerChannel`、`ptsNs`、`sequence`、`discontinuity`。默认统一到 48 kHz/立体声 S16LE，便于算子与同步；可通过配置保留源采样率/单声道（元数据如实暴露）。
  - 重采样使用 libswresample，处理 decoder delay/drain，停止时 flush。
- **音画同步**：
  - 每个 `MediaPacket` 携带媒体时间戳 + 时钟锚点；`FramedagMediaStreamIn` 建立“媒体时钟 → 平台单调时钟/UTC”映射（`ptsNs`），同一 session 的音视频共享映射。
  - 对齐规则：音视频时间戳差超过 `avSkewWarnMs`（默认 80 ms）记录指标/事件；超过 `avSkewResyncMs`（默认 500 ms）触发重锚并标记 `discontinuity`，不通过无限拉长缓冲区追赶。
  - 可选抖动缓冲：按 `jitterBufferMs`（默认 120 ms，可配置至 0=低延迟网关直出）缓冲音频/视频启动阶段，降低起播抖动；MediaStreamHub 输出毫秒级 `timestampMs` 与纳秒 `ptsNs`。

### 6.4 `IMediaStreamIn` 与 MediaStreamHub 扩展

保持 `IMediaStreamIn` 的视频回调和状态回调兼容，新增可选音频回调与能力信息：

```cpp
// 设计示意，非最终签名
using AudioCallback = std::function<void(std::shared_ptr<const AudioFrame>)>;

class IMediaStreamIn {
  // existing start/stop/isRunning/setFrameCallback/setStateCallback ...
  virtual void setAudioCallback(AudioCallback cb) {}       // 默认空实现，旧实现无需改动
  virtual MediaTracksInfo mediaInfo() const { return {}; }  // 轨道编解码/状态
};
```

MediaStreamHub：

- `Session` 增加：
  - `std::shared_ptr<AudioFrame> latestAudio` 与音频 subscribers（`AudioSubscriber`，队列按采样时长计量，非 FPS）。
  - 音视频分别的 `preRoll` 环形缓冲：视频保持 `HubFrame`；音频保存 `AudioFrame` chunk 并在时间轴上可与视频一起按 `[t0, t1]` 取回；`copyPreRollFrames()` 旧接口不变，新增 `copyPreRollMedia(streamId, fromMs, toMs)` 供未来音视频事件/片段导出。
  - 音视频轨道状态（`hasVideo/hasAudio/videoCodec/audioCodec/sampleRate/channels`）与上游会话元数据（`sourceKey/upstreamSessionId/generation`）用于快照/状态回报。
- `MediaStreamHub::subscribeAudio(streamId, AudioSubscriberOptions, autoStartCfg)`：视频订阅者不强制消费音频，音频解码仅在有音频订阅者/需要 pre-roll/录制时启用（节省 CPU）；`FramedagMediaStreamIn` 根据轨道配置仍可拉取/忽略音频。若部署/策略需要音频但无音频消费者，则不启用音频解码。
- `MediaStreamHub::createIngest`：
  - `protocol == "framedag"` → 创建/复用 `FramedagMediaStreamIn`（经 `IngestPool` 按 `sourceKey` 去重、引用计数）。
  - 严格模式守卫：在 `createIngest`/`startMediaStream` 最前面校验策略，拒绝非 framedag 协议（防止 gRPC 绕过控制面）。
- 状态映射：`FramedagMediaStreamIn` 将内部状态映射到现有 `MediaStreamStatusUpdate.status`：`registered`（配置存在未启动）/`connecting`（解析/开租约/握手）/`online`（首帧或首音频到达）/`reconnecting`（可重试错误退避中）/`offline`（流结束/上游无发布者等待）/`error`（不可恢复：鉴权失败、会话不存在、编解码不支持、源删除）/`stopped`；错误信息区分 `code` 与人类可读 `message`，附加 `retryable` 标志。
- `MediaStreamSnapshot`：增加 `hasAudio`、`audioCodec`、`audioSampleRate`、`audioChannels`、`sourceKey`、`upstreamState`；`latestSnapshot` 仍保留 JPEG，不影响现有 UI。

### 6.5 音频进入算法图（分阶段）

- **契约**：`FramePacket` 增加可选 `std::shared_ptr<const AudioFrame> audio`、`bool hasVideo/hasAudio`、`mediaEpoch/generation`；默认 `hasVideo=true`、`audio=null`，现有算子、插件 ABI、Python 沙箱完全不受影响。
- **视频+音频部署**：`DagExecutor` 为每个输入流同时订阅 MediaStreamHub 视频与音频；按时间戳把“自上一视频帧以来到达的音频 chunk”合并为 `FramePacket.audio`（或只保留最新对齐块，按算子声明）。音频按算子能力按需拉取；慢算子不会阻塞 MediaStreamHub 音频队列（队列有界，丢旧并标记 gap）。
- **音频-only 流**：允许 `source.managed_stream` 输出无图像 packet；`TypedGraph`/`DagExecutor` 在节点校验阶段检查算子是否支持 `media=audio`；纯图像算子部署到音频-only 流时启动前报 `media_capability_mismatch`，而不是运行时空指针。
- **算子 ABI 演进**：后续在 `framedag_operator.h` 追加 `FrameDAGAudioView`/context 字段（保持旧插件可忽略）；Python SDK `FrameView.audio` 可选，SHM 槽位支持音频；`sink.whip_preview` 仍消费视频，未来增加 `sink.audio_record`/事件 artifact。

### 6.6 WHEP 过渡传输（Phase 1）细化

无需 framedag 改动即可先落地：

1. 控制面 `FramedagSourceClient` 调 Management API：
   - 会话/流发现：`GET /v1/sessions/:session/media-streams`（或 MediaHub `GetMediaStreams` 代理），获取 `streamId`、tracks、codec/分辨率等。
   - 会话 JWT：`POST /v1/sessions/:session/tokens`，使用平台上服务账号（需要 `tokens:create` scope）；在 framedag 会话中为平台创建 `subscribe-only` 角色（publish 禁用、subscribe 音视频允许），降低权限。
   - WHEP URL：`{portal}/whep/{session}?stream={resolvedMediaStreamId}`；`Authorization: Bearer <sessionJwt>`；DELETE `/whep/resource/{id}` 释放（`WhepMediaStreamIn` 已有 DELETE 逻辑）。
2. `WhepMediaStreamIn` 扩展：
   - Offer 增加 `m=audio`（Opus 48k/2ch 优先；按平台支持可选 PCMU/PCMA/AAC），接收 answer 的 `a=rtpmap` 与 payload type 解析；音频 RTP 解包（RFC 7587 Opus 等）→ `FFmpegAudioDecoder`；与视频共享 DTLS-SRTP transport。
   - 支持查询参数 `stream` 由 `FramedagSourceConfig.resolvedMediaStreamId` 注入；不把整个 URL 当用户输入权威（仍支持通用 `whep` 协议 URI 保持兼容）。
   - 资源续租/回收：WHEP 本身无租约；Worker 定时/停止时 DELETE；控制面/Worker 崩溃恢复通过重启后重新解析+新 WHEP 会话；在 framedag Portal 侧可后续补 WHEP resource TTL 作为兜底。
3. 限制明确记录：WHEP 阶段无法提供 `WatchSourceEvents` 与租约、音轨切换需要重建会话、每次订阅占用一个 framedag 端点；仅作为过渡与 `gateway` 不可用时的兼容通道。`transport=auto` 在 gateway 可用时优先 gateway。

---

## 7. 生命周期、租约与故障处理

### 7.1 `FramedagMediaStreamIn` 状态机

```text
IDLE
  └─ start() ─► RESOLVING ──失败(可重试)──► RECONNECT_WAIT ◄─┐
                     │成功                                  │
                     ▼                                      │
                AUTHORIZING ──鉴权失败(终态)──► ERROR        │
                     │成功                                  │
                     ▼                                      │
               OPEN_SESSION ──可重试──► RECONNECT_WAIT ─────┘
                     │成功
                     ▼
                  STREAMING ──丢包/错误/拓扑变化──► RECONNECT_WAIT / RESOLVING
                     │ stop()/idle timeout
                     ▼
                  CLOSING ─► STOPPED
```

- `RESOLVING`：解析 selector → 当前 streamId + tracks；使用 `WatchSourceEvents`（gateway）或周期轮询（WHEP 阶段，只作为过渡）；按权威策略缓存解析结果。
- `OPEN_SESSION`：`LeaseManager` 以 `clientSessionKey` 幂等调用 `OpenMediaSession`（全局唯一 idempotency 键）；返回 `sessionId/generation/leaseToken/tracks`。
- `STREAMING`：
  - 租约后台任务：每 `ttl/3` 调 `RenewMediaSession`；连续失败（如 ≥2 次或超过 `ttl/2`）进入 `RECONNECT_WAIT`，旧 lease 由 gateway 到期回收；续租 RPC 也要有独立超时，不能阻塞视频线程。
  - 媒体流 EOF/错误：按 `reconnect` 配置指数退避 + 抖动（默认 1s→30s，`reconnectMaxRetries=0` 表示无限）；区分错误类别：
    - 可重试：网络不可达、gateway UNAVAILABLE、lease 过期、发布者暂时离线/等待流、流切换。
    - 终态：会话不存在、无权限/凭据失效且无法刷新、编解码不支持、selector 指向的流被永久删除（可由控制面策略决定是否持续等待 vs. error）。
  - 用户显式 `stop()`/`on_demand` 回收：先标记 closing 防止重连，取消续租/事件/媒体流，调用 `CloseMediaSession`（幂等，失败也本地清理），join 线程，释放资源；gateway 失败时租约 TTL 兜底。
  - 拓扑变化：`WatchSourceEvents` 通知轨道变化/发布者重连 → 更新 `resolvedMediaStreamId`/`tracks`，必要时重建 `AttachTrack`；若只是码率/分辨率变化则保留解码器并按 packet 参数重建（若编解码变化需重建 decoder 并标记 epoch）。
  - 不连续/关键帧缺失：向 gateway 请求关键帧；等待关键帧期间停止向算法输出损坏帧，状态保持 `online` 但指标 `waitingForKeyframe` 置位。
- `stop()` 必须幂等、可重入安全；`start()` 前若残留会话先清理。

### 7.2 崩溃恢复与租约

- Gateway 为每个 `OpenMediaSession` 发 `leaseToken`，TTL（建议默认 15s，可配置 5–60s，平台 `ttl/3` 续租）。Worker 崩溃后 gateway TTL 到期自动调用 MediaHub `DeleteMediaSubscription` 并回收 internal client；避免 WHEP 模式下难以清理的残留端点。
- Gateway 自身崩溃：MediaHub 侧 subscription 随 gateway 断开/超时清理；平台进入重连，恢复后 `OpenMediaSession` 以同一 `clientSessionKey` 新建会话（若旧会话仍存在则返回/替换它），用新 generation 续流。
- 幂等键 `clientSessionKey = sha256(platformInstanceId + "/" + streamId + "/" + sourceKey)`：状态恢复/重试不会生成重复上游会话；若同一 stream 有两个 Worker 同时启动，由控制面 `workerId` 绑定保证单活，gateway 侧也可对同 `clientSessionKey` 返回已有会话或拒绝冲突，按策略定义（建议：ttl 内同 key attach 复用，不重复开订阅）。

### 7.3 `on_demand` 与 pre-roll 协同

- `on_demand` 由现有 MediaStreamHub 逻辑按订阅者数量空闲超时停止流；`stopMediaStream` → `FramedagMediaStreamIn::stop()` → 释放 lease。
- `pre_roll_sec` 需要持续采集才有意义（现有逻辑由订阅者/激活策略控制启动）；在 framedag 模式下同样由 MediaStreamHub pre-roll 缓冲实现，视频/音频都进入各自环形缓冲；唤醒部署时 `flush_pre_roll` 取回“视频帧序列 + 对齐音频块”，避免在平台本地再缓存原始上游流。
- 音频/视频 pre-roll 内存上限按现有 `preRollSec` + 音视频码率/采样率计算，Session 级别配额与全局配额需限制（防止多流 OOM）。

---

## 8. 安全设计

1. **服务间认证**：
   - 推荐 mTLS：平台 Worker/控制面作为客户端证书访问 Source Gateway；framedag 使用已有 TLS 基础设施校验 client cert SAN/角色。
   - 或 scoped API Key：复用 framedag `framedag_sk_` 体系，新增/限定 scope：`sources:read`、`sources:subscribe`、`sessions:manage`（仅限配置的实例/会话白名单）；控制面管理操作与 Worker 媒体订阅使用不同最小权限凭据。
   - WHEP 过渡期使用 `tokens:create` scope 签发短期会话 JWT，会话内角色仅 subscribe 音视频，不授予 publish/管理权限；token 不落盘、不进入日志/URI。
2. **凭据存储**：
   - 平台数据库仅保存加密后的 `auth_json`（复用 `CredentialVault` AES-256-GCM）；API Key/mTLS 私钥文件权限 0600 或环境变量注入；Studio 只显示 `hasAuth`/脱敏 URI（扩展现有 `maskUriCredentials` 覆盖 query/token 形式）。
   - 轮换：支持实例凭据热更新（Worker 下次重连使用新凭据；不要求重启所有流；失败回退旧凭据有明确告警）。
3. **最小权限与网络隔离**：
   - Source Gateway 只监听内网/集群地址；不暴露公网；按实例/会话允许平台服务身份访问；速率/会话上限防滥用。
   - 平台严格模式不允许本地直连协议，避免绕过 framedag 审计/媒体策略；审计日志记录订阅者身份、sourceKey、sessionId、操作结果。
4. **数据面完整性**：
   - gRPC over TLS；媒体包大小/分块上限校验，序列号/会话代际校验；对 path/selector 做合法性与长度校验；日志对 URI/凭据脱敏。

---

## 9. 可观测性与运维

### 9.1 指标（worker / MediaStreamHub / gateway）

- 每个平台流与 `sourceKey` 维度：
  - `upstream_state{state}`、`upstream_sessions_active`、`reconnect_total{reason}`、`lease_renew_failures_total`、`source_resolve_latency_ms`；
  - 视频：`frames_received/decoded/dropped`、`decode_errors`、`keyframe_age_ms`、`queue_depth`、`e2e_latency_ms`（captureUnixNs→算法帧）；
  - 音频：`audio_chunks_received/decoded/dropped`、`audio_underrun`、`audio_dropouts`、`av_skew_ms`、`jitter_buffer_ms`；
  - MediaStreamHub 现有：`decodedFrames`、subscriber dropped、pre-roll 命中、on_demand 回收次数。
- framedag gateway：`gateway_sessions_active`、`gateway_tracks_active`、`gateway_media_bytes`、`gateway_auth_failures`、`gateway_lease_expired_cleanup`、`gateway_backpressure_drops`。
- 日志：统一关联字段 `platformMediaStreamId`、`sourceKey`、`instanceId/sessionId/selector`、`upstreamSessionId`、`generation`、`trackId`、`clientSessionKey`；避免每帧打日志，按状态变化和秒级聚合。

### 9.2 健康/诊断

- `GET /v1/streams/:id` 展示上游健康：解析结果、轨道、gateway 连接状态、最近租约续期、最近帧时间、错误码、重连次数、音画偏差；Studio 流详情页展示“FrameDAG 源”状态，来源不可用时明确提示 `session deleted / no publisher / gateway unreachable / unauthorized / codec unsupported`。
- 控制面健康检查集成 framedag 实例健康；Worker 启动时检查 gateway 连通性与能力，失败仅告警不阻止本地模式启动（除非严格模式配置为 fail-fast）。
- 排障命令化（后续）：`MediaStreamHub` 暴露诊断接口（已有的 Preview/snapshot）返回 `sourceStatus` 与最近错误；可提供只读 `GET /v1/framedag/instances/:id/sources` 验证映射。

---

## 10. 本地组件保留与模式兼容

| 能力 | `local` 模式 | `framedag_only` 模式 | `hybrid` 模式 |
| --- | --- | --- | --- |
| `LiveMediaStreamIn`（RTSP/RTMP/FLV/HLS/SRT/MJPEG/V4L2/file） | 保留可用 | 禁用 START/创建 | 可用但标记 legacy |
| `WhepMediaStreamIn` 通用 WHEP | 保留可用 | 仅允许 `protocol=framedag` 经 `WhepTransport`，禁止任意 `whep` | 可用但标记 legacy |
| `Gb28181MediaStreamIn` + 平台 SIP Server | 保留可用 | 禁用（由 framedag SIP Gateway 接入会话） | 可用但告警 |
| `MediaSource` / `source.video_or_rtsp` | 可用 | 禁用（仅 `source.managed_stream`；调试 `test_pattern` 需显式开关） | 可用但标记 |
| 设备发现 SADP/ONVIF/ISAPI... | 可用，生成 rtsp 流 | 仅用于发现/引导上架到 framedag（后续可选），不得直接生成平台采集流 | 可用但提示迁移 |
| `ingest-hook` 推流入口 | 可用 | 禁用或仅写 framedag 元数据（不直接作为平台输入） | 可用但标记 |
| framedag 源（gateway/WHEP） | 禁用 | 唯一允许输入 | 可用 |
| `test_pattern` | 可用 | 调试开关（管理员+标签） | 可用 |

- 判定位置：`MediaStreamHub::createIngest` + `MediaSource::configure` + 控制面接口校验 + Worker 启动策略；单元测试覆盖所有拒绝对角。
- 迁移：默认保持 `local`（不破坏现有部署）；生产部署文档与 `start_framedag.sh`/systemd 模板推荐 `FRAMEDAG_MEDIA_INPUT_POLICY=framedag_only`；提供配置检查工具/启动自检输出当前策略与允许协议。

---

## 11. 测试与验收设计

### 11.1 单元/组件测试

1. **源解析与配置**：selector（stream/endpoint/owner/mixed）解析、`sourceKey` 稳定性与去重；`source_json` 兼容解析；URI/凭据脱敏。
2. **租约/状态机**：幂等 open、续租失败、TTL 过期清理、退避+抖动、终态/可重试错误分类、stop 幂等与线程回收（无泄漏，停止后无回调）。
3. **队列/背压**：视频慢解码不乱序、丢帧到关键帧恢复；音频 200ms 溢出丢最旧并标记 gap；下游慢订阅者不阻塞采集线程；MediaStreamHub 1-to-N 零拷贝与目标 FPS 行为不回归。
4. **音频**：Opus/PCMU/PCMA/AAC/PCM 解码与重采样正确性、时间戳单调、generation 切换/reset、drain/flush。
5. **音画同步**：时间戳映射、抖动缓冲、skew 告警与重锚；pre-roll 按时间窗取回音视频。
6. **策略**：`framedag_only` 下所有本地协议/节点被拒绝；`local` 行为不变；Worker 侧绕过控制面直调 gRPC 也被拒绝。
7. **协议/契约**：gateway proto 兼容性黄金样本；分块重组、大关键帧、capabilities 协商；WHEP 扩展音频 SDP/answer 解析与资源 DELETE。

### 11.2 端到端集成测试

搭建真实或容器内环回 `framedag` + `framedag-platform`：

1. **基本流**：framedag 会话通过 WHIP/MediaStreaming-in 发布测试视频+音频 → 平台创建 `framedag` 流（video+audio）→ probe 返回首帧与轨道 → start → 部署 `source.managed_stream → torch/cv 算子` 收到视频帧与事件；音频进入 AudioSubscriber/pre-roll。
2. **WHEP 过渡**：仅用现有 Portal `/whep/{session}?stream=...`，验证 session token 鉴权、流选择、音视频解码、DELETE 释放（无残留 endpoint/resource）。
3. **Gateway 生产路径**：验证 lease 续期/过期清理、幂等重连、`WatchSourceEvents` 感知发布者重连/新增轨道、RequestKeyFrame、跨进程吞吐。
4. **故障注入**：杀掉/断网 gateway、MediaHub、Portal、framedag 进程、平台 Worker；验证重连、无重复会话、TTL 回收、平台 `reconnecting/online` 状态和指标；恢复后帧时间戳不倒退。
5. **多流与多输入**：两路 framedag 流分别绑定 `cam_front/cam_rear`，VGGT 多输入 barrier 同步仍工作；两个平台流指向同一 `sourceKey` 时 Worker 只开一个上游会话。
6. **on_demand/pre-roll**：无订阅时流停止并释放 lease；唤醒/策略触发取回音视频 pre-roll；空闲回收与重建正常。
7. **严格模式**：`framedag_only` 下尝试 RTSP/RTMP/GB28181/WHEP 本地/文件/ingest-hook 全部被拒；`local` 全部旧测试保持通过。
8. **权限**：mTLS/Scoped Key 正确/错误/过期/越权会话，审计日志两端的记录与脱敏。
9. **性能基准**：多路 1080p30 + 48k 音频，测量 CPU、内存、端到端 P50/P95 延迟（目标内网 gateway 路径 P95 < 200 ms，WHEP 过渡 < 350 ms，仅供验收基线可调）、MediaStreamHub 扇出零拷贝路径无额外帧拷贝、音频消费 CPU 可忽略。Playwright 在 Studio 上验证源选择、流状态页与错误提示。

### 11.3 验收标准（Definition of Done）

- 生产严格模式下，任何进入 MediaStreamHub 的视频/音频帧都来自配置的 framedag 实例，且可审计（`sourceKey`/`sessionId`）。
- 平台既有本地组件与全部现有测试在 `local` 模式不回归。
- 流启动/停止/重连/租约清理在故障注入下无资源泄漏，无重复上游订阅；状态与错误在控制面/Studio 可见。
- 音频与视频在 gateway 模式下可同时接入 MediaStreamHub，视频/音频互不阻塞，音画同步满足指标阈值；音频可被自定义音频算子消费。

---

## 12. 分期实施建议

| 阶段 | 内容 | 依赖 | 交付价值 |
| --- | --- | --- | --- |
| Phase 0 | 冻结契约与配置模型：`source_json`、`FramedagSourceConfig`、Proto 扩展、Worker 能力上报、`framedag_only` 策略骨架、Studio 只读源模型 | 仅平台 | 类型/接口稳定，后续可并行 |
| Phase 1 | 平台侧 WHEP 通道：`FramedagSourceClient`（Management API 发现+token）、`WhepMediaStreamIn` 音频/流选择扩展、`FramedagMediaStreamIn(WhepTransport)`、音频解码/MediaStreamHub 音频订阅/pre-roll、probe/UI | 现有 framedag Portal/Management API（可加 Portal WHEP TTL 兜底） | 立即以 framedag 为唯一源跑通视频+音频；无 framedag 大改 |
| Phase 2 | framedag `Source Gateway`：新增服务/协议与 MediaHub `platform` 订阅类型、租约/幂等/事件/关键帧请求、平台 `GatewayTransport`、`IngestPool` 去重、指标与故障恢复 | framedag + 平台 | 目标生产路径：高可靠、低开销、可观测、音视频直出 |
| Phase 3 | 音频算子 ABI/Python SDK、音视频事件/pre-roll 片段、平台设备发现一键上架 framedag（`streaming-ins`）、`upstream_framedag_event` 事件桥接 | 平台 + framedag | 完整音视频智能分析闭环 |

---

## 13. 风险与待确认项

1. **framedag 改造范围**：Source Gateway 需要新增独立进程与 MediaHub 订阅类型；若短期不能改动 framedag，需要接受 Phase 1 WHEP 的限制（无服务端租约/事件、资源清理依赖 DELETE/Portal TTL）。
2. **编解码覆盖**：平台现有视频解码仅 H.264/VP8；需确认 libavcodec 构建是否支持 HEVC/VP9/AV1，以及音频优先 Opus/PCMU/PCMA 还是统一转 PCM；probe 必须提前暴露不支持错误。
3. **WHEP 音频能力**：framedag Portal 当前 WHEP offer 解析支持 audio/video 且 MediaHub 发布格式为 `opus_48000_2`；需确认 MediaHub/WebRTC Agent 对 WHEP 订阅方的音频协商细节与现有 `WhepMediaStreamIn` 的 SDP/DTLS 扩展工作量。
4. **多实例与集群**：实例注册表、跨区域选择、故障切换策略（是否自动切另一个 framedag 实例）需与部署拓扑确认；本设计默认以 `instanceId` 显式绑定，不自动跨实例切换。
5. **审计与权限模型**：framedag 侧 API Key scope 命名、mTLS 证书签发/轮换方式需对齐实际部署（管理面 HTTPS/TLS、内部 TLS 配置）。
6. **音频生命周期与算子资源**：音频-only 流、音频 pre-roll 内存上限、是否录制原始音频需产品确认；本设计给出可配置上限与默认值建议。
