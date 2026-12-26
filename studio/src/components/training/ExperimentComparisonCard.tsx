// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useMemo, useState } from 'react'
import { GitCompare, X } from 'lucide-react'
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
import { useI18n } from '@/i18n/I18nContext'
import type { TrainingJobInfo } from '@/lib/types'

const RUN_COLORS = ['#3b82f6', '#10b981', '#f59e0b', '#ec4899', '#8b5cf6', '#06b6d4']

interface ExperimentComparisonCardProps {
  jobs: TrainingJobInfo[]
  selectedIds: string[]
  onClearSelection: () => void
}

function extractSeries(
  job: TrainingJobInfo,
  metricKey: string,
): Array<{ x: number; y: number }> {
  const metricsObj = (job.metrics ?? {}) as Record<string, unknown>
  const historyRaw = metricsObj.history
  if (Array.isArray(historyRaw) && historyRaw.length > 0) {
    const pts: Array<{ x: number; y: number }> = []
    for (let i = 0; i < historyRaw.length; i += 1) {
      const item = historyRaw[i]
      if (!item || typeof item !== 'object') continue
      const rec = item as Record<string, unknown>
      const val = rec[metricKey]
      if (typeof val === 'number' && Number.isFinite(val)) {
        const epoch = typeof rec.epoch === 'number' ? rec.epoch : i + 1
        pts.push({ x: epoch, y: val })
      }
    }
    if (pts.length > 0) return pts
  }

  const direct = metricsObj[metricKey]
  if (typeof direct === 'number' && Number.isFinite(direct)) {
    const ep = job.progress?.epoch ?? 1
    return [{ x: Math.max(1, ep), y: direct }]
  }
  return []
}

function collectMetricKeys(jobs: TrainingJobInfo[]): string[] {
  const keys = new Set<string>()
  for (const job of jobs) {
    const m = (job.metrics ?? {}) as Record<string, unknown>
    for (const [k, v] of Object.entries(m)) {
      if (typeof v === 'number' && Number.isFinite(v)) keys.add(k)
    }
    if (Array.isArray(m.history)) {
      for (const h of m.history) {
        if (!h || typeof h !== 'object') continue
        for (const [k, v] of Object.entries(h as Record<string, unknown>)) {
          if (k !== 'epoch' && k !== 'step' && typeof v === 'number' && Number.isFinite(v)) {
            keys.add(k)
          }
        }
      }
    }
  }
  return Array.from(keys)
}

function formatCellValue(v: unknown): string {
  if (v === undefined || v === null || v === '') return '-'
  if (typeof v === 'object') return JSON.stringify(v)
  return String(v)
}

