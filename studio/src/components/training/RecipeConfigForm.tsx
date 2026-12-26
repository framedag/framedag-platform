// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useState } from 'react'
import { ChevronDown, ChevronRight, Code2, SlidersHorizontal } from 'lucide-react'
import { CopyButton } from '@/components/CopyButton'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { useI18n } from '@/i18n/I18nContext'
import type { PackExporterInfo, PackRecipeField } from '@/lib/types'

function FieldControl({
  field,
  value,
  onChange,
}: {
  field: PackRecipeField
  value: unknown
  onChange: (next: unknown) => void
}) {
  const { t } = useI18n()
  const label = t(field.label || field.key)
  return (
    <div className="space-y-1.5">
      <div className="flex items-center justify-between gap-1">
        <Label className="text-xs">{label}</Label>
        {field.required && <span className="text-[10px] text-red">*</span>}
      </div>
      {field.type === 'bool' ? (
        <select
          className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
          value={value === true ? 'true' : 'false'}
          onChange={(e) => onChange(e.target.value === 'true')}
        >
          <option value="true">{t('true')}</option>
          <option value="false">{t('false')}</option>
        </select>
      ) : field.type === 'select' ? (
        <select
          className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
          value={value === undefined ? '' : String(value)}
          onChange={(e) => onChange(e.target.value)}
        >
          {(field.options ?? []).map((opt) => (
            <option key={opt} value={opt}>
              {opt}
            </option>
          ))}
        </select>
      ) : field.type === 'int' || field.type === 'float' ? (
        <Input
          type="number"
          step={field.step ?? (field.type === 'int' ? 1 : 'any')}
          min={field.min}
          max={field.max}
          value={value === undefined || value === '' ? '' : Number(value)}
          onChange={(e) => onChange(e.target.value === '' ? '' : Number(e.target.value))}
          className="h-8 text-xs tabular-nums"
        />
      ) : (
        <Input
          value={value === undefined ? '' : String(value)}
          onChange={(e) => onChange(e.target.value)}
          className="h-8 text-xs"
        />
      )}
      {field.description && (
        <p className="text-[10px] leading-snug text-muted-foreground">{t(field.description)}</p>
      )}
    </div>
  )
}

