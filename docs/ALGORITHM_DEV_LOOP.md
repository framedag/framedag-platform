# 核心算法研发闭环设计

> 状态：设计稿（Draft）  
> 适用范围：FrameDAG Studio 算法开发信息架构与研发主链路  
> 关联文档：[`TRAINING_WORKFLOWS.md`](./TRAINING_WORKFLOWS.md)、[`PLUGIN_SDK.md`](./PLUGIN_SDK.md)、[`EVENTS.md`](./EVENTS.md)、[`INFERENCE_BACKENDS.md`](./INFERENCE_BACKENDS.md)

## 1. 背景与目标

### 1.1 现状

当前 Studio 已有两条独立能力链路：

- **模型训练**（原“训练工作流”）：图像分类数据集上传、分类训练任务、进度/指标/日志、取消任务、模型自动注册。
- **推理编排**（原“流程编排”）：类型化算子 DAG 编辑、单帧调试、流水线保存、部署运行。
- **运行与资产**：实时监控、告警与难例、媒体库、三维重建、模型库。

这些能力可以跑通“分类数据集 → 小型 CNN 训练 → 模型注册 → `torch.classifier` 推理 → 部署 → 事件”的最小演示闭环，但距离日常算法开发还有明显断层：

1. 数据集没有不可变版本、没有难例/事件回流、没有检测/分割标注能力。
2. 训练侧只有 `small_cnn_classifier`，缺少实验管理、评估门禁、checkpoint、导出等。
3. 推理编排只能单帧调试，不能对数据集做离线批量回放与指标评估。
4. 模型库只有扁平模型记录，缺少模型家族、版本、血缘、阶段（候选/已验证/生产）和回滚。
5. 部署、事件、难例与训练数据之间没有结构化关联，难例回流只能靠人工导出/拷贝。

### 1.2 设计目标

建立一个**可重复、可评估、可追溯、可回流**的核心研发闭环：

```text
数据准备 → 训练实验 → 模型评估与准入 → 推理编排与离线回放 → 部署观测 → 难例回流 → 下一轮数据版本
```

具体要求：

- **信息架构统一**：算法开发主链路固定为「模型训练 → 模型库 → 推理编排」，运行与资产侧负责观测和回流。
- **数据可复现**：训练、评估、部署都引用不可变版本快照，而不是随时间漂移的“当前数据”。
- **评估前置**：模型和推理流水线在进入生产部署前，都能用数据集版本做离线评估并产出可比较指标。
- **框架解耦**：训练器、推理算子、评估器继续通过 pack 插件/外部进程协议接入，平台核心不链接 ONNX Runtime、OpenVINO、TensorRT、LibTorch 等框架。
- **闭环可回流**：线上事件/难例可一键进入数据集草稿，经过标注与冻结后触发下一轮训练和对比。
- **兼容演进**：保留现有 REST API、训练器进程协议、Worker 插件 ABI 和已有数据记录，分阶段扩展。

### 1.3 非目标

- 不做逐张量自动求导图编辑器；训练仍采用阶段级工作流或配置驱动。
- 不在平台核心内实现各框架的训练/推理算法。
- 首期不做完整标注平台（多边形/关键点/时序标注等），先支持标签与标准格式导入。
- 不追求替代完整 MLOps 平台（多租户、模型市场、在线 A/B 实验平台等按需后置）。

---

## 2. 信息架构与统一命名

### 2.1 导航分组

| 分组 | 页面 | 职责 |
| --- | --- | --- |
| 工作区 | 概览 / 设备管理 / 视频流管理 / 策略列表 | 设备、视频流与生效策略等运行上下文 |
| **算法开发** | **模型训练**（Model Training） | 数据集版本、训练实验/任务、评估任务 |
|  | **模型库**（Model Library） | 模型家族与版本、评估报告、阶段准入、导出与部署入口 |
|  | **推理编排**（Inference Orchestration） | 推理 DAG 编排、单帧调试、数据集回放评估、版本保存与部署 |
| 运行与资产 | 实时监控 / 告警与难例 / 媒体库 / 三维重建 | 线上观测、难例回流、录制资产与 3D 结果查看 |
| 系统 | 系统设置 | Worker、API Key、审计日志、指标等 |

### 2.2 命名约定

