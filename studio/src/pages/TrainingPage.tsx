// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useMemo, useState } from 'react'
import { Ban, Code2, Database, History, Play, Plus, RefreshCw, Snowflake, Trash2 } from 'lucide-react'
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
  fetchTrainingAlgorithms,
  fetchTrainingArtifacts,
  fetchTrainingJobs,
  freezeDatasetVersion,
  saveTrainingAlgorithm,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type {
  DatasetInfo,
  DatasetVersionInfo,
  TrainingAlgorithmInfo,
  TrainingJobInfo,
} from '@/lib/types'

const DEFAULT_ALGORITHM_SCHEMA = JSON.stringify(
  [
    { key: 'input_size', label: '输入尺寸', type: 'int', default: 16, min: 4, max: 128 },
    { key: 'val_ratio', label: '验证集比例', type: 'float', default: 0.25, min: 0, max: 0.8, step: 0.05 },
    { key: 'seed', label: '随机种子', type: 'int', default: 42, min: 0, max: 2147483647 },
    { key: 'device', label: '训练设备', type: 'select', default: 'cpu', options: ['auto', 'cpu', 'cuda'] },
  ],
  null,
  2,
)

const DEFAULT_ALGORITHM_SOURCE = `import numpy as np
from PIL import Image


def _load_vec(path, size):
    img = Image.open(path).convert("RGB").resize((size, size))
    return (np.asarray(img, dtype=np.float32) / 255.0).reshape(-1)


def train(dataset, config, ctx):
    labels = list(dataset.get("labels", []))
    samples = list(dataset.get("samples", []))
    size = int(config.get("input_size", 16))
    seed = int(config.get("seed", 42))
    val_ratio = float(config.get("val_ratio", 0.25))

    xs, ys = [], []
    for sample in samples:
        label = sample.get("label", "")
        if label not in labels:
            continue
        path = sample.get("imagePath") or sample.get("image_path", "")
        try:
            vec = _load_vec(path, size)
        except Exception as exc:
            ctx.log(f"skip unreadable sample: {exc}")
            continue
        xs.append(vec)
        ys.append(labels.index(label))
    if not xs:
        raise ValueError("no readable samples")

    x = np.stack(xs).astype(np.float32)
    y = np.asarray(ys, dtype=np.int64)
    rng = np.random.default_rng(seed)
    order = rng.permutation(len(y))
    n_val = min(len(y) - 1, max(0, int(round(len(y) * val_ratio))))
    val_idx, train_idx = order[:n_val], order[n_val:]
    if len(train_idx) == 0:
        train_idx = order

    centroids = np.stack([
        x[train_idx][y[train_idx] == i].mean(axis=0)
        if np.any(y[train_idx] == i) else np.zeros(x.shape[1], dtype=np.float32)
        for i in range(len(labels))
    ]).astype(np.float32)

    def accuracy(indices):
        if len(indices) == 0:
            return 1.0
        dist = ((x[indices][:, None, :] - centroids[None, :, :]) ** 2).sum(axis=-1)
        return float((dist.argmin(axis=1) == y[indices]).mean())

    train_acc = accuracy(train_idx)
    val_acc = accuracy(val_idx)
    ctx.report_progress(epoch=1, total_epochs=1, train_loss=1.0 - train_acc,
                        val_accuracy=val_acc)
    ctx.log(f"centroid model trained: train_acc={train_acc:.3f} val_acc={val_acc:.3f}")
    out_path = ctx.path("centroids.npz")
    np.savez(out_path, centroids=centroids, input_size=size)
    return {
        "metrics": {"accuracy": val_acc, "trainAccuracy": train_acc,
                    "valAccuracy": val_acc},
        "model": {"modelPath": out_path, "labels": labels, "inputSize": size,
                  "device": str(config.get("device", "cpu"))},
    }
`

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
  const [algorithms, setAlgorithms] = useState<TrainingAlgorithmInfo[]>([])
  const [algorithmId, setAlgorithmId] = useState('')
  const [customConfig, setCustomConfig] = useState<Record<string, unknown>>({})
  const [algorithmOpen, setAlgorithmOpen] = useState(false)
  const [newAlgId, setNewAlgId] = useState('')
  const [newAlgName, setNewAlgName] = useState('')
  const [newAlgDesc, setNewAlgDesc] = useState('')
  const [newAlgVersion, setNewAlgVersion] = useState('v1')
  const [newAlgSchema, setNewAlgSchema] = useState(DEFAULT_ALGORITHM_SCHEMA)
  const [newAlgSource, setNewAlgSource] = useState(DEFAULT_ALGORITHM_SOURCE)
  const [savingAlg, setSavingAlg] = useState(false)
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
      const [ds, js, algs] = await Promise.all([
        fetchDatasets(),
        fetchTrainingJobs(),
        fetchTrainingAlgorithms(),
      ])
      setDatasets(ds)
      setJobs(js)
      setAlgorithms(algs)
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

  const selectedAlgorithm = useMemo(
    () => algorithms.find((a) => a.id === algorithmId) ?? null,
    [algorithms, algorithmId],
  )

  const defaultsForAlgorithm = (alg: TrainingAlgorithmInfo): Record<string, unknown> => {
    const out: Record<string, unknown> = {}
    for (const field of alg.configSchema ?? []) {
      if (field.default !== undefined) out[field.key] = field.default
    }
    return out
  }

  const selectAlgorithm = (id: string) => {
    setAlgorithmId(id)
    const alg = algorithms.find((a) => a.id === id)
    setCustomConfig(alg ? defaultsForAlgorithm(alg) : {})
  }

  const openAlgorithmDialog = () => {
    setNewAlgId('')
    setNewAlgName('')
    setNewAlgDesc('')
    setNewAlgVersion('v1')
    setNewAlgSchema(DEFAULT_ALGORITHM_SCHEMA)
    setNewAlgSource(DEFAULT_ALGORITHM_SOURCE)
    setAlgorithmOpen(true)
  }

  const handleSaveAlgorithm = async () => {
    if (!/^[A-Za-z_][A-Za-z0-9_.-]{0,63}$/.test(newAlgId.trim())) {
      toast.error(t('Algorithm ID must start with a letter or underscore and contain letters, digits, _, . or -'))
      return
    }
    if (!newAlgName.trim()) {
      toast.error(t('Please enter an algorithm name'))
      return
    }
    if (!newAlgSource.trim()) {
      toast.error(t('Please enter algorithm code'))
      return
    }
    let parsedSchema: unknown
    try {
      parsedSchema = JSON.parse(newAlgSchema)
    } catch {
      toast.error(t('Config schema must be valid JSON'))
      return
    }
    if (!Array.isArray(parsedSchema)) {
      toast.error(t('Config schema must be a JSON array'))
      return
    }
    setSavingAlg(true)
    try {
      const saved = await saveTrainingAlgorithm({
        id: newAlgId.trim(),
        name: newAlgName.trim(),
        description: newAlgDesc.trim(),
        version: newAlgVersion.trim() || 'v1',
        task: 'classification',
        framework: 'python',
        runtime: 'python_algorithm',
        source: newAlgSource,
        configSchema: parsedSchema,
      })
      const next = await fetchTrainingAlgorithms()
      setAlgorithms(next)
      setAlgorithmId(saved.id)
      setCustomConfig(defaultsForAlgorithm(saved))
      setAlgorithmOpen(false)
      toast.success(t('Saved training algorithm {name}', { name: saved.name }))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to save training algorithm'))
    } finally {
      setSavingAlg(false)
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
      const config: Record<string, unknown> = selectedAlgorithm
        ? { ...customConfig, modelName: modelName.trim() || 'trained-classifier' }
        : {
            architecture: 'small_cnn_classifier',
            inputSize,
            epochs,
            batchSize,
            learningRate,
            valRatio,
            seed,
            device,
            modelName: modelName.trim() || 'trained-classifier',
          }
      const job = await createTrainingJob({
        name: t('{name} training', { name: modelName || selectedAlgorithm?.name || 'classifier' }),
        datasetId: selectedDatasetId,
        datasetVersionId: selectedVersionId,
        experimentId: experimentId.trim() || undefined,
        algorithmId: selectedAlgorithm?.id,
        modelName: modelName.trim() || 'trained-classifier',
        config,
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
            <Button variant="outline" size="sm" onClick={openAlgorithmDialog}>
              <Code2 className="size-3.5" /> {t('New Training Algorithm')}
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
              <div className="col-span-2 space-y-1.5 md:col-span-4">
                <Label className="text-xs">{t('Training Algorithm')}</Label>
                <select
                  className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                  value={algorithmId}
                  onChange={(e) => selectAlgorithm(e.target.value)}
                >
                  <option value="">{t('Built-in Classification Trainer (LibTorch pack)')}</option>
                  {algorithms.map((alg) => (
                    <option key={alg.id} value={alg.id}>
                      {alg.name} · {alg.version} ({t('Python Algorithm')})
                    </option>
                  ))}
                </select>
                {selectedAlgorithm && (
                  <p className="text-[10.5px] text-muted-foreground">
                    {selectedAlgorithm.description || t('Custom Python training algorithm')} ·{' '}
                    <span className="font-mono">{selectedAlgorithm.id}@{selectedAlgorithm.version}</span>
                  </p>
                )}
              </div>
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
              {!selectedAlgorithm && (
                <>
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
                </>
              )}
              {selectedAlgorithm &&
                (selectedAlgorithm.configSchema ?? []).map((field) => {
                  const value = customConfig[field.key]
                  const setValue = (v: unknown) =>
                    setCustomConfig((prev) => ({ ...prev, [field.key]: v }))
                  const label = t(field.label || field.key)
                  return (
                    <div key={field.key} className="space-y-1.5">
                      <Label className="text-xs">{label}</Label>
                      {field.type === 'bool' ? (
                        <select
                          className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                          value={value === true ? 'true' : 'false'}
                          onChange={(e) => setValue(e.target.value === 'true')}
                        >
                          <option value="true">{t('true')}</option>
                          <option value="false">{t('false')}</option>
                        </select>
                      ) : field.type === 'select' ? (
                        <select
                          className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                          value={value === undefined ? '' : String(value)}
                          onChange={(e) => setValue(e.target.value)}
                        >
                          {(field.options ?? []).map((opt) => (
                            <option key={opt} value={opt}>{opt}</option>
                          ))}
                        </select>
                      ) : field.type === 'int' || field.type === 'float' ? (
                        <Input
                          type="number"
                          step={field.step ?? (field.type === 'int' ? 1 : 'any')}
                          min={field.min}
                          max={field.max}
                          value={value === undefined || value === '' ? '' : Number(value)}
                          onChange={(e) =>
                            setValue(e.target.value === '' ? '' : Number(e.target.value))
                          }
                          className="h-8 text-xs"
                        />
                      ) : (
                        <Input
                          value={value === undefined ? '' : String(value)}
                          onChange={(e) => setValue(e.target.value)}
                          className="h-8 text-xs"
                        />
                      )}
                    </div>
                  )
                })}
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
              {selectedAlgorithm
                ? t('Custom Python algorithm contract: define train(dataset, config, ctx), report progress, and return metrics plus a model artifact inside the job output directory. The training algorithm source is snapshotted per job.')
                : t('Default training workflow: dataset.version → dataset.split → model.classifier / train.cross_entropy / train.adamw → train.fit → train.evaluate → model.register')}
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
                      {job.algorithmId && (
                        <Badge variant="info" className="mt-1 text-[9px]">
                          {job.algorithmId}@{job.algorithmVersion || 'v1'}
                        </Badge>
                      )}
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

      <Dialog open={algorithmOpen} onOpenChange={setAlgorithmOpen}>
        <DialogContent className="max-w-4xl max-h-[90vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('New Training Algorithm')}</DialogTitle>
            <DialogDescription>
              {t('Define a Python training algorithm stored in the control plane. It runs as an external process via the framedag-trainer-v1 job protocol; torch, numpy, OpenCV and Pillow are available in the configured Python runtime.')}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-3">
            <div className="grid grid-cols-1 gap-3 sm:grid-cols-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Algorithm ID')}</Label>
                <Input
                  value={newAlgId}
                  onChange={(e) => setNewAlgId(e.target.value)}
                  placeholder="centroid_classifier"
                  className="h-8 font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Algorithm Name')}</Label>
                <Input
                  value={newAlgName}
                  onChange={(e) => setNewAlgName(e.target.value)}
                  placeholder={t('Nearest Centroid Classifier')}
                  className="h-8 text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Version')}</Label>
                <Input
                  value={newAlgVersion}
                  onChange={(e) => setNewAlgVersion(e.target.value)}
                  className="h-8 text-xs"
                />
              </div>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Description')}</Label>
              <Input
                value={newAlgDesc}
                onChange={(e) => setNewAlgDesc(e.target.value)}
                className="h-8 text-xs"
              />
            </div>
            <div className="grid grid-cols-1 gap-3 lg:grid-cols-[280px_minmax(0,1fr)]">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Config Fields (JSON Schema)')}</Label>
                <textarea
                  value={newAlgSchema}
                  onChange={(e) => setNewAlgSchema(e.target.value)}
                  spellCheck={false}
                  className="h-[260px] w-full resize-y rounded-control bg-inset p-2.5 font-mono text-[11px] leading-relaxed text-ink shadow-hairline outline-none focus:ring-2 focus:ring-brand/25"
                />
                <p className="text-[10.5px] leading-relaxed text-muted-foreground">
                  {t('Each field supports key, label, type (int/float/string/bool/select), default, min, max, step and options. These fields are rendered automatically in the training form.')}
                </p>
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Python Source')}</Label>
                <textarea
                  value={newAlgSource}
                  onChange={(e) => setNewAlgSource(e.target.value)}
                  spellCheck={false}
                  className="h-[340px] w-full resize-y rounded-control bg-inset p-2.5 font-mono text-[11px] leading-relaxed text-ink shadow-hairline outline-none focus:ring-2 focus:ring-brand/25"
                />
                <p className="text-[10.5px] leading-relaxed text-muted-foreground">
                  {t('Contract: train(dataset, config, ctx) receives frozen samples and config, calls ctx.report_progress(...), writes artifacts under ctx.path(...), and returns {metrics, model}.')}
                </p>
              </div>
            </div>
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setAlgorithmOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button disabled={savingAlg} onClick={() => void handleSaveAlgorithm()}>
              {savingAlg ? t('Saving...') : t('Save Algorithm')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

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
