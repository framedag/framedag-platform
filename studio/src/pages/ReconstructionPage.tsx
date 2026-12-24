import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import {
  Axis3d,
  Box,
  Camera,
  Download,
  Eye,
  Grid3x3,
  RefreshCw,
  RotateCcw,
  Upload,
} from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import { Viewer3D, type Viewer3DHandle } from '@/components/Viewer3D'
import {
  downloadEventArtifact,
  eventArtifactPath,
  fetchAuthedBlobUrl,
  fetchAuthedJson,
  fetchEventsPage,
  fetchEventDetail,
} from '@/lib/api'
import {
  cameraCenterFromExtrinsic,
  formatNumber,
  normalizeCameraPoses,
  normalizeReconstructionPayload,
} from '@/lib/reconstruction3d'
import type {
  CameraPosesArtifact,
  EventArtifactInfo,
  FrameDAGEventInfo,
  ReconstructionPayload,
  Viewer3DStats,
} from '@/lib/types'

interface Props {
  initialEventId?: string
}

const VIEWER_ARTIFACT_KINDS = new Set(['glb', 'mesh', 'point_cloud'])

function artifactExtension(kind: string, mimeType?: string): string {
  const mime = (mimeType || '').toLowerCase()
  if (kind === 'glb' || mime.includes('gltf-binary')) return '.glb'
  if (kind === 'point_cloud' || mime.includes('ply')) return '.ply'
  if (kind === 'camera_poses' || mime.includes('json')) return '.json'
  if (mime.includes('gltf')) return '.gltf'
  return ''
}

function artifactIsGlb(a: EventArtifactInfo): boolean {
  return (
    a.kind === 'glb' ||
    a.kind === 'mesh' ||
    Boolean(a.mimeType?.toLowerCase().includes('gltf'))
  )
}

function artifactIsPly(a: EventArtifactInfo): boolean {
  return (
    a.kind === 'point_cloud' ||
    Boolean(a.mimeType?.toLowerCase().includes('ply'))
  )
}

