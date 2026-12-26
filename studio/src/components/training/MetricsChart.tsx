// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useMemo, useState } from 'react'
import { useI18n } from '@/i18n/I18nContext'
import type { MetricHistoryPoint, PackRecipeMetricSpec } from '@/lib/types'

const SERIES_COLORS = [
  '#2563eb',
  '#10b981',
  '#f59e0b',
  '#ef4444',
  '#8b5cf6',
  '#06b6d4',
]

interface SeriesGroup {
  title: string
  keys: string[]
}

function formatVal(v: number): string {
  if (!Number.isFinite(v)) return '-'
  if (Math.abs(v) >= 100) return v.toFixed(1)
  if (Math.abs(v) >= 1) return v.toFixed(3)
  return v.toFixed(4)
}

function SingleLineChart({
  title,
  points,
  keys,
  labelMap,
}: {
  title: string
  points: MetricHistoryPoint[]
  keys: string[]
  labelMap: Record<string, string>
}) {
  const { t } = useI18n()
  const [hoverIdx, setHoverIdx] = useState<number | null>(null)

  const chart = useMemo(() => {
    const valid = points.filter((p) =>
      keys.some((k) => typeof p.metrics?.[k] === 'number' && Number.isFinite(p.metrics[k])),
    )
    if (valid.length === 0) return null
    const xs = valid.map((p, idx) =>
      typeof p.epoch === 'number' && p.epoch > 0
        ? p.epoch
        : typeof p.step === 'number' && p.step > 0
          ? p.step
          : idx + 1,
    )
    let minY = Infinity
    let maxY = -Infinity
    for (const p of valid) {
      for (const k of keys) {
        const v = p.metrics?.[k]
        if (typeof v === 'number' && Number.isFinite(v)) {
          minY = Math.min(minY, v)
          maxY = Math.max(maxY, v)
        }
      }
    }
    if (!Number.isFinite(minY) || !Number.isFinite(maxY)) return null
    if (Math.abs(maxY - minY) < 1e-9) {
      minY = minY - 0.1
      maxY = maxY + 0.1
    } else {
      const pad = (maxY - minY) * 0.08
      minY -= pad
      maxY += pad
    }
    const minX = Math.min(...xs)
    const maxX = Math.max(...xs)
    return { valid, xs, minX, maxX, minY, maxY }
  }, [points, keys])

  if (!chart) return null

  const W = 520
  const H = 180
  const padL = 48
  const padR = 14
  const padT = 14
  const padB = 26
  const innerW = W - padL - padR
  const innerH = H - padT - padB

  const xPos = (x: number) =>
    chart.maxX === chart.minX
      ? padL + innerW / 2
      : padL + ((x - chart.minX) / (chart.maxX - chart.minX)) * innerW
  const yPos = (y: number) => padT + (1 - (y - chart.minY) / (chart.maxY - chart.minY)) * innerH

  const yTicks = [chart.maxY, (chart.minY + chart.maxY) / 2, chart.minY]
  const activeIdx =
    hoverIdx !== null && hoverIdx >= 0 && hoverIdx < chart.valid.length ? hoverIdx : null
  const activePoint = activeIdx !== null ? chart.valid[activeIdx] : null
  const activeX = activeIdx !== null ? xPos(chart.xs[activeIdx]) : 0

  return (
    <div className="rounded-control bg-inset p-3 shadow-hairline">
      <div className="mb-2 flex flex-wrap items-center justify-between gap-2">
        <span className="text-[11px] font-semibold text-ink">{title}</span>
        <div className="flex flex-wrap items-center gap-3">
          {keys.map((k, idx) => (
            <span key={k} className="flex items-center gap-1.5 text-[10.5px] text-ink-2">
              <span
                className="inline-block size-2 rounded-full"
                style={{ backgroundColor: SERIES_COLORS[idx % SERIES_COLORS.length] }}
              />
              {labelMap[k] || k}
            </span>
          ))}
        </div>
      </div>
      <div className="relative">
        <svg
          viewBox={`0 0 ${W} ${H}`}
          className="h-[180px] w-full select-none overflow-visible"
          onMouseLeave={() => setHoverIdx(null)}
          onMouseMove={(e) => {
            const rect = e.currentTarget.getBoundingClientRect()
            const relX = ((e.clientX - rect.left) / rect.width) * W
            let best = 0
            let bestDist = Infinity
            chart.xs.forEach((x, idx) => {
              const d = Math.abs(xPos(x) - relX)
              if (d < bestDist) {
                bestDist = d
                best = idx
              }
            })
            setHoverIdx(best)
          }}
        >
          {yTicks.map((tick, i) => (
            <g key={i}>
              <line
                x1={padL}
                x2={W - padR}
                y1={yPos(tick)}
                y2={yPos(tick)}
                stroke="var(--line-strong)"
                strokeDasharray="3 3"
                strokeWidth="0.7"
              />
              <text
                x={padL - 6}
                y={yPos(tick) + 3.5}
                textAnchor="end"
                fontSize="9.5"
                fill="var(--ink-3)"
              >
                {formatVal(tick)}
              </text>
            </g>
          ))}

          <text x={padL} y={H - 6} fontSize="9.5" fill="var(--ink-3)">
            {chart.minX}
          </text>
          {chart.maxX !== chart.minX && (
            <text x={W - padR} y={H - 6} textAnchor="end" fontSize="9.5" fill="var(--ink-3)">
              {chart.maxX}
            </text>
          )}
          <text
            x={padL + innerW / 2}
            y={H - 6}
            textAnchor="middle"
            fontSize="9.5"
            fill="var(--ink-3)"
          >
            {chart.valid.some((p) => typeof p.epoch === 'number' && p.epoch > 0)
              ? t('Epoch')
              : t('Step')}
          </text>

          {keys.map((k, kIdx) => {
            const color = SERIES_COLORS[kIdx % SERIES_COLORS.length]
            const segs: string[] = []
            chart.valid.forEach((p, idx) => {
              const v = p.metrics?.[k]
              if (typeof v === 'number' && Number.isFinite(v)) {
                segs.push(`${segs.length === 0 ? 'M' : 'L'}${xPos(chart.xs[idx]).toFixed(1)},${yPos(v).toFixed(1)}`)
              }
            })
            if (segs.length === 0) return null
            return (
              <g key={k}>
                <path
                  d={segs.join(' ')}
                  fill="none"
                  stroke={color}
                  strokeWidth="2"
                  strokeLinejoin="round"
                  strokeLinecap="round"
                />
                {chart.valid.length <= 32 &&
                  chart.valid.map((p, idx) => {
                    const v = p.metrics?.[k]
                    if (typeof v !== 'number' || !Number.isFinite(v)) return null
                    return (
                      <circle
                        key={`${k}-${idx}`}
                        cx={xPos(chart.xs[idx])}
                        cy={yPos(v)}
                        r={activeIdx === idx ? 4 : 2.5}
                        fill={color}
                      />
                    )
                  })}
              </g>
            )
          })}

          {activeIdx !== null && (
            <line
              x1={activeX}
              x2={activeX}
              y1={padT}
              y2={H - padB}
              stroke="var(--ink-3)"
              strokeDasharray="2 2"
              strokeWidth="1"
            />
          )}
        </svg>

        {activePoint && activeIdx !== null && (
          <div className="pointer-events-none absolute top-1 right-2 rounded-chip border border-line-strong bg-surface/95 px-2.5 py-1.5 text-[10.5px] shadow-card">
            <div className="mb-1 font-mono font-semibold text-ink">
              {typeof activePoint.epoch === 'number' && activePoint.epoch > 0
                ? `${t('Epoch')} ${activePoint.epoch}`
                : `${t('Step')} ${chart.xs[activeIdx]}`}
            </div>
            {keys.map((k, idx) => {
              const v = activePoint.metrics?.[k]
              if (typeof v !== 'number') return null
              return (
                <div key={k} className="flex items-center justify-between gap-3 tabular-nums">
                  <span className="flex items-center gap-1.5 text-ink-2">
                    <span
                      className="inline-block size-1.5 rounded-full"
                      style={{ backgroundColor: SERIES_COLORS[idx % SERIES_COLORS.length] }}
                    />
                    {labelMap[k] || k}
                  </span>
                  <span className="font-mono text-ink">{formatVal(v)}</span>
                </div>
              )
            })}
          </div>
        )}
      </div>
    </div>
  )
}

