# 媒体资产、录像、回放与事件联动设计

> 状态：设计基线（v1）
>
> 目标仓库：`framedag-platform`（业务控制面 / 资产 / 事件）与 `framedag`（媒体采集 / 封装 / 切片 / 分发）

## 1. 目标与边界

### 1.1 目标

提供完整的媒体资产闭环：

1. **录像**：对实时媒体流进行无转码或低开销录制，支持连续录制、按需录制、事件触发录制；
2. **回放**：支持历史录像回放、直播回看（DVR / 最近 N 秒）、事件时间点跳转；
3. **点播（VOD）**：对录像和剪辑片段建立资产目录，支持检索、标签、缩略图、多码率播放；
4. **事件联动**：视觉/音频/外部事件触发录像书签、剪辑、截图、Webhook，并支持从事件跳转到对应录像画面。

### 1.2 非目标（首版不做）

- 不做完整 DRM / 商业版权保护体系；
- 不把大文件视频二进制存入 SQLite 或经控制面代理转发；
- 不把所有媒体处理塞进 MediaHub 进程；
- 不一开始就引入复杂消息队列/微服务集群；
- 不强制所有录制都实时转码：首版以保留原始压缩媒体、按需异步转码为原则。

## 2. 架构边界与职责

### 2.1 分层结论

| 能力 | 归属 | 说明 |
| --- | --- | --- |
| 录制采集、封装、切片 | **framedag 媒体面**（`RecordingAgent` / `MediaRecorder`） | 离媒体帧最近；支持 passthrough、fMP4/HLS 分段、本地缓存 |
| 实时流拉取/推流封装 | **framedag 媒体面**（`StreamingAgent`，按需） | RTMP/RTSP/HLS 等外部协议 |
| 录制任务生命周期与源编排 | **framedag MediaHub** | 创建/停止录制订阅、解析内部源、状态查询；不承载业务目录与策略 |
| 资产目录、回放、点播、剪辑、事件联动、权限、检索、UI | **framedag-platform 控制面** | 复用现有认证、审计、Event v1、PolicyEngine、Studio |
| 大文件存储 | **MinIO / S3 兼容对象存储 + 本地 SSD 缓存** | 视频文件不经过控制面 HTTP/gRPC 转发 |
| 元数据 | SQLite（单机/开发）→ PostgreSQL（生产） | 资产、分段、事件标记、任务、保留策略 |
| 播放分发 | Nginx / CDN / 对象存储签名 URL | 浏览器直接拉取 HLS/fMP4 |
| 转码/缩略图 | 独立异步 worker（FFmpeg） | 隔离重 CPU/IO 任务，按需扩容 |

### 2.2 明确不放进 MediaHub 的能力

- 录像资产目录、标签与点播检索；
- 用户权限、签名 URL、配额与审计；
- 事件策略、联动规则与 Webhook 编排；
- 转码任务调度与对象存储生命周期；
- Studio 页面、时间轴和播放器逻辑。

MediaHub 只保留：录制订阅创建、停止、状态查询、媒体源解析、生命周期编排。

## 3. 录像设计

### 3.1 输出格式：分段 fMP4/HLS

推荐录制输出结构：

```text
<recording-dir>/
  index.m3u8          # HLS playlist（录制过程中可增长，停止后定稿）
  init.mp4            # fMP4 初始化段
  segment_00000.m4s   # 连续媒体分段
  segment_00001.m4s
  ...
  metadata.json       # 录制与分段侧车元数据
```

`metadata.json` 至少包含：

```json
{
  "id": "rec_xxx",
  "container": "hls",
  "playlist": "/path/index.m3u8",
  "initSegment": "init.mp4",
  "startedAtMs": 0,
  "stoppedAtMs": 0,
  "durationMs": 0,
  "videoFrames": 0,
  "audioFrames": 0,
  "segments": [
    {
      "index": 0,
      "file": "segment_00000.m4s",
      "startMs": 0,
      "durationMs": 4000,
      "startedAtMs": 0
    }
  ]
}
```

要求：

- 分段时长默认 4 秒，可配置（建议 2~6 秒）；
- 关键帧对齐（`independent_segments`）；
- 录制中支持实时更新 playlist；
- 停止时写入 `#EXT-X-ENDLIST` 并生成完整 `metadata.json`；
- 异常中断时 playlist 与已落盘分段仍可作为降级恢复依据。

