import { useCallback, useEffect, useState } from 'react'
import { KeyRound, Plus, Trash2 } from 'lucide-react'
import { toast } from 'sonner'
import { CopyButton } from '@/components/CopyButton'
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
  createApiKey,
  fetchApiKeys,
  fetchAuditLogs,
  fetchMetricsText,
  fetchWorkers,
  revokeApiKey,
} from '@/lib/api'
import { useAuth } from '@/lib/auth-context'
import type { ApiKeyInfo, AuditLogEntry, WorkerInfo } from '@/lib/types'

const ALL_SCOPES = [
  'pipelines:read',
  'pipelines:write',
  'models:read',
  'models:write',
  'deployments:read',
  'deployments:write',
  'events:read',
  'events:write',
  'datasets:export',
  'workers:read',
  'keys:manage',
  'audit:read',
]

export function SettingsPage() {
  const { hasScope } = useAuth()
  const [workers, setWorkers] = useState<WorkerInfo[]>([])
  const [keys, setKeys] = useState<ApiKeyInfo[]>([])
  const [logs, setLogs] = useState<AuditLogEntry[]>([])
  const [metricsRaw, setMetricsRaw] = useState('')

  const [createOpen, setCreateOpen] = useState(false)
  const [newName, setNewName] = useState('')
  const [newScopes, setNewScopes] = useState<string[]>(['pipelines:read', 'events:read'])
  const [createdKey, setCreatedKey] = useState<string | null>(null)

  const load = useCallback(async () => {
    const [ws, ks, ls, mt] = await Promise.all([
      fetchWorkers().catch(() => [] as WorkerInfo[]),
      hasScope('keys:manage') ? fetchApiKeys().catch(() => [] as ApiKeyInfo[]) : Promise.resolve([]),
      hasScope('audit:read') ? fetchAuditLogs(60).catch(() => [] as AuditLogEntry[]) : Promise.resolve([]),
      fetchMetricsText().catch(() => ''),
    ])
    setWorkers(ws)
    setKeys(ks)
    setLogs(ls)
    setMetricsRaw(mt)
  }, [hasScope])

  useEffect(() => {
    void load()
  }, [load])

  const toggleScope = (s: string) => {
    setNewScopes((prev) => (prev.includes(s) ? prev.filter((x) => x !== s) : [...prev, s]))
  }

  const handleCreateKey = async () => {
    try {
      const res = await createApiKey({
        name: newName.trim() || 'ci-key',
        scopes: newScopes,
        expiresInDays: 90,
      })
      setCreatedKey(res.key ?? null)
      toast.success(`已创建 API Key: ${res.prefix}`)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '创建失败')
    }
  }

  const handleRevoke = async (id: string) => {
    try {
      await revokeApiKey(id)
      toast.success('API Key 已吊销')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '吊销失败')
    }
  }

  return (
    <div className="space-y-6">
      <div>
        <h1 className="text-2xl font-semibold tracking-tight">系统设置与节点</h1>
        <p className="text-sm text-muted-foreground mt-0.5">
          Worker 集群状态、前缀化 API Key (`framedag_sk_...`)、审计日志与 Prometheus 指标
        </p>
      </div>

      <Tabs defaultValue="workers">
        <TabsList>
          <TabsTrigger value="workers">Workers ({workers.length})</TabsTrigger>
          <TabsTrigger value="keys">API Keys ({keys.length})</TabsTrigger>
          <TabsTrigger value="audit">审计日志 ({logs.length})</TabsTrigger>
          <TabsTrigger value="metrics">Prometheus 指标</TabsTrigger>
        </TabsList>

        <TabsContent value="workers" className="mt-4">
          <Card>
            <CardContent className="p-0">
              <Table>
                <TableHeader>
                  <TableRow>
                    <TableHead>Worker ID</TableHead>
                    <TableHead>gRPC 地址</TableHead>
                    <TableHead>后端能力</TableHead>
                    <TableHead>算子数</TableHead>
                    <TableHead>FPS / 任务</TableHead>
                    <TableHead>状态</TableHead>
                  </TableRow>
                </TableHeader>
                <TableBody>
                  {workers.length === 0 ? (
                    <TableRow>
                      <TableCell colSpan={6} className="text-center text-muted-foreground py-8">
                        暂无注册 Worker
                      </TableCell>
                    </TableRow>
                  ) : (
                    workers.map((w) => (
                      <TableRow key={w.id}>
                        <TableCell className="font-mono font-medium">{w.id}</TableCell>
                        <TableCell className="font-mono text-xs">
                          {w.host}:{w.grpcPort}
                        </TableCell>
                        <TableCell>
                          <div className="flex flex-wrap gap-1">
                            {w.backends.map((b) => (
                              <Badge key={b} variant="secondary" className="text-[10px]">
                                {b}
                              </Badge>
                            ))}
                          </div>
                        </TableCell>
                        <TableCell className="tabular-nums">{w.operatorCount}</TableCell>
                        <TableCell className="tabular-nums text-xs">
                          {w.totalFps.toFixed(1)} FPS / {w.activeDeployments} 部署
                        </TableCell>
                        <TableCell>
                          <Badge className={w.status === 'online' ? 'bg-emerald-600 text-white' : ''}>
                            {w.status === 'online' ? '在线' : '离线'}
                          </Badge>
                        </TableCell>
                      </TableRow>
                    ))
                  )}
                </TableBody>
              </Table>
            </CardContent>
          </Card>
        </TabsContent>

        <TabsContent value="keys" className="mt-4">
          <Card>
            <CardHeader className="flex flex-row items-center justify-between pb-3 space-y-0">
              <div>
                <CardTitle className="text-base">前缀化 API Keys</CardTitle>
                <CardDescription>服务端仅保存 SHA-256 哈希，明文仅创建时展示一次</CardDescription>
              </div>
              {hasScope('keys:manage') && (
                <Button
                  size="sm"
                  onClick={() => {
                    setCreatedKey(null)
                    setNewName('')
                    setCreateOpen(true)
                  }}
                >
                  <Plus className="h-3.5 w-3.5 mr-1.5" />
                  新建 Key
                </Button>
              )}
            </CardHeader>
            <CardContent className="p-0">
              <Table>
                <TableHeader>
                  <TableRow>
                    <TableHead>名称</TableHead>
                    <TableHead>前缀</TableHead>
                    <TableHead>Scopes</TableHead>
                    <TableHead>状态</TableHead>
                    <TableHead className="text-right">操作</TableHead>
                  </TableRow>
                </TableHeader>
                <TableBody>
                  {keys.length === 0 ? (
                    <TableRow>
                      <TableCell colSpan={5} className="text-center text-muted-foreground py-8">
                        暂无 API Key
                      </TableCell>
                    </TableRow>
                  ) : (
                    keys.map((k) => (
                      <TableRow key={k.id}>
                        <TableCell className="font-medium">{k.name}</TableCell>
                        <TableCell className="font-mono text-xs">{k.prefix}</TableCell>
                        <TableCell>
                          <div className="flex flex-wrap gap-1 max-w-md">
                            {k.scopes.map((s) => (
                              <Badge key={s} variant="outline" className="text-[10px] font-mono">
                                {s}
                              </Badge>
                            ))}
                          </div>
                        </TableCell>
                        <TableCell>
                          <Badge variant={k.revoked ? 'destructive' : 'secondary'}>
                            {k.revoked ? '已吊销' : '有效'}
                          </Badge>
                        </TableCell>
                        <TableCell className="text-right">
                          {!k.revoked && (
                            <Button
                              variant="ghost"
                              size="icon"
                              className="h-8 w-8 text-destructive"
                              onClick={() => void handleRevoke(k.id)}
                            >
                              <Trash2 className="h-3.5 w-3.5" />
                            </Button>
                          )}
                        </TableCell>
                      </TableRow>
                    ))
                  )}
                </TableBody>
              </Table>
            </CardContent>
          </Card>
        </TabsContent>

        <TabsContent value="audit" className="mt-4">
          <Card>
            <CardContent className="p-0">
              <Table>
                <TableHeader>
                  <TableRow>
                    <TableHead>时间</TableHead>
                    <TableHead>操作者</TableHead>
                    <TableHead>动作</TableHead>
                    <TableHead>资源</TableHead>
                    <TableHead>结果</TableHead>
                  </TableRow>
                </TableHeader>
                <TableBody>
                  {logs.map((l) => (
                    <TableRow key={l.id}>
                      <TableCell className="text-xs font-mono tabular-nums">
                        {new Date(l.createdAt).toLocaleString()}
                      </TableCell>
                      <TableCell className="text-xs">
                        {l.actor} <span className="text-muted-foreground">({l.actorType})</span>
                      </TableCell>
                      <TableCell className="font-mono text-xs">{l.action}</TableCell>
                      <TableCell className="font-mono text-xs text-muted-foreground">
                        {l.resource}
                      </TableCell>
                      <TableCell>
                        <Badge variant={l.result === 'ok' ? 'secondary' : 'destructive'}>
                          {l.result}
                        </Badge>
                      </TableCell>
                    </TableRow>
                  ))}
                </TableBody>
              </Table>
            </CardContent>
          </Card>
        </TabsContent>

        <TabsContent value="metrics" className="mt-4">
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-sm">/metrics</CardTitle>
            </CardHeader>
            <CardContent>
              <pre className="rounded-lg bg-muted/50 p-4 text-xs font-mono whitespace-pre-wrap overflow-x-auto">
                {metricsRaw || '暂无指标'}
              </pre>
            </CardContent>
          </Card>
        </TabsContent>
      </Tabs>

      <Dialog open={createOpen} onOpenChange={setCreateOpen}>
        <DialogContent className="max-w-md">
          <DialogHeader>
            <DialogTitle className="flex items-center gap-2">
              <KeyRound className="h-4 w-4" />
              新建 Scoped API Key
            </DialogTitle>
            <DialogDescription>创建后明文密钥仅显示一次，请妥善保存。</DialogDescription>
          </DialogHeader>

          {createdKey ? (
            <div className="space-y-3">
              <div className="flex items-center gap-2 rounded-md border bg-muted p-3">
                <code className="text-xs font-mono break-all flex-1">{createdKey}</code>
                <CopyButton value={createdKey} />
              </div>
              <DialogFooter>
                <Button onClick={() => setCreateOpen(false)}>完成</Button>
              </DialogFooter>
            </div>
          ) : (
            <div className="space-y-4">
              <div className="space-y-1.5">
                <Label>名称</Label>
                <Input
                  placeholder="例如: edge-camera-sync"
                  value={newName}
                  onChange={(e) => setNewName(e.target.value)}
                />
              </div>
              <div className="space-y-2">
                <Label>授权 Scopes</Label>
                <div className="grid grid-cols-2 gap-2 max-h-[240px] overflow-y-auto rounded-md border p-2.5">
                  {ALL_SCOPES.map((s) => (
                    <label key={s} className="flex items-center gap-2 text-xs font-mono cursor-pointer">
                      <input
                        type="checkbox"
                        checked={newScopes.includes(s)}
                        onChange={() => toggleScope(s)}
                      />
                      {s}
                    </label>
                  ))}
                </div>
              </div>
              <DialogFooter>
                <Button variant="outline" onClick={() => setCreateOpen(false)}>
                  取消
                </Button>
                <Button onClick={() => void handleCreateKey()}>创建密钥</Button>
              </DialogFooter>
            </div>
          )}
        </DialogContent>
      </Dialog>
    </div>
  )
}
