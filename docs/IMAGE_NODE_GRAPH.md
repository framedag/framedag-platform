# 类型化图像节点图与自定义算法节点

FrameDAG 的 DAG 现已支持 **类型化 socket + 参数 socket + 按需求值** 的图像处理节点图，
同时保留现有 C++/Python 推理插件作为 `Frame -> Frame` 节点直接混排。当前服务尚未发布，
图格式不区分 schema 1.0/2.0，也不做旧版本迁移；同一份 DAG 同时支持内置图像节点和旧式
`config` 算子节点。

## 1. 数据模型

| Socket 类型 | 说明 |
| --- | --- |
| `Frame` | 不可变图像帧：像素缓冲、像素格式、空间坐标、annotations（检测框/测量等） |
| `Mask` | 单通道 8 位覆盖度 `0..255`，绑定到参考 Frame 的空间 |
| `Float` / `Int` / `Bool` | 标量参数，可作为字面值或由上游节点驱动 |
| `String` / `Enum` | 文本/枚举参数 |
| `Color` | `#RRGGBB` 或 `{r,g,b,a}` 颜色 |
| `Transform2D` | 几何节点输出的二维仿射变换（源像素坐标 -> 目标像素坐标） |

- 参数输入未连接时直接填写字面值；连接后由上游输出驱动，禁止同一端口既有边又有字面值。
- 节点不可原地修改输入 Frame；扇出分支共享不可变输出，几何节点创建新的空间。
- `image.resize/rotate/crop/flip` 同步变换平台 annotations 中已知坐标字段（`detections`、
  `segmentations`、`ocr` 的 `bbox`，以及 `zones/keypoints` 的点），并可选接收/输出对齐的
  `Mask`。Mask 与 Frame 空间不一致会明确报错，不静默缩放。

## 2. 内置节点

### 色彩/曝光
- `image.exposure`：线性光 EV 曝光补偿，sRGB 解码 -> 乘以 `2^ev` -> 编码。
- `image.grayscale`：Rec.601（默认）/ Rec.709 / 平均权重灰度。
- `image.channel_extract`：按像素格式语义提取 R/G/B/灰度通道。
- `image.convert`：BGR8 / RGB8 / GRAY8 显式转换。

### 几何
- `image.resize`：`stretch` / `fit` / `fill`，支持 nearest/linear/area/cubic/lanczos。
- `image.rotate`：角度（逆时针为正）、扩展画布、constant/replicate/reflect 边界。
- `image.crop`、`image.flip`。
- 以上节点输出 `transform` 端口，并可按 Fan-out 复用输出。

### 遮罩
- 生成：`mask.rect`、`mask.ellipse`、`mask.polygon`、`mask.threshold`。
- 运算：`mask.invert`、`mask.combine`（and/or/xor/difference）、`mask.feather`。
- 应用：`mask.apply`（Mask 外替换为指定颜色）、`mask.composite`（fg/bg 线性光合成）。

### 滤波
- `image.gaussian_blur`、`image.threshold`。

### 参数/值
- `value.number`、`value.int`、`value.bool`、`value.color`、`value.math`、`value.compare`、
  `value.switch`、`image.size`。

## 3. DAG 格式示例

```json
{
  "id": "preprocess-demo",
  "name": "曝光+遮罩+灰度",
  "nodes": [
    { "id": "src", "type": "source.test_pattern", "config": {} },
    { "id": "roi", "type": "mask.rect",
      "inputs": { "x": 80, "y": 60, "width": 400, "height": 300 } },
    { "id": "exp", "type": "image.exposure", "inputs": { "ev": 0.7 } },
    { "id": "masked", "type": "mask.apply", "inputs": { "fill": "#000000" } },
    { "id": "gray", "type": "image.grayscale", "inputs": { "weights": "rec601" } },
    { "id": "out", "type": "sink.whip_preview", "config": {} }
  ],
  "edges": [
    { "from": "src:frame", "to": "roi:reference" },
    { "from": "src:frame", "to": "exp:frame" },
    { "from": "exp:frame", "to": "masked:frame" },
    { "from": "roi:mask", "to": "masked:mask" },
    { "from": "masked:frame", "to": "gray:frame" },
    { "from": "gray:frame", "to": "out:frame" }
  ]
}
```

节点参数也可以由参数节点连接：

```json
{ "id": "ev", "type": "value.number", "inputs": { "value": 0.7 } }
```

```json
{ "from": "ev:value", "to": "exp:ev" }
```

## 4. 执行语义

