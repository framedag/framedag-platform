// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import type { Edge, Node } from '@xyflow/react'
import { ArrowRight, ChevronDown, ChevronRight, Plug, Trash2 } from 'lucide-react'
import { ModelPickerControl } from '@/components/studio/ModelPickerControl'
import { LiteralControl } from '@/components/studio/StudioFlowElements'
import {
  type FlowNodeData,
  isDataPort,
  isEditableLiteral,
} from '@/components/studio/studioGraph'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card'
import { Label } from '@/components/ui/label'
import { ScrollArea } from '@/components/ui/scroll-area'
import { Textarea } from '@/components/ui/textarea'
import { useI18n } from '@/i18n/I18nContext'
import type { ModelInfo, OperatorPort } from '@/lib/types'

interface NodeInspectorPanelProps {
  nodes: Node<FlowNodeData>[]
  selectedNode: Node<FlowNodeData> | null
  selectedEdge: Edge | null
  selectedConnectedInputs: Set<string>
  models: ModelInfo[]
  jsonDraft: string
  onJsonDraftChange: (val: string) => void
  onApplyJsonDraft: () => void
  showAdvancedParams: boolean
  onToggleAdvancedParams: () => void
  showRawJson: boolean
  onToggleRawJson: () => void
  deleteActionLabel: string
  onDeleteSelection: () => void
  onUngroupSelected: () => void
  onUpdateInput: (key: string, val: unknown) => void
  onToggleExposedPort: (portName: string) => void
}

