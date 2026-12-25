# 自定义训练算法设计与使用说明

> 状态：已实现（Phase 2 起步能力）  
> 关联文档：[`ALGORITHM_DEV_LOOP.md`](./ALGORITHM_DEV_LOOP.md)、[`TRAINING_WORKFLOWS.md`](./TRAINING_WORKFLOWS.md)

## 1. 目标与边界

Studio 现在支持在「模型训练 → 新建训练算法」中创建并保存**自定义 Python 训练算法**，随后直接选择该算法提交训练任务，训练完成后模型自动注册到模型库。

设计约束：

- 平台核心（C++ 控制面）不链接 PyTorch/ONNX Runtime/OpenVINO/TensorRT 等训练框架。
- 自定义训练算法以外部 Python 子进程运行，由通用 runner 按既有 `framedag-trainer-v1` 作业目录协议驱动。
- 每个训练任务都会把算法源码与元数据**快照**到作业目录，保证复现和算法后续修改互不影响。
- 运行环境由 `FRAMEDAG_PYTHON_BIN` 指定；默认优先使用 `/opt/framedag-python/bin/python`（当前环境含 PyTorch、NumPy、OpenCV、Pillow），否则回退 `python3`。

> 安全提示：自定义训练算法是受信任代码，目前以控制面进程用户运行，未做进程级沙箱隔离。请只允许受信任的管理员/算法作者通过 `pipelines:write` 权限创建算法。

## 2. 训练算法文档

`training_algorithms` 存储与 API 字段：

| 字段 | 说明 |
| --- | --- |
| `id` | 算法唯一标识，字母或下划线开头，仅允许字母/数字/`_`/`.`/`-`，最长 64 |
| `name` | 显示名称 |
| `description` | 描述 |
| `task` | 任务类型，当前支持 `classification` |
| `framework` / `runtime` | 默认 `python` / `python_algorithm` |
| `version` | 算法版本，默认 `v1` |
| `source` | Python 源码 |
| `configSchema` | 动态表单字段定义数组 |
| `createdAt` / `updatedAt` | 时间戳 |

API：

- `GET /v1/training-algorithms`
- `GET /v1/training-algorithms/:id`
- `POST /v1/training-algorithms`（存在则更新，返回 200；新建返回 201）
- `DELETE /v1/training-algorithms/:id`

权限沿用 `pipelines:read` / `pipelines:write`。

## 3. 配置字段定义（configSchema）

示例：

```json
[
  { "key": "input_size", "label": "输入尺寸", "type": "int", "default": 16, "min": 4, "max": 128 },
  { "key": "learning_rate", "label": "学习率", "type": "float", "default": 0.05, "min": 0.000001, "max": 1, "step": 0.001 },
  { "key": "device", "label": "训练设备", "type": "select", "default": "cpu", "options": ["auto", "cpu", "cuda"] }
]
```

- 支持类型：`int`、`float`、`string`、`bool`、`select`
- 支持属性：`key`、`label`、`type`、`default`、`min`、`max`、`step`、`options`、`required`
- Studio 训练表单根据该 schema 自动渲染输入控件；提交任务时控制面会补齐默认值并校验缺失的 `required` 字段。

## 4. Python 训练算法契约

算法源码必须定义：

```python
def train(dataset, config, ctx):
    ...
    return {
        "metrics": {...},
        "model": {
            "modelPath": "<ctx.path(...) 返回的产物路径>",
            "labels": [...],
            "inputSize": 16,
            "device": "cpu",
            "precision": "fp32",
        },
    }
```

### 入参

- `dataset`: 冻结数据集版本内容，包含 `labels` 与 `samples`。每个 sample 至少包含 `id`、`label`、`imagePath`（图片文件可由控制面写入的数据目录读取）。
- `config`: 训练表单提交的配置，已合并 `configSchema` 默认值。
- `ctx`: 运行上下文：
  - `ctx.output_dir`：当前训练作业输出目录（受控目录）
  - `ctx.path(name)`：返回输出目录下的路径并自动创建父目录
  - `ctx.report_progress(epoch=..., total_epochs=..., train_loss=..., val_loss=..., val_accuracy=..., **extra)`：写入 `progress.json`，Studio 实时轮询展示
  - `ctx.log(message)`：写入作业 `log.txt`
  - `ctx.metrics`：通过进度上报的附加指标字典
  - `ctx.cancelled`：取消标志（长训练循环可自行检查，也可在循环中调用 `ctx.report_progress`）

### 返回值

- `metrics`: 指标字典，写入 `result.json` 并作为训练任务指标展示/模型血缘记录。
- `model`: 模型元数据：
  - 必须提供 `modelPath`，且必须位于当前作业输出目录内；runner 会校验文件存在。
  - 推荐提供 `labels`、`inputSize`、`device`、`precision`；未提供时 runner 会从配置和数据集补齐默认值。
  - 注册到模型库时 `runtime=python_algorithm`、`framework=python`、`task=classification`，关联 `trainingJobId`、`datasetId`、`datasetVersionId` 以及 `backendOptions.algorithmId/algorithmVersion`。

### 错误与取消

- 未捕获异常会写入 `result.json`（`ok=false`, `error`），任务状态变为 `failed`。
- 收到 SIGTERM/SIGINT 会抛出 `TrainingCancelled`，写入取消结果，任务状态变为 `cancelled`。
- `trainer_stdout.log`、`log.txt` 可在训练任务详情和产物列表中查看。

## 5. 执行流程与复现

```text
Studio 新建训练算法
  → POST /v1/training-algorithms 保存源码 + configSchema
  → 训练表单选择算法、动态配置字段、数据集版本
  → POST /v1/training-jobs 携带 algorithmId
      ├─ 控制面校验算法存在/任务匹配，合并 schema 默认值
      ├─ 创建 training_jobs/<jobId>/algorithm.py 源码快照 + algorithm.json
      ├─ 写 job.json（dataset version samples + config + algorithmSourcePath）
      └─ 启动外部 Python 进程：python trainer.py --job-file job.json
  → runner 在输出目录写 progress.json / log.txt / result.json + 模型文件
  → 控制面训练监控线程读取结果，自动注册模型版本（candidate）并记录血缘
```

算法运行环境相关环境变量：

- `FRAMEDAG_PYTHON_BIN`：Python 解释器路径，默认 `/opt/framedag-python/bin/python` -> `python3`
- `FRAMEDAG_PYTHON_TRAINER_RUNNER`：runner 脚本路径，默认自动从源码树定位 `python_sandbox/framedag_sandbox/trainer.py`

参考示例算法：[`python_sandbox/training_algorithms/linear_classifier.py`](../python_sandbox/training_algorithms/linear_classifier.py)（以及 Studio 新建算法对话框默认模板：最近质心分类器）。

## 6. 当前边界与后续

- 训练算法目前仅支持 `classification` 任务；检测/分割任务扩展时沿用相同 runner 契约，增加任务类型与对应数据集 schema。
- 自定义训练算法训练出的模型目前注册为 `runtime=python_algorithm`；若要接入「推理编排」作为可部署算子，下一阶段需要增加通用 Python 模型推理桥接（或在算法定义中提供推理算子源码并自动注册为自定义 Python 算子）。
- 后续将补充：训练算法版本列表/编辑器、算法导入导出、资源限制与沙箱、远程 Python Trainer Worker。
