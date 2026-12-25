// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useRef, useState } from 'react'
import { Box, FileUp, Gauge, RefreshCw, Trash2, Upload } from 'lucide-react'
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
import { benchmarkModel, deleteModel, fetchModels, uploadModel } from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type { ModelInfo } from '@/lib/types'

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

export function ModelsPage() {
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
      const backend = m.runtime && m.runtime !== 'onnxruntime' ? m.runtime : (m.device || 'cpu')
      const bm = await benchmarkModel(m.id, {
        backend,
        inputWidth: 64,
        inputHeight: 64,
        warmupRuns: 3,
        benchmarkRuns: 10,
      })
      toast.success(t('Benchmark complete: {fps} FPS (P95 {p95} ms)', { fps: bm.fps.toFixed(1), p95: bm.p95Ms.toFixed(2) }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Benchmark failed'))
    } finally {
      setBusyId(null)
    }
  }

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
    <div className="space-y-5">
      <PageHeader
        title={t('Model Library')}
        description={t('Upload models, tag runtime/device metadata and benchmark P50/P95/P99 through worker plugin backends')}
        icon={<Box />}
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
                <TableHead>{t('Size')}</TableHead>
                <TableHead>SHA-256</TableHead>
                <TableHead>{t('Latest Benchmark')}</TableHead>
                <TableHead className="pr-5 text-right">{t('Actions')}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {models.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={6} className="py-4">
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
                models.map((m) => {
                  const latest = m.benchmarks?.[0]
                  return (
                    <TableRow key={m.id}>
                      <TableCell className="pl-5">
                        <div className="text-[13px] font-medium text-ink">{m.name}</div>
                        <div className="mt-0.5 text-[10.5px] font-mono text-ink-3">{m.id}</div>
                      </TableCell>
                      <TableCell>
                        <div className="flex flex-wrap gap-1.5">
                          <Badge variant="secondary">{m.task}</Badge>
                          <Badge variant="info" className="font-mono">
                            {runtimeLabel(m.runtime)}
                          </Badge>
                          <Badge variant="outline" className="uppercase">
                            {m.device || 'cpu'} · {m.precision || 'fp32'}
                          </Badge>
                        </div>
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
                              {latest.fps.toFixed(1)} FPS
                            </span>
                            <div className="mt-0.5 text-[10.5px] text-ink-3">
                              {latest.backend} · P50 {latest.p50Ms.toFixed(2)}ms · P95{' '}
                              {latest.p95Ms.toFixed(2)}ms · P99 {latest.p99Ms.toFixed(2)}ms
                            </div>
                          </div>
                        ) : (
                          <span className="text-ink-3">{t('Not benchmarked')}</span>
                        )}
                      </TableCell>
                      <TableCell className="pr-5 text-right">
                        <div className="inline-flex items-center gap-1">
                          <Button
                            variant="outline"
                            size="sm"
                            className="h-7 px-2 text-[11px]"
                            disabled={busyId === m.id}
                            onClick={() => void handleBenchmark(m)}
                          >
                            <Gauge className={`size-3 ${busyId === m.id ? 'animate-pulse' : ''}`} />
                            {busyId === m.id ? t('Benchmarking...') : t('Benchmark')}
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

      <Dialog open={uploadOpen} onOpenChange={setUploadOpen}>
        <DialogContent className="max-w-xl">
          <DialogHeader>
            <DialogTitle>{t('Upload Model')}</DialogTitle>
            <DialogDescription>
              {t('Register a model file with runtime, device and precision metadata for manifest-driven bindings.')}
            </DialogDescription>
          </DialogHeader>

          <div className="space-y-4">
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
