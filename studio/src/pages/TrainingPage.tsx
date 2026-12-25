// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useMemo, useState } from 'react'
import { Ban, Database, History, Play, Plus, RefreshCw, Snowflake, Trash2 } from 'lucide-react'
import { toast } from 'sonner'
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { Badge, type BadgeProps } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogFooter,
  DialogHeader,
  DialogTitle,
} from '@/components/ui/dialog'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { ScrollArea } from '@/components/ui/scroll-area'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import {
  cancelTrainingJob,
  createDataset,
  createDatasetVersion,
  createTrainingJob,
  deleteDataset,
  fetchDatasetVersions,
  fetchDatasets,
  fetchTrainingArtifacts,
  fetchTrainingJobs,
  freezeDatasetVersion,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type { DatasetInfo, DatasetVersionInfo, TrainingJobInfo } from '@/lib/types'

function jobBadgeVariant(status: string): NonNullable<BadgeProps['variant']> {
  if (status === 'succeeded') return 'success'
  if (status === 'failed') return 'destructive'
  if (status === 'running') return 'info'
  if (status === 'queued') return 'warning'
  return 'outline'
}

export function TrainingPage() {
  const { t, formatDateTime } = useI18n()
  const fmtTime = (ms?: number) => (ms ? formatDateTime(ms) : '-')
  const [datasets, setDatasets] = useState<DatasetInfo[]>([])
  const [jobs, setJobs] = useState<TrainingJobInfo[]>([])
  const [loading, setLoading] = useState(false)
  const [datasetOpen, setDatasetOpen] = useState(false)
  const [dsName, setDsName] = useState('')
  const [dsDescription, setDsDescription] = useState('')
  const [dsLabels, setDsLabels] = useState('ok,ng')
  const [files, setFiles] = useState<Array<{ file: File; label: string }>>([])
  const [selectedDatasetId, setSelectedDatasetId] = useState('')
  const [datasetVersions, setDatasetVersions] = useState<DatasetVersionInfo[]>([])
  const [selectedVersionId, setSelectedVersionId] = useState('')
  const [versionsOpen, setVersionsOpen] = useState(false)
  const [versionsDataset, setVersionsDataset] = useState<DatasetInfo | null>(null)
  const [versionsBusy, setVersionsBusy] = useState(false)
  const [modelName, setModelName] = useState('trained-classifier')
  const [experimentId, setExperimentId] = useState('')
  const [epochs, setEpochs] = useState(8)
  const [batchSize, setBatchSize] = useState(8)
  const [inputSize, setInputSize] = useState(32)
  const [learningRate, setLearningRate] = useState(0.003)
  const [valRatio, setValRatio] = useState(0.25)
  const [seed, setSeed] = useState(42)
  const [device, setDevice] = useState('auto')
  const [submitting, setSubmitting] = useState(false)
  const [detailJob, setDetailJob] = useState<TrainingJobInfo | null>(null)
  const [detailArtifacts, setDetailArtifacts] = useState<Array<{ name: string; sizeBytes: number }>>([])

  const labels = useMemo(
    () => dsLabels.split(',').map((s) => s.trim()).filter(Boolean),
    [dsLabels],
  )

  const load = useCallback(async () => {
    setLoading(true)
    try {
      const [ds, js] = await Promise.all([fetchDatasets(), fetchTrainingJobs()])
      setDatasets(ds)
      setJobs(js)
      setSelectedDatasetId((current) =>
        current && ds.some((d) => d.id === current) ? current : (ds[0]?.id ?? ''),
      )
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load training data'))
    } finally {
      setLoading(false)
    }
  }, [t])

  const loadVersions = useCallback(async (datasetId: string) => {
    if (!datasetId) {
      setDatasetVersions([])
      setSelectedVersionId('')
      return []
    }
    try {
      const versions = await fetchDatasetVersions(datasetId)
      setDatasetVersions(versions)
      const frozen = versions.filter((v) => v.status === 'frozen')
      setSelectedVersionId((current) =>
        current && versions.some((v) => v.id === current && v.status === 'frozen')
          ? current
          : (frozen[0]?.id ?? ''),
      )
      return versions
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load dataset versions'))
      return []
    }
  }, [t])

  useEffect(() => {
    void load()
  }, [load])

  useEffect(() => {
    void loadVersions(selectedDatasetId)
  }, [selectedDatasetId, loadVersions])

  useEffect(() => {
    const timer = window.setInterval(() => {
      void fetchTrainingJobs()
        .then((js) => {
          setJobs(js)
          setDetailJob((cur) => (cur ? js.find((j) => j.id === cur.id) ?? cur : null))
        })
        .catch(() => {})
    }, 2000)
    return () => window.clearInterval(timer)
  }, [])

  const openDatasetDialog = () => {
    setDsName('')
    setDsDescription('')
    setDsLabels('ok,ng')
    setFiles([])
    setDatasetOpen(true)
  }

  const handleDatasetSubmit = async () => {
    if (!dsName.trim()) {
      toast.error(t('Please enter a dataset name'))
      return
    }
    if (labels.length < 2) {
      toast.error(t('At least two labels are required'))
      return
    }
    if (files.length < 2) {
      toast.error(t('Select at least 2 images'))
      return
    }
    setSubmitting(true)
    try {
      const samples = await Promise.all(
        files.map(
          (item) =>
            new Promise<{ label: string; imageBase64: string }>((resolve, reject) => {
              const reader = new FileReader()
              reader.onload = () => {
                const raw = String(reader.result ?? '')
                resolve({
                  label: item.label || labels[0],
                  imageBase64: raw.includes(',') ? raw.split(',')[1] : raw,
                })
              }
              reader.onerror = () => reject(new Error(t('Failed to read image')))
              reader.readAsDataURL(item.file)
            }),
        ),
      )
      await createDataset({
        name: dsName.trim(),
        description: dsDescription.trim(),
        labels,
        samples,
      })
      toast.success(t('Dataset created ({count} samples)', { count: samples.length }))
      setDatasetOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to create dataset'))
    } finally {
      setSubmitting(false)
    }
  }

  const handleDatasetDelete = async (ds: DatasetInfo) => {
    try {
      await deleteDataset(ds.id)
      toast.success(t('Deleted dataset {name}', { name: ds.name }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    }
  }

  const handleCreateJob = async () => {
    if (!selectedDatasetId) {
      toast.error(t('Select a dataset first'))
      return
    }
    if (!selectedVersionId) {
      toast.error(t('Select a frozen dataset version first'))
      return
    }
    setSubmitting(true)
    try {
      const job = await createTrainingJob({
        name: t('{name} training', { name: modelName || 'classifier' }),
        datasetId: selectedDatasetId,
        datasetVersionId: selectedVersionId,
        experimentId: experimentId.trim() || undefined,
        modelName: modelName.trim() || 'trained-classifier',
        config: {
          architecture: 'small_cnn_classifier',
          inputSize,
          epochs,
          batchSize,
          learningRate,
          valRatio,
          seed,
          device,
          modelName: modelName.trim() || 'trained-classifier',
        },
      })
      toast.success(t('Training job submitted: {id}', { id: job.id }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to submit training job'))
    } finally {
      setSubmitting(false)
    }
  }

  const openVersionsDialog = async (ds: DatasetInfo) => {
    setVersionsDataset(ds)
    setVersionsOpen(true)
    setVersionsBusy(true)
    try {
      await loadVersions(ds.id)
    } finally {
      setVersionsBusy(false)
    }
  }

  const handleCreateDraftVersion = async () => {
    if (!versionsDataset) return
    setVersionsBusy(true)
    try {
      const versions = await loadVersions(versionsDataset.id)
      const latest = versions[0]
      await createDatasetVersion(versionsDataset.id, {
        copyFromVersionId: latest?.id,
        note: latest ? t('Copy from v{version}', { version: latest.version }) : t('New draft'),
        source: latest ? 'copy' : 'upload',
      })
      toast.success(t('Draft dataset version created'))
      await loadVersions(versionsDataset.id)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Create dataset version failed'))
    } finally {
      setVersionsBusy(false)
    }
  }

  const handleFreezeVersion = async (ver: DatasetVersionInfo) => {
    setVersionsBusy(true)
    try {
      await freezeDatasetVersion(ver.datasetId, ver.id)
      toast.success(t('Frozen dataset v{version}', { version: ver.version }))
      await loadVersions(ver.datasetId)
      setSelectedVersionId(ver.id)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Freeze failed'))
    } finally {
      setVersionsBusy(false)
    }
  }

  const openJobDetail = async (job: TrainingJobInfo) => {
    setDetailJob(job)
    setDetailArtifacts([])
    try {
      const res = await fetchTrainingArtifacts(job.id)
      setDetailArtifacts(res.artifacts)
    } catch {
      // artifacts endpoint is best-effort when job output directory is absent
    }
  }

  const handleCancelJob = async (job: TrainingJobInfo) => {
    try {
      await cancelTrainingJob(job.id)
      toast.success(t('Training job cancellation requested'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Cancel failed'))
    }
  }

  return (
    <div className="space-y-6">
      <PageHeader
        title={t('Model Training')}
        description={t('From dataset to registered model: prepare data, train models and publish them to the Model Library')}
        actions={
          <>
            <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
              <RefreshCw className={`size-3.5 ${loading ? 'animate-spin' : ''}`} /> {t('Refresh')}
            </Button>
            <Button size="sm" onClick={openDatasetDialog}>
              <Plus className="size-3.5" /> {t('New Dataset')}
            </Button>
          </>
        }
      />

      <div className="grid grid-cols-1 items-start gap-4 xl:grid-cols-12">
        <Card className="xl:col-span-5">
          <CardHeader className="pb-3">
            <CardTitle className="text-base flex items-center gap-2">
              <Database className="h-4 w-4" /> {t('Datasets')} ({datasets.length})
            </CardTitle>
            <CardDescription>{t('Image classification datasets (image + label) are supported')}</CardDescription>
          </CardHeader>
          <CardContent className="p-0">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{t('Name')}</TableHead>
                  <TableHead>{t('Labels')}</TableHead>
                  <TableHead>{t('Samples')}</TableHead>
                  <TableHead className="w-[96px]" />
                </TableRow>
              </TableHeader>
              <TableBody>
                {datasets.map((ds) => (
                  <TableRow
                    key={ds.id}
                    className={selectedDatasetId === ds.id ? 'cursor-pointer bg-hover/70' : 'cursor-pointer'}
                    onClick={() => setSelectedDatasetId(ds.id)}
                  >
                    <TableCell>
                      <div className="text-xs font-medium text-ink">{ds.name}</div>
                      <div className="font-mono text-[10px] text-ink-3">
                        {ds.id} · {t('{count} versions', { count: ds.versionCount ?? 0 })}
                      </div>
                    </TableCell>
                    <TableCell className="text-xs text-ink-2">{(ds.labels ?? []).join(', ')}</TableCell>
                    <TableCell className="text-left text-xs tabular-nums">{ds.sampleCount ?? 0}</TableCell>
                    <TableCell>
                      <div className="flex items-center gap-0.5">
                        <Button
                          variant="ghost"
                          size="icon-sm"
                          className="size-7"
                          title={t('Dataset Versions')}
                          onClick={(e) => {
                            e.stopPropagation()
                            void openVersionsDialog(ds)
                          }}
                        >
                          <History className="h-3.5 w-3.5" />
                        </Button>
                        <Button
                          variant="ghost"
                          size="icon-sm"
                          className="size-7 text-destructive"
                          onClick={(e) => {
                            e.stopPropagation()
                            void handleDatasetDelete(ds)
                          }}
                        >
                          <Trash2 className="h-3.5 w-3.5" />
                        </Button>
                      </div>
                    </TableCell>
                  </TableRow>
                ))}
                {datasets.length === 0 && (
                  <TableRow>
                    <TableCell colSpan={4} className="py-4">
                      <EmptyState
                        compact
                        icon={<Database />}
                        title={t('No datasets yet. Create one first.')}
                        action={
                          <Button size="sm" variant="outline" onClick={openDatasetDialog}>
                            <Plus className="size-3.5" /> {t('New Dataset')}
                          </Button>
                        }
                      />
                    </TableCell>
                  </TableRow>
                )}
              </TableBody>
            </Table>
          </CardContent>
        </Card>

        <Card className="xl:col-span-7">
          <CardHeader className="pb-3">
            <CardTitle className="text-base flex items-center gap-2">
              <Play className="h-4 w-4" /> {t('New Classification Training Job')}
            </CardTitle>
            <CardDescription>
              {t('The trained model is automatically registered in the Model Library and can be used by inference nodes in Inference Orchestration')}
            </CardDescription>
          </CardHeader>
          <CardContent className="space-y-4">
            <div className="grid grid-cols-2 gap-3 md:grid-cols-4">
              <div className="col-span-2 space-y-1.5">
                <Label className="text-xs">{t('Dataset')}</Label>
                <select
                  className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                  value={selectedDatasetId}
                  onChange={(e) => setSelectedDatasetId(e.target.value)}
                >
                  <option value="">{t('Select a dataset...')}</option>
                  {datasets.map((ds) => (
                    <option key={ds.id} value={ds.id}>
                      {ds.name} ({ds.sampleCount ?? 0})
                    </option>
                  ))}
                </select>
              </div>
              <div className="col-span-2 space-y-1.5">
                <Label className="text-xs">{t('Dataset Version')}</Label>
                <select
                  className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                  value={selectedVersionId}
                  onChange={(e) => setSelectedVersionId(e.target.value)}
                >
                  <option value="">{t('Select a frozen version...')}</option>
                  {datasetVersions
                    .filter((v) => v.status === 'frozen')
                    .map((v) => (
                      <option key={v.id} value={v.id}>
                        v{v.version} · {v.sampleCount} {t('samples')} · {t(v.source)}
                      </option>
                    ))}
                </select>
                {datasetVersions.some((v) => v.status === 'draft') && (
                  <p className="text-[10.5px] text-amber-600 dark:text-amber-400">
                    {t('Draft versions must be frozen in Dataset Versions before training')}
                  </p>
                )}
              </div>
              <div className="col-span-2 space-y-1.5">
                <Label className="text-xs">{t('Model Name')}</Label>
                <Input value={modelName} onChange={(e) => setModelName(e.target.value)} className="h-8 text-xs" />
              </div>
              <div className="col-span-2 space-y-1.5">
                <Label className="text-xs">{t('Experiment Group')}</Label>
                <Input
                  value={experimentId}
                  onChange={(e) => setExperimentId(e.target.value)}
                  placeholder={t('e.g. defect-classifier-v1')}
                  className="h-8 text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Epochs')}</Label>
                <Input type="number" value={epochs} onChange={(e) => setEpochs(Number(e.target.value) || 1)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Batch Size')}</Label>
                <Input type="number" value={batchSize} onChange={(e) => setBatchSize(Number(e.target.value) || 1)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Input Size')}</Label>
                <Input type="number" value={inputSize} onChange={(e) => setInputSize(Number(e.target.value) || 8)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Learning Rate')}</Label>
                <Input type="number" step="any" value={learningRate} onChange={(e) => setLearningRate(Number(e.target.value) || 0.001)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Validation Split')}</Label>
                <Input type="number" step="0.05" min="0" max="0.8" value={valRatio} onChange={(e) => setValRatio(Number(e.target.value))} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Random Seed')}</Label>
                <Input type="number" value={seed} onChange={(e) => setSeed(Number(e.target.value) || 0)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Training Device')}</Label>
                <select
                  className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                  value={device}
                  onChange={(e) => setDevice(e.target.value)}
                >
                  <option value="auto">{t('auto (prefer GPU)')}</option>
                  <option value="cuda">{t('CUDA GPU')}</option>
                  <option value="cpu">{t('CPU')}</option>
                </select>
              </div>
            </div>
            <div className="flex justify-end">
              <Button
                size="sm"
                onClick={() => void handleCreateJob()}
                disabled={submitting || !selectedDatasetId || !selectedVersionId}
              >
                <Play className="size-3.5" /> {t('Submit Training Job')}
              </Button>
            </div>
            <div className="rounded-control bg-inset px-3 py-2.5 text-[11px] leading-relaxed text-ink-2 shadow-hairline">
              {t('Default training workflow: dataset.version → dataset.split → model.classifier / train.cross_entropy / train.adamw → train.fit → train.evaluate → model.register')}
            </div>
          </CardContent>
        </Card>
      </div>

      <Card>
        <CardHeader className="pb-3">
          <CardTitle className="text-base">{t('Training Jobs')} ({jobs.length})</CardTitle>
          <CardDescription>{t('Executed by the configured external trainer backend with auto-refreshed progress')}</CardDescription>
        </CardHeader>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{t('Job')}</TableHead>
                <TableHead>{t('Status')}</TableHead>
                <TableHead>{t('Progress')}</TableHead>
                <TableHead>{t('Metrics')}</TableHead>
                <TableHead>{t('Model')}</TableHead>
                <TableHead className="w-[100px]" />
              </TableRow>
            </TableHeader>
            <TableBody>
              {jobs.map((job) => {
                const p = job.progress ?? {}
                const m = job.metrics ?? {}
                return (
                  <TableRow key={job.id} className="cursor-pointer" onClick={() => void openJobDetail(job)}>
                    <TableCell>
                      <div className="text-xs font-medium text-ink">{job.name}</div>
                      <div className="font-mono text-[10px] text-ink-3">{job.id}</div>
                      {job.experimentId && (
                        <Badge variant="secondary" className="mt-1 text-[9px]">
                          {job.experimentId}
                        </Badge>
                      )}
                      {job.datasetVersionId && (
                        <Badge variant="outline" className="mt-1 ml-1 font-mono text-[9px]">
                          {job.datasetVersionId}
                        </Badge>
                      )}
                      {job.error && <div className="mt-0.5 text-[10px] text-red">{job.error}</div>}
                    </TableCell>
                    <TableCell>
                      <Badge variant={jobBadgeVariant(job.status)} className="text-[10px]">
                        {t(job.status)}
                      </Badge>
                    </TableCell>
                    <TableCell className="text-xs tabular-nums">
                      {p.epoch ?? 0}/{p.totalEpochs ?? '-'}
                      {typeof p.trainLoss === 'number' && (
                        <div className="text-[10px] text-muted-foreground">
                          {t('loss')} {p.trainLoss.toFixed(4)}
                        </div>
                      )}
                    </TableCell>
                    <TableCell className="text-xs tabular-nums">
                      {typeof m.valAccuracy === 'number' ? (
                        <span>{t('val acc')} {(m.valAccuracy * 100).toFixed(1)}%</span>
                      ) : (
                        '-'
                      )}
                    </TableCell>
                    <TableCell className="font-mono text-[10px]">{job.modelId || '-'}</TableCell>
                    <TableCell>
                      {(job.status === 'queued' || job.status === 'running') && (
                        <Button
                          variant="outline"
                          size="sm"
                          className="h-7 text-[11px]"
                          onClick={(e) => {
                            e.stopPropagation()
                            void handleCancelJob(job)
                          }}
                        >
                          <Ban className="h-3 w-3 mr-1" /> {t('Cancel')}
                        </Button>
                      )}
                    </TableCell>
                  </TableRow>
                )
              })}
              {jobs.length === 0 && (
                <TableRow>
                  <TableCell colSpan={6} className="py-4">
                    <EmptyState
                      compact
                      icon={<Play />}
                      title={t('No training jobs')}
                      description={t('Submit a classification job to train and register a model.')}
                    />
                  </TableCell>
                </TableRow>
              )}
            </TableBody>
          </Table>
        </CardContent>
      </Card>

      <Dialog open={versionsOpen} onOpenChange={setVersionsOpen}>
        <DialogContent className="max-w-2xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>
              {t('Dataset Versions')} · {versionsDataset?.name}
            </DialogTitle>
            <DialogDescription>
              {t('Draft versions can collect hard examples and samples; freeze a version before using it for training.')}
            </DialogDescription>
          </DialogHeader>
          <div className="flex items-center justify-between gap-2">
            <span className="text-xs text-muted-foreground">
              {t('{count} versions', { count: datasetVersions.length })}
            </span>
            <Button
              size="sm"
              variant="outline"
              disabled={versionsBusy}
              onClick={() => void handleCreateDraftVersion()}
            >
              <Plus className="size-3.5" /> {t('New Draft Version')}
            </Button>
          </div>
          <div className="space-y-2">
            {datasetVersions.map((ver) => (
              <div
                key={ver.id}
                className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2.5 shadow-hairline"
              >
                <div className="min-w-0">
                  <div className="flex flex-wrap items-center gap-1.5 text-xs">
                    <span className="font-medium">v{ver.version}</span>
                    {ver.status === 'frozen' ? (
                      <Badge variant="success">{t('Frozen')}</Badge>
                    ) : (
                      <Badge variant="warning">{t('Draft')}</Badge>
                    )}
                    <span className="text-muted-foreground">
                      {ver.sampleCount} {t('samples')} · {(ver.labels ?? []).join(', ')}
                    </span>
                  </div>
                  <div className="mt-0.5 truncate font-mono text-[10px] text-ink-3">
                    {ver.id}
                    {ver.note ? ` · ${ver.note}` : ''}
                    {ver.manifestSha256 ? ` · ${ver.manifestSha256.slice(0, 12)}` : ''}
                  </div>
                </div>
                {ver.status === 'draft' && (
                  <Button
                    size="sm"
                    variant="outline"
                    className="h-7 text-[11px]"
                    disabled={versionsBusy}
                    onClick={() => void handleFreezeVersion(ver)}
                  >
                    <Snowflake className="size-3.5" /> {t('Freeze Version')}
                  </Button>
                )}
              </div>
            ))}
            {datasetVersions.length === 0 && (
              <div className="py-6 text-center text-xs text-muted-foreground">
                {t('No dataset versions yet')}
              </div>
            )}
          </div>
        </DialogContent>
      </Dialog>

      <Dialog open={datasetOpen} onOpenChange={setDatasetOpen}>
        <DialogContent className="max-w-2xl">
          <DialogHeader>
            <DialogTitle>{t('New Classification Dataset')}</DialogTitle>
            <DialogDescription>{t('Upload images and assign a label to each image')}</DialogDescription>
          </DialogHeader>
          <div className="space-y-3">
            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Dataset Name')}</Label>
                <Input value={dsName} onChange={(e) => setDsName(e.target.value)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Labels (comma-separated)')}</Label>
                <Input value={dsLabels} onChange={(e) => setDsLabels(e.target.value)} className="h-8 text-xs" />
              </div>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Description')}</Label>
              <Input value={dsDescription} onChange={(e) => setDsDescription(e.target.value)} className="h-8 text-xs" />
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Select Image Files')}</Label>
              <input
                type="file"
                accept="image/*"
                multiple
                className="block w-full cursor-pointer text-xs text-ink-2 file:mr-3 file:cursor-pointer file:rounded-control file:border-0 file:bg-secondary file:px-2.5 file:py-1.5 file:text-xs file:font-medium file:text-ink file:shadow-btn hover:file:bg-hover"
                onChange={(e) => {
                  const fs = Array.from(e.target.files ?? [])
                  setFiles(fs.map((f) => ({ file: f, label: labels[0] ?? '' })))
                }}
              />
            </div>
            <ScrollArea className="h-[220px] rounded-md border p-2">
              <div className="space-y-1.5">
                {files.map((item, idx) => (
                  <div key={`${item.file.name}-${idx}`} className="flex items-center justify-between gap-2 text-xs">
                    <span className="truncate font-mono text-[11px]">{item.file.name}</span>
                    <select
                      className="h-7 rounded-chip border border-line-strong/70 bg-surface px-1.5 text-[11px] text-ink outline-none focus:border-brand"
                      value={item.label}
                      onChange={(e) => {
                        const next = [...files]
                        next[idx] = { ...item, label: e.target.value }
                        setFiles(next)
                      }}
                    >
                      {labels.map((l) => (
                        <option key={l} value={l}>
                          {l}
                        </option>
                      ))}
                    </select>
                  </div>
                ))}
                {files.length === 0 && (
                  <div className="text-[11px] text-muted-foreground py-8 text-center">{t('No images selected')}</div>
                )}
              </div>
            </ScrollArea>
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setDatasetOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button onClick={() => void handleDatasetSubmit()} disabled={submitting}>
              {submitting ? t('Creating...') : t('Create Dataset')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      <Dialog open={detailJob !== null} onOpenChange={(open) => !open && setDetailJob(null)}>
        <DialogContent className="max-w-3xl">
          <DialogHeader>
            <DialogTitle>{t('Training Job Details')} · {detailJob?.name}</DialogTitle>
            <DialogDescription>
              {detailJob?.id} · {detailJob?.status ? t(detailJob.status) : ''}
              {detailJob?.modelId ? ` · ${t('Model')} ${detailJob.modelId}` : ''}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-3">
            <div className="rounded-md border bg-muted/30 p-3 text-xs font-mono whitespace-pre-wrap">
              {JSON.stringify(detailJob?.metrics ?? {}, null, 2)}
            </div>
            <div className="space-y-1">
              <Label className="text-xs">{t('Artifacts')}</Label>
              {detailArtifacts.length === 0 ? (
                <div className="text-[11px] text-muted-foreground">{t('No artifacts yet')}</div>
              ) : (
                <div className="max-h-40 space-y-1 overflow-y-auto rounded-control bg-inset p-2 shadow-hairline">
                  {detailArtifacts.map((artifact) => (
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
            <div className="space-y-1">
              <Label className="text-xs">{t('Logs')}</Label>
              <ScrollArea className="h-[220px] rounded-md border bg-zinc-950 p-3">
                <pre className="text-[11px] font-mono text-zinc-200 whitespace-pre-wrap">
                  {detailJob?.logs || t('No logs')}
                </pre>
              </ScrollArea>
            </div>
            <div className="space-y-1">
              <Label className="text-xs">{t('Output Directory')}</Label>
              <div className="font-mono text-[11px] text-muted-foreground break-all">
                {detailJob?.outputDir || '-'}
              </div>
              <div className="text-[11px] text-muted-foreground">
                {t('Created')} {fmtTime(detailJob?.createdAt)} · {t('Started')} {fmtTime(detailJob?.startedAt)} · {t('Finished')}{' '}
                {fmtTime(detailJob?.finishedAt)}
              </div>
            </div>
          </div>
        </DialogContent>
      </Dialog>
    </div>
  )
}
