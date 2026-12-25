# FrameDAG 统一事件模型 (Event v1)

FrameDAG 将各类推理平台/框架输出（ONNX Runtime、OpenVINO、TensorRT、Python 沙箱及外部扩展示例）
与检测/测量/规则算法的输出统一建模为 **Event v1** 事件。事件既可在 Worker 节点内作为
`annotations["events"]` 流转，也会上报控制面完成持久化、实时推送、Webhook 通知与统计分析。

## 1. 事件结构

协议定义见 `framedag-contracts/proto/framedag_common.proto` 的 `FrameDAGEvent`（字段 1–14 保持对原始告警事件
的向后兼容，字段 15+ 为统一事件扩展），JSON 结构见 `libs/framedag_core/Event.h`。

```json
{
  "schemaVersion": "1.0",
  "id": "ev_ab12cd34",
  "eventType": "inference.detection",
  "category": "inference",
  "kind": "object_detected",
  "severity": "warning",
  "label": "defect",
  "subject": "defect",
  "confidence": 0.87,
  "objectCount": 2,
  "value": 0.87,
  "unit": "score",
  "groupKey": "yolo:inference.detection:defect",
  "deploymentId": "dep-1",
  "pipelineId": "pipeline-1",
  "pipelineVersion": "3",
  "workerId": "worker-1",
  "frameId": 42,
  "streamId": "stream-1",
  "nodeId": "yolo",
  "modelId": "mdl-1",
  "durationUs": 12345,
  "traceId": "tr-1",
  "notify": true,
  "isHardExample": false,
  "imageWidth": 640,
  "imageHeight": 480,
  "source": {
    "runtime": "onnxruntime",
    "backend": "cpu",
    "precision": "fp32",
    "operatorType": "ort.yolo_detect",
    "nodeId": "yolo"
  },
  "tags": ["detection", "defect", "onnxruntime"],
  "artifacts": [
    {"kind": "mask", "path": "/var/lib/framedag/masks/sam_11_0.png", "mimeType": "image/png"},
    {"kind": "snapshot", "path": "/var/lib/framedag/snapshots/ev_xxx.jpg", "mimeType": "image/jpeg"}
  ],
  "payload": {
    "detections": [{"label": "defect", "score": 0.87, "bbox": [1, 2, 30, 40]}],
    "labels": ["defect"],
    "objectCount": 1,
    "maxScore": 0.87
  },
  "hasSnapshot": true,
  "hasArtifacts": true,
  "timestampMs": 1760000000000
}
```

### 标准事件类型

| eventType | category | 产生来源 |
| --- | --- | --- |
| `inference.detection` | inference | `ort.yolo_detect` / `ov.yolo_detect` / `trt.yolo_detect` / Python 检测算子 |
| `inference.classification` | inference | `*.classifier` 等分类输出 |
| `inference.segmentation` | inference | 输出 `annotations.segmentations` 的算子（如外部示例 `sam_segment_py`） |
| `inference.reconstruction` | inference | 输出 `annotations.reconstruction` 的算子（如外部示例 `vggt_reconstruct_py`） |
| `inference.ocr` | inference | 输出 `annotations.ocr` 的算子 |
| `algorithm.detection` | algorithm | `cv.threshold_contour`、`edge_defect_py`、`color_anomaly_py` 等传统/算法检测 |
| `algorithm.measurement` | algorithm | `cv.threshold_contour` / `cv.geometry_measure` 等测量输出 |
| `quality.judgement` | quality | `cv.geometry_measure` 等 OK/NG 判定 |
| `rule.zone_intrusion` / `rule.tripwire` | rule | `rule.polygon_zone` 等规则事件 |
| `system.hard_example` | system | `sink.hard_example` 难例标记 |
| `custom` | custom | 外部/自定义事件 |

旧算子写入的 `{kind, severity, label, confidence, payload}` 会自动归一化，例如
`kind: "zone_intrusion"` → `eventType: "rule.zone_intrusion"`、`category: "rule"`，
同时保留原始 `kind` 字段以兼容已有策略级联配置与前端。

## 2. 节点自动产出事件

`DagExecutor` 在每个节点执行后比较输入/输出标注，自动为以下新增输出生成事件：

- `detections` → `inference.detection`（推理节点）或 `algorithm.detection`（OpenCV/Python 算法节点）
- `classifications` → `inference.classification`
- `segmentations` → `inference.segmentation`（含 `mask` artifact）
- `reconstruction` → `inference.reconstruction`（含 `point_cloud` PLY、`glb`、`camera_poses` artifacts；多流场景 payload 含 `views` / `stream_ids` / `input_names`）
- `measurements` → `algorithm.measurement`
- `judgement` 变化 → `quality.judgement`（仅状态变化时发出）
- `ocr` → `inference.ocr`
- `multi_input_probe`（诊断算子）→ `algorithm.multi_input`
- 显式 `annotations["events"]`（保留原有规则告警/级联行为）

