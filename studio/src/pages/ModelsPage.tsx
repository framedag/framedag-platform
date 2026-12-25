// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useState } from 'react'
import { Gauge, Trash2, Upload } from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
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

export function ModelsPage() {
  const { t } = useI18n()
  const [models, setModels] = useState<ModelInfo[]>([])
  const [busyId, setBusyId] = useState<string | null>(null)
  const [uploading, setUploading] = useState(false)

  const load = useCallback(async () => {
    try {
      setModels(await fetchModels())
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load models'))
    }
  }, [t])

  useEffect(() => {
    void load()
  }, [load])

  const handleUpload = (file: File | null) => {
    if (!file) return
    setUploading(true)
    const reader = new FileReader()
    reader.onload = async () => {
      try {
        const res = String(reader.result ?? '')
        const b64 = res.includes(',') ? res.split(',')[1] : res
        await uploadModel({
          name: file.name,
          task: 'detect',
          framework: 'onnx',
          runtime: 'onnxruntime',
          device: 'cpu',
          precision: 'fp32',
          contentBase64: b64,
        })
        toast.success(t('Model uploaded: {name}', { name: file.name }))
        await load()
      } catch (err) {
        toast.error(err instanceof Error ? err.message : t('Upload failed'))
      } finally {
        setUploading(false)
      }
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
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">{t('Model Library')}</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            {t('Upload ONNX models and benchmark P50/P95/P99 on ONNX Runtime / TensorRT / OpenVINO backends')}
          </p>
        </div>
        <label className="cursor-pointer">
          <input
            type="file"
            accept=".onnx"
            className="hidden"
            disabled={uploading}
            onChange={(e) => handleUpload(e.target.files?.[0] ?? null)}
          />
          <span className="inline-flex h-9 items-center rounded-md bg-primary px-4 text-sm font-medium text-primary-foreground hover:bg-primary/90">
            <Upload className="h-4 w-4 mr-2" />
            {uploading ? t('Uploading...') : t('Upload .onnx Model')}
          </span>
        </label>
      </div>

      <Card>
        <CardHeader className="pb-3">
          <CardTitle className="text-base">{t('Registered Models')} ({models.length})</CardTitle>
          <CardDescription>{t('Supports SHA-256 verification and inference latency baseline archiving')}</CardDescription>
        </CardHeader>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{t('Model Name')}</TableHead>
                <TableHead>{t('Task / Runtime')}</TableHead>
                <TableHead>{t('Size')}</TableHead>
                <TableHead>SHA-256</TableHead>
                <TableHead>{t('Latest Benchmark')}</TableHead>
                <TableHead className="text-right">{t('Actions')}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {models.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={6} className="text-center text-muted-foreground py-10">
                    {t('No models yet. Use the top-right button to upload an .onnx file.')}
                  </TableCell>
                </TableRow>
              ) : (
                models.map((m) => {
                  const latest = m.benchmarks?.[0]
                  return (
                    <TableRow key={m.id}>
                      <TableCell className="font-medium">
                        {m.name}
                        <div className="text-[11px] font-mono text-muted-foreground">{m.id}</div>
                      </TableCell>
                      <TableCell>
                        <div className="flex flex-wrap gap-1.5">
                          <Badge variant="secondary">{m.task}</Badge>
                          <Badge variant="outline" className="uppercase">
                            {m.runtime || 'onnxruntime'}
                          </Badge>
                          <Badge variant="outline" className="uppercase">
                            {m.device || 'cpu'} · {m.precision || 'fp32'}
                          </Badge>
                        </div>
                      </TableCell>
                      <TableCell className="tabular-nums text-xs">
                        {(m.sizeBytes / 1024).toFixed(1)} KB
                      </TableCell>
                      <TableCell className="font-mono text-[11px] text-muted-foreground">
                        {m.sha256.slice(0, 12)}…
                      </TableCell>
                      <TableCell className="text-xs tabular-nums">
                        {latest ? (
                          <div>
                            <span className="font-semibold">{latest.fps.toFixed(1)} FPS</span>
                            <div className="text-[11px] text-muted-foreground">
                              {latest.backend} · P50 {latest.p50Ms.toFixed(2)}ms · P95{' '}
                              {latest.p95Ms.toFixed(2)}ms · P99 {latest.p99Ms.toFixed(2)}ms
                            </div>
                          </div>
                        ) : (
                          <span className="text-muted-foreground">{t('Not benchmarked')}</span>
                        )}
                      </TableCell>
                      <TableCell className="text-right space-x-1.5">
                        <Button
                          variant="outline"
                          size="sm"
                          disabled={busyId === m.id}
                          onClick={() => void handleBenchmark(m)}
                        >
                          <Gauge className="h-3.5 w-3.5 mr-1" />
                          {busyId === m.id ? t('Benchmarking...') : t('Benchmark')}
                        </Button>
                        <Button
                          variant="ghost"
                          size="icon"
                          className="h-8 w-8 text-destructive"
                          onClick={() => void handleDelete(m)}
                        >
                          <Trash2 className="h-3.5 w-3.5" />
                        </Button>
                      </TableCell>
                    </TableRow>
                  )
                })
              )}
            </TableBody>
          </Table>
        </CardContent>
      </Card>
    </div>
  )
}