| 概念 | 英文 | 中文 | 说明 |
| --- | --- | --- | --- |
| 数据集 | Dataset | 数据集 | 逻辑容器，可包含多个版本 |
| 数据集版本 | Dataset Version | 数据集版本 | 不可变快照，训练/评估只能引用版本 |
| 训练实验 | Training Experiment | 训练实验 | 逻辑实验，包含一次或多次训练运行与对比 |
| 训练任务 | Training Job / Run | 训练任务 | 一次实际训练进程，绑定配置、数据集版本和产物 |
| 评估任务 | Evaluation Run | 评估任务 | 针对模型版本或推理流水线版本的离线评估 |
| 模型家族 | Model / Model Family | 模型 | 逻辑模型，可包含多个版本 |
| 模型版本 | Model Version | 模型版本 | 一个可部署的权重/产物及其配置与血缘 |
| 推理流水线 | Inference Pipeline | 推理编排 / 推理流水线 | DAG 定义；发布时形成不可变 Pipeline Version |
| 推理流水线版本 | Pipeline Version | 流水线版本 | 固定节点、边与模型版本绑定的快照 |
| 部署实例 | Deployment | 部署实例 | 引用流水线版本、视频流、策略的运行实例 |

### 2.3 页面间动线

所有页面都应提供明确的“上一步/下一步”入口，不能出现死胡同：

- 模型训练：数据集 → 提交训练 → 训练成功卡片提供「查看模型版本」「运行评估」「在推理编排中使用」。
- 模型库：模型版本详情提供「评估」「设为生产」「回滚」「创建推理流水线」。
- 推理编排：部署成功后提供「打开实时监控」；单帧/回放失败样本提供「加入难例/数据集草稿」。
- 实时监控/告警与难例：事件详情展示来源流水线版本、模型版本、节点；提供「加入数据集草稿」。
- 概览：KPI 与快捷入口展示「模型训练 → 模型库 → 推理编排」闭环状态。

---

## 3. 核心研发闭环

```text
                    ┌──────────────────────────────────────────────┐
                    │ 数据来源                                      │
                    │ 上传图片 / 视频流抽帧 / 事件快照 / 难例样本      │
                    │ 标注 / 标签编辑 / 去重过滤                      │
                    └──────────────────────┬───────────────────────┘
                                           ▼
                        ┌──────────────────────────────┐
                        │ 数据集草稿（可编辑、可追加）      │
                        └──────────────┬───────────────┘
                                       │ freeze（计算 hash / split）
                                       ▼
                        ┌──────────────────────────────┐
                        │ 数据集版本（不可变）            │
                        └──────┬────────────────┬──────┘
                               │                │
                               ▼                │
                  ┌─────────────────────┐       │
                  │ 训练实验 / 训练任务   │       │
                  │ Pack Trainer 进程    │       │
                  └──────────┬──────────┘       │
                             │ 产出权重/指标/日志   │
                             ▼                    │
                  ┌─────────────────────┐       │
                  │ 模型版本 Candidate   │◄──────┘
                  └──────────┬──────────┘
                             │ 运行评估任务（测试/验证集）
                             ▼
                  ┌─────────────────────┐       不通过：回到训练/配置
                  │ 评估报告 + 准入判断   │──────────────────────┐
                  └──────────┬──────────┘                      │
                             │ 通过 → Validated                   │
                             ▼                                    │
                  ┌─────────────────────┐                         │
                  │ 推理编排（绑定版本）  │◄────────────────────────┘
                  │ 单帧调试 / 数据集回放 │
                  └──────────┬──────────┘
                             │ 通过 → 保存 Pipeline Version
                             ▼
                  ┌─────────────────────┐
                  │ 部署实例 + 实时监控   │
                  └──────────┬──────────┘
                             │ 发现误检/漏检/低置信/漂移
                             ▼
                  ┌─────────────────────┐
                  │ 告警与难例 / 事件回流  │
                  └──────────┬──────────┘
                             │ 标注并加入数据集草稿
                             └──────────────► 回到下一轮数据版本
```

### 3.1 各阶段职责与产物

| 阶段 | 输入 | 核心动作 | 输出/产物 | 对应页面 |
| --- | --- | --- | --- | --- |
| 数据准备 | 上传、事件、难例、流抽帧 | 追加/去重/标注/切分/冻结 | Dataset Version（manifest、样本、标签、split） | 模型训练、告警与难例 |
| 训练 | Dataset Version、配置、训练器 | 排队、启动 pack trainer、进度/日志/checkpoint | Training Job、Model Artifact、Model Version(candidate) | 模型训练 |
| 模型评估 | Model Version、Dataset Version | 离线推理/指标计算/报告 | Evaluation Run、指标、逐样本结果、准入结论 | 模型训练、模型库 |
| 推理编排 | 模型版本、算子、参数 | 组装 DAG、单帧调试、批量回放评估 | Pipeline Draft、Pipeline Version、评估报告 | 推理编排 |
| 部署观测 | Pipeline Version、Stream、Policy | 部署、实时监控、事件产生 | Deployment、运行指标、Event v1 | 推理编排、实时监控 |
| 难例回流 | 事件/回放失败样本 | 筛选、标注、去重、加入草稿 | Dataset Draft 增量 → 新 Dataset Version | 告警与难例、推理编排 |

---

## 4. 领域模型设计

### 4.1 数据集与版本