export function NodeInspectorPanel({
  nodes,
  selectedNode,
  selectedEdge,
  selectedConnectedInputs,
  models,
  jsonDraft,
  onJsonDraftChange,
  onApplyJsonDraft,
  showAdvancedParams,
  onToggleAdvancedParams,
  showRawJson,
  onToggleRawJson,
  deleteActionLabel,
  onDeleteSelection,
  onUngroupSelected,
  onUpdateInput,
  onToggleExposedPort,
}: NodeInspectorPanelProps) {
  const { t } = useI18n()
  const ungroupSelected = onUngroupSelected
  const deleteSelection = onDeleteSelection
  const toggleExposedPort = onToggleExposedPort
  const updateSelectedInput = onUpdateInput
  const setShowAdvancedParams = (_updater?: (v: boolean) => boolean) => onToggleAdvancedParams()
  const setShowRawJson = (_updater?: (v: boolean) => boolean) => onToggleRawJson()
  const applyJsonDraft = onApplyJsonDraft
  const setJsonDraft = onJsonDraftChange

  return (
        <Card className="min-h-0 lg:col-span-3">
          <CardHeader className="shrink-0 flex flex-row items-center justify-between space-y-0 px-4 pt-1 pb-0">
            <CardTitle className="text-sm">
              {selectedNode ? t('Node Properties') : selectedEdge ? t('Connection') : t('Node Properties')}
            </CardTitle>
            {selectedNode && (
              <div className="flex items-center gap-1">
                {selectedNode.data.typeId.startsWith('group.') && (
                  <Button variant="outline" size="sm" className="h-7 px-2 text-[11px]" onClick={ungroupSelected}>
                    {t('Expand Node Group')}
                  </Button>
                )}
                <Button
                  variant="outline"
                  size="sm"
                  className="h-7 gap-1 border-red/25 px-2 text-[11px] text-red shadow-none hover:bg-red-tint hover:text-red"
                  onClick={deleteSelection}
                  title={t('Delete selected nodes / edges (Delete)')}
                >
                  <Trash2 className="size-3" />
                  {deleteActionLabel}
                </Button>
              </div>
            )}
          </CardHeader>
          <CardContent className="min-h-0 flex-1 px-4 pt-1 pb-1">
            <ScrollArea className="h-full pr-2">
              {!selectedNode && selectedEdge ? (
                <div className="space-y-4 py-2">
                  <div className="space-y-2 rounded-control bg-inset p-3 shadow-hairline">
                    <div className="text-[10px] font-semibold tracking-[0.08em] text-ink-3 uppercase">
                      {t('Connection')}
                    </div>
                    <div className="flex items-center gap-2 text-xs font-medium text-ink">
                      <span
                        className="min-w-0 flex-1 truncate"
                        title={
                          nodes.find((n) => n.id === selectedEdge.source)?.data.label ??
                          selectedEdge.source
                        }
                      >
                        {nodes.find((n) => n.id === selectedEdge.source)?.data.label ??
                          selectedEdge.source}
                      </span>
                      <ArrowRight className="size-3.5 shrink-0 text-ink-3" />
                      <span
                        className="min-w-0 flex-1 truncate"
                        title={
                          nodes.find((n) => n.id === selectedEdge.target)?.data.label ??
                          selectedEdge.target
                        }
                      >
                        {nodes.find((n) => n.id === selectedEdge.target)?.data.label ??
                          selectedEdge.target}
                      </span>
                    </div>
                    <div className="font-mono text-[10.5px] text-ink-3">
                      {selectedEdge.sourceHandle ?? 'frame'} → {selectedEdge.targetHandle ?? 'frame'}
                    </div>
                  </div>
                  <p className="text-[11px] leading-relaxed text-ink-3">
                    {t('Click the × on the connection or press Delete to remove it.')}
                  </p>
                  <Button
                    variant="outline"
                    size="sm"
                    className="w-full border-red/25 text-red shadow-none hover:bg-red-tint hover:text-red"
                    onClick={deleteSelection}
                  >
                    <Trash2 className="size-3.5" />
                    {t('Delete Connection')}
                  </Button>
                </div>
              ) : !selectedNode ? (
                <p className="py-6 text-xs text-ink-3">
                  {t('Select a node or connection on the canvas to inspect or delete it')}
                </p>
              ) : (() => {
                const paramPorts = selectedNode.data.inputPorts.filter((p) => !isDataPort(p))
                const basicParams = paramPorts.filter((p) => p.ui?.group !== 'advanced')
                const advancedParams = paramPorts.filter((p) => p.ui?.group === 'advanced')
                const exposedSet = new Set(selectedNode.data.exposedPorts ?? [])
                const renderParam = (p: OperatorPort) => {
                  const connected = selectedConnectedInputs.has(p.name)
                  const exposed = exposedSet.has(p.name)
                  const val = selectedNode.data.inputs[p.name] ?? p.defaultValue
                  const isModelSelect =
                    p.ui?.widget === 'model_select' || p.name === 'model_id'
                  return (
                    <div key={p.name} className="space-y-1.5">
                      <div className="flex items-center justify-between gap-1.5">
                        <Label className="min-w-0 truncate text-xs">
                          {t(p.label ?? p.name)}
                          <span className="ml-1 font-mono text-[9.5px] text-muted-foreground">
                            {isModelSelect ? 'ModelRef' : p.type}
                          </span>
                        </Label>
                        <div className="flex shrink-0 items-center gap-1">
                          {connected && (
                            <span className="text-[9.5px] text-sky-600 dark:text-sky-400">
                              {t('Driven by connection')}
                            </span>
                          )}
                          <Button
                            type="button"
                            variant={exposed ? 'secondary' : 'ghost'}
                            size="icon-sm"
                            className="size-5 text-ink-3 hover:text-ink"
                            disabled={connected}
                            title={exposed ? t('Hide port from canvas') : t('Expose as port on canvas')}
                            onClick={() => toggleExposedPort(p.name)}
                          >
                            <Plug className="size-3" />
                          </Button>
                        </div>
                      </div>
                      {p.ui?.description && (
                        <p className="text-[10px] text-ink-3">{t(p.ui.description)}</p>
                      )}
                      {isModelSelect ? (
                        <ModelPickerControl
                          models={models}
                          value={String(val ?? '')}
                          taskFilter={p.ui?.task || selectedNode.data.task}
                          packIdFilter={p.ui?.packId}
                          disabled={connected}
                          onChange={(v) => updateSelectedInput(p.name, v)}
                        />
                      ) : (
                        <LiteralControl
                          port={p}
                          value={val}
                          disabled={connected || !isEditableLiteral(p)}
                          onChange={(v) => updateSelectedInput(p.name, v)}
                        />
                      )}
                    </div>
                  )
                }
                return (
                  <div className="space-y-5 py-1">
                    <div className="rounded-md bg-muted/60 p-2.5">
                      <div className="flex items-center justify-between gap-2">
                        <div className="truncate text-xs font-semibold">{t(selectedNode.data.label)}</div>
                        {selectedNode.data.packId && (
                          <Badge variant="success" className="shrink-0 px-1.5 py-0 text-[9px]">
                            Pack
                          </Badge>
                        )}
                      </div>
                      <div className="mt-0.5 font-mono text-[10.5px] text-muted-foreground">
                        {selectedNode.id} · {selectedNode.data.typeId}
                      </div>
                      {selectedNode.data.packId && (
                        <div className="mt-0.5 text-[10px] text-ink-3">
                          {selectedNode.data.packName || selectedNode.data.packId}
                          {selectedNode.data.packVersion ? ` v${selectedNode.data.packVersion}` : ''}
                        </div>
                      )}
                      {selectedNode.data.description && (
                        <div className="mt-1 text-[10px] text-muted-foreground">
                          {t(selectedNode.data.description)}
                        </div>
                      )}
                    </div>

                    {basicParams.length > 0 && (
                      <div className="space-y-4">{basicParams.map(renderParam)}</div>
                    )}

                    {advancedParams.length > 0 && (
                      <div className="border-t border-line pt-2">
                        <button
                          type="button"
                          className="flex w-full items-center justify-between py-1 text-[11px] font-medium text-ink-2 hover:text-ink"
                          onClick={() => setShowAdvancedParams((v) => !v)}
                        >
                          <span>{t('Advanced Parameters')} ({advancedParams.length})</span>
                          {showAdvancedParams ? (
                            <ChevronDown className="size-3.5" />
                          ) : (
                            <ChevronRight className="size-3.5" />
                          )}
                        </button>
                        {showAdvancedParams && (
                          <div className="mt-3 space-y-4">{advancedParams.map(renderParam)}</div>
                        )}
                      </div>
                    )}

                    <div className="space-y-1.5 border-t border-line pt-2">
                      <button
                        type="button"
                        className="flex w-full items-center justify-between py-1 text-[11px] font-medium text-ink-3 hover:text-ink"
                        onClick={() => setShowRawJson((v) => !v)}
                      >
                        <span>{t('Raw Input JSON')}</span>
                        {showRawJson ? (
                          <ChevronDown className="size-3.5" />
                        ) : (
                          <ChevronRight className="size-3.5" />
                        )}
                      </button>
                      {showRawJson && (
                        <div className="space-y-2 pt-1">
                          <div className="flex justify-end">
                            <Button variant="outline" size="sm" className="h-6 text-[11px]" onClick={applyJsonDraft}>
                              {t('Apply JSON')}
                            </Button>
                          </div>
                          <Textarea
                            value={jsonDraft}
                            onChange={(e) => setJsonDraft(e.target.value)}
                            className="min-h-[160px] font-mono text-[11px]"
                          />
                        </div>
                      )}
                    </div>
                  </div>
                )
              })()}
            </ScrollArea>
          </CardContent>
        </Card>
  )
}
