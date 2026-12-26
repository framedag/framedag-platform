// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { Gauge, Plus, Save } from 'lucide-react'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogHeader,
  DialogTitle,
} from '@/components/ui/dialog'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { fetchDatasetVersions, type PipelineVersionInfo } from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type {
  DatasetInfo,
  DatasetVersionInfo,
  EvaluationInfo,
  PipelineInfo,
} from '@/lib/types'

interface PipelineEvalAndVersionsDialogsProps {
  currentPipe: PipelineInfo | null
  busy: boolean
  versionsOpen: boolean
  onVersionsOpenChange: (open: boolean) => void
  versionNote: string
  onVersionNoteChange: (note: string) => void
  versionsBusy: boolean
  versions: PipelineVersionInfo[]
  onSaveVersion: (note?: string) => Promise<void>
  onRestoreVersion: (ver: PipelineVersionInfo) => void
  evalOpen: boolean
  onEvalOpenChange: (open: boolean) => void
  evalDatasets: DatasetInfo[]
  evalDatasetId: string
  onEvalDatasetIdChange: (id: string) => void
  evalVersions: DatasetVersionInfo[]
  onEvalVersionsChange: (vs: DatasetVersionInfo[]) => void
  evalVersionId: string
  onEvalVersionIdChange: (id: string) => void
  evalBusy: boolean
  evalResult: EvaluationInfo | null
  evalHistory: EvaluationInfo[]
  onRunEvaluation: () => Promise<void>
  onAddFailedSamples: () => Promise<void>
}

