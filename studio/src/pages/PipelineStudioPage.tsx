import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  Background,
  Controls,
  Handle,
  Position,
  ReactFlow,
  addEdge,
  useEdgesState,
  useNodeConnections,
  useNodesState,
  useReactFlow,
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
  OperatorPort,
  PipelineInfo,
  StreamInfo,
} from '@/lib/types'

type PortDirection = 'input' | 'output'

interface FlowNodeData extends Record<string, unknown> {
  label: string
  typeId: string
  runtime: string
  category: string
  description?: string
  spatialEffect?: string
  nodeKind: 'typed' | 'legacy'
  inputPorts: OperatorPort[]
  outputPorts: OperatorPort[]
  config: Record<string, unknown>
  inputs: Record<string, unknown>
  debugUs?: number
  debugError?: string
}

const CATEGORY_COLORS: Record<string, string> = {
  source: 'border-sky-500/60',
  'image.color': 'border-amber-500/60',
  'image.geometry': 'border-cyan-500/60',
  'image.mask': 'border-violet-500/60',
  'image.filter': 'border-indigo-500/60',
  'image.custom': 'border-pink-500/60',
  value: 'border-slate-400/70',
  preprocess: 'border-zinc-400/70',
  cv_classic: 'border-amber-500/60',
  ai_infer: 'border-emerald-500/60',
  postprocess: 'border-indigo-500/60',
  logic: 'border-rose-500/60',
  sink: 'border-zinc-500/70',
}

const CATEGORY_ORDER = [
  'source',
  'image.color',
  'image.geometry',
  'image.mask',
  'image.filter',
  'image.custom',
  'value',
  'preprocess',
  'ai_infer',
  'cv_classic',
  'postprocess',
  'logic',
  'sink',
]

const CATEGORY_LABELS: Record<string, string> = {
  source: '输入源',
  'image.color': '图像 · 色彩/曝光',
  'image.geometry': '图像 · 几何变换',
  'image.mask': '图像 · 遮罩',
  'image.filter': '图像 · 滤波',
  'image.custom': '自定义节点',
  value: '参数/数值',
  preprocess: '预处理（旧版）',
  ai_infer: 'AI 推理',
  cv_classic: '经典视觉',
  postprocess: '后处理',
  logic: '逻辑/规则',
  sink: '输出终端',
}

const TYPE_STYLE: Record<string, { color: string; shape: string; label: string }> = {
  Frame: { color: '#3b82f6', shape: 'rounded-[3px]', label: '图像帧' },
  Mask: { color: '#a855f7', shape: 'rotate-45 rounded-[2px]', label: '遮罩' },
  Float: { color: '#94a3b8', shape: 'rounded-full', label: '浮点' },
  Int: { color: '#64748b', shape: 'rounded-full', label: '整数' },
  Bool: { color: '#ef4444', shape: 'rounded-full', label: '布尔' },
  String: { color: '#f59e0b', shape: 'rounded-[3px]', label: '文本' },
  Enum: { color: '#f59e0b', shape: 'rounded-[3px]', label: '枚举' },
  Color: { color: '#22c55e', shape: 'rounded-full', label: '颜色' },
  Transform2D: { color: '#14b8a6', shape: 'rounded-[2px]', label: '变换' },
}

function portStyle(type: string) {
  return TYPE_STYLE[type] ?? { color: '#71717a', shape: 'rounded-[3px]', label: type }
}

const FALLBACK_IN: OperatorPort[] = [{ name: 'frame', type: 'Frame', label: '图像帧', required: true }]
const FALLBACK_OUT: OperatorPort[] = [{ name: 'frame', type: 'Frame', label: '图像帧' }]

function isTypedOperator(desc: OperatorDescriptor | undefined, typeId: string) {
  if (desc?.nodeKind) return desc.nodeKind === 'typed'
  return /^(image|mask|value)\./.test(typeId)
}

