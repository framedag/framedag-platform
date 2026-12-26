// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useEffect, useState } from 'react'
import { ArrowRight, Box, GitBranch } from 'lucide-react'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogHeader,
  DialogTitle,
} from '@/components/ui/dialog'
import { Label } from '@/components/ui/label'
import { ScrollArea } from '@/components/ui/scroll-area'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { fetchTrainingArtifacts, fetchTrainingMetricsHistory } from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type { MetricHistoryPoint, PackRecipeMetricSpec, TrainingJobInfo } from '@/lib/types'
import { MetricsChart } from './MetricsChart'

function formatMetricNumber(val: unknown): string {
  if (typeof val !== 'number' || !Number.isFinite(val)) return '-'
  if (Math.abs(val) >= 100) return val.toFixed(1)
  if (Math.abs(val) >= 1) return val.toFixed(3)
  return val.toFixed(4)
}

export function TrainingJobDetailDialog({
  job,
  metricSpecs,
  onClose,
  onNavigate,
  onUseInInference,
}: {
  job: TrainingJobInfo | null
  metricSpecs?: PackRecipeMetricSpec[]
  onClose: () => void
  onNavigate?: (tab: string) => void
  onUseInInference?: (modelId: string) => void
}) {
  const { t, formatDateTime } = useI18n()
  const fmtTime = (ms?: number) => (ms ? formatDateTime(ms) : '-')
  const [artifacts, setArtifacts] = useState<Array<{ name: string; sizeBytes: number }>>([])
  const [history, setHistory] = useState<MetricHistoryPoint[]>([])

  useEffect(() => {
    if (!job) {
      setArtifacts([])
      setHistory([])
      return
    }
    let cancelled = false
    const loadExtras = () => {
      fetchTrainingArtifacts(job.id)
        .then((res) => {
          if (!cancelled) setArtifacts(res.artifacts)
        })
        .catch(() => {})
      fetchTrainingMetricsHistory(job.id)
        .then((res) => {
          if (!cancelled) setHistory(res.history ?? [])
        })
        .catch(() => {})
    }
    loadExtras()
    if (job.status === 'queued' || job.status === 'running') {
      const timer = window.setInterval(loadExtras, 2000)
      return () => {
        cancelled = true
        window.clearInterval(timer)
      }
    }
    return () => {
      cancelled = true
    }
  }, [job])

  const primaryKey = job?.primaryMetric?.key
  const primaryLabel = job?.primaryMetric?.label || primaryKey
  const primaryVal = primaryKey ? job?.metrics?.[primaryKey] : undefined
  const checkpoints = job?.checkpoints ?? []

  return (
    <Dialog open={job !== null} onOpenChange={(open) => !open && onClose()}>
      <DialogContent className="max-w-4xl max-h-[90vh] flex flex-col overflow-hidden">
        <DialogHeader>
          <DialogTitle className="flex flex-wrap items-center gap-2">
            <span>{t('Training Job Details')} · {job?.name}</span>
            {job?.task && (
              <Badge variant="secondary" className="text-[10px]">
                {t(job.task)}
              </Badge>
            )}
          </DialogTitle>
          <DialogDescription>
            {job?.id} · {job?.status ? t(job.status) : ''}
            {job?.packId ? ` · ${job.packId}${job.recipeId ? `:${job.recipeId}` : ''}` : ''}
            {job?.modelId ? ` · ${t('Model')} ${job.modelId}` : ''}
          </DialogDescription>
        </DialogHeader>

        {job && (
          <div className="min-h-0 flex-1 space-y-3 overflow-y-auto pr-1">
            {job.status === 'succeeded' && job.modelId && onNavigate && (
              <div className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2.5 shadow-hairline">
                <div className="text-xs text-ink">
                  {t('Registered model')}:{' '}
                  <span className="font-mono font-semibold">{job.modelId}</span>
                  {typeof primaryVal === 'number' && primaryLabel && (
                    <span className="ml-3 text-ink-2 tabular-nums">
                      {primaryLabel}: <strong className="text-ink">{formatMetricNumber(primaryVal)}</strong>
                    </span>
                  )}
                </div>
                <div className="flex flex-wrap gap-1.5">
                  <Button
                    size="sm"
                    variant="outline"
                    className="h-7 gap-1 text-[11px]"
                    onClick={() => {
                      onClose()
                      onNavigate('models')
                    }}
                  >
                    <Box className="size-3" /> {t('View Model Library')}
                  </Button>
                  <Button
                    size="sm"
                    className="h-7 gap-1 text-[11px]"
                    onClick={() => {
                      onClose()
                      if (onUseInInference && job.modelId) {
                        onUseInInference(job.modelId)
                      } else {
                        onNavigate('studio')
                      }
                    }}
                  >
                    <GitBranch className="size-3" /> {t('Inference Orchestration')}
                    <ArrowRight className="size-3" />
                  </Button>
                </div>
              </div>
            )}

            <Tabs defaultValue="curves">
              <TabsList className="grid w-full grid-cols-4">
                <TabsTrigger value="curves" className="text-xs">
                  {t('Curves & Metrics')}
                </TabsTrigger>
                <TabsTrigger value="artifacts" className="text-xs">
                  {t('Artifacts & Checkpoints')}
                </TabsTrigger>
                <TabsTrigger value="config" className="text-xs">
                  {t('Config Snapshot')}
                </TabsTrigger>
                <TabsTrigger value="logs" className="text-xs">
                  {t('Logs')}
                </TabsTrigger>
              </TabsList>

              <TabsContent value="curves" className="mt-3 space-y-3">
                <MetricsChart history={history} metricSpecs={metricSpecs} />
                <div className="rounded-control bg-inset p-3 text-xs font-mono whitespace-pre-wrap shadow-hairline">
                  {JSON.stringify(job.metrics ?? {}, null, 2)}
                </div>
              </TabsContent>

              <TabsContent value="artifacts" className="mt-3 space-y-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Checkpoints')} ({checkpoints.length})</Label>
                  {checkpoints.length === 0 ? (
                    <div className="rounded-control bg-inset px-3 py-3 text-[11px] text-muted-foreground shadow-hairline">
                      {t('No checkpoints recorded')}
                    </div>
                  ) : (
                    <div className="space-y-1.5">
                      {checkpoints.map((ckpt, idx) => (
                        <div
                          key={`${ckpt.name}-${idx}`}
                          className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2 text-[11px] shadow-hairline"
                        >
                          <div className="flex items-center gap-2">
                            <span className="font-mono font-medium text-ink">{ckpt.name}</span>
                            {ckpt.isBest && <Badge variant="success" className="text-[9px]">{t('Best')}</Badge>}
                            {typeof ckpt.epoch === 'number' && ckpt.epoch > 0 && (
                              <span className="text-muted-foreground">epoch {ckpt.epoch}</span>
                            )}
                          </div>
                          <span className="font-mono text-muted-foreground tabular-nums">
                            {ckpt.sizeBytes && ckpt.sizeBytes >= 1024
                              ? `${(ckpt.sizeBytes / 1024).toFixed(1)} KB`
                              : `${ckpt.sizeBytes ?? 0} B`}
                          </span>
                        </div>
                      ))}
                    </div>
                  )}
                </div>

                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Job Output Files')} ({artifacts.length})</Label>
                  {artifacts.length === 0 ? (
                    <div className="text-[11px] text-muted-foreground">{t('No artifacts yet')}</div>
                  ) : (
                    <div className="max-h-52 space-y-1 overflow-y-auto rounded-control bg-inset p-2 shadow-hairline">
                      {artifacts.map((artifact) => (
                        <div key={artifact.name} className="flex items-center justify-between gap-2 text-[11px]">
                          <span className="truncate font-mono">{artifact.name}</span>
                          <span className="shrink-0 tabular-nums text-muted-foreground">
                            {artifact.sizeBytes >= 1024
                              ? `${(artifact.sizeBytes / 1024).toFixed(1)} KB`
                              : `${artifact.sizeBytes} B`}
                          </span>
                        </div>
                      ))}
                    </div>
                  )}
                </div>
              </TabsContent>

              <TabsContent value="config" className="mt-3 space-y-3">
                <div className="rounded-control bg-inset p-3 text-xs font-mono whitespace-pre-wrap shadow-hairline">
                  {JSON.stringify(
                    {
                      packId: job.packId || undefined,
                      recipeId: job.recipeId || undefined,
                      algorithmId: job.algorithmId || undefined,
                      datasetId: job.datasetId,
                      datasetVersionId: job.datasetVersionId,
                      exportTargets: job.exportTargets,
                      config: job.config ?? {},
                    },
                    null,
                    2,
                  )}
                </div>
                <div className="space-y-1 text-[11px] text-muted-foreground">
                  <div className="font-mono break-all">{job.outputDir || '-'}</div>
                  <div>
                    {t('Created')} {fmtTime(job.createdAt)} · {t('Started')} {fmtTime(job.startedAt)} ·{' '}
                    {t('Finished')} {fmtTime(job.finishedAt)}
                  </div>
                </div>
              </TabsContent>

              <TabsContent value="logs" className="mt-3">
                <ScrollArea className="h-[280px] rounded-md border bg-zinc-950 p-3">
                  <pre className="text-[11px] font-mono text-zinc-200 whitespace-pre-wrap">
                    {job.logs || t('No logs')}
                  </pre>
                </ScrollArea>
              </TabsContent>
            </Tabs>
          </div>
        )}
      </DialogContent>
    </Dialog>
  )
}
