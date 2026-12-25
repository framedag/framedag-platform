# 4D 高斯泼溅（4D Gaussian Splatting）扩展示例与演示

> **External example, not platform core.** `fourdgs_reconstruct_py` 是放在
> `examples/foundation_models/` 的外部验证算子，用于验证平台的自定义 Python
> 算子、多输入、Event v1、Artifact 与 Studio 预览能力；不在平台核心沙箱、
> C++ 节点 schema 或默认依赖中。通过 `python.custom_op` + `operator_dir` /
> 控制面自定义算子注册表 + `params` 接入。

本文档回答「FrameDAG 能否增加 4D 高斯泼溅算法，并用配套视频完成单视图 / 多视图演示」：
先给出可行性分析，再说明外部示例算子、产物格式、演示数据、验证结果与限制。

## 1. 可行性分析

### 1.1 结论

**可以接入，且已落地一个可运行的 `fourdgs_reconstruct_py` 算子**。它与现有 SAM / VGGT 基础模型
算子位于同一套 Python 沙箱体系内，不需要新增独立服务：

| 维度 | 现有能力 | 4DGS 复用方式 |
| --- | --- | --- |
| 执行隔离 | `python.custom_op` / `python.sandbox_op` 独立子进程 + UDS + POSIX `/dev/shm` 零拷贝 | 4DGS 作为外部算子经 `operator_dir` / registry 加载，按节点超时熔断 |
| 多视图输入 | 部署 `inputs: [{name, streamId}]` + 多流 barrier + `FrameView.inputs` | 多视图视频/多流同步帧组成 `[T, V, H, W, 3]` 张量 |
| 单视图输入 | 单流 / 本地视频文件 | 单目视频 + 相机位姿（数据集 JSON、`framedag.cameras.v1` 或 VGGT 估计） |
| 可微高斯栅格化 | 平台无内置 CUDA 栅格器 | 使用 `gsplat` 的 CUDA 差分高斯栅格化（`rasterization`） |
| 事件模型 | Event v1 `inference.reconstruction` + Artifact 下载 | 输出 `point_cloud / glb / camera_poses / four_d_gaussians / preview_video` |
| Studio 展示 | 3D 重建页支持 PLY / GLB / 相机 JSON | 新增 4DGS 预览视频播放、模式/高斯数/损失/训练耗时信息 |
| 加速硬件 | 工作站已有 RTX 4080 16GB、CUDA 13.4、PyTorch 2.14、`/opt/framedag-python` | 单次 16 帧单视图训练约 4.7s；4 视图 11 帧约 4.0s（128×128、4000 高斯、300 迭代） |

### 1.2 算法路线

完整版官方 4DGS 通常包含：多视角视频 + COLMAP/SfM 相机与稀疏点云 → 变形网络（HexPlane / MLP）
预测每个高斯的时间相关位置、协方差、不透明度、颜色 → 差分高斯栅格化 → 多视角视频重建损失。
平台内实现的是一个**自包含的轻量 4DGS 训练/渲染闭环**：

1. **输入组织**：`frames[T, V, H, W, 3]`，`V=1` 为单视图（单目时序），`V>=2` 为多视图同步帧。
2. **相机**：
   - `framedag.cameras.v1`（`extrinsics` 为 OpenCV world-to-camera 3×4，`intrinsics` 为像素内参）；
   - NeRF/Blender `transforms_*.json`（`transform_matrix` 从 Blender c2w 转为 OpenCV w2c，`camera_angle_x` 求内参）；
   - MV4DBench `meta.json`（`camera_matrices` + `azimuths_8/video_view_azimuths` 选相机，`focal_px` 指定焦距）；
   - 缺省或无标定文件时，可选 `pose_mode = "vggt"`，调用现有 VGGT-1B 估计相机（单视图逐帧，多视图同一时刻多视角）。
3. **高斯初始化**：
   - 多视图：由各视角前景 mask 做两阶段体素雕刻（visual hull），提取表面体素作为高斯中心，
     投影采样颜色；对白底/黑底自动估计背景与阈值。
   - 单视图：在 `scene_bounds` 内做「地面圆盘 + 体积柱体」采样（`floor_fraction` 控制比例），
     用已知/估计相机投影取色；也支持 `init_mode = "ply"` 从 PLY 初始化。