推理插件（`ort.*` / `ov.*` / `trt.*` / `python.sandbox_op`）会在输出中追加
`inference_runs` 元数据（runtime / backend / precision / operatorType / modelId），
事件据此记录真实的推理运行时、设备后端与模型来源。

Python 算子可使用 SDK 构造与发送规范事件：

```python
from framedag_sandbox.sdk import emit_event

emit_event(
    annotations,
    "inference.segmentation",
    label="widget",
    confidence=0.97,
    severity="info",
    object_count=1,
    value=12345.0,
    unit="px",
    tags=["segmentation", "sam"],
    source={
        "runtime": "onnxruntime",
        "backend": "cpu",
        "operatorType": "sam_segment_py",
        "modelId": "vision_encoder.onnx",
    },
    payload={"bbox": [1, 2, 100, 120], "area": 12345},
    artifacts=[{"kind": "mask", "path": "/var/lib/framedag/masks/m.png", "mimeType": "image/png"}],
)
```

### 事件策略 (`event_policy`)

可在 Pipeline 根节点或单个算子 `inputs` 中配置。默认开启自动事件提取并对每个
`node+eventType+groupKey` 以 1 秒间隔节流，避免逐帧刷屏。

```json
{
  "event_policy": {
    "auto_emit": true,
    "min_confidence": 0.3,
    "min_interval_ms": 1000,
    "state_change_only": false,
    "include_snapshot": true,
    "notify": true,
    "severity": "info",
    "max_payload_items": 50,
    "types": ["detection", "classification", "segmentation", "reconstruction", "measurement", "judgement", "ocr"]
  }
}
```

节点级覆盖示例：

```json
{
  "id": "yolo",
  "type": "ort.yolo_detect",
  "config": {
    "model_id": "mdl_yolo",
    "emit_events": true,
    "event_policy": {"min_confidence": 0.6, "severity": "warning", "min_interval_ms": 500}
  }
}
```

- `emit_events: false` 或 `event_policy.enabled: false` 关闭节点/流水线的派生事件。
- `types` 支持短名（`detection`）、完整 `eventType` 或通配符前缀（`inference.*`）。
- `notify` 控制是否触发外部 Webhook/通知；仍受策略引擎 `alertsOn`（`alertEnabled`）门控：
  被静音时事件仍会存档（`notify=false`），但不会外发通知。
- 原有的显式告警事件（如 `rule.polygon_zone`）保持既有 `alertEnabled` 门控与级联行为。

## 3. 控制面持久化与查询

事件通过 gRPC `ReportEvent` 异步批量上报（Worker 侧事件发送队列避免阻塞帧循环）。
控制面在 SQLite `events` 表持久化以下结构化列：`event_type`, `category`, `severity`,
`source_runtime`, `source_backend`, `source_precision`, `operator_type`, `node_id`,
`pipeline_version`, `frame_id`, `stream_id`, `group_key`, `subject`, `object_count`,
`value`, `unit`, `tags_json`, `artifacts_json`, `model_id`, `duration_us`, `trace_id`, `notify`
以及原有 `payload_json` / `snapshot_path` 等字段，并建立常用查询索引。

### REST API

| 方法与路径 | 说明 |
| --- | --- |
| `GET /v1/events` | 事件查询，支持 `deploymentId`、`pipelineId`、`kind`、`eventType`、`category`、`severity`、`sourceRuntime`、`sourceBackend`、`operatorType`、`nodeId`、`streamId`、`label`、`groupKey`、`search`、`minConfidence`、`maxConfidence`、`fromMs`、`toMs`、`limit`、`offset`、`order` |
| `GET /v1/events/:id` | 事件详情 |
| `DELETE /v1/events/:id` | 删除事件（`events:write`） |
| `GET /v1/events/stats` | 统计分析：`total`、`confidence`（avg/min/max）、`byEventType`、`byCategory`、`bySeverity`、`byKind`、`bySource`、`byNode`、`byLabel`、`timeline`（`bucketMs` 分桶） |
| `GET /v1/events/export` | 导出 NDJSON（默认 `format=jsonl`）或 `format=json` |
| `GET /v1/events/:id/snapshot` | 获取事件快照 JPEG |
| `GET /v1/events/:id/artifacts/:kind` | 获取事件 artifact（如 `mask`、`point_cloud`、`glb`、`camera_poses`），仅允许数据目录、`/tmp/framedag_*` 或 `FRAMEDAG_ARTIFACT_ROOTS` 下的文件 |
| `POST /v1/events/:id/feedback` | 确认/误报/加入难例 |

