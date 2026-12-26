// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { ArrowRight } from 'lucide-react'
import { toast } from 'sonner'
import { DebugOverlayPreview } from '@/components/studio/DebugOverlayPreview'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card'
import { sendDebugFrameToDataset } from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type {
  DatasetInfo,
  DebugFrameResponse,
  NodeDebugOutput,
  NodeDebugPortOutput,
} from '@/lib/types'

interface StepDebugPanelProps {
  debugRes: DebugFrameResponse | null
  activeDebugNode: NodeDebugOutput | null
  onSelectDebugNode: (node: NodeDebugOutput | null) => void
  activeDebugPort: string | null
  onSelectDebugPort: (port: string | null) => void
  activeDebugPortData: NodeDebugPortOutput | null
  customImageB64?: string
  evalDatasets: DatasetInfo[]
  selectedPipeId: string
  feedbackDatasetId: string
  onFeedbackDatasetChange: (id: string) => void
  sendingFeedback: boolean
  onSendingFeedbackChange: (busy: boolean) => void
}

export function StepDebugPanel({
  debugRes,
  activeDebugNode,
  onSelectDebugNode,
  activeDebugPort,
  onSelectDebugPort,
  activeDebugPortData,
  customImageB64,
  evalDatasets,
  selectedPipeId,
  feedbackDatasetId,
  onFeedbackDatasetChange,
  sendingFeedback,
  onSendingFeedbackChange,
}: StepDebugPanelProps) {
  const { t } = useI18n()
  if (!debugRes) return null

  const setActiveDebugNode = onSelectDebugNode
  const setActiveDebugPort = onSelectDebugPort
  const setFeedbackDatasetId = onFeedbackDatasetChange
  const setSendingFeedback = onSendingFeedbackChange

  return (
    <>
      {/* Step-by-Step Single Frame Debugger */}
      {debugRes && (
        <Card>
          <CardHeader className="py-3">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <CardTitle className="flex flex-wrap items-center gap-2 text-sm">
                <span>
                  {t('Single-Frame Step Debug Result · Total')}{' '}
                  <span className="font-mono tabular-nums">
                    {(debugRes.totalDurationUs / 1000).toFixed(2)} ms
                  </span>{' '}
                  ({debugRes.imageWidth}×{debugRes.imageHeight})
                </span>
                {(debugRes.cacheHits ?? 0) > 0 && (
                  <Badge variant="success" className="text-[10px]">
                    {t('Cache hits: {count}', { count: debugRes.cacheHits ?? 0 })}
                  </Badge>
                )}
                {debugRes.executionProfile && (
                  <Badge variant="outline" className="font-mono text-[10px]">
                    {debugRes.executionProfile}
                  </Badge>
                )}
              </CardTitle>
              <div className="flex flex-wrap gap-1.5">
                {debugRes.nodes.map((n) => (
                  <Button
                    key={n.nodeId}
                    size="sm"
                    variant={activeDebugNode?.nodeId === n.nodeId ? 'default' : 'outline'}
                    className="h-7 text-xs font-mono"
                    onClick={() => {
                      setActiveDebugNode(n)
                      setActiveDebugPort(null)
                    }}
                  >
                    {n.nodeId} ({(n.durationUs / 1000).toFixed(1)}ms)
                    {n.cached && (
                      <Badge variant="success" className="ml-1.5 px-1 py-0 text-[9px]">
                        {t('Cached')}
                      </Badge>
                    )}
                  </Button>
                ))}
              </div>
            </div>
          </CardHeader>
          {activeDebugNode && (
            <CardContent className="space-y-3">
              {(() => {
                const route = debugRes.resolvedRoutes?.find((r) => r.nodeId === activeDebugNode.nodeId)
                if (!route) return null
                return (
                  <div className="flex flex-wrap items-center gap-2 rounded-control border border-line/80 bg-bg/60 px-2.5 py-1.5 text-[11px]">
                    <span className="font-medium text-ink-2">{t('Backend Route')}:</span>
                    <code className="font-mono text-ink">{route.logicalType}</code>
                    <ArrowRight className="size-3 text-ink-3" />
                    <code className="font-mono text-ink">{route.resolvedType}</code>
                    <Badge variant="info" className="font-mono text-[10px]">
                      {route.backend}
                    </Badge>
                    {route.artifactFormat && (
                      <Badge variant="outline" className="font-mono text-[10px]">
                        {route.artifactFormat}
                      </Badge>
                    )}
                  </div>
                )
              })()}
              {activeDebugNode.ports && activeDebugNode.ports.length > 0 && (
                <div className="flex flex-wrap gap-1.5">
                  {activeDebugNode.ports.map((p) => (
                    <Button
                      key={p.port}
                      size="sm"
                      variant={activeDebugPort === p.port ? 'secondary' : 'outline'}
                      className="h-6 text-[11px] font-mono"
                      onClick={() => setActiveDebugPort(activeDebugPort === p.port ? null : p.port)}
                    >
                      {p.port}:{p.type}
                    </Button>
                  ))}
                </div>
              )}
              <DebugOverlayPreview
                node={activeDebugNode}
                portData={activeDebugPortData}
                fallbackImageBase64={customImageB64}
                imageWidth={debugRes.imageWidth}
                imageHeight={debugRes.imageHeight}
              />
              {evalDatasets.length > 0 && (
                <div className="flex flex-wrap items-center justify-between gap-2 rounded-md border border-border bg-bg-1 px-2.5 py-2">
                  <span className="text-[11px] text-muted-foreground">
                    {t('Hard-Example Feedback Loop: send this debug frame & predictions to a draft dataset version')}
                  </span>
                  <div className="flex items-center gap-2">
                    <select
                      className="h-7 rounded border border-border bg-bg-0 px-2 text-[11px] text-ink"
                      value={feedbackDatasetId || evalDatasets[0]?.id || ''}
                      onChange={(e) => setFeedbackDatasetId(e.target.value)}
                    >
                      {evalDatasets.map((ds) => (
                        <option key={ds.id} value={ds.id}>
                          {ds.name} ({ds.task || 'classification'})
                        </option>
                      ))}
                    </select>
                    <Button
                      size="sm"
                      variant="outline"
                      className="h-7 text-[11px]"
                      disabled={sendingFeedback}
                      onClick={async () => {
                        const targetDsId = feedbackDatasetId || evalDatasets[0]?.id
                        const imgB64 = activeDebugNode?.previewJpegBase64 || customImageB64
                        if (!targetDsId || !imgB64) {
                          toast.error(t('No debug image or target dataset available'))
                          return
                        }
                        setSendingFeedback(true)
                        try {
                          const anns = Array.isArray(activeDebugNode?.annotations?.detections)
                            ? (activeDebugNode.annotations.detections as unknown as Record<string, unknown>[])
                            : []
                          const res = await sendDebugFrameToDataset({
                            datasetId: targetDsId,
                            imageBase64: imgB64,
                            annotations: anns,
                            pipelineId: selectedPipeId || undefined,
                            width: debugRes.imageWidth,
                            height: debugRes.imageHeight,
                          })
                          toast.success(
                            t('Sent debug frame to dataset draft version ({versionId})', {
                              versionId: res.versionId,
                            }),
                          )
                        } catch (err) {
                          toast.error(
                            err instanceof Error ? err.message : t('Failed to send debug frame'),
                          )
                        } finally {
                          setSendingFeedback(false)
                        }
                      }}
                    >
                      {sendingFeedback ? t('Sending...') : t('Send to Dataset')}
                    </Button>
                  </div>
                </div>
              )}
            </CardContent>
          )}
        </Card>
      )}
    </>
  )
}