### 3.2 编码策略

- **Media plane 录制层**：尽量 passthrough，不重复编码；
- **播放层**：需要浏览器兼容时异步生成 H.264/AAC HLS 播放版本；
- 原始流保持为 mezzanine（可保留原始 VP8/VP9/Opus/H264 等）；
- 转码是后台任务，不阻塞录制/控制面请求线程。

### 3.3 录制模式

| 模式 | 行为 | 适用 |
| --- | --- | --- |
| `always_on` | 连续分段录制，按保留策略滚动清理 | 7×24 录像 |
| `event_triggered` | 常驻热缓冲 + 事件触发归档/延长保留 | 报警联动、节省存储 |
| `on_demand` | 用户开始观看/点播时启动录制 | 临时监看 |

事件前画面（pre-roll）推荐基于滚动分段实现，而不是等事件发生后才开始采集。

### 3.4 存储与上传

1. RecordingAgent 先写本地 SSD/临时目录，保证低延迟和崩溃恢复；
2. segment 完成后异步上传到对象存储（MinIO/S3）；
3. 上传成功后在资产元数据中标记 segment 可播放；
4. 本地缓存按水位/时间清理；
5. 失败重试、幂等上传（按 recordingId + segment index 去重）；
6. 对象存储路径建议：`recordings/<sessionId>/<recordingId>/segment_00000.m4s`。

## 4. 回放与点播设计

### 4.1 三种回放形态

| 形态 | 延迟目标 | 技术 |
| --- | --- | --- |
| 实时观看 | 亚秒级~低延迟 | WebRTC WHEP（framedag Portal）或 LL-HLS |
| 直播回看 / DVR | 数秒级 | 滚动分段 + HLS sliding window / EVENT playlist |
| 历史回放 / VOD | 秒级 | HLS/fMP4 + 对象存储/CDN |

### 4.2 播放协议

- 历史回放与点播统一优先采用 **HLS + fMP4**：
  - 浏览器兼容性最好；
  - 支持 CDN 缓存与对象存储静态托管；
  - 支持时间轴、分段 seek、多码率；
- 实时监看保留 **WHEP**；
- 点播前端推荐 `hls.js`（Safari 使用原生 HLS）；
- 建议将关键帧间隔控制在 1~2 秒，缩略图按固定间隔或关键帧生成。

### 4.3 资产与播放 API（目标形态）

```text
POST   /v1/recordings                     # 创建录制任务
GET    /v1/recordings                     # 录制任务列表
GET    /v1/recordings/:id                 # 录制任务详情/状态
POST   /v1/recordings/:id/stop            # 停止录制
DELETE /v1/recordings/:id                 # 删除/归档

GET    /v1/assets                         # 点播资产列表/搜索
GET    /v1/assets/:id                     # 资产详情、轨道、时长、缩略图
DELETE /v1/assets/:id                     # 删除资产

GET    /v1/assets/:id/playback            # 获取签名播放地址、manifest、时间轴
GET    /v1/assets/:id/events              # 资产事件时间轴标记
GET    /v1/assets/:id/thumbnail           # 缩略图/雪碧图
POST   /v1/assets/:id/clips               # 创建剪辑片段
GET    /v1/clips/:id                      # 剪辑任务状态/结果
```

播放响应不返回视频二进制，只返回元数据与短期签名 URL。鉴权使用平台现有 API Key/JWT/OIDC，签名 URL 具备有效期与资产/用户绑定。

### 4.4 剪辑与点播

- 剪辑基于已有 segment，按关键帧边界对齐；
- 输出为独立资产（可再次点播/分享）；
- 支持事件联动生成 `clip` 资产，并保留来源 recording/event 关联；
- 缩略图：FFmpeg 抽帧生成 JPEG/WebP + WebVTT sprite 索引。

## 5. 事件联动设计

### 5.1 复用现有事件与策略体系

事件来源优先复用平台已有的：