```text
Dataset (逻辑容器)
  └── DatasetVersion (不可变快照)
        ├── schema: classification | detection | segmentation | custom
        ├── labels / classes
        ├── split: train / val / test
        ├── samples[]: DatasetSample
        └── manifestHash
```

**Dataset**

- `id` / `name` / `description`
- `task`: 兼容现有字段，新增 `taskType`（classification / detection / segmentation / custom）
- `latestVersionId`
- `createdBy` / `createdAt` / `updatedAt`

**DatasetVersion**

- `id`、`datasetId`、`version`（递增序号或 `v1`/`v2`）
- `status`: `draft | frozen | archived`
- `taskType`、`labels`、`classes`
- `splitPolicy`: 比例、随机种子或显式 split
- `sampleCount`、每个 split 的样本数
- `source`: `upload | events | hard_examples | mixed | import`
- `manifestPath`、`manifestSha256`
- `frozenAt`、`createdBy`

**DatasetSample**

- `id`、`datasetVersionId`
- `mediaRef`：内容寻址存储路径或 blob hash（图片/帧）
- `label`（分类）或 `annotations`（检测框/分割掩码/自定义 JSON）
- `split`: `train | val | test`
- `sourceEventId` / `sourceHardExampleId` / `sourceDeploymentId`（可选，用于血缘）
- `width`、`height`、`sha256`、`createdAt`

规则：

- `draft` 版本可追加样本、修改标注与切分；`frozen` 版本不可修改，只能复制为新草稿。
- 同一数据集内按图片 `sha256` 去重；跨版本允许重复但记录来源。
- 训练/评估只接受 `frozen` 版本 id，接口层不直接引用 `Dataset` 最新版。

### 4.2 训练实验与训练任务

为避免一次性重构，保留现有 `TrainingJob` 作为“一次训练运行”，在其上增加实验分组字段：

**TrainingExperiment（新增，可轻量实现）**

- `id`、`name`、`description`、`taskType`
- `datasetId`（同一个实验内通常迭代多个数据集版本）
- `tags`、`createdBy`、`createdAt`

**TrainingJob（扩展现有结构）**

- 现有：`id`、`name`、`status`、`datasetId`、`config`、`progress`、`metrics`、`error`、`modelId`、`outputDir`、`logs`
- 新增：`experimentId`、`datasetVersionId`、`taskType`、`trainerRuntime`、`baseModelVersionId`（可选，微调/迁移学习）
- 新增：`artifacts`（checkpoint 列表、最终模型、日志、配置快照）
- 新增：`resolvedConfig`（提交时冻结的完整配置与 pack/训练器版本）
- 状态：`queued | running | succeeded | failed | cancelled`

执行约束：

- 训练任务由控制面写入 `job.json`（包含 dataset version manifest 路径、taskType、config、seed、outputDir），通过 pack manifest 声明的 `trainer` 启动独立 trainer 进程。
- 保留“单控制面默认单并发训练”的安全策略，但协议/队列支持配置并发上限；后续可扩展远程 Trainer Worker。
- 训练器输出标准 `progress.json`、`metrics.json`、`result.json`，控制面据此注册 Model Version 并将 Task 状态置为 `succeeded`；失败时保留错误和部分日志。

### 4.3 模型家族与模型版本

现有 `models` 表是扁平模型记录；建议向后兼容地将其视为“模型版本”，并新增逻辑模型家族：

**Model（模型家族）**

- `id` / `modelKey` / `name`
- `taskType`
- `description`、`tags`
- `latestVersionId`、`productionVersionId`

**ModelVersion**

- 现有模型字段：`id`、`name`、`version`、`task`、`framework`、`runtime`、`device`、`precision`、`sha256`、`sizeBytes`、`inputShapes`、`outputShapes`、`labels`、`backendOptions`、`filePath`
- 新增：`modelId`（家族）、`versionSeq`、`stage`: `candidate | validated | production | archived`
- 新增血缘：`trainingJobId`、`datasetVersionId`、`parentModelVersionId`
- 新增汇总：`latestEvaluationId`、`metricsSummary`、`evalStatus`
- 新增产物：`format`（native / torchscript / onnx / openvino / tensorrt 等）、`exportSourceId`
- 新增合规标记：`license`、`researchOnly`、`gate`（延续研究/非商业模型门禁，不因版本化弱化）

模型阶段状态机：

```text
candidate ──评估通过/人工确认──> validated ──设为生产──> production
    │                               │                     │
    └──────────归档─────────────────┴──────rollback───────┘
                                archived
```

规则：

- 同一 `modelKey` 下版本号唯一；默认新版本为 `candidate`。
- 推理编排节点可以显式绑定 `modelVersionId`；未显式绑定时默认使用对应 `productionVersionId`，并在节点上显示所用版本。
- 设为 `production` 支持回滚到历史 `validated/production` 版本；所有状态变更加审计日志。