4. **4D 高斯表示**：每个高斯包含静态属性（位置、尺度、四元数、不透明度、颜色）和 6 维时间基
   （多项式 + 1/2 倍频正余弦）系数，时间相关位置与颜色：
   `μ(t) = μ0 + Σ_k B_k(t) Δμ_k`，`c(t) = sigmoid(c0 + Σ_k B_k(t) Δc_k)`；
   每帧用 `viewmats/Ks` 送入 `gsplat` 可微栅格化，对 `|I_pred - I_gt|` 做 L1 优化，并带小幅形变正则。
5. **产物**：
   - 中值时刻静态点云 `*.ply` / `*.glb`（给现有 3D 查看器）；
   - `*_4d.json`（`framedag.4dgs.v1`，16 个时间关键帧，base64 float32 位置/颜色/尺度/不透明度）；
   - `*_cameras.json`（`framedag.cameras.v1`，含 mode / viewNames / sourceTimes）；
   - `*_preview.mp4`：单视图回放单目重建帧，多视图 2×2 同步多视图动态插值预览；
   - `*_contact.jpg`：若干时刻 GT 与重建对比拼图；
   - `inference.reconstruction` Event v1 事件（携带以上 artifacts）。

### 1.3 关于「算法自带的视频」

官方 `hustvl/4DGaussians` 仓库 `assets/` 中的 `teaservideo.mp4`、`viewer.mp4`、
`cut_roasted_beef_time.mp4` 是**结果展示 / 训练过程录屏**，本身不包含可用于训练的相机位姿序列与同步
多视角标定，不能直接作为 4DGS 输入。因此演示采用 4DGS / 动态高斯论文的**官方基准配套视频数据**：

- 单视图：D-NeRF `bouncingballs` 单目序列（官方 4DGS 训练数据集之一，自带逐帧 `transform_matrix` / `time`），
  抽取 16 帧生成 `single_view_bouncingballs.mp4` + `single_view_bouncingballs_cameras.json`；
- 多视图：MV4DBench `rabbit_rigged` 4 路同步视频（`az000/az090/az180/az270`，自带 `meta.json`
  的 8 个相机矩阵，取 0/90/180/270 索引），原样拷贝到 `examples/foundation_models/fourdgs/demo/inputs/`。

算子本身也支持 `video_path` / `video_paths` 指向任意本地/下载视频（含官方仓库 assets 视频），
只要同时提供相机参数或用 `pose_mode = "vggt"`。

## 2. 算子配置（`python.custom_op`，`params` 透传）

### 2.1 离线视频模式（单视图）

```json
{
  "operator": "fourdgs_reconstruct_py",
  "operator_dir": "examples/foundation_models/operators",
  "timeout_ms": 300000,
  "params": {
    "mode": "single_view",
    "video_path": "examples/foundation_models/fourdgs/demo/inputs/single_view_bouncingballs.mp4",
    "cameras_path": "examples/foundation_models/fourdgs/demo/inputs/single_view_bouncingballs_cameras.json",
    "temporal_frames": 16,
    "train_size": 128,
    "iterations": 300,
    "num_gaussians": 4000,
    "init_mode": "auto",
    "scene_bounds": [[-1.3, -1.3, -0.05], [1.3, 1.3, 1.25]],
    "floor_fraction": 0.55,
    "background": "black",
    "preview_size": 256,
    "preview_fps": 16,
    "preview_seconds": 3.0,
    "export_keyframes": 16,
    "output_prefix": "fourdgs_demo_single_view",
    "output_dir": "/tmp/framedag_4dgs_demo_output"
  }
}
```

### 2.2 离线视频模式（多视图）

