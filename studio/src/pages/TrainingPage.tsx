import { useCallback, useEffect, useMemo, useState } from 'react'
import { Ban, Database, GraduationCap, Play, Plus, RefreshCw, Trash2 } from 'lucide-react'
import { toast } from 'sonner'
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
  createTrainingJob,
  deleteDataset,
  fetchDatasets,
  fetchTrainingJobs,
} from '@/lib/api'
import type { DatasetInfo, TrainingJobInfo } from '@/lib/types'

function fmtTime(ms?: number) {
  if (!ms) return '-'
  return new Date(ms).toLocaleString()
}

function jobBadgeVariant(status: string): 'default' | 'secondary' | 'destructive' | 'outline' {
  if (status === 'succeeded') return 'default'
  if (status === 'failed') return 'destructive'
  if (status === 'running') return 'secondary'
  return 'outline'
}

export function TrainingPage() {
  const [datasets, setDatasets] = useState<DatasetInfo[]>([])
  const [jobs, setJobs] = useState<TrainingJobInfo[]>([])
  const [loading, setLoading] = useState(false)
  const [datasetOpen, setDatasetOpen] = useState(false)
  const [dsName, setDsName] = useState('')
  const [dsDescription, setDsDescription] = useState('')
  const [dsLabels, setDsLabels] = useState('ok,ng')
  const [files, setFiles] = useState<Array<{ file: File; label: string }>>([])
  const [selectedDatasetId, setSelectedDatasetId] = useState('')
  const [modelName, setModelName] = useState('trained-classifier')
  const [epochs, setEpochs] = useState(8)
  const [batchSize, setBatchSize] = useState(8)
  const [inputSize, setInputSize] = useState(32)
  const [learningRate, setLearningRate] = useState(0.003)
  const [valRatio, setValRatio] = useState(0.25)
  const [seed, setSeed] = useState(42)
  const [device, setDevice] = useState('auto')
  const [submitting, setSubmitting] = useState(false)
  const [detailJob, setDetailJob] = useState<TrainingJobInfo | null>(null)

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
      if (ds.length > 0 && !ds.some((d) => d.id === selectedDatasetId)) {
        setSelectedDatasetId(ds[0].id)
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载训练数据失败')
    } finally {
      setLoading(false)
    }
  }, [selectedDatasetId])

  useEffect(() => {
    void load()
  }, [load])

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
      toast.error('请输入数据集名称')
      return
    }
    if (labels.length < 2) {
      toast.error('至少需要两个标签')
      return
    }
    if (files.length < 2) {
      toast.error('请至少选择 2 张图片')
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
              reader.onerror = () => reject(new Error('读取图片失败'))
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
      toast.success(`数据集已创建（${samples.length} 个样本）`)
      setDatasetOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '创建数据集失败')
    } finally {
      setSubmitting(false)
    }
  }

  const handleDatasetDelete = async (ds: DatasetInfo) => {
    try {
      await deleteDataset(ds.id)
      toast.success(`已删除数据集 ${ds.name}`)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '删除失败')
    }
  }

  const handleCreateJob = async () => {
    if (!selectedDatasetId) {
      toast.error('请先选择数据集')
      return
    }
    setSubmitting(true)
    try {
      const job = await createTrainingJob({
        name: `${modelName || 'classifier'} 训练`,
        datasetId: selectedDatasetId,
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
      toast.success(`训练任务已提交: ${job.id}`)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '提交训练任务失败')
    } finally {
      setSubmitting(false)
    }
  }

  const handleCancelJob = async (job: TrainingJobInfo) => {
    try {
      await cancelTrainingJob(job.id)
      toast.success('已请求取消训练任务')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '取消失败')
    }
  }

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight flex items-center gap-2">
            <GraduationCap className="h-6 w-6" /> 训练工作流
          </h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            数据集 → LibTorch 分类模型训练 → 指标/模型注册 → 部署为 torch.classifier 推理工作流
          </p>
        </div>
        <div className="flex items-center gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" /> 刷新
          </Button>
          <Button size="sm" onClick={openDatasetDialog}>
            <Plus className="h-3.5 w-3.5 mr-1.5" /> 新建数据集
          </Button>
        </div>
      </div>

      <div className="grid grid-cols-1 gap-4 xl:grid-cols-12">
        <Card className="xl:col-span-5">
          <CardHeader className="pb-3">
            <CardTitle className="text-base flex items-center gap-2">
              <Database className="h-4 w-4" /> 数据集 ({datasets.length})
            </CardTitle>
            <CardDescription>当前实现支持图像分类数据集（图像 + 标签）</CardDescription>
          </CardHeader>
          <CardContent className="p-0">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>名称</TableHead>
                  <TableHead>标签</TableHead>
                  <TableHead className="text-right">样本</TableHead>
                  <TableHead className="w-[60px]" />
                </TableRow>
              </TableHeader>
              <TableBody>
                {datasets.map((ds) => (
                  <TableRow
                    key={ds.id}
                    className={selectedDatasetId === ds.id ? 'bg-muted/50 cursor-pointer' : 'cursor-pointer'}
                    onClick={() => setSelectedDatasetId(ds.id)}
                  >
                    <TableCell>
                      <div className="text-xs font-medium">{ds.name}</div>
                      <div className="font-mono text-[10px] text-muted-foreground">{ds.id}</div>
                    </TableCell>
                    <TableCell className="text-xs">{(ds.labels ?? []).join(', ')}</TableCell>
                    <TableCell className="text-right text-xs tabular-nums">{ds.sampleCount ?? 0}</TableCell>
                    <TableCell>
                      <Button
                        variant="ghost"
                        size="icon"
                        className="h-7 w-7 text-destructive"
                        onClick={(e) => {
                          e.stopPropagation()
                          void handleDatasetDelete(ds)
                        }}
                      >
                        <Trash2 className="h-3.5 w-3.5" />
                      </Button>
                    </TableCell>
                  </TableRow>
                ))}
                {datasets.length === 0 && (
                  <TableRow>
                    <TableCell colSpan={4} className="text-center text-xs text-muted-foreground py-8">
                      暂无数据集，请先新建数据集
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
              <Play className="h-4 w-4" /> 新建 LibTorch 训练任务
            </CardTitle>
            <CardDescription>
              训练完成后模型自动注册到模型库，可在流程编排中使用 torch.classifier 节点
            </CardDescription>
          </CardHeader>
          <CardContent className="space-y-4">
            <div className="grid grid-cols-2 gap-3 md:grid-cols-4">
              <div className="col-span-2 space-y-1.5">
                <Label className="text-xs">数据集</Label>
                <select
                  className="h-8 w-full rounded-md border border-input bg-background px-2 text-xs"
                  value={selectedDatasetId}
                  onChange={(e) => setSelectedDatasetId(e.target.value)}
                >
                  <option value="">选择数据集...</option>
                  {datasets.map((ds) => (
                    <option key={ds.id} value={ds.id}>
                      {ds.name} ({ds.sampleCount ?? 0})
                    </option>
                  ))}
                </select>
              </div>
              <div className="col-span-2 space-y-1.5">
                <Label className="text-xs">模型名称</Label>
                <Input value={modelName} onChange={(e) => setModelName(e.target.value)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">Epochs</Label>
                <Input type="number" value={epochs} onChange={(e) => setEpochs(Number(e.target.value) || 1)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">Batch Size</Label>
                <Input type="number" value={batchSize} onChange={(e) => setBatchSize(Number(e.target.value) || 1)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">输入尺寸</Label>
                <Input type="number" value={inputSize} onChange={(e) => setInputSize(Number(e.target.value) || 8)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">学习率</Label>
                <Input type="number" step="any" value={learningRate} onChange={(e) => setLearningRate(Number(e.target.value) || 0.001)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">验证集比例</Label>
                <Input type="number" step="0.05" min="0" max="0.8" value={valRatio} onChange={(e) => setValRatio(Number(e.target.value))} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">随机种子</Label>
                <Input type="number" value={seed} onChange={(e) => setSeed(Number(e.target.value) || 0)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">训练设备</Label>
                <select
                  className="h-8 w-full rounded-md border border-input bg-background px-2 text-xs"
                  value={device}
                  onChange={(e) => setDevice(e.target.value)}
                >
                  <option value="auto">auto (优先 GPU)</option>
                  <option value="cuda">CUDA GPU</option>
                  <option value="cpu">CPU</option>
                </select>
              </div>
            </div>
            <div className="flex justify-end">
              <Button size="sm" onClick={() => void handleCreateJob()} disabled={submitting || !selectedDatasetId}>
                <Play className="h-3.5 w-3.5 mr-1.5" /> 提交训练任务
              </Button>
            </div>
            <div className="rounded-md border bg-muted/30 p-3 text-[11px] text-muted-foreground">
              默认训练工作流：dataset.version → dataset.split → torch.classifier / torch.cross_entropy /
              torch.adamw → train.fit → torch.evaluate → model.register
            </div>
          </CardContent>
        </Card>
      </div>

      <Card>
        <CardHeader className="pb-3">
          <CardTitle className="text-base">训练任务 ({jobs.length})</CardTitle>
          <CardDescription>由独立 framedag_trainer 进程使用 LibTorch 执行，自动刷新进度</CardDescription>
        </CardHeader>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>任务</TableHead>
                <TableHead>状态</TableHead>
                <TableHead>进度</TableHead>
                <TableHead>指标</TableHead>
                <TableHead>模型</TableHead>
                <TableHead className="w-[100px]" />
              </TableRow>
            </TableHeader>
            <TableBody>
              {jobs.map((job) => {
                const p = job.progress ?? {}
                const m = job.metrics ?? {}
                return (
                  <TableRow key={job.id} className="cursor-pointer" onClick={() => setDetailJob(job)}>
                    <TableCell>
                      <div className="text-xs font-medium">{job.name}</div>
                      <div className="font-mono text-[10px] text-muted-foreground">{job.id}</div>
                      {job.error && <div className="text-[10px] text-destructive mt-0.5">{job.error}</div>}
                    </TableCell>
                    <TableCell>
                      <Badge variant={jobBadgeVariant(job.status)} className="text-[10px]">
                        {job.status}
                      </Badge>
                    </TableCell>
                    <TableCell className="text-xs tabular-nums">
                      {p.epoch ?? 0}/{p.totalEpochs ?? '-'}
                      {typeof p.trainLoss === 'number' && (
                        <div className="text-[10px] text-muted-foreground">
                          loss {p.trainLoss.toFixed(4)}
                        </div>
                      )}
                    </TableCell>
                    <TableCell className="text-xs tabular-nums">
                      {typeof m.valAccuracy === 'number' ? (
                        <span>val acc {(m.valAccuracy * 100).toFixed(1)}%</span>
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
                          <Ban className="h-3 w-3 mr-1" /> 取消
                        </Button>
                      )}
                    </TableCell>
                  </TableRow>
                )
              })}
              {jobs.length === 0 && (
                <TableRow>
                  <TableCell colSpan={6} className="text-center text-xs text-muted-foreground py-8">
                    暂无训练任务
                  </TableCell>
                </TableRow>
              )}
            </TableBody>
          </Table>
        </CardContent>
      </Card>

      <Dialog open={datasetOpen} onOpenChange={setDatasetOpen}>
        <DialogContent className="max-w-2xl">
          <DialogHeader>
            <DialogTitle>新建分类数据集</DialogTitle>
            <DialogDescription>上传图像并为每张图像指定标签</DialogDescription>
          </DialogHeader>
          <div className="space-y-3">
            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">数据集名称</Label>
                <Input value={dsName} onChange={(e) => setDsName(e.target.value)} className="h-8 text-xs" />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">标签（逗号分隔）</Label>
                <Input value={dsLabels} onChange={(e) => setDsLabels(e.target.value)} className="h-8 text-xs" />
              </div>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">描述</Label>
              <Input value={dsDescription} onChange={(e) => setDsDescription(e.target.value)} className="h-8 text-xs" />
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">选择图像文件</Label>
              <input
                type="file"
                accept="image/*"
                multiple
                className="block w-full text-xs"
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
                      className="h-7 rounded border border-input bg-background px-1 text-[11px]"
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
                  <div className="text-[11px] text-muted-foreground py-8 text-center">尚未选择图片</div>
                )}
              </div>
            </ScrollArea>
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setDatasetOpen(false)}>
              取消
            </Button>
            <Button onClick={() => void handleDatasetSubmit()} disabled={submitting}>
              {submitting ? '创建中...' : '创建数据集'}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      <Dialog open={detailJob !== null} onOpenChange={(open) => !open && setDetailJob(null)}>
        <DialogContent className="max-w-3xl">
          <DialogHeader>
            <DialogTitle>训练任务详情 · {detailJob?.name}</DialogTitle>
            <DialogDescription>
              {detailJob?.id} · {detailJob?.status}
              {detailJob?.modelId ? ` · 模型 ${detailJob.modelId}` : ''}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-3">
            <div className="rounded-md border bg-muted/30 p-3 text-xs font-mono whitespace-pre-wrap">
              {JSON.stringify(detailJob?.metrics ?? {}, null, 2)}
            </div>
            <div className="space-y-1">
              <Label className="text-xs">日志</Label>
              <ScrollArea className="h-[220px] rounded-md border bg-zinc-950 p-3">
                <pre className="text-[11px] font-mono text-zinc-200 whitespace-pre-wrap">
                  {detailJob?.logs || '暂无日志'}
                </pre>
              </ScrollArea>
            </div>
            <div className="space-y-1">
              <Label className="text-xs">输出目录</Label>
              <div className="font-mono text-[11px] text-muted-foreground break-all">
                {detailJob?.outputDir || '-'}
              </div>
              <div className="text-[11px] text-muted-foreground">
                创建 {fmtTime(detailJob?.createdAt)} · 开始 {fmtTime(detailJob?.startedAt)} · 结束{' '}
                {fmtTime(detailJob?.finishedAt)}
              </div>
            </div>
          </div>
        </DialogContent>
      </Dialog>
    </div>
  )
}