function defaultLiteralValue(port: OperatorPort): unknown {
  if (port.defaultValue !== undefined) return port.defaultValue
  if (port.type === 'Bool') return false
  if (port.type === 'Int' || port.type === 'Float') return 0
  if (port.type === 'Enum') return port.valueSchema?.enum?.[0] ?? ''
  if (port.type === 'Color') return '#000000'
  if (port.type === 'String') return ''
  return undefined
}

function isEditableLiteral(port: OperatorPort) {
  return Boolean(port.literal) && !['Frame', 'Mask', 'Transform2D'].includes(port.type)
}

function LiteralControl({
  port,
  value,
  onChange,
  disabled,
  compact,
}: {
  port: OperatorPort
  value: unknown
  onChange: (value: unknown) => void
  disabled?: boolean
  compact?: boolean
}) {
  const inputClass = compact
    ? 'nodrag nowheel h-6 w-full rounded border bg-background px-1 text-[10px]'
    : 'nodrag nowheel h-8 text-xs'
  if (port.type === 'Bool') {
    return (
      <input
        type="checkbox"
        className="nodrag nowheel h-3.5 w-3.5 accent-primary"
        checked={Boolean(value)}
        disabled={disabled}
        onChange={(e) => onChange(e.target.checked)}
      />
    )
  }
  if (port.type === 'Enum' || (port.ui?.widget === 'select' && port.valueSchema?.enum)) {
    const options = port.valueSchema?.enum ?? []
    return (
      <select
        className={`${inputClass} border-input`}
        value={String(value ?? '')}
        disabled={disabled}
        onChange={(e) => onChange(e.target.value)}
      >
        {options.map((opt) => (
          <option key={opt} value={opt}>
            {opt}
          </option>
        ))}
      </select>
    )
  }
  if (port.type === 'Int' || port.type === 'Float') {
    return (
      <input
        type="number"
        className={`${inputClass} border-input tabular-nums`}
        step={port.ui?.step ?? (port.type === 'Int' ? 1 : 'any')}
        min={port.valueSchema?.minimum}
        max={port.valueSchema?.maximum}
        value={value === undefined || value === null ? '' : String(value)}
        disabled={disabled}
        onChange={(e) => {
          if (e.target.value === '') return
          const n = Number(e.target.value)
          if (!Number.isNaN(n)) onChange(port.type === 'Int' ? Math.trunc(n) : n)
        }}
      />
    )
  }
  if (port.ui?.widget === 'textarea') {
    return (
      <textarea
        className={`${inputClass} border-input min-h-[46px] font-mono`}
        value={String(value ?? '')}
        disabled={disabled}
        onChange={(e) => onChange(e.target.value)}
      />
    )
  }
  return (
    <input
      type="text"
      className={`${inputClass} border-input ${port.type === 'Color' ? 'font-mono' : ''}`}
      value={String(value ?? '')}
      disabled={disabled}
      onChange={(e) => onChange(e.target.value)}
    />
  )
}

function InputPortRow({
  nodeId,
  port,
  typed,
  inputs,
}: {
  nodeId: string
  port: OperatorPort
  typed: boolean
  inputs: Record<string, unknown>
}) {
  const connections = useNodeConnections({
    id: nodeId,
    handleType: 'target',
    handleId: port.name,
  })
  const rf = useReactFlow<Node<FlowNodeData>>()
  const connected = connections.length > 0
  const style = portStyle(port.type)
  const value = inputs[port.name] ?? port.defaultValue
  const editable = typed && isEditableLiteral(port) && !connected
  return (
    <div className="relative flex min-h-[22px] items-center gap-1.5 pl-2 pr-1">
      <Handle
        type="target"
        position={Position.Left}
        id={port.name}
        className={`!h-2.5 !w-2.5 !border-0 ${style.shape}`}
        style={{ background: style.color, left: -5 }}
      />
      <div className="min-w-0 flex-1">
        <div className="flex items-center gap-1">
          <span className="truncate text-[10px] text-muted-foreground" title={port.name}>
            {port.label ?? port.name}
          </span>
          {port.required && !connected && !editable ? (
            <span className="text-[9px] text-destructive">*</span>
          ) : null}
        </div>
        {editable ? (
          <div className="mt-0.5">
            <LiteralControl
              port={port}
              value={value}
              compact
              onChange={(next) => {
                const current = (rf.getNode(nodeId)?.data as FlowNodeData | undefined)?.inputs ?? {}
                rf.updateNodeData(nodeId, { inputs: { ...current, [port.name]: next } })
              }}
            />
          </div>
        ) : null}
      </div>
      <span className="shrink-0 text-[9px] font-mono text-muted-foreground/70">{port.type}</span>
    </div>
  )
}