```json
{
  "operator": "fourdgs_reconstruct_py",
  "operator_dir": "examples/foundation_models/operators",
  "timeout_ms": 300000,
  "params": {
    "mode": "multi_view",
    "video_paths": [
      "examples/foundation_models/fourdgs/demo/inputs/multi_view_rabbit_az000.mp4",
      "examples/foundation_models/fourdgs/demo/inputs/multi_view_rabbit_az090.mp4",
      "examples/foundation_models/fourdgs/demo/inputs/multi_view_rabbit_az180.mp4",
      "examples/foundation_models/fourdgs/demo/inputs/multi_view_rabbit_az270.mp4"
    ],
    "view_names": ["az000", "az090", "az180", "az270"],
    "cameras_path": "examples/foundation_models/fourdgs/demo/inputs/multi_view_rabbit_meta.json",
    "focal_px": 1120.0,
    "focal_ref_width": 1024,
    "temporal_frames": 11,
    "train_size": 128,
    "iterations": 300,
    "num_gaussians": 4000,
    "init_mode": "auto",
    "background": "white",
    "preview_size": 256,
    "preview_fps": 16,
    "preview_seconds": 4.0,
    "preview_time_cycles": 2.0,
    "export_keyframes": 16,
    "output_prefix": "fourdgs_demo_multi_view",
    "output_dir": "/tmp/framedag_4dgs_demo_output"
  }
}
```

### 2.3 流式窗口模式

不配置 `video_path/video_paths` 时进入在线窗口模式：

- **单视图**：每帧进入窗口，累积 `temporal_frames` 帧后触发训练；未满窗返回 `annotations.four_dgs_pending`。
- **多视图**：部署需绑定 `inputs: [{name, streamId}, ...]`（2–16 路，`max_inputs` 与视图数一致；
  `temporal_frames` 为时间步数，避免与 `max_inputs` 冲突）；每个多流同步包作为一个时间步，
  满 `temporal_frames` 个时间步后联合重建。
- 相机通过 `cameras_path` 提供；没有时用 `pose_mode = "vggt"`。
- 可按 `state_key` 隔离窗口状态；更换视频/配置签名会自动重置缓存。

### 2.4 关键参数

当算子已通过控制面自定义算子注册表保存后，`operator_dir` 可省略，控制面会自动把源码打包到 Worker；
`max_inputs` 为通用端口（多视图在线部署时设为视图数；4DGS 内部时间步使用 `params.temporal_frames`）。

| 参数（`params` 内） | 说明 | 默认 |
| --- | --- | --- |
| `mode` | `auto / single_view / multi_view` | `auto` |
| `temporal_frames` | 离线采样帧数 / 在线窗口时间步数 | `12`（在线 `8`） |
| `train_size` | 训练渲染分辨率（方形） | `128` |
| `iterations` | 高斯优化迭代数 | `240` |
| `num_gaussians` | 高斯数量上限 | `4000` |
| `init_mode` | `auto / visual_hull / volume / ply` | `auto` |
| `cameras_path` / `cameras` | 相机文件 / 内联相机 JSON | – |
| `pose_mode` | `auto / vggt` | `auto` |
| `focal_px` / `focal_ref_width` | MV4DBench 等无内参数据集的焦距（源分辨率像素） | `1.1 × width` |
| `background` | `auto / white / black / [r,g,b]` | `auto` |
| `floor_fraction` | 单视图地板圆盘初始化比例 | `0`（`auto` + `scene_bounds` 时 `0.55`） |
| `learning_rates` | 覆盖均值/尺度/四元数/透明度/颜色/形变学习率 | 见算子代码 |
| `deform_regularization` | 时间形变 L2 正则权重 | `1e-4` |
| `preview_size/fps/seconds` | 预览视频规格 | `256 / 16 / 4.0` |
| `generate_orbit_preview` | 额外输出环绕视角 MP4（`*_orbit.mp4`） | `false` |
| `export_keyframes` | `framedag.4dgs.v1` 关键帧数 | `16` |

## 3. 演示结果（已生成并提交）

演示脚本：

```bash
# 准备 examples/foundation_models/fourdgs/demo/inputs 与 configs（依赖本机已下载的 D-NeRF / MV4DBench）
/opt/framedag-python/bin/python examples/foundation_models/fourdgs/scripts/prepare_fourdgs_demo.py

# 运行两种模式的 4DGS 并复制产物到 examples/foundation_models/fourdgs/demo/outputs
/opt/framedag-python/bin/python examples/foundation_models/fourdgs/scripts/run_fourdgs_demo.py
```

