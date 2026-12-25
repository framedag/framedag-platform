// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useState } from 'react'
import {
  Activity,
  Box,
  CalendarClock,
  Cpu,
  GitBranch,
  HardDrive,
  Play,
  Radio,
  RefreshCw,
  Square,
  TriangleAlert,
  Video,
} from 'lucide-react'
import { toast } from 'sonner'
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { StatCard } from '@/components/StatCard'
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
import {
  fetchDeployments,
  fetchOverview,
  fetchWorkers,
  startDeployment,
  stopDeployment,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type { DeploymentInfo, OverviewStats, WorkerInfo } from '@/lib/types'

interface Props {
  onOpenMonitor: (deploymentId: string) => void
  onNavigate: (tab: string) => void
}

export function DashboardPage({ onOpenMonitor, onNavigate }: Props) {
  const { t } = useI18n()
  const [stats, setStats] = useState<OverviewStats | null>(null)
  const [deployments, setDeployments] = useState<DeploymentInfo[]>([])
  const [workers, setWorkers] = useState<WorkerInfo[]>([])
  const [loading, setLoading] = useState(true)

  const load = useCallback(async () => {
    try {
      const [ov, deps, ws] = await Promise.all([
        fetchOverview(),
        fetchDeployments(),
        fetchWorkers().catch(() => [] as WorkerInfo[]),
      ])
      setStats(ov.stats)
      setDeployments(deps)
      setWorkers(ws)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load overview'))
    } finally {
      setLoading(false)
    }
  }, [t])

  useEffect(() => {
    void load()
    const id = window.setInterval(() => void load(), 5000)
    return () => window.clearInterval(id)
  }, [load])

  const handleToggle = async (dep: DeploymentInfo) => {
    try {
      if (dep.status === 'running') {
        await stopDeployment(dep.id)
        toast.success(t('Stopped {name}', { name: dep.name }))
      } else {
        await startDeployment(dep.id)
        toast.success(t('Started {name}', { name: dep.name }))
      }
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Operation failed'))
    }
  }

  const kpis = [
    {
      label: t('Managed Devices'),
      value: stats ? `${stats.onlineDevices ?? 0} / ${stats.devices ?? 0}` : '—',
      icon: HardDrive,
      tone: 'brand' as const,
      hint: t('{count} synced channels', { count: stats?.deviceChannels ?? 0 }),
    },
    {
      label: t('Online Streams'),
      value: stats ? `${stats.onlineStreams ?? 0} / ${stats.streams ?? 0}` : '—',
      icon: Radio,
      tone: 'green' as const,
      hint: t('Multi-protocol StreamHub ingest'),
    },
    {
      label: t('Active Policies'),
      value: stats?.policies ?? '—',
      icon: CalendarClock,
      tone: 'orange' as const,
      hint: t('Time windows / events / cascades'),
    },
    {
      label: t('Running Tasks'),
      value: stats ? `${stats.activeDeployments} / ${stats.deployments}` : '—',
      icon: Activity,
      tone: 'green' as const,
      hint: t('Live inference deployments'),
    },
    {
      label: t('Operator Pipelines'),
      value: stats?.pipelines ?? '—',
      icon: GitBranch,
      tone: 'default' as const,
      hint: t('Registered DAG pipelines'),
    },
    {
      label: t('Model Assets'),
      value: stats?.models ?? '—',
      icon: Box,
      tone: 'default' as const,
      hint: t('Registered model assets'),
    },
    {
      label: t('Alerts / Hard Examples'),
      value: stats ? `${stats.events} / ${stats.hardExamples}` : '—',
      icon: TriangleAlert,
      tone: 'orange' as const,
      hint: t('Samples awaiting review'),
    },
  ]

  const runningDeployments = deployments.filter((d) => d.status === 'running').length
  const onlineWorkers = workers.filter((w) => w.status === 'online').length

  return (
    <div className="space-y-6">
      <PageHeader
        title={t('Platform Overview')}
        description={t('C++20 engine nodes, live inference tasks and hard-example data loop status')}
        actions={
          <>
            <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
              <RefreshCw className={`size-3.5 ${loading ? 'animate-spin' : ''}`} />
              {t('Refresh')}
            </Button>
            <Button size="sm" onClick={() => onNavigate('studio')}>
              <GitBranch className="size-3.5" />
              {t('Open Inference Orchestration')}
            </Button>
          </>
        }
      />

      <div className="grid grid-cols-1 gap-3 sm:grid-cols-2 lg:grid-cols-4 2xl:grid-cols-7">
        {kpis.map((k) => {
          const Icon = k.icon
          return (
            <StatCard
              key={k.label}
              label={k.label}
              value={k.value}
              hint={k.hint}
              tone={k.tone}
              icon={<Icon />}
            />
          )
        })}
      </div>

      <div className="grid grid-cols-1 items-start gap-4 lg:grid-cols-3">
        <Card className="lg:col-span-2">
          <CardHeader className="flex flex-row flex-wrap items-start justify-between gap-2 pb-2">
            <div className="space-y-1">
              <CardTitle className="flex items-center gap-2">
                {t('Deployments')}
                <Badge variant="secondary" className="font-mono">
                  {runningDeployments} {t('running')}
                </Badge>
              </CardTitle>
              <CardDescription>
                {t('Open Live Monitor to view Canvas overlays, policy gating and hot-updated ROIs')}
              </CardDescription>
            </div>
          </CardHeader>
          <CardContent className="p-0">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead className="pl-5">{t('Name')}</TableHead>
                  <TableHead>{t('Bound Stream')}</TableHead>
                  <TableHead>{t('Worker')}</TableHead>
                  <TableHead>{t('Status / Policy')}</TableHead>
                  <TableHead className="pr-5 text-right">{t('Actions')}</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                {deployments.length === 0 ? (
                  <TableRow>
                    <TableCell colSpan={5} className="py-4">
                      <EmptyState
                        compact
                        title={t('No deployments yet. Deploy one from Inference Orchestration.')}
                        action={
                          <Button size="sm" variant="outline" onClick={() => onNavigate('studio')}>
                            <GitBranch className="size-3.5" />
                            {t('Open Inference Orchestration')}
                          </Button>
                        }
                      />
                    </TableCell>
                  </TableRow>
                ) : (
                  deployments.map((d) => (
                    <TableRow key={d.id}>
                      <TableCell className="pl-5">
                        <div className="text-[13px] font-medium text-ink">{d.name}</div>
                        <div className="mt-0.5 text-[10.5px] font-mono text-ink-3">
                          {d.pipelineId}
                        </div>
                      </TableCell>
                      <TableCell className="font-mono text-[11.5px] text-ink-2">
                        {d.streamId || t('Built-in source')}
                      </TableCell>
                      <TableCell className="font-mono text-[11.5px] text-ink-2">
                        {d.workerId}
                      </TableCell>
                      <TableCell>
                        <div className="flex flex-wrap items-center gap-1.5">
                          <Badge
                            variant={
                              d.status === 'running'
                                ? 'success'
                                : d.status === 'error'
                                  ? 'destructive'
                                  : 'secondary'
                            }
                          >
                            {d.status === 'running'
                              ? t('Running')
                              : d.status === 'error'
                                ? t('Error')
                                : t('Stopped')}
                          </Badge>
                          {d.activationState && d.status === 'running' && (
                            <Badge variant="outline" className="font-mono text-[10px]">
                              {d.activationState}
                            </Badge>
                          )}
                        </div>
                      </TableCell>
                      <TableCell className="pr-5 text-right">
                        <div className="inline-flex items-center gap-1.5">
                          <Button
                            variant="outline"
                            size="sm"
                            className="h-7 px-2 text-[11px]"
                            onClick={() => void handleToggle(d)}
                          >
                            {d.status === 'running' ? (
                              <>
                                <Square className="size-3" />
                                {t('Stop')}
                              </>
                            ) : (
                              <>
                                <Play className="size-3" />
                                {t('Start')}
                              </>
                            )}
                          </Button>
                          <Button
                            size="sm"
                            variant="secondary"
                            className="h-7 px-2 text-[11px]"
                            onClick={() => onOpenMonitor(d.id)}
                          >
                            <Video className="size-3" />
                            {t('Monitor')}
                          </Button>
                        </div>
                      </TableCell>
                    </TableRow>
                  ))
                )}
              </TableBody>
            </Table>
          </CardContent>
        </Card>

        <Card>
          <CardHeader className="pb-2">
            <CardTitle className="flex items-center justify-between gap-2">
              <span className="flex items-center gap-2">
                <Cpu className="size-4 text-ink-3" />
                {t('Compute Nodes (Workers)')}
              </span>
              <Badge variant={onlineWorkers > 0 ? 'success' : 'secondary'}>
                {onlineWorkers} / {workers.length} {t('online')}
              </Badge>
            </CardTitle>
            <CardDescription>{t('C++20 engine + plugin SDK workers + Python sandbox')}</CardDescription>
          </CardHeader>
          <CardContent className="space-y-2.5">
            {workers.length === 0 ? (
              <EmptyState
                compact
                icon={<Cpu />}
                title={t('No online Worker nodes')}
                description={t('Start a Worker with plugin directories to expose operators and backends.')}
              />
            ) : (
              workers.map((w) => (
                <div
                  key={w.id}
                  className="space-y-2.5 rounded-control bg-inset p-3 shadow-hairline"
                >
                  <div className="flex items-center justify-between gap-2">
                    <div className="flex min-w-0 items-center gap-2 text-[13px] font-medium text-ink">
                      <Cpu className="size-3.5 shrink-0 text-ink-3" />
                      <span className="truncate font-mono text-xs">{w.id}</span>
                    </div>
                    <Badge variant={w.status === 'online' ? 'success' : 'secondary'}>
                      {w.status === 'online' ? t('Online') : t('Offline')}
                    </Badge>
                  </div>
                  <div className="grid grid-cols-3 gap-2 text-[11px] text-ink-2 tabular-nums">
                    <div className="rounded-chip bg-surface px-2 py-1.5 shadow-hairline">
                      <div className="text-[9.5px] tracking-wide text-ink-3 uppercase">
                        {t('Operators')}
                      </div>
                      <div className="mt-0.5 text-[13px] font-semibold text-ink">{w.operatorCount}</div>
                    </div>
                    <div className="rounded-chip bg-surface px-2 py-1.5 shadow-hairline">
                      <div className="text-[9.5px] tracking-wide text-ink-3 uppercase">
                        {t('Tasks')}
                      </div>
                      <div className="mt-0.5 text-[13px] font-semibold text-ink">
                        {w.activeDeployments}
                      </div>
                    </div>
                    <div className="rounded-chip bg-surface px-2 py-1.5 shadow-hairline">
                      <div className="text-[9.5px] tracking-wide text-ink-3 uppercase">FPS</div>
                      <div className="mt-0.5 text-[13px] font-semibold text-ink">
                        {w.totalFps.toFixed(1)}
                      </div>
                    </div>
                  </div>
                  <div className="flex flex-wrap gap-1">
                    {w.backends.map((b) => (
                      <Badge key={b} variant="outline" className="bg-surface font-mono text-[10px]">
                        {b}
                      </Badge>
                    ))}
                  </div>
                </div>
              ))
            )}
          </CardContent>
        </Card>
      </div>
    </div>
  )
}
