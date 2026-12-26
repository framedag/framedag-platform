// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Ban,
  Code2,
  Database,
  Eye,
  History,
  Play,
  Plus,
  RefreshCw,
  Snowflake,
  Sparkles,
  Trash2,
} from 'lucide-react'
import { toast } from 'sonner'
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { DatasetCreateDialog } from '@/components/training/DatasetCreateDialog'
import { DatasetPreviewDialog } from '@/components/training/DatasetPreviewDialog'
import { ExperimentComparisonCard } from '@/components/training/ExperimentComparisonCard'
import { RecipeConfigForm } from '@/components/training/RecipeConfigForm'
import { TrainingJobDetailDialog } from '@/components/training/TrainingJobDetailDialog'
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
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import {
  autoCollectHardExamples,
  cancelTrainingJob,
  createDatasetVersion,
  createTrainingJob,
  deleteDataset,
  fetchDatasetVersions,
  fetchDatasets,
  fetchHardExamples,
  fetchPackRecipes,
  fetchTrainingAlgorithms,
  fetchTrainingJobs,
  freezeDatasetVersion,
  saveTrainingAlgorithm,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type {
  DatasetInfo,
  DatasetVersionInfo,
  PackRecipeField,
  PackRecipeInfo,
  TrainingAlgorithmInfo,
  TrainingJobInfo,
} from '@/lib/types'

const DEFAULT_ALGORITHM_SCHEMA = JSON.stringify(
  [
    { key: 'input_size', label: 'Input Size', type: 'int', default: 16, min: 4, max: 128, group: 'basic' },
    { key: 'val_ratio', label: 'Validation Split', type: 'float', default: 0.25, min: 0, max: 0.8, step: 0.05, group: 'basic' },
    { key: 'device', label: 'Training Device', type: 'select', default: 'cpu', options: ['auto', 'cpu', 'cuda'], group: 'basic' },
    { key: 'seed', label: 'Random Seed', type: 'int', default: 42, min: 0, max: 2147483647, group: 'advanced' },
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
    ctx.report_progress(epoch=1, total_epochs=1, train_loss=1.0 - train_acc, val_accuracy=val_acc)
    out_path = ctx.path("centroids.npz")
    np.savez(out_path, centroids=centroids, input_size=size)
    return {
        "metrics": {"accuracy": val_acc, "trainAccuracy": train_acc, "valAccuracy": val_acc},
        "model": {"modelPath": out_path, "labels": labels, "inputSize": size, "device": str(config.get("device", "cpu"))},
    }
`

const FALLBACK_CLASSIFICATION_FIELDS: PackRecipeField[] = [
  { key: 'epochs', label: 'Epochs', type: 'int', default: 8, min: 1, max: 500, group: 'basic' },
  { key: 'batchSize', label: 'Batch Size', type: 'int', default: 8, min: 1, max: 512, group: 'basic' },
  { key: 'inputSize', label: 'Input Size', type: 'int', default: 32, min: 8, max: 1024, group: 'basic' },
  { key: 'device', label: 'Training Device', type: 'select', default: 'auto', options: ['auto', 'cuda', 'cpu'], group: 'basic' },
  { key: 'learningRate', label: 'Learning Rate', type: 'float', default: 0.003, min: 0.000001, max: 1, step: 0.0005, group: 'advanced' },
  { key: 'valRatio', label: 'Validation Split', type: 'float', default: 0.25, min: 0, max: 0.8, step: 0.05, group: 'advanced' },
  { key: 'seed', label: 'Random Seed', type: 'int', default: 42, min: 0, max: 2147483647, group: 'advanced' },
]

function jobBadgeVariant(status: string): NonNullable<BadgeProps['variant']> {
  if (status === 'succeeded') return 'success'
  if (status === 'failed') return 'destructive'
  if (status === 'running') return 'info'
  if (status === 'queued') return 'warning'
  return 'outline'
}

function defaultsFromSchema(fields: PackRecipeField[], base?: Record<string, unknown> | string): Record<string, unknown> {
  const out: Record<string, unknown> =
    base && typeof base === 'object' ? { ...base } : {}
  for (const f of fields) {
    if (f.default !== undefined && out[f.key] === undefined) {
      out[f.key] = f.default
    }
  }
  return out
}

function formatPrimaryMetric(job: TrainingJobInfo): { label: string; value: string } | null {
  const m = job.metrics ?? {}
  const key = job.primaryMetric?.key
  if (key && typeof m[key] === 'number') {
    const v = m[key] as number
    return {
      label: job.primaryMetric?.label || key,
      value: Math.abs(v) <= 1 ? `${v.toFixed(3)}` : v.toFixed(2),
    }
  }
  if (typeof m.val_mAP50 === 'number') {
    return { label: 'mAP@0.5', value: (m.val_mAP50 as number).toFixed(3) }
  }
  if (typeof m.valAccuracy === 'number') {
    return { label: 'val acc', value: `${((m.valAccuracy as number) * 100).toFixed(1)}%` }
  }
  const firstNum = Object.entries(m).find(([, val]) => typeof val === 'number' && Number.isFinite(val))
  if (firstNum) {
    return { label: firstNum[0], value: Number(firstNum[1]).toFixed(3) }
  }
  return null
}

export function TrainingPage({
  initialPackId,
  initialRecipeId,
  onNavigate,
  onUseInInference,
}: {
  initialPackId?: string
  initialRecipeId?: string
  onNavigate?: (tab: string) => void
  onUseInInference?: (modelId: string) => void
}) {
  const { t } = useI18n()
  const [datasets, setDatasets] = useState<DatasetInfo[]>([])
  const [packRecipes, setPackRecipes] = useState<PackRecipeInfo[]>([])
  const [algorithms, setAlgorithms] = useState<TrainingAlgorithmInfo[]>([])
  const [jobs, setJobs] = useState<TrainingJobInfo[]>([])
  const [loading, setLoading] = useState(false)

  // Selector value format: "pack:<packId>::<recipeId>", "alg:<algId>", or "builtin"
  const [selector, setSelector] = useState<string>('')
  const [config, setConfig] = useState<Record<string, unknown>>(() =>
    defaultsFromSchema(FALLBACK_CLASSIFICATION_FIELDS),
  )
  const [exportTargets, setExportTargets] = useState<string[]>([])

  const [selectedDatasetId, setSelectedDatasetId] = useState('')
  const [datasetVersions, setDatasetVersions] = useState<DatasetVersionInfo[]>([])
  const [selectedVersionId, setSelectedVersionId] = useState('')
  const [modelName, setModelName] = useState('trained-model')
  const [experimentId, setExperimentId] = useState('')
  const [submitting, setSubmitting] = useState(false)

  const [datasetOpen, setDatasetOpen] = useState(false)
  const [previewDataset, setPreviewDataset] = useState<DatasetInfo | null>(null)
  const [versionsOpen, setVersionsOpen] = useState(false)
  const [versionsDataset, setVersionsDataset] = useState<DatasetInfo | null>(null)
  const [versionsBusy, setVersionsBusy] = useState(false)
  const [detailJob, setDetailJob] = useState<TrainingJobInfo | null>(null)
  const [compareJobIds, setCompareJobIds] = useState<string[]>([])
  const [experimentFilter, setExperimentFilter] = useState('')
  const [pendingHardCount, setPendingHardCount] = useState(0)
  const [collectingHard, setCollectingHard] = useState(false)

  const [algorithmOpen, setAlgorithmOpen] = useState(false)
  const [newAlgId, setNewAlgId] = useState('')
  const [newAlgName, setNewAlgName] = useState('')
  const [newAlgDesc, setNewAlgDesc] = useState('')
  const [newAlgTask, setNewAlgTask] = useState('classification')
  const [newAlgVersion, setNewAlgVersion] = useState('v1')
  const [newAlgSchema, setNewAlgSchema] = useState(DEFAULT_ALGORITHM_SCHEMA)
  const [newAlgSource, setNewAlgSource] = useState(DEFAULT_ALGORITHM_SOURCE)
  const [savingAlg, setSavingAlg] = useState(false)

  const selectedPackRecipe = useMemo(() => {
    if (!selector.startsWith('pack:')) return null
    const rest = selector.slice(5)
    const sep = rest.indexOf('::')
    if (sep < 0) return null
    const pid = rest.slice(0, sep)
    const rid = rest.slice(sep + 2)
    return packRecipes.find((r) => r.packId === pid && r.id === rid) ?? null
  }, [selector, packRecipes])

  const selectedAlgorithm = useMemo(() => {
    if (!selector.startsWith('alg:')) return null
    const aid = selector.slice(4)
    return algorithms.find((a) => a.id === aid) ?? null
  }, [selector, algorithms])

  const activeTask = selectedPackRecipe?.task || selectedAlgorithm?.task || 'classification'
  const activeFields: PackRecipeField[] = useMemo(() => {
    if (selectedPackRecipe) return selectedPackRecipe.configSchema ?? []
    if (selectedAlgorithm) return selectedAlgorithm.configSchema ?? []
    return FALLBACK_CLASSIFICATION_FIELDS
  }, [selectedPackRecipe, selectedAlgorithm])

  const compatibleDatasets = useMemo(() => {
    if (activeTask === 'any' || activeTask === 'custom') return datasets
    return datasets.filter((d) => !d.task || d.task === activeTask)
  }, [datasets, activeTask])

  const applySelection = useCallback(
    (nextKey: string, recipes: PackRecipeInfo[], algs: TrainingAlgorithmInfo[]) => {
      setSelector(nextKey)
      if (nextKey.startsWith('pack:')) {
        const rest = nextKey.slice(5)
        const sep = rest.indexOf('::')
        const pid = rest.slice(0, sep)
        const rid = rest.slice(sep + 2)
        const rec = recipes.find((r) => r.packId === pid && r.id === rid)
        if (rec) {
          setConfig(defaultsFromSchema(rec.configSchema ?? [], rec.defaultConfig))
          setExportTargets(rec.exporters ? [...rec.exporters] : [])
          setModelName(`${rec.id}-model`)
          return
        }
      }
      if (nextKey.startsWith('alg:')) {
        const alg = algs.find((a) => a.id === nextKey.slice(4))
        if (alg) {
          setConfig(defaultsFromSchema(alg.configSchema ?? []))
          setExportTargets([])
          setModelName(`${alg.id}-model`)
          return
        }
      }
      setConfig(defaultsFromSchema(FALLBACK_CLASSIFICATION_FIELDS))
      setExportTargets([])
      setModelName('trained-classifier')
    },
    [],
  )

  const load = useCallback(async () => {
    setLoading(true)
    try {
      const [ds, js, algs, recs, hxs] = await Promise.all([
        fetchDatasets(),
        fetchTrainingJobs(),
        fetchTrainingAlgorithms(),
        fetchPackRecipes().catch(() => [] as PackRecipeInfo[]),
        fetchHardExamples(200).catch(() => []),
      ])
      setDatasets(ds)
      setJobs(js)
      setAlgorithms(algs)
      setPackRecipes(recs)
      setPendingHardCount(hxs.filter((h) => h.status !== 'imported').length)

      setSelector((current) => {
        if (current) return current
        if (initialPackId && initialRecipeId) {
          const hit = recs.find((r) => r.packId === initialPackId && r.id === initialRecipeId)
          if (hit) {
            setConfig(defaultsFromSchema(hit.configSchema ?? [], hit.defaultConfig))
            setExportTargets(hit.exporters ? [...hit.exporters] : [])
            setModelName(`${hit.id}-model`)
            return `pack:${hit.packId}::${hit.id}`
          }
        }
        if (recs.length > 0) {
          const first = recs[0]
          setConfig(defaultsFromSchema(first.configSchema ?? [], first.defaultConfig))
          setExportTargets(first.exporters ? [...first.exporters] : [])
          setModelName(`${first.id}-model`)
          return `pack:${first.packId}::${first.id}`
        }
        return 'builtin'
      })
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load training data'))
    } finally {
      setLoading(false)
    }
  }, [t, initialPackId, initialRecipeId])

  useEffect(() => {
    if (initialPackId && initialRecipeId && packRecipes.length > 0) {
      const hit = packRecipes.find((r) => r.packId === initialPackId && r.id === initialRecipeId)
      if (hit) {
        applySelection(`pack:${hit.packId}::${hit.id}`, packRecipes, algorithms)
      }
    }
  }, [initialPackId, initialRecipeId, packRecipes, algorithms, applySelection])

  const loadVersions = useCallback(
    async (datasetId: string) => {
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
    },
    [t],
  )

  useEffect(() => {
    void load()
  }, [load])

  useEffect(() => {
    if (!selectedDatasetId || !compatibleDatasets.some((d) => d.id === selectedDatasetId)) {
      setSelectedDatasetId(compatibleDatasets[0]?.id ?? '')
    }
  }, [compatibleDatasets, selectedDatasetId])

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

  const handleDatasetDelete = async (ds: DatasetInfo) => {
    try {
      await deleteDataset(ds.id)
      toast.success(t('Dataset deleted'))
      if (selectedDatasetId === ds.id) setSelectedDatasetId('')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    }
  }

  const openVersionsDialog = async (ds: DatasetInfo) => {
    setVersionsDataset(ds)
    setVersionsOpen(true)
    setVersionsBusy(true)
    await loadVersions(ds.id)
    setVersionsBusy(false)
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

  const handleCreateJob = async () => {
    if (!selectedDatasetId || !selectedVersionId) {
      toast.error(t('Select a frozen dataset version'))
      return
    }
    setSubmitting(true)
    try {
      const baseName =
        modelName.trim() || selectedPackRecipe?.id || selectedAlgorithm?.id || 'trained-model'
      const job = await createTrainingJob({
        name: `${baseName}-${new Date().toISOString().slice(11, 19)}`,
        datasetId: selectedDatasetId,
        datasetVersionId: selectedVersionId,
        experimentId: experimentId.trim() || undefined,
        packId: selectedPackRecipe?.packId,
        recipeId: selectedPackRecipe?.id,
        exportTargets: selectedPackRecipe ? exportTargets : undefined,
        algorithmId: selectedAlgorithm?.id,
        modelName: baseName,
        config: { ...config, modelName: baseName },
      })
      toast.success(t('Training job submitted: {id}', { id: job.id }))
      await load()
      setDetailJob(job)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to submit training job'))
    } finally {
      setSubmitting(false)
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

  const openAlgorithmDialog = () => {
    setNewAlgId('')
    setNewAlgName('')
    setNewAlgDesc('')
    setNewAlgTask('classification')
    setNewAlgVersion('v1')
    setNewAlgSchema(DEFAULT_ALGORITHM_SCHEMA)
    setNewAlgSource(DEFAULT_ALGORITHM_SOURCE)
    setAlgorithmOpen(true)
  }

  const handleSaveAlgorithm = async () => {
    if (!newAlgId.trim() || !/^[A-Za-z_][A-Za-z0-9_.-]{0,63}$/.test(newAlgId.trim())) {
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
    let parsedSchema: unknown[] = []
    try {
      const val = JSON.parse(newAlgSchema)
      if (!Array.isArray(val)) {
        toast.error(t('Config schema must be a JSON array'))
        return
      }
      parsedSchema = val
    } catch {
      toast.error(t('Config schema must be valid JSON'))
      return
    }
    setSavingAlg(true)
    try {
      const saved = await saveTrainingAlgorithm({
        id: newAlgId.trim(),
        name: newAlgName.trim(),
        description: newAlgDesc.trim(),
        task: newAlgTask,
        version: newAlgVersion.trim() || 'v1',
        source: newAlgSource,
        configSchema: parsedSchema,
      })
      toast.success(t('Saved training algorithm {name}', { name: saved.name }))
      setAlgorithmOpen(false)
      await load()
      applySelection(`alg:${saved.id}`, packRecipes, [...algorithms.filter((a) => a.id !== saved.id), saved])
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to save training algorithm'))
    } finally {
      setSavingAlg(false)
    }
  }

  const cliSnippet = selectedPackRecipe
    ? `framedag train local --pack ./${selectedPackRecipe.packId} --recipe ${selectedPackRecipe.id} --dataset ${selectedDatasetId || '<dataset>'}.zip`
    : undefined

  const activeMetricSpecs = useMemo(() => {
    if (!detailJob?.packId || !detailJob?.recipeId) return undefined
    return packRecipes.find((r) => r.packId === detailJob.packId && r.id === detailJob.recipeId)
      ?.metricSpecs
  }, [detailJob, packRecipes])

  const experimentGroups = useMemo(() => {
    const s = new Set<string>()
    for (const j of jobs) {
      if (j.experimentId) s.add(j.experimentId)
    }
    return Array.from(s).sort()
  }, [jobs])

  const filteredJobs = useMemo(
    () => (experimentFilter ? jobs.filter((j) => j.experimentId === experimentFilter) : jobs),
    [experimentFilter, jobs],
  )

  const toggleCompareJob = (id: string) => {
    setCompareJobIds((prev) =>
      prev.includes(id) ? prev.filter((x) => x !== id) : [...prev, id].slice(-6),
    )
  }

  const handleAutoCollectHardExamples = async (datasetId: string) => {
    setCollectingHard(true)
    try {
      const res = await autoCollectHardExamples({ datasetId, autoLabel: true })
      toast.success(
        res.imported > 0
          ? t('Imported {count} auto-labeled hard examples into draft version', {
              count: res.imported,
            })
          : t('No pending hard examples to import'),
      )
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to auto-collect hard examples'))
    } finally {
      setCollectingHard(false)
    }
  }

  return (
    <div className="space-y-6">
      <PageHeader
        title={t('Model Training')}
        description={t('Prepare multi-task datasets, launch recipe-driven training jobs in uv-isolated pack environments, inspect live curves, and publish models')}
        actions={
          <>
            <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
              <RefreshCw className={`size-3.5 ${loading ? 'animate-spin' : ''}`} /> {t('Refresh')}
            </Button>
            <Button variant="outline" size="sm" onClick={openAlgorithmDialog}>
              <Code2 className="size-3.5" /> {t('New Training Algorithm')}
            </Button>
            <Button size="sm" onClick={() => setDatasetOpen(true)}>
              <Plus className="size-3.5" /> {t('New Dataset')}
            </Button>
          </>
        }
      />

      <div className="grid grid-cols-1 items-start gap-4 xl:grid-cols-12">
        <Card className="xl:col-span-5">
          <CardHeader className="pb-3">
            <CardTitle className="flex items-center gap-2 text-base">
              <Database className="h-4 w-4" /> {t('Datasets')} ({datasets.length})
            </CardTitle>
            <CardDescription>
              {t('Supports classification, detection, segmentation, and custom datasets via YOLO/COCO/folder ZIP import')}
            </CardDescription>
          </CardHeader>
          <CardContent className="p-0">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{t('Name')}</TableHead>
                  <TableHead>{t('Task')}</TableHead>
                  <TableHead>{t('Samples')}</TableHead>
                  <TableHead className="w-[108px]" />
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
                        {(ds.labels ?? []).join(', ') || ds.id}
                      </div>
                    </TableCell>
                    <TableCell>
                      <Badge variant="secondary" className="text-[10px]">
                        {t(ds.task || 'classification')}
                      </Badge>
                    </TableCell>
                    <TableCell className="text-xs tabular-nums">{ds.sampleCount ?? 0}</TableCell>
                    <TableCell>
                      <div className="flex items-center gap-0.5">
                        <Button
                          variant="ghost"
                          size="icon-sm"
                          className="size-7"
                          title={t('Preview Dataset')}
                          onClick={(e) => {
                            e.stopPropagation()
                            setPreviewDataset(ds)
                          }}
                        >
                          <Eye className="h-3.5 w-3.5" />
                        </Button>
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
                          className="size-7"
                          disabled={collectingHard}
                          title={
                            pendingHardCount > 0
                              ? t('Auto-Collect Hard Examples ({count} pending)', {
                                  count: pendingHardCount,
                                })
                              : t('Auto-Collect Hard Examples')
                          }
                          onClick={(e) => {
                            e.stopPropagation()
                            void handleAutoCollectHardExamples(ds.id)
                          }}
                        >
                          <Sparkles className={`h-3.5 w-3.5 ${pendingHardCount > 0 ? 'text-amber-500' : ''}`} />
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
                          <Button size="sm" variant="outline" onClick={() => setDatasetOpen(true)}>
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
            <CardTitle className="flex items-center gap-2 text-base">
              <Play className="h-4 w-4" /> {t('Launch Training Job')}
            </CardTitle>
            <CardDescription>
              {t('Select an algorithm pack recipe or custom script, bind a frozen dataset version, and configure training parameters.')}
            </CardDescription>
          </CardHeader>
          <CardContent className="space-y-4">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Training Recipe / Algorithm')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={selector}
                onChange={(e) => applySelection(e.target.value, packRecipes, algorithms)}
              >
                {packRecipes.length > 0 && (
                  <optgroup label={t('Algorithm Pack Recipes')}>
                    {packRecipes.map((rec) => (
                      <option key={`pack:${rec.packId}::${rec.id}`} value={`pack:${rec.packId}::${rec.id}`}>
                        {rec.name} [{t(rec.task)}] — {rec.packName || rec.packId}
                      </option>
                    ))}
                  </optgroup>
                )}
                {algorithms.length > 0 && (
                  <optgroup label={t('Custom Python Algorithms')}>
                    {algorithms.map((alg) => (
                      <option key={`alg:${alg.id}`} value={`alg:${alg.id}`}>
                        {alg.name} [{t(alg.task)}] · {alg.version}
                      </option>
                    ))}
                  </optgroup>
                )}
                <optgroup label={t('Fallback')}>
                  <option value="builtin">{t('External Trainer Binary (env configured)')}</option>
                </optgroup>
              </select>
              {selectedPackRecipe && (
                <div className="flex flex-wrap items-center gap-1.5 pt-0.5 text-[10.5px] text-muted-foreground">
                  <Badge variant="secondary" className="text-[9.5px]">{t(selectedPackRecipe.task)}</Badge>
                  <span className="font-mono">{selectedPackRecipe.packId}:{selectedPackRecipe.id}</span>
                  {selectedPackRecipe.envStatus && (
                    <Badge variant={selectedPackRecipe.envStatus === 'ready' ? 'success' : 'outline'} className="font-mono text-[9px]">
                      uv: {t(selectedPackRecipe.envStatus)}
                    </Badge>
                  )}
                  {selectedPackRecipe.description && <span>· {selectedPackRecipe.description}</span>}
                </div>
              )}
            </div>

            <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Dataset')}</Label>
                <select
                  className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                  value={selectedDatasetId}
                  onChange={(e) => setSelectedDatasetId(e.target.value)}
                >
                  <option value="">{t('Select a compatible dataset...')}</option>
                  {compatibleDatasets.map((ds) => (
                    <option key={ds.id} value={ds.id}>
                      {ds.name} ({ds.sampleCount ?? 0} · {t(ds.task)})
                    </option>
                  ))}
                </select>
                {compatibleDatasets.length === 0 && (
                  <p className="text-[10.5px] text-amber-600 dark:text-amber-400">
                    {t('No datasets match task "{task}". Import or create one first.', { task: t(activeTask) })}
                  </p>
                )}
              </div>
              <div className="space-y-1.5">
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
                        v{v.version} · {v.sampleCount} {t('samples')} · {v.source}
                      </option>
                    ))}
                </select>
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Model Name')}</Label>
                <Input value={modelName} onChange={(e) => setModelName(e.target.value)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Experiment Group')}</Label>
                <Input
                  value={experimentId}
                  onChange={(e) => setExperimentId(e.target.value)}
                  placeholder={t('e.g. defect-detector-exp')}
                  className="h-8 text-xs"
                />
              </div>
            </div>

            <RecipeConfigForm
              fields={activeFields}
              config={config}
              onChange={setConfig}
              exporters={selectedPackRecipe?.exporterDetails}
              exportTargets={exportTargets}
              onExportTargetsChange={setExportTargets}
              cliSnippet={cliSnippet}
            />

            <div className="flex justify-end">
              <Button
                size="sm"
                onClick={() => void handleCreateJob()}
                disabled={submitting || !selectedDatasetId || !selectedVersionId}
              >
                <Play className="size-3.5" /> {t('Submit Training Job')}
              </Button>
            </div>
          </CardContent>
        </Card>
      </div>

      <Card>
        <CardHeader className="pb-3">
          <div className="flex flex-wrap items-center justify-between gap-2">
            <div>
              <CardTitle className="text-base">
                {t('Training Jobs')} ({filteredJobs.length})
              </CardTitle>
              <CardDescription>
                {t('Click any job to inspect live metric curves, checkpoints, exported artifacts, and logs')}
              </CardDescription>
            </div>
            <div className="flex flex-wrap items-center gap-2">
              {experimentGroups.length > 0 && (
                <select
                  className="h-8 rounded-md border border-border bg-bg-1 px-2 text-xs text-ink"
                  value={experimentFilter}
                  onChange={(e) => setExperimentFilter(e.target.value)}
                >
                  <option value="">{t('All Experiment Groups')}</option>
                  {experimentGroups.map((g) => (
                    <option key={g} value={g}>
                      {g}
                    </option>
                  ))}
                </select>
              )}
              {filteredJobs.length >= 2 && (
                <Button
                  variant="outline"
                  size="sm"
                  className="h-8 text-xs"
                  onClick={() => setCompareJobIds(filteredJobs.slice(0, 2).map((j) => j.id))}
                >
                  {t('Compare Latest 2')}
                </Button>
              )}
            </div>
          </div>
        </CardHeader>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead className="w-[36px]" />
                <TableHead>{t('Job')}</TableHead>
                <TableHead>{t('Task')}</TableHead>
                <TableHead>{t('Status')}</TableHead>
                <TableHead>{t('Progress')}</TableHead>
                <TableHead>{t('Primary Metric')}</TableHead>
                <TableHead>{t('Model')}</TableHead>
                <TableHead className="w-[100px]" />
              </TableRow>
            </TableHeader>
            <TableBody>
              {filteredJobs.map((job) => {
                const p = job.progress ?? {}
                const metric = formatPrimaryMetric(job)
                const checked = compareJobIds.includes(job.id)
                return (
                  <TableRow key={job.id} className="cursor-pointer" onClick={() => setDetailJob(job)}>
                    <TableCell onClick={(e) => e.stopPropagation()}>
                      <input
                        type="checkbox"
                        className="h-3.5 w-3.5 rounded border-border accent-primary"
                        checked={checked}
                        onChange={() => toggleCompareJob(job.id)}
                        title={t('Select run for comparison')}
                      />
                    </TableCell>
                    <TableCell>
                      <div className="text-xs font-medium text-ink">{job.name}</div>
                      <div className="font-mono text-[10px] text-ink-3">{job.id}</div>
                      <div className="mt-1 flex flex-wrap gap-1">
                        {job.packId && (
                          <Badge variant="info" className="text-[9px]">
                            {job.packId}{job.recipeId ? `:${job.recipeId}` : ''}
                          </Badge>
                        )}
                        {job.algorithmId && (
                          <Badge variant="info" className="text-[9px]">
                            {job.algorithmId}@{job.algorithmVersion || 'v1'}
                          </Badge>
                        )}
                        {job.experimentId && (
                          <Badge variant="secondary" className="text-[9px]">
                            {job.experimentId}
                          </Badge>
                        )}
                      </div>
                      {job.error && <div className="mt-0.5 text-[10px] text-red">{job.error}</div>}
                    </TableCell>
                    <TableCell>
                      <Badge variant="outline" className="text-[10px]">
                        {t(job.task || 'classification')}
                      </Badge>
                    </TableCell>
                    <TableCell>
                      <Badge variant={jobBadgeVariant(job.status)} className="text-[10px]">
                        {t(job.status)}
                      </Badge>
                    </TableCell>
                    <TableCell className="text-xs tabular-nums">
                      {p.epoch ?? 0}/{p.totalEpochs ?? '-'}
                    </TableCell>
                    <TableCell className="text-xs tabular-nums">
                      {metric ? (
                        <span>
                          <span className="text-muted-foreground">{metric.label}: </span>
                          <span className="font-mono font-medium text-ink">{metric.value}</span>
                        </span>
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
                          <Ban className="mr-1 h-3 w-3" /> {t('Cancel')}
                        </Button>
                      )}
                    </TableCell>
                  </TableRow>
                )
              })}
              {filteredJobs.length === 0 && (
                <TableRow>
                  <TableCell colSpan={8} className="py-4">
                    <EmptyState
                      compact
                      icon={<Play />}
                      title={t('No training jobs')}
                      description={t('Select a pack recipe and frozen dataset version to launch training.')}
                    />
                  </TableCell>
                </TableRow>
              )}
            </TableBody>
          </Table>
        </CardContent>
      </Card>

      <ExperimentComparisonCard
        jobs={jobs}
        selectedIds={compareJobIds}
        onClearSelection={() => setCompareJobIds([])}
      />

      <DatasetCreateDialog
        open={datasetOpen}
        onOpenChange={setDatasetOpen}
        defaultTask={activeTask}
        onCreated={(dsId) => {
          setSelectedDatasetId(dsId)
          void load()
        }}
      />

      <DatasetPreviewDialog
        open={previewDataset !== null}
        onOpenChange={(open) => !open && setPreviewDataset(null)}
        dataset={previewDataset}
      />

      <TrainingJobDetailDialog
        job={detailJob}
        metricSpecs={activeMetricSpecs}
        onClose={() => setDetailJob(null)}
        onNavigate={onNavigate}
        onUseInInference={onUseInInference}
      />

      <Dialog open={versionsOpen} onOpenChange={setVersionsOpen}>
        <DialogContent className="max-w-2xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('Dataset Versions')} · {versionsDataset?.name}</DialogTitle>
            <DialogDescription>
              {t('Draft versions can collect hard examples and samples; freeze a version before using it for training.')}
            </DialogDescription>
          </DialogHeader>
          <div className="flex items-center justify-between gap-2">
            <span className="text-xs text-muted-foreground">
              {t('{count} versions', { count: datasetVersions.length })}
            </span>
            <Button size="sm" variant="outline" disabled={versionsBusy} onClick={() => void handleCreateDraftVersion()}>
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
          </div>
        </DialogContent>
      </Dialog>

      <Dialog open={algorithmOpen} onOpenChange={setAlgorithmOpen}>
        <DialogContent className="max-w-4xl max-h-[90vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('New Training Algorithm')}</DialogTitle>
            <DialogDescription>
              {t('Define a standalone Python training algorithm. For multi-file algorithms with uv dependency isolation and exporters, use an Algorithm Pack.')}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-3">
            <div className="grid grid-cols-1 gap-3 sm:grid-cols-4">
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
                <Label className="text-xs">{t('Task Type')}</Label>
                <select
                  className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none"
                  value={newAlgTask}
                  onChange={(e) => setNewAlgTask(e.target.value)}
                >
                  <option value="classification">{t('classification')}</option>
                  <option value="detection">{t('detection')}</option>
                  <option value="segmentation">{t('segmentation')}</option>
                  <option value="anomaly">{t('anomaly')}</option>
                  <option value="custom">{t('custom')}</option>
                </select>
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
              <Input value={newAlgDesc} onChange={(e) => setNewAlgDesc(e.target.value)} className="h-8 text-xs" />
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
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Python Source')}</Label>
                <textarea
                  value={newAlgSource}
                  onChange={(e) => setNewAlgSource(e.target.value)}
                  spellCheck={false}
                  className="h-[340px] w-full resize-y rounded-control bg-inset p-2.5 font-mono text-[11px] leading-relaxed text-ink shadow-hairline outline-none focus:ring-2 focus:ring-brand/25"
                />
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
    </div>
  )
}