### 3.1 单视图演示：D-NeRF `bouncingballs`

- 输入：`examples/foundation_models/fourdgs/demo/inputs/single_view_bouncingballs.mp4`（16 帧 256×256）+ 相机 JSON
- 结果：重建单目动态场景（小球弹跳 + 白色圆台），预览为 3 秒 16fps MP4
- 指标：`loss ≈ 0.0068`，`4000` 高斯，`300` 迭代，`elapsed_ms ≈ 5.7s`（RTX 4080）
- 产物：`examples/foundation_models/fourdgs/demo/outputs/fourdgs_demo_single_view_*`
- 预览：[fourdgs_demo_single_view_preview.mp4](../fourdgs/demo/outputs/fourdgs_demo_single_view_preview.mp4)
- 对比图：

![4DGS single-view contact sheet](../fourdgs/demo/outputs/fourdgs_demo_single_view_contact.jpg)

### 3.2 多视图演示：MV4DBench `rabbit_rigged`（4 视角）

- 输入：`examples/foundation_models/fourdgs/demo/inputs/multi_view_rabbit_az{000,090,180,270}.mp4`
  （4 视角 × 11 帧 1024×1024）+ `multi_view_rabbit_meta.json`
- 结果：4 视角同步动态兔子重建，预览为 2×2 多视角时间插值 4 秒 16fps MP4
- 指标：`loss ≈ 0.0023`，`4000` 高斯，`300` 迭代，`elapsed_ms ≈ 3.7s`（RTX 4080）
- 产物：`examples/foundation_models/fourdgs/demo/outputs/fourdgs_demo_multi_view_*`
- 预览：[fourdgs_demo_multi_view_preview.mp4](../fourdgs/demo/outputs/fourdgs_demo_multi_view_preview.mp4)
- 对比图（每行同一时刻 4 视角，上排 GT / 下排重建；3 个时刻）：

![4DGS multi-view contact sheet](../fourdgs/demo/outputs/fourdgs_demo_multi_view_contact.jpg)

### 3.3 产物清单

每个事件包含：

| Artifact kind | 文件 | 用途 |
| --- | --- | --- |
| `point_cloud` | `*.ply` | 中值时刻静态点云（现有 3D 查看器） |
| `glb` | `*.glb` | glTF 2.0 二进制点云 |
| `camera_poses` | `*_cameras.json` | `framedag.cameras.v1` 相机位姿 |
| `four_d_gaussians` | `*_4d.json` | `framedag.4dgs.v1` 动态高斯关键帧（base64 float32/uint8） |
| `preview_video` | `*_preview.mp4` | 单视图重建回放 / 多视图同步网格预览 |
| `contact_sheet` | `*_contact.jpg` | GT vs 重建对比图 |

`four_d_gaussians` 的 JSON 结构：`schema=framedag.4dgs.v1`、`mode`、`frame_count`、`view_count`、
`num_gaussians`、`times`、`bounds`、`background`，顶层 `scales/opacities`（base64 float32-le），
以及 `keyframes[]`（`time` + `positions` base64 float32-le + `colors` base64 uint8）。

## 4. 平台扩展点

4DGS 不改动平台核心，只通过通用扩展机制接入：

- 算子源码：`examples/foundation_models/operators/fourdgs_reconstruct_py.py`
- 加载：`python.custom_op`（或 `python.sandbox_op`）的 `operator_dir` /
  控制面自定义算子注册表；`params` 中的键合并为 Python `config`
- 依赖：`examples/foundation_models/requirements/fourdgs.txt`（不进入
  `python_sandbox/pyproject.toml` 核心依赖）
- 通用基础设施：Python SDK（`@operator`、`emit_event`、`with_image`）、
  多输入 `FrameView.inputs`、SHM 零拷贝、Event v1、Artifact 服务、Studio 通用
  视频 Artifact 预览（通过 MIME `video/mp4` 识别）
- 演示数据/配置/输出/脚本均位于 `examples/foundation_models/fourdgs/`

## 5. 验证