- `Event v1` / `EventEnvelope`（DAG 推理与规则事件）；
- `PolicyEngine` / `NodeEventProcessor`；
- 事件持久化、WebSocket `/v1/ws/events`、Webhook 订阅；
- 上游 framedag 事件桥接（如 `upstream_framedag_event`）。

新增策略动作（Action）建议：

| Action | 作用 |
| --- | --- |
| `start_recording` | 启动或延长录制 |
| `stop_recording` | 停止录制 |
| `create_clip` | 按事件前后时间窗口生成剪辑 |
| `save_snapshot` | 保存事件帧截图 |
| `mark_recording` | 在录像时间轴写入事件书签 |
| `webhook` | 发送外部通知（已有） |

### 5.2 时间轴对齐

事件联动必须保证事件时间与媒体时间轴一致：

1. 所有节点使用 NTP 同步墙钟；
2. 录制 metadata 记录 `startedAtMs` 与每个 segment 的 `startedAtMs`；
3. 事件记录 `eventWallclockMs`；
4. 资产时间偏移计算：`assetTimeMs = eventWallclockMs - asset.startedAtMs`；
5. 媒体侧内部帧时间戳（RTP / PTS / `FramePacket`）建立到统一时间域的锚点映射；
6. clip 边界对齐到关键帧/segment。

### 5.3 典型联动流程

```text
DAG 产生事件
  -> Event v1 持久化 + PolicyEngine 评估
  -> 写入 media_event_markers（关联 assetId / recordingId / wallclock）
  -> 按策略：
       - 已有滚动录像：创建 clip 任务，从热 segment/对象存储剪辑
       - 没有录像：触发录制任务（含预录段）
       - 生成快照资产
  -> WebSocket / Webhook 通知 Studio / 业务系统
  -> Studio 从事件卡片跳转到回放时间点
```

## 6. 数据模型草案

### 6.1 `media_recordings`

录制任务（生命周期与策略）：

```text
id                TEXT PRIMARY KEY
session_id        TEXT NOT NULL DEFAULT ''
stream_id         TEXT NOT NULL DEFAULT ''
name              TEXT NOT NULL DEFAULT ''
mode              TEXT NOT NULL DEFAULT 'on_demand' -- always_on | event_triggered | on_demand
status            TEXT NOT NULL DEFAULT 'pending'   -- pending | recording | stopped | error | expired
container         TEXT NOT NULL DEFAULT 'hls'
output_path       TEXT NOT NULL DEFAULT ''
playlist_path     TEXT NOT NULL DEFAULT ''
metadata_path     TEXT NOT NULL DEFAULT ''
storage_prefix    TEXT NOT NULL DEFAULT ''
started_at_ms     INTEGER NOT NULL DEFAULT 0
stopped_at_ms     INTEGER NOT NULL DEFAULT 0
duration_ms       INTEGER NOT NULL DEFAULT 0
retention_sec     INTEGER NOT NULL DEFAULT 0
segment_duration_sec INTEGER NOT NULL DEFAULT 4
source_json       TEXT NOT NULL DEFAULT '{}'
error             TEXT NOT NULL DEFAULT ''
created_at_ms     INTEGER NOT NULL
updated_at_ms     INTEGER NOT NULL
```

### 6.2 `media_assets`

可点播资产（由录像或剪辑产生）：

```text
id                TEXT PRIMARY KEY
kind              TEXT NOT NULL DEFAULT 'recording' -- recording | clip | snapshot
recording_id      TEXT NOT NULL DEFAULT ''
session_id        TEXT NOT NULL DEFAULT ''
stream_id         TEXT NOT NULL DEFAULT ''
name              TEXT NOT NULL DEFAULT ''
status            TEXT NOT NULL DEFAULT 'ready'    -- processing | ready | error | deleted
playlist_path     TEXT NOT NULL DEFAULT ''
storage_prefix    TEXT NOT NULL DEFAULT ''
thumbnail_path    TEXT NOT NULL DEFAULT ''
duration_ms       INTEGER NOT NULL DEFAULT 0
started_at_ms     INTEGER NOT NULL DEFAULT 0
stopped_at_ms     INTEGER NOT NULL DEFAULT 0
size_bytes        INTEGER NOT NULL DEFAULT 0
codec_video       TEXT NOT NULL DEFAULT ''
codec_audio       TEXT NOT NULL DEFAULT ''
width             INTEGER NOT NULL DEFAULT 0
height            INTEGER NOT NULL DEFAULT 0
tags_json         TEXT NOT NULL DEFAULT '[]'
source_event_id   TEXT NOT NULL DEFAULT ''
created_at_ms     INTEGER NOT NULL
updated_at_ms     INTEGER NOT NULL
```

