// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import { Box, FileUp, Gauge, GitBranch, History, RefreshCw, Trash2, Upload } from 'lucide-react'
import { toast } from 'sonner'
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { Badge } from '@/components/ui/badge'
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
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import {
  benchmarkModel,
  deleteModel,
  fetchModelLineage,
  fetchModels,
  rollbackModel,
  setModelStage,
  uploadModel,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type { ModelInfo, ModelLineageInfo } from '@/lib/types'

const RUNTIMES = [
  { id: 'onnxruntime', label: 'ONNX Runtime', framework: 'onnx' },
  { id: 'openvino', label: 'OpenVINO', framework: 'openvino' },
  { id: 'tensorrt', label: 'TensorRT', framework: 'tensorrt' },
  { id: 'libtorch', label: 'LibTorch', framework: 'libtorch' },
  { id: 'other', label: 'Other', framework: 'generic' },
]

const DEVICES = ['cpu', 'cuda', 'gpu', 'npu', 'auto']
const PRECISIONS = ['fp32', 'fp16', 'bf16', 'int8', 'int4', 'auto']

const RUNTIME_LABELS: Record<string, string> = {
  onnxruntime: 'ONNX Runtime',
  openvino: 'OpenVINO',
  tensorrt: 'TensorRT',
  libtorch: 'LibTorch',
  python_algorithm: 'Python Algorithm',
  other: 'Other',
}

function runtimeLabel(runtime?: string): string {
  if (!runtime) return 'ONNX Runtime'
  return RUNTIME_LABELS[runtime] ?? runtime
}

function inferRuntimeFromFile(fileName: string): string {
  const lower = fileName.toLowerCase()
  if (lower.endsWith('.onnx')) return 'onnxruntime'
  if (lower.endsWith('.engine') || lower.endsWith('.plan') || lower.endsWith('.trt')) return 'tensorrt'
  if (lower.endsWith('.pt') || lower.endsWith('.pth')) return 'libtorch'
  if (lower.endsWith('.xml') || lower.endsWith('.bin')) return 'openvino'
  return 'other'
}

function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return '0 B'
  if (bytes >= 1024 * 1024) return `${(bytes / 1024 / 1024).toFixed(2)} MB`
  return `${(bytes / 1024).toFixed(1)} KB`
}

function formatFps(fps: number): string {
  if (!Number.isFinite(fps) || fps <= 0) return '0'
  if (fps >= 100000) return `${(fps / 1000).toFixed(1)}k`
  if (fps >= 1000) return fps.toLocaleString(undefined, { maximumFractionDigits: 0 })
  return fps.toFixed(1)
}

function formatLatencyMs(ms: number): string {
  if (!Number.isFinite(ms) || ms < 0) return '—'
  if (ms >= 1) return `${ms.toFixed(2)} ms`
  if (ms >= 0.001) return `${(ms * 1000).toFixed(2)} µs`
  return `${(ms * 1_000_000).toFixed(0)} ns`
}

interface ModelsPageProps {
  onUseInInference?: (modelId: string) => void
}

