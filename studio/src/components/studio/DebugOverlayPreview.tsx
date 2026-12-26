// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useEffect, useMemo, useRef, useState } from 'react'
import { Eye, EyeOff } from 'lucide-react'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { ScrollArea } from '@/components/ui/scroll-area'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { useI18n } from '@/i18n/I18nContext'
import type { NodeDebugOutput } from '@/lib/types'

interface PortDebugData {
  port: string
  type: string
  previewJpegBase64?: string
  summary: Record<string, unknown>
}

interface Props {
  node: NodeDebugOutput
  portData: PortDebugData | null
  fallbackImageBase64?: string
  imageWidth?: number
  imageHeight?: number
}

const BOX_COLORS = ['#10b981', '#3b82f6', '#f59e0b', '#ef4444', '#a855f7', '#06b6d4', '#ec4899']

interface NormalizedBox {
  x: number
  y: number
  w: number
  h: number
  label: string
  score?: number
  classId: number
  trackId?: string | number
}

function normalizeBox(raw: Record<string, unknown>, idx: number): NormalizedBox | null {
  let x = 0
  let y = 0
  let w = 0
  let h = 0
  const bbox = raw.bbox
  if (Array.isArray(bbox) && bbox.length >= 4) {
    x = Number(bbox[0])
    y = Number(bbox[1])
    w = Number(bbox[2])
    h = Number(bbox[3])
  } else if (bbox && typeof bbox === 'object') {
    const b = bbox as Record<string, unknown>
    if ('x1' in b && 'x2' in b) {
      x = Number(b.x1)
      y = Number(b.y1)
      w = Number(b.x2) - x
      h = Number(b.y2) - y
    } else {
      x = Number(b.x ?? 0)
      y = Number(b.y ?? 0)
      w = Number(b.w ?? b.width ?? 0)
      h = Number(b.h ?? b.height ?? 0)
    }
  } else if ('x' in raw && 'w' in raw) {
    x = Number(raw.x)
    y = Number(raw.y)
    w = Number(raw.w)
    h = Number(raw.h)
  } else if ('x1' in raw && 'x2' in raw) {
    x = Number(raw.x1)
    y = Number(raw.y1)
    w = Number(raw.x2) - x
    h = Number(raw.y2) - y
  } else {
    return null
  }
  if (![x, y, w, h].every((v) => Number.isFinite(v)) || w <= 0 || h <= 0) return null
  const label = String(raw.label ?? raw.class_name ?? raw.class ?? `obj_${idx}`)
  const score =
    raw.score !== undefined
      ? Number(raw.score)
      : raw.confidence !== undefined
        ? Number(raw.confidence)
        : undefined
  const classId = Number(raw.class_id ?? raw.classId ?? idx)
  const trackId =
    raw.track_id !== undefined
      ? (raw.track_id as string | number)
      : raw.trackId !== undefined
        ? (raw.trackId as string | number)
        : undefined
  return { x, y, w, h, label, score, classId: Number.isFinite(classId) ? classId : idx, trackId }
}

function extractZones(ann: Record<string, unknown>): Array<{ label: string; points: number[][] }> {
  const out: Array<{ label: string; points: number[][] }> = []
  for (const key of ['zones', 'polygons', 'regions']) {
    const val = ann[key]
    if (!Array.isArray(val)) continue
    for (const item of val) {
      if (Array.isArray(item) && item.length >= 3 && Array.isArray(item[0])) {
        out.push({ label: key, points: item as number[][] })
      } else if (item && typeof item === 'object') {
        const obj = item as Record<string, unknown>
        const pts = obj.points ?? obj.polygon
        if (Array.isArray(pts) && pts.length >= 3) {
          out.push({
            label: String(obj.name ?? obj.label ?? key),
            points: pts as number[][],
          })
        }
      }
    }
  }
  return out
}

