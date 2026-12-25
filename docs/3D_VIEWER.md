# 浏览器三维重建查看器

FrameDAG Studio 内置基于 Three.js 的三维查看器，可在浏览器中直接检查 PLY 点云、GLB/glTF
模型、镜头位姿（extrinsics/intrinsics）以及对应事件 Artifact，无需安装任何桌面 3D 软件。

## 1. 入口

- Studio 左侧导航「**三维重建**」进入 `ReconstructionPage`。
- 「事件中心」中带有 `point_cloud` / `glb` / `mesh` Artifact 或
  `inference.reconstruction` 类型的事件卡片提供「**3D 查看**」按钮，点击后自动定位到该事件。
- 支持拖拽或选择本地文件到画布：
  - `.ply`（ASCII / binary，点云或带面片网格）
  - `.glb` / `.gltf`（glTF 2.0；GLB 推荐，自包含）
  - `.json`（镜头位姿，支持 `framedag.cameras.v1` 或重建 payload 结构）

## 2. 后端产物

### 重建算子示例：VGGT (`vggt_reconstruct_py`，外部示例)

多帧重建完成后在 `output_dir` 生成：

| 文件 | Artifact `kind` | MIME | 说明 |
| --- | --- | --- | --- |
| `vggt_recon_<frame>.ply` | `point_cloud` | `application/x-ply` | 带 RGB 的采样点云（ASCII PLY） |
| `vggt_recon_<frame>.glb` | `glb` | `model/gltf-binary` | glTF 2.0 二进制点云场景（`POINTS` + `POSITION`/`COLOR_0`） |
| `vggt_cameras_<frame>.json` | `camera_poses` | `application/json` | 镜头内外参与帧号 |

镜头位姿 JSON 结构：

```json
{
  "schema": "framedag.cameras.v1",
  "coordinateSystem": "opencv-world-to-camera",
  "frameIds": [100, 101],
  "extrinsics": [[[r00, r01, r02, tx], [r10, r11, r12, ty], [r20, r21, r22, tz]], "..."],
  "intrinsics": [[[fx, 0, cx], [0, fy, cy], [0, 0, 1]], "..."],
  "imageSize": [518, 518],
  "convention": "pinhole",
  "inputNames": ["cam_left", "cam_right"],
  "streamIds": ["stream-left", "stream-right"]
}
```

多流多相机场景会额外写入 `inputNames` 与 `streamIds`，用于追踪每帧视角对应的输入与视频流。
约定：`extrinsics` 为 OpenCV 坐标系（x 右、y 下、z 前）下的 world-to-camera 变换
`Xc = R * Xw + t`，与 VGGT 官方 `pose_enc`/`geometry` 输出一致；`intrinsics` 为像素单位。该算子为外部示例，见 [`framedag-example-packs`](https://github.com/framedag/framedag-example-packs)。

可通过算子配置关闭 GLB 导出：`export_glb: false`。自定义算子只要在
`annotations["reconstruction"]` 中输出以下字段，引擎同样会自动生成并关联对应 Artifact：

```json
{
  "point_cloud": {"path": "/path/to/cloud.ply", "glb_path": "/path/to/scene.glb", "sampled_points": 12000},
  "camera_poses": {"path": "/path/to/cameras.json", "frame_count": 2},
  "extrinsics": [[[1,0,0,0],[0,1,0,0],[0,0,1,0]]],
  "intrinsics": [[[500,0,256],[0,500,256],[0,0,1]]],
  "image_size": [512, 512]
}
```

### Artifact 获取

浏览器通过认证接口获取事件 Artifact：

```
GET /v1/events/:id/artifacts/:kind
```

要求 `events:read` scope，文件路径必须位于数据目录、`/tmp/framedag_*` 或
`FRAMEDAG_ARTIFACT_ROOTS` 允许的根目录下。

## 3. 查看器功能

- **PLY 点云/网格**：`PLYLoader` 解析颜色与几何；点云以屏幕空间点大小渲染，网格使用标准光照。
- **GLB/glTF**：`GLTFLoader` 解析节点、网格、点云与材质，支持 glTF 2.0 `POINTS` 与三角网格。
- **镜头位姿**：
  - 按 OpenCV 外参还原相机中心 `C = -R^T t` 与朝向，绘制视锥、局部坐标轴、帧号标签；
  - 按帧顺序连接相机中心轨迹；
  - 右侧面板显示每帧位置与内参 `fx / cx`。
  - 相机局部坐标映射到 Three.js 相机坐标：`right = R[0]`、`up = -R[1]`、`back = -R[2]`。
- **交互**：OrbitControls（左键旋转 / 右键平移 / 滚轮缩放）、自动适配包围盒、重置视角、
  PNG 截图、点大小调节、网格/坐标轴/镜头位姿开关。
- **信息面板**：模型、设备/精度、帧数、采样点数、有效总点数、输入尺寸、推理耗时、深度统计、
  Artifact 下载。
- **历史重建事件**：表格列出最近 `inference.reconstruction` 事件，可一键切换查看。

## 4. 验证

- 核心 `studio` TypeScript + Vite 构建通过，页面集成 `Viewer3D` 组件。
- 外部扩展示例测试与演示位于独立仓库 [`framedag-example-packs`](https://github.com/framedag/framedag-example-packs)，
  不进入本平台默认 CTest。

## 5. 事件视频预览

平台对事件携带的视频类 Artifact 提供通用预览：Studio 重建页检测 `preview_video` 或
`mimeType` 以 `video/` 开头的 Artifact，经认证接口拉取后通过 `<video controls loop muted>`
播放，并在信息区展示 MIME / FPS / 帧数 / 大小等 Artifact 元数据。

示例：[`framedag-example-packs/docs/4D_GAUSSIAN_SPLATTING.md`](https://github.com/framedag/framedag-example-packs/blob/main/docs/4D_GAUSSIAN_SPLATTING.md) 中的 4DGS 外部示例输出
`preview_video`（MP4）以及 PLY / GLB / cameras / `four_d_gaussians` JSON 等自定义 Artifact；
Artifact kind 与内容由外部算子自定义，平台只负责通用存储、鉴权与展示。
