// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useMemo, useState } from 'react'
import { Check, Cuboid, Download, Flag, Gauge, Play, PlusCircle, RefreshCw, Send, Trash2, Webhook, X } from 'lucide-react'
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
import { useI18n } from '@/i18n/I18nContext'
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
  const { t } = useI18n()
  const rec = (row: EventStatsGroupRow) => row as unknown as Record<string, unknown>
  const max = Math.max(1, ...rows.map((r) => Number(rec(r)[valueKey] ?? 0)))
  return (
    <Card>
      <CardHeader className="pb-2">
        <CardTitle className="text-sm">{title}</CardTitle>
      </CardHeader>
      <CardContent className="space-y-2">
        {rows.length === 0 && <div className="text-xs text-muted-foreground">{t('No data')}</div>}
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
  onOpenMedia?: (streamId: string, timestampMs: number) => void
}

export function EventsAndDataPage({ onOpen3D, onOpenMedia }: EventsAndDataPageProps) {
  const { t, formatTime } = useI18n()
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
      toast.error(err instanceof Error ? err.message : t('Failed to load events / hard examples'))
    }
  }, [filters, t])

  useEffect(() => {
    void load()
  }, [load])

  const handleFeedback = async (
    eventId: string,
    fb: 'confirm' | 'false_positive' | 'add_hard_example',
  ) => {
    try {
      await submitEventFeedback(eventId, fb)
      toast.success(fb === 'add_hard_example' ? t('Added to hard-example dataset') : t('Feedback recorded'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to submit feedback'))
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
      toast.success(t('Exported {format} dataset ZIP', { format: fmt.toUpperCase() }))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Export failed'))
    } finally {
      setExporting(false)
    }
  }

  const handleCreateSubscription = async () => {
    if (!subName.trim() || !subUrl.trim()) {
      toast.error(t('Enter a Webhook name and URL'))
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
      toast.success(t('Webhook subscription created'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to create subscription'))
    }
  }

  const handleTestSubscription = async (id: string) => {
    try {
      const res = await testEventSubscription(id)
      if (res.ok) toast.success(t('Test event delivered (HTTP {status})', { status: res.httpStatus }))
      else toast.error(t('Delivery failed: {error}', { error: res.error || res.httpStatus }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Test delivery failed'))
    }
  }

  const handleToggleSubscription = async (sub: EventSubscriptionInfo) => {
    try {
      await updateEventSubscription(sub.id, { enabled: !sub.enabled })
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to update subscription'))
    }
  }

  const handleDeleteSubscription = async (id: string) => {
    try {
      await deleteEventSubscription(id)
      toast.success(t('Webhook subscription deleted'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to delete subscription'))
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
          <h1 className="text-2xl font-semibold tracking-tight">{t('Event Center & Hard-Example Loop')}</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            {t('Unified Event v1 search, analytics, WebSocket/Webhook notifications and YOLO / COCO hard-example export')}
          </p>
        </div>
        <div className="flex gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            {t('Refresh')}
          </Button>
          <Button
            variant="outline"
            size="sm"
            disabled={exporting}
            onClick={() => void handleExport('yolo')}
          >
            <Download className="h-3.5 w-3.5 mr-1.5" />
            {t('Export YOLO ZIP')}
          </Button>
          <Button size="sm" disabled={exporting} onClick={() => void handleExport('coco')}>
            <Download className="h-3.5 w-3.5 mr-1.5" />
            {t('Export COCO ZIP')}
          </Button>
        </div>
      </div>

      <Tabs defaultValue="events">
        <TabsList>
          <TabsTrigger value="events">{t('Event Stream')} ({totalEvents})</TabsTrigger>
          <TabsTrigger value="analytics">{t('Analytics')}</TabsTrigger>
          <TabsTrigger value="notifications">{t('Webhook Notifications')} ({subscriptions.length})</TabsTrigger>
          <TabsTrigger value="hard">{t('Hard-Example Library')} ({hardExamples.length})</TabsTrigger>
        </TabsList>

        <TabsContent value="events" className="mt-4 space-y-4">
          <div className="flex flex-wrap gap-2 items-center">
            <Input
              className="w-60 h-8 text-xs"
              placeholder={t('Search label / payload / node...')}
              value={filters.search ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, search: e.target.value || undefined, offset: 0 }))}
            />
            <select
              className="h-8 rounded-md border bg-background px-2 text-xs"
              value={filters.severity ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, severity: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">{t('All severities')}</option>
              <option value="info">info</option>
              <option value="warning">warning</option>
              <option value="critical">critical</option>
            </select>
            <select
              className="h-8 rounded-md border bg-background px-2 text-xs"
              value={filters.category ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, category: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">{t('All categories')}</option>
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
              <option value="">{t('All event types')}</option>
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
            <span className="text-xs text-muted-foreground">{t('{count} events', { count: totalEvents })}</span>
          </div>

          {events.length === 0 ? (
            <Card>
              <CardContent className="py-10 text-center text-sm text-muted-foreground">
                {t('No matching events. Inference/detection results will automatically generate Event v1 events after a pipeline starts.')}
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
                        {t('Confidence')} {(ev.confidence * 100).toFixed(1)}% ·{' '}
                        {formatTime(ev.timestampMs)}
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
                    {onOpenMedia && ev.streamId && (
                      <Button
                        size="sm"
                        variant="outline"
                        className="h-7 text-xs"
                        onClick={() => onOpenMedia(ev.streamId || '', ev.timestampMs)}
                      >
                        <Play className="h-3 w-3 mr-1" />
                        {t('View Recording')}
                      </Button>
                    )}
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
                          {t('View in 3D')}
                        </Button>
                      )}
                    <Button
                      size="sm"
                      variant={ev.feedback === 'confirm' ? 'default' : 'outline'}
                      className="h-7 text-xs"
                      onClick={() => void handleFeedback(ev.id, 'confirm')}
                    >
                      <Check className="h-3 w-3 mr-1" />
                      {t('Confirm')}
                    </Button>
                    <Button
                      size="sm"
                      variant={ev.feedback === 'false_positive' ? 'destructive' : 'outline'}
                      className="h-7 text-xs"
                      onClick={() => void handleFeedback(ev.id, 'false_positive')}
                    >
                      <X className="h-3 w-3 mr-1" />
                      {t('False Positive')}
                    </Button>
                    <Button
                      size="sm"
                      variant="secondary"
                      className="h-7 text-xs"
                      onClick={() => void handleFeedback(ev.id, 'add_hard_example')}
                    >
                      <PlusCircle className="h-3 w-3 mr-1" />
                      {t('Add Hard Example')}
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
                <CardDescription className="text-xs">{t('Total Events')}</CardDescription>
                <CardTitle className="text-2xl flex items-center gap-2">
                  <Gauge className="h-5 w-5 text-primary" />
                  {stats?.total ?? 0}
                </CardTitle>
              </CardHeader>
            </Card>
            <Card>
              <CardHeader className="pb-1">
                <CardDescription className="text-xs">{t('Average Confidence')}</CardDescription>
                <CardTitle className="text-2xl tabular-nums">
                  {((stats?.confidence.avg ?? 0) * 100).toFixed(1)}%
                </CardTitle>
              </CardHeader>
            </Card>
            <Card>
              <CardHeader className="pb-1">
                <CardDescription className="text-xs">{t('Min Confidence')}</CardDescription>
                <CardTitle className="text-2xl tabular-nums">
                  {((stats?.confidence.min ?? 0) * 100).toFixed(1)}%
                </CardTitle>
              </CardHeader>
            </Card>
            <Card>
              <CardHeader className="pb-1">
                <CardDescription className="text-xs">{t('Max Confidence')}</CardDescription>
                <CardTitle className="text-2xl tabular-nums">
                  {((stats?.confidence.max ?? 0) * 100).toFixed(1)}%
                </CardTitle>
              </CardHeader>
            </Card>
          </div>
          <div className="grid grid-cols-1 gap-4 md:grid-cols-2 lg:grid-cols-3">
            <StatBars title={t('By Event Type')} rows={(stats?.byEventType ?? [])} labelKey="eventType" />
            <StatBars title={t('By Category')} rows={(stats?.byCategory ?? [])} labelKey="category" />
            <StatBars title={t('By Severity')} rows={(stats?.bySeverity ?? [])} labelKey="severity" />
            <StatBars title={t('By Source Node')} rows={(stats?.byNode ?? [])} labelKey="nodeId" />
            <StatBars title={t('By Label')} rows={(stats?.byLabel ?? [])} labelKey="label" />
            <StatBars title={t('By Inference Runtime')} rows={(stats?.bySource ?? [])} labelKey="runtime" />
          </div>
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">{t('Time Trend ({seconds}s buckets)', { seconds: Math.round((stats?.bucketMs ?? 60000) / 1000) })}</CardTitle>
            </CardHeader>
            <CardContent>
              {(stats?.timeline ?? []).length === 0 ? (
                <div className="text-xs text-muted-foreground">{t('No time-series data')}</div>
              ) : (
                <div className="flex items-end gap-2 h-32">
                  {(stats?.timeline ?? []).slice(-40).map((t) => (
                    <div key={t.bucketMs} className="flex-1 flex flex-col items-center gap-1 min-w-2">
                      <div
                        className="w-full rounded-t bg-primary/80"
                        style={{ height: `${Math.max(4, (t.count / timelineMax) * 100)}px` }}
                        title={`${formatTime(t.bucketMs)} · ${t.count}`}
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
                {t('New Webhook Subscription')}
              </CardTitle>
              <CardDescription className="text-xs">
                {t('Events are delivered asynchronously as a JSON Envelope after ingestion, signed with HMAC-SHA256 header X-FrameDAG-Signature')}
              </CardDescription>
            </CardHeader>
            <CardContent className="grid grid-cols-1 gap-2 md:grid-cols-5">
              <Input placeholder={t('Name')} value={subName} onChange={(e) => setSubName(e.target.value)} />
              <Input
                className="md:col-span-2"
                placeholder="https://example.com/webhook"
                value={subUrl}
                onChange={(e) => setSubUrl(e.target.value)}
              />
              <Input placeholder={t('Signing secret (optional)')} value={subSecret} onChange={(e) => setSubSecret(e.target.value)} />
              <Button onClick={() => void handleCreateSubscription()}>
                <PlusCircle className="h-3.5 w-3.5 mr-1" />
                {t('Create Subscription')}
              </Button>
              <Input
                className="md:col-span-5"
                placeholder={t('Event types (comma-separated, wildcards like inference.*,algorithm.* supported)')}
                value={subTypes}
                onChange={(e) => setSubTypes(e.target.value)}
              />
            </CardContent>
          </Card>

          <div className="grid grid-cols-1 gap-4 lg:grid-cols-2">
            <Card>
              <CardHeader className="pb-2">
                <CardTitle className="text-sm">{t('Subscriptions')}</CardTitle>
              </CardHeader>
              <CardContent className="space-y-2">
                {subscriptions.length === 0 && (
                  <div className="text-xs text-muted-foreground">{t('No Webhook subscriptions')}</div>
                )}
                {subscriptions.map((sub) => (
                  <div key={sub.id} className="rounded-md border p-3 space-y-1.5">
                    <div className="flex items-center justify-between gap-2">
                      <div className="text-sm font-medium truncate">{sub.name}</div>
                      <Badge variant={sub.enabled ? 'default' : 'outline'} className="text-[10px]">
                        {sub.enabled ? t('enabled') : t('disabled')}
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
                        {t('Test')}
                      </Button>
                      <Button size="sm" variant="outline" className="h-7 text-xs" onClick={() => void handleToggleSubscription(sub)}>
                        {sub.enabled ? t('Disable') : t('Enable')}
                      </Button>
                      <Button size="sm" variant="outline" className="h-7 text-xs" onClick={() => void handleDeleteSubscription(sub.id)}>
                        <Trash2 className="h-3 w-3 mr-1" />
                        {t('Delete')}
                      </Button>
                    </div>
                  </div>
                ))}
              </CardContent>
            </Card>

            <Card>
              <CardHeader className="pb-2">
                <CardTitle className="text-sm">{t('Recent Deliveries')}</CardTitle>
              </CardHeader>
              <CardContent className="p-0">
                <Table>
                  <TableHeader>
                    <TableRow>
                      <TableHead className="text-xs">{t('Event')}</TableHead>
                      <TableHead className="text-xs">{t('Status')}</TableHead>
                      <TableHead className="text-xs">HTTP</TableHead>
                      <TableHead className="text-xs">{t('Attempts')}</TableHead>
                    </TableRow>
                  </TableHeader>
                  <TableBody>
                    {deliveries.length === 0 && (
                      <TableRow>
                        <TableCell colSpan={4} className="text-xs text-muted-foreground">
                          {t('No deliveries')}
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
                {t('No hard examples yet. Use Add Hard Example on an event or enable automatic collection via sink.hard_example.')}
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