function OutputPortRow({ port }: { port: OperatorPort }) {
  const style = portStyle(port.type)
  return (
    <div className="relative flex min-h-[20px] items-center justify-end gap-1.5 pl-2 pr-2">
      <span className="truncate text-right text-[10px] text-muted-foreground" title={port.name}>
        {port.label ?? port.name}
      </span>
      <span className="shrink-0 text-[9px] font-mono text-muted-foreground/70">{port.type}</span>
      <Handle
        type="source"
        position={Position.Right}
        id={port.name}
        className={`!h-2.5 !w-2.5 !border-0 ${style.shape}`}
        style={{ background: style.color, right: -5 }}
      />
    </div>
  )
}

function OperatorNode({ id, data, selected }: NodeProps<Node<FlowNodeData>>) {
  const accent = CATEGORY_COLORS[data.category] ?? 'border-border'
  const inputs = data.inputPorts?.length ? data.inputPorts : FALLBACK_IN
  const outputs = data.outputPorts?.length ? data.outputPorts : FALLBACK_OUT
  return (
    <div
      className={`min-w-[230px] max-w-[270px] rounded-lg border-2 bg-card pb-1.5 shadow-sm transition-shadow ${accent} ${
        selected ? 'ring-2 ring-ring ring-offset-2 ring-offset-background' : ''
      }`}
    >
      <div className="flex items-center justify-between gap-2 border-b px-2.5 py-1.5">
        <span className="truncate text-xs font-semibold" title={data.description ?? data.label}>
          {data.label}
        </span>
        <Badge variant={data.runtime === 'python' ? 'outline' : 'secondary'} className="shrink-0 px-1.5 py-0 text-[9px]">
          {data.runtime === 'python' ? 'Py' : data.nodeKind === 'typed' ? 'T' : 'C++'}
        </Badge>
      </div>
      <div className="pt-1">
        {inputs.map((p) => (
          <InputPortRow
            key={p.name}
            nodeId={id}
            port={p}
            typed={data.nodeKind === 'typed'}
            inputs={data.inputs ?? {}}
          />
        ))}
      </div>
      <div className="mt-1 border-t border-dashed pt-1">
        {outputs.map((p) => (
          <OutputPortRow key={p.name} port={p} />
        ))}
      </div>
      <div className="px-2.5 pt-1 font-mono text-[9px] text-muted-foreground/70">{data.typeId}</div>
      {data.debugUs !== undefined && (
        <div className="mt-0.5 flex items-center justify-between px-2.5 text-[10px] tabular-nums">
          <span className={data.debugError ? 'font-medium text-destructive' : 'text-emerald-600 dark:text-emerald-400'}>
            {data.debugError ? 'ERROR' : `${(data.debugUs / 1000).toFixed(2)} ms`}
          </span>
        </div>
      )}
    </div>
  )
}

const nodeTypes = { operator: OperatorNode }

function splitEndpoint(value: string): { node: string; port?: string } {
  const idx = value.indexOf(':')
  if (idx < 0) return { node: value }
  return { node: value.slice(0, idx), port: value.slice(idx + 1) }
}

