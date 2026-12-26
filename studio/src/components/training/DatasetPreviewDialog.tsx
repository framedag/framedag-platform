// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useEffect, useRef, useState } from 'react'
import { Badge } from '@/components/ui/badge'
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogHeader,
  DialogTitle,
} from '@/components/ui/dialog'
import { ScrollArea } from '@/components/ui/scroll-area'
import { fetchDatasetSampleImageBlobUrl, fetchDatasetVersion } from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type { DatasetInfo, DatasetVersionInfo } from '@/lib/types'

const BOX_COLORS = ['#22c55e', '#3b82f6', '#f59e0b', '#ec4899', '#06b6d4', '#a855f7']

function AnnotatedSampleCard({
  datasetId,
  versionId,
  sample,
}: {
  datasetId: string
  versionId: string
  sample: Record<string, unknown>
}) {
  const canvasRef = useRef<HTMLCanvasElement>(null)
  const [failed, setFailed] = useState(false)
  const sampleId = String(sample.id ?? '')
  const label = typeof sample.label === 'string' ? sample.label : ''
  const split = typeof sample.split === 'string' ? sample.split : ''
  const filename = typeof sample.filename === 'string' ? sample.filename : sampleId
  const annotations = Array.isArray(sample.annotations)
    ? (sample.annotations as Array<Record<string, unknown>>)
    : []

  useEffect(() => {
    let active = true
    let objectUrl = ''
    setFailed(false)
    fetchDatasetSampleImageBlobUrl(datasetId, versionId, sampleId)
      .then((url) => {
        if (!active) {
          URL.revokeObjectURL(url)
          return
        }
        objectUrl = url
        const img = new Image()
        img.onload = () => {
          const canvas = canvasRef.current
          if (!canvas || !active) return
          const targetW = 260
          const scale = img.width > 0 ? targetW / img.width : 1
          const targetH = Math.max(80, Math.round(img.height * scale))
          canvas.width = targetW
          canvas.height = targetH
          const ctx = canvas.getContext('2d')
          if (!ctx) return
          ctx.clearRect(0, 0, targetW, targetH)
          ctx.drawImage(img, 0, 0, targetW, targetH)

          annotations.forEach((ann, idx) => {
            const clsIdx = typeof ann.labelIndex === 'number' ? ann.labelIndex : idx
            const color = BOX_COLORS[clsIdx % BOX_COLORS.length]
            const annLabel = typeof ann.label === 'string' ? ann.label : ''
            ctx.strokeStyle = color
            ctx.fillStyle = color
            ctx.lineWidth = 2

            if (Array.isArray(ann.polygon) && ann.polygon.length >= 3) {
              ctx.beginPath()
              ann.polygon.forEach((pt, pIdx) => {
                if (!Array.isArray(pt) || pt.length < 2) return
                const px = Number(pt[0]) * scale
                const py = Number(pt[1]) * scale
                if (pIdx === 0) ctx.moveTo(px, py)
                else ctx.lineTo(px, py)
              })
              ctx.closePath()
              ctx.stroke()
            }

            if (Array.isArray(ann.bbox) && ann.bbox.length === 4) {
              const [bx, by, bw, bh] = ann.bbox.map((v) => Number(v))
              const x = bx * scale
              const y = by * scale
              const w = bw * scale
              const h = bh * scale
              ctx.strokeRect(x, y, w, h)
              if (annLabel) {
                ctx.font = 'bold 10px sans-serif'
                const tw = ctx.measureText(annLabel).width + 6
                const ty = Math.max(0, y - 14)
                ctx.fillRect(x, ty, tw, 14)
                ctx.fillStyle = '#09090b'
                ctx.fillText(annLabel, x + 3, ty + 10)
              }
            }
          })
        }
        img.onerror = () => {
          if (active) setFailed(true)
        }
        img.src = url
      })
      .catch(() => {
        if (active) setFailed(true)
      })
    return () => {
      active = false
      if (objectUrl) URL.revokeObjectURL(objectUrl)
    }
  }, [datasetId, versionId, sampleId, annotations])

  return (
    <div className="overflow-hidden rounded-control border border-line bg-inset">
      <div className="flex min-h-[120px] items-center justify-center bg-zinc-950/90">
        {failed ? (
          <span className="text-[10.5px] text-zinc-400">No preview</span>
        ) : (
          <canvas ref={canvasRef} className="block max-h-[190px] w-full object-contain" />
        )}
      </div>
      <div className="flex items-center justify-between gap-2 px-2.5 py-1.5 text-[10.5px]">
        <span className="truncate font-mono text-ink-2" title={filename}>
          {filename}
        </span>
        <div className="flex shrink-0 items-center gap-1">
          {split && (
            <Badge variant="outline" className="text-[9px]">
              {split}
            </Badge>
          )}
          {label ? (
            <Badge variant="secondary" className="text-[9px]">
              {label}
            </Badge>
          ) : (
            <Badge variant="info" className="text-[9px]">
              {annotations.length}
            </Badge>
          )}
        </div>
      </div>
    </div>
  )
}