查询响应示例：

```json
{
  "events": [{"id": "ev_test_1", "eventType": "inference.detection", "sourceRuntime": "onnxruntime", "...": "..."}],
  "total": 1,
  "count": 1,
  "limit": 100,
  "offset": 0
}
```

## 4. 对外实时推送与 Webhook 通知

### WebSocket 实时事件流

```
WS /v1/ws/events?token=<access_token>&deploymentId=&eventType=&category=&minSeverity=
```

连接后先收到 `{"type":"subscribed","filters":{...}}`，之后每个新事件推送：

```json
{"type": "event", "event": { "id": "ev_...", "eventType": "inference.detection", "...": "..." }}
```

### Webhook 订阅

- `GET /v1/events/subscriptions`：列出订阅（不返回明文 secret）
- `POST /v1/events/subscriptions`：创建订阅
- `GET|PATCH|PUT|DELETE /v1/events/subscriptions/:id`：详情/更新/删除
- `POST /v1/events/subscriptions/:id/test`：立即发送测试事件
- `GET /v1/events/deliveries?eventId=&endpointId=&limit=`：投递历史
- `GET /v1/events/subscriptions/:id/deliveries`：某订阅的投递历史

创建示例：

```bash
curl -X POST http://127.0.0.1:4000/v1/events/subscriptions \
  -H "Authorization: Bearer $TOKEN" -H "Content-Type: application/json" \
  -d '{
    "name": "defect-alert",
    "url": "https://alerts.example.com/framedag",
    "secret": "shared-signing-secret",
    "eventTypes": ["inference.detection", "quality.*", "rule.*"],
    "categories": ["inference", "quality", "rule"],
    "minSeverity": "warning",
    "timeoutMs": 3000,
    "maxAttempts": 3
  }'
```

投递请求为 `POST` JSON Envelope：

```json
{
  "schemaVersion": "1.0",
  "type": "event",
  "delivery": {"id": "dl_...", "attempt": 1, "timestampMs": 1760000000000},
  "event": {"id": "ev_...", "eventType": "inference.detection", "...": "...", "snapshotUrl": "/v1/events/ev_.../snapshot"}
}
```

请求头包含 `X-FrameDAG-Event-Id`、`X-FrameDAG-Event-Type`、`X-FrameDAG-Delivery-Id`，
配置 `secret` 时附加 `X-FrameDAG-Signature: sha256=<hex(HMAC-SHA256(secret, rawBody))>`。
投递在后台线程执行，失败按退避重试，每次尝试结果记录于 `event_deliveries` 表。
Secret 使用 `CredentialVault`（AES-256-GCM）静态加密存储。

## 5. 前端 Studio

「事件中心与难例闭环」页面提供：

- 事件流筛选（关键字、级别、分类、事件类型）与卡片详情（来源 runtime/backend、operator、node、frame、artifacts）
- 统计分析页：置信度概览、按事件类型/分类/级别/来源/节点/标签分布与时间趋势
- Webhook 通知页：订阅管理、测试投递、最近投递记录
- 原有告警确认/误报/难例闭环与 YOLO/COCO 导出

## 6. 验证

CTest 中包含真实链路验证：

- `engine_and_worker`：完整 DAG（OpenCV 轮廓/测量 → ByteTrack → ROI 规则 → 难例）验证派生
  `algorithm.detection` / `algorithm.measurement` / `quality.judgement` /
  `rule.zone_intrusion` 事件及 `event_policy` 开关。
- 推理框架完整链路见独立仓库 `framedag-example-packs`：ONNX Runtime
  （`packs/onnx-inference`）、OpenVINO（`packs/openvino-inference`）、TensorRT
  （`packs/tensorrt-inference`）与 LibTorch（`packs/libtorch-training`）。Event runtime/backend
  来源由插件输出的 `inference_runs` 与 capabilities 驱动，平台不再按 `ort.`/`torch.` 前缀判断。
- `control_plane_integration`：`EventEnvelopeQueryAnalyticsWebhookAndWs` 验证 gRPC 上报、
  SQLite 持久化、过滤分页查询、统计聚合、NDJSON 导出、快照/Artifact 下载、
  WebSocket 实时流、Webhook 签名投递与订阅 CRUD。
- 外部扩展示例（非核心默认 CTest，见 [`framedag-example-packs`](https://github.com/framedag/framedag-example-packs)）：SAM 输出
  `inference.segmentation`、VGGT / 4DGS 输出 `inference.reconstruction`（含 PLY / GLB /
  camera_poses / preview_video 等 artifacts）；Studio「三维重建」页面可直接查看这些结果，
  见 [`3D_VIEWER.md`](3D_VIEWER.md)。
