# FrameDAG Plugin SDK

FrameDAG 平台核心只提供稳定的插件协议与 SDK，不内置任何推理/训练框架。第三方算法以两种方式扩展：

| SDK | 位置 | 适用场景 |
| --- | --- | --- |
| C++ SDK | `sdk/cpp/` | 高性能 native `.so` 算子插件、推理/训练后端；通过 Worker `--plugin-dir` 加载 |
| Python SDK | `sdk/python/` (`framedag_sdk`) | 通过 `python.custom_op` / `python.sandbox_op` 在隔离沙箱中运行的 Python 算法 |

## C++ SDK

公共 C ABI 与辅助头文件：

- `sdk/cpp/include/framedag_sdk/framedag_operator.h` — 稳定 C ABI：`FrameDAGNodeDescriptor`、
  `FrameDAGValue`、`FrameDAGRegisterOperatorsFn`，以及可选导出：
  - `framedag_plugin_capabilities()`：返回 JSON 字符串描述 runtime backend 能力
  - `framedag_benchmark_model()`：实现模型 benchmark（`POST /v1/models/:id/benchmark`）。平台按 capabilities 的 `provider` 与模型 `runtime` 路由到对应插件；请求 JSON 包含 `model_path`、`runtime`、`framework`、`device`、`precision`、`labels`、`backend`、`backend_options`、`input_width`、`input_height`、`warmup_runs`、`benchmark_runs`，响应包含 `fps`、`p50Ms`/`p95Ms`/`p99Ms`、`runs`、`resolvedBackend` 与输入/输出张量元数据。
- `sdk/cpp/include/framedag_sdk/framedag_operator_cpp.h` — C++ 类型化适配器
  (`FRAMEDAG_TYPED_WRAPPER`、`FRAMEDAG_PORT_*`、`OperatorInstance`)。
- `sdk/cpp/include/framedag_sdk/framedag_inference.h` + `sdk/cpp/src/framedag_inference.cpp` — 可选推理公共工具（Letterbox NCHW、
  YOLO decode/NMS、top-1 分类、annotations 解析、backend options 与
  `inference_runs` provenance）。
- 平台 CMake 构建静态库 `framedag_sdk`（`build/sdk/cpp/libframedag_sdk.a`），
  pack 的 `native/CMakeLists.txt` 通过 `FRAMEDAG_PLATFORM_ROOT` 与
  `FRAMEDAG_PLATFORM_BUILD_DIR` 链接该 SDK，无需复制公共实现代码。

最小插件结构：

```cpp
#include <framedag_sdk/framedag_operator.h>
#include <framedag_sdk/framedag_operator_cpp.h>
#include <framedag_sdk/framedag_inference.h>

// Create/Configure/Process/Destroy callbacks ...
FRAMEDAG_TYPED_WRAPPER(my_op, create, configure, process, destroy)

static const FrameDAGNodePort kIn[] = {
    FRAMEDAG_PORT_FRAME_IN("frame", "Frame"),
    FRAMEDAG_PORT_PARAM("threshold", "Float", "Threshold", "0.5", "{}", "{}"),
};
static const FrameDAGNodePort kOut[] = {FRAMEDAG_PORT_FRAME_OUT("frame", "Frame")};

static const FrameDAGNodeDescriptor kOps[] = {
    {"my.operator", "My Operator", "custom", "cpp", "Example", "none",
     kIn, std::size(kIn), kOut, std::size(kOut),
     my_opTypedCreate, my_opTypedConfigure, my_opTypedConfigure,
     my_opTypedProcess, my_opTypedDestroy, my_opTypedRelease},
};

extern "C" FRAMEDAG_PLUGIN_EXPORT const FrameDAGNodeDescriptor*
framedag_register_operators(size_t* out_count) {
    if (out_count) *out_count = std::size(kOps);
    return kOps;
}
```

构建产物命名为 `libframedag_plugin_<name>.so`，Worker 启动时传入一个或多个
`--plugin-dir`（或 `FRAMEDAG_PLUGIN_DIRS`）即可加载。

## Python SDK

`sdk/python/framedag_sdk` 提供 Python 算子 SDK（`python_sandbox/framedag_sandbox`
仅保留沙箱宿主/运行时 `host.py`，不再混放 SDK）：

```python
from framedag_sdk import FrameView, operator, with_image, emit_event

@operator("my_python_op")
def my_operator(frame: FrameView, config: dict):
    image = frame.array
    annotations = dict(frame.annotations)
    annotations["my_result"] = {"ok": True}
    return with_image(annotations, image, "BGR8")
```

SDK 提供 `FrameView` / `InputView` / `AudioView`、`@operator` 注册、
`with_image` 输出图像、`emit_event` / `make_event` 构建 Event v1，以及
`list_operators` / `get_operator` 查询。打包配置见
`sdk/python/pyproject.toml`（包名 `framedag-sdk`）；沙箱宿主包配置仍为
`python_sandbox/pyproject.toml`（`framedag-sandbox`）。

## 示例 pack

完整从零实现见 `framedag-example-packs`：

- `packs/onnx-inference/native`（ONNX Runtime）
- `packs/openvino-inference/native`（OpenVINO）
- `packs/tensorrt-inference/native`（TensorRT）
- `packs/libtorch-training/native`（LibTorch `torch.classifier` 插件 + `framedag_trainer`）
- `packs/sam`、`packs/vggt`、`packs/fourdgs`（Python SDK 示例）