### 4.4 评估任务

**EvaluationRun**

- `id`、`name`
- `targetType`: `model_version | pipeline_version`
- `targetId`：模型版本 id 或流水线版本 id
- `datasetVersionId`、`split`: `val | test`
- `status`: `queued | running | succeeded | failed | cancelled`
- `metrics`: 任务相关指标汇总
- `perClass`: 分类/检测逐类指标
- `confusionMatrix`（分类）
- `sampleResults[]`: 逐样本预测摘要（或分页文件引用）
- `compareToId`（可选对比基线）
- `workerId` / `trainerRuntime`（决定执行环境）
- `progress`、`error`、`createdAt`、`startedAt`、`finishedAt`

**标准指标**

- 分类：accuracy、precision/recall/F1（macro/micro）、混淆矩阵、top-k（可选）。
- 检测：mAP@0.5、mAP@0.5:0.95、每类 AP、Precision/Recall、IoU 匹配结果。
- 分割：mIoU、pixel accuracy、每类 IoU/Dice。
- 推理流水线：端到端 latency P50/P95、吞吐、每个节点耗时、事件触发率、失败样本列表。
- 自定义任务：由 evaluator 插件返回 `metrics` JSON，核心负责存储、展示与对比。

**执行方式**

- 模型版本评估：控制面创建评估作业目录，通过 pack 的 evaluator/trainer 协议在独立进程或 Worker 中运行；输出标准 `result.json` 与逐样本结果。
- 流水线版本评估：由控制面对 Worker 下发离线批量回放任务（复用现有 DAG 执行器与算子插件），输入为数据集版本的样本列表，输出标准化 annotations/predictions；控制面或评估包计算指标。
- 离线评估与线上推理部署隔离限流，避免抢占 GPU；可配置“评估优先使用 CPU / 指定 Worker / 允许占用 GPU”。

### 4.5 推理流水线与版本

保留现有 `Pipeline` 集合，增加不可变版本：

**PipelineVersion**

- `id`、`pipelineId`、`version`
- `dag`: nodes/edges/groups 与节点参数快照
- `modelBindings`: `{nodeId → modelVersionId}`（部署/导出时强制解析为具体版本）
- `notes`、`createdBy`、`createdAt`
- `validation`: 最近一次单帧/回放/评估摘要
- `status`: `draft | published | archived`

规则：

- 编辑器中的工作是 draft；保存版本产生不可变快照。
- 部署实例必须引用已发布 Pipeline Version，不能只引用可变 Pipeline Draft。
- 流水线节点绑定 `candidate` 模型时显示警告，部署生产策略时可配置“仅允许 production/validated 模型”。

### 4.6 难例与回流

扩展现有事件/难例记录，不新建平行体系：

- 事件/难例保留现有字段，增加 `deploymentId`、`pipelineVersionId`、`modelVersionId`、`operatorType`、`nodeId`。
- 难例增加 `datasetDraftId`、`annotationStatus`、`suggestedLabel`、`acceptedLabel`、`convertedAt`。
- 新增操作：
  - 单条/批量事件加入指定数据集草稿；
  - 从事件详情跳到对应流水线版本与评估报告；
  - 难例列表内快审（接受/修改标签/丢弃），进入数据集草稿后仍可继续标注。
- 回流来源包括：线上事件、难例采样、离线回放失败样本、单帧调试异常样本。

---

## 5. Studio 页面交互设计

### 5.1 模型训练（Model Training）

目标：从“数据”到“可评估模型”的工作台，不再只是数据集列表 + 固定表单。

**页面结构**

1. PageHeader
   - 标题：模型训练
   - 描述：从数据集到模型注册：准备数据、执行训练，并将模型发布到模型库
   - 主按钮：「新建训练实验」；次按钮：「新建数据集」
2. Tabs（或三段式内容）
   - **数据集**：数据集列表 + 版本摘要；支持查看版本历史、追加样本、从难例导入、冻结版本。
   - **训练实验**：按实验分组展示训练任务/运行、数据集版本、状态、指标摘要、关联模型版本。
   - **评估记录**：模型/流水线评估任务列表与状态，链接到模型库/推理编排报告。
3. 新建训练实验向导
   - 步骤 1：选择任务类型与数据集版本（只显示 frozen 版本）。
   - 步骤 2：从已加载 trainer pack 的 `configSchema` 渲染模型架构/超参表单；保留当前 `small_cnn_classifier` 默认配置。
   - 步骤 3：选择训练设备/运行时（auto/cpu/cuda，根据 pack 能力显示）。
   - 步骤 4：确认配置与提交，展示预计输入与数据规模。