### 6.3 `media_segments`

```text
recording_id      TEXT NOT NULL
seq               INTEGER NOT NULL
file_path         TEXT NOT NULL
storage_key       TEXT NOT NULL DEFAULT ''
start_ms          INTEGER NOT NULL DEFAULT 0
duration_ms       INTEGER NOT NULL DEFAULT 0
started_at_ms     INTEGER NOT NULL DEFAULT 0
size_bytes        INTEGER NOT NULL DEFAULT 0
keyframe          INTEGER NOT NULL DEFAULT 1
uploaded          INTEGER NOT NULL DEFAULT 0
PRIMARY KEY (recording_id, seq)
```

### 6.4 `media_event_markers`

```text
id                TEXT PRIMARY KEY
asset_id          TEXT NOT NULL
recording_id      TEXT NOT NULL DEFAULT ''
event_id          TEXT NOT NULL DEFAULT ''
event_type        TEXT NOT NULL DEFAULT ''
severity          TEXT NOT NULL DEFAULT 'info'
asset_time_ms     INTEGER NOT NULL DEFAULT 0
wallclock_ms      INTEGER NOT NULL DEFAULT 0
label             TEXT NOT NULL DEFAULT ''
payload_json      TEXT NOT NULL DEFAULT '{}'
created_at_ms     INTEGER NOT NULL
```

### 6.5 `media_clip_jobs`

```text
id                TEXT PRIMARY KEY
recording_id      TEXT NOT NULL
asset_id          TEXT NOT NULL DEFAULT ''
start_ms          INTEGER NOT NULL DEFAULT 0
end_ms            INTEGER NOT NULL DEFAULT 0
pre_roll_ms       INTEGER NOT NULL DEFAULT 0
post_roll_ms      INTEGER NOT NULL DEFAULT 0
reason            TEXT NOT NULL DEFAULT ''
status            TEXT NOT NULL DEFAULT 'pending' -- pending | running | ready | error
output_asset_id   TEXT NOT NULL DEFAULT ''
error             TEXT NOT NULL DEFAULT ''
created_at_ms     INTEGER NOT NULL
updated_at_ms     INTEGER NOT NULL
```

## 7. 技术栈

| 模块 | 技术选型 |
| --- | --- |
| 录制/切片核心 | C++20 + FFmpeg `libavformat`（fMP4/HLS、异步封装） |
| 控制面 API | 现有 framedag-platform C++20 control_plane（Boost.Beast HTTP/WS + SQLite） |
| 资产服务 | 先作为 control_plane 内模块（`MediaAssetService`），规模增长后独立进程 |
| 元数据 DB | SQLite（开发/单机）；PostgreSQL（生产） |
| 对象存储 | MinIO / S3 兼容存储 |
| 播放 | HLS.js / video.js + 浏览器原生 HLS；实时 WHEP |
| 转码/缩略图 | FFmpeg 独立异步 worker |
| 前端 | 现有 FrameDAG Studio（Vite + React 19 + TypeScript） |
| 事件联动 | 复用 Event v1 + PolicyEngine + WebSocket/Webhook |

## 8. 分批次实施计划

### Batch 1：录制媒体面基础（framedag）

- `MediaRecorder` 支持 fMP4/HLS 分段输出；
- `RecordingAgent` 支持 `container="hls"`、分段时长参数与 `metadata.json` 侧车；
- `recording_agent.proto` 增加元数据/分段相关字段；
- 扩展 `test_recording_agent` 覆盖 HLS 分段、playlist 与 metadata 校验；
- 验收：可录制 HLS 分段并在录制停止后输出完整 playlist/init/segment/metadata。

### Batch 2：平台媒体资产目录与存储（framedag-platform）

