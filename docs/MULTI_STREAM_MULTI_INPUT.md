# 引擎多流与多输入编排

FrameDAG 引擎支持把一个部署实例绑定到 **多个 MediaStreamHub 视频流**，并通过 **多输入算子 ABI**
把命名后的多路图像同时交给一个算子（典型场景：多视角三维重建示例）。本文说明设计、
API/配置用法、算子接口与验证方式。

## 1. 总体设计

```
MediaStreamHub
  ├── stream A (cam_left)  ──┐
  ├── stream B (cam_right) ──┤  多流同步器（barrier/latest）
  └── ...                    └──────────────┐
                                            ▼
                         FramePacket { inputs: [FrameInput A, FrameInput B, ...] }
                                            │
                                            ▼
                     DagExecutor 节点链（ctx.inputs / input_count）
                                            │
                ┌───────────────────────────┴───────────────────────────┐
                ▼                                                       ▼
     C++ 插件 ABI (FrameDAGInputView[])                    Python 沙箱 (SHM slots)
                                                       FrameView.inputs: List[InputView]
```

主要改动：

- **引擎多流绑定**：`DagExecutor::bindStreams()` 接收多个 `StreamBinding{name, streamId,
  streamConfig}`；单流旧接口 `bindStream()` 保持兼容。
- **多流同步源**：多流时每个输入独立订阅 `MediaStreamHub`，按输入名缓存最新待处理帧；当所有
  输入都至少有一帧时，将各输入最新帧打包为一个多输入 `FramePacket`（barrier/latest
  语义，实时模式慢流不会阻塞快流旧的待处理帧覆盖，丢弃计数计入 `droppedFrames`）。
- **多输入帧模型**：`FramePacket` 新增 `inputs` (`FrameInput{name, streamId, frameId,
  timestampNs, image, annotations}`)；`pkt.image` / `pkt.frameId` / `pkt.streamId`
  始终镜像第一个输入，保证既有节点兼容。
- **多输入算子 ABI**：`FrameDAGFrameContext` 追加 `inputs` / `input_count`；
  既有插件忽略新增字段即可继续工作。
- **Python 沙箱多输入**：POSIX `/dev/shm` 由单槽扩展为 `max_inputs` 个槽位（每槽最大
  1080p BGR8），UDS 控制消息按输入传递 `name / stream_id / frame_id / timestamp_ns /
  offset / data_size / annotations`。Python SDK 的 `FrameView` 新增 `inputs:
  List[InputView]`，单个输入也可通过 `frame.array` 访问。