4. 训练任务详情抽屉
   - 状态、进度、实时指标曲线、日志（可滚动）、配置快照、数据集版本来源。
   - 成功后：显示模型版本卡片 + 「查看模型版本」「运行评估」「在推理编排中使用」。
   - 失败后：错误原因、日志、重试（复制配置为新任务）。

**数据集详情**

- 样本网格/列表、标签分布、split 数量、来源（上传/事件/难例）。
- 支持按标签、split、来源筛选；首期分类只读展示 + 标签修改，检测/分割后续扩展标注。

### 5.2 模型库（Model Library）

目标：模型生命周期与准入管理中心。

**列表视图**

- 按模型家族分组；每个版本一行/卡片展示：版本号、阶段徽标、任务、runtime、精度、关键评估指标、数据版本、创建时间。
- 筛选：任务类型、阶段、runtime、研究/非商业标记。
- 操作：查看详情、评估、对比、设为生产、回滚、导出、创建推理流水线。

**模型版本详情**

- 顶部：名称、版本、阶段、模型家族、审批/回滚操作。
- **血缘**：数据集版本 → 训练任务 → 模型版本 → 评估任务 → 部署实例。
- **评估报告**：指标摘要、逐类指标、混淆矩阵、失败样本示例、对比基线。
- **配置与产物**：训练配置快照、输入尺寸、labels、文件校验和、下载/导出入口、pack 依赖与门禁信息。
- **部署**：当前绑定的流水线/部署实例与状态。

**版本对比**

- 多选 2~3 个模型版本：配置差异、评估指标差异、数据集差异。
- 给出可视化的指标变化和晋升建议，但最终晋升/回滚需审计记录与理由。

### 5.3 推理编排（Inference Orchestration）

目标：在现有 DAG 编辑和单帧调试基础上，补齐离线评估和版本化部署。

**工具栏动作**

- 单帧调试（现有）
- **数据集回放评估**（新增）
- 保存版本（新增快照说明）
- 部署运行（现有，升级为绑定流水线版本）

**数据集回放评估流程**

1. 打开评估弹窗：选择数据集版本 + split（val/test）、Worker/运行时、是否覆盖置信度阈值。
2. 检查模型绑定：显示流水线中所有模型节点当前绑定的模型版本；若为未验证版本，展示警告。
3. 提交后后台执行，显示进度；完成后进入结果视图：
   - 指标摘要（任务相关指标 + 延迟）；
   - 逐样本结果：预测 vs Ground Truth、截图/叠加预览、错误筛选；
   - 操作：「将失败样本加入难例」「加入数据集草稿」「查看评估报告」；
   - 与历史评估/其他流水线版本对比。
4. 评估通过后保存为 Pipeline Version，再部署/运行。

**模型节点配置增强**

- 模型节点显示：模型家族、绑定版本、阶段徽标、输入尺寸/标签。
- 支持在节点 Inspector 中选择具体模型版本；默认使用 production 版本。
- 修改模型版本时，若与已发布版本不同，节点标记为 dirty；要求保存新 Pipeline Version。

### 5.4 运行与资产中的回流入口

- **实时监控**：部署详情展示 Pipeline Version、模型版本与节点耗时；可跳转到对应流水线版本与模型版本。
- **告警与难例**：事件卡片提供「加入数据集草稿」；支持批量勾选导入、修改/确认标签；难例库显示是否已回流到某个 Dataset Version。
- **媒体库 / 三维重建**：保留现有查看与下载，事件/产物可关联回对应模型/流水线版本。

---

## 6. API 与存储设计

### 6.1 数据集与版本 API（向后兼容现有 `/v1/datasets`）

现有：`GET/POST /v1/datasets`、`GET/DELETE /v1/datasets/:id`。

新增/扩展：

| 方法 | 路径 | 用途 |
| --- | --- | --- |
| GET | `/v1/datasets/:id/versions` | 列出版本 |
| POST | `/v1/datasets/:id/versions` | 创建草稿版本（从已有版本复制/上传/导入事件） |
| GET | `/v1/datasets/:id/versions/:versionId` | 版本详情与统计 |
| POST | `/v1/datasets/:id/versions/:versionId/samples` | 向草稿版本追加样本/标注 |
| PATCH | `/v1/datasets/:id/versions/:versionId/samples/:sampleId` | 修改草稿样本标签/标注/split |
| POST | `/v1/datasets/:id/versions/:versionId/freeze` | 冻结版本，计算 manifest/hash |
| POST | `/v1/datasets/:id/versions/:versionId/import-events` | 从事件/难例导入样本 |
| GET | `/v1/datasets/:id/versions/:versionId/samples` | 分页查询样本 |

兼容策略：现有 `POST /v1/datasets` 创建数据集时默认创建 `v1` 草稿/冻结快照（按现有行为决定），旧字段 `labels`、`samples` 保留读取。

### 6.2 训练 API