export function RecipeConfigForm({
  fields,
  config,
  onChange,
  exporters,
  exportTargets,
  onExportTargetsChange,
  cliSnippet,
}: {
  fields: PackRecipeField[]
  config: Record<string, unknown>
  onChange: (next: Record<string, unknown>) => void
  exporters?: PackExporterInfo[]
  exportTargets?: string[]
  onExportTargetsChange?: (next: string[]) => void
  cliSnippet?: string
}) {
  const { t } = useI18n()
  const [rawMode, setRawMode] = useState(false)
  const [showAdvanced, setShowAdvanced] = useState(false)
  const [rawText, setRawText] = useState(() => JSON.stringify(config, null, 2))
  const [jsonErr, setJsonErr] = useState('')

  const basicFields = fields.filter((f) => f.group !== 'advanced')
  const advancedFields = fields.filter((f) => f.group === 'advanced')

  const toggleMode = () => {
    if (!rawMode) {
      setRawText(JSON.stringify(config, null, 2))
      setJsonErr('')
      setRawMode(true)
    } else {
      try {
        const parsed = JSON.parse(rawText) as Record<string, unknown>
        if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
          setJsonErr(t('Config must be a JSON object'))
          return
        }
        onChange(parsed)
        setJsonErr('')
        setRawMode(false)
      } catch {
        setJsonErr(t('Config must be valid JSON'))
      }
    }
  }

  return (
    <div className="space-y-3">
      <div className="flex items-center justify-between gap-2">
        <span className="text-[11px] font-semibold tracking-[0.04em] text-ink-3 uppercase">
          {t('Parameters')}
        </span>
        <Button type="button" variant="ghost" size="sm" className="h-7 gap-1 px-2 text-[11px]" onClick={toggleMode}>
          {rawMode ? <SlidersHorizontal className="size-3" /> : <Code2 className="size-3" />}
          {rawMode ? t('Form View') : t('Raw JSON')}
        </Button>
      </div>

      {rawMode ? (
        <div className="space-y-1.5">
          <textarea
            value={rawText}
            onChange={(e) => {
              const next = e.target.value
              setRawText(next)
              try {
                const parsed = JSON.parse(next) as Record<string, unknown>
                if (parsed && typeof parsed === 'object' && !Array.isArray(parsed)) {
                  onChange(parsed)
                  setJsonErr('')
                }
              } catch {
                setJsonErr(t('Config must be valid JSON'))
              }
            }}
            spellCheck={false}
            className="h-44 w-full resize-y rounded-control bg-inset p-2.5 font-mono text-[11px] leading-relaxed text-ink shadow-hairline outline-none focus:ring-2 focus:ring-brand/25"
          />
          {jsonErr && <p className="text-[10.5px] text-red">{jsonErr}</p>}
        </div>
      ) : (
        <div className="space-y-3">
          {basicFields.length > 0 && (
            <div className="grid grid-cols-2 gap-3 md:grid-cols-3">
              {basicFields.map((field) => (
                <FieldControl
                  key={field.key}
                  field={field}
                  value={config[field.key]}
                  onChange={(v) => onChange({ ...config, [field.key]: v })}
                />
              ))}
            </div>
          )}

          {advancedFields.length > 0 && (
            <div className="rounded-control bg-inset p-2.5 shadow-hairline">
              <button
                type="button"
                className="flex w-full items-center justify-between text-left text-[11px] font-medium text-ink-2 hover:text-ink"
                onClick={() => setShowAdvanced((s) => !s)}
              >
                <span className="flex items-center gap-1.5">
                  {showAdvanced ? <ChevronDown className="size-3.5" /> : <ChevronRight className="size-3.5" />}
                  {t('Advanced Parameters')} ({advancedFields.length})
                </span>
              </button>
              {showAdvanced && (
                <div className="mt-3 grid grid-cols-2 gap-3 md:grid-cols-3">
                  {advancedFields.map((field) => (
                    <FieldControl
                      key={field.key}
                      field={field}
                      value={config[field.key]}
                      onChange={(v) => onChange({ ...config, [field.key]: v })}
                    />
                  ))}
                </div>
              )}
            </div>
          )}
        </div>
      )}

      {exporters && exporters.length > 0 && onExportTargetsChange && (
        <div className="space-y-1.5 rounded-control bg-inset p-2.5 shadow-hairline">
          <div className="text-[11px] font-medium text-ink-2">{t('Post-Training Export')}</div>
          <div className="flex flex-wrap gap-2">
            {exporters.map((exp) => {
              const checked = (exportTargets ?? []).includes(exp.id)
              return (
                <label
                  key={exp.id}
                  className="flex cursor-pointer items-center gap-1.5 rounded-chip border border-line-strong/70 bg-surface px-2.5 py-1 text-[11px] text-ink"
                >
                  <input
                    type="checkbox"
                    checked={checked}
                    onChange={(e) => {
                      const prev = exportTargets ?? []
                      onExportTargetsChange(
                        e.target.checked ? [...prev, exp.id] : prev.filter((x) => x !== exp.id),
                      )
                    }}
                  />
                  <span>{exp.name || exp.id}</span>
                  <Badge variant="outline" className="font-mono text-[9px]">
                    {exp.fromFormat} → {exp.toFormat}
                  </Badge>
                </label>
              )
            })}
          </div>
        </div>
      )}

      {cliSnippet && (
        <div className="flex items-center justify-between gap-2 rounded-control bg-inset px-3 py-2 shadow-hairline">
          <code className="min-w-0 flex-1 truncate font-mono text-[10.5px] text-ink-2">
            {cliSnippet}
          </code>
          <CopyButton value={cliSnippet} />
        </div>
      )}
    </div>
  )
}
