import { useCallback, useEffect, useMemo, useState } from 'react'
import { Check, Cuboid, Download, Flag, Gauge, PlusCircle, RefreshCw, Send, Trash2, Webhook, X } from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import {
  createEventSubscription,
  deleteEventSubscription,
  exportHardExamples,
  fetchAuthedBlobUrl,
  fetchEventDeliveries,
  fetchEventStats,
  fetchEventSubscriptions,
  fetchEventsPage,
  fetchHardExamples,
  submitEventFeedback,
  testEventSubscription,
  updateEventSubscription,
} from '@/lib/api'
import type {
  EventDeliveryInfo,
  EventFilters,
  EventStats,
  EventStatsGroupRow,
  EventSubscriptionInfo,
  FrameDAGEventInfo,
  HardExampleInfo,
} from '@/lib/types'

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

function StatBars({
  title,
  rows,
  labelKey,
  valueKey = 'count',
}: {
  title: string
  rows: EventStatsGroupRow[]
  labelKey: string
  valueKey?: string
}) {
  const rec = (row: EventStatsGroupRow) => row as unknown as Record<string, unknown>
  const max = Math.max(1, ...rows.map((r) => Number(rec(r)[valueKey] ?? 0)))
  return (
    <Card>
      <CardHeader className="pb-2">
        <CardTitle className="text-sm">{title}</CardTitle>
      </CardHeader>
      <CardContent className="space-y-2">
        {rows.length === 0 && <div className="text-xs text-muted-foreground">暂无数据</div>}
        {rows.slice(0, 10).map((row, idx) => {
          const rr = rec(row)
          const label = String(rr[labelKey] ?? row.eventType ?? row.label ?? row.nodeId ?? '—')
          const value = Number(rr[valueKey] ?? 0)
          return (
            <div key={`${label}-${idx}`} className="space-y-1">
              <div className="flex items-center justify-between gap-2 text-xs">
                <span className="truncate font-mono">{label || '—'}</span>
                <span className="tabular-nums text-muted-foreground">{value}</span>
              </div>
              <div className="h-1.5 rounded bg-muted overflow-hidden">
                <div
                  className="h-full rounded bg-primary"
                  style={{ width: `${Math.max(4, (value / max) * 100)}%` }}
                />
              </div>
            </div>
          )
        })}
      </CardContent>
    </Card>
  )
}

interface EventsAndDataPageProps {
  onOpen3D?: (eventId: string) => void
}

