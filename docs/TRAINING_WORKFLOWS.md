# 推理工作流与训练工作流（LibTorch 示例 pack）设计

本文档描述 FrameDAG 的训练/推理工作流设计，以及由外部示例 pack 提供的 LibTorch
训练器和 `torch.classifier` 推理插件实现方案。
服务仍处于开发阶段，只保留最新设计，不引入 DAG/插件格式的版本兼容层。

## 1. 目标

- 推理工作流：帧驱动 DAG，支持实时视频流部署和数据集批量推理/评估。
- 训练工作流：离线长任务 DAG，完成数据集、模型、损失、优化器、训练、评估、导出、注册。
- 两种工作流共享类型化节点模型、节点组、插件机制、模型注册表和 Studio。
- 平台核心提供通用训练任务编排与模型注册；LibTorch 参考实现位于
  `framedag-example-packs/packs/libtorch-training/native`，由 pack 构建并在 e2e 中加载验证。

## 2. 工作流模型

统一 `Workflow`：

| 字段 | 说明 |
| --- | --- |
| `id` / `name` / `description` | 工作流信息 |
| `kind` | `inference` 或 `training` |
| `nodes` / `edges` / `groups` | 类型化节点图 |

- `inference` 由视频流或数据集触发，走实时/批量推理执行器。
- `training` 由训练任务触发，节点是离线阶段，输出 `Dataset`、`ModelSpec`、`LossSpec`、
  `OptimizerSpec`、`TrainedModel`、`MetricsReport`、`ModelArtifact` 等资源。
- 训练工作流采用**阶段级 DAG**，不暴露逐张量自动求导图；训练循环由 LibTorch 训练节点内部执行。

训练工作流示例（平台默认生成的通用阶段名）：

```text
dataset.version → dataset.split → train.fit → train.evaluate
                                    │
model.classifier ─┐                 ├→ trained_model → model.register
train.cross_entropy ┤               └→ metrics
train.adamw ──────┘
```

## 3. 推理工作流

- 现有实时 DAG 继续使用 `Frame/Mask/标量/Json/Color/Transform2D` socket。
- 新增 LibTorch 推理节点：
  - `torch.classifier`：分类推理，输出分类 annotations 与事件。
  - 后续：`torch.detector`、`torch.segmenter`、`torch.module`、`torch.infer`。
- 支持两种模型产物：
  - **TorchScript**：`torch::jit::save` / `torch::jit::load`，跨语言通用。
  - **LibTorch 原生模型**：C++ `torch::nn::Module` 使用 `torch::save` / `torch::load`，
    由已注册架构 ID + 配置文件加载。C++ 训练器直接产出该格式。
- 模型注册表扩展 `runtime=libtorch`、`framework=libtorch`，
  `backendOptions` 记录架构、输入尺寸、任务和预处理参数。
- 推理节点的模型、标签、输入尺寸可从模型注册表自动补齐，也可用端口覆盖。

## 4. 训练工作流与 LibTorch 训练

### 4.1 数据集

- 数据集是不可变快照：标签列表 + 样本（图像路径/内容引用 + 标签）。
- 初始版本支持分类数据集（图像 + 标签），支持从上传图像创建；后续增加从事件/难例自动构建、
  检测/分割标注。
- 数据集保存在控制面数据目录与 SQLite，训练任务通过共享数据目录或后续 Trainer Worker 获取。

### 4.2 训练节点

- `dataset.split`：按配置比例/随机种子划分训练/验证集。
- `model.classifier`：声明模型架构配置（LibTorch 参考训练器实现 `small_cnn_classifier`；同时兼容旧 `torch.classifier` 名称）。
- `train.cross_entropy`：交叉熵损失。
- `train.adamw`：优化器配置。
- `train.fit`：训练核心阶段，执行 epoch/batch 循环、反向传播、优化器更新、
  验证指标计算，输出模型与指标，并保存到作业目录。
- `train.evaluate`：在验证/测试集上评估模型，输出准确率/loss。
- `model.register`：由控制面把训练产物写入模型注册表。

### 4.3 训练任务生命周期

```text
queued → running → succeeded
               └→ failed / cancelled
```

- 每个训练任务对应独立作业目录：
  `<dataDir>/training_jobs/<job_id>/{job.json,progress.json,metrics.json,log.txt,model.pt,model-manifest.json,result.json}`。
- 训练进程与实时推理 Worker 隔离，避免 CUDA/内存互相影响。当前版本由控制面启动独立
  `framedag_trainer` 进程执行；后续扩展远程 Trainer Worker 调度。
- 支持进度上报、日志/指标查询、取消；检查点和暂停/恢复作为后续增量。

## 5. LibTorch 示例 Pack 构建与验证