export function MetricsChart({
  history,
  metricSpecs,
}: {
  history: MetricHistoryPoint[]
  metricSpecs?: PackRecipeMetricSpec[]
}) {
  const { t } = useI18n()

  const { groups, labelMap } = useMemo(() => {
    const labels: Record<string, string> = {}
    const groupMap: Record<string, string[]> = {}
    for (const spec of metricSpecs ?? []) {
      if (spec.label) labels[spec.key] = spec.label
    }
    const keys = new Set<string>()
    for (const pt of history) {
      for (const [k, v] of Object.entries(pt.metrics ?? {})) {
        if (typeof v === 'number' && Number.isFinite(v)) keys.add(k)
      }
    }
    const specGroup: Record<string, string> = {}
    for (const spec of metricSpecs ?? []) {
      if (spec.group) specGroup[spec.key] = spec.group
    }
    for (const k of Array.from(keys).sort()) {
      const explicit = specGroup[k]
      const g =
        explicit === 'loss' || (!explicit && /loss/i.test(k))
          ? 'loss'
          : explicit === 'score' || (!explicit && /(acc|map|recall|precision|f1|iou|auc|score)/i.test(k))
            ? 'score'
            : explicit || 'other'
      ;(groupMap[g] ??= []).push(k)
    }
    const ordered: SeriesGroup[] = []
    if (groupMap.loss?.length) ordered.push({ title: t('Loss Curves'), keys: groupMap.loss })
    if (groupMap.score?.length) ordered.push({ title: t('Evaluation Metrics'), keys: groupMap.score })
    if (groupMap.other?.length) ordered.push({ title: t('Other Metrics'), keys: groupMap.other })
    return { groups: ordered, labelMap: labels }
  }, [history, metricSpecs, t])

  if (history.length === 0 || groups.length === 0) {
    return (
      <div className="rounded-control bg-inset px-4 py-8 text-center text-xs text-muted-foreground shadow-hairline">
        {t('No metric history recorded yet')}
      </div>
    )
  }

  return (
    <div className="grid grid-cols-1 gap-3 lg:grid-cols-2">
      {groups.map((g) => (
        <SingleLineChart
          key={g.title}
          title={g.title}
          points={history}
          keys={g.keys}
          labelMap={labelMap}
        />
      ))}
    </div>
  )
}