- 新增 `media_recordings / media_assets / media_segments / media_event_markers / media_clip_jobs` 表；
- MetadataStore CRUD 与查询接口；
- 资产/录像 REST API、认证 Scope、审计；
- 本地目录/对象存储抽象（先本地文件系统，后接 MinIO/S3）；
- 控制面集成测试。

### Batch 3：录制订阅接入与资产化

- 平台调用 framedag Management API 创建/停止录制订阅；
- 录制完成后摄取 metadata、注册资产/分段；
- 播放地址与签名 URL；
- HLS 静态分发与本地/对象存储读取。

### Batch 4：Studio 录像/回放/点播页面

- 录像/资产列表、筛选、点播播放页；
- HLS 播放器、时间轴、缩略图；
- 实时监看/回看切换。

### Batch 5：事件联动与剪辑

- PolicyEngine Action：录像、书签、截图、剪辑；
- Event v1 -> `media_event_markers`；
- `media_clip_jobs` 任务与 FFmpeg 剪辑 worker；
- 事件跳转回放时间点与 Studio 联动。

### Batch 6：生产化增强

- 异步转码多码率、H.264/AAC 兼容；
- DVR / LL-HLS / CDN；
- 保留策略、冷热分层、清理；
- 监控指标、告警、权限细化与配额。

## 9. 风险与待确认项

1. **原始编码兼容性**：WebRTC 输出可能是 VP8/VP9/Opus，fMP4/HLS 播放需根据终端支持决定是否转码；
2. **时钟同步**：事件与录像时间轴精度依赖 NTP/统一时间锚点，需在 Batch 3/5 前固定协议字段；
3. **存储/网络**：对象存储上传失败、孤儿 segment、磁盘满和保留策略清理要可观测；
4. **预录窗口**：`event_triggered` 的 pre-roll 依赖滚动热缓存，需要明确缓存容量与内存/磁盘预算；
5. **安全**：录像与回放 URL 需要短期签名与权限校验，防止越权访问；
6. **多租户/多实例**：生产部署需明确 framedag 实例、会话、平台资产之间的映射关系。

## 10. 实施状态（2026-12-24）

- **Batch 1（已完成）**：`framedag` `MediaRecorder` / `RecordingAgent` 支持 fMP4/HLS 分段录制、`index.m3u8`、`init.mp4`、`segment_*.m4s` 与 `metadata.json` 时间轴侧车。
- **Batch 2（已完成）**：platform 新增 `media_recordings / media_assets / media_segments / media_event_markers / media_clip_jobs` 表、MetadataStore CRUD、`media:read`/`media:write` Scope 与 `/v1/recordings`、`/v1/assets`、`/v1/clips` REST API。
- **Batch 3（已完成）**：平台通过 framedag Management API 启动/停止录制订阅；`/v1/recordings/:id/complete` 摄取 `metadata.json` 注册 segment 并自动生成资产；`/v1/assets/:id/playback` 返回带 HMAC 短期 token 的签名 HLS 地址；`/v1/media/<assetId>/<token>/<file>` 静态分发本地 HLS 文件。
- **Batch 4（已完成）**：Studio 新增 **Media Library** 页面：录制任务管理、资产目录、HLS 播放（hls.js）、事件时间轴跳转、剪辑任务创建。
- **Batch 5（已完成）**：Event v1 自动写入 `media_event_markers`；PolicyEngine 支持 `media_action` 规则（`clip`、`pre_roll_sec`、`post_roll_sec`）自动创建剪辑任务；后台 clip worker 按 fMP4 segment 复制生成 VOD clip 资产；Studio 事件中心支持跳转 Media Library 回放并定位事件时间。
- **Batch 6（已完成）**：保留策略后台清理（`POST /v1/media/cleanup` 可手动触发）、媒体计数 Prometheus 指标、`FRAMEDAG_MEDIA_PUBLIC_BASE_URL` / `--media-public-base-url`（可选 CDN/反向代理播放前缀）、媒体存储目录配置。

### 后续可扩展

- 多码率异步转码（VP8/VP9/Opus -> H.264/AAC HLS）与缩略图雪碧图；
- 对象存储（MinIO/S3）适配器替换本地共享目录；
- LL-HLS / WHEP 实时监看与 DVR 滑动窗口；
- 多租户配额、DRM 与更细粒度资产权限。