- 部署/初始化时编译：校验端口、类型、必填输入、重复入边、环和字面值约束。
- 运行时以 `sink.*` 为根（无 sink 时以叶子节点为根）按需求值；未连接分支不执行。
- 每个节点每帧最多执行一次并记忆化，扇出共享同一份输出。
- 参数节点可被多条参数线共享；支持用 `PATCH /v1/deployments/:id/nodes/:nodeId` 热更新
  未连接的字面值输入（已连接输入拒绝热更新）。
- 节点错误导致当前帧失败，调试接口返回节点级错误和 per-port 输出摘要。
- 单帧调试对每个输出端口返回预览 JPEG 和 JSON 摘要（`Frame`/`Mask`/标量/Transform）。
- 旧 C++ 插件（如 `ort.yolo_detect`、`cv.preprocess`、`track.bytetrack`、`python.sandbox_op`）
  在包含图像节点的图中自动包装为 `Frame -> Frame` 节点，可放在图像预处理节点之后。

## 5. 自定义算法节点

### 5.1 Python 自定义算子（当前可用）

Python 沙箱注册了 `python.custom_op`：

- `operator`：`@operator("name")` 注册的算子名。
- `operator_dir`：自定义算子 `.py` 目录，沙箱按需动态加载。
- 参数可写在节点 `config` 中，算子函数的第二参数接收完整 config。
- 算子返回 annotations dict；要输出处理后的图像/遮罩，可使用 `with_image`：

```python
from framedag_sandbox.sdk import FrameView, operator, with_image

@operator("my_threshold_py")
def my_threshold_py(frame: FrameView, config):
    import numpy as np
    gray = ...  # HxW uint8
    ann = dict(frame.annotations)
    ann["my_node"] = {"ok": True}
    return with_image(ann, gray, "GRAY8")
```

节点配置示例：

```json
{
  "id": "custom",
  "type": "python.custom_op",
  "config": {
    "operator": "my_threshold_py",
    "operator_dir": "/path/to/custom_operators",
    "timeout_ms": 5000,
    "threshold": 128
  }
}
```

仓库示例位于 `python_sandbox/custom_operators/custom_example_py.py`（通道增益 + `with_image`
输出 BGR8 图像）。输出图像通过新增的共享内存输出槽回传，支持 BGR8 / RGB8 / GRAY8。
Python 沙箱提供超时、崩溃自动重启和只读输入视图；它不是多租户强安全边界，不要运行不受信任
的代码。

### 5.2 节点组 / 代码包 / C++ ABI v2

节点组（复合节点）、自定义节点包注册表、Studio 内代码编辑/发布、C++ 算子 ABI v2
属于后续阶段；当前自定义算法节点可直接通过 Python 算子目录 + `python.custom_op` 使用。
C++ 自定义算法可继续通过现有插件 ABI（`framedag_register_operators` + `cv.*` 风格
`Frame` 算子）构建，并与图像节点混排。

## 6. Studio 节点编辑器

`PipelineStudioPage` 已升级为类型化节点编辑器：

- 节点按描述符展示多个输入/输出端口，端口颜色/形状按类型区分（Frame/Mask/标量/颜色等）。
- 未连接的参数端口在节点主体内显示内联控件（数字、滑块步进、下拉、开关、文本/JSON）；
  连接后控件隐藏并由上游驱动。
- 连线时校验类型兼容（仅允许相同类型或 `Int -> Float` 安全拓宽），拒绝重复写入同一输入端口。
- 节点位置保存在 DAG 的 `ui.positions` 中。
- 节点库按分类分组并支持搜索；`image.color` / `image.geometry` / `image.mask` /
  `image.filter` / `image.custom` / `value` 等分类直接展示。
- 单帧调试面板可切换节点的任意输出端口，查看预览图像和摘要 JSON。
- 旧式算子保留 config 表单与原始 JSON 编辑；新式图像节点使用 `inputs` 字面值 JSON。

## 7. 验证

- `tests/test_image_graph.cpp`（CTest `image_graph`）覆盖：
  - 线性光曝光补偿与 0 EV 恒等
  - 灰度权重、BGR/RGB 通道顺序提取
  - resize 标签/检测框坐标变换与 Mask 对齐
  - 矩形遮罩应用
  - 旋转扩展画布
  - 参数 socket 覆盖默认字面值、热更新
  - 类型不匹配 / 缺少必填输入编译报错
  - 图像节点与旧版 `ort.yolo_detect` 插件混排
  - 单帧调试 per-port 摘要输出
  - 自定义 Python 算子输出处理后的图像并回传 annotations