export function ModelsPage({ onUseInInference }: ModelsPageProps = {}) {
  const { t } = useI18n()
  const [models, setModels] = useState<ModelInfo[]>([])
  const [loading, setLoading] = useState(true)
  const [busyId, setBusyId] = useState<string | null>(null)
  const [uploadOpen, setUploadOpen] = useState(false)
  const [uploading, setUploading] = useState(false)
  const [file, setFile] = useState<File | null>(null)
  const [name, setName] = useState('')
  const [task, setTask] = useState('detect')
  const [runtime, setRuntime] = useState('onnxruntime')
  const [customRuntime, setCustomRuntime] = useState('')
  const [device, setDevice] = useState('cpu')
  const [lineageModel, setLineageModel] = useState<ModelInfo | null>(null)
  const [lineage, setLineage] = useState<ModelLineageInfo | null>(null)
  const [lineageLoading, setLineageLoading] = useState(false)
  const [precision, setPrecision] = useState('fp32')
  const fileInputRef = useRef<HTMLInputElement>(null)

  const load = useCallback(async () => {
    setLoading(true)
    try {
      setModels(await fetchModels())
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load models'))
    } finally {
      setLoading(false)
    }
  }, [t])

  useEffect(() => {
    void load()
  }, [load])

  const openUploadDialog = () => {
    setFile(null)
    setName('')
    setTask('detect')
    setRuntime('onnxruntime')
    setCustomRuntime('')
    setDevice('cpu')
    setPrecision('fp32')
    setUploadOpen(true)
  }

  const handleFileSelected = (next: File | null) => {
    if (!next) return
    const previousName = file?.name
    setFile(next)
    setName((prev) => (!prev || prev === previousName ? next.name : prev))
    setRuntime(inferRuntimeFromFile(next.name))
    if (next.name.toLowerCase().includes('cls')) setTask('classify')
  }

  const handleUpload = () => {
    if (!file) {
      toast.error(t('Select a model file first'))
      return
    }
    const effectiveRuntime = runtime === 'other' ? customRuntime.trim().toLowerCase() : runtime
    if (!effectiveRuntime) {
      toast.error(t('Enter a runtime name'))
      return
    }
    setUploading(true)
    const reader = new FileReader()
    reader.onload = async () => {
      try {
        const res = String(reader.result ?? '')
        const b64 = res.includes(',') ? res.split(',')[1] : res
        const meta = RUNTIMES.find((r) => r.id === runtime)
        await uploadModel({
          name: name.trim() || file.name,
          task: task.trim() || 'detect',
          framework: runtime === 'other' ? effectiveRuntime : (meta?.framework ?? 'generic'),
          runtime: effectiveRuntime,
          device,
          precision,
          contentBase64: b64,
        })
        toast.success(t('Model uploaded: {name}', { name: name.trim() || file.name }))
        setUploadOpen(false)
        await load()
      } catch (err) {
        toast.error(err instanceof Error ? err.message : t('Upload failed'))
      } finally {
        setUploading(false)
      }
    }
    reader.onerror = () => {
      toast.error(t('Upload failed'))
      setUploading(false)
    }
    reader.readAsDataURL(file)
  }

  const handleBenchmark = async (m: ModelInfo) => {
    setBusyId(m.id)
    try {
      const bm = await benchmarkModel(m.id, {
        backend: m.device || 'cpu',
        inputWidth: 64,
        inputHeight: 64,
        warmupRuns: 3,
        benchmarkRuns: 10,
      })
      toast.success(
        t('Benchmark complete: {fps} FPS (P95 {p95} ms)', {
          fps: formatFps(bm.fps),
          p95: formatLatencyMs(bm.p95Ms),
        }),
      )
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Benchmark failed'))
    } finally {
      setBusyId(null)
    }
  }

  const handleStage = async (m: ModelInfo, stage: 'validated' | 'production' | 'archived') => {
    setBusyId(m.id)
    try {
      await setModelStage(m.id, stage)
      toast.success(t('Model {name} moved to {stage}', { name: m.name, stage: t(stage) }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Update model stage failed'))
    } finally {
      setBusyId(null)
    }
  }

  const handleRollback = async (m: ModelInfo) => {
    setBusyId(m.id)
    try {
      await rollbackModel(m.id)
      toast.success(t('Rolled back {name} to production', { name: m.name }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Rollback failed'))
    } finally {
      setBusyId(null)
    }
  }

  const openLineage = async (m: ModelInfo) => {
    setLineageModel(m)
    setLineage(null)
    setLineageLoading(true)
    try {
      setLineage(await fetchModelLineage(m.id))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load model lineage'))
    } finally {
      setLineageLoading(false)
    }
  }

  const sortedModels = useMemo(
    () =>
      [...models].sort((a, b) => {
        const fa = a.familyId || a.name || a.id
        const fb = b.familyId || b.name || b.id
        if (fa !== fb) return fa.localeCompare(fb)
        return (b.versionSeq ?? 0) - (a.versionSeq ?? 0)
      }),
    [models],
  )

  const handleDelete = async (m: ModelInfo) => {
    try {
      await deleteModel(m.id)
      toast.success(t('Deleted model {name}', { name: m.name }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    }
  }

  return (
    <div className="space-y-6">
      <PageHeader
        title={t('Model Library')}
        description={t('Upload models, tag runtime/device metadata and benchmark P50/P95/P99 through worker plugin backends')}
        actions={
          <>
            <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
              <RefreshCw className={`size-3.5 ${loading ? 'animate-spin' : ''}`} />
              {t('Refresh')}
            </Button>
            <Button size="sm" onClick={openUploadDialog}>
              <Upload className="size-3.5" />
              {t('Upload Model')}
            </Button>
          </>
        }
      />

      <Card>
        <CardHeader className="pb-2">
          <CardTitle className="flex items-center gap-2">
            {t('Registered Models')}
            <Badge variant="secondary" className="font-mono">
              {models.length}
            </Badge>
          </CardTitle>
          <CardDescription>{t('Supports SHA-256 verification and inference latency baseline archiving')}</CardDescription>
        </CardHeader>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead className="pl-5">{t('Model Name')}</TableHead>
                <TableHead>{t('Task / Runtime')}</TableHead>
                <TableHead>{t('Stage')}</TableHead>
                <TableHead>{t('Size')}</TableHead>
                <TableHead>SHA-256</TableHead>
                <TableHead>{t('Latest Benchmark')}</TableHead>
                <TableHead className="pr-5 text-right">{t('Actions')}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {models.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={7} className="py-4">
                    <EmptyState
                      compact
                      icon={<Box />}
                      title={t('No models yet. Upload a model file to benchmark and deploy it.')}
                      action={
                        <Button size="sm" variant="outline" onClick={openUploadDialog}>
                          <Upload className="size-3.5" />
                          {t('Upload Model')}
                        </Button>
                      }
                    />
                  </TableCell>
                </TableRow>
              ) : (
                sortedModels.map((m) => {
                  const latest = m.benchmarks?.[0]
                  const stage = m.stage || 'production'
                  return (
                    <TableRow key={m.id}>
                      <TableCell className="pl-5">
                        <div className="flex flex-wrap items-center gap-1.5">
                          <span className="text-[13px] font-medium text-ink">{m.name}</span>
                          <Badge variant="outline" className="font-mono text-[9px]">
                            v{m.versionSeq ?? 1}
                          </Badge>
                        </div>
                        <div className="mt-0.5 text-[10.5px] font-mono text-ink-3">{m.id}</div>
                        {(m.trainingJobId || m.datasetVersionId || m.packId) && (
                          <div className="mt-0.5 truncate text-[10px] text-ink-3">
                            {[m.packId ? `${m.packId}${m.recipeId ? `:${m.recipeId}` : ''}` : '', m.trainingJobId, m.datasetVersionId]
                              .filter(Boolean)
                              .join(' · ')}
                          </div>
                        )}
                      </TableCell>
                      <TableCell>
                        <div className="flex flex-wrap gap-1.5">
                          <Badge variant="secondary">{t(m.task)}</Badge>
                          <Badge variant="info" className="font-mono">
                            {t(runtimeLabel(m.runtime))}
                          </Badge>
                          <Badge variant="outline" className="uppercase">
                            {m.device || 'cpu'} · {m.precision || 'fp32'}
                          </Badge>
                          {(m.artifacts ?? []).map((art, aIdx) => (
                            <Badge key={`${art.id || art.format}-${aIdx}`} variant="outline" className="font-mono text-[9px] uppercase">
                              {art.format}
                            </Badge>
                          ))}
                        </div>
                      </TableCell>
                      <TableCell>
                        <Badge
                          variant={
                            stage === 'production'
                              ? 'success'
                              : stage === 'validated'
                                ? 'info'
                                : stage === 'candidate'
                                  ? 'warning'
                                  : 'secondary'
                          }
                        >
                          {t(stage)}
                        </Badge>
                      </TableCell>
                      <TableCell className="text-xs text-ink-2 tabular-nums">
                        {formatBytes(m.sizeBytes)}
                      </TableCell>
                      <TableCell className="font-mono text-[11px] text-ink-3">
                        {m.sha256.slice(0, 12)}…
                      </TableCell>
                      <TableCell className="text-xs tabular-nums">
                        {latest ? (
                          <div>
                            <span className="text-[13px] font-semibold text-ink">
                              {formatFps(latest.fps)} FPS
                            </span>
                            <div className="mt-0.5 text-[10.5px] text-ink-3">
                              {latest.backend} · P50 {formatLatencyMs(latest.p50Ms)} · P95{' '}
                              {formatLatencyMs(latest.p95Ms)} · P99 {formatLatencyMs(latest.p99Ms)}
                            </div>
                          </div>
                        ) : (
                          <span className="text-ink-3">{t('Not benchmarked')}</span>
                        )}
                      </TableCell>
                      <TableCell className="pr-5 text-right">
                        <div className="flex flex-wrap items-center justify-end gap-1">
                          {stage === 'candidate' && (
                            <Button
                              variant="outline"
                              size="sm"
                              className="h-7 px-2 text-[11px]"
                              disabled={busyId === m.id}
                              onClick={() => void handleStage(m, 'validated')}
                            >
                              {t('Validate')}
                            </Button>
                          )}
                          {stage !== 'production' && stage !== 'archived' && (
                            <Button
                              variant="outline"
                              size="sm"
                              className="h-7 px-2 text-[11px]"
                              disabled={busyId === m.id}
                              onClick={() => void (stage === 'validated' ? handleRollback(m) : handleStage(m, 'production'))}
                            >
                              {t('Set Production')}
                            </Button>
                          )}
                          {onUseInInference && (
                            <Button
                              variant="outline"
                              size="sm"
                              className="h-7 gap-1 px-2 text-[11px]"
                              onClick={() => onUseInInference(m.id)}
                            >
                              <GitBranch className="size-3" />
                              {t('Use in Inference')}
                            </Button>
                          )}
                          <Button
                            variant="outline"
                            size="sm"
                            className="h-7 px-2 text-[11px]"
                            disabled={busyId === m.id}
                            onClick={() => void handleBenchmark(m)}
                          >
                            <Gauge className={`size-3 ${busyId === m.id ? 'animate-pulse' : ''}`} />
                            {t('Benchmark')}
                          </Button>
                          <Button
                            variant="ghost"
                            size="icon-sm"
                            className="size-7"
                            title={t('Lineage')}
                            onClick={() => void openLineage(m)}
                          >
                            <History className="h-3.5 w-3.5" />
                          </Button>
                          <Button
                            variant="ghost"
                            size="icon-sm"
                            className="size-7 text-destructive"
                            title={t('Delete')}
                            onClick={() => void handleDelete(m)}
                          >
                            <Trash2 className="h-3.5 w-3.5" />
                          </Button>
                        </div>
                      </TableCell>
                    </TableRow>
                  )
                })
              )}
            </TableBody>
          </Table>
        </CardContent>
      </Card>

      <Dialog
        open={lineageModel !== null}
        onOpenChange={(open) => {
          if (!open) {
            setLineageModel(null)
            setLineage(null)
          }
        }}
      >
        <DialogContent className="max-w-2xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('Model Lineage')} · {lineageModel?.name}</DialogTitle>
            <DialogDescription>
              {lineageModel
                ? `v${lineageModel.versionSeq ?? 1} · ${lineageModel.id} · ${t(lineageModel.stage || 'production')}`
                : ''}
            </DialogDescription>
          </DialogHeader>
          {lineageLoading ? (
            <div className="py-8 text-center text-xs text-muted-foreground">{t('Loading...')}</div>
          ) : lineage ? (
            <div className="space-y-4 text-xs">
              <div className="grid grid-cols-1 gap-2 sm:grid-cols-2">
                <div className="rounded-control bg-inset p-3 shadow-hairline">
                  <div className="text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Dataset')}
                  </div>
                  <div className="mt-1 font-medium">
                    {lineage.dataset?.name || '—'}
                  </div>
                  <div className="mt-0.5 font-mono text-[10px] text-ink-3">
                    {lineage.datasetVersion
                      ? `v${lineage.datasetVersion.version} · ${lineage.datasetVersion.sampleCount} ${t('samples')} · ${lineage.datasetVersion.status}`
                      : lineage.model.datasetVersionId || '—'}
                  </div>
                </div>
                <div className="rounded-control bg-inset p-3 shadow-hairline">
                  <div className="text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Training Job')}
                  </div>
                  <div className="mt-1 font-medium">
                    {lineage.trainingJob?.name || '—'}
                  </div>
                  <div className="mt-0.5 font-mono text-[10px] text-ink-3">
                    {lineage.trainingJob
                      ? `${lineage.trainingJob.id} · ${t(lineage.trainingJob.status)}`
                      : lineage.model.trainingJobId || '—'}
                  </div>
                </div>
              </div>
              {(lineage.model.artifacts ?? []).length > 0 && (
                <div>
                  <div className="mb-1.5 text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Artifacts')}
                  </div>
                  <div className="space-y-1.5">
                    {(lineage.model.artifacts ?? []).map((art, idx) => (
                      <div
                        key={`${art.id || art.format}-${idx}`}
                        className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2 shadow-hairline"
                      >
                        <div className="flex items-center gap-2">
                          <Badge variant="info" className="font-mono text-[9px] uppercase">
                            {art.format}
                          </Badge>
                          <span className="font-mono text-[11px]">{art.id || 'artifact'}</span>
                          <span className="text-[10px] uppercase text-ink-3">{art.precision || 'fp32'}</span>
                        </div>
                        <span className="font-mono text-[10px] text-ink-3 tabular-nums">
                          {art.sizeBytes ? formatBytes(art.sizeBytes) : ''}
                          {art.sha256 ? ` · ${art.sha256.slice(0, 10)}` : ''}
                        </span>
                      </div>
                    ))}
                  </div>
                </div>
              )}
              {lineage.model.preprocessContract && Object.keys(lineage.model.preprocessContract).length > 0 && (
                <div>
                  <div className="mb-1.5 text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Preprocess Contract')}
                  </div>
                  <div className="rounded-control bg-inset p-3 font-mono text-[11px] whitespace-pre-wrap shadow-hairline">
                    {JSON.stringify(lineage.model.preprocessContract, null, 2)}
                  </div>
                </div>
              )}
              {(lineage.evaluations ?? []).length > 0 && (
                <div>
                  <div className="mb-1.5 text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                    {t('Related Evaluations')}
                  </div>
                  <div className="space-y-1.5">
                    {(lineage.evaluations ?? []).map((ev) => (
                      <div
                        key={ev.id}
                        className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2 shadow-hairline"
                      >
                        <span className="font-mono text-[11px]">{ev.id}</span>
                        <div className="flex items-center gap-1.5">
                          <Badge
                            variant={
                              ev.status === 'succeeded'
                                ? 'success'
                                : ev.status === 'failed'
                                  ? 'destructive'
                                  : 'secondary'
                            }
                          >
                            {t(ev.status)}
                          </Badge>
                          {ev.status === 'succeeded' && ev.metrics && (
                            <span className="text-[10px] tabular-nums text-ink-3">
                              {t('Accuracy')} {(Number(ev.metrics.accuracy ?? 0) * 100).toFixed(1)}%
                            </span>
                          )}
                        </div>
                      </div>
                    ))}
                  </div>
                </div>
              )}
              <div>
                <div className="mb-1.5 text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                  {t('Versions in this Model')}
                </div>
                <div className="space-y-1.5">
                  {(lineage.versions ?? []).map((ver) => (
                    <div
                      key={ver.id}
                      className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2 shadow-hairline"
                    >
                      <span className="font-mono text-[11px]">
                        v{ver.versionSeq ?? 1} · {ver.id}
                      </span>
                      <div className="flex items-center gap-1.5">
                        <Badge
                          variant={
                            ver.stage === 'production'
                              ? 'success'
                              : ver.stage === 'validated'
                                ? 'info'
                                : ver.stage === 'candidate'
                                  ? 'warning'
                                  : 'secondary'
                          }
                        >
                          {t(ver.stage || 'production')}
                        </Badge>
                        <span className="text-[10px] text-ink-3">
                          {new Date(ver.createdAt).toLocaleString()}
                        </span>
                      </div>
                    </div>
                  ))}
                </div>
              </div>
            </div>
          ) : (
            <div className="py-8 text-center text-xs text-muted-foreground">
              {t('No lineage data')}
            </div>
          )}
        </DialogContent>
      </Dialog>

      <Dialog open={uploadOpen} onOpenChange={setUploadOpen}>
        <DialogContent className="max-w-xl">
          <DialogHeader>
            <DialogTitle>{t('Upload Model')}</DialogTitle>
            <DialogDescription>
              {t('Register a model file with runtime, device and precision metadata for manifest-driven bindings.')}
            </DialogDescription>
          </DialogHeader>

          <div className="space-y-6">
            <div className="space-y-1.5">
              <Label>{t('Model File')}</Label>
              <input
                ref={fileInputRef}
                type="file"
                className="hidden"
                onChange={(e) => handleFileSelected(e.target.files?.[0] ?? null)}
              />
              <button
                type="button"
                onClick={() => fileInputRef.current?.click()}
                className="flex w-full items-center gap-3 rounded-control border border-dashed border-line-strong/80 bg-canvas/50 px-3.5 py-3 text-left transition-colors hover:bg-hover/60 focus-visible:outline-none focus-visible:ring-2 focus-visible:ring-brand/30"
              >
                <span className="flex size-9 shrink-0 items-center justify-center rounded-control bg-surface text-ink-2 shadow-btn">
                  <FileUp className="size-4" />
                </span>
                <span className="min-w-0 flex-1">
                  <span className="block truncate text-[13px] font-medium text-ink">
                    {file ? file.name : t('Choose a model file')}
                  </span>
                  <span className="mt-0.5 block text-[11.5px] text-ink-3">
                    {file
                      ? `${formatBytes(file.size)} · ${t('click to replace')}`
                      : t('Supports .onnx, .xml/.bin, .engine, .pt and other model artifacts')}
                  </span>
                </span>
              </button>
            </div>

            <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
              <div className="space-y-1.5">
                <Label htmlFor="model-name">{t('Model Name')}</Label>
                <Input
                  id="model-name"
                  value={name}
                  onChange={(e) => setName(e.target.value)}
                  placeholder="yolov8n.onnx"
                />
              </div>
              <div className="space-y-1.5">
                <Label htmlFor="model-task">{t('Task')}</Label>
                <Input
                  id="model-task"
                  value={task}
                  onChange={(e) => setTask(e.target.value)}
                  placeholder="detect / classify / segment"
                />
              </div>
              <div className="space-y-1.5">
                <Label>{t('Runtime / Backend')}</Label>
                <Select value={runtime} onValueChange={setRuntime}>
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    {RUNTIMES.map((r) => (
                      <SelectItem key={r.id} value={r.id}>
                        {t(r.label)}
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
              {runtime === 'other' && (
                <div className="space-y-1.5">
                  <Label htmlFor="custom-runtime">{t('Custom Runtime ID')}</Label>
                  <Input
                    id="custom-runtime"
                    value={customRuntime}
                    onChange={(e) => setCustomRuntime(e.target.value)}
                    placeholder="my_runtime"
                  />
                </div>
              )}
              <div className="space-y-1.5">
                <Label>{t('Device')}</Label>
                <Select value={device} onValueChange={setDevice}>
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    {DEVICES.map((d) => (
                      <SelectItem key={d} value={d}>
                        {d.toUpperCase()}
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
              <div className="space-y-1.5">
                <Label>{t('Precision')}</Label>
                <Select value={precision} onValueChange={setPrecision}>
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    {PRECISIONS.map((p) => (
                      <SelectItem key={p} value={p}>
                        {p.toUpperCase()}
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
            </div>
          </div>

          <DialogFooter>
            <Button variant="outline" onClick={() => setUploadOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button onClick={handleUpload} disabled={uploading || !file}>
              <Upload className="size-3.5" />
              {uploading ? t('Uploading...') : t('Upload Model')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
    </div>
  )
}