现有：`GET/POST /v1/training-jobs`、`GET /v1/training-jobs/:id`、`POST /v1/training-jobs/:id/cancel`。

扩展：

| 方法 | 路径 | 用途 |
| --- | --- | --- |
| GET/POST | `/v1/training-experiments` | 训练实验列表/创建 |
| GET | `/v1/training-experiments/:id` | 实验详情与关联运行 |
| POST | `/v1/training-jobs` | 扩展请求字段：`experimentId`、`datasetVersionId`、`taskType`、`baseModelVersionId`、`trainerRuntime` |
| GET | `/v1/training-jobs/:id/artifacts` | checkpoint/模型/日志产物列表 |
| GET | `/v1/training-jobs/:id/logs` | 日志（支持轮询或后续 SSE） |
| POST | `/v1/training-jobs/:id/retry` | 以相同配置创建新任务（可选） |

### 6.3 模型版本与评估 API

现有：`/v1/models` 系列（上传/列表/详情/删除/压测等）与模型元数据。

扩展：

| 方法 | 路径 | 用途 |
| --- | --- | --- |
| GET | `/v1/models?groupBy=family` | 模型家族及版本列表 |
| GET | `/v1/models/:id/lineage` | 模型版本血缘 |
| POST | `/v1/models/:id/stage` | 设置阶段（`validated/production/archived`），带 reason |
| POST | `/v1/models/:id/rollback` | 回滚生产版本 |
| POST | `/v1/models/:id/export` | 导出 ONNX/TorchScript 等（pack 提供） |
| GET/POST | `/v1/evaluations` | 评估任务列表/创建（模型或流水线目标） |
| GET | `/v1/evaluations/:id` | 评估结果、指标、逐样本摘要 |
| POST | `/v1/evaluations/:id/cancel` | 取消评估任务 |

### 6.4 流水线版本 API

现有 pipeline 保存接口扩展：

- `GET /v1/pipelines/:id/versions`
- `POST /v1/pipelines/:id/versions`：创建不可变版本，解析并固定模型版本绑定
- `GET /v1/pipelines/:id/versions/:versionId`
- `POST /v1/pipelines/:id/versions/:versionId/evaluate`：触发流水线离线回放评估（等价于创建 targetType=pipeline_version 的 EvaluationRun）

### 6.5 存储布局

```text
<dataDir>/
  datasets/
    <datasetId>/
      <versionId>/
        manifest.json        # 样本列表、标签、split、hash、来源
        samples/             # 或引用内容寻址 blob
  training_jobs/<jobId>/     # 现有：job.json, progress.json, metrics.json, result.json, model.pt, logs
  evaluations/<evalId>/
    job.json
    progress.json
    result.json              # 指标、逐类、混淆矩阵、逐样本摘要
    samples.jsonl            # 大结果分页/按需读取
  models/                    # 现有模型产物
```

数据库（SQLite metadata store）新增/扩展表：

- `dataset_versions`
- `dataset_samples`
- `training_experiments`（或 training_jobs 增加 experiment 字段）
- `evaluations`
- `evaluation_samples`（或落文件 + 摘要入表）
- `pipeline_versions`
- `event_dataset_links`
- `models` 扩展：`family_id`、`version_seq`、`stage`、`parent_id`、`training_job_id`、`dataset_version_id`、`latest_evaluation_id`

---

## 7. 插件与执行协议扩展

### 7.1 训练器 pack 声明扩展

在现有 `trainer` 声明基础上增加可选能力描述（旧 pack 仍兼容）：

```json
{
  "trainer": {
    "runtime": "libtorch",
    "framework": "libtorch",
    "protocol": "framedag-trainer-v1",
    "binary": "torch/bin/framedag_trainer",
    "tasks": ["classification"],
    "architectures": ["small_cnn_classifier"],
    "configSchema": { "...": "由 Studio 动态渲染表单" },
    "capabilities": ["train", "evaluate", "export:onnx"],
    "version": "0.1.0"
  }
}
```

- Studio 根据 `tasks`/`architectures`/`configSchema` 渲染训练实验向导，不再在 UI 硬编码分类任务与网络结构。
- 训练器版本与 hash 记入 `TrainingJob.resolvedConfig` 和 Model Version 血缘。

### 7.2 评估协议

定义一个轻量评估进程/Worker 协议（例如 `framedag-evaluator-v1`）：

- 输入：`evaluation.json`（target 类型、数据集版本 manifest、split、模型/流水线引用、阈值覆盖）。
- 输出：`progress.json`、`result.json`（标准 `metrics`、`perClass`、`confusionMatrix`、`samples` 摘要）。
- 框架相关的模型加载/推理/指标实现留在 pack 或复用 Worker 算子；核心只负责调度、状态、存储、展示和通用对比。
- 平台核心可内置与框架无关的标准化指标聚合（分类 accuracy/confusion、检测 IoU/mAP、分割 IoU）供标准任务复用，也可由 evaluator pack 覆盖自定义指标。