export function PipelineEvalAndVersionsDialogs({
  currentPipe,
  busy,
  versionsOpen,
  onVersionsOpenChange,
  versionNote,
  onVersionNoteChange,
  versionsBusy,
  versions,
  onSaveVersion,
  onRestoreVersion,
  evalOpen,
  onEvalOpenChange,
  evalDatasets,
  evalDatasetId,
  onEvalDatasetIdChange,
  evalVersions,
  onEvalVersionsChange,
  evalVersionId,
  onEvalVersionIdChange,
  evalBusy,
  evalResult,
  evalHistory,
  onRunEvaluation,
  onAddFailedSamples,
}: PipelineEvalAndVersionsDialogsProps) {
  const { t } = useI18n()
  const setVersionsOpen = onVersionsOpenChange
  const setVersionNote = onVersionNoteChange
  const handleSave = onSaveVersion
  const handleRestoreVersion = onRestoreVersion
  const setEvalOpen = onEvalOpenChange
  const setEvalDatasetId = onEvalDatasetIdChange
  const setEvalVersions = onEvalVersionsChange
  const setEvalVersionId = onEvalVersionIdChange
  const handleRunEvaluation = onRunEvaluation
  const handleAddFailedSamples = onAddFailedSamples

  return (
    <>
      {/* Pipeline Version History Dialog */}
      <Dialog open={versionsOpen} onOpenChange={setVersionsOpen}>
        <DialogContent className="max-w-2xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('Pipeline Version History')} · {currentPipe?.name}</DialogTitle>
            <DialogDescription>
              {t('Each saved pipeline is an immutable version. Deployments pin a saved version; restoring loads it into the canvas and requires saving a new version.')}
            </DialogDescription>
          </DialogHeader>
          <div className="flex flex-wrap items-end gap-2">
            <div className="min-w-[200px] flex-1 space-y-1.5">
              <Label className="text-xs">{t('Version Note')}</Label>
              <Input
                value={versionNote}
                onChange={(e) => setVersionNote(e.target.value)}
                placeholder={t('e.g. adjust threshold and model binding')}
                className="h-8 text-xs"
              />
            </div>
            <Button size="sm" disabled={busy} onClick={() => void handleSave(versionNote.trim() || undefined)}>
              <Save className="size-3.5" /> {t('Save New Version')}
            </Button>
          </div>
          <div className="space-y-2">
            {versionsBusy ? (
              <div className="py-6 text-center text-xs text-muted-foreground">{t('Loading...')}</div>
            ) : (
              versions.map((ver) => (
                <div
                  key={ver.id}
                  className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2.5 shadow-hairline"
                >
                  <div className="min-w-0">
                    <div className="flex flex-wrap items-center gap-1.5 text-xs">
                      <Badge variant="outline" className="font-mono">v{ver.version}</Badge>
                      <span className="truncate font-medium">{ver.note || t('No note')}</span>
                    </div>
                    <div className="mt-0.5 font-mono text-[10px] text-ink-3">
                      {ver.id} · {new Date(ver.createdAt).toLocaleString()}
                    </div>
                  </div>
                  <Button
                    size="sm"
                    variant="outline"
                    className="h-7 text-[11px]"
                    onClick={() => handleRestoreVersion(ver)}
                  >
                    {t('Load into Canvas')}
                  </Button>
                </div>
              ))
            )}
            {!versionsBusy && versions.length === 0 && (
              <div className="py-6 text-center text-xs text-muted-foreground">
                {t('No saved versions yet')}
              </div>
            )}
          </div>
        </DialogContent>
      </Dialog>

      {/* Dataset Replay Evaluation Dialog */}
      <Dialog open={evalOpen} onOpenChange={setEvalOpen}>
        <DialogContent className="max-w-3xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('Dataset Replay Evaluation')} · {currentPipe?.name}</DialogTitle>
            <DialogDescription>
              {t('Replay the latest saved pipeline version on a frozen dataset version and compare predictions with ground-truth labels. Save the pipeline before evaluating.')}
            </DialogDescription>
          </DialogHeader>
          <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Dataset')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={evalDatasetId}
                onChange={(e) => {
                  const next = e.target.value
                  setEvalDatasetId(next)
                  void fetchDatasetVersions(next).then((vs) => {
                    setEvalVersions(vs)
                    const frozen = vs.filter((v) => v.status === 'frozen')
                    setEvalVersionId(frozen[0]?.id ?? '')
                  }).catch(() => {
                    setEvalVersions([])
                    setEvalVersionId('')
                  })
                }}
              >
                <option value="">{t('Select a dataset...')}</option>
                {evalDatasets.map((ds) => (
                  <option key={ds.id} value={ds.id}>{ds.name}</option>
                ))}
              </select>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Dataset Version')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={evalVersionId}
                onChange={(e) => setEvalVersionId(e.target.value)}
              >
                <option value="">{t('Select a frozen version...')}</option>
                {evalVersions
                  .filter((v) => v.status === 'frozen')
                  .map((v) => (
                    <option key={v.id} value={v.id}>
                      v{v.version} · {v.sampleCount} {t('samples')}
                    </option>
                  ))}
              </select>
            </div>
          </div>
          <div className="flex items-center justify-between gap-2">
            <span className="text-[10.5px] text-muted-foreground">
              {t('Requires an online Worker with the pipeline plugins loaded.')}
            </span>
            <Button
              size="sm"
              disabled={evalBusy || !evalDatasetId || !evalVersionId}
              onClick={() => void handleRunEvaluation()}
            >
              <Gauge className="size-3.5" />
              {evalBusy ? t('Evaluating...') : t('Run Evaluation')}
            </Button>
          </div>
          {evalResult && (
            <div className="space-y-3 rounded-control bg-inset p-3 shadow-hairline">
              <div className="flex flex-wrap items-center justify-between gap-2 text-xs">
                <div className="flex flex-wrap items-center gap-1.5">
                  <Badge
                    variant={
                      evalResult.status === 'succeeded'
                        ? 'success'
                        : evalResult.status === 'failed'
                          ? 'destructive'
                          : 'secondary'
                    }
                  >
                    {t(evalResult.status)}
                  </Badge>
                  <span className="font-mono text-[10px] text-ink-3">{evalResult.id}</span>
                </div>
                <span className="text-[10.5px] text-muted-foreground">
                  {evalResult.progress
                    ? `${evalResult.progress.processed ?? 0}/${evalResult.progress.total ?? 0}`
                    : ''}
                </span>
              </div>
              {evalResult.error && (
                <p className="text-xs text-destructive">{evalResult.error}</p>
              )}
              {evalResult.status === 'succeeded' && (
                <>
                  <div className="grid grid-cols-2 gap-2 sm:grid-cols-4">
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Accuracy')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {(Number(evalResult.metrics?.accuracy ?? 0) * 100).toFixed(1)}%
                      </div>
                    </div>
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Correct / Total')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {String(evalResult.metrics?.correct ?? 0)} / {String(evalResult.metrics?.processed ?? evalResult.metrics?.total ?? 0)}
                      </div>
                    </div>
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Errors')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {String(evalResult.metrics?.errors ?? 0)}
                      </div>
                    </div>
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Avg Latency')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {Number(evalResult.metrics?.avgDurationMs ?? 0).toFixed(1)} ms
                      </div>
                    </div>
                  </div>
                  {evalResult.perClass && Object.keys(evalResult.perClass).length > 0 && (
                    <div className="overflow-x-auto rounded-control bg-surface shadow-hairline">
                      <table className="w-full text-xs">
                        <thead>
                          <tr className="border-b border-line text-left text-[10px] text-ink-3">
                            <th className="px-2 py-1.5">{t('Label')}</th>
                            <th className="px-2 py-1.5">Precision</th>
                            <th className="px-2 py-1.5">Recall</th>
                            <th className="px-2 py-1.5">F1</th>
                            <th className="px-2 py-1.5">Support</th>
                          </tr>
                        </thead>
                        <tbody>
                          {Object.entries(evalResult.perClass).map(([label, m]) => (
                            <tr key={label} className="border-b border-line/60 last:border-0">
                              <td className="px-2 py-1.5 font-mono">{label}</td>
                              <td className="px-2 py-1.5 tabular-nums">{((m.precision ?? 0) * 100).toFixed(1)}%</td>
                              <td className="px-2 py-1.5 tabular-nums">{((m.recall ?? 0) * 100).toFixed(1)}%</td>
                              <td className="px-2 py-1.5 tabular-nums">{((m.f1 ?? 0) * 100).toFixed(1)}%</td>
                              <td className="px-2 py-1.5 tabular-nums">{m.support ?? 0}</td>
                            </tr>
                          ))}
                        </tbody>
                      </table>
                    </div>
                  )}
                  {evalResult.samples && evalResult.samples.length > 0 && (
                    <div className="space-y-1.5">
                      <div className="flex flex-wrap items-center justify-between gap-2 text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                        <span>
                          {t('Failed Samples')} (
                          {evalResult.samples.filter((s) => !s.correct).length})
                        </span>
                        {evalResult.samples.some((s) => !s.correct) && (
                          <Button
                            size="sm"
                            variant="outline"
                            className="h-6 px-2 text-[10px] normal-case"
                            disabled={evalBusy}
                            onClick={() => void handleAddFailedSamples()}
                          >
                            <Plus className="size-3" /> {t('Add Failed Samples to Dataset Draft')}
                          </Button>
                        )}
                      </div>
                      <div className="max-h-48 space-y-1 overflow-y-auto">
                        {evalResult.samples
                          .filter((s) => !s.correct)
                          .slice(0, 50)
                          .map((s, idx) => (
                            <div
                              key={`${String(s.sampleId ?? idx)}-${idx}`}
                              className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-surface px-2.5 py-1.5 text-[11px] shadow-hairline"
                            >
                              <span className="font-mono text-ink-3">{String(s.sampleId ?? '')}</span>
                              <span>
                                {t('Ground Truth')}: <b>{String(s.label ?? '')}</b> · {t('Prediction')}:{' '}
                                <b>{String(s.prediction ?? '—')}</b>
                                {s.error ? ` · ${String(s.error)}` : ''}
                              </span>
                            </div>
                          ))}
                      </div>
                    </div>
                  )}
                  {evalHistory.length > 0 && (
                    <p className="text-[10px] text-muted-foreground">
                      {t('Evaluation history')}: {evalHistory.map((h) => `${h.id} (${t(h.status)})`).join(' · ')}
                    </p>
                  )}
                </>
              )}
            </div>
          )}
        </DialogContent>
      </Dialog>
    </>
  )
}
