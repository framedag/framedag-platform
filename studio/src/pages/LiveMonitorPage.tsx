import { useCallback, useEffect, useRef, useState } from 'react'
import {
  ArrowDown,
  ArrowLeft,
  ArrowRight,
  ArrowUp,
  Ban,
  Eraser,
  Move,
  Play,
  Save,
  Send,
  ShieldCheck,
  Square,
  Wifi,
  WifiOff,
  Zap,
  ZoomIn,
  ZoomOut,
} from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import { Switch } from '@/components/ui/switch'
import { Label } from '@/components/ui/label'
import {
  buildOverlayWsUrl,
  controlDevicePtz,
  fetchDeployments,
  fetchStreams,
  fireTrigger,
  patchDeploymentNode,
  setDeploymentOverride,
  startDeployment,
  stopDeployment,
} from '@/lib/api'
import type { DeploymentInfo, OverlayFrameMessage, StreamInfo } from '@/lib/types'

interface Props {
  initialDeploymentId?: string
}

export function LiveMonitorPage({ initialDeploymentId }: Props) {
  const [deployments, setDeployments] = useState<DeploymentInfo[]>([])
  const [streams, setStreams] = useState<StreamInfo[]>([])
  const [selectedId, setSelectedId] = useState<string>(initialDeploymentId ?? '')
  const [connected, setConnected] = useState(false)
  const [frame, setFrame] = useState<OverlayFrameMessage | null>(null)
  const [drawMode, setDrawMode] = useState(false)
  const [roiPoints, setRoiPoints] = useState<[number, number][]>([])
  const [ptzOpen, setPtzOpen] = useState(true)
  const [ptzBusy, setPtzBusy] = useState(false)
  const canvasRef = useRef<HTMLCanvasElement | null>(null)
  const imgRef = useRef<HTMLImageElement | null>(null)

  const loadDeps = useCallback(async () => {
    try {
      const [list, sList] = await Promise.all([
        fetchDeployments(),
        fetchStreams().catch(() => [] as StreamInfo[]),
      ])
      setDeployments(list)
      setStreams(sList)
      if (!selectedId && list.length > 0) {
        setSelectedId(initialDeploymentId || list[0].id)
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载部署列表失败')
    }
  }, [initialDeploymentId, selectedId])

  useEffect(() => {
    void loadDeps()
  }, [loadDeps])

  useEffect(() => {
    if (initialDeploymentId) setSelectedId(initialDeploymentId)
  }, [initialDeploymentId])

  const selectedDep = deployments.find((d) => d.id === selectedId)
  const boundStream = selectedDep?.streamId
    ? streams.find((s) => s.id === selectedDep.streamId)
    : undefined

  const handlePtz = async (
    action: 'up' | 'down' | 'left' | 'right' | 'zoom_in' | 'zoom_out' | 'stop',
  ) => {
    if (!boundStream?.deviceId) return
    setPtzBusy(true)
    try {
      const res = await controlDevicePtz(boundStream.deviceId, { action, speed: 4 })
      if (!res.ok) toast.error(res.message || 'PTZ 指令失败')
    } catch (err) {
      toast.error(err instanceof Error ? err.message : 'PTZ 控制失败')
    } finally {
      setPtzBusy(false)
    }
  }

  // Connect WebSocket for live overlay frames
  useEffect(() => {
    if (!selectedId || selectedDep?.status !== 'running') {
      setConnected(false)
      return
    }
    const ws = new WebSocket(buildOverlayWsUrl(selectedId))
    ws.onopen = () => setConnected(true)
    ws.onclose = () => setConnected(false)
    ws.onerror = () => setConnected(false)
    ws.onmessage = (evt) => {
      try {
        const msg = JSON.parse(String(evt.data)) as OverlayFrameMessage
        setFrame(msg)
      } catch {
        // ignore malformed packet
      }
    }
    return () => {
      ws.close()
      setConnected(false)
    }
  }, [selectedId, selectedDep?.status])

  // Draw frame + vector annotations + interactive ROI polygon on Canvas
  useEffect(() => {
    const canvas = canvasRef.current
    if (!canvas || !frame) return
    const ctx = canvas.getContext('2d')
    if (!ctx) return

    const w = frame.width || 640
    const h = frame.height || 360
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w
      canvas.height = h
    }

    const paintOverlay = () => {
      const anns = frame.annotations ?? {}

      // Existing ROI zones
      for (const z of anns.zones ?? []) {
        if (z.points.length < 3) continue
        ctx.save()
        ctx.beginPath()
        ctx.moveTo(z.points[0][0], z.points[0][1])
        for (let i = 1; i < z.points.length; i++) ctx.lineTo(z.points[i][0], z.points[i][1])
        ctx.closePath()
        ctx.fillStyle = 'rgba(245, 158, 11, 0.14)'
        ctx.fill()
        ctx.lineWidth = 2
        ctx.strokeStyle = '#f59e0b'
        ctx.stroke()
        ctx.font = '12px ui-monospace, monospace'
        ctx.fillStyle = '#fef3c7'
        ctx.fillText(z.name, z.points[0][0] + 6, Math.max(14, z.points[0][1] + 16))
        ctx.restore()
      }

      // Detections + track_id
      for (const d of anns.detections ?? []) {
        const [x1, y1, x2, y2] = d.bbox
        ctx.save()
        ctx.strokeStyle = d.label === 'defect' ? '#ef4444' : '#10b981'
        ctx.lineWidth = 2
        ctx.strokeRect(x1, y1, x2 - x1, y2 - y1)
        const tag = `${d.label ?? 'obj'}${d.track_id && d.track_id > 0 ? ` #${d.track_id}` : ''} ${
          d.score !== undefined ? `${(d.score * 100).toFixed(0)}%` : ''
        }`
        ctx.font = '11px ui-monospace, monospace'
        const tw = ctx.measureText(tag).width + 8
        ctx.fillStyle = d.label === 'defect' ? '#ef4444' : '#10b981'
        ctx.fillRect(x1, Math.max(0, y1 - 18), tw, 18)
        ctx.fillStyle = '#ffffff'
        ctx.fillText(tag, x1 + 4, Math.max(12, y1 - 5))
        ctx.restore()
      }

      // Draft ROI polygon being drawn
      if (roiPoints.length > 0) {
        ctx.save()
        ctx.beginPath()
        ctx.moveTo(roiPoints[0][0], roiPoints[0][1])
        for (let i = 1; i < roiPoints.length; i++) ctx.lineTo(roiPoints[i][0], roiPoints[i][1])
        if (roiPoints.length >= 3) ctx.closePath()
        ctx.strokeStyle = '#38bdf8'
        ctx.lineWidth = 2
        ctx.setLineDash([6, 4])
        ctx.stroke()
        ctx.setLineDash([])
        for (const [px, py] of roiPoints) {
          ctx.beginPath()
          ctx.arc(px, py, 4, 0, Math.PI * 2)
          ctx.fillStyle = '#38bdf8'
          ctx.fill()
        }
        ctx.restore()
      }
    }

    if (frame.previewJpegBase64) {
      if (!imgRef.current) imgRef.current = new Image()
      const img = imgRef.current
      img.onload = () => {
        ctx.drawImage(img, 0, 0, w, h)
        paintOverlay()
      }
      img.src = `data:image/jpeg;base64,${frame.previewJpegBase64}`
    } else {
      ctx.fillStyle = '#09090b'
      ctx.fillRect(0, 0, w, h)
      paintOverlay()
    }
  }, [frame, roiPoints])

  const handleCanvasClick = (e: React.MouseEvent<HTMLCanvasElement>) => {
    if (!drawMode || !canvasRef.current) return
    const rect = canvasRef.current.getBoundingClientRect()
    const sx = canvasRef.current.width / rect.width
    const sy = canvasRef.current.height / rect.height
    const x = Math.round((e.clientX - rect.left) * sx)
    const y = Math.round((e.clientY - rect.top) * sy)
    setRoiPoints((pts) => [...pts, [x, y]])
  }

  const handleApplyRoi = async () => {
    if (!selectedId || roiPoints.length < 3) {
      toast.error('请至少在画面上点击 3 个顶点')
      return
    }
    try {
      const zoneNodeId =
        selectedDep?.dag.nodes.find((n) => n.type === 'rule.polygon_zone')?.id ?? 'zone'
      const res = await patchDeploymentNode(selectedId, zoneNodeId, {
        debounce_ms: 1000,
        zones: [{ name: '自定义ROI', points: roiPoints }],
      })
      toast.success(res.liveUpdated ? 'ROI 已热更新生效（不断流）' : 'ROI 已保存至部署配置')
      setRoiPoints([])
      setDrawMode(false)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : 'ROI 热更新失败')
    }
  }

  const handleToggleRun = async () => {
    if (!selectedDep) return
    try {
      if (selectedDep.status === 'running') {
        await stopDeployment(selectedDep.id)
        toast.success('已停止任务')
      } else {
        await startDeployment(selectedDep.id)
        toast.success('已启动任务')
      }
      await loadDeps()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '切换运行状态失败')
    }
  }

  const handleOverride = async (mode: 'force_on' | 'suppress' | 'clear') => {
    if (!selectedDep) return
    try {
      await setDeploymentOverride(selectedDep.id, mode, 1800)
      const labels = {
        force_on: '已强制开启 30 分钟',
        suppress: '已进入维护静默 30 分钟',
        clear: '已清除人工覆写，恢复策略自动调度',
      }
      toast.success(labels[mode])
      await loadDeps()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '设置覆写失败')
    }
  }

  const handleTestTrigger = async () => {
    if (!selectedDep) return
    try {
      const res = await fireTrigger({
        eventType: 'plc_trigger',
        source: 'monitor_ui',
        streamId: selectedDep.streamId,
        deploymentId: selectedDep.id,
        payload: { test: true },
      })
      toast.success(`已发送测试触发事件 (命中 ${res.matchedDeployments.length} 个部署)`)
      await loadDeps()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '发送测试触发失败')
    }
  }

  const activationState = frame?.activationState || selectedDep?.activationState || 'active'
  const activationReason = frame?.activationReason || selectedDep?.activationReason || ''
  const alertEnabled = frame?.alertEnabled ?? true

  const activationBadgeEl = (() => {
    switch (activationState.toUpperCase()) {
      case 'MANUAL_FORCE_ON':
      case 'FORCED_ON':
        return <Badge className="bg-sky-600 hover:bg-sky-600 text-white">强制开启</Badge>
      case 'STANDBY':
        return <Badge className="bg-amber-500 hover:bg-amber-500 text-white">待机</Badge>
      case 'MANUAL_SUPPRESSED':
      case 'SUPPRESSED':
        return <Badge variant="secondary">维护静默</Badge>
      case 'SUSPENDED_OFFLINE':
        return <Badge variant="destructive">流离线挂起</Badge>
      case 'ACTIVE':
      default:
        return <Badge className="bg-emerald-600 hover:bg-emerald-600 text-white">生效中</Badge>
    }
  })()

  const judgement = frame?.annotations?.judgement
  const isOk = judgement ? (judgement.ok ?? judgement.pass ?? true) : null
  const nodeTimingEntries: Array<{ node_id: string; duration_us: number }> = !frame?.nodeTimings
    ? []
    : Array.isArray(frame.nodeTimings)
      ? frame.nodeTimings
      : Object.entries(frame.nodeTimings).map(([node_id, duration_us]) => ({
          node_id,
          duration_us: Number(duration_us) || 0,
        }))

  return (
    <div className="space-y-5">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-wrap items-center gap-3">
          <h1 className="text-xl font-semibold tracking-tight">实时监控与叠加</h1>
          <Select value={selectedId} onValueChange={setSelectedId}>
            <SelectTrigger className="w-[280px]">
              <SelectValue placeholder="选择部署实例" />
            </SelectTrigger>
            <SelectContent>
              {deployments.map((d) => (
                <SelectItem key={d.id} value={d.id}>
                  {d.name} ({d.status === 'running' ? '运行中' : '已停止'})
                </SelectItem>
              ))}
            </SelectContent>
          </Select>
          <Badge variant={connected ? 'default' : 'outline'} className={connected ? 'bg-emerald-600 text-white' : ''}>
            {connected ? <Wifi className="h-3 w-3 mr-1" /> : <WifiOff className="h-3 w-3 mr-1" />}
            {connected ? 'WS 已连接' : '未连接'}
          </Badge>
          {selectedDep && (
            <div className="flex items-center gap-1.5" title={activationReason || undefined}>
              {activationBadgeEl}
            </div>
          )}
        </div>

        <div className="flex items-center gap-2">
          <div className="flex items-center gap-2 rounded-md border px-2.5 py-1.5">
            <Switch id="roi-draw" checked={drawMode} onCheckedChange={setDrawMode} />
            <Label htmlFor="roi-draw" className="text-xs cursor-pointer">
              绘制 ROI 多边形
            </Label>
          </div>
          {roiPoints.length > 0 && (
            <>
              <Button variant="outline" size="sm" onClick={() => setRoiPoints([])}>
                <Eraser className="h-3.5 w-3.5 mr-1" />
                清除 ({roiPoints.length})
              </Button>
              <Button size="sm" onClick={() => void handleApplyRoi()}>
                <Save className="h-3.5 w-3.5 mr-1" />
                热更新 ROI
              </Button>
            </>
          )}
          {selectedDep && (
            <Button variant="outline" size="sm" onClick={() => void handleToggleRun()}>
              {selectedDep.status === 'running' ? (
                <>
                  <Square className="h-3.5 w-3.5 mr-1" />
                  停止
                </>
              ) : (
                <>
                  <Play className="h-3.5 w-3.5 mr-1" />
                  启动
                </>
              )}
            </Button>
          )}
        </div>
      </div>

      <div className="grid grid-cols-1 gap-4 lg:grid-cols-4">
        <Card className="lg:col-span-3 overflow-hidden">
          <CardContent className="p-0 bg-zinc-950 flex items-center justify-center min-h-[380px]">
            {frame ? (
              <canvas
                ref={canvasRef}
                onClick={handleCanvasClick}
                className={`max-h-[540px] w-full object-contain ${drawMode ? 'cursor-crosshair' : ''}`}
              />
            ) : (
              <p className="text-sm text-zinc-400">
                {selectedDep?.status === 'running'
                  ? '正在等待引擎首帧...'
                  : '请先启动或选择一个运行中的部署实例'}
              </p>
            )}
          </CardContent>
        </Card>

        <div className="space-y-4">
          {selectedDep && (
            <Card>
              <CardHeader className="pb-2">
                <CardTitle className="text-sm flex items-center justify-between gap-2">
                  <span className="flex items-center gap-1.5">
                    <ShieldCheck className="h-4 w-4" />
                    生效策略控制
                  </span>
                  {activationBadgeEl}
                </CardTitle>
                <CardDescription className="text-[11px] font-mono truncate" title={activationReason}>
                  {activationReason || '默认持续运行'}
                </CardDescription>
              </CardHeader>
              <CardContent className="space-y-2.5 text-xs">
                <div className="space-y-1 text-[11px]">
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">绑定视频流</span>
                    <span className="font-mono truncate">{selectedDep.streamId || '内置源'}</span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">绑定策略</span>
                    <span className="font-mono truncate">{selectedDep.policyId || '无'}</span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">告警通道</span>
                    <span className="font-mono">{alertEnabled ? 'ENABLED' : 'MUTED'}</span>
                  </div>
                </div>
                <div className="flex flex-wrap gap-1.5 pt-1">
                  <Button
                    variant="outline"
                    size="sm"
                    className="h-7 px-2 text-[11px] flex-1"
                    onClick={() => void handleOverride('force_on')}
                  >
                    <Zap className="h-3 w-3 mr-1 shrink-0" />
                    强制开启
                  </Button>
                  <Button
                    variant="outline"
                    size="sm"
                    className="h-7 px-2 text-[11px] flex-1"
                    onClick={() => void handleOverride('suppress')}
                  >
                    <Ban className="h-3 w-3 mr-1 shrink-0" />
                    维护静默
                  </Button>
                  <Button
                    variant="ghost"
                    size="sm"
                    className="h-7 px-2 text-[11px]"
                    onClick={() => void handleOverride('clear')}
                  >
                    清除覆写
                  </Button>
                </div>
                <Button
                  variant="secondary"
                  size="sm"
                  className="w-full h-7 text-xs"
                  onClick={() => void handleTestTrigger()}
                >
                  <Send className="h-3 w-3 mr-1" />
                  发送测试触发 (plc_trigger)
                </Button>
              </CardContent>
            </Card>
          )}

          {boundStream?.ptzSupported && boundStream?.deviceId && (
            <Card>
              <CardHeader className="pb-2">
                <div className="flex items-center justify-between gap-2">
                  <CardTitle className="text-sm flex items-center gap-1.5">
                    <Move className="h-4 w-4" />
                    云台 PTZ 快捷控制
                  </CardTitle>
                  <Button
                    variant="ghost"
                    size="sm"
                    className="h-6 px-2 text-[11px]"
                    onClick={() => setPtzOpen((v) => !v)}
                  >
                    {ptzOpen ? '收起' : '展开'}
                  </Button>
                </div>
                <CardDescription className="text-[11px] font-mono truncate">
                  {boundStream.deviceName || boundStream.deviceId}
                </CardDescription>
              </CardHeader>
              {ptzOpen && (
                <CardContent className="space-y-2.5">
                  <div className="grid grid-cols-3 gap-1.5 w-32 mx-auto">
                    <div />
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('up')} title="上">
                      <ArrowUp className="h-3.5 w-3.5" />
                    </Button>
                    <div />
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('left')} title="左">
                      <ArrowLeft className="h-3.5 w-3.5" />
                    </Button>
                    <Button variant="secondary" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('stop')} title="停止">
                      <Square className="h-3 w-3" />
                    </Button>
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('right')} title="右">
                      <ArrowRight className="h-3.5 w-3.5" />
                    </Button>
                    <div />
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('down')} title="下">
                      <ArrowDown className="h-3.5 w-3.5" />
                    </Button>
                    <div />
                  </div>
                  <div className="flex gap-1.5">
                    <Button variant="outline" size="sm" className="h-7 text-[11px] flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_in')}>
                      <ZoomIn className="h-3 w-3 mr-1" />
                      放大
                    </Button>
                    <Button variant="outline" size="sm" className="h-7 text-[11px] flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_out')}>
                      <ZoomOut className="h-3 w-3 mr-1" />
                      缩小
                    </Button>
                  </div>
                </CardContent>
              )}
            </Card>
          )}

          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">实时指标</CardTitle>
              <CardDescription className="text-xs font-mono">
                Frame #{frame?.frameId ?? 0}
              </CardDescription>
            </CardHeader>
            <CardContent className="space-y-2 text-sm tabular-nums">
              <div className="flex justify-between">
                <span className="text-muted-foreground">处理帧率</span>
                <span className="font-semibold">{frame ? frame.fps.toFixed(1) : '0.0'} FPS</span>
              </div>
              <div className="flex justify-between">
                <span className="text-muted-foreground">丢帧计数</span>
                <span className="font-mono">{frame?.droppedFrames ?? 0}</span>
              </div>
              <div className="flex justify-between">
                <span className="text-muted-foreground">检出目标</span>
                <span className="font-mono">{frame?.annotations?.detections?.length ?? 0}</span>
              </div>
              <div className="flex justify-between items-center">
                <span className="text-muted-foreground">质检判定</span>
                {isOk !== null ? (
                  <Badge
                    className={
                      isOk
                        ? 'bg-emerald-600 text-white'
                        : 'bg-red-600 text-white'
                    }
                  >
                    {isOk ? 'OK' : 'NG'}
                  </Badge>
                ) : (
                  <span className="text-xs text-muted-foreground">—</span>
                )}
              </div>
            </CardContent>
          </Card>

          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">逐节点耗时</CardTitle>
            </CardHeader>
            <CardContent className="space-y-1.5">
              {nodeTimingEntries.length === 0 ? (
                <p className="text-xs text-muted-foreground">等待数据...</p>
              ) : (
                nodeTimingEntries.map((t) => (
                  <div key={t.node_id} className="flex justify-between text-xs font-mono tabular-nums">
                    <span className="text-muted-foreground truncate">{t.node_id}</span>
                    <span>{(t.duration_us / 1000).toFixed(2)} ms</span>
                  </div>
                ))
              )}
            </CardContent>
          </Card>

          {(frame?.annotations?.measurements?.length ?? 0) > 0 && (
            <Card>
              <CardHeader className="pb-2">
                <CardTitle className="text-sm">几何测量</CardTitle>
              </CardHeader>
              <CardContent className="space-y-1.5">
                {frame?.annotations?.measurements?.slice(0, 5).map((m, idx) => (
                  <div key={`${m.name}-${idx}`} className="flex justify-between text-xs tabular-nums">
                    <span className="truncate text-muted-foreground">{m.name}</span>
                    <span className={m.pass === false ? 'text-red-500 font-medium' : 'text-emerald-600'}>
                      {m.value.toFixed(2)} {m.unit ?? 'mm'}
                    </span>
                  </div>
                ))}
              </CardContent>
            </Card>
          )}
        </div>
      </div>
    </div>
  )
}