### 7.3 流水线离线回放

- 控制面通过 Worker 现有 gRPC/执行器下发批量回放任务；每个样本加载图像帧作为输入，执行保存的 Pipeline Version DAG。
- 回放执行与线上部署共享算子插件、模型绑定注入和沙箱环境，保证“离线评估逻辑 = 线上推理逻辑”。
- 输出标准化预测（分类标签/分数、检测框、掩码、事件），与数据集 Ground Truth 对比；逐样本结果可供 UI 查看失败样例。

### 7.4 远程 Trainer Worker 与外部执行环境边界

#### 7.4.1 远程 Trainer Worker 的定义

“远程 Trainer Worker”是**由平台统一管理、可受审计的训练执行节点**，不是对任意外部 notebook 环境的封装。它负责运行 pack 提供的 `framedag_trainer`，与当前控制面本机启动 `trainer` 进程保持相同作业目录协议和产物格式。

可部署形态（核心设计范围）：

- 独立 Linux GPU 服务器或虚拟机；
- Kubernetes Job/Pod（按任务或常驻池调度）；
- Slurm 等批处理调度系统包装的任务进程；
- 企业内网/私有集群中的受控训练节点。

不要求控制面能主动访问 Worker 的内网地址：Worker 通过出站 HTTPS/WSS 主动注册、心跳和拉取任务，控制面只向已授权 Worker 下发租约。Worker 需上报运行时能力（runtime/framework、支持的任务与架构、设备、CPU/GPU/磁盘、trainer 版本），控制面按能力匹配队列中的训练任务。

一次远程训练的基本流程：

1. Worker 使用一次性加入令牌或受限平台 token 注册，获得带 TTL 的节点身份与心跳租约；
2. 控制面按 `taskType + trainerRuntime + architecture + device` 匹配并租出 queued 训练任务；
3. Worker 拉取 `job.json` 与数据集版本 manifest，按 manifest 拉取数据集（平台 API/对象存储）；
4. Worker 运行 `framedag_trainer` 或兼容 trainer，周期上报 progress、日志分片和心跳；
5. 训练结束上传 model/checkpoint/result，附带 sha256 校验；控制面确认后注册模型版本并完成任务；
6. 心跳超时、租约失效或 Worker 取消/断开时，任务进入失败/重新排队策略（可配置重试次数与幂等保护）。

安全约束：

- Worker 必须鉴权并携带最小权限 scope（`training:run` + 指定任务/产物路径），支持吊销；
- 数据路径和产物路径限制在任务目录，禁止跨任务读取；
- 远程产物必须校验 hash 后才能注册为模型版本；
- 所有注册、租约、取消、产物登记写入审计日志；
- 数据集/模型传输可走现有控制面 API，后续可接入 S3 兼容对象存储做分片断点传输。

#### 7.4.2 Google Colab 的定位

**核心设计不涉及 Google Colab，也不将 Colab 作为生产级远程 Trainer Worker。** Colab 是交互式 notebook 环境，不满足稳定常驻调度的前提：

- 实例会因空闲、超时或配额限制被回收，无法保证任务期间在线；
- 没有稳定公网入站地址，只能做纯出站连接或额外隧道；
- `/content` 等本地存储是临时的，不适合数据与模型产物的可靠持久化；
- GPU/CPU 配额与自动化、非交互式计算受服务方条款限制；
- notebook 中的凭据难以像专用 Worker 一样安全隔离；长时间训练存在断线丢失风险。

如果后续确实希望利用 Colab 的临时 GPU，**只能作为可选的实验性“外部笔记本算力接入（bring-your-own-compute connector）”**，并且需满足：

- 仅在 notebook 内手动启动一个轻量 connector，不作为常驻服务；
- 仅使用短期、最小权限、可随时吊销的受限 token，禁止写入长期管理员密钥；
- 仅支持出站连接，注册为 TTL 很短的临时 Worker，一次只租用一个小任务；
- 数据与产物全部通过平台/对象存储按需下载上传，不依赖本地磁盘长期保存；
- 任务中断后由控制面标记失败或重新排队，支持从已上传 checkpoint 恢复（若 trainer 支持）；
- 仅用于演示、实验或小规模研究任务，不纳入核心 Phase 1/2/3 交付与生产 SLA，不影响平台核心对 pack/trainer 协议的解耦。

建议优先级：先完成受控远程 Trainer Worker（独立主机/K8s/Slurm），再评估是否需要 Colab connector；Colab 接入不应反向影响平台调度与安全模型的设计。

---

## 8. 权限、审计与复现

- 权限 scope（沿用现有 API Key/JWT 体系）：
  - `datasets:read` / `datasets:write`
  - `training:read` / `training:run`
  - `models:read` / `models:promote` / `models:export`
  - `evaluations:read` / `evaluations:run`
  - `pipelines:write` / `pipelines:deploy`