export function DatasetPreviewDialog({
  open,
  onOpenChange,
  dataset,
  versionId,
}: {
  open: boolean
  onOpenChange: (open: boolean) => void
  dataset: DatasetInfo | null
  versionId?: string
}) {
  const { t } = useI18n()
  const [version, setVersion] = useState<DatasetVersionInfo | null>(null)
  const [loading, setLoading] = useState(false)

  useEffect(() => {
    const targetVer = versionId || dataset?.latestVersionId
    if (!open || !dataset || !targetVer) {
      setVersion(null)
      return
    }
    setLoading(true)
    fetchDatasetVersion(dataset.id, targetVer)
      .then((v) => setVersion(v))
      .catch(() => setVersion(null))
      .finally(() => setLoading(false))
  }, [open, dataset, versionId])

  const samples = (version?.samples ?? []).slice(0, 24)
  const stats = (version?.metadata?.stats ?? {}) as {
    bySplit?: Record<string, number>
    byLabel?: Record<string, number>
    annotationCount?: number
  }

  return (
    <Dialog open={open} onOpenChange={onOpenChange}>
      <DialogContent className="max-w-4xl max-h-[90vh] overflow-hidden flex flex-col">
        <DialogHeader>
          <DialogTitle className="flex flex-wrap items-center gap-2">
            {t('Dataset Preview')} · {dataset?.name}
            {version && (
              <>
                <Badge variant="outline" className="font-mono text-[10px]">
                  v{version.version}
                </Badge>
                <Badge variant="secondary" className="text-[10px]">
                  {t(version.task)}
                </Badge>
              </>
            )}
          </DialogTitle>
          <DialogDescription>
            {version
              ? `${version.sampleCount} ${t('samples')} · ${(version.labels ?? []).join(', ')}`
              : t('Loading dataset version...')}
          </DialogDescription>
        </DialogHeader>

        {loading ? (
          <div className="py-12 text-center text-xs text-muted-foreground">{t('Loading...')}</div>
        ) : version ? (
          <div className="min-h-0 flex-1 space-y-3 overflow-hidden flex flex-col">
            <div className="flex flex-wrap items-center gap-2 text-[11px]">
              {Object.entries(stats.bySplit ?? {}).map(([k, v]) => (
                <Badge key={k} variant="outline" className="font-mono text-[10px]">
                  {k}: {v}
                </Badge>
              ))}
              {typeof stats.annotationCount === 'number' && stats.annotationCount > 0 && (
                <Badge variant="info" className="font-mono text-[10px]">
                  {t('{count} annotations', { count: stats.annotationCount })}
                </Badge>
              )}
              {Object.entries(stats.byLabel ?? {}).map(([k, v]) => (
                <Badge key={`lbl-${k}`} variant="secondary" className="font-mono text-[10px]">
                  {k}: {v}
                </Badge>
              ))}
            </div>

            <ScrollArea className="min-h-0 flex-1 pr-2">
              <div className="grid grid-cols-1 gap-3 sm:grid-cols-2 lg:grid-cols-3">
                {samples.map((s) => (
                  <AnnotatedSampleCard
                    key={String(s.id ?? Math.random())}
                    datasetId={version.datasetId}
                    versionId={version.id}
                    sample={s}
                  />
                ))}
              </div>
              {version.sampleCount > samples.length && (
                <div className="py-3 text-center text-[11px] text-muted-foreground">
                  {t('Showing first {shown} of {total} samples', {
                    shown: samples.length,
                    total: version.sampleCount,
                  })}
                </div>
              )}
            </ScrollArea>
          </div>
        ) : (
          <div className="py-12 text-center text-xs text-muted-foreground">
            {t('No samples available')}
          </div>
        )}
      </DialogContent>
    </Dialog>
  )
}
