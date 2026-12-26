// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useMemo, useState } from 'react'
import { Box, Keyboard, ListFilter } from 'lucide-react'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { useI18n } from '@/i18n/I18nContext'
import type { ModelInfo } from '@/lib/types'

interface Props {
  models: ModelInfo[]
  value: string
  onChange: (modelId: string) => void
  taskFilter?: string
  packIdFilter?: string
  disabled?: boolean
}

function stageBadgeVariant(stage?: string): 'success' | 'info' | 'secondary' | 'outline' {
  if (stage === 'production') return 'success'
  if (stage === 'validated') return 'info'
  if (stage === 'candidate') return 'secondary'
  return 'outline'
}

export function ModelPickerControl({
  models,
  value,
  onChange,
  taskFilter,
  packIdFilter,
  disabled,
}: Props) {
  const { t } = useI18n()
  const [showAll, setShowAll] = useState(false)
  const [manualMode, setManualMode] = useState(false)

  const hasFilter = Boolean(taskFilter || packIdFilter)

  const filteredModels = useMemo(() => {
    if (showAll || !hasFilter) return models
    const matches = models.filter((m) => {
      if (packIdFilter && m.packId && m.packId !== packIdFilter) return false
      if (taskFilter && taskFilter !== 'any' && taskFilter !== 'custom' && m.task && m.task !== taskFilter) {
        return false
      }
      return true
    })
    return matches.length > 0 ? matches : models
  }, [hasFilter, models, packIdFilter, showAll, taskFilter])

  const selectedModel = useMemo(
    () => models.find((m) => m.id === value) ?? null,
    [models, value],
  )

  const missingInFiltered =
    Boolean(value) && !filteredModels.some((m) => m.id === value)

  const options = useMemo(() => {
    const sorted = [...filteredModels].sort((a, b) => {
      const stageRank = (s?: string) => (s === 'production' ? 0 : s === 'validated' ? 1 : 2)
      const diff = stageRank(a.stage) - stageRank(b.stage)
      if (diff !== 0) return diff
      return (b.createdAt ?? 0) - (a.createdAt ?? 0)
    })
    return sorted
  }, [filteredModels])

  const formatOptionLabel = (m: ModelInfo) => {
    const ver = m.versionSeq ? `v${m.versionSeq}` : m.version || 'v1'
    const st = m.stage || 'candidate'
    const formats =
      m.artifacts && m.artifacts.length > 0
        ? m.artifacts.map((a) => a.format).join(', ')
        : m.framework || m.runtime
    return `${m.name} ${ver} [${st}] · ${m.task}${formats ? ` (${formats})` : ''}`
  }

  const preprocessSummary = (() => {
    const c = selectedModel?.preprocessContract
    if (!c) return ''
    const parts: string[] = []
    if (c.colorSpace) parts.push(c.colorSpace)
    if (c.resizeMode) parts.push(c.resizeMode)
    if (Array.isArray(c.inputSize) && c.inputSize.length >= 2) {
      parts.push(`${c.inputSize[0]}×${c.inputSize[1]}`)
    }
    return parts.join(' · ')
  })()

  return (
    <div className="space-y-1.5">
      <div className="flex items-center gap-1.5">
        {manualMode ? (
          <input
            type="text"
            className="nodrag nowheel h-8 w-full min-w-0 rounded-control border border-line-strong/70 bg-surface px-2.5 font-mono text-xs text-ink shadow-btn outline-none transition-[border-color,box-shadow] focus:border-brand focus:ring-2 focus:ring-brand/20 disabled:opacity-60"
            value={value}
            disabled={disabled}
            placeholder={t('Enter model ID...')}
            onChange={(e) => onChange(e.target.value)}
          />
        ) : (
          <select
            className="nodrag nowheel h-8 w-full min-w-0 rounded-control border border-line-strong/70 bg-surface px-2 text-xs text-ink shadow-btn outline-none transition-[border-color,box-shadow] focus:border-brand focus:ring-2 focus:ring-brand/20 disabled:opacity-60"
            value={value}
            disabled={disabled}
            onChange={(e) => onChange(e.target.value)}
          >
            <option value="">{t('— Select a registered model —')}</option>
            {missingInFiltered && (
              <option value={value}>
                {value} ({t('unlisted')})
              </option>
            )}
            {options.map((m) => (
              <option key={m.id} value={m.id}>
                {formatOptionLabel(m)}
              </option>
            ))}
          </select>
        )}
        <Button
          type="button"
          variant="ghost"
          size="icon-sm"
          className="size-8 shrink-0 text-ink-3 hover:text-ink"
          title={manualMode ? t('Switch to model selector') : t('Enter model ID manually')}
          onClick={() => setManualMode((v) => !v)}
        >
          {manualMode ? <ListFilter className="size-3.5" /> : <Keyboard className="size-3.5" />}
        </Button>
      </div>

      {!manualMode && hasFilter && models.length > filteredModels.length && (
        <div className="flex items-center justify-between text-[10px] text-ink-3">
          <span>
            {t('Filtered by {filter}', {
              filter: [packIdFilter, taskFilter].filter(Boolean).join(' / '),
            })}
          </span>
          <button
            type="button"
            className="text-brand-ink hover:underline"
            onClick={() => setShowAll((v) => !v)}
          >
            {showAll
              ? t('Show matching')
              : t('Show all ({total})', { total: models.length })}
          </button>
        </div>
      )}

      {selectedModel && (
        <div className="rounded-control border border-line/70 bg-inset px-2.5 py-2 text-[10.5px] space-y-1">
          <div className="flex flex-wrap items-center justify-between gap-1">
            <span className="flex items-center gap-1 font-medium text-ink">
              <Box className="size-3 text-ink-3" />
              {selectedModel.name}{' '}
              <span className="font-mono text-ink-3">
                v{selectedModel.versionSeq ?? 1}
              </span>
            </span>
            <Badge
              variant={stageBadgeVariant(selectedModel.stage)}
              className="px-1.5 py-0 text-[9px]"
            >
              {t(selectedModel.stage || 'candidate')}
            </Badge>
          </div>
          {selectedModel.artifacts && selectedModel.artifacts.length > 0 && (
            <div className="flex flex-wrap gap-1">
              {selectedModel.artifacts.map((art, idx) => (
                <Badge
                  key={`${art.format}-${idx}`}
                  variant="outline"
                  className="px-1 py-0 font-mono text-[9px]"
                >
                  {art.format}
                  {art.precision ? `/${art.precision}` : ''}
                </Badge>
              ))}
            </div>
          )}
          {selectedModel.labels && selectedModel.labels.length > 0 && (
            <div className="truncate text-ink-3" title={selectedModel.labels.join(', ')}>
              {t('Labels')}: {selectedModel.labels.slice(0, 6).join(', ')}
              {selectedModel.labels.length > 6 ? ` +${selectedModel.labels.length - 6}` : ''}
            </div>
          )}
          {preprocessSummary && (
            <div className="font-mono text-[9.5px] text-ink-3">{preprocessSummary}</div>
          )}
        </div>
      )}
    </div>
  )
}