export function ReconstructionPage({ initialEventId }: Props) {
  const [events, setEvents] = useState<FrameDAGEventInfo[]>([])
  const [loadingEvents, setLoadingEvents] = useState(false)
  const [selectedId, setSelectedId] = useState(initialEventId ?? '')
  const [localMode, setLocalMode] = useState(false)
  const [sourceUrl, setSourceUrl] = useState('')
  const [sourceFormat, setSourceFormat] = useState<'ply' | 'glb'>('ply')
  const [sourceName, setSourceName] = useState('')
  const [artifactKind, setArtifactKind] = useState<'glb' | 'point_cloud'>('glb')
  const [artifactLoading, setArtifactLoading] = useState(false)
  const [cameras, setCameras] = useState<ReconstructionPayload | CameraPosesArtifact | null>(null)
  const [cameraSource, setCameraSource] = useState('')
  const [pointSize, setPointSize] = useState(3)
  const [showCameras, setShowCameras] = useState(true)
  const [showGrid, setShowGrid] = useState(true)
  const [showAxes, setShowAxes] = useState(true)
  const [viewerStats, setViewerStats] = useState<Viewer3DStats | null>(null)
  const [viewerError, setViewerError] = useState('')
  const viewerRef = useRef<Viewer3DHandle | null>(null)
  const fileInputRef = useRef<HTMLInputElement | null>(null)
  const ownedUrlRef = useRef('')
  const dragActiveRef = useRef(false)
  const [dragActive, setDragActive] = useState(false)
  void dragActiveRef

  const replaceOwnedUrl = useCallback((next: string) => {
    if (ownedUrlRef.current) URL.revokeObjectURL(ownedUrlRef.current)
    ownedUrlRef.current = next
    setSourceUrl(next)
  }, [])

  useEffect(() => {
    return () => {
      if (ownedUrlRef.current) URL.revokeObjectURL(ownedUrlRef.current)
    }
  }, [])

  const loadEvents = useCallback(async () => {
    setLoadingEvents(true)
    try {
      const page = await fetchEventsPage({
        eventType: 'inference.reconstruction',
        limit: 100,
        order: 'desc',
      })
      let loadedEvents = page.events
      if (initialEventId && !loadedEvents.some((e) => e.id === initialEventId)) {
        try {
          const detail = await fetchEventDetail(initialEventId)
          loadedEvents = [detail, ...loadedEvents]
        } catch {
          // Event may have been deleted or is not accessible.
        }
      }
      setEvents(loadedEvents)
      setSelectedId((prev) => {
        if (prev && loadedEvents.some((e) => e.id === prev)) return prev
        if (initialEventId && loadedEvents.some((e) => e.id === initialEventId)) {
          return initialEventId
        }
        return loadedEvents[0]?.id ?? ''
      })
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载重建事件失败')
    } finally {
      setLoadingEvents(false)
    }
  }, [initialEventId])

  useEffect(() => {
    if (initialEventId) {
      setLocalMode(false)
      setSelectedId(initialEventId)
    }
    void loadEvents()
  }, [initialEventId, loadEvents])

  const selectedEvent = useMemo(
    () => events.find((e) => e.id === selectedId) ?? null,
    [events, selectedId],
  )
  const selectedRec = useMemo(
    () => normalizeReconstructionPayload(selectedEvent?.payload),
    [selectedEvent],
  )
  const artifacts = useMemo(() => selectedEvent?.artifacts ?? [], [selectedEvent])
  const glbArtifact = useMemo(() => artifacts.find(artifactIsGlb), [artifacts])
  const plyArtifact = useMemo(() => artifacts.find(artifactIsPly), [artifacts])
  const cameraArtifact = useMemo(
    () => artifacts.find((a) => a.kind === 'camera_poses' || a.mimeType?.includes('json')),
    [artifacts],
  )
  const normalizedCameras = useMemo(() => normalizeCameraPoses(cameras), [cameras])
  const cameraRows = useMemo(() => {
    if (!normalizedCameras) return []
    return normalizedCameras.extrinsics.map((ext, index) => {
      const center = cameraCenterFromExtrinsic(ext)
      const k = normalizedCameras.intrinsics?.[index]
      return {
        index,
        frameId: normalizedCameras.frameIds[index] ?? index,
        center,
        fx: k?.[0]?.[0],
        fy: k?.[1]?.[1],
        cx: k?.[0]?.[2],
        cy: k?.[1]?.[2],
      }
    })
  }, [normalizedCameras])

  // Pick a default artifact kind when switching events.
  useEffect(() => {
    if (localMode) return
    if (!selectedEvent) {
      setCameras(null)
      setCameraSource('')
      return
    }
    if (glbArtifact) setArtifactKind('glb')
    else if (plyArtifact) setArtifactKind('point_cloud')
  }, [localMode, selectedEvent, glbArtifact, plyArtifact])

  // Load selected event artifact (GLB preferred, else PLY) as an authenticated blob URL.
  useEffect(() => {
    if (localMode || !selectedEvent || !artifactKind) return
    const artifact =
      artifactKind === 'glb'
        ? glbArtifact ?? artifacts.find(artifactIsGlb)
        : plyArtifact ?? artifacts.find(artifactIsPly)
    if (!artifact) {
      replaceOwnedUrl('')
      setSourceName('')
      return
    }
    let cancelled = false
    setArtifactLoading(true)
    setViewerError('')
    void (async () => {
      try {
        const url = await fetchAuthedBlobUrl(eventArtifactPath(selectedEvent.id, artifact.kind))
        if (cancelled) {
          URL.revokeObjectURL(url)
          return
        }
        if (ownedUrlRef.current) URL.revokeObjectURL(ownedUrlRef.current)
        ownedUrlRef.current = url
        setSourceUrl(url)
        setSourceFormat(artifactIsGlb(artifact) ? 'glb' : 'ply')
        setSourceName(`${selectedEvent.id} · ${artifact.kind}`)
      } catch (err) {
        if (cancelled) return
        setViewerError(err instanceof Error ? err.message : '加载 3D Artifact 失败')
        replaceOwnedUrl('')
      } finally {
        if (!cancelled) setArtifactLoading(false)
      }
    })()
    return () => {
      cancelled = true
    }
  }, [localMode, selectedEvent, artifactKind, glbArtifact, plyArtifact, artifacts, replaceOwnedUrl])

  // Load camera poses from event payload, falling back to camera_poses JSON artifact.
  useEffect(() => {
    if (localMode || !selectedEvent) return
    let cancelled = false
    setViewerError('')
    if (selectedRec.extrinsics && selectedRec.extrinsics.length > 0) {
      setCameras(selectedRec)
      setCameraSource('event payload')
      return
    }
    if (!cameraArtifact) {
      setCameras(null)
      setCameraSource('')
      return
    }
    void (async () => {
      try {
        const data = await fetchAuthedJson<CameraPosesArtifact>(
          eventArtifactPath(selectedEvent.id, cameraArtifact.kind),
        )
        if (cancelled) return
        setCameras(data)
        setCameraSource(`${cameraArtifact.kind} artifact`)
      } catch (err) {
        if (cancelled) return
        setCameras(null)
        setCameraSource('')
        setViewerError(err instanceof Error ? err.message : '加载镜头位姿失败')
      }
    })()
    return () => {
      cancelled = true
    }
  }, [localMode, selectedEvent, selectedRec, cameraArtifact])

  const handleFiles = useCallback(
    async (fileList: FileList | File[]) => {
      const files = Array.from(fileList)
      if (files.length === 0) return
      for (const file of files) {
        const lower = file.name.toLowerCase()
        if (lower.endsWith('.ply')) {
          setLocalMode(true)
          setSelectedId('')
          setSourceFormat('ply')
          setSourceName(file.name)
          setViewerError('')
          replaceOwnedUrl(URL.createObjectURL(file))
        } else if (lower.endsWith('.glb') || lower.endsWith('.gltf')) {
          setLocalMode(true)
          setSelectedId('')
          setSourceFormat('glb')
          setSourceName(file.name)
          setViewerError('')
          replaceOwnedUrl(URL.createObjectURL(file))
        } else if (lower.endsWith('.json')) {
          try {
            const data = JSON.parse(await file.text()) as Record<string, unknown>
            const rec = normalizeReconstructionPayload(data)
            const normalized = normalizeCameraPoses(rec) ?? normalizeCameraPoses(data)
            if (!normalized) throw new Error('JSON 中未找到 extrinsics 镜头位姿数组')
            setCameras(rec.extrinsics ? rec : (data as CameraPosesArtifact))
            setCameraSource(file.name)
            toast.success(`已加载镜头位姿: ${file.name} (${normalized.extrinsics.length} 帧)`)
          } catch (err) {
            toast.error(err instanceof Error ? err.message : '镜头位姿 JSON 解析失败')
          }
        } else {
          toast.error(`不支持的 3D 文件: ${file.name}（支持 .ply / .glb / .gltf / .json）`)
        }
      }
    },
    [replaceOwnedUrl],
  )

  const handleDownload = async (artifact: EventArtifactInfo) => {
    if (!selectedEvent) return
    try {
      const ext = artifactExtension(artifact.kind, artifact.mimeType)
      await downloadEventArtifact(
        selectedEvent.id,
        artifact.kind,
        `${selectedEvent.id}_${artifact.kind}${ext}`,
      )
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '下载失败')
    }
  }

  const handleSnapshot = () => {
    const dataUrl = viewerRef.current?.capturePng()
    if (!dataUrl) {
      toast.error('3D 画布尚未就绪')
      return
    }
    const a = document.createElement('a')
    a.href = dataUrl
    a.download = `framedag_3d_${selectedEvent?.id ?? (sourceName || 'view')}.png`
    a.click()
  }

  const busy = loadingEvents || artifactLoading
  const emptyScene = !sourceUrl && !cameras && !busy

  const rec = selectedRec
  const pc = rec.point_cloud ?? {}
  const depthStats = rec.depth_stats ?? []

  return (
    <div className="space-y-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">三维重建查看器</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            在浏览器中直接查看 PLY / GLB 点云与网格、镜头位姿、深度统计；支持重建事件加载与本地文件拖入
          </p>
        </div>
        <div className="flex flex-wrap items-center gap-2">
          <select
            className="h-8 max-w-[360px] rounded-md border bg-background px-2 text-xs"
            value={localMode ? '' : selectedId}
            onChange={(e) => {
              const v = e.target.value
              setLocalMode(false)
              setSelectedId(v)
            }}
          >
            {localMode && <option value="">本地文件: {sourceName}</option>}
            {!localMode && events.length === 0 && <option value="">暂无重建事件</option>}
            {events.map((ev) => {
              const p = normalizeReconstructionPayload(ev.payload)
              const pts = p.point_cloud?.sampled_points ?? 0
              return (
                <option key={ev.id} value={ev.id}>
                  {new Date(ev.timestampMs).toLocaleString()} · {pts} pts · {ev.id}
                </option>
              )
            })}
          </select>
          <Button variant="outline" size="sm" onClick={() => void loadEvents()} disabled={busy}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            刷新
          </Button>
          <Button
            variant="outline"
            size="sm"
            onClick={() => fileInputRef.current?.click()}
          >
            <Upload className="h-3.5 w-3.5 mr-1.5" />
            打开本地 PLY / GLB / JSON
          </Button>
          <input
            ref={fileInputRef}
            type="file"
            multiple
            accept=".ply,.glb,.gltf,.json,model/gltf-binary,application/json"
            className="hidden"
            onChange={(e) => {
              if (e.target.files) void handleFiles(e.target.files)
              e.target.value = ''
            }}
          />
        </div>
      </div>

      <div className="grid grid-cols-1 gap-4 lg:grid-cols-4">
        <Card className="lg:col-span-3 overflow-hidden">
          <div className="flex flex-wrap items-center gap-2 border-b bg-card px-3 py-2">
            {(glbArtifact || plyArtifact) && !localMode && (
              <div className="flex items-center gap-1 rounded-md border p-0.5">
                <Button
                  size="sm"
                  variant={artifactKind === 'glb' ? 'default' : 'ghost'}
                  className="h-6 px-2 text-[11px]"
                  disabled={!glbArtifact}
                  onClick={() => setArtifactKind('glb')}
                >
                  GLB 模型
                </Button>
                <Button
                  size="sm"
                  variant={artifactKind === 'point_cloud' ? 'default' : 'ghost'}
                  className="h-6 px-2 text-[11px]"
                  disabled={!plyArtifact}
                  onClick={() => setArtifactKind('point_cloud')}
                >
                  PLY 点云
                </Button>
              </div>
            )}
            <div className="flex items-center gap-3 text-[11px]">
              <label className="flex items-center gap-1 cursor-pointer">
                <input
                  type="checkbox"
                  checked={showCameras}
                  onChange={(e) => setShowCameras(e.target.checked)}
                />
                <Eye className="h-3 w-3" />
                镜头位姿
              </label>
              <label className="flex items-center gap-1 cursor-pointer">
                <input
                  type="checkbox"
                  checked={showGrid}
                  onChange={(e) => setShowGrid(e.target.checked)}
                />
                <Grid3x3 className="h-3 w-3" />
                网格
              </label>
              <label className="flex items-center gap-1 cursor-pointer">
                <input
                  type="checkbox"
                  checked={showAxes}
                  onChange={(e) => setShowAxes(e.target.checked)}
                />
                <Axis3d className="h-3 w-3" />
                坐标轴
              </label>
              <label className="flex items-center gap-1">
                点大小
                <input
                  type="range"
                  min={1}
                  max={12}
                  step={0.5}
                  value={pointSize}
                  onChange={(e) => setPointSize(Number(e.target.value))}
                  className="w-20 accent-primary"
                />
                <span className="tabular-nums text-muted-foreground w-6">{pointSize}</span>
              </label>
            </div>
            <div className="ml-auto flex items-center gap-1.5">
              {viewerStats && (
                <span className="text-[11px] font-mono text-muted-foreground mr-1">
                  {viewerStats.points > 0
                    ? `${viewerStats.points} pts`
                    : `${viewerStats.triangles} tris`}
                  {viewerStats.cameras > 0 ? ` · ${viewerStats.cameras} cams` : ''}
                </span>
              )}
              <Button
                size="sm"
                variant="outline"
                className="h-7 px-2 text-[11px]"
                onClick={() => viewerRef.current?.resetView()}
              >
                <RotateCcw className="h-3 w-3 mr-1" />
                重置视角
              </Button>
              <Button
                size="sm"
                variant="outline"
                className="h-7 px-2 text-[11px]"
                onClick={handleSnapshot}
              >
                <Camera className="h-3 w-3 mr-1" />
                截图
              </Button>
            </div>
          </div>
          <div
            className="relative h-[620px]"
            onDragOver={(e) => {
              e.preventDefault()
              if (!dragActive) {
                dragActiveRef.current = true
                setDragActive(true)
              }
            }}
            onDragLeave={() => {
              dragActiveRef.current = false
              setDragActive(false)
            }}
            onDrop={(e) => {
              e.preventDefault()
              dragActiveRef.current = false
              setDragActive(false)
              if (e.dataTransfer.files?.length) void handleFiles(e.dataTransfer.files)
            }}
          >
            <Viewer3D
              ref={viewerRef}
              sourceUrl={sourceUrl}
              sourceFormat={sourceFormat}
              cameras={cameras}
              pointSize={pointSize}
              showCameras={showCameras}
              showGrid={showGrid}
              showAxes={showAxes}
              loading={busy}
              error={viewerError}
              className="min-h-0 h-full"
              onStats={setViewerStats}
              onViewerError={setViewerError}
            />
            {dragActive && (
              <div className="pointer-events-none absolute inset-0 z-20 flex items-center justify-center border-2 border-dashed border-primary bg-primary/10 text-sm font-medium">
                松开以加载 PLY / GLB / 镜头位姿 JSON
              </div>
            )}
            {emptyScene && (
              <div className="pointer-events-none absolute inset-0 z-[5] flex flex-col items-center justify-center gap-2 text-sm text-zinc-400">
                <Box className="h-10 w-10 opacity-60" />
                <div>暂无三维重建结果</div>
                <div className="text-xs text-zinc-500">
                  运行包含 `vggt_reconstruct_py` 的流水线，或拖入本地 .ply / .glb / .json 文件
                </div>
              </div>
            )}
          </div>
          <div className="flex flex-wrap items-center justify-between gap-2 border-t px-3 py-2 text-[11px] text-muted-foreground">
            <span className="font-mono truncate">
              {sourceName ? `当前场景: ${sourceName}` : '未加载场景'}
              {cameraSource ? ` · 镜头位姿: ${cameraSource}` : ''}
            </span>
            <span>左键旋转 · 右键平移 · 滚轮缩放 · 拖拽文件到画布</span>
          </div>
        </Card>

        <div className="space-y-4">
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm flex items-center gap-1.5">
                <Box className="h-4 w-4" />
                重建信息
              </CardTitle>
              <CardDescription className="text-[11px] font-mono truncate">
                {selectedEvent ? selectedEvent.id : sourceName || '本地场景'}
              </CardDescription>
            </CardHeader>
            <CardContent className="space-y-2 text-xs">
              {selectedEvent ? (
                <>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">模型</span>
                    <span className="font-mono truncate">{rec.model || '—'}</span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">设备 / 精度</span>
                    <span className="font-mono">
                      {rec.device || '—'} / {rec.dtype || '—'}
                    </span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">视图/帧数</span>
                    <span className="font-mono">
                      {rec.frame_count ?? rec.frame_ids?.length ?? 0}
                      {rec.frame_ids?.length ? ` (${rec.frame_ids.join(', ')})` : ''}
                    </span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">采样点数</span>
                    <span className="font-mono tabular-nums">{pc.sampled_points ?? 0}</span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">有效总点数</span>
                    <span className="font-mono tabular-nums">{pc.total_valid_points ?? 0}</span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">输入尺寸</span>
                    <span className="font-mono">
                      {rec.input_size ? `${rec.input_size[1]}×${rec.input_size[0]}` : '—'}
                    </span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">推理耗时</span>
                    <span className="font-mono tabular-nums">{rec.elapsed_ms ?? 0} ms</span>
                  </div>
                </>
              ) : (
                <div className="text-muted-foreground">当前为本地文件预览。</div>
              )}
              {depthStats.length > 0 && (
                <div className="pt-2 border-t">
                  <div className="text-[11px] font-medium mb-1">深度统计</div>
                  <div className="space-y-1">
                    {depthStats.slice(0, 8).map((d) => (
                      <div key={d.frame} className="flex justify-between font-mono text-[11px] tabular-nums">
                        <span className="text-muted-foreground">frame {d.frame}</span>
                        <span>
                          {formatNumber(d.min, 3)} ~ {formatNumber(d.max, 3)} (avg{' '}
                          {formatNumber(d.mean, 3)})
                        </span>
                      </div>
                    ))}
                  </div>
                </div>
              )}
            </CardContent>
          </Card>

          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm flex items-center gap-1.5">
                <Axis3d className="h-4 w-4" />
                镜头位姿
              </CardTitle>
              <CardDescription className="text-[11px]">
                OpenCV world-to-camera 约定 · 黄/蓝/红彩色视锥与相机中心轨迹
              </CardDescription>
            </CardHeader>
            <CardContent className="p-0">
              <Table>
                <TableHeader>
                  <TableRow>
                    <TableHead className="text-[11px] h-7">帧</TableHead>
                    <TableHead className="text-[11px] h-7">位置 (X,Y,Z)</TableHead>
                    <TableHead className="text-[11px] h-7">内参 fx / cx</TableHead>
                  </TableRow>
                </TableHeader>
                <TableBody>
                  {cameraRows.length === 0 && (
                    <TableRow>
                      <TableCell colSpan={3} className="text-[11px] text-muted-foreground">
                        暂无镜头位姿数据
                      </TableCell>
                    </TableRow>
                  )}
                  {cameraRows.slice(0, 12).map((row) => (
                    <TableRow key={`${row.index}-${row.frameId}`}>
                      <TableCell className="text-[11px] font-mono py-1.5">
                        #{row.frameId}
                      </TableCell>
                      <TableCell className="text-[11px] font-mono tabular-nums py-1.5">
                        {row.center
                          ? `${formatNumber(row.center[0], 2)}, ${formatNumber(row.center[1], 2)}, ${formatNumber(row.center[2], 2)}`
                          : '—'}
                      </TableCell>
                      <TableCell className="text-[11px] font-mono tabular-nums py-1.5">
                        {formatNumber(row.fx, 1)} / {formatNumber(row.cx, 1)}
                      </TableCell>
                    </TableRow>
                  ))}
                </TableBody>
              </Table>
              {cameraRows.length > 12 && (
                <div className="border-t px-3 py-1.5 text-[11px] text-muted-foreground">
                  共 {cameraRows.length} 个镜头，仅显示前 12 个
                </div>
              )}
            </CardContent>
          </Card>

          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm flex items-center gap-1.5">
                <Download className="h-4 w-4" />
                三维 Artifacts
              </CardTitle>
            </CardHeader>
            <CardContent className="space-y-1.5">
              {artifacts.length === 0 && (
                <div className="text-xs text-muted-foreground">暂无关联 Artifact</div>
              )}
              {artifacts.map((a) => (
                <div key={`${a.kind}-${a.path}`} className="flex items-center justify-between gap-2">
                  <div className="min-w-0">
                    <div className="flex items-center gap-1.5">
                      <Badge variant="outline" className="text-[10px]">
                        {a.kind}
                      </Badge>
                      {VIEWER_ARTIFACT_KINDS.has(a.kind) && (
                        <span className="text-[10px] text-muted-foreground">可预览</span>
                      )}
                    </div>
                    <div className="text-[10px] font-mono text-muted-foreground truncate">
                      {a.mimeType || 'application/octet-stream'} ·{' '}
                      {a.sizeBytes ? `${(a.sizeBytes / 1024).toFixed(1)} KB` : '—'}
                    </div>
                  </div>
                  {selectedEvent && (
                    <Button
                      variant="ghost"
                      size="sm"
                      className="h-6 px-2 text-[11px] shrink-0"
                      onClick={() => void handleDownload(a)}
                    >
                      下载
                    </Button>
                  )}
                </div>
              ))}
            </CardContent>
          </Card>
        </div>
      </div>

      {events.length > 0 && (
        <Card>
          <CardHeader className="pb-2">
            <CardTitle className="text-sm">历史三维重建事件 ({events.length})</CardTitle>
          </CardHeader>
          <CardContent className="p-0">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead className="text-xs">时间</TableHead>
                  <TableHead className="text-xs">事件 ID</TableHead>
                  <TableHead className="text-xs">模型</TableHead>
                  <TableHead className="text-xs">帧数</TableHead>
                  <TableHead className="text-xs">点数</TableHead>
                  <TableHead className="text-xs">设备</TableHead>
                  <TableHead className="text-xs text-right">操作</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                {events.slice(0, 12).map((ev) => {
                  const p = normalizeReconstructionPayload(ev.payload)
                  return (
                    <TableRow
                      key={ev.id}
                      className={selectedId === ev.id && !localMode ? 'bg-muted/40' : ''}
                    >
                      <TableCell className="text-xs tabular-nums">
                        {new Date(ev.timestampMs).toLocaleString()}
                      </TableCell>
                      <TableCell className="text-xs font-mono">{ev.id}</TableCell>
                      <TableCell className="text-xs font-mono">{p.model || '—'}</TableCell>
                      <TableCell className="text-xs tabular-nums">{p.frame_count ?? 0}</TableCell>
                      <TableCell className="text-xs tabular-nums">
                        {p.point_cloud?.sampled_points ?? 0}
                      </TableCell>
                      <TableCell className="text-xs font-mono">
                        {p.device || '—'} / {p.dtype || '—'}
                      </TableCell>
                      <TableCell className="text-right">
                        <Button
                          size="sm"
                          variant="outline"
                          className="h-7 text-xs"
                          onClick={() => {
                            setLocalMode(false)
                            setSelectedId(ev.id)
                          }}
                        >
                          查看 3D
                        </Button>
                      </TableCell>
                    </TableRow>
                  )
                })}
              </TableBody>
            </Table>
          </CardContent>
        </Card>
      )}
    </div>
  )
}