export function DebugOverlayPreview({
  node,
  portData,
  fallbackImageBase64,
  imageWidth,
  imageHeight,
}: Props) {
  const { t } = useI18n()
  const canvasRef = useRef<HTMLCanvasElement | null>(null)
  const [showBoxes, setShowBoxes] = useState(true)
  const [showLabels, setShowLabels] = useState(true)
  const [showZones, setShowZones] = useState(true)

  const ann = useMemo<Record<string, unknown>>(
    () =>
      node.annotations && typeof node.annotations === 'object'
        ? (node.annotations as unknown as Record<string, unknown>)
        : {},
    [node.annotations],
  )

  const boxes = useMemo(() => {
    const raw = ann.detections
    if (!Array.isArray(raw)) return []
    const parsed: NormalizedBox[] = []
    raw.forEach((item, idx) => {
      if (item && typeof item === 'object') {
        const b = normalizeBox(item as Record<string, unknown>, idx)
        if (b) parsed.push(b)
      }
    })
    return parsed
  }, [ann])

  const zones = useMemo(() => extractZones(ann), [ann])
  const events = useMemo(() => (Array.isArray(ann.events) ? ann.events : []), [ann])
  const classifications = useMemo(
    () => (Array.isArray(ann.classifications) ? ann.classifications : []),
    [ann],
  )
  const topLabel =
    typeof ann.label === 'string' && ann.label
      ? ann.label
      : typeof ann.prediction === 'string' && ann.prediction
        ? ann.prediction
        : ''

  const imgSrc = useMemo(() => {
    const b64 = portData?.previewJpegBase64 || node.previewJpegBase64 || fallbackImageBase64
    if (!b64) return ''
    if (b64.startsWith('data:')) return b64
    return `data:image/jpeg;base64,${b64}`
  }, [fallbackImageBase64, node.previewJpegBase64, portData?.previewJpegBase64])

  useEffect(() => {
    const canvas = canvasRef.current
    if (!canvas || !imgSrc) return
    const ctx = canvas.getContext('2d')
    if (!ctx) return

    let cancelled = false
    const img = new Image()
    img.onload = () => {
      if (cancelled) return
      const w = img.naturalWidth || imageWidth || 640
      const h = img.naturalHeight || imageHeight || 360
      canvas.width = w
      canvas.height = h
      ctx.clearRect(0, 0, w, h)
      ctx.drawImage(img, 0, 0, w, h)

      const scaleX = imageWidth && imageWidth > 0 ? w / imageWidth : 1
      const scaleY = imageHeight && imageHeight > 0 ? h / imageHeight : 1

      if (showZones && zones.length > 0) {
        ctx.save()
        for (let zi = 0; zi < zones.length; zi++) {
          const z = zones[zi]
          const color = BOX_COLORS[(zi + 2) % BOX_COLORS.length]
          ctx.beginPath()
          z.points.forEach((pt, pi) => {
            const px = Number(pt[0]) * scaleX
            const py = Number(pt[1]) * scaleY
            if (pi === 0) ctx.moveTo(px, py)
            else ctx.lineTo(px, py)
          })
          ctx.closePath()
          ctx.fillStyle = `${color}28`
          ctx.strokeStyle = color
          ctx.lineWidth = Math.max(2, w / 320)
          ctx.fill()
          ctx.stroke()
        }
        ctx.restore()
      }

      if (showBoxes && boxes.length > 0) {
        ctx.save()
        const lw = Math.max(2, Math.round(w / 320))
        const fontSize = Math.max(11, Math.round(w / 48))
        ctx.font = `600 ${fontSize}px ui-monospace, SFMono-Regular, Menlo, monospace`
        for (const box of boxes) {
          const color = BOX_COLORS[Math.abs(box.classId) % BOX_COLORS.length]
          const x = box.x * scaleX
          const y = box.y * scaleY
          const bw = box.w * scaleX
          const bh = box.h * scaleY
          ctx.strokeStyle = color
          ctx.lineWidth = lw
          ctx.strokeRect(x, y, bw, bh)
          if (showLabels) {
            const parts = [box.label]
            if (box.trackId !== undefined) parts.push(`#${box.trackId}`)
            if (box.score !== undefined && Number.isFinite(box.score)) {
              parts.push(`${(box.score * 100).toFixed(0)}%`)
            }
            const text = parts.join(' ')
            const tw = ctx.measureText(text).width + 8
            const th = fontSize + 6
            const ty = Math.max(0, y - th)
            ctx.fillStyle = color
            ctx.fillRect(x, ty, tw, th)
            ctx.fillStyle = '#ffffff'
            ctx.fillText(text, x + 4, ty + fontSize + 1)
          }
        }
        ctx.restore()
      }

      if (showLabels && topLabel) {
        ctx.save()
        const fontSize = Math.max(12, Math.round(w / 42))
        ctx.font = `600 ${fontSize}px ui-sans-serif, system-ui, sans-serif`
        const tw = ctx.measureText(topLabel).width + 16
        ctx.fillStyle = 'rgba(15, 23, 42, 0.8)'
        ctx.fillRect(8, 8, tw, fontSize + 10)
        ctx.fillStyle = '#f8fafc'
        ctx.fillText(topLabel, 16, 8 + fontSize + 2)
        ctx.restore()
      }
    }
    img.src = imgSrc
    return () => {
      cancelled = true
    }
  }, [boxes, imageHeight, imageWidth, imgSrc, showBoxes, showLabels, showZones, topLabel, zones])

  const inferenceRuns = Array.isArray(ann.inference_runs) ? ann.inference_runs : []

  return (
    <div className="grid grid-cols-1 gap-4 md:grid-cols-2">
      <div className="space-y-2">
        <div className="flex flex-wrap items-center justify-between gap-1.5">
          <div className="flex flex-wrap items-center gap-1">
            <Button
              type="button"
              size="sm"
              variant={showBoxes ? 'secondary' : 'outline'}
              className="h-6 gap-1 px-2 text-[10.5px]"
              onClick={() => setShowBoxes((v) => !v)}
            >
              {showBoxes ? <Eye className="size-3" /> : <EyeOff className="size-3" />}
              {t('Boxes')} ({boxes.length})
            </Button>
            <Button
              type="button"
              size="sm"
              variant={showLabels ? 'secondary' : 'outline'}
              className="h-6 gap-1 px-2 text-[10.5px]"
              onClick={() => setShowLabels((v) => !v)}
            >
              {t('Labels')}
            </Button>
            <Button
              type="button"
              size="sm"
              variant={showZones ? 'secondary' : 'outline'}
              className="h-6 gap-1 px-2 text-[10.5px]"
              onClick={() => setShowZones((v) => !v)}
            >
              {t('Zones')} ({zones.length})
            </Button>
          </div>
          {node.nodeType && (
            <Badge variant="outline" className="font-mono text-[9.5px]">
              {node.nodeType}
            </Badge>
          )}
        </div>
        <div className="flex min-h-[220px] items-center justify-center overflow-hidden rounded-lg border bg-zinc-950">
          {imgSrc ? (
            <canvas
              ref={canvasRef}
              className="max-h-[300px] w-auto max-w-full object-contain"
            />
          ) : (
            <span className="py-12 text-xs text-zinc-400">
              {t('Scalar / no preview image')}
            </span>
          )}
        </div>
      </div>

      <Tabs defaultValue="summary" className="flex min-h-0 flex-col">
        <TabsList className="grid w-full grid-cols-2">
          <TabsTrigger value="summary" className="text-xs">
            {t('Summary')}
          </TabsTrigger>
          <TabsTrigger value="raw" className="text-xs">
            {t('Raw JSON')}
          </TabsTrigger>
        </TabsList>
        <TabsContent value="summary" className="mt-2">
          <ScrollArea className="h-[270px] rounded-lg border bg-muted/40 p-3">
            <div className="space-y-3 text-xs">
              {boxes.length > 0 && (
                <div className="space-y-1">
                  <div className="text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Detections')} ({boxes.length})
                  </div>
                  <div className="space-y-1">
                    {boxes.map((b, i) => (
                      <div
                        key={i}
                        className="flex items-center justify-between gap-2 rounded bg-surface px-2 py-1 shadow-hairline"
                      >
                        <div className="flex min-w-0 items-center gap-1.5">
                          <span
                            className="size-2.5 shrink-0 rounded-full"
                            style={{
                              background: BOX_COLORS[Math.abs(b.classId) % BOX_COLORS.length],
                            }}
                          />
                          <span className="truncate font-medium">{b.label}</span>
                          {b.trackId !== undefined && (
                            <span className="font-mono text-[10px] text-ink-3">
                              #{b.trackId}
                            </span>
                          )}
                        </div>
                        <div className="flex shrink-0 items-center gap-2 font-mono text-[10px] text-ink-3 tabular-nums">
                          <span>
                            [{Math.round(b.x)},{Math.round(b.y)},{Math.round(b.w)},{Math.round(b.h)}]
                          </span>
                          {b.score !== undefined && Number.isFinite(b.score) && (
                            <Badge variant="secondary" className="px-1 py-0 text-[9.5px]">
                              {(b.score * 100).toFixed(1)}%
                            </Badge>
                          )}
                        </div>
                      </div>
                    ))}
                  </div>
                </div>
              )}

              {(topLabel || classifications.length > 0) && (
                <div className="space-y-1">
                  <div className="text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Classifications')}
                  </div>
                  {topLabel && (
                    <Badge variant="info" className="font-mono text-[10px]">
                      {topLabel}
                    </Badge>
                  )}
                  {classifications.length > 0 && (
                    <pre className="rounded bg-surface p-2 font-mono text-[10px] shadow-hairline">
                      {JSON.stringify(classifications, null, 2)}
                    </pre>
                  )}
                </div>
              )}

              {events.length > 0 && (
                <div className="space-y-1">
                  <div className="text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Events')} ({events.length})
                  </div>
                  <div className="space-y-1">
                    {events.map((ev, i) => {
                      const e = ev as Record<string, unknown>
                      return (
                        <div
                          key={i}
                          className="rounded bg-surface px-2 py-1 text-[10.5px] shadow-hairline"
                        >
                          <div className="flex items-center justify-between gap-2">
                            <span className="font-mono font-medium">
                              {String(e.eventType ?? e.kind ?? 'event')}
                            </span>
                            <Badge variant="outline" className="px-1 py-0 text-[9px]">
                              {String(e.severity ?? 'info')}
                            </Badge>
                          </div>
                          {Boolean(e.label) && (
                            <div className="text-ink-3">{String(e.label)}</div>
                          )}
                        </div>
                      )
                    })}
                  </div>
                </div>
              )}

              {inferenceRuns.length > 0 && (
                <div className="space-y-1">
                  <div className="text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Runtime')}
                  </div>
                  <div className="flex flex-wrap gap-1">
                    {inferenceRuns.map((run, i) => {
                      const r = run as Record<string, unknown>
                      return (
                        <Badge key={i} variant="outline" className="font-mono text-[9.5px]">
                          {String(r.runtime ?? '')} · {String(r.backend ?? '')}
                        </Badge>
                      )
                    })}
                  </div>
                </div>
              )}

              {boxes.length === 0 && !topLabel && classifications.length === 0 && events.length === 0 && (
                <div className="py-6 text-center text-xs text-ink-3">
                  {t('No structured detections or events on this node. Inspect Raw JSON for full output.')}
                </div>
              )}
            </div>
          </ScrollArea>
        </TabsContent>
        <TabsContent value="raw" className="mt-2">
          <ScrollArea className="h-[270px] rounded-lg border bg-muted/40 p-3">
            <pre className="whitespace-pre-wrap break-all font-mono text-[11px]">
              {JSON.stringify(portData ? portData.summary : ann, null, 2)}
            </pre>
          </ScrollArea>
        </TabsContent>
      </Tabs>
    </div>
  )
}