```bash
# 4DGS 示例测试不在默认核心 CTest 中，需要显式开启
cmake -S . -B build -G Ninja -DFRAMEDAG_ENABLE_FOUNDATION_EXAMPLES_TESTS=ON
cmake --build build -j$(nproc)

# 仅跑 4DGS 扩展示例测试（通过真实 python.custom_op + POSIX /dev/shm 调用）
FRAMEDAG_PYTHON_BIN=/opt/framedag-python/bin/python \
  build/tests/test_fourdgs --gtest_color=no

# 或 CTest（标签 examples）
ctest --test-dir build -R four_d_gaussian_splatting_example --output-on-failure --verbose
```

测试覆盖：

- `SingleViewBouncingBallsRealInference`：单视图真实推理，校验 `inference.reconstruction`、
  `four_d_gaussians` schema、PLY/GLB/相机 JSON、预览 MP4、对比图与事件 artifacts；
- `MultiViewRabbitRealInference`：4 视角真实推理，校验 `view_count=4` 与完整产物/事件。

当前结果（本机实测）：

- `FourDGSTest.SingleViewBouncingBallsRealInference`：OK（约 2.6s，示例测试快速配置）
- `FourDGSTest.MultiViewRabbitRealInference`：OK（约 2.9s）
- 示例可选 CTest `four_d_gaussian_splatting_example`：passed（默认 OFF）
- 核心 `python_shm_sandbox` 等 CTest 不依赖 4DGS/GPU/模型
- `studio`：`npm run build` 通过

## 6. 运行环境与依赖

当前工作站：

- `/opt/framedag-python/bin/python`：Python 3.10，PyTorch 2.14.1+cu130，CUDA 13.0
- `gsplat 1.5.3`（首次运行会 JIT 编译 CUDA 扩展，需要 `python3.10-dev` 提供 `Python.h`，
  并安装 `ninja`；本次已用 `sudo apt-get install -y python3.10-dev` 补齐并完成编译）
- 新增 Python 包：`opencv-python-headless`、`imageio`、`imageio-ffmpeg`、`plyfile`、`gsplat`
- 数据：`/opt/framedag-models/datasets/dnerf`（D-NeRF `bouncingballs`）与
  `/opt/framedag-models/datasets/mv4d/rabbit`（MV4DBench `rabbit_rigged`）

安装命令示例：

```bash
sudo apt-get install -y python3.10-dev
uv pip install --python /opt/framedag-python/bin/python \
  --index-url https://pypi.tuna.tsinghua.edu.cn/simple \
  gsplat opencv-python-headless imageio imageio-ffmpeg plyfile
```

## 7. 限制与后续

1. **与官方完整 4DGS 的差异**：当前实现使用逐高斯时间基轨迹（多项式 + 傅里叶）和固定高斯数量，
   未实现 HexPlane / 变形 MLP、自适应分裂/克隆/剪枝、SH 高阶球谐、COLMAP 稀疏点云自动接入。
   演示已能完成单视图 / 多视图动态重建与预览；若需论文级质量，可进一步把官方
   `diff-gaussian-rasterization` / HexPlane 变形网络封装为可选后端。
2. **单视图几何歧义**：单目 4DGS 本质是病态问题；本算子用固定场景先验 + 时间基轨迹拟合，
   只保证训练视角/时间点一致，未观测新视角可能漂移（预览采用源视角回放；多视图预览用 2×2 同步视角网格）。
3. **相机依赖**：真实数据需要相机位姿；`pose_mode="vggt"` 虽已接入但动态场景下 VGGT 位姿/尺度仍可能不稳，
   生产建议使用标定文件或 COLMAP / 数据集自带 poses。
4. **资源**：`gsplat` 需要 CUDA；更高分辨率/更多高斯会显著增加显存与时间；测试无 GPU 时自动跳过。
5. **数据许可**：MV4DBench 为 CC-BY-4.0（需署名 MV4DBench / SnoopyFan）；D-NeRF `bouncingballs` 片段来自 ModelScope `Damo_XR_Lab/D_NeRF_Dataset`（数据集元数据声明 Apache-2.0），仓库仅提交演示所需小片段；派生输出同受原始数据许可约束。完整来源、署名与许可说明见 [`../NOTICE.md`](../NOTICE.md)。
