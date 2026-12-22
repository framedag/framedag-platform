import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Background,
  Controls,
  Handle,
  Position,
  ReactFlow,
  addEdge,
  useEdgesState,
  useNodesState,
  type Connection,
  type Edge,
  type Node,
  type NodeProps,
} from '@xyflow/react'
import '@xyflow/react/dist/style.css'
import { Bug, Play, Plus, Save, Trash2, Upload } from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardHeader, CardTitle } from '@/components/ui/card'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { ScrollArea } from '@/components/ui/scroll-area'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import { Switch } from '@/components/ui/switch'
import { Textarea } from '@/components/ui/textarea'
import {
  Dialog,
  DialogContent,
  DialogDescription,
  DialogFooter,
  DialogHeader,
  DialogTitle,
} from '@/components/ui/dialog'
import {
  createDeployment,
  debugPipelineFrame,
  fetchOperators,
  fetchPipelines,
  fetchPolicies,
  fetchStreams,
  updatePipeline,
} from '@/lib/api'
import type {
  ActivationPolicyInfo,
  DagSpec,
  DebugFrameResponse,
  NodeDebugOutput,
  OperatorDescriptor,
  PipelineInfo,
  StreamInfo,
} from '@/lib/types'

interface FlowNodeData extends Record<string, unknown> {
  label: string
  typeId: string
  runtime: string
  category: string
  config: Record<string, unknown>
  debugUs?: number
  debugError?: string
}

const CATEGORY_COLORS: Record<string, string> = {
  source: 'border-sky-500/60',
  preprocess: 'border-zinc-400/70',
  cv_classic: 'border-amber-500/60',
  ai_infer: 'border-emerald-500/60',
  postprocess: 'border-indigo-500/60',
  logic: 'border-rose-500/60',
  sink: 'border-zinc-500/70',
}

function OperatorNode({ data, selected }: NodeProps<Node<FlowNodeData>>) {
  const accent = CATEGORY_COLORS[data.category] ?? 'border-border'
  return (
    <div
      className={`min-w-[180px] rounded-lg border-2 bg-card px-3 py-2 shadow-sm transition-shadow ${accent} ${
        selected ? 'ring-2 ring-ring ring-offset-2 ring-offset-background' : ''
      }`}
    >
      <Handle type="target" position={Position.Left} className="!h-2.5 !w-2.5 !bg-foreground" />
      <div className="flex items-center justify-between gap-2">
        <span className="text-xs font-semibold truncate">{data.label}</span>
        <Badge variant={data.runtime === 'python' ? 'outline' : 'secondary'} className="text-[10px] px-1.5 py-0">
          {data.runtime === 'python' ? 'Py' : 'C++'}
        </Badge>
      </div>
      <div className="mt-1 text-[10px] font-mono text-muted-foreground truncate">{data.typeId}</div>
      {data.debugUs !== undefined && (
        <div className="mt-1.5 flex items-center justify-between text-[10px] tabular-nums">
          <span className={data.debugError ? 'text-destructive font-medium' : 'text-emerald-600 dark:text-emerald-400'}>
            {data.debugError ? 'ERROR' : `${(data.debugUs / 1000).toFixed(2)} ms`}
          </span>
        </div>
      )}
      <Handle type="source" position={Position.Right} className="!h-2.5 !w-2.5 !bg-foreground" />
    </div>
  )
}

const nodeTypes = { operator: OperatorNode }

function dagToFlow(
  dag: DagSpec,
  opsMap: Map<string, OperatorDescriptor>,
): { nodes: Node<FlowNodeData>[]; edges: Edge[] } {
  const cols = 4
  const nodes: Node<FlowNodeData>[] = (dag.nodes ?? []).map((n, idx) => {
    const desc = opsMap.get(n.type)
    const row = Math.floor(idx / cols)
    const col = row % 2 === 0 ? idx % cols : cols - 1 - (idx % cols)
    return {
      id: n.id,
      type: 'operator',
      position: { x: 40 + col * 240, y: 50 + row * 130 },
      data: {
        label: desc?.displayName ?? n.id,
        typeId: n.type,
        runtime: desc?.runtime ?? (n.type.startsWith('python.') ? 'python' : 'cpp'),
        category: desc?.category ?? 'cv_classic',
        config: { ...(n.config ?? {}) },
      },
    }
  })
  const edges: Edge[] = (dag.edges ?? []).map((e, i) => ({
    id: `${e.from}-${e.to}-${i}`,
    source: e.from,
    target: e.to,
    animated: true,
  }))
  return { nodes, edges }
}