- **多视角示例**：外部示例算子（如 [`framedag-example-packs`](https://github.com/framedag/framedag-example-packs) 中的 VGGT）从 `frame.inputs`
  收集视图；即使一次调用传入多个流的多张图，也会按算子内部窗口累积，满窗后联合重建。

## 2. 部署 API 用法

### 2.1 多流输入绑定

`POST /v1/deployments` 支持三种兼容写法：

```json
{
  "pipelineId": "multi-view-pipeline",
  "name": "多相机三维重建",
  "inputs": [
    { "name": "cam_front", "streamId": "stream-conveyor-demo" },
    { "name": "cam_rear",  "streamId": "stream-entrance-demo" }
  ],
  "autoStart": true
}
```

也支持：

- `"streamIds": ["s1", "s2"]`（输入名自动为 `input0`、`input1`）
- 旧版 `"streamId": "s1"`（单流，输入名 `frame`）
- `inputs` 元素也可直接是 stream id 字符串

响应及 `GET /v1/deployments/:id` 会返回：

```json
{
  "streamId": "stream-conveyor-demo",
  "inputs": [
    { "name": "cam_front", "streamId": "stream-conveyor-demo" },
    { "name": "cam_rear",  "streamId": "stream-entrance-demo" }
  ],
  "dag": {
    "nodes": [
      {
        "id": "src",
        "type": "source.managed_stream",
        "inputs": {
          "stream_id": "stream-conveyor-demo",
          "inputs": [
            { "name": "cam_front", "stream_id": "stream-conveyor-demo" },
            { "name": "cam_rear",  "stream_id": "stream-entrance-demo" }
          ]
        }
      }
    ]
  }
}
```

`/v1/deployments/:id/start` 在重启部署时同样会恢复全部输入绑定与 StreamConfig。
策略离线级联、设备删除冲突检查、流在线状态评估均已按全部输入流判断。

### 2.2 Worker gRPC 协议

`DeployRequest` 新增：

```proto
message StreamInputRequest {
  string input_name = 1;
  string stream_id = 2;
  StreamConfigRequest stream_config = 3;
}
message DeployRequest {
  // ...
  string stream_id = 6;                    // 兼容旧版：第一个输入
  StreamConfigRequest stream_config = 7;
  repeated StreamInputRequest inputs = 9;  // 多流/多输入
}
```

Worker 优先使用 `inputs`；若 `inputs` 为空则回退旧版 `stream_id`。若两者都为空但 DAG
源节点的 `inputs.inputs` 已声明多流绑定，也会绑定到 MediaStreamHub 中已存在的流。

## 3. DAG 中的多流输入

源节点配置示例：

```json
{
  "id": "src",
  "type": "source.managed_stream",
  "inputs": {
    "stream_id": "stream-a",
    "inputs": [
      { "name": "cam_left",  "stream_id": "stream-a" },
      { "name": "cam_right", "stream_id": "stream-b" }
    ]
  }
}
```

同步规则：

- 单输入部署：每一帧直接形成单输入 `FramePacket`（保持原有行为）。
- 多输入部署：对每个输入订阅独立 `StreamSubscriber`；循环收取各队列最新帧；当全部输入
  都有一帧后发出一个 `FramePacket`，其中 `inputs` 顺序与配置一致，`pkt.image` 为
  `inputs[0]`。若某快流在慢流到达前产生了更新帧，旧待处理帧被覆盖并计入
  `droppedFrames`。
- 多流 `flush_pre_roll`：唤醒时取各输入预录缓冲的最新帧组成一个多输入包。
- `targetFps` 激活更新会同步到全部输入订阅者。

## 4. 多输入算子接口

### 4.1 C ABI

```c
typedef struct FrameDAGInputView {
    const char* name;
    const char* stream_id;
    uint64_t frame_id;
    int64_t timestamp_ns;
    FrameDAGImageView image;
    const char* annotations_json;
} FrameDAGInputView;

typedef struct FrameDAGFrameContext {
    /* 既有字段保持不变 ... */
    void* plugin_private;
    const FrameDAGInputView* inputs; /* input_count == 0 时回退主 image */
    size_t input_count;
} FrameDAGFrameContext;
```

通用 `python.custom_op` / `python.sandbox_op` 节点提供 `max_inputs` 端口（1..16，默认 4）。
超过槽位数会返回明确错误 `input_count exceeds configured max_inputs`。修改 `max_inputs`
会重启沙箱子进程重新映射共享内存。算法内部窗口大小等参数通过通用 `params` JSON 传入，
不再占用 C++ 节点 schema。

### 4.2 Python SDK

```python
from framedag_sandbox.sdk import FrameView, InputView, emit_event, operator

@operator("my_multi_input_op")
def my_multi_input_op(frame: FrameView, config):
    ann = frame.annotations
    ann["views"] = [
        {
            "name": iv.name,
            "stream_id": iv.stream_id,
            "frame_id": iv.frame_id,
            "shape": list(iv.array.shape),
        }
        for iv in frame.inputs
    ]
    return ann
```

- `frame.array` / `frame.frame_id` 仍指向第一个输入（`frame.inputs[0]`）。
- 单输入旧调用同样会填充 `frame.inputs`（名称为 `"frame"` 或绑定输入名），算子可以统一
  通过 `frame.inputs` 处理。
- 内置诊断算子 `multi_input_probe_py` 会输出 `annotations.multi_input_probe` 并发出
  `algorithm.multi_input` 事件（包含每个输入的 name / stream_id / frame_id / 尺寸 /
  均值 / checksum），适合调试多流同步。

## 5. 多视角重建扩展示例（VGGT，非核心内置）

VGGT 是外部扩展示例（源码见 [`framedag-example-packs/packs/vggt/src/vggt_reconstruct_py.py`](https://github.com/framedag/framedag-example-packs/blob/main/packs/vggt/src/vggt_reconstruct_py.py)），
通过通用 `python.custom_op` + `params` 接入：

```json
{
  "id": "vggt",
  "type": "python.custom_op",
  "inputs": {
    "operator": "vggt_reconstruct_py",
    "operator_dir": "framedag-example-packs/packs/vggt/src",
    "max_inputs": 2,
    "timeout_ms": 240000,
    "params": {
      "model_path": "/opt/framedag-models/vggt-1b/model.safetensors",
      "code_dir": "/opt/framedag-models/vggt-src",
      "device": "cuda",
      "dtype": "bf16",
      "num_frames": 2,
      "max_points": 4000,
      "output_dir": "/var/lib/framedag/vggt_output"
    }
  }
}
```

- 单流时：每次调用传入一帧，按 `params.num_frames` 缓冲多帧后重建。
- 多流时：一次 barrier 同步包携带 N 个输入（例如两路相机），本次调用即收集 N 个视图；
  若 `num_frames > N`，继续累积后续同步包直到满窗。
- `annotations.reconstruction` 新增：
  - `views`: `[{name, stream_id, frame_id, timestamp_ns}, ...]`
  - `stream_ids`: 各视图 stream id
  - `input_names`: 各视图逻辑输入名
- `vggt_cameras_*.json` 新增可选 `inputNames` / `streamIds` 字段，多相机场景可追踪每帧
  对应哪路输入。
- 事件 payload 同步包含 `views` / `stream_ids` / `input_names`。
- 无需启动独立服务：Worker 仍通过通用 Python 沙箱自动拉起独立子进程加载外部算子源码、
  checkpoint 与 `vggt-src` 推理。生产部署时通过控制面自定义算子注册表保存算子源码，由控制面
  随 DAG 下发给 Worker。

## 6. 验证

- `python_shm_sandbox`：`PythonSandboxTest.MultiInputViewsTransferAndProbeOperator`
  验证两个不同尺寸/内容的输入经 SHM 槽位送达 Python 沙箱、`name / stream_id /
  frame_id / timestamp_ns` 正确、`algorithm.multi_input` 事件生成，以及超过
  `max_inputs` 返回错误。
- `engine_and_worker`：`EngineAndWorkerTest.MultiStreamSyncMultiInputDagExecutor`
  启动两个真实 `test_pattern` MediaStreamHub 流（160×120 与 200×140），通过
  `DagExecutor::bindStreams()` 同步为一个多输入包送入 `multi_input_probe_py`，校验
  双流尺寸、名称、stream id、快照标注和事件 payload，并验证 `stop()` 正确退订所有流。
- 可选扩展示例测试位于独立仓库 [`framedag-example-packs`](https://github.com/framedag/framedag-example-packs)
  （`tests/test_foundation_example.py`），校验 VGGT 的 `views` / `stream_ids` /
  `input_names`、camera JSON、PLY/GLB 产物与事件 payload；不进入平台默认 CTest。
- `control_plane_integration`：通过 HTTP `POST /v1/deployments` 创建双流绑定部署，
  经控制面 → Worker gRPC → `DagExecutor` → Python 沙箱全链路收到 `algorithm.multi_input`
  事件，并验证 stop/start 恢复绑定与删除。
