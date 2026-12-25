# 类型化图像节点图、节点组与自定义算法节点

FrameDAG 的所有 DAG 都使用同一套类型化节点模型：节点通过具名 socket 连接，参数也是输入端口
（未连接时填写字面值，连接后由上游驱动）。内置图像节点、源/输出节点以及 C++/Python 推理插件
都遵循同一套节点契约，不再存在不同格式的 DAG 或特殊兼容路径。

## 1. 数据模型

| Socket 类型 | 说明 |
| --- | --- |
| `Frame` | 图像帧：不可变像素缓冲、像素格式、空间坐标、annotations（检测框/测量等），携带帧上下文 |
| `Mask` | 单通道 8 位覆盖度 `0..255`，绑定到参考 Frame 的空间 |
| `Float` / `Int` / `Bool` | 标量参数 |
| `String` / `Enum` | 文本 / 受限枚举参数 |
| `Json` | 对象或数组参数（如后端选项、标签数组、多边形区域、LUT、仿射矩阵） |
| `Color` | `#RRGGBB` 或 `{r,g,b,a}` 颜色 |
| `Transform2D` | 几何节点产生的二维仿射变换（6 个参数 `a,b,tx,c,d,ty`） |

- 输入端口默认不可被多条边写入；声明为 `variadic` 的 `Frame` 输入可以接收多路图像帧。
- 源节点输出 `frame`（第一路主帧）和 `frames`（多路 Frame 列表）；多输入节点连接 `frames`。
- 同一端口不能同时存在边和字面值。
- 节点不原地修改输入 Frame；扇出分支共享不可变输出。
- 几何节点（`resize/rotate/crop/flip/affine`）同步变换 annotations 中平台已知的坐标字段并创建
  新的空间；可选 Mask 输入使用同一几何变换重采样。空间不一致直接报错。

## 2. 内置节点

- 色彩/曝光：`image.exposure`（线性光 EV）、`image.grayscale`（Rec.601/Rec.709/平均）、
  `image.channel_extract`、`image.convert`、`image.lut`。
- 几何：`image.resize`（stretch/fit/fill）、`image.rotate`（扩展画布/边界模式）、
  `image.crop`、`image.flip`、`image.affine`（2x3 仿射矩阵）。
- 遮罩：`mask.rect`、`mask.ellipse`、`mask.polygon`、`mask.threshold`、`mask.invert`、
  `mask.combine`、`mask.feather`、`mask.apply`、`mask.composite`。
- 滤波：`image.gaussian_blur`、`image.threshold`、`image.clahe`、`image.morphology`。
- 参数/值：`value.number`、`value.int`、`value.bool`、`value.color`、`value.math`、
  `value.compare`、`value.switch`、`image.size`。
- 源/输出：`source.test_pattern`、`source.video_or_rtsp`、`source.managed_stream`、
  `sink.whip_preview`、`sink.event`、`sink.hard_example`。

## 3. DAG 格式示例

```json
{
  "id": "preprocess-demo",
  "name": "曝光+遮罩+灰度",
  "nodes": [
    { "id": "src", "type": "source.test_pattern",
      "inputs": { "width": 640, "height": 360, "target_fps": 10 } },
    { "id": "roi", "type": "mask.rect",
      "inputs": { "x": 80, "y": 60, "width": 400, "height": 300 } },
    { "id": "ev", "type": "value.number", "inputs": { "value": 0.7 } },
    { "id": "exp", "type": "image.exposure" },
    { "id": "masked", "type": "mask.apply", "inputs": { "fill": "#000000" } },
    { "id": "gray", "type": "image.grayscale", "inputs": { "weights": "rec601" } },
    { "id": "out", "type": "sink.whip_preview" }
  ],
  "edges": [
    { "from": "src:frame", "to": "roi:reference" },
    { "from": "src:frame", "to": "exp:frame" },
    { "from": "ev:value", "to": "exp:ev" },
    { "from": "exp:frame", "to": "masked:frame" },
    { "from": "roi:mask", "to": "masked:mask" },
    { "from": "masked:frame", "to": "gray:frame" },
    { "from": "gray:frame", "to": "out:frame" }
  ]
}
```

`exp` 的 `ev` 被参数节点连线驱动时不再写 `inputs.ev`；断开连线后可以在节点内联控件或
`inputs` 中直接填写字面值。

## 4. 执行模型

- 编译期校验节点/端口、类型、必填输入、重复入边、环、字面值和元数据参数。
- 运行时以 `sink.*` 或叶子节点为根按需求值；未连接分支不执行。
- 节点每帧最多执行一次并记忆化；输出扇出共享不可变值。
- 字面值参数支持通过 `PATCH /v1/deployments/:id/nodes/:nodeId` 热更新。
- C++/Python 插件的 annotations 输出会经过统一事件处理流程，产生规范事件。
- 单帧调试对每个输出端口返回预览 JPEG 和 JSON 摘要。

## 5. 节点组（复合节点）

在 Studio 中多选节点后点击「创建节点组」，可将子图封装为 `group.<key>` 节点。节点组定义
保存在 DAG 的 `groups` 中：

