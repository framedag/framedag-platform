// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useMemo, useState } from 'react'
import { Check, Cuboid, Database, Download, Flag, Gauge, Play, PlusCircle, RefreshCw, Send, Trash2, Webhook, X } from 'lucide-react'
import { toast } from 'sonner'
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { StatCard } from '@/components/StatCard'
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
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import {
  createDatasetVersion,
  createEventSubscription,
  deleteEventSubscription,
  exportHardExamples,
  fetchAuthedBlobUrl,
  fetchDatasetVersions,
  fetchDatasets,
  fetchEventDeliveries,
  fetchEventStats,
  fetchEventSubscriptions,
  fetchEventsPage,
  fetchHardExamples,
  importEventsToDatasetVersion,
  submitEventFeedback,
  testEventSubscription,
  updateEventSubscription,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type {
  DatasetInfo,
  DatasetVersionInfo,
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
          const displayLabel = label ? t(label) : '—'
          const value = Number(rr[valueKey] ?? 0)
          return (
            <div key={`${label}-${idx}`} className="space-y-1">
              <div className="flex items-center justify-between gap-2 text-xs">
                <span className="truncate font-mono">{displayLabel}</span>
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
  const [importTarget, setImportTarget] = useState<HardExampleInfo | null>(null)
  const [importDatasets, setImportDatasets] = useState<DatasetInfo[]>([])
  const [importDatasetId, setImportDatasetId] = useState('')
  const [importLabel, setImportLabel] = useState('')
  const [importVersions, setImportVersions] = useState<DatasetVersionInfo[]>([])
  const [importVersionId, setImportVersionId] = useState('')
  const [importBusy, setImportBusy] = useState(false)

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

  const loadImportVersions = useCallback(async (datasetId: string) => {
    if (!datasetId) {
      setImportVersions([])
      setImportVersionId('')
      return
    }
    try {
      const versions = await fetchDatasetVersions(datasetId)
      setImportVersions(versions)
      const draft = versions.find((v) => v.status === 'draft')
      setImportVersionId(draft?.id ?? '')
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load dataset versions'))
      setImportVersions([])
      setImportVersionId('')
    }
  }, [t])

  const openImportDialog = async (hx: HardExampleInfo) => {
    setImportTarget(hx)
    setImportLabel(hx.label || '')
    setImportBusy(false)
    try {
      const ds = await fetchDatasets()
      setImportDatasets(ds)
      const first = ds[0]
      setImportDatasetId(first?.id ?? '')
      await loadImportVersions(first?.id ?? '')
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load datasets'))
    }
  }

  const handleImportHardExample = async () => {
    if (!importTarget || !importDatasetId) {
      toast.error(t('Select a dataset first'))
      return
    }
    const label = importLabel.trim()
    if (!label) {
      toast.error(t('Please enter a label'))
      return
    }
    setImportBusy(true)
    try {
      let versionId = importVersionId
      if (!versionId) {
        const versions = await fetchDatasetVersions(importDatasetId)
        const created = await createDatasetVersion(importDatasetId, {
          copyFromVersionId: versions[0]?.id,
          note: t('Import hard examples'),
          source: 'hard_examples',
        })
        versionId = created.id
      }
      const res = await importEventsToDatasetVersion(importDatasetId, versionId, {
        hardExampleIds: [importTarget.id],
        label,
      })
      toast.success(
        t('Added to dataset draft v{version} ({count} samples)', {
          version: res.version.version,
          count: res.version.sampleCount,
        }),
      )
      setImportTarget(null)
      void load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Import failed'))
    } finally {
      setImportBusy(false)
    }
  }

  const timelineMax = useMemo(
    () => Math.max(1, ...(stats?.timeline ?? []).map((t) => t.count)),
    [stats],
  )

  return (
    <div className="space-y-6">
      <PageHeader
        title={t('Event Center & Hard-Example Loop')}
        description={t('Unified Event v1 search, analytics, WebSocket/Webhook notifications and YOLO / COCO hard-example export')}
        actions={
          <>
            <Button variant="outline" size="sm" onClick={() => void load()}>
              <RefreshCw className="size-3.5" />
              {t('Refresh')}
            </Button>
            <Button
              variant="outline"
              size="sm"
              disabled={exporting}
              onClick={() => void handleExport('yolo')}
            >
              <Download className="size-3.5" />
              {t('Export YOLO ZIP')}
            </Button>
            <Button size="sm" disabled={exporting} onClick={() => void handleExport('coco')}>
              <Download className="size-3.5" />
              {t('Export COCO ZIP')}
            </Button>
          </>
        }
      />

      <Tabs defaultValue="events">
        <TabsList>
          <TabsTrigger value="events">{t('Event Stream')} ({totalEvents})</TabsTrigger>
          <TabsTrigger value="analytics">{t('Analytics')}</TabsTrigger>
          <TabsTrigger value="notifications">{t('Webhook Notifications')} ({subscriptions.length})</TabsTrigger>
          <TabsTrigger value="hard">{t('Hard-Example Library')} ({hardExamples.length})</TabsTrigger>
        </TabsList>

        <TabsContent value="events" className="space-y-4">
          <div className="flex flex-wrap items-center gap-2">
            <Input
              className="h-8 w-60 text-xs"
              placeholder={t('Search label / payload / node...')}
              value={filters.search ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, search: e.target.value || undefined, offset: 0 }))}
            />
            <select
              className="h-8 rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
              value={filters.severity ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, severity: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">{t('All severities')}</option>
              <option value="info">{t('info')}</option>
              <option value="warning">{t('warning')}</option>
              <option value="critical">{t('critical')}</option>
            </select>
            <select
              className="h-8 rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
              value={filters.category ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, category: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">{t('All categories')}</option>
              <option value="inference">{t('inference')}</option>
              <option value="algorithm">{t('algorithm')}</option>
              <option value="quality">{t('quality')}</option>
              <option value="rule">{t('rule')}</option>
              <option value="system">{t('system')}</option>
            </select>
            <select
              className="h-8 rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
              value={filters.eventType ?? ''}
              onChange={(e) => setFilters((f) => ({ ...f, eventType: e.target.value || undefined, offset: 0 }))}
            >
              <option value="">{t('All event types')}</option>
              <option value="inference.detection">{t('inference.detection')}</option>
              <option value="inference.classification">{t('inference.classification')}</option>
              <option value="inference.segmentation">{t('inference.segmentation')}</option>
              <option value="inference.reconstruction">{t('inference.reconstruction')}</option>
              <option value="algorithm.detection">{t('algorithm.detection')}</option>
              <option value="algorithm.measurement">{t('algorithm.measurement')}</option>
              <option value="quality.judgement">{t('quality.judgement')}</option>
              <option value="rule.zone_intrusion">{t('rule.zone_intrusion')}</option>
              <option value="system.hard_example">{t('system.hard_example')}</option>
            </select>
            <span className="text-xs text-ink-3">{t('{count} events', { count: totalEvents })}</span>
          </div>

          {events.length === 0 ? (
            <EmptyState
              icon={<Flag />}
              title={t('No matching events. Inference/detection results will automatically generate Event v1 events after a pipeline starts.')}
            />
          ) : (
            <div className="grid grid-cols-1 gap-4 md:grid-cols-2 lg:grid-cols-3">
              {events.map((ev) => (
                <Card key={ev.id} className="gap-3 overflow-hidden transition-shadow duration-200 hover:shadow-raised">
                  {ev.hasSnapshot && (
                    <AuthedImage
                      path={`/v1/events/${encodeURIComponent(ev.id)}/snapshot`}
                      alt={ev.label}
                      className="aspect-video w-full bg-zinc-950 object-cover"
                    />
                  )}
                  <CardHeader className="pb-1 pt-0">
                    <div className="flex items-center justify-between gap-2">
                      <CardTitle className="text-sm flex items-center gap-1.5 truncate">
                        <Flag className="h-3.5 w-3.5 text-amber-500 shrink-0" />
                        {ev.label || t(ev.kind)}
                      </CardTitle>
                      <div className="flex gap-1 shrink-0">
                        <Badge variant="outline" className="text-[10px]">
                          {t(ev.eventType || ev.kind)}
                        </Badge>
                        <Badge
                          variant={ev.severity === 'critical' ? 'destructive' : 'secondary'}
                          className="text-[10px]"
                        >
                          {t(ev.severity)}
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
                        {t('Frame #{id}', { id: ev.frameId ?? 0 })}
                        {ev.streamId ? ` · ${ev.streamId}` : ''}
                        {ev.hasArtifacts
                          ? ` · ${t('{count} artifacts', { count: ev.artifacts?.length ?? 0 })}`
                          : ''}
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

        <TabsContent value="analytics" className="space-y-4">
          <div className="grid grid-cols-2 gap-3 md:grid-cols-4">
            <StatCard
              label={t('Total Events')}
              value={stats?.total ?? 0}
              icon={<Gauge />}
              tone="brand"
            />
            <StatCard
              label={t('Average Confidence')}
              value={`${((stats?.confidence.avg ?? 0) * 100).toFixed(1)}%`}
              tone="green"
            />
            <StatCard
              label={t('Min Confidence')}
              value={`${((stats?.confidence.min ?? 0) * 100).toFixed(1)}%`}
              tone="orange"
            />
            <StatCard
              label={t('Max Confidence')}
              value={`${((stats?.confidence.max ?? 0) * 100).toFixed(1)}%`}
            />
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

        <TabsContent value="notifications" className="space-y-4">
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
                      {t('types:')} {sub.eventTypes.length ? sub.eventTypes.map((et) => t(et)).join(', ') : '*'} ·{' '}
                      {t('min:')} {t(sub.minSeverity)} · {t('secret:')}{' '}
                      {sub.hasSecret ? t('yes') : t('no')}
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
                            {t(d.status)}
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

        <TabsContent value="hard">
          {hardExamples.length === 0 ? (
            <EmptyState
              icon={<PlusCircle />}
              title={t('No hard examples yet. Use Add Hard Example on an event or enable automatic collection via sink.hard_example.')}
            />
          ) : (
            <div className="grid grid-cols-1 gap-4 sm:grid-cols-2 md:grid-cols-3 lg:grid-cols-4">
              {hardExamples.map((hx) => (
                <Card key={hx.id} className="gap-0 overflow-hidden transition-shadow duration-200 hover:shadow-raised">
                  <AuthedImage
                    path={`/v1/hard-examples/${encodeURIComponent(hx.id)}/image`}
                    alt={hx.label}
                    className="aspect-video w-full bg-zinc-950 object-cover"
                  />
                  <CardContent className="p-3 space-y-1">
                    <div className="flex items-center justify-between">
                      <span className="text-xs font-semibold truncate">{hx.label}</span>
                      <Badge variant="secondary" className="text-[10px]">
                        {t(hx.status)}
                      </Badge>
                    </div>
                    <div className="text-[11px] font-mono text-muted-foreground tabular-nums">
                      {(hx.confidence * 100).toFixed(1)}% · {hx.imageWidth}×{hx.imageHeight}
                    </div>
                    <Button
                      size="sm"
                      variant="outline"
                      className="mt-1 h-7 w-full text-[11px]"
                      onClick={() => void openImportDialog(hx)}
                    >
                      <Database className="size-3" /> {t('Add to Dataset')}
                    </Button>
                  </CardContent>
                </Card>
              ))}
            </div>
          )}
        </TabsContent>
      </Tabs>

      <Dialog
        open={importTarget !== null}
        onOpenChange={(open) => {
          if (!open) setImportTarget(null)
        }}
      >
        <DialogContent className="max-w-md">
          <DialogHeader>
            <DialogTitle>{t('Add Hard Example to Dataset')}</DialogTitle>
            <DialogDescription>
              {t('The sample is written into a dataset draft version. Freeze the version in Model Training before training.')}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-3">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Dataset')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={importDatasetId}
                onChange={(e) => {
                  const next = e.target.value
                  setImportDatasetId(next)
                  void loadImportVersions(next)
                }}
              >
                <option value="">{t('Select a dataset...')}</option>
                {importDatasets.map((ds) => (
                  <option key={ds.id} value={ds.id}>
                    {ds.name} · v{ds.latestVersion ?? 1}
                  </option>
                ))}
              </select>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Target Version')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={importVersionId}
                onChange={(e) => setImportVersionId(e.target.value)}
              >
                <option value="">{t('Create new draft from latest version')}</option>
                {importVersions
                  .filter((v) => v.status === 'draft')
                  .map((v) => (
                    <option key={v.id} value={v.id}>
                      v{v.version} · {t('Draft')} · {v.sampleCount} {t('samples')}
                    </option>
                  ))}
              </select>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Label')}</Label>
              <Input
                value={importLabel}
                onChange={(e) => setImportLabel(e.target.value)}
                placeholder={importTarget?.label || 'red'}
                className="h-8 text-xs"
              />
              <p className="text-[10.5px] text-muted-foreground">
                {t('If the label does not exist in the dataset, it will be added to the label list.')}
              </p>
            </div>
            {importDatasets.length === 0 && (
              <p className="text-[11px] text-amber-600 dark:text-amber-400">
                {t('Create a dataset in Model Training first.')}
              </p>
            )}
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setImportTarget(null)}>
              {t('Cancel')}
            </Button>
            <Button
              disabled={importBusy || !importDatasetId || !importLabel.trim()}
              onClick={() => void handleImportHardExample()}
            >
              {importBusy ? t('Importing...') : t('Add to Dataset Draft')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
    </div>
  )
}
