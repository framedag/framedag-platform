// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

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
import { PageHeader } from '@/components/PageHeader'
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
import { useI18n } from '@/i18n/I18nContext'
import type { DeploymentInfo, OverlayFrameMessage, StreamInfo } from '@/lib/types'

interface Props {
  initialDeploymentId?: string
}

export function LiveMonitorPage({ initialDeploymentId }: Props) {
  const { t } = useI18n()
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
      toast.error(err instanceof Error ? err.message : t('Failed to load deployments'))
    }
  }, [initialDeploymentId, selectedId, t])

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
      if (!res.ok) toast.error(res.message || t('PTZ command failed'))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('PTZ control failed'))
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
      toast.error(t('Click at least 3 vertices on the image'))
      return
    }
    try {
      const zoneNodeId =
        selectedDep?.dag.nodes.find((n) => n.type === 'rule.polygon_zone')?.id ?? 'zone'
      const res = await patchDeploymentNode(selectedId, zoneNodeId, {
        debounce_ms: 1000,
        zones: [{ name: t('Custom ROI'), points: roiPoints }],
      })
      toast.success(res.liveUpdated ? t('ROI hot-updated without interrupting the stream') : t('ROI saved to deployment configuration'))
      setRoiPoints([])
      setDrawMode(false)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('ROI hot update failed'))
    }
  }

  const handleToggleRun = async () => {
    if (!selectedDep) return
    try {
      if (selectedDep.status === 'running') {
        await stopDeployment(selectedDep.id)
        toast.success(t('Task stopped'))
      } else {
        await startDeployment(selectedDep.id)
        toast.success(t('Task started'))
      }
      await loadDeps()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to toggle run state'))
    }
  }

  const handleOverride = async (mode: 'force_on' | 'suppress' | 'clear') => {
    if (!selectedDep) return
    try {
      await setDeploymentOverride(selectedDep.id, mode, 1800)
      const labels = {
        force_on: t('Forced on for 30 minutes'),
        suppress: t('Maintenance suppression enabled for 30 minutes'),
        clear: t('Manual override cleared; policy auto-scheduling restored'),
      }
      toast.success(labels[mode])
      await loadDeps()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to set override'))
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
      toast.success(t('Test trigger event sent ({count} deployments matched)', { count: res.matchedDeployments.length }))
      await loadDeps()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to send test trigger'))
    }
  }

  const activationState = frame?.activationState || selectedDep?.activationState || 'active'
  const activationReason = frame?.activationReason || selectedDep?.activationReason || ''
  const alertEnabled = frame?.alertEnabled ?? true

  const activationBadgeEl = (() => {
    switch (activationState.toUpperCase()) {
      case 'MANUAL_FORCE_ON':
      case 'FORCED_ON':
        return <Badge variant="info">{t('Forced On')}</Badge>
      case 'STANDBY':
        return <Badge variant="warning">{t('Standby')}</Badge>
      case 'MANUAL_SUPPRESSED':
      case 'SUPPRESSED':
        return <Badge variant="secondary">{t('Maintenance Muted')}</Badge>
      case 'SUSPENDED_OFFLINE':
        return <Badge variant="destructive">{t('Suspended (Stream Offline)')}</Badge>
      case 'ACTIVE':
      default:
        return <Badge variant="success">{t('Active')}</Badge>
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
    <div className="space-y-6">
      <PageHeader
        title={t('Live Monitor & Overlays')}
        description={t('Watch live overlay frames, activation policy state and per-node latency')}
        actions={
          <>
            <Select value={selectedId} onValueChange={setSelectedId}>
              <SelectTrigger className="h-8 w-[min(280px,60vw)] text-xs">
                <SelectValue placeholder={t('Select a deployment')} />
              </SelectTrigger>
              <SelectContent>
                {deployments.map((d) => (
                  <SelectItem key={d.id} value={d.id}>
                    {d.name} ({d.status === 'running' ? t('Running') : t('Stopped')})
                  </SelectItem>
                ))}
              </SelectContent>
            </Select>
            <Badge variant={connected ? 'success' : 'outline'}>
              {connected ? <Wifi className="h-3 w-3" /> : <WifiOff className="h-3 w-3" />}
              {connected ? t('WS Connected') : t('Disconnected')}
            </Badge>
            {selectedDep && (
              <div className="flex items-center gap-1.5" title={activationReason ? t(activationReason) : undefined}>
                {activationBadgeEl}
              </div>
            )}
            <div className="flex h-8 items-center gap-2 rounded-control bg-surface px-2.5 shadow-btn">
              <Switch id="roi-draw" checked={drawMode} onCheckedChange={setDrawMode} />
              <Label htmlFor="roi-draw" className="text-xs cursor-pointer">
                {t('Draw ROI Polygon')}
              </Label>
            </div>
            {roiPoints.length > 0 && (
              <>
                <Button variant="outline" size="sm" onClick={() => setRoiPoints([])}>
                  <Eraser className="h-3.5 w-3.5" />
                  {t('Clear')} ({roiPoints.length})
                </Button>
                <Button size="sm" onClick={() => void handleApplyRoi()}>
                  <Save className="h-3.5 w-3.5" />
                  {t('Hot Update ROI')}
                </Button>
              </>
            )}
            {selectedDep && (
              <Button variant="outline" size="sm" onClick={() => void handleToggleRun()}>
                {selectedDep.status === 'running' ? (
                  <>
                    <Square className="h-3.5 w-3.5" />
                    {t('Stop')}
                  </>
                ) : (
                  <>
                    <Play className="h-3.5 w-3.5" />
                    {t('Start')}
                  </>
                )}
              </Button>
            )}
          </>
        }
      />

      <div className="grid grid-cols-1 items-start gap-4 lg:grid-cols-4">
        <Card className="overflow-hidden lg:col-span-3">
          <CardContent className="relative flex min-h-[520px] items-center justify-center bg-zinc-950 p-0">
            {frame ? (
              <canvas
                ref={canvasRef}
                onClick={handleCanvasClick}
                className={`max-h-[620px] w-full object-contain ${drawMode ? 'cursor-crosshair' : ''}`}
              />
            ) : (
              <div className="flex max-w-xs flex-col items-center gap-3 px-6 text-center">
                <span className="flex size-11 items-center justify-center rounded-control bg-white/5 text-zinc-300 ring-1 ring-white/10">
                  <WifiOff className="size-5" />
                </span>
                <div className="space-y-1">
                  <p className="text-[13px] font-medium text-zinc-200">
                    {selectedDep?.status === 'running'
                      ? t('Waiting for the first engine frame...')
                      : t('Start or select a running deployment first')}
                  </p>
                  <p className="text-[11.5px] leading-relaxed text-zinc-500">
                    {t('Overlay frames stream over WebSocket once an inference deployment is running.')}
                  </p>
                </div>
              </div>
            )}
          </CardContent>
        </Card>

        <div className="space-y-6">
          {selectedDep && (
            <Card>
              <CardHeader className="pb-2">
                <CardTitle className="text-sm flex items-center justify-between gap-2">
                  <span className="flex items-center gap-1.5">
                    <ShieldCheck className="h-4 w-4" />
                    {t('Activation Policy Control')}
                  </span>
                  {activationBadgeEl}
                </CardTitle>
                <CardDescription className="text-[11px] font-mono truncate" title={activationReason ? t(activationReason) : undefined}>
                  {activationReason ? t(activationReason) : t('Always on by default')}
                </CardDescription>
              </CardHeader>
              <CardContent className="space-y-2.5 text-xs">
                <div className="space-y-1 text-[11px]">
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">{t('Bound Stream')}</span>
                    <span className="font-mono truncate">{selectedDep.streamId || t('Built-in source')}</span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">{t('Bound Policy')}</span>
                    <span className="font-mono truncate">{selectedDep.policyId || t('None')}</span>
                  </div>
                  <div className="flex justify-between gap-2">
                    <span className="text-muted-foreground">{t('Alert Channel')}</span>
                    <span className="font-mono">{alertEnabled ? t('ENABLED') : t('MUTED')}</span>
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
                    {t('Force On')}
                  </Button>
                  <Button
                    variant="outline"
                    size="sm"
                    className="h-7 px-2 text-[11px] flex-1"
                    onClick={() => void handleOverride('suppress')}
                  >
                    <Ban className="h-3 w-3 mr-1 shrink-0" />
                    {t('Mute for Maintenance')}
                  </Button>
                  <Button
                    variant="ghost"
                    size="sm"
                    className="h-7 px-2 text-[11px]"
                    onClick={() => void handleOverride('clear')}
                  >
                    {t('Clear Override')}
                  </Button>
                </div>
                <Button
                  variant="secondary"
                  size="sm"
                  className="w-full h-7 text-xs"
                  onClick={() => void handleTestTrigger()}
                >
                  <Send className="h-3 w-3 mr-1" />
                  {t('Send Test Trigger (plc_trigger)')}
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
                    {t('PTZ Quick Controls')}
                  </CardTitle>
                  <Button
                    variant="ghost"
                    size="sm"
                    className="h-6 px-2 text-[11px]"
                    onClick={() => setPtzOpen((v) => !v)}
                  >
                    {ptzOpen ? t('Collapse') : t('Expand')}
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
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('up')} title={t('Up')}>
                      <ArrowUp className="h-3.5 w-3.5" />
                    </Button>
                    <div />
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('left')} title={t('Left')}>
                      <ArrowLeft className="h-3.5 w-3.5" />
                    </Button>
                    <Button variant="secondary" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('stop')} title={t('Stop')}>
                      <Square className="h-3 w-3" />
                    </Button>
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('right')} title={t('Right')}>
                      <ArrowRight className="h-3.5 w-3.5" />
                    </Button>
                    <div />
                    <Button variant="outline" size="icon" className="h-8 w-8" disabled={ptzBusy} onClick={() => void handlePtz('down')} title={t('Down')}>
                      <ArrowDown className="h-3.5 w-3.5" />
                    </Button>
                    <div />
                  </div>
                  <div className="flex gap-1.5">
                    <Button variant="outline" size="sm" className="h-7 text-[11px] flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_in')}>
                      <ZoomIn className="h-3 w-3 mr-1" />
                      {t('Zoom In')}
                    </Button>
                    <Button variant="outline" size="sm" className="h-7 text-[11px] flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_out')}>
                      <ZoomOut className="h-3 w-3 mr-1" />
                      {t('Zoom Out')}
                    </Button>
                  </div>
                </CardContent>
              )}
            </Card>
          )}

          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">{t('Live Metrics')}</CardTitle>
              <CardDescription className="text-xs font-mono">
                {t('Frame #{id}', { id: frame?.frameId ?? 0 })}
              </CardDescription>
            </CardHeader>
            <CardContent className="divide-y divide-line/70 py-1 text-xs tabular-nums">
              <div className="flex items-center justify-between py-2">
                <span className="text-muted-foreground">{t('Processing FPS')}</span>
                <span className="font-semibold text-ink">{frame ? frame.fps.toFixed(1) : '0.0'} FPS</span>
              </div>
              <div className="flex items-center justify-between py-2">
                <span className="text-muted-foreground">{t('Dropped Frames')}</span>
                <span className="font-mono text-ink">{frame?.droppedFrames ?? 0}</span>
              </div>
              <div className="flex items-center justify-between py-2">
                <span className="text-muted-foreground">{t('Detected Objects')}</span>
                <span className="font-mono text-ink">{frame?.annotations?.detections?.length ?? 0}</span>
              </div>
              <div className="flex items-center justify-between py-2">
                <span className="text-muted-foreground">{t('Quality Verdict')}</span>
                {isOk !== null ? (
                  <Badge variant={isOk ? 'success' : 'destructive'}>{isOk ? 'OK' : 'NG'}</Badge>
                ) : (
                  <span className="text-xs text-ink-3">—</span>
                )}
              </div>
            </CardContent>
          </Card>

          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">{t('Per-Node Latency')}</CardTitle>
            </CardHeader>
            <CardContent className="space-y-1.5">
              {nodeTimingEntries.length === 0 ? (
                <p className="text-xs text-muted-foreground">{t('Waiting for data...')}</p>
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
                <CardTitle className="text-sm">{t('Geometric Measurements')}</CardTitle>
              </CardHeader>
              <CardContent className="space-y-1.5">
                {frame?.annotations?.measurements?.slice(0, 5).map((m, idx) => (
                  <div key={`${m.name}-${idx}`} className="flex justify-between text-xs tabular-nums">
                    <span className="truncate text-muted-foreground">{m.name}</span>
                    <span className={m.pass === false ? 'font-medium text-red' : 'font-medium text-green'}>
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