export function ExperimentComparisonCard({
  jobs,
  selectedIds,
  onClearSelection,
}: ExperimentComparisonCardProps) {
  const { t } = useI18n()
  const [onlyDiffs, setOnlyDiffs] = useState(true)
  const [metricOverride, setMetricOverride] = useState('')

  const selectedJobs = useMemo(
    () => jobs.filter((j) => selectedIds.includes(j.id)),
    [jobs, selectedIds],
  )

  const metricKeys = useMemo(() => collectMetricKeys(selectedJobs), [selectedJobs])
  const activeMetric = useMemo(() => {
    if (metricOverride && metricKeys.includes(metricOverride)) return metricOverride
    const preferred = ['mAP50', 'accuracy', 'val_accuracy', 'loss', 'train_loss']
    for (const p of preferred) {
      if (metricKeys.includes(p)) return p
    }
    return metricKeys[0] || ''
  }, [metricKeys, metricOverride])

  const seriesList = useMemo(
    () =>
      selectedJobs.map((job, idx) => ({
        job,
        color: RUN_COLORS[idx % RUN_COLORS.length],
        points: activeMetric ? extractSeries(job, activeMetric) : [],
      })),
    [activeMetric, selectedJobs],
  )

  const chartBounds = useMemo(() => {
    const allPts = seriesList.flatMap((s) => s.points)
    if (allPts.length === 0) return null
    let minX = Math.min(...allPts.map((p) => p.x))
    let maxX = Math.max(...allPts.map((p) => p.x))
    let minY = Math.min(...allPts.map((p) => p.y))
    let maxY = Math.max(...allPts.map((p) => p.y))
    if (minX === maxX) {
      minX = Math.max(0, minX - 1)
      maxX += 1
    }
    if (minY === maxY) {
      const pad = Math.abs(minY) * 0.1 || 0.1
      minY -= pad
      maxY += pad
    }
    return { minX, maxX, minY, maxY }
  }, [seriesList])

  const diffRows = useMemo(() => {
    const configKeys = new Set<string>()
    for (const job of selectedJobs) {
      for (const k of Object.keys(job.config ?? {})) {
        configKeys.add(k)
      }
    }
    const baseRows: Array<{ label: string; values: string[] }> = [
      {
        label: t('Recipe / Algorithm'),
        values: selectedJobs.map((j) =>
          j.packId ? `${j.packId}:${j.recipeId || ''}` : j.algorithmId || 'external',
        ),
      },
      {
        label: t('Task'),
        values: selectedJobs.map((j) => j.task || 'classification'),
      },
      {
        label: t('Dataset Version'),
        values: selectedJobs.map((j) => j.datasetVersionId || j.datasetId || '-'),
      },
      {
        label: t('Experiment Group'),
        values: selectedJobs.map((j) => j.experimentId || '-'),
      },
    ]
    for (const key of Array.from(configKeys).sort()) {
      baseRows.push({
        label: `config.${key}`,
        values: selectedJobs.map((j) => formatCellValue(j.config?.[key])),
      })
    }
    for (const mk of metricKeys.slice(0, 6)) {
      baseRows.push({
        label: `metric.${mk}`,
        values: selectedJobs.map((j) => {
          const pts = extractSeries(j, mk)
          if (pts.length === 0) return '-'
          return pts[pts.length - 1].y.toFixed(4)
        }),
      })
    }
    return baseRows
      .map((row) => ({
        ...row,
        hasDiff: new Set(row.values).size > 1,
      }))
      .filter((row) => !onlyDiffs || row.hasDiff)
  }, [metricKeys, onlyDiffs, selectedJobs, t])

  if (selectedJobs.length < 2) return null

  const W = 680
  const H = 200
  const PAD_L = 48
  const PAD_R = 16
  const PAD_T = 14
  const PAD_B = 26
  const plotW = W - PAD_L - PAD_R
  const plotH = H - PAD_T - PAD_B

  return (
    <Card>
      <CardHeader className="pb-3">
        <div className="flex flex-wrap items-center justify-between gap-2">
          <div>
            <CardTitle className="flex items-center gap-2 text-base">
              <GitCompare className="h-4 w-4 text-primary" />
              {t('Experiment Comparison Workbench')} ({selectedJobs.length})
            </CardTitle>
            <CardDescription>
              {t('Overlay metric trajectories and inspect hyperparameter/config diffs across selected training runs')}
            </CardDescription>
          </div>
          <div className="flex items-center gap-2">
            {metricKeys.length > 0 && (
              <select
                className="h-8 rounded-md border border-border bg-bg-1 px-2 text-xs text-ink"
                value={activeMetric}
                onChange={(e) => setMetricOverride(e.target.value)}
              >
                {metricKeys.map((k) => (
                  <option key={k} value={k}>
                    {k}
                  </option>
                ))}
              </select>
            )}
            <Button
              variant={onlyDiffs ? 'default' : 'outline'}
              size="sm"
              className="h-8 text-xs"
              onClick={() => setOnlyDiffs((v) => !v)}
            >
              {onlyDiffs ? t('Showing Diffs Only') : t('Show All Configs')}
            </Button>
            <Button variant="ghost" size="sm" className="h-8 text-xs" onClick={onClearSelection}>
              <X className="mr-1 h-3.5 w-3.5" /> {t('Clear')}
            </Button>
          </div>
        </div>
      </CardHeader>
      <CardContent className="space-y-4">
        {/* Overlaid Metrics Curve */}
        <div className="rounded-lg border border-border bg-bg-1 p-3">
          <div className="mb-2 flex flex-wrap items-center gap-2">
            {seriesList.map(({ job, color, points }) => {
              const latest = points.length > 0 ? points[points.length - 1].y.toFixed(4) : '-'
              return (
                <Badge key={job.id} variant="outline" className="gap-1.5 text-[11px]">
                  <span
                    className="inline-block h-2 w-2 rounded-full"
                    style={{ backgroundColor: color }}
                  />
                  <span className="font-medium">{job.name}</span>
                  <span className="font-mono text-muted-foreground">
                    {activeMetric ? `${activeMetric}=${latest}` : ''}
                  </span>
                </Badge>
              )
            })}
          </div>
          {chartBounds ? (
            <svg viewBox={`0 0 ${W} ${H}`} className="h-48 w-full overflow-visible">
              {[0, 0.25, 0.5, 0.75, 1].map((frac) => {
                const y = PAD_T + plotH * (1 - frac)
                const val = chartBounds.minY + (chartBounds.maxY - chartBounds.minY) * frac
                return (
                  <g key={frac}>
                    <line
                      x1={PAD_L}
                      y1={y}
                      x2={PAD_L + plotW}
                      y2={y}
                      stroke="currentColor"
                      strokeOpacity={0.12}
                      strokeDasharray="3 3"
                    />
                    <text
                      x={PAD_L - 6}
                      y={y + 3}
                      textAnchor="end"
                      className="fill-muted-foreground font-mono text-[10px]"
                    >
                      {val.toFixed(3)}
                    </text>
                  </g>
                )
              })}
              <text
                x={PAD_L}
                y={H - 6}
                className="fill-muted-foreground font-mono text-[10px]"
              >
                ep {chartBounds.minX}
              </text>
              <text
                x={PAD_L + plotW}
                y={H - 6}
                textAnchor="end"
                className="fill-muted-foreground font-mono text-[10px]"
              >
                ep {chartBounds.maxX}
              </text>
              {seriesList.map(({ job, color, points }) => {
                if (points.length === 0) return null
                const coords = points.map((pt) => {
                  const sx =
                    PAD_L +
                    ((pt.x - chartBounds.minX) / (chartBounds.maxX - chartBounds.minX)) * plotW
                  const sy =
                    PAD_T +
                    plotH -
                    ((pt.y - chartBounds.minY) / (chartBounds.maxY - chartBounds.minY)) * plotH
                  return { sx, sy }
                })
                const pathStr = coords
                  .map((c, idx) => `${idx === 0 ? 'M' : 'L'} ${c.sx.toFixed(1)} ${c.sy.toFixed(1)}`)
                  .join(' ')
                return (
                  <g key={job.id}>
                    {coords.length > 1 && (
                      <path
                        d={pathStr}
                        fill="none"
                        stroke={color}
                        strokeWidth={2}
                        strokeLinejoin="round"
                      />
                    )}
                    {coords.map((c, i) => (
                      <circle key={i} cx={c.sx} cy={c.sy} r={3.2} fill={color} />
                    ))}
                  </g>
                )
              })}
            </svg>
          ) : (
            <div className="py-6 text-center text-xs text-muted-foreground">
              {t('Selected runs do not have numeric metrics yet.')}
            </div>
          )}
        </div>

        {/* Config & Metric Diff Table */}
        <div className="overflow-x-auto rounded-lg border border-border">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead className="w-[180px]">{t('Field')}</TableHead>
                {selectedJobs.map((job, idx) => (
                  <TableHead key={job.id}>
                    <div className="flex items-center gap-1.5">
                      <span
                        className="inline-block h-2 w-2 rounded-full"
                        style={{ backgroundColor: RUN_COLORS[idx % RUN_COLORS.length] }}
                      />
                      <span className="text-xs font-medium">{job.name}</span>
                    </div>
                  </TableHead>
                ))}
              </TableRow>
            </TableHeader>
            <TableBody>
              {diffRows.map((row) => (
                <TableRow key={row.label} className={row.hasDiff ? 'bg-amber-500/5' : undefined}>
                  <TableCell className="font-mono text-[11px] font-medium text-ink-2">
                    {row.label}
                  </TableCell>
                  {row.values.map((val, idx) => (
                    <TableCell
                      key={idx}
                      className={`font-mono text-[11px] ${row.hasDiff ? 'font-semibold text-ink' : 'text-muted-foreground'}`}
                    >
                      {val}
                    </TableCell>
                  ))}
                </TableRow>
              ))}
              {diffRows.length === 0 && (
                <TableRow>
                  <TableCell
                    colSpan={selectedJobs.length + 1}
                    className="py-4 text-center text-xs text-muted-foreground"
                  >
                    {t('No configuration differences found across selected runs.')}
                  </TableCell>
                </TableRow>
              )}
            </TableBody>
          </Table>
        </div>
      </CardContent>
    </Card>
  )
}