function portsForDescriptor(desc: OperatorDescriptor | undefined): {
  inputPorts: OperatorPort[]
  outputPorts: OperatorPort[]
} {
  return {
    inputPorts: desc?.inputPorts?.length ? desc.inputPorts : FALLBACK_IN,
    outputPorts: desc?.outputPorts?.length ? desc.outputPorts : FALLBACK_OUT,
  }
}

function dagToFlow(
  dag: DagSpec,
  opsMap: Map<string, OperatorDescriptor>,
): { nodes: Node<FlowNodeData>[]; edges: Edge[] } {
  const cols = 4
  const savedPositions = dag.ui?.positions ?? {}
  const nodes: Node<FlowNodeData>[] = (dag.nodes ?? []).map((n, idx) => {
    const desc = opsMap.get(n.type)
    const row = Math.floor(idx / cols)
    const col = row % 2 === 0 ? idx % cols : cols - 1 - (idx % cols)
    const typed = isTypedOperator(desc, n.type)
    const { inputPorts, outputPorts } = portsForDescriptor(desc)
    const saved = savedPositions[n.id]
    return {
      id: n.id,
      type: 'operator',
      position: saved ?? { x: 40 + col * 300, y: 50 + row * 180 },
      data: {
        label: desc?.displayName ?? n.id,
        typeId: n.type,
        runtime: desc?.runtime ?? (n.type.startsWith('python.') ? 'python' : 'cpp'),
        category: desc?.category ?? 'cv_classic',
        description: desc?.description,
        spatialEffect: desc?.spatialEffect,
        nodeKind: typed ? 'typed' : 'legacy',
        inputPorts,
        outputPorts,
        config: { ...(n.config ?? {}) },
        inputs: { ...(n.inputs ?? {}) },
      },
    }
  })
  const nodeMap = new Map(nodes.map((n) => [n.id, n]))
  const edges: Edge[] = (dag.edges ?? []).map((e, i) => {
    const src = splitEndpoint(e.from)
    const dst = splitEndpoint(e.to)
    const srcNode = nodeMap.get(src.node)
    const dstNode = nodeMap.get(dst.node)
    const sourceHandle = src.port ?? srcNode?.data.outputPorts[0]?.name ?? 'frame'
    const targetHandle = dst.port ?? dstNode?.data.inputPorts[0]?.name ?? 'frame'
    const srcPort = srcNode?.data.outputPorts.find((p) => p.name === sourceHandle)
    return {
      id: `${e.from}-${e.to}-${i}`,
      source: src.node,
      target: dst.node,
      sourceHandle,
      targetHandle,
      animated: true,
      style: { stroke: portStyle(srcPort?.type ?? 'Frame').color },
    }
  })
  return { nodes, edges }
}

