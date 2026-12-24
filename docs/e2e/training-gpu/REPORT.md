# Playwright E2E 实测报告：训练 / 推理 GPU 闭环

- 实测时间：2026-12-24 15:27–15:28（Asia/Shanghai）
- 工具：Playwright 1.66.1（Chromium headless）
- 被测服务：`framedag_control_plane` + `framedag_worker` + `framedag_trainer` + Studio Vite dev server
- GPU：NVIDIA GeForce RTX 4080，驱动 595.112.07，CUDA 13.2
- 后端：LibTorch CUDA（`libtorch_cuda`）
- 本轮提交：`54abfd7 feat(torch): verify CUDA training and inference paths`

## 实测链路

1. 打开 Studio 登录页，账号密码登录成功。
2. 进入「训练工作流」页面。
3. 通过 UI 新建分类数据集：
   - 名称：`Playwright Colors`
   - 标签：`red,blue`
   - 上传 24 张图像（12 张红色目标、12 张蓝色目标），逐张指定标签
4. 通过 UI 提交训练任务：
   - 数据集：`Playwright Colors (24)`
   - 模型名称：`pw-torch-cls`
   - Epochs=8，Batch Size=8，输入尺寸=16，学习率=0.005，验证集比例=0.25
   - 训练设备：`CUDA GPU`
5. 等待任务完成并通过 UI/API 校验：
   - 任务状态 `succeeded`
   - 指标 `device=cuda`，`valAccuracy=1.0`，`trainLoss=0`
   - 自动注册模型 `mdl_66bd34968b99`，`runtime=libtorch`，`device=cuda`，标签 `["red","blue"]`
6. 在「模型库」页面确认训练得到的 LibTorch CUDA 模型已注册。
7. 创建推理工作流（`source.test_pattern → torch.classifier(model_id) → sink.whip_preview`），在 Studio 节点编辑器中打开并单帧调试：
   - 调试输出包含 `classifications: [{class_id: 0, label: "red", score: 1}]`
   - `inference_runs` 中 `backend=libtorch_cuda`
8. 通过 UI 部署并启动推理实例：
   - 实时监控页正常显示合成视频流帧，WS 已连接，帧率约 5 FPS
   - 事件中心出现多条 `inference.classification` 事件：
     - label：`red`，置信度 100%
     - source：`libtorch / libtorch_cuda / torch.classifier @ cls`
9. Playwright 断言全部通过，输出 `PW_E2E_OK`。

## 中间过程截图

| 序号 | 文件 | 说明 |
| --- | --- | --- |
| 01 | `01-login.png` | Studio 登录页 |
| 02 | `02-training-page.png` | 训练工作流初始页面 |
| 03 | `03-dataset-dialog.png` | 新建数据集弹窗，已选择 24 张图片并分配 red/blue 标签 |
| 04 | `04-dataset-created.png` | 数据集创建完成 |
| 05 | `05-training-submitted.png` | 提交训练任务后 |
| 06 | `06-training-succeeded.png` | 训练成功，显示 `device=cuda`、`val acc 100.0%`、模型 ID |
| 07 | `07-training-detail.png` | 训练详情：metrics（device=cuda、逐 epoch loss/valAccuracy）与日志 |
| 08 | `08-models.png` | 模型库中的 LibTorch 训练模型 |
| 09 | `09-pipeline-studio.png` | DAG 流程编排：`source.test_pattern → torch.classifier → sink.whip_preview` |
| 10 | `10-debug-classification.png` | 单帧调试结果：分类 `red` 与 `libtorch_cuda` 推理运行信息 |
| 11 | `11-deploy-dialog.png` | 部署配置弹窗（内置源、无策略、持续运行） |
| 12 | `12-live-monitor.png` | 实时监控页：视频帧、WS 已连接、节点耗时 |
| 13 | `13-events.png` | 事件中心：`inference.classification` 事件，来源 `libtorch/libtorch_cuda` |

## 结构化结果

- `result.json`：数据集、训练任务、模型、推理流水线、部署 ID、事件来源、截图清单
- `run-log.txt`：Playwright 步骤日志和断言结果
- 实测输出：`TRAINING_E2E_OK`、`PW_E2E_OK`

## 复现方式

1. 启动控制面（HTTP 4000）、Worker（gRPC 50080）、Studio（Vite 5174）。
2. 准备 24 张 `red_*.bmp` / `blue_*.bmp` 测试图片目录。
3. 使用仓库脚本 `tests/playwright/training_gpu_e2e.js`（需要 Playwright Node 环境和 Chromium 可执行文件）：

```bash
NODE_PATH=... FRAMEDAG_STUDIO_URL=http://127.0.0.1:5174 \
FRAMEDAG_API_URL=http://127.0.0.1:4000 \
FRAMEDAG_E2E_IMG_DIR=/tmp/opencode/pw_e2e_images \
PLAYWRIGHT_CHROMIUM_PATH=/path/to/chrome \
node tests/playwright/training_gpu_e2e.js
```
