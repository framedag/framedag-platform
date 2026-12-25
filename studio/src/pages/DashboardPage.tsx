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
      hint: t('{count} synced channels', { count: stats?.deviceChannels ?? 0 }),
    },
    {
      label: t('Online Streams'),
      value: stats ? `${stats.onlineStreams ?? 0} / ${stats.streams ?? 0}` : '—',
      icon: Radio,
      hint: t('Multi-protocol StreamHub ingest'),
    },
    {
      label: t('Active Policies'),
      value: stats?.policies ?? '—',
      icon: CalendarClock,
      hint: t('Time windows / events / cascades'),
    },
    {
      label: t('Running Tasks'),
      value: stats ? `${stats.activeDeployments} / ${stats.deployments}` : '—',
      icon: Activity,
      hint: t('Live inference deployments'),
    },
    {
      label: t('Operator Pipelines'),
      value: stats?.pipelines ?? '—',
      icon: GitBranch,
      hint: t('Registered DAG pipelines'),
    },
    {
      label: t('Model Assets'),
      value: stats?.models ?? '—',
      icon: Box,
      hint: t('ONNX Runtime models'),
    },
    {
      label: t('Alerts / Hard Examples'),
      value: stats ? `${stats.events} / ${stats.hardExamples}` : '—',
      icon: TriangleAlert,
      hint: t('Samples awaiting review'),
    },
  ]

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">{t('Platform Overview')}</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            {t('C++20 engine nodes, live inference tasks and hard-example data loop status')}
          </p>
        </div>
        <div className="flex gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            {t('Refresh')}
          </Button>
          <Button size="sm" onClick={() => onNavigate('studio')}>
            <GitBranch className="h-3.5 w-3.5 mr-1.5" />
            {t('Open Pipeline Studio')}
          </Button>
        </div>
      </div>

      <div className="grid grid-cols-1 gap-4 sm:grid-cols-2 lg:grid-cols-4 xl:grid-cols-7">
        {kpis.map((k) => {
          const Icon = k.icon
          return (
            <Card key={k.label}>
              <CardHeader className="flex flex-row items-center justify-between pb-2 space-y-0">
                <CardDescription className="text-xs font-medium">{k.label}</CardDescription>
                <Icon className="h-4 w-4 text-muted-foreground" />
              </CardHeader>
              <CardContent>
                <div className="text-2xl font-semibold tabular-nums">{k.value}</div>
                <p className="text-xs text-muted-foreground mt-1">{k.hint}</p>
              </CardContent>
            </Card>
          )
        })}
      </div>

      <div className="grid grid-cols-1 gap-6 lg:grid-cols-3">
        <Card className="lg:col-span-2">
          <CardHeader className="pb-3">
            <CardTitle className="text-base">{t('Deployments')}</CardTitle>
            <CardDescription>{t('Open Live Monitor to view Canvas overlays, policy gating and hot-updated ROIs')}</CardDescription>
          </CardHeader>
          <CardContent className="p-0">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>{t('Name')}</TableHead>
                  <TableHead>{t('Bound Stream')}</TableHead>
                  <TableHead>{t('Worker')}</TableHead>
                  <TableHead>{t('Status / Policy')}</TableHead>
                  <TableHead className="text-right">{t('Actions')}</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                {deployments.length === 0 ? (
                  <TableRow>
                    <TableCell colSpan={5} className="text-center text-muted-foreground py-8">
                      {t('No deployments yet. Deploy one from Pipeline Studio.')}
                    </TableCell>
                  </TableRow>
                ) : (
                  deployments.map((d) => (
                    <TableRow key={d.id}>
                      <TableCell>
                        <div className="font-medium text-sm">{d.name}</div>
                        <div className="text-[11px] font-mono text-muted-foreground">
                          {d.pipelineId}
                        </div>
                      </TableCell>
                      <TableCell className="text-xs font-mono text-muted-foreground">
                        {d.streamId || t('Built-in source')}
                      </TableCell>
                      <TableCell className="text-xs font-mono">{d.workerId}</TableCell>
                      <TableCell>
                        <div className="flex flex-wrap items-center gap-1">
                          <Badge
                            variant={d.status === 'running' ? 'default' : 'secondary'}
                            className={
                              d.status === 'running'
                                ? 'bg-emerald-600 hover:bg-emerald-600 text-white'
                                : ''
                            }
                          >
                            {d.status === 'running' ? t('Running') : d.status === 'error' ? t('Error') : t('Stopped')}
                          </Badge>
                          {d.activationState && d.status === 'running' && (
                            <Badge variant="outline" className="text-[10px] font-mono">
                              {d.activationState}
                            </Badge>
                          )}
                        </div>
                      </TableCell>
                      <TableCell className="text-right space-x-1.5">
                        <Button
                          variant="outline"
                          size="sm"
                          onClick={() => void handleToggle(d)}
                        >
                          {d.status === 'running' ? (
                            <>
                              <Square className="h-3 w-3 mr-1" />
                              {t('Stop')}
                            </>
                          ) : (
                            <>
                              <Play className="h-3 w-3 mr-1" />
                              {t('Start')}
                            </>
                          )}
                        </Button>
                        <Button
                          size="sm"
                          variant="secondary"
                          onClick={() => onOpenMonitor(d.id)}
                        >
                          <Video className="h-3 w-3 mr-1" />
                          {t('Monitor')}
                        </Button>
                      </TableCell>
                    </TableRow>
                  ))
                )}
              </TableBody>
            </Table>
          </CardContent>
        </Card>

        <Card>
          <CardHeader className="pb-3">
            <CardTitle className="text-base">{t('Compute Nodes (Workers)')}</CardTitle>
            <CardDescription>{t('C++20 engine + ONNX Runtime + Python sandbox')}</CardDescription>
          </CardHeader>
          <CardContent className="space-y-3">
            {workers.length === 0 ? (
              <p className="text-sm text-muted-foreground py-4">{t('No online Worker nodes')}</p>
            ) : (
              workers.map((w) => (
                <div key={w.id} className="rounded-lg border p-3 space-y-2">
                  <div className="flex items-center justify-between">
                    <div className="flex items-center gap-2 font-medium text-sm">
                      <Cpu className="h-4 w-4 text-muted-foreground" />
                      {w.id}
                    </div>
                    <Badge
                      variant={w.status === 'online' ? 'default' : 'outline'}
                      className={
                        w.status === 'online'
                          ? 'bg-emerald-600 hover:bg-emerald-600 text-white'
                          : ''
                      }
                    >
                      {w.status === 'online' ? t('Online') : t('Offline')}
                    </Badge>
                  </div>
                  <div className="grid grid-cols-3 gap-2 text-xs text-muted-foreground tabular-nums">
                    <div>{t('Operators')}: {w.operatorCount}</div>
                    <div>{t('Tasks')}: {w.activeDeployments}</div>
                    <div>FPS: {w.totalFps.toFixed(1)}</div>
                  </div>
                  <div className="flex flex-wrap gap-1">
                    {w.backends.map((b) => (
                      <Badge key={b} variant="secondary" className="text-[10px] font-mono">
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