function typeCompatible(source: string, target: string) {
  return source === target || (source === 'Int' && target === 'Float')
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
  const [activeDebugPort, setActiveDebugPort] = useState<string | null>(null)
  const [busy, setBusy] = useState(false)
  const [jsonDraft, setJsonDraft] = useState('')
  const [customImageB64, setCustomImageB64] = useState<string | undefined>(undefined)
  const [paletteSearch, setPaletteSearch] = useState('')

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
      setActiveDebugPort(null)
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
      const draft =
        selectedNode.data.nodeKind === 'typed' ? selectedNode.data.inputs : selectedNode.data.config
      setJsonDraft(JSON.stringify(draft ?? {}, null, 2))
    }
  }, [selectedNodeId]) // eslint-disable-line react-hooks/exhaustive-deps

  const currentPipe = useMemo(
    () => pipelines.find((p) => p.id === selectedPipeId) ?? null,
    [pipelines, selectedPipeId],
  )

  const buildDag = useCallback((): DagSpec => {
    const positions: Record<string, { x: number; y: number }> = {}
    for (const n of nodes) positions[n.id] = { x: Math.round(n.position.x), y: Math.round(n.position.y) }
    return {
      id: selectedPipeId,
      name: currentPipe?.name ?? selectedPipeId,
      execution_mode: currentPipe?.dag.execution_mode ?? 'realtime_stream',
      queue_capacity: currentPipe?.dag.queue_capacity ?? 4,
      nodes: nodes.map((n) => ({
        id: n.id,
        type: n.data.typeId,
        ...(n.data.nodeKind === 'typed'
          ? { inputs: n.data.inputs ?? {} }
          : { config: n.data.config ?? {} }),
      })),
      edges: edges.map((e) => ({
        from: e.sourceHandle ? `${e.source}:${e.sourceHandle}` : e.source,
        to: e.targetHandle ? `${e.target}:${e.targetHandle}` : e.target,
      })),
      ui: { positions },
    }
  }, [currentPipe, edges, nodes, selectedPipeId])

  const findPort = useCallback(
    (nodeId: string | null | undefined, handleId: string | null | undefined, dir: PortDirection) => {
      if (!nodeId) return undefined
      const node = nodes.find((n) => n.id === nodeId)
      if (!node) return undefined
      const ports = dir === 'output' ? node.data.outputPorts : node.data.inputPorts
      return ports.find((p) => p.name === (handleId ?? 'frame')) ?? ports[0]
    },
    [nodes],
  )

  const isValidConnection = useCallback(
    (conn: Connection | Edge) => {
      const sourcePort = findPort(conn.source, conn.sourceHandle, 'output')
      const targetPort = findPort(conn.target, conn.targetHandle, 'input')
      if (!sourcePort || !targetPort) return false
      return typeCompatible(sourcePort.type, targetPort.type)
    },
    [findPort],
  )

  const onConnect = useCallback(
    (conn: Connection) => {
      const sourcePort = findPort(conn.source, conn.sourceHandle, 'output')
      const targetPort = findPort(conn.target, conn.targetHandle, 'input')
      if (!sourcePort || !targetPort) return
      if (!typeCompatible(sourcePort.type, targetPort.type)) {
        toast.error(`类型不兼容：${sourcePort.type} 不能连接到 ${targetPort.type}`)
        return
      }
      const targetHandle = conn.targetHandle ?? 'frame'
      const duplicate = edges.some(
        (e) => e.target === conn.target && (e.targetHandle ?? 'frame') === targetHandle,
      )
      if (duplicate) {
        toast.error('目标输入端口已有一条连线')
        return
      }
      setEdges((eds) =>
        addEdge(
          {
            ...conn,
            animated: true,
            style: { stroke: portStyle(sourcePort.type).color },
          },
          eds,
        ),
      )
    },
    [edges, findPort, setEdges],
  )

  const addOperatorNode = (op: OperatorDescriptor) => {
    const typed = isTypedOperator(op, op.typeId)
    const { inputPorts, outputPorts } = portsForDescriptor(op)
    const defaultCfg: Record<string, unknown> = {}
    for (const [k, schema] of Object.entries(op.configJsonSchema?.properties ?? {})) {
      if (schema.default !== undefined) defaultCfg[k] = schema.default
    }
    const defaultInputs: Record<string, unknown> = {}
    if (typed) {
      for (const p of inputPorts) {
        if (isEditableLiteral(p)) defaultInputs[p.name] = defaultLiteralValue(p)
      }
    }
    const base = op.typeId.split('.').pop() ?? 'node'
    let n = 100 + nodes.length
    while (nodes.some((x) => x.id === `${base}_${n}`)) n += 1
    const id = `${base}_${n}`
    const newNode: Node<FlowNodeData> = {
      id,
      type: 'operator',
      position: { x: 160 + (nodes.length % 5) * 40, y: 100 + (nodes.length % 6) * 36 },
      data: {
        label: op.displayName,
        typeId: op.typeId,
        runtime: op.runtime,
        category: op.category,
        description: op.description,
        spatialEffect: op.spatialEffect,
        nodeKind: typed ? 'typed' : 'legacy',
        inputPorts,
        outputPorts,
        config: defaultCfg,
        inputs: defaultInputs,
      },
    }
    setNodes((ns) => [...ns, newNode])
    setSelectedNodeId(id)
    setJsonDraft(JSON.stringify(typed ? defaultInputs : defaultCfg, null, 2))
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

  const updateSelectedInput = (key: string, val: unknown) => {
    if (!selectedNodeId) return
    setNodes((ns) =>
      ns.map((n) => {
        if (n.id !== selectedNodeId) return n
        const nextInputs = { ...n.data.inputs, [key]: val }
        setJsonDraft(JSON.stringify(nextInputs, null, 2))
        return { ...n, data: { ...n.data, inputs: nextInputs } }
      }),
    )
  }

  const applyJsonDraft = () => {
    if (!selectedNodeId) return
    try {
      const parsed = JSON.parse(jsonDraft) as Record<string, unknown>
      setNodes((ns) =>
        ns.map((n) => {
          if (n.id !== selectedNodeId) return n
          if (n.data.nodeKind === 'typed') return { ...n, data: { ...n.data, inputs: parsed } }
          return { ...n, data: { ...n.data, config: parsed } }
        }),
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
      setActiveDebugPort(null)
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
  const selectedConnectedInputs = useMemo(() => {
    if (!selectedNodeId) return new Set<string>()
    return new Set(
      edges
        .filter((e) => e.target === selectedNodeId)
        .map((e) => e.targetHandle ?? 'frame'),
    )
  }, [edges, selectedNodeId])

  const groupedOperators = useMemo(() => {
    const q = paletteSearch.trim().toLowerCase()
    const filtered = operators.filter((op) => {
      if (!q) return true
      return (
        op.displayName.toLowerCase().includes(q) ||
        op.typeId.toLowerCase().includes(q) ||
        op.description.toLowerCase().includes(q)
      )
    })
    const groups = new Map<string, OperatorDescriptor[]>()
    for (const op of filtered) {
      const cat = op.category || 'other'
      const list = groups.get(cat) ?? []
      list.push(op)
      groups.set(cat, list)
    }
    const ordered: Array<[string, OperatorDescriptor[]]> = []
    for (const cat of CATEGORY_ORDER) {
      if (groups.has(cat)) ordered.push([cat, groups.get(cat)!])
    }
    for (const [cat, list] of groups) {
      if (!CATEGORY_ORDER.includes(cat)) ordered.push([cat, list])
    }
    return ordered
  }, [operators, paletteSearch])

  const activeDebugPortData = useMemo(() => {
    if (!activeDebugNode || !activeDebugPort) return null
    return activeDebugNode.ports?.find((p) => p.port === activeDebugPort) ?? null
  }, [activeDebugNode, activeDebugPort])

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
            <CardTitle className="text-sm">节点库 ({operators.length})</CardTitle>
            <Input
              value={paletteSearch}
              onChange={(e) => setPaletteSearch(e.target.value)}
              placeholder="搜索节点..."
              className="mt-2 h-8 text-xs"
            />
          </CardHeader>
          <CardContent className="p-0">
            <ScrollArea className="h-[520px] px-3 pb-3">
              <div className="space-y-3">
                {groupedOperators.map(([category, ops]) => (
                  <div key={category}>
                    <div className="mb-1 text-[10px] font-semibold uppercase tracking-wide text-muted-foreground">
                      {CATEGORY_LABELS[category] ?? category}
                    </div>
                    <div className="space-y-1.5">
                      {ops.map((op) => (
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
                              {op.runtime === 'python' ? 'Py' : op.nodeKind === 'typed' ? 'T' : 'C++'}
                            </Badge>
                          </div>
                        </button>
                      ))}
                    </div>
                  </div>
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
              isValidConnection={isValidConnection}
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
                    {selectedNode.data.description && (
                      <div className="mt-1 text-[10px] text-muted-foreground">
                        {selectedNode.data.description}
                      </div>
                    )}
                  </div>

                  {selectedNode.data.nodeKind === 'typed'
                    ? selectedNode.data.inputPorts
                        .filter((p) => p.type !== 'Frame' && p.type !== 'Mask' && p.type !== 'Transform2D')
                        .map((p) => {
                          const connected = selectedConnectedInputs.has(p.name)
                          const val = selectedNode.data.inputs[p.name] ?? p.defaultValue
                          return (
                            <div key={p.name} className="space-y-1.5">
                              <div className="flex items-center justify-between gap-2">
                                <Label className="text-xs">
                                  {p.label ?? p.name}
                                  <span className="ml-1 font-mono text-[10px] text-muted-foreground">
                                    {p.type}
                                  </span>
                                </Label>
                                {connected && (
                                  <span className="text-[10px] text-sky-600 dark:text-sky-400">由连线驱动</span>
                                )}
                              </div>
                              <LiteralControl
                                port={p}
                                value={val}
                                disabled={connected || !isEditableLiteral(p)}
                                onChange={(v) => updateSelectedInput(p.name, v)}
                              />
                            </div>
                          )
                        })
                    : selectedDesc?.configJsonSchema?.properties &&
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
                          if (prop.enum) {
                            return (
                              <div key={key} className="space-y-1.5">
                                <Label className="text-xs">{prop.title ?? key}</Label>
                                <select
                                  className="h-8 w-full rounded-md border border-input bg-background px-2 text-xs"
                                  value={String(val ?? '')}
                                  onChange={(e) => updateSelectedConfig(key, e.target.value)}
                                >
                                  {prop.enum.map((opt) => (
                                    <option key={opt} value={opt}>
                                      {opt}
                                    </option>
                                  ))}
                                </select>
                              </div>
                            )
                          }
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
                      <Label className="text-xs text-muted-foreground">
                        原始{selectedNode.data.nodeKind === 'typed' ? '输入' : '配置'} JSON
                      </Label>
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
                    onClick={() => {
                      setActiveDebugNode(n)
                      setActiveDebugPort(null)
                    }}
                  >
                    {n.nodeId} ({(n.durationUs / 1000).toFixed(1)}ms)
                  </Button>
                ))}
              </div>
            </div>
          </CardHeader>
          {activeDebugNode && (
            <CardContent className="space-y-3">
              {activeDebugNode.ports && activeDebugNode.ports.length > 0 && (
                <div className="flex flex-wrap gap-1.5">
                  {activeDebugNode.ports.map((p) => (
                    <Button
                      key={p.port}
                      size="sm"
                      variant={activeDebugPort === p.port ? 'secondary' : 'outline'}
                      className="h-6 text-[11px] font-mono"
                      onClick={() => setActiveDebugPort(activeDebugPort === p.port ? null : p.port)}
                    >
                      {p.port}:{p.type}
                    </Button>
                  ))}
                </div>
              )}
              <div className="grid grid-cols-1 gap-4 md:grid-cols-2">
                <div className="overflow-hidden rounded-lg border bg-zinc-950 flex items-center justify-center">
                  {(activeDebugPortData?.previewJpegBase64 || activeDebugNode.previewJpegBase64) ? (
                    <img
                      src={`data:image/jpeg;base64,${activeDebugPortData?.previewJpegBase64 || activeDebugNode.previewJpegBase64}`}
                      alt={activeDebugNode.nodeId}
                      className="max-h-[280px] w-auto object-contain"
                    />
                  ) : (
                    <span className="text-xs text-zinc-400 py-12">标量/无预览图像</span>
                  )}
                </div>
                <ScrollArea className="h-[280px] rounded-lg border bg-muted/40 p-3">
                  <pre className="text-[11px] font-mono whitespace-pre-wrap break-all">
                    {JSON.stringify(activeDebugPortData ? activeDebugPortData.summary : activeDebugNode.annotations, null, 2)}
                  </pre>
                </ScrollArea>
              </div>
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