- 审计日志动作：`dataset.version.freeze`、`training.job.submit`、`model.stage.promote`、`model.rollback`、`evaluation.run`、`pipeline.version.publish`、`deployment.create`。
- 可复现性：
  - 每个 Model Version 绑定 dataset version hash、训练配置快照、随机种子、trainer pack 版本/hash、runtime/device。
  - Evaluation Run 绑定 target 版本、dataset version、split、评估配置。
  - Pipeline Version 固定所有模型版本绑定和算子参数。
- 合规延续：继续尊重研究/非商业模型门禁与 pack 声明，不因模型版本化而绕过用户显式环境开关。

---

## 9. 实施分期

### Phase 1：闭环 MVP（优先）

目标：打通“数据版本 → 训练 → 模型版本 → 评估 → 推理回放 → 部署 → 回流”的最小完整链路，保持现有分类模型可用。

- 数据集版本模型与 API（草稿/冻结/hash/split），兼容当前上传。
- 事件/难例单条/批量加入数据集草稿。
- 训练任务扩展：绑定数据集版本、训练实验分组、产物列表、自动创建模型版本血缘。
- 模型版本扩展：family/version/stage、晋升与回滚、血缘展示。
- 评估任务：分类模型离线评估 + 推理流水线数据集回放评估；展示指标、逐样本错误与失败回流入口。
- 流水线不可变版本与模型版本绑定；部署引用 Pipeline Version。
- Studio 三页面改造与跨页 CTA；数据/模型/评估/流水线版本之间的跳转与 i18n 同步。

**验收标准（E2E）**

1. 从告警/难例勾选失败样本加入数据集草稿，标注标签并冻结为 `v2`。
2. 用 `v2` 提交训练任务，实时看到进度/指标/日志；成功后自动生成 `ModelVersion candidate` 并有完整血缘。
3. 对 candidate 运行测试集评估，得到准确率/混淆矩阵/逐样本结果；通过阈值后设为 `validated`/`production`。
4. 在推理编排绑定该模型版本，对数据集回放评估得到指标和错误样本；将错误样本加入下一轮数据集草稿。
5. 保存流水线版本并部署；实时监控能看到版本绑定与延迟；全链路可审计、可回滚。

### Phase 2：日常算法开发增强

- 检测/分割数据集与标注（支持 YOLO/COCO 导入、框/掩码轻量编辑；或先支持标准格式导入）。
- 动态训练配置表单（trainer pack `configSchema`）、预训练权重/迁移学习、数据增强、优化器/Scheduler、早停、checkpoint 暂停/恢复。
- 训练实验对比与评估曲线；模型导出 ONNX/TorchScript。
- 批量数据导入、任务进度 SSE/WebSocket、评估并发配置。

### Phase 3：规模化与智能化

- 远程 Trainer Worker 调度与多 GPU（受控节点：独立主机/K8s/Slurm；Colab 等外部 notebook 环境下文仅作为可选实验性 connector，不属于本阶段核心交付）；评估/训练资源配额。
- 主动学习/难例自动采样策略；模型漂移监控与自动回流建议。
- 流水线/模型 A/B 评估、灰度/影子部署；更完整的实验管理与报表。

---

## 10. 风险与关键决策

| 问题 | 建议 |
| --- | --- |
| 标注能力范围 | Phase 1 只做分类标签确认 + 难例回流；检测/分割在 Phase 2 通过标准格式导入优先支持，避免过早自研复杂标注器。 |
| 评估放在控制面还是 Worker | 调度/存储/展示放控制面；涉及框架和模型加载的执行放 Worker 或 evaluator/trainer pack 进程；标准指标可由核心聚合。 |
| 训练并发与资源竞争 | 默认保持单训练并发，评估默认避开线上推理 Worker/GPU；提供显式 worker/device 选择与队列可见性。 |
| 现有模型兼容 | 现有 `models` 行直接升级为版本记录，自动补默认 family 与 `production`/`legacy` 标记，旧 API 保持可读。 |
| 旧数据兼容 | 现有数据集视为 `v1` 冻结版本；训练任务补默认 `datasetVersionId` 与 `experimentId`。 |
| 评估口径一致性 | 离线回放必须复用 Worker 推理 DAG 和模型绑定注入，避免训练/部署预处理不一致导致指标失真。 |
| 远程训练节点与 Colab | 远程 Trainer Worker 由平台鉴权、租约和审计管理；Colab 仅限可选实验性笔记本 connector，不作为生产调度节点，也不影响核心协议设计。 |
| 越权/误部署 | 模型晋升和部署需要独立 scope + 审计；pipeline 绑定 candidate 模型在部署前强提示/可配置禁止。 |