export function EventsAndDataPage({ onOpen3D }: EventsAndDataPageProps) {
  const [events, setEvents] = useState<FrameDAGEventInfo[]>([])
  const [totalEvents, setTotalEvents] = useState(0)
  const [hardExamples, setHardExamples] = useState<HardExampleInfo[]>([])
  const [stats, setStats] = useState<EventStats | null>(null)
  const [subscriptions, setSubscriptions] = useState<EventSubscriptionInfo[]>([])
  const [deliveries, setDeliveries] = useState<EventDeliveryInfo[]>([])
  const [exporting, setExporting] = useState(false)
  const [filters, setFilters] = useState<EventFilters>({ limit: 100 })

  const [subName, setSubName] = useState('')
  const [subUrl, setSubUrl] = useState('')
  const [subSecret, setSubSecret] = useState('')
  const [subTypes, setSubTypes] = useState('inference.*,algorithm.*,quality.*,rule.*')

  const load = useCallback(async () => {
    try {
      const [page, hxs, st, subs, dels] = await Promise.all([
        fetchEventsPage(filters),
        fetchHardExamples(120),
        fetchEventStats(filters),
        fetchEventSubscriptions(),
        fetchEventDeliveries({ limit: 30 }),
      ])
      setEvents(page.events)
      setTotalEvents(page.total)
      setHardExamples(hxs)
      setStats(st)
      setSubscriptions(subs)
      setDeliveries(dels)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载事件/难例失败')
    }
  }, [filters])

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

  const handleCreateSubscription = async () => {
    if (!subName.trim() || !subUrl.trim()) {
      toast.error('请填写 Webhook 名称和 URL')
      return
    }
    try {
      const types = subTypes
        .split(',')
        .map((s) => s.trim())
        .filter(Boolean)
      await createEventSubscription({
        name: subName.trim(),
        url: subUrl.trim(),
        secret: subSecret,
        eventTypes: types,
        minSeverity: 'info',
        timeoutMs: 3000,
        maxAttempts: 3,
      })
      setSubName('')
      setSubUrl('')
      setSubSecret('')
      toast.success('Webhook 订阅已创建')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '创建订阅失败')
    }
  }

  const handleTestSubscription = async (id: string) => {
    try {
      const res = await testEventSubscription(id)
      if (res.ok) toast.success(`测试事件已投递 (HTTP ${res.httpStatus})`)
      else toast.error(`投递失败: ${res.error || res.httpStatus}`)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '测试投递失败')
    }
  }

  const handleToggleSubscription = async (sub: EventSubscriptionInfo) => {
    try {
      await updateEventSubscription(sub.id, { enabled: !sub.enabled })
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '更新订阅失败')
    }
  }

  const handleDeleteSubscription = async (id: string) => {
    try {
      await deleteEventSubscription(id)
      toast.success('Webhook 订阅已删除')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '删除订阅失败')
    }
  }

  const timelineMax = useMemo(
    () => Math.max(1, ...(stats?.timeline ?? []).map((t) => t.count)),
    [stats],
  )

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">事件中心与难例闭环</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            统一 Event v1 事件检索、统计分析、WebSocket/Webhook 通知与 YOLO / COCO 难例导出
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
          <TabsTrigger value="events">事件流 ({totalEvents})</TabsTrigger>
          <TabsTrigger value="analytics">统计分析</TabsTrigger>
          <TabsTrigger value="notifications">Webhook 通知 ({subscriptions.length})</TabsTrigger>
          <TabsTrigger value="hard">难例库 ({hardExamples.length})</TabsTrigger>
        </TabsList>

        <TabsContent value="events" className="mt-4 space-y-4">
          <div className="flex flex-wrap gap-2 items-center">
            <Input
              className="w-60 h-8 text-xs"
              placeholder="搜索 label / payload / node..."
              value={filters.search ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, search: e.target.value || undefined, offset: 0 }))}
            />
            <select
              className="h-8 rounded-md border bg-background px-2 text-xs"
              value={filters.severity ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, severity: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">全部级别</option>
              <option value="info">info</option>
              <option value="warning">warning</option>
              <option value="critical">critical</option>
            </select>
            <select
              className="h-8 rounded-md border bg-background px-2 text-xs"
              value={filters.category ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, category: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">全部分类</option>
              <option value="inference">inference</option>
              <option value="algorithm">algorithm</option>
              <option value="quality">quality</option>
              <option value="rule">rule</option>
              <option value="system">system</option>
            </select>
            <select
              className="h-8 rounded-md border bg-background px-2 text-xs"
              value={filters.eventType ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, eventType: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">全部事件类型</option>
              <option value="inference.detection">inference.detection</option>
              <option value="inference.classification">inference.classification</option>
              <option value="inference.segmentation">inference.segmentation</option>
              <option value="inference.reconstruction">inference.reconstruction</option>
              <option value="algorithm.detection">algorithm.detection</option>
              <option value="algorithm.measurement">algorithm.measurement</option>
              <option value="quality.judgement">quality.judgement</option>
              <option value="rule.zone_intrusion">rule.zone_intrusion</option>
              <option value="system.hard_example">system.hard_example</option>
            </select>
            <span className="text-xs text-muted-foreground">共 {totalEvents} 条</span>
          </div>

          {events.length === 0 ? (
            <Card>
              <CardContent className="py-10 text-center text-sm text-muted-foreground">
                暂无匹配事件，启动流水线后推理/检测结果将自动生成 Event v1 事件。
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
                    <div className="flex items-center justify-between gap-2">
                      <CardTitle className="text-sm flex items-center gap-1.5 truncate">
                        <Flag className="h-3.5 w-3.5 text-amber-500 shrink-0" />
                        {ev.label || ev.kind}
                      </CardTitle>
                      <div className="flex gap-1 shrink-0">
                        <Badge variant="outline" className="text-[10px]">
                          {ev.eventType || ev.kind}
                        </Badge>
                        <Badge
                          variant={ev.severity === 'critical' ? 'destructive' : 'secondary'}
                          className="text-[10px]"
                        >
                          {ev.severity}
                        </Badge>
                      </div>
                    </div>
                    <CardDescription className="text-[11px] font-mono tabular-nums space-y-0.5">
                      <div>
                        置信度 {(ev.confidence * 100).toFixed(1)}% ·{' '}
                        {new Date(ev.timestampMs).toLocaleTimeString()}
                      </div>
                      <div className="truncate">
                        {ev.sourceRuntime || ev.source?.runtime || '—'}/
                        {ev.sourceBackend || ev.source?.backend || '—'}
                        {ev.operatorType ? ` · ${ev.operatorType}` : ''}
                        {ev.nodeId ? ` @${ev.nodeId}` : ''}
                      </div>
                      <div>
                        frame #{ev.frameId ?? 0}
                        {ev.streamId ? ` · ${ev.streamId}` : ''}
                        {ev.hasArtifacts ? ` · ${ev.artifacts?.length ?? 0} artifacts` : ''}
                      </div>
                    </CardDescription>
                  </CardHeader>
                  <CardContent className="flex flex-wrap gap-1.5 pt-0">
                    {onOpen3D &&
                      (ev.eventType === 'inference.reconstruction' ||
                        ev.artifacts?.some((a) =>
                          ['glb', 'mesh', 'point_cloud'].includes(a.kind),
                        )) && (
                        <Button
                          size="sm"
                          className="h-7 text-xs"
                          onClick={() => onOpen3D(ev.id)}
                        >
                          <Cuboid className="h-3 w-3 mr-1" />
                          3D 查看
                        </Button>
                      )}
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

        <TabsContent value="analytics" className="mt-4 space-y-4">
          <div className="grid grid-cols-2 gap-4 md:grid-cols-4">
            <Card>
              <CardHeader className="pb-1">
                <CardDescription className="text-xs">事件总数</CardDescription>
                <CardTitle className="text-2xl flex items-center gap-2">
                  <Gauge className="h-5 w-5 text-primary" />
                  {stats?.total ?? 0}
                </CardTitle>
              </CardHeader>
            </Card>
            <Card>
              <CardHeader className="pb-1">
                <CardDescription className="text-xs">平均置信度</CardDescription>
                <CardTitle className="text-2xl tabular-nums">
                  {((stats?.confidence.avg ?? 0) * 100).toFixed(1)}%
                </CardTitle>
              </CardHeader>
            </Card>
            <Card>
              <CardHeader className="pb-1">
                <CardDescription className="text-xs">最低置信度</CardDescription>
                <CardTitle className="text-2xl tabular-nums">
                  {((stats?.confidence.min ?? 0) * 100).toFixed(1)}%
                </CardTitle>
              </CardHeader>
            </Card>
            <Card>
              <CardHeader className="pb-1">
                <CardDescription className="text-xs">最高置信度</CardDescription>
                <CardTitle className="text-2xl tabular-nums">
                  {((stats?.confidence.max ?? 0) * 100).toFixed(1)}%
                </CardTitle>
              </CardHeader>
            </Card>
          </div>
          <div className="grid grid-cols-1 gap-4 md:grid-cols-2 lg:grid-cols-3">
            <StatBars title="按事件类型" rows={(stats?.byEventType ?? [])} labelKey="eventType" />
            <StatBars title="按分类" rows={(stats?.byCategory ?? [])} labelKey="category" />
            <StatBars title="按严重级别" rows={(stats?.bySeverity ?? [])} labelKey="severity" />
            <StatBars title="按来源 Node" rows={(stats?.byNode ?? [])} labelKey="nodeId" />
            <StatBars title="按标签" rows={(stats?.byLabel ?? [])} labelKey="label" />
            <StatBars title="按推理运行时" rows={(stats?.bySource ?? [])} labelKey="runtime" />
          </div>
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">时间趋势 ({Math.round((stats?.bucketMs ?? 60000) / 1000)}s 分桶)</CardTitle>
            </CardHeader>
            <CardContent>
              {(stats?.timeline ?? []).length === 0 ? (
                <div className="text-xs text-muted-foreground">暂无时间序列数据</div>
              ) : (
                <div className="flex items-end gap-2 h-32">
                  {(stats?.timeline ?? []).slice(-40).map((t) => (
                    <div key={t.bucketMs} className="flex-1 flex flex-col items-center gap-1 min-w-2">
                      <div
                        className="w-full rounded-t bg-primary/80"
                        style={{ height: `${Math.max(4, (t.count / timelineMax) * 100)}px` }}
                        title={`${new Date(t.bucketMs).toLocaleTimeString()} · ${t.count}`}
                      />
                    </div>
                  ))}
                </div>
              )}
            </CardContent>
          </Card>
        </TabsContent>

        <TabsContent value="notifications" className="mt-4 space-y-4">
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm flex items-center gap-1.5">
                <Webhook className="h-4 w-4" />
                新建 Webhook 订阅
              </CardTitle>
              <CardDescription className="text-xs">
                事件入库后异步投递 JSON Envelope，使用 HMAC-SHA256 签名头 X-FrameDAG-Signature
              </CardDescription>
            </CardHeader>
            <CardContent className="grid grid-cols-1 gap-2 md:grid-cols-5">
              <Input placeholder="名称" value={subName} onChange={(e) => setSubName(e.target.value)} />
              <Input
                className="md:col-span-2"
                placeholder="https://example.com/webhook"
                value={subUrl}
                onChange={(e) => setSubUrl(e.target.value)}
              />
              <Input placeholder="签名密钥(可选)" value={subSecret} onChange={(e) => setSubSecret(e.target.value)} />
              <Button onClick={() => void handleCreateSubscription()}>
                <PlusCircle className="h-3.5 w-3.5 mr-1" />
                创建订阅
              </Button>
              <Input
                className="md:col-span-5"
                placeholder="事件类型（逗号分隔，支持通配符如 inference.*,algorithm.*）"
                value={subTypes}
                onChange={(e) => setSubTypes(e.target.value)}
              />
            </CardContent>
          </Card>

          <div className="grid grid-cols-1 gap-4 lg:grid-cols-2">
            <Card>
              <CardHeader className="pb-2">
                <CardTitle className="text-sm">订阅列表</CardTitle>
              </CardHeader>
              <CardContent className="space-y-2">
                {subscriptions.length === 0 && (
                  <div className="text-xs text-muted-foreground">暂无 Webhook 订阅</div>
                )}
                {subscriptions.map((sub) => (
                  <div key={sub.id} className="rounded-md border p-3 space-y-1.5">
                    <div className="flex items-center justify-between gap-2">
                      <div className="text-sm font-medium truncate">{sub.name}</div>
                      <Badge variant={sub.enabled ? 'default' : 'outline'} className="text-[10px]">
                        {sub.enabled ? 'enabled' : 'disabled'}
                      </Badge>
                    </div>
                    <div className="text-[11px] font-mono text-muted-foreground break-all">{sub.url}</div>
                    <div className="text-[11px] text-muted-foreground">
                      types: {sub.eventTypes.length ? sub.eventTypes.join(', ') : '*'} · min:{' '}
                      {sub.minSeverity} · secret:{sub.hasSecret ? 'yes' : 'no'}
                    </div>
                    <div className="flex gap-1.5 pt-1">
                      <Button size="sm" variant="outline" className="h-7 text-xs" onClick={() => void handleTestSubscription(sub.id)}>
                        <Send className="h-3 w-3 mr-1" />
                        测试
                      </Button>
                      <Button size="sm" variant="outline" className="h-7 text-xs" onClick={() => void handleToggleSubscription(sub)}>
                        {sub.enabled ? '停用' : '启用'}
                      </Button>
                      <Button size="sm" variant="outline" className="h-7 text-xs" onClick={() => void handleDeleteSubscription(sub.id)}>
                        <Trash2 className="h-3 w-3 mr-1" />
                        删除
                      </Button>
                    </div>
                  </div>
                ))}
              </CardContent>
            </Card>

            <Card>
              <CardHeader className="pb-2">
                <CardTitle className="text-sm">最近投递记录</CardTitle>
              </CardHeader>
              <CardContent className="p-0">
                <Table>
                  <TableHeader>
                    <TableRow>
                      <TableHead className="text-xs">事件</TableHead>
                      <TableHead className="text-xs">状态</TableHead>
                      <TableHead className="text-xs">HTTP</TableHead>
                      <TableHead className="text-xs">尝试</TableHead>
                    </TableRow>
                  </TableHeader>
                  <TableBody>
                    {deliveries.length === 0 && (
                      <TableRow>
                        <TableCell colSpan={4} className="text-xs text-muted-foreground">
                          暂无投递记录
                        </TableCell>
                      </TableRow>
                    )}
                    {deliveries.slice(0, 20).map((d) => (
                      <TableRow key={d.id}>
                        <TableCell className="font-mono text-[11px]">{d.eventId}</TableCell>
                        <TableCell>
                          <Badge variant={d.status === 'delivered' ? 'default' : 'destructive'} className="text-[10px]">
                            {d.status}
                          </Badge>
                        </TableCell>
                        <TableCell className="text-xs tabular-nums">{d.httpStatus || '—'}</TableCell>
                        <TableCell className="text-xs tabular-nums">{d.attempts}</TableCell>
                      </TableRow>
                    ))}
                  </TableBody>
                </Table>
              </CardContent>
            </Card>
          </div>
        </TabsContent>

        <TabsContent value="hard" className="mt-4">
          {hardExamples.length === 0 ? (
            <Card>
              <CardContent className="py-10 text-center text-sm text-muted-foreground">
                暂无难例样本，可从「难例事件」点击「加难例」或通过 `sink.hard_example` 自动回流。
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
