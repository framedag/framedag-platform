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
import type { ModelInfo } from '@/lib/types'

export function ModelsPage() {
  const [models, setModels] = useState<ModelInfo[]>([])
  const [busyId, setBusyId] = useState<string | null>(null)
  const [uploading, setUploading] = useState(false)

  const load = useCallback(async () => {
    try {
      setModels(await fetchModels())
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载模型列表失败')
    }
  }, [])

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
          contentBase64: b64,
        })
        toast.success(`模型已上传: ${file.name}`)
        await load()
      } catch (err) {
        toast.error(err instanceof Error ? err.message : '上传失败')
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
      toast.success(`压测完成: ${bm.fps.toFixed(1)} FPS (P95 ${bm.p95Ms.toFixed(2)} ms)`)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '基准压测失败')
    } finally {
      setBusyId(null)
    }
  }

  const handleDelete = async (m: ModelInfo) => {
    try {
      await deleteModel(m.id)
      toast.success(`已删除模型 ${m.name}`)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '删除失败')
    }
  }

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">模型库</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            上传 ONNX 模型并选择 ONNX Runtime / TensorRT / OpenVINO 后端执行 P50/P95/P99 基准测试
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
            {uploading ? '上传中...' : '上传 .onnx 模型'}
          </span>
        </label>
      </div>

      <Card>
        <CardHeader className="pb-3">
          <CardTitle className="text-base">已注册模型 ({models.length})</CardTitle>
          <CardDescription>支持 SHA-256 校验与推理耗时基线归档</CardDescription>
        </CardHeader>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>模型名称</TableHead>
                <TableHead>任务 / 运行时</TableHead>
                <TableHead>大小</TableHead>
                <TableHead>SHA-256</TableHead>
                <TableHead>最新基准</TableHead>
                <TableHead className="text-right">操作</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {models.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={6} className="text-center text-muted-foreground py-10">
                    暂无模型，点击右上角上传 `.onnx` 文件。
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
                          <span className="text-muted-foreground">未压测</span>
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
                          {busyId === m.id ? '压测中...' : '压测'}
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