平台核心不再直接编译 LibTorch 库、训练器或推理插件；它们作为完整 native 示例位于独立仓库
[`framedag-example-packs`](https://github.com/framedag/framedag-example-packs) 的
`packs/libtorch-training`：

- `native/plugin/TorchModels.{h,cpp}`：LibTorch 原生分类模型训练、保存/加载、推理与
  TorchScript 入口，使用公共 C++ 接口，不暴露到插件 C ABI。
- `native/plugin/TorchPlugin.cpp`：通过 `<framedag_sdk/framedag_operator.h>` / `<framedag_sdk/framedag_operator_cpp.h>`
  注册 `torch.classifier` 类型化描述符，并导出可选 `framedag_plugin_capabilities`（声明
  `libtorch_cpu` / `libtorch_cuda` 能力）。
- `native/trainer/main.cpp`：独立训练器，读取作业目录 `job.json`，输出
  `progress.json` / `metrics.json` / `model.pt` / `model-manifest.json` / `result.json`。
- `native/CMakeLists.txt` + `scripts/build_native.sh`：基于平台 `FRAMEDAG_LIBTORCH_DIR`
  （或平台构建缓存 / `$HOME/Source/libtorch`）构建 `libframedag_plugin_torch.so`、
  `framedag_trainer` 与原生 GTest 测试。
- 平台集成：Worker 通过多个 `--plugin-dir` 同时加载平台插件目录与 pack 的
  `build/torch/plugins`；pack manifest 通过 `trainer` 声明
  `{runtime, framework, protocol:"framedag-trainer-v1", binary:"torch/bin/framedag_trainer"}`，
  控制面从 `FRAMEDAG_PACK_MANIFESTS` 解析训练器（`FRAMEDAG_TRAINER_BIN` 可覆盖，训练请求可用
  `trainerRuntime` 选择匹配的 runtime）；训练结果中的 `runtime/framework/model` 元数据由控制面自动注册。
- 端到端验证：
  - 原生 C++ 测试 `tests/native/test_libtorch_workflow.cpp`：合成分类数据集训练、loss/准确率断言、保存/加载权重与推理一致性（CPU/CUDA）；
  - 平台级 e2e `tests/test_libtorch_e2e.py`：通过控制面/训练器/Worker 完成“数据集 → 训练任务 → 模型注册 → 推理部署 → 事件”；
  - Playwright UI 实测脚本 `tests/playwright/training_gpu_e2e.js` 与截图/报告证据位于该 pack 的 `docs/e2e/training-gpu/`。
- 通过 pack 工具构建并运行 e2e：
  ```bash
  python3 tools/framedag_pack.py e2e example.libtorch-training \
    --platform-root ../framedag-platform --build-dir ../framedag-platform/build
  ```

## 6. API 与 Studio

- 数据集：`GET/POST /v1/datasets`、`GET/DELETE /v1/datasets/:id`。
- 训练任务：`POST/GET /v1/training-jobs`、`GET /v1/training-jobs/:id`、
  `POST /v1/training-jobs/:id/cancel`，详情包含状态、进度、指标、日志、模型 ID。
- 训练任务输入包含训练工作流 DAG 或默认分类训练配置；控制面负责写作业目录并启动训练进程。
- Studio 新增「训练」页面：数据集创建/浏览、训练任务提交与状态/指标展示、取消任务；
  训练完成后的模型自动进入模型库，可被 `torch.classifier` 推理节点使用。

## 7. 当前实现状态

已实现并真实跑通：

- 训练任务编排与模型注册：控制面从 pack manifest 声明或 `FRAMEDAG_TRAINER_BIN` 解析外部训练器，
  汇总通用训练结果中的模型元数据（runtime/framework/labels/device）并注册。
- LibTorch 参考实现（`small_cnn_classifier` 训练/加载/推理 + `torch.classifier` 插件 +
  独立 `framedag_trainer`）位于 `framedag-example-packs/packs/libtorch-training/native`。
- 数据集 API（分类图像 + 标签，上传 base64 图像落盘到数据目录）；
- 训练任务 API：创建、查询、日志、取消，控制面按单任务进程调度并在成功后自动注册模型；
- `torch.classifier` 推理节点在 libtorch-training pack 中实现（C++ 类型化插件，支持原生 LibTorch 分类模型和 TorchScript 加载入口）；
- 控制面按 pack manifest `modelBinding` 声明自动注入模型元数据（模型路径、架构、输入尺寸、标签、类别数、设备等），不再按 `torch.` 前缀写死；
- Studio「模型训练」页面：数据集创建与列表、训练任务提交/进度/指标查看、取消任务，支持训练设备 `auto/cuda/cpu` 选择；
- 算法开发统一信息架构与核心研发闭环设计见 [`ALGORITHM_DEV_LOOP.md`](./ALGORITHM_DEV_LOOP.md)；
- 端到端测试已移至 `framedag-example-packs` 的 `packs/libtorch-training`（`tests/test_libtorch_e2e.py` 等），在有 GPU 的环境下自动覆盖 CUDA 训练与 CUDA 推理路径；无 GPU 时自动回退 CPU。

后续增量（规划中）：完整训练节点编辑模式、检测/分割训练、事件/难例自动构建数据集、
数据增强节点、检查点暂停/恢复、远程 Trainer Worker 调度、ONNX 导出与多 GPU 训练。

## 8. 分期

1. 数据集/训练任务存储与 API、外部训练器进程协议与模型自动注册。
2. 控制面模型元数据注入、通用 worker 插件加载/benchmark ABI 与部署链路。
3. 参考实现（LibTorch 训练器与 `torch.classifier` 插件）作为示例 pack 从零实现与 e2e 验证。
4. Studio 训练页面与端到端验证。
5. 后续：检测/分割训练、数据增强、事件/难例数据集导入、远程 Trainer 调度、
   检查点暂停恢复、TorchScript/ONNX 导出。