```json
{
  "groups": {
    "crop_gray": {
      "name": "裁剪灰度",
      "inputs":  [{ "name": "frame", "type": "Frame", "required": true, "target": "crop:frame" }],
      "outputs": [{ "name": "frame", "type": "Frame", "source": "gray:frame" }],
      "nodes": [
        { "id": "crop", "type": "image.crop", "inputs": { "x": 0, "y": 0, "width": 320, "height": 240 } },
        { "id": "gray", "type": "image.grayscale", "inputs": { "weights": "rec601" } }
      ],
      "edges": [{ "from": "crop:frame", "to": "gray:frame" }]
    }
  }
}
```

- 节点组在编译时完全展开，无额外运行时开销；支持嵌套节点组，拒绝递归定义。
- 跨边界输入/输出自动暴露为节点组端口；节点组实例的 `inputs` 字面值会传递到内部目标节点。
- Studio 中可将节点组节点「展开节点组」还原为内部节点。

## 6. 自定义算法节点

### 6.1 自定义 Python 算子（Studio 可视化编辑 + 自动下发）

- Studio 工具栏「自定义算子」可新建、编辑、保存、删除 Python 算子定义，并「插入到画布」生成
  `python.custom_op` 节点。
- 定义保存在控制面（`GET/POST /v1/custom-operators`、`DELETE /v1/custom-operators/:id`）。
- 调试或部署时，控制面扫描 `python.*` 节点引用的算子名，将对应源码打包进 DAG 的
  `custom_operators`；Worker 在私有临时目录物化文件并自动配置 `operator_dir`，不依赖共享文件系统。
- 算子节点输入：
  - `frame`（可变多输入 Frame）
  - `operator`（Python 算子名）
  - `operator_dir`（可选；使用注册表算子时由控制面/运行时自动设置）
  - `params`（Json 参数对象，其中的键会合并进 Python `config`，如 `{"gain": 1.5}`）
  - `timeout_ms`

Python 算子示例：

```python
from framedag_sdk import FrameView, operator, with_image

@operator("my_threshold_py")
def my_threshold_py(frame: FrameView, config):
    import numpy as np
    gray = (frame.array.mean(axis=2)).astype(np.uint8)
    ann = dict(frame.annotations)
    ann["my_node"] = {"ok": True, "threshold": config.get("threshold")}
    return with_image(ann, gray, "GRAY8")
```

`with_image` 支持输出 BGR8 / RGB8 / GRAY8 `uint8` 图像到共享内存输出槽。Python 沙箱提供
超时、崩溃自动重启和只读输入视图；不要运行不受信任的代码。

### 6.2 C++ 类型化插件

所有 C++ 插件（平台内置 CV / Tracking / Python Proxy，以及外部 pack 构建的
ONNX Runtime / OpenVINO / TensorRT / LibTorch 插件）都使用同一份类型化 C ABI
与 C++ SDK（`sdk/cpp/include/framedag_sdk/framedag_operator.h`、`framedag_operator_cpp.h`、
`framedag_inference.h`；静态库 `libframedag_sdk.a`）：

- 描述符声明类型化输入/输出端口（含默认值、值约束、UI 元数据、可变端口标记）。
- `process(instance, inputs, input_count, outputs, output_count, ...)` 按端口顺序接收
  `FrameDAGValue` 数组并返回类型化输出。
- `configure` 接收当前字面值参数 JSON；输入参数由连线动态变化时，适配器在变化时重新配置。
- `sdk/cpp/include/framedag_sdk/framedag_operator_cpp.h` 提供 `TypedAdapter`、RAII 句柄和输出释放辅助。
- 低层 `FrameDAGFrameContext` 仅作为插件适配器内部便利结构保留，用于复用 Frame 处理代码；
  对外插件契约统一为类型化描述符与 `FrameDAGValue`。

## 7. Studio 节点编辑器

- 多输入/输出端口，按类型区分颜色和形状；支持可变输入端口多条连线。
- 未连接的参数端口在节点主体内显示内联控件（数字、下拉、开关、文本、JSON）；已连接时由
  上游驱动。
- 连线类型校验（同类型或 `Int -> Float`；可变 Frame 输出只能接可变 Frame 输入），
  拒绝重复写入非可变输入。
- 节点库按分类分组并搜索；节点位置保存在 `ui.positions`。
- 节点组创建/展开、自定义 Python 算子编辑与插入画布。
- 单帧调试可切换节点任一输出端口，查看预览图和摘要 JSON；输出端口可显示 FrameList、
  Frame、Mask、标量、Json 等摘要。

## 8. 验证

`tests/test_image_graph.cpp`（CTest `image_graph`）覆盖：

- 线性光曝光补偿、灰度权重、通道顺序、LUT、CLAHE、形态学、仿射变换
- resize 标注/Mask 变换、遮罩应用、旋转扩展画布
- 参数 socket、热更新、编译期类型/必填输入校验
- 图像节点与 `ort.yolo_detect` 等 C++ 插件混排并产生事件
- 单帧调试 per-port 摘要
- 自定义 Python 算子输出图像和 annotations
- 节点组展开、字面值传递与递归检测

其他套件覆盖多流/多输入、Python 自定义算子、控制面事件/部署/热更新等完整回归；SAM/VGGT/4DGS 作为外部扩展示例位于 [`framedag-example-packs`](https://github.com/framedag/framedag-example-packs)，不进入默认核心测试。
