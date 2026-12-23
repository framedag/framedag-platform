import { useCallback, useEffect, useState } from 'react'
import { Check, Download, Flag, PlusCircle, RefreshCw, X } from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import {
  exportHardExamples,
  fetchAuthedBlobUrl,
  fetchEvents,
  fetchHardExamples,
  submitEventFeedback,
} from '@/lib/api'
import type { HardExampleInfo, FrameDAGEventInfo } from '@/lib/types'

function AuthedImage({ path, alt, className }: { path: string; alt: string; className?: string }) {
  const [url, setUrl] = useState<string>('')
  useEffect(() => {
    let active = true
    let created = ''
    void fetchAuthedBlobUrl(path)
      .then((u) => {
        created = u
        if (active) setUrl(u)
      })
      .catch(() => {})
    return () => {
      active = false
      if (created) URL.revokeObjectURL(created)
    }
  }, [path])
  if (!url) return <div className={`bg-muted/60 animate-pulse ${className ?? ''}`} />
  return <img src={url} alt={alt} className={className} />
}

export function EventsAndDataPage() {
  const [events, setEvents] = useState<FrameDAGEventInfo[]>([])
  const [hardExamples, setHardExamples] = useState<HardExampleInfo[]>([])
  const [exporting, setExporting] = useState(false)

  const load = useCallback(async () => {
    try {
      const [evs, hxs] = await Promise.all([fetchEvents(100), fetchHardExamples(120)])
      setEvents(evs)
      setHardExamples(hxs)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载事件/难例失败')
    }
  }, [])

  useEffect(() => {
    void load()
  }, [load])

  const handleFeedback = async (
    eventId: string,
    fb: 'confirm' | 'false_positive' | 'add_hard_example',
  ) => {
    try {
      await submitEventFeedback(eventId, fb)
      toast.success(fb === 'add_hard_example' ? '已加入难例数据集' : '反馈已记录')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '提交反馈失败')
    }
  }

  const handleExport = async (fmt: 'yolo' | 'coco') => {
    setExporting(true)
    try {
      const blob = await exportHardExamples(fmt)
      const url = URL.createObjectURL(blob)
      const a = document.createElement('a')
      a.href = url
      a.download = `framedag_${fmt}.zip`
      a.click()
      URL.revokeObjectURL(url)
      toast.success(`已导出 ${fmt.toUpperCase()} 数据集 ZIP`)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '导出失败')
    } finally {
      setExporting(false)
    }
  }

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">告警与难例闭环</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            审核推理事件、标注误报，一键导出 YOLO / COCO 格式训练数据包
          </p>
        </div>
        <div className="flex gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            刷新
          </Button>
          <Button
            variant="outline"
            size="sm"
            disabled={exporting}
            onClick={() => void handleExport('yolo')}
          >
            <Download className="h-3.5 w-3.5 mr-1.5" />
            导出 YOLO ZIP
          </Button>
          <Button size="sm" disabled={exporting} onClick={() => void handleExport('coco')}>
            <Download className="h-3.5 w-3.5 mr-1.5" />
            导出 COCO ZIP
          </Button>
        </div>
      </div>

      <Tabs defaultValue="events">
        <TabsList>
          <TabsTrigger value="events">告警事件 ({events.length})</TabsTrigger>
          <TabsTrigger value="hard">难例库 ({hardExamples.length})</TabsTrigger>
        </TabsList>

        <TabsContent value="events" className="mt-4">
          {events.length === 0 ? (
            <Card>
              <CardContent className="py-10 text-center text-sm text-muted-foreground">
                暂无告警事件，启动流水线后将自动推送事件快照。
              </CardContent>
            </Card>
          ) : (
            <div className="grid grid-cols-1 gap-4 md:grid-cols-2 lg:grid-cols-3">
              {events.map((ev) => (
                <Card key={ev.id} className="overflow-hidden">
                  {ev.hasSnapshot && (
                    <AuthedImage
                      path={`/v1/events/${encodeURIComponent(ev.id)}/snapshot`}
                      alt={ev.label}
                      className="h-40 w-full object-cover bg-zinc-950"
                    />
                  )}
                  <CardHeader className="pb-2 pt-3">
                    <div className="flex items-center justify-between">
                      <CardTitle className="text-sm flex items-center gap-1.5">
                        <Flag className="h-3.5 w-3.5 text-amber-500" />
                        {ev.label || ev.kind}
                      </CardTitle>
                      <Badge variant={ev.isHardExample ? 'default' : 'outline'} className="text-[10px]">
                        {ev.kind}
                      </Badge>
                    </div>
                    <CardDescription className="text-[11px] font-mono tabular-nums">
                      置信度 {(ev.confidence * 100).toFixed(1)}% ·{' '}
                      {new Date(ev.timestampMs).toLocaleTimeString()}
                    </CardDescription>
                  </CardHeader>
                  <CardContent className="flex flex-wrap gap-1.5 pt-0">
                    <Button
                      size="sm"
                      variant={ev.feedback === 'confirm' ? 'default' : 'outline'}
                      className="h-7 text-xs"
                      onClick={() => void handleFeedback(ev.id, 'confirm')}
                    >
                      <Check className="h-3 w-3 mr-1" />
                      确认
                    </Button>
                    <Button
                      size="sm"
                      variant={ev.feedback === 'false_positive' ? 'destructive' : 'outline'}
                      className="h-7 text-xs"
                      onClick={() => void handleFeedback(ev.id, 'false_positive')}
                    >
                      <X className="h-3 w-3 mr-1" />
                      误报
                    </Button>
                    <Button
                      size="sm"
                      variant="secondary"
                      className="h-7 text-xs"
                      onClick={() => void handleFeedback(ev.id, 'add_hard_example')}
                    >
                      <PlusCircle className="h-3 w-3 mr-1" />
                      加难例
                    </Button>
                  </CardContent>
                </Card>
              ))}
            </div>
          )}
        </TabsContent>

        <TabsContent value="hard" className="mt-4">
          {hardExamples.length === 0 ? (
            <Card>
              <CardContent className="py-10 text-center text-sm text-muted-foreground">
                暂无难例样本，可从「告警事件」点击「加难例」或通过 `sink.hard_example` 自动回流。
              </CardContent>
            </Card>
          ) : (
            <div className="grid grid-cols-1 gap-4 sm:grid-cols-2 md:grid-cols-3 lg:grid-cols-4">
              {hardExamples.map((hx) => (
                <Card key={hx.id} className="overflow-hidden">
                  <AuthedImage
                    path={`/v1/hard-examples/${encodeURIComponent(hx.id)}/image`}
                    alt={hx.label}
                    className="h-36 w-full object-cover bg-zinc-950"
                  />
                  <CardContent className="p-3 space-y-1">
                    <div className="flex items-center justify-between">
                      <span className="text-xs font-semibold truncate">{hx.label}</span>
                      <Badge variant="secondary" className="text-[10px]">
                        {hx.status}
                      </Badge>
                    </div>
                    <div className="text-[11px] font-mono text-muted-foreground tabular-nums">
                      {(hx.confidence * 100).toFixed(1)}% · {hx.imageWidth}×{hx.imageHeight}
                    </div>
                  </CardContent>
                </Card>
              ))}
            </div>
          )}
        </TabsContent>
      </Tabs>
    </div>
  )
}
