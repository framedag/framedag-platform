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
import type { DeploymentInfo, OverviewStats, WorkerInfo } from '@/lib/types'

interface Props {
  onOpenMonitor: (deploymentId: string) => void
  onNavigate: (tab: string) => void
}

export function DashboardPage({ onOpenMonitor, onNavigate }: Props) {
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
      toast.error(err instanceof Error ? err.message : '加载概览失败')
    } finally {
      setLoading(false)
    }
  }, [])

  useEffect(() => {
    void load()
    const id = window.setInterval(() => void load(), 5000)
    return () => window.clearInterval(id)
  }, [load])

  const handleToggle = async (dep: DeploymentInfo) => {
    try {
      if (dep.status === 'running') {
        await stopDeployment(dep.id)
        toast.success(`已停止 ${dep.name}`)
      } else {
        await startDeployment(dep.id)
        toast.success(`已启动 ${dep.name}`)
      }
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '操作失败')
    }
  }

  const kpis = [
    {
      label: '纳管设备',
      value: stats ? `${stats.onlineDevices ?? 0} / ${stats.devices ?? 0}` : '—',
      icon: HardDrive,
      hint: `${stats?.deviceChannels ?? 0} 个已同步通道`,
    },
    {
      label: '在线视频流',
      value: stats ? `${stats.onlineStreams ?? 0} / ${stats.streams ?? 0}` : '—',
      icon: Radio,
      hint: '多协议 StreamHub 接入',
    },
    {
      label: '生效策略',
      value: stats?.policies ?? '—',
      icon: CalendarClock,
      hint: '时间窗 / 事件 / 级联',
    },
    {
      label: '运行中任务',
      value: stats ? `${stats.activeDeployments} / ${stats.deployments}` : '—',
      icon: Activity,
      hint: '实时推理流部署',
    },
    {
      label: '算子流水线',
      value: stats?.pipelines ?? '—',
      icon: GitBranch,
      hint: '已注册 DAG 编排',
    },
    {
      label: '模型资产',
      value: stats?.models ?? '—',
      icon: Box,
      hint: 'ONNX Runtime 模型',
    },
    {
      label: '告警 / 难例',
      value: stats ? `${stats.events} / ${stats.hardExamples}` : '—',
      icon: TriangleAlert,
      hint: '待审核数据闭环样本',
    },
  ]

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">平台概览</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            C++20 引擎节点、实时推理任务与难例数据闭环状态
          </p>
        </div>
        <div className="flex gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            刷新
          </Button>
          <Button size="sm" onClick={() => onNavigate('studio')}>
            <GitBranch className="h-3.5 w-3.5 mr-1.5" />
            打开流程编排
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
            <CardTitle className="text-base">部署任务</CardTitle>
            <CardDescription>点击进入实时监控以查看 Canvas 叠加框、策略门控与热更新 ROI</CardDescription>
          </CardHeader>
          <CardContent className="p-0">
            <Table>
              <TableHeader>
                <TableRow>
                  <TableHead>名称</TableHead>
                  <TableHead>绑定视频流</TableHead>
                  <TableHead>Worker</TableHead>
                  <TableHead>状态 / 策略</TableHead>
                  <TableHead className="text-right">操作</TableHead>
                </TableRow>
              </TableHeader>
              <TableBody>
                {deployments.length === 0 ? (
                  <TableRow>
                    <TableCell colSpan={5} className="text-center text-muted-foreground py-8">
                      暂无部署任务，请前往「流程编排」一键部署。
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
                        {d.streamId || '内置源'}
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
                            {d.status === 'running' ? '运行中' : d.status === 'error' ? '异常' : '已停止'}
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
                              停止
                            </>
                          ) : (
                            <>
                              <Play className="h-3 w-3 mr-1" />
                              启动
                            </>
                          )}
                        </Button>
                        <Button
                          size="sm"
                          variant="secondary"
                          onClick={() => onOpenMonitor(d.id)}
                        >
                          <Video className="h-3 w-3 mr-1" />
                          监控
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
            <CardTitle className="text-base">计算节点 (Workers)</CardTitle>
            <CardDescription>C++20 引擎 + ONNX Runtime + Python 沙箱</CardDescription>
          </CardHeader>
          <CardContent className="space-y-3">
            {workers.length === 0 ? (
              <p className="text-sm text-muted-foreground py-4">暂无在线 Worker 节点</p>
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
                      {w.status === 'online' ? '在线' : '离线'}
                    </Badge>
                  </div>
                  <div className="grid grid-cols-3 gap-2 text-xs text-muted-foreground tabular-nums">
                    <div>算子: {w.operatorCount}</div>
                    <div>任务: {w.activeDeployments}</div>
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