interface Props {
  onDeployed: (deploymentId: string) => void
}

export function PipelineStudioPage({ onDeployed }: Props) {
  const [operators, setOperators] = useState<OperatorDescriptor[]>([])
  const [pipelines, setPipelines] = useState<PipelineInfo[]>([])
  const [streams, setStreams] = useState<StreamInfo[]>([])
  const [policies, setPolicies] = useState<ActivationPolicyInfo[]>([])
  const [selectedPipeId, setSelectedPipeId] = useState<string>('')
  const [selectedNodeId, setSelectedNodeId] = useState<string | null>(null)
  const [nodes, setNodes, onNodesChange] = useNodesState<Node<FlowNodeData>>([])
  const [edges, setEdges, onEdgesChange] = useEdgesState<Edge>([])
  const [debugRes, setDebugRes] = useState<DebugFrameResponse | null>(null)
  const [activeDebugNode, setActiveDebugNode] = useState<NodeDebugOutput | null>(null)
  const [busy, setBusy] = useState(false)
  const [jsonDraft, setJsonDraft] = useState('')
  const [customImageB64, setCustomImageB64] = useState<string | undefined>(undefined)

  // Deploy Dialog state
  const [deployOpen, setDeployOpen] = useState(false)
  const [deployName, setDeployName] = useState('')
  const [deployStreamId, setDeployStreamId] = useState('__builtin__')
  const [deployPolicyId, setDeployPolicyId] = useState('__none__')

  const opsMap = useMemo(() => {
    const m = new Map<string, OperatorDescriptor>()
    for (const op of operators) m.set(op.typeId, op)
    return m
  }, [operators])

  const loadPipelineIntoCanvas = useCallback(
    (pipe: PipelineInfo, map: Map<string, OperatorDescriptor>) => {
      const f = dagToFlow(pipe.dag, map)
      setNodes(f.nodes)
      setEdges(f.edges)
      setSelectedNodeId(f.nodes[0]?.id ?? null)
      setDebugRes(null)
      setActiveDebugNode(null)
    },
    [setEdges, setNodes],
  )

  useEffect(() => {
    void (async () => {
      try {
        const [ops, pipes, strms, pols] = await Promise.all([
          fetchOperators(),
          fetchPipelines(),
          fetchStreams().catch(() => [] as StreamInfo[]),
          fetchPolicies().catch(() => [] as ActivationPolicyInfo[]),
        ])
        setOperators(ops)
        setPipelines(pipes)
        setStreams(strms)
        setPolicies(pols)
        if (strms.length > 0) setDeployStreamId(strms[0].id)
        if (pols.length > 0) setDeployPolicyId(pols[0].id)
        const map = new Map(ops.map((o) => [o.typeId, o]))
        if (pipes.length > 0) {
          setSelectedPipeId(pipes[0].id)
          loadPipelineIntoCanvas(pipes[0], map)
        }
      } catch (err) {
        toast.error(err instanceof Error ? err.message : '加载算子/流水线失败')
      }
    })()
  }, [loadPipelineIntoCanvas])

  const selectedNode = useMemo(
    () => nodes.find((n) => n.id === selectedNodeId) ?? null,
    [nodes, selectedNodeId],
  )

  useEffect(() => {
    if (selectedNode) {
      setJsonDraft(JSON.stringify(selectedNode.data.config, null, 2))
    }
  }, [selectedNodeId]) // eslint-disable-line react-hooks/exhaustive-deps

  const currentPipe = useMemo(
    () => pipelines.find((p) => p.id === selectedPipeId) ?? null,
    [pipelines, selectedPipeId],
  )

  const buildDag = useCallback((): DagSpec => {
    return {
      schema_version: '1.0',
      id: selectedPipeId,
      name: currentPipe?.name ?? selectedPipeId,
      execution_mode: currentPipe?.dag.execution_mode ?? 'realtime_stream',
      queue_capacity: currentPipe?.dag.queue_capacity ?? 4,
      nodes: nodes.map((n) => ({
        id: n.id,
        type: n.data.typeId,
        config: n.data.config,
      })),
      edges: edges.map((e) => ({
        from: e.source,
        to: e.target,
      })),
    }
  }, [currentPipe, edges, nodes, selectedPipeId])

  const onConnect = useCallback(
    (conn: Connection) => setEdges((eds) => addEdge({ ...conn, animated: true }, eds)),
    [setEdges],
  )

  const addOperatorNode = (op: OperatorDescriptor) => {
    const id = `${op.typeId.split('.').pop() ?? 'node'}_${Math.floor(Math.random() * 900 + 100)}`
    const defaultCfg: Record<string, unknown> = {}
    for (const [k, schema] of Object.entries(op.configJsonSchema?.properties ?? {})) {
      if (schema.default !== undefined) defaultCfg[k] = schema.default
    }
    const newNode: Node<FlowNodeData> = {
      id,
      type: 'operator',
      position: { x: 160 + nodes.length * 30, y: 120 + (nodes.length % 4) * 35 },
      data: {
        label: op.displayName,
        typeId: op.typeId,
        runtime: op.runtime,
        category: op.category,
        config: defaultCfg,
      },
    }
    setNodes((ns) => [...ns, newNode])
    setSelectedNodeId(id)
    setJsonDraft(JSON.stringify(defaultCfg, null, 2))
  }

  const updateSelectedConfig = (key: string, val: unknown) => {
    if (!selectedNodeId) return
    setNodes((ns) =>
      ns.map((n) => {
        if (n.id !== selectedNodeId) return n
        const nextCfg = { ...n.data.config, [key]: val }
        setJsonDraft(JSON.stringify(nextCfg, null, 2))
        return { ...n, data: { ...n.data, config: nextCfg } }
      }),
    )
  }

  const applyJsonDraft = () => {
    if (!selectedNodeId) return
    try {
      const parsed = JSON.parse(jsonDraft) as Record<string, unknown>
      setNodes((ns) =>
        ns.map((n) =>
          n.id === selectedNodeId ? { ...n, data: { ...n.data, config: parsed } } : n,
        ),
      )
      toast.success('已应用节点 JSON 配置')
    } catch {
      toast.error('JSON 格式无效')
    }
  }

  const deleteSelectedNode = () => {
    if (!selectedNodeId) return
    setNodes((ns) => ns.filter((n) => n.id !== selectedNodeId))
    setEdges((es) => es.filter((e) => e.source !== selectedNodeId && e.target !== selectedNodeId))
    setSelectedNodeId(null)
  }

  const handleSave = async () => {
    if (!currentPipe) return
    setBusy(true)
    try {
      const updated = await updatePipeline(currentPipe.id, {
        name: currentPipe.name,
        description: currentPipe.description,
        dag: buildDag(),
      })
      setPipelines((ps) => ps.map((p) => (p.id === updated.id ? updated : p)))
      toast.success(`已保存 v${updated.version}`)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '保存失败')
    } finally {
      setBusy(false)
    }
  }

  const handleDebugFrame = async () => {
    if (!selectedPipeId) return
    setBusy(true)
    try {
      const res = await debugPipelineFrame(selectedPipeId, buildDag(), customImageB64)
      setDebugRes(res)
      setActiveDebugNode(res.nodes[res.nodes.length - 1] ?? null)
      const timingMap = new Map(res.nodes.map((n) => [n.nodeId, n]))
      setNodes((ns) =>
        ns.map((n) => {
          const d = timingMap.get(n.id)
          return {
            ...n,
            data: { ...n.data, debugUs: d?.durationUs, debugError: d?.error || undefined },
          }
        }),
      )
      toast.success(`单帧调试完成 (${(res.totalDurationUs / 1000).toFixed(2)} ms)`)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '调试失败')
    } finally {
      setBusy(false)
    }
  }

  const openDeployDialog = () => {
    if (!currentPipe) return
    setDeployName(`${currentPipe.name} 实例`)
    setDeployOpen(true)
  }

  const handleDeploy = async () => {
    if (!currentPipe) return
    setBusy(true)
    try {
      const dep = await createDeployment({
        pipelineId: currentPipe.id,
        name: deployName.trim() || `${currentPipe.name} 实例`,
        streamId: deployStreamId === '__builtin__' ? undefined : deployStreamId,
        policyId: deployPolicyId === '__none__' ? undefined : deployPolicyId,
        autoStart: true,
      })
      toast.success(`已部署并启动: ${dep.name}`)
      setDeployOpen(false)
      onDeployed(dep.id)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '部署失败')
    } finally {
      setBusy(false)
    }
  }

  const handleUploadImage = (file: File | null) => {
    if (!file) return
    const reader = new FileReader()
    reader.onload = () => {
      const res = String(reader.result ?? '')
      const b64 = res.includes(',') ? res.split(',')[1] : res
      setCustomImageB64(b64)
      toast.success(`已载入测试帧: ${file.name}`)
    }
    reader.readAsDataURL(file)
  }

  const selectedDesc = selectedNode ? opsMap.get(selectedNode.data.typeId) : undefined

  return (
    <div className="space-y-4">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex items-center gap-3">
          <h1 className="text-xl font-semibold tracking-tight">DAG 流程编排</h1>
          <Select
            value={selectedPipeId}
            onValueChange={(id) => {
              setSelectedPipeId(id)
              const p = pipelines.find((x) => x.id === id)
              if (p) loadPipelineIntoCanvas(p, opsMap)
            }}
          >
            <SelectTrigger className="w-[290px]">
              <SelectValue placeholder="选择流水线" />
            </SelectTrigger>
            <SelectContent>
              {pipelines.map((p) => (
                <SelectItem key={p.id} value={p.id}>
                  {p.name} (v{p.version})
                </SelectItem>
              ))}
            </SelectContent>
          </Select>
        </div>
        <div className="flex flex-wrap items-center gap-2">
          <label className="cursor-pointer">
            <input
              type="file"
              accept="image/*"
              className="hidden"
              onChange={(e) => handleUploadImage(e.target.files?.[0] ?? null)}
            />
            <span className="inline-flex h-8 items-center rounded-md border bg-background px-3 text-xs font-medium hover:bg-accent">
              <Upload className="h-3.5 w-3.5 mr-1.5" />
              {customImageB64 ? '已选测试图' : '载入测试图'}
            </span>
          </label>
          <Button variant="outline" size="sm" onClick={() => void handleDebugFrame()} disabled={busy}>
            <Bug className="h-3.5 w-3.5 mr-1.5" />
            单帧步进调试
          </Button>
          <Button variant="outline" size="sm" onClick={() => void handleSave()} disabled={busy}>
            <Save className="h-3.5 w-3.5 mr-1.5" />
            保存
          </Button>
          <Button size="sm" onClick={openDeployDialog} disabled={busy}>
            <Play className="h-3.5 w-3.5 mr-1.5" />
            部署并运行
          </Button>
        </div>
      </div>

      <div className="grid grid-cols-1 gap-4 lg:grid-cols-12">
        {/* Operator Palette */}
        <Card className="lg:col-span-3">
          <CardHeader className="py-3 px-3">
            <CardTitle className="text-sm">算子库 ({operators.length})</CardTitle>
          </CardHeader>
          <CardContent className="p-0">
            <ScrollArea className="h-[520px] px-3 pb-3">
              <div className="space-y-1.5">
                {operators.map((op) => (
                  <button
                    key={op.typeId}
                    type="button"
                    onClick={() => addOperatorNode(op)}
                    className="w-full overflow-hidden rounded-md border bg-card p-2 text-left hover:bg-accent transition-colors"
                  >
                    <div className="flex min-w-0 items-center justify-between gap-1">
                      <span className="min-w-0 flex-1 text-xs font-medium truncate" title={op.displayName}>
                        {op.displayName}
                      </span>
                      <Plus className="h-3 w-3 shrink-0 text-muted-foreground" />
                    </div>
                    <div className="mt-1 flex min-w-0 items-center justify-between gap-1">
                      <span className="min-w-0 flex-1 text-[10px] font-mono text-muted-foreground truncate">
                        {op.typeId}
                      </span>
                      <Badge variant="secondary" className="shrink-0 text-[9px] px-1 py-0 ml-1">
                        {op.runtime === 'python' ? 'Py' : 'C++'}
                      </Badge>
                    </div>
                  </button>
                ))}
              </div>
            </ScrollArea>
          </CardContent>
        </Card>

        {/* React Flow Canvas */}
        <Card className="lg:col-span-6 overflow-hidden">
          <div className="h-[560px] w-full">
            <ReactFlow
              nodes={nodes}
              edges={edges}
              nodeTypes={nodeTypes}
              onNodesChange={onNodesChange}
              onEdgesChange={onEdgesChange}
              onConnect={onConnect}
              onNodeClick={(_, n) => setSelectedNodeId(n.id)}
              fitView
            >
              <Background gap={18} size={1} />
              <Controls />
            </ReactFlow>
          </div>
        </Card>

        {/* Schema Inspector */}
        <Card className="lg:col-span-3">
          <CardHeader className="py-3 px-4 flex flex-row items-center justify-between space-y-0">
            <CardTitle className="text-sm">节点属性</CardTitle>
            {selectedNode && (
              <Button variant="ghost" size="icon" className="h-7 w-7 text-destructive" onClick={deleteSelectedNode}>
                <Trash2 className="h-3.5 w-3.5" />
              </Button>
            )}
          </CardHeader>
          <CardContent className="px-4 pb-4">
            <ScrollArea className="h-[500px] pr-2">
              {!selectedNode ? (
                <p className="text-xs text-muted-foreground py-6">点击画布中的算子节点以编辑参数</p>
              ) : (
                <div className="space-y-4">
                  <div className="rounded-md bg-muted/60 p-2.5">
                    <div className="text-xs font-semibold">{selectedNode.data.label}</div>
                    <div className="text-[11px] font-mono text-muted-foreground mt-0.5">
                      {selectedNode.id} · {selectedNode.data.typeId}
                    </div>
                  </div>

                  {selectedDesc?.configJsonSchema?.properties &&
                    Object.entries(selectedDesc.configJsonSchema.properties).map(([key, prop]) => {
                      const val = selectedNode.data.config[key] ?? prop.default
                      if (prop.type === 'boolean') {
                        return (
                          <div key={key} className="flex items-center justify-between">
                            <Label className="text-xs">{prop.title ?? key}</Label>
                            <Switch
                              checked={Boolean(val)}
                              onCheckedChange={(checked) => updateSelectedConfig(key, checked)}
                            />
                          </div>
                        )
                      }
                      if (prop.type === 'integer' || prop.type === 'number') {
                        return (
                          <div key={key} className="space-y-1.5">
                            <Label className="text-xs">{prop.title ?? key}</Label>
                            <Input
                              type="number"
                              step={prop.type === 'number' ? 'any' : 1}
                              value={val === undefined ? '' : String(val)}
                              onChange={(e) => {
                                const n = Number(e.target.value)
                                if (!Number.isNaN(n)) updateSelectedConfig(key, n)
                              }}
                              className="h-8 text-xs tabular-nums"
                            />
                          </div>
                        )
                      }
                      if (prop.type === 'string') {
                        return (
                          <div key={key} className="space-y-1.5">
                            <Label className="text-xs">{prop.title ?? key}</Label>
                            <Input
                              value={String(val ?? '')}
                              onChange={(e) => updateSelectedConfig(key, e.target.value)}
                              className="h-8 text-xs"
                            />
                          </div>
                        )
                      }
                      return null
                    })}

                  <div className="space-y-1.5 pt-2 border-t">
                    <div className="flex items-center justify-between">
                      <Label className="text-xs text-muted-foreground">原始配置 JSON</Label>
                      <Button variant="outline" size="sm" className="h-6 text-[11px]" onClick={applyJsonDraft}>
                        应用 JSON
                      </Button>
                    </div>
                    <Textarea
                      value={jsonDraft}
                      onChange={(e) => setJsonDraft(e.target.value)}
                      className="font-mono text-[11px] min-h-[160px]"
                    />
                  </div>
                </div>
              )}
            </ScrollArea>
          </CardContent>
        </Card>
      </div>

      {/* Step-by-Step Single Frame Debugger */}
      {debugRes && (
        <Card>
          <CardHeader className="py-3">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <CardTitle className="text-sm">
                单帧步进调试结果 · 总耗时{' '}
                <span className="font-mono tabular-nums">
                  {(debugRes.totalDurationUs / 1000).toFixed(2)} ms
                </span>{' '}
                ({debugRes.imageWidth}×{debugRes.imageHeight})
              </CardTitle>
              <div className="flex flex-wrap gap-1.5">
                {debugRes.nodes.map((n) => (
                  <Button
                    key={n.nodeId}
                    size="sm"
                    variant={activeDebugNode?.nodeId === n.nodeId ? 'default' : 'outline'}
                    className="h-7 text-xs font-mono"
                    onClick={() => setActiveDebugNode(n)}
                  >
                    {n.nodeId} ({(n.durationUs / 1000).toFixed(1)}ms)
                  </Button>
                ))}
              </div>
            </div>
          </CardHeader>
          {activeDebugNode && (
            <CardContent className="grid grid-cols-1 gap-4 md:grid-cols-2">
              <div className="overflow-hidden rounded-lg border bg-zinc-950 flex items-center justify-center">
                {activeDebugNode.previewJpegBase64 ? (
                  <img
                    src={`data:image/jpeg;base64,${activeDebugNode.previewJpegBase64}`}
                    alt={activeDebugNode.nodeId}
                    className="max-h-[280px] w-auto object-contain"
                  />
                ) : (
                  <span className="text-xs text-zinc-400 py-12">无预览图像</span>
                )}
              </div>
              <ScrollArea className="h-[280px] rounded-lg border bg-muted/40 p-3">
                <pre className="text-[11px] font-mono whitespace-pre-wrap break-all">
                  {JSON.stringify(activeDebugNode.annotations, null, 2)}
                </pre>
              </ScrollArea>
            </CardContent>
          )}
        </Card>
      )}

      {/* Deploy Dialog */}
      <Dialog open={deployOpen} onOpenChange={setDeployOpen}>
        <DialogContent className="max-w-md">
          <DialogHeader>
            <DialogTitle>部署流水线实例</DialogTitle>
            <DialogDescription>
              为 <code className="font-mono text-xs">{currentPipe?.id}</code> 绑定视频流源与生效策略后启动推理
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-4 py-1">
            <div className="space-y-1.5">
              <Label className="text-xs">部署实例名称</Label>
              <Input
                value={deployName}
                onChange={(e) => setDeployName(e.target.value)}
                placeholder="例如：1号传送带质检"
              />
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">绑定视频流 (StreamHub)</Label>
              <Select value={deployStreamId} onValueChange={setDeployStreamId}>
                <SelectTrigger>
                  <SelectValue placeholder="选择视频流" />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="__builtin__">使用流水线内置源节点</SelectItem>
                  {streams.map((s) => (
                    <SelectItem key={s.id} value={s.id}>
                      {s.name} ({s.protocol})
                    </SelectItem>
                  ))}
                </SelectContent>
              </Select>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">绑定生效策略 (Activation Policy)</Label>
              <Select value={deployPolicyId} onValueChange={setDeployPolicyId}>
                <SelectTrigger>
                  <SelectValue placeholder="选择生效策略" />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="__none__">无策略（持续运行）</SelectItem>
                  {policies.map((p) => (
                    <SelectItem key={p.id} value={p.id}>
                      {p.name} ({p.action_mode})
                    </SelectItem>
                  ))}
                </SelectContent>
              </Select>
            </div>
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setDeployOpen(false)}>
              取消
            </Button>
            <Button onClick={() => void handleDeploy()} disabled={busy}>
              <Play className="h-3.5 w-3.5 mr-1.5" />
              {busy ? '部署中...' : '确认部署并运行'}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
    </div>
  )
}
