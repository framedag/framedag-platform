// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { ChevronDown, ChevronRight, Package, Plus } from 'lucide-react'
import { Badge } from '@/components/ui/badge'
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import { ScrollArea } from '@/components/ui/scroll-area'
import { CATEGORY_LABELS } from '@/components/studio/studioGraph'
import { useI18n } from '@/i18n/I18nContext'
import type { OperatorDescriptor } from '@/lib/types'

export interface PackOperatorGroup {
  label: string
  version?: string
  ops: OperatorDescriptor[]
}

interface OperatorPalettePanelProps {
  allOperatorsCount: number
  paletteSearch: string
  onPaletteSearchChange: (val: string) => void
  packOperatorGroups: Array<[string, PackOperatorGroup]>
  coreOperatorGroups: Array<[string, OperatorDescriptor[]]>
  lowLevelOperatorGroups: Array<[string, OperatorDescriptor[]]>
  showLowLevelPalette: boolean
  onToggleLowLevelPalette: () => void
  onAddOperator: (op: OperatorDescriptor) => void
}

export function OperatorPalettePanel({
  allOperatorsCount,
  paletteSearch,
  onPaletteSearchChange,
  packOperatorGroups,
  coreOperatorGroups,
  lowLevelOperatorGroups,
  showLowLevelPalette,
  onToggleLowLevelPalette,
  onAddOperator,
}: OperatorPalettePanelProps) {
  const { t } = useI18n()
  const allOperators = { length: allOperatorsCount }
  const setPaletteSearch = onPaletteSearchChange
  const setShowLowLevelPalette = (_updater?: (v: boolean) => boolean) => onToggleLowLevelPalette()

  return (
        <Card className="min-h-0 lg:col-span-3">
          <CardHeader className="shrink-0 gap-0 px-4 pt-1 pb-0">
            <CardTitle className="flex items-center justify-between text-sm">
              {t('Node Library')}
              <span className="font-mono text-[10.5px] font-normal text-ink-3">{allOperators.length}</span>
            </CardTitle>
            <Input
              value={paletteSearch}
              onChange={(e) => setPaletteSearch(e.target.value)}
              placeholder={t('Search nodes...')}
              className="mt-2 h-8 text-xs"
            />
          </CardHeader>
          <CardContent className="min-h-0 flex-1 p-0">
            <ScrollArea className="h-full px-3 pb-3 pt-2">
              <div className="space-y-3">
                {packOperatorGroups.length > 0 && (
                  <div className="space-y-2 rounded-control border border-emerald-500/25 bg-emerald-500/5 p-2">
                    <div className="flex items-center gap-1.5 px-0.5 text-[10px] font-semibold uppercase tracking-[0.08em] text-emerald-700 dark:text-emerald-300">
                      <Package className="size-3" />
                      {t('Installed Algorithm Packs')}
                    </div>
                    {packOperatorGroups.map(([packId, group]) => (
                      <div key={packId} className="space-y-1">
                        <div className="flex items-center justify-between gap-1 px-0.5 text-[10px] text-ink-2">
                          <span className="truncate font-medium">{group.label}</span>
                          {group.version && (
                            <span className="shrink-0 font-mono text-[9px] text-ink-3">
                              v{group.version}
                            </span>
                          )}
                        </div>
                        {group.ops.map((op) => (
                          <button
                            key={op.typeId}
                            type="button"
                            onClick={() => onAddOperator(op)}
                            className="group w-full overflow-hidden rounded-control border border-line/80 bg-surface p-2 text-left shadow-hairline transition-[background-color,box-shadow,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover hover:shadow-btn active:scale-[0.99]"
                          >
                            <div className="flex min-w-0 items-center justify-between gap-1">
                              <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink" title={t(op.displayName)}>
                                {t(op.displayName)}
                              </span>
                              <Plus className="h-3 w-3 shrink-0 text-ink-3 transition-colors group-hover:text-ink" />
                            </div>
                            <div className="mt-1 flex min-w-0 items-center justify-between gap-1">
                              <span className="min-w-0 flex-1 truncate font-mono text-[10px] text-ink-3">
                                {op.typeId}
                              </span>
                              <div className="flex shrink-0 items-center gap-1">
                                {op.implementations && op.implementations.length > 0 && (
                                  <div className="flex items-center gap-0.5">
                                    {op.implementations.slice(0, 3).map((impl) => {
                                      const b = impl.backend.toLowerCase()
                                      const shortLabel = b.includes('tensorrt') || b === 'trt'
                                        ? 'TRT'
                                        : b.includes('openvino') || b === 'ov'
                                          ? 'OV'
                                          : b.includes('onnx') || b === 'ort'
                                            ? 'ORT'
                                            : b.includes('python')
                                              ? 'PY'
                                              : impl.backend.slice(0, 3).toUpperCase()
                                      return (
                                        <Badge
                                          key={`${op.typeId}-${impl.backend}-${impl.symbol ?? ''}`}
                                          variant="secondary"
                                          className="px-1 py-0 font-mono text-[8px]"
                                        >
                                          {shortLabel}
                                        </Badge>
                                      )
                                    })}
                                  </div>
                                )}
                                {op.task && (
                                  <Badge variant="outline" className="px-1 py-0 text-[8.5px]">
                                    {t(op.task)}
                                  </Badge>
                                )}
                                <Badge variant="success" className="px-1 py-0 text-[9px]">
                                  Pack
                                </Badge>
                              </div>
                            </div>
                          </button>
                        ))}
                      </div>
                    ))}
                  </div>
                )}

                {coreOperatorGroups.map(([category, ops]) => (
                  <div key={category}>
                    <div className="mb-1 px-0.5 text-[10px] font-semibold uppercase tracking-[0.08em] text-ink-3">
                      {t(CATEGORY_LABELS[category] ?? category)}
                    </div>
                    <div className="space-y-1.5">
                      {ops.map((op) => (
                        <button
                          key={op.typeId}
                          type="button"
                          onClick={() => onAddOperator(op)}
                          className="group w-full overflow-hidden rounded-control border border-line/80 bg-surface p-2 text-left shadow-hairline transition-[background-color,box-shadow,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover hover:shadow-btn active:scale-[0.99]"
                        >
                          <div className="flex min-w-0 items-center justify-between gap-1">
                            <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink" title={t(op.displayName)}>
                              {t(op.displayName)}
                            </span>
                            <Plus className="h-3 w-3 shrink-0 text-ink-3 transition-colors group-hover:text-ink" />
                          </div>
                          <div className="mt-1 flex min-w-0 items-center justify-between gap-1">
                            <span className="min-w-0 flex-1 truncate font-mono text-[10px] text-ink-3">
                              {op.typeId}
                            </span>
                            <Badge variant={op.runtime === 'python' ? 'info' : 'secondary'} className="ml-1 shrink-0 px-1 py-0 text-[9px]">
                              {op.runtime === 'python' ? 'Py' : op.category === 'group' ? 'G' : 'C++'}
                            </Badge>
                          </div>
                        </button>
                      ))}
                    </div>
                  </div>
                ))}

                {lowLevelOperatorGroups.length > 0 && (
                  <div className="border-t border-line pt-2">
                    <button
                      type="button"
                      className="flex w-full items-center justify-between rounded px-1 py-1 text-[10.5px] font-semibold uppercase tracking-[0.06em] text-ink-3 hover:bg-hover hover:text-ink"
                      onClick={() => setShowLowLevelPalette((v) => !v)}
                    >
                      <span>{t('Basic Image Processing & Values')}</span>
                      {showLowLevelPalette || paletteSearch.trim() ? (
                        <ChevronDown className="size-3.5" />
                      ) : (
                        <ChevronRight className="size-3.5" />
                      )}
                    </button>
                    {(showLowLevelPalette || paletteSearch.trim().length > 0) && (
                      <div className="mt-2 space-y-3">
                        {lowLevelOperatorGroups.map(([category, ops]) => (
                          <div key={category}>
                            <div className="mb-1 px-0.5 text-[10px] font-semibold uppercase tracking-[0.08em] text-ink-3">
                              {t(CATEGORY_LABELS[category] ?? category)}
                            </div>
                            <div className="space-y-1.5">
                              {ops.map((op) => (
                                <button
                                  key={op.typeId}
                                  type="button"
                                  onClick={() => onAddOperator(op)}
                                  className="group w-full overflow-hidden rounded-control border border-line/80 bg-surface p-2 text-left shadow-hairline transition-[background-color,box-shadow,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover hover:shadow-btn active:scale-[0.99]"
                                >
                                  <div className="flex min-w-0 items-center justify-between gap-1">
                                    <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink" title={t(op.displayName)}>
                                      {t(op.displayName)}
                                    </span>
                                    <Plus className="h-3 w-3 shrink-0 text-ink-3 transition-colors group-hover:text-ink" />
                                  </div>
                                  <div className="mt-1 flex min-w-0 items-center justify-between gap-1">
                                    <span className="min-w-0 flex-1 truncate font-mono text-[10px] text-ink-3">
                                      {op.typeId}
                                    </span>
                                    <Badge variant={op.runtime === 'python' ? 'info' : 'secondary'} className="ml-1 shrink-0 px-1 py-0 text-[9px]">
                                      {op.runtime === 'python' ? 'Py' : op.category === 'group' ? 'G' : 'C++'}
                                    </Badge>
                                  </div>
                                </button>
                              ))}
                            </div>
                          </div>
                        ))}
                      </div>
                    )}
                  </div>
                )}
              </div>
            </ScrollArea>
          </CardContent>
        </Card>
  )
}
