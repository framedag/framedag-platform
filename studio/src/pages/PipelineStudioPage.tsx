// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { createContext, useCallback, useContext, useEffect, useMemo, useState } from 'react'
import {
  Background,
  BaseEdge,
  Controls,
  EdgeLabelRenderer,
  Handle,
  Position,
  ReactFlow,
  addEdge,
  getBezierPath,
  useEdgesState,
  useNodeConnections,
  useNodesState,
  useReactFlow,
  type Connection,
  type Edge,
  type EdgeProps,
  type Node,
  type NodeProps,
} from '@xyflow/react'
import '@xyflow/react/dist/style.css'
import {
  ArrowRight,
  Box,
  Bug,
  ChevronDown,
  ChevronRight,
  Copy,
  Download,
  FileCode2,
  Gauge,
  History,
  Package,
  Play,
  Plug,
  Plus,
  Save,
  Trash2,
  Upload,
  Workflow,
  X,
} from 'lucide-react'
import { toast } from 'sonner'
import { PageHeader } from '@/components/PageHeader'
import { DebugOverlayPreview } from '@/components/studio/DebugOverlayPreview'
import { ModelPickerControl } from '@/components/studio/ModelPickerControl'
import { dagSpecToYaml, yamlToDagSpec } from '@/lib/pipelineYaml'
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
  createDatasetVersion,
  createDeployment,
  createEvaluation,
  debugPipelineFrame,
  deleteCustomOperator,
  fetchCustomOperators,
  fetchDatasetVersions,
  fetchDatasets,
  fetchEvaluation,
  fetchModels,
  fetchOperators,
  fetchPipelineVersions,
  fetchPipelines,
  fetchPolicies,
  fetchStreams,
  importEventsToDatasetVersion,
  saveCustomOperator,
  sendDebugFrameToDataset,
  updatePipeline,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type {
  ActivationPolicyInfo,
  CustomOperatorInfo,
  DagEdgeSpec,
  DagNodeSpec,
  DagSpec,
  DatasetInfo,
  DatasetVersionInfo,
  DebugFrameResponse,
  EvaluationInfo,
  GroupInputSpec,
  GroupOutputSpec,
  ModelInfo,
  NodeDebugOutput,
  NodeGroupDef,
  OperatorDescriptor,
  OperatorPort,
  PipelineInfo,
  StreamInfo,
} from '@/lib/types'
import type { PipelineVersionInfo } from '@/lib/api'

type PortDirection = 'input' | 'output'

const StudioModelsContext = createContext<Map<string, ModelInfo>>(new Map())

const DATA_PORT_TYPES = new Set([
  'Frame',
  'Mask',
  'Transform2D',
  'Detections',
  'Classifications',
  'Keypoints',
  'Polygons',
  'FrameBatch',
  'EventList',
])

const LOW_LEVEL_CATEGORIES = new Set([
  'image.color',
  'image.geometry',
  'image',
  'image.mask',
  'image.filter',
  'value',
  'preprocess',
])

interface FlowNodeData extends Record<string, unknown> {
  label: string
  typeId: string
  runtime: string
  category: string
  description?: string
  spatialEffect?: string
  packId?: string
  packName?: string
  packVersion?: string
  task?: string
  exposedPorts?: string[]
  inputPorts: OperatorPort[]
  outputPorts: OperatorPort[]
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
  group: 'border-teal-500/60',
  value: 'border-slate-400/70',
  preprocess: 'border-zinc-400/70',
  cv_classic: 'border-amber-500/60',
  ai_infer: 'border-emerald-500/60',
  postprocess: 'border-indigo-500/60',
  logic: 'border-rose-500/60',
  sink: 'border-zinc-500/70',
}

const EXECUTION_PROFILES = [
  { id: 'auto_best', label: 'Auto Best' },
  { id: 'nvidia_trt_fp16', label: 'TensorRT FP16' },
  { id: 'intel_ov', label: 'OpenVINO' },
  { id: 'cpu_ort', label: 'ONNX Runtime' },
  { id: 'python_debug', label: 'Python Sandbox' },
]

const CATEGORY_ORDER = [
  'source',
  'ai_infer',
  'vision.cascade',
  'cv_classic',
  'postprocess',
  'logic',
  'sink',
  'group',
  'image.custom',
  'image.color',
  'image.geometry',
  'image',
  'image.mask',
  'image.filter',
  'value',
  'preprocess',
]

const CATEGORY_LABELS: Record<string, string> = {
  source: 'Source',
  'vision.cascade': 'Vision Cascade',
  'image.color': 'Image · Color/Exposure',
  'image.geometry': 'Image · Geometry',
  image: 'Image',
  'image.mask': 'Image · Mask',
  'image.filter': 'Image · Filter',
  'image.custom': 'Custom Node',
  group: 'Node Group',
  value: 'Parameters/Values',
  preprocess: 'Preprocess (Legacy)',
  ai_infer: 'AI Inference',
  cv_classic: 'Classic CV',
  postprocess: 'Post-process',
  logic: 'Logic/Rules',
  sink: 'Sink',
}

const TYPE_STYLE: Record<string, { color: string; shape: string; label: string }> = {
  Frame: { color: '#3b82f6', shape: 'rounded-[3px]', label: 'Frame' },
  FrameBatch: { color: '#2563eb', shape: 'rounded-[3px]', label: 'Batch' },
  Mask: { color: '#a855f7', shape: 'rotate-45 rounded-[2px]', label: 'Mask' },
  Detections: { color: '#10b981', shape: 'rounded-[3px]', label: 'Detections' },
  Classifications: { color: '#06b6d4', shape: 'rounded-[3px]', label: 'Classes' },
  Keypoints: { color: '#14b8a6', shape: 'rounded-[3px]', label: 'Keypoints' },
  Polygons: { color: '#8b5cf6', shape: 'rounded-[3px]', label: 'Polygons' },
  EventList: { color: '#f97316', shape: 'rounded-[3px]', label: 'Events' },
  Float: { color: '#94a3b8', shape: 'rounded-full', label: 'Float' },
  Int: { color: '#64748b', shape: 'rounded-full', label: 'Int' },
  Bool: { color: '#ef4444', shape: 'rounded-full', label: 'Bool' },
  String: { color: '#f59e0b', shape: 'rounded-[3px]', label: 'String' },
  Enum: { color: '#f59e0b', shape: 'rounded-[3px]', label: 'Enum' },
  Color: { color: '#22c55e', shape: 'rounded-full', label: 'Color' },
  Transform2D: { color: '#14b8a6', shape: 'rounded-[2px]', label: 'Transform' },
}

function portStyle(type: string) {
  return TYPE_STYLE[type] ?? { color: '#71717a', shape: 'rounded-[3px]', label: type }
}

const FALLBACK_IN: OperatorPort[] = [{ name: 'frame', type: 'Frame', label: 'Frame', required: true }]
const FALLBACK_OUT: OperatorPort[] = [{ name: 'frame', type: 'Frame', label: 'Frame' }]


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
  return Boolean(port.literal) && !DATA_PORT_TYPES.has(port.type)
}

function isDataPort(port: OperatorPort) {
  return DATA_PORT_TYPES.has(port.type) || !port.literal
}

function JsonLiteralControl({
  value,
  onChange,
  disabled,
  compact,
}: {
  value: unknown
  onChange: (value: unknown) => void
  disabled?: boolean
  compact?: boolean
}) {
  const serialized = JSON.stringify(value ?? {}, null, 2)
  const [text, setText] = useState(() => serialized)
  useEffect(() => {
    setText((prev) => (prev === serialized ? prev : serialized))
  }, [serialized])
  return (
    <textarea
      className={`nodrag nowheel w-full rounded-chip border border-line-strong/70 bg-surface font-mono text-ink shadow-inset-field transition-[border-color,box-shadow] outline-none focus:border-brand focus:ring-2 focus:ring-brand/20 ${
        compact ? 'min-h-[48px] p-1.5 text-[10px]' : 'min-h-[84px] p-2 text-xs'
      }`}
      value={text}
      disabled={disabled}
      onChange={(e) => {
        const next = e.target.value
        setText(next)
        try {
          onChange(JSON.parse(next))
        } catch {
          // Keep editing until valid JSON is entered.
        }
      }}
    />
  )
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
    ? 'nodrag nowheel h-6 w-full min-w-0 rounded-chip border border-line-strong/70 bg-surface px-1.5 text-[10px] text-ink shadow-inset-field outline-none transition-[border-color,box-shadow] focus:border-brand focus:ring-1 focus:ring-brand/20 disabled:opacity-60'
    : 'nodrag nowheel h-8 w-full min-w-0 rounded-control border border-line-strong/70 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none transition-[border-color,box-shadow] focus:border-brand focus:ring-2 focus:ring-brand/20 disabled:opacity-60'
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
        className={`${inputClass} border-line-strong/70`}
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
        className={`${inputClass} tabular-nums`}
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
  if (port.type === 'Json') {
    return (
      <JsonLiteralControl value={value} onChange={onChange} disabled={disabled} compact={compact} />
    )
  }
  if (port.ui?.widget === 'textarea') {
    return (
      <textarea
        className={`${inputClass} min-h-[46px] font-mono`}
        value={String(value ?? '')}
        disabled={disabled}
        onChange={(e) => onChange(e.target.value)}
      />
    )
  }
  return (
    <input
      type="text"
      className={`${inputClass} ${port.type === 'Color' ? 'font-mono' : ''}`}
      value={String(value ?? '')}
      disabled={disabled}
      onChange={(e) => onChange(e.target.value)}
    />
  )
}

function InputPortRow({
  nodeId,
  port,
}: {
  nodeId: string
  port: OperatorPort
}) {
  const { t } = useI18n()
  const connections = useNodeConnections({
    id: nodeId,
    handleType: 'target',
    handleId: port.name,
  })
  const connected = connections.length > 0
  const style = portStyle(port.type)
  return (
    <div className="relative flex min-h-[22px] items-center gap-1.5 pl-2.5 pr-2">
      <Handle
        type="target"
        position={Position.Left}
        id={port.name}
        className={`!h-2.5 !w-2.5 !border-0 ${style.shape}`}
        style={{ background: style.color, left: -5 }}
      />
      <div className="flex min-w-0 flex-1 items-center gap-1">
        <span className="truncate text-[10.5px] text-ink-2" title={port.name}>
          {t(port.label ?? port.name)}
        </span>
        {port.required && !connected && !port.literal ? (
          <span className="text-[9px] text-destructive">*</span>
        ) : null}
      </div>
      <span className="shrink-0 font-mono text-[9px] text-muted-foreground/70">{style.label}</span>
    </div>
  )
}

function OutputPortRow({ port }: { port: OperatorPort }) {
  const { t } = useI18n()
  const style = portStyle(port.type)
  return (
    <div className="relative flex min-h-[20px] items-center justify-end gap-1.5 pl-2 pr-2.5">
      <span className="truncate text-right text-[10.5px] text-ink-2" title={port.name}>
        {t(port.label ?? port.name)}
      </span>
      <span className="shrink-0 font-mono text-[9px] text-muted-foreground/70">{style.label}</span>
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
  const { t } = useI18n()
  const modelsMap = useContext(StudioModelsContext)
  const targetConns = useNodeConnections({ id, handleType: 'target' })
  const connectedSet = useMemo(
    () => new Set(targetConns.map((c) => c.targetHandle ?? 'frame')),
    [targetConns],
  )
  const exposedSet = useMemo(() => new Set(data.exposedPorts ?? []), [data.exposedPorts])

  const accent = CATEGORY_COLORS[data.category] ?? 'border-border'
  const inputs = data.inputPorts?.length ? data.inputPorts : FALLBACK_IN
  const outputs = data.outputPorts?.length ? data.outputPorts : FALLBACK_OUT
  const visibleInputs = inputs.filter(
    (p) => isDataPort(p) || exposedSet.has(p.name) || connectedSet.has(p.name),
  )

  const nodeInputs = data.inputs ?? {}
  const modelId =
    typeof nodeInputs.model_id === 'string' && nodeInputs.model_id
      ? nodeInputs.model_id
      : typeof nodeInputs.model === 'string' && nodeInputs.model
        ? nodeInputs.model
        : ''
  const boundModel = modelId ? modelsMap.get(modelId) : undefined

  const summaryPills = useMemo(() => {
    const pills: string[] = []
    for (const p of inputs) {
      if (isDataPort(p) || p.name === 'model_id' || p.name === 'model') continue
      if (p.ui?.group === 'advanced' || p.type === 'Json') continue
      const val = nodeInputs[p.name] ?? p.defaultValue
      if (val === undefined || val === null || val === '') continue
      const label = p.name.replace(/_/g, ' ')
      pills.push(`${label}: ${typeof val === 'number' ? Number(val.toFixed(3)) : String(val)}`)
      if (pills.length >= 3) break
    }
    return pills
  }, [inputs, nodeInputs])

  return (
    <div
      className={`min-w-[215px] max-w-[265px] rounded-control border bg-card pb-1.5 shadow-card transition-shadow ${accent} ${
        selected ? 'ring-2 ring-brand/50 ring-offset-2 ring-offset-canvas' : ''
      }`}
    >
      <div className="flex items-center justify-between gap-2 border-b border-line px-2.5 py-1.5">
        <span className="truncate text-[11.5px] font-semibold text-ink" title={t(data.description ?? data.label)}>
          {t(data.label)}
        </span>
        <Badge
          variant={data.packId ? 'success' : data.runtime === 'python' ? 'info' : 'secondary'}
          className="shrink-0 px-1.5 py-0 text-[9px]"
        >
          {data.packId ? 'Pack' : data.runtime === 'python' ? 'Py' : data.category === 'group' ? 'G' : 'C++'}
        </Badge>
      </div>

      {data.packId && (
        <div className="flex items-center gap-1 px-2.5 pt-1 text-[9.5px] text-ink-3">
          <Package className="size-2.5 shrink-0" />
          <span className="truncate">{data.packName || data.packId}</span>
        </div>
      )}

      {(modelId || summaryPills.length > 0) && (
        <div className="space-y-1 px-2.5 pt-1.5">
          {modelId && (
            <div className="flex items-center gap-1 rounded bg-inset px-1.5 py-0.5 text-[9.5px] shadow-hairline">
              <Box className="size-2.5 shrink-0 text-emerald-600 dark:text-emerald-400" />
              <span className="min-w-0 flex-1 truncate font-medium text-ink">
                {boundModel
                  ? `${boundModel.name} v${boundModel.versionSeq ?? 1}`
                  : modelId}
              </span>
              {boundModel?.stage && (
                <span
                  className={`shrink-0 rounded px-1 font-mono text-[8px] uppercase ${
                    boundModel.stage === 'production'
                      ? 'bg-emerald-500/15 text-emerald-700 dark:text-emerald-300'
                      : 'bg-muted text-ink-3'
                  }`}
                >
                  {boundModel.stage === 'production' ? 'PROD' : boundModel.stage.slice(0, 4)}
                </span>
              )}
            </div>
          )}
          {summaryPills.length > 0 && (
            <div className="flex flex-wrap gap-1">
              {summaryPills.map((pill) => (
                <span
                  key={pill}
                  className="max-w-full truncate rounded bg-muted/70 px-1.5 py-0.5 font-mono text-[9px] text-ink-2"
                >
                  {pill}
                </span>
              ))}
            </div>
          )}
        </div>
      )}

      {visibleInputs.length > 0 && (
        <div className="pt-1.5">
          {visibleInputs.map((p) => (
            <InputPortRow key={p.name} nodeId={id} port={p} />
          ))}
        </div>
      )}
      <div className="mt-1 border-t border-dashed border-line pt-1">
        {outputs.map((p) => (
          <OutputPortRow key={p.name} port={p} />
        ))}
      </div>
      <div className="px-2.5 pt-1 font-mono text-[9px] text-ink-3">{data.typeId}</div>
      {data.debugUs !== undefined && (
        <div className="mt-0.5 flex items-center justify-between px-2.5 text-[10px] tabular-nums">
          <span className={data.debugError ? 'font-medium text-red' : 'font-medium text-green'}>
            {data.debugError ? 'ERROR' : `${(data.debugUs / 1000).toFixed(2)} ms`}
          </span>
        </div>
      )}
    </div>
  )
}

const nodeTypes = { operator: OperatorNode }

function DeletableEdge({
  id,
  sourceX,
  sourceY,
  targetX,
  targetY,
  sourcePosition,
  targetPosition,
  style,
  selected,
}: EdgeProps) {
  const { t } = useI18n()
  const rf = useReactFlow()
  const [edgePath, labelX, labelY] = getBezierPath({
    sourceX,
    sourceY,
    sourcePosition,
    targetX,
    targetY,
    targetPosition,
  })
  return (
    <>
      <BaseEdge id={id} path={edgePath} style={style} interactionWidth={24} />
      <EdgeLabelRenderer>
        <div
          className="nodrag nopan"
          style={{
            position: 'absolute',
            transform: `translate(-50%, -50%) translate(${labelX}px, ${labelY}px)`,
            pointerEvents: 'all',
          }}
        >
          <button
            type="button"
            aria-label={t('Delete Connection')}
            title={t('Delete Connection')}
            data-testid="edge-delete"
            onClick={(event) => {
              event.stopPropagation()
              event.preventDefault()
              rf.setEdges((current) => current.filter((edge) => edge.id !== id))
              toast.success(t('Connection deleted'))
            }}
            className={`flex size-4 items-center justify-center rounded-full bg-surface text-ink-3 opacity-80 shadow-btn ring-1 ring-line transition-[opacity,color,background-color] duration-150 hover:bg-red-tint hover:text-red hover:opacity-100 ${
              selected ? 'text-ink opacity-100 ring-brand/50' : ''
            }`}
          >
            <X className="size-2.5" />
          </button>
        </div>
      </EdgeLabelRenderer>
    </>
  )
}

const edgeTypes = { deletable: DeletableEdge }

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

export function groupToDescriptor(key: string, def: NodeGroupDef): OperatorDescriptor {
  const inputPorts: OperatorPort[] = (def.inputs ?? []).map(
    ({ target: _target, ...port }) => ({ ...port }),
  )
  const outputPorts: OperatorPort[] = (def.outputs ?? []).map(
    ({ source: _source, ...port }) => ({ ...port }),
  )
  return {
    typeId: `group.${key}`,
    displayName: def.name || key,
    category: 'group',
    runtime: 'group',
    description: def.description || 'User-defined node group (composite node)',
    inputPorts: inputPorts.length ? inputPorts : FALLBACK_IN,
    outputPorts: outputPorts.length ? outputPorts : FALLBACK_OUT,
  }
}

function dagOpsMap(
  ops: OperatorDescriptor[],
  groups: Record<string, NodeGroupDef> | undefined,
): Map<string, OperatorDescriptor> {
  const m = new Map<string, OperatorDescriptor>()
  for (const op of ops) m.set(op.typeId, op)
  for (const [key, def] of Object.entries(groups ?? {})) {
    m.set(`group.${key}`, groupToDescriptor(key, def))
  }
  return m
}


function makeFlowNode(
  id: string,
  n: DagNodeSpec,
  desc: OperatorDescriptor | undefined,
  position: { x: number; y: number },
  exposedPorts?: string[],
): Node<FlowNodeData> {
  const { inputPorts, outputPorts } = portsForDescriptor(desc)
  return {
    id,
    type: 'operator',
    position,
    data: {
      label: desc?.displayName ?? id,
      typeId: n.type,
      runtime: desc?.runtime ?? (n.type.startsWith('python.') ? 'python' : 'cpp'),
      category: desc?.category ?? (n.type.startsWith('group.') ? 'group' : 'cv_classic'),
      description: desc?.description,
      spatialEffect: desc?.spatialEffect,
      packId: desc?.packId,
      packName: desc?.packName,
      packVersion: desc?.packVersion,
      task: desc?.task,
      exposedPorts: exposedPorts ?? [],
      inputPorts,
      outputPorts,
      inputs: { ...n.inputs },
    },
  }
}

function dagToFlow(
  dag: DagSpec,
  opsMap: Map<string, OperatorDescriptor>,
): { nodes: Node<FlowNodeData>[]; edges: Edge[] } {
  const cols = 4
  const savedPositions = dag.ui?.positions ?? {}
  const savedExposed = dag.ui?.exposedPorts ?? {}
  const nodes: Node<FlowNodeData>[] = (dag.nodes ?? []).map((n, idx) => {
    const desc = opsMap.get(n.type)
    const row = Math.floor(idx / cols)
    const col = row % 2 === 0 ? idx % cols : cols - 1 - (idx % cols)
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
        packId: desc?.packId,
        packName: desc?.packName,
        packVersion: desc?.packVersion,
        task: desc?.task,
        exposedPorts: savedExposed[n.id] ?? [],
        inputPorts,
        outputPorts,
        inputs: { ...n.inputs },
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
      type: 'deletable',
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
  initialModelId?: string
  onConsumedInitialModel?: () => void
}

export function PipelineStudioPage({
  onDeployed,
  initialModelId,
  onConsumedInitialModel,
}: Props) {
  const { t } = useI18n()
  const [operators, setOperators] = useState<OperatorDescriptor[]>([])
  const [models, setModels] = useState<ModelInfo[]>([])
  const [pipelines, setPipelines] = useState<PipelineInfo[]>([])
  const [streams, setStreams] = useState<StreamInfo[]>([])
  const [policies, setPolicies] = useState<ActivationPolicyInfo[]>([])
  const [selectedPipeId, setSelectedPipeId] = useState<string>('')
  const [selectedNodeId, setSelectedNodeId] = useState<string | null>(null)
  const [selectedNodeIds, setSelectedNodeIds] = useState<string[]>([])
  const [selectedEdgeIds, setSelectedEdgeIds] = useState<string[]>([])
  const [groups, setGroups] = useState<Record<string, NodeGroupDef>>({})
  const [nodes, setNodes, onNodesChange] = useNodesState<Node<FlowNodeData>>([])
  const [edges, setEdges, onEdgesChange] = useEdgesState<Edge>([])
  const [debugRes, setDebugRes] = useState<DebugFrameResponse | null>(null)
  const [activeDebugNode, setActiveDebugNode] = useState<NodeDebugOutput | null>(null)
  const [activeDebugPort, setActiveDebugPort] = useState<string | null>(null)
  const [busy, setBusy] = useState(false)
  const [jsonDraft, setJsonDraft] = useState('')
  const [showRawJson, setShowRawJson] = useState(false)
  const [showAdvancedParams, setShowAdvancedParams] = useState(false)
  const [showLowLevelPalette, setShowLowLevelPalette] = useState(false)
  const [dataLoaded, setDataLoaded] = useState(false)
  const [customImageB64, setCustomImageB64] = useState<string | undefined>(undefined)
  const [paletteSearch, setPaletteSearch] = useState('')
  const [customOperators, setCustomOperators] = useState<CustomOperatorInfo[]>([])
  const [customOpen, setCustomOpen] = useState(false)
  const [customId, setCustomId] = useState('')
  const [customName, setCustomName] = useState('')
  const [customDescription, setCustomDescription] = useState('')
  const [customSource, setCustomSource] = useState('')

  // Node Group Dialog state
  const [groupOpen, setGroupOpen] = useState(false)
  const [groupKey, setGroupKey] = useState('')
  const [groupName, setGroupName] = useState('')

  // Deploy Dialog state
  const [deployOpen, setDeployOpen] = useState(false)
  const [deployName, setDeployName] = useState('')
  const [deployStreamId, setDeployStreamId] = useState('__builtin__')
  const [deployPolicyId, setDeployPolicyId] = useState('__none__')

  // Version history state
  const [versionsOpen, setVersionsOpen] = useState(false)
  const [versions, setVersions] = useState<PipelineVersionInfo[]>([])
  const [versionsBusy, setVersionsBusy] = useState(false)
  const [versionNote, setVersionNote] = useState('')

  // Evaluation state
  const [evalOpen, setEvalOpen] = useState(false)
  const [evalDatasets, setEvalDatasets] = useState<DatasetInfo[]>([])
  const [evalDatasetId, setEvalDatasetId] = useState('')
  const [evalVersions, setEvalVersions] = useState<DatasetVersionInfo[]>([])
  const [evalVersionId, setEvalVersionId] = useState('')
  const [evalBusy, setEvalBusy] = useState(false)
  const [evalResult, setEvalResult] = useState<EvaluationInfo | null>(null)
  const [evalHistory, setEvalHistory] = useState<EvaluationInfo[]>([])
  const [feedbackDatasetId, setFeedbackDatasetId] = useState('')
  const [sendingFeedback, setSendingFeedback] = useState(false)

  // Execution Profile & bidirectional YAML editor state
  const [executionProfile, setExecutionProfile] = useState<string>('auto_best')
  const [viewMode, setViewMode] = useState<'canvas' | 'yaml'>('canvas')
  const [yamlDraft, setYamlDraft] = useState<string>('')
  const [yamlError, setYamlError] = useState<string>('')

  const modelsMap = useMemo(() => new Map(models.map((m) => [m.id, m])), [models])

  const groupOperators = useMemo(
    () => Object.entries(groups).map(([key, def]) => groupToDescriptor(key, def)),
    [groups],
  )
  const allOperators = useMemo(() => [...operators, ...groupOperators], [operators, groupOperators])
  const opsMap = useMemo(() => dagOpsMap(operators, groups), [operators, groups])

  const loadPipelineIntoCanvas = useCallback(
    (pipe: PipelineInfo, baseOps: OperatorDescriptor[]) => {
      const pipeGroups = pipe.dag.groups ?? {}
      setGroups(pipeGroups)
      setExecutionProfile(pipe.dag.executionProfile || 'auto_best')
      setYamlError('')
      const map = dagOpsMap(baseOps, pipeGroups)
      const f = dagToFlow(pipe.dag, map)
      const initialNodeId = f.nodes[0]?.id ?? null
      setNodes(
        initialNodeId
          ? f.nodes.map((node) => ({ ...node, selected: node.id === initialNodeId }))
          : f.nodes,
      )
      setEdges(f.edges)
      setSelectedNodeId(initialNodeId)
      setSelectedNodeIds((prev) => {
        const next = initialNodeId ? [initialNodeId] : []
        return prev.length === next.length && prev.every((id, i) => id === next[i]) ? prev : next
      })
      setSelectedEdgeIds((prev) => (prev.length === 0 ? prev : []))
      setDebugRes(null)
      setActiveDebugNode(null)
      setActiveDebugPort(null)
    },
    [setEdges, setNodes],
  )

  useEffect(() => {
    void (async () => {
      try {
        const [ops, pipes, strms, pols, customOps, mdls] = await Promise.all([
          fetchOperators(),
          fetchPipelines(),
          fetchStreams().catch(() => [] as StreamInfo[]),
          fetchPolicies().catch(() => [] as ActivationPolicyInfo[]),
          fetchCustomOperators().catch(() => [] as CustomOperatorInfo[]),
          fetchModels().catch(() => [] as ModelInfo[]),
        ])
        setOperators(ops)
        setPipelines(pipes)
        setStreams(strms)
        setPolicies(pols)
        setCustomOperators(customOps)
        setModels(mdls)
        if (strms.length > 0) setDeployStreamId(strms[0].id)
        if (pols.length > 0) setDeployPolicyId(pols[0].id)
        if (pipes.length > 0 && !initialModelId) {
          setSelectedPipeId(pipes[0].id)
          loadPipelineIntoCanvas(pipes[0], ops)
        } else if (pipes.length > 0) {
          setSelectedPipeId(pipes[0].id)
        }
        setDataLoaded(true)
      } catch (err) {
        toast.error(err instanceof Error ? err.message : t('Failed to load operators / pipelines'))
      }
    })()
  }, [initialModelId, loadPipelineIntoCanvas, t])

  // 1-Click Train / Model Library -> Inference Orchestration handoff.
  useEffect(() => {
    if (!dataLoaded || !initialModelId) return
    const mdl = models.find((m) => m.id === initialModelId)
    if (!mdl) {
      onConsumedInitialModel?.()
      return
    }
    const matchedOp =
      operators.find(
        (op) =>
          mdl.packId &&
          op.packId === mdl.packId &&
          (!mdl.task || !op.task || op.task === mdl.task),
      ) ??
      operators.find((op) => mdl.task && op.task === mdl.task) ??
      operators.find((op) =>
        op.inputPorts.some((p) => p.ui?.widget === 'model_select' || p.name === 'model_id'),
      )
    if (!matchedOp) {
      toast.error(t('No compatible inference operator found for model {name}', { name: mdl.name }))
      onConsumedInitialModel?.()
      return
    }
    const srcOp = operators.find((op) => op.typeId === 'source.test_pattern')
    const sinkOp = operators.find((op) => op.typeId === 'sink.event')
    const map = dagOpsMap(operators, {})
    const inferDefaults: Record<string, unknown> = { model_id: mdl.id }
    for (const p of matchedOp.inputPorts) {
      if (isEditableLiteral(p) && p.name !== 'model_id' && p.defaultValue !== undefined) {
        inferDefaults[p.name] = p.defaultValue
      }
    }
    const srcNode = makeFlowNode(
      'src',
      { id: 'src', type: srcOp?.typeId ?? 'source.test_pattern', inputs: { width: 640, height: 360, target_fps: 15 } },
      srcOp ?? map.get('source.test_pattern'),
      { x: 40, y: 120 },
    )
    const inferNode = makeFlowNode(
      'infer',
      { id: 'infer', type: matchedOp.typeId, inputs: inferDefaults },
      matchedOp,
      { x: 340, y: 120 },
    )
    const sinkNode = makeFlowNode(
      'sink',
      { id: 'sink', type: sinkOp?.typeId ?? 'sink.event', inputs: {} },
      sinkOp ?? map.get('sink.event'),
      { x: 660, y: 120 },
    )
    const newNodes = [srcNode, { ...inferNode, selected: true }, sinkNode]
    const newEdges: Edge[] = [
      {
        id: 'handoff-src-infer',
        source: 'src',
        target: 'infer',
        sourceHandle: srcNode.data.outputPorts[0]?.name ?? 'frame',
        targetHandle: inferNode.data.inputPorts.find((p) => isDataPort(p))?.name ?? 'frame',
        type: 'deletable',
        animated: true,
        style: { stroke: portStyle('Frame').color },
      },
      {
        id: 'handoff-infer-sink',
        source: 'infer',
        target: 'sink',
        sourceHandle: inferNode.data.outputPorts[0]?.name ?? 'frame',
        targetHandle: sinkNode.data.inputPorts.find((p) => isDataPort(p))?.name ?? 'frame',
        type: 'deletable',
        animated: true,
        style: { stroke: portStyle('Frame').color },
      },
    ]
    setGroups({})
    setNodes(newNodes)
    setEdges(newEdges)
    setSelectedNodeId('infer')
    setSelectedNodeIds(['infer'])
    setSelectedEdgeIds([])
    setDebugRes(null)
    setActiveDebugNode(null)
    setActiveDebugPort(null)
    toast.success(
      t('Loaded {model} with {op}. Click Step Debug Single Frame or Save to continue.', {
        model: mdl.name,
        op: matchedOp.displayName,
      }),
    )
    onConsumedInitialModel?.()
  }, [dataLoaded, initialModelId, models, onConsumedInitialModel, operators, setEdges, setNodes, t])

  const selectedNode = useMemo(
    () => nodes.find((n) => n.id === selectedNodeId) ?? null,
    [nodes, selectedNodeId],
  )
  const selectedEdge = useMemo(
    () => edges.find((e) => selectedEdgeIds.includes(e.id)) ?? null,
    [edges, selectedEdgeIds],
  )
  const effectiveSelectedNodeIds = useMemo(() => {
    if (selectedNodeIds.length > 0) return selectedNodeIds
    return selectedNodeId ? [selectedNodeId] : []
  }, [selectedNodeId, selectedNodeIds])
  const selectedCount = effectiveSelectedNodeIds.length + selectedEdgeIds.length
  const deleteActionLabel =
    selectedCount > 1
      ? t('Delete Selected ({count})', { count: selectedCount })
      : selectedEdge && !selectedNode
        ? t('Delete Connection')
        : t('Delete Node')

  // Keep selection state honest when nodes/edges are removed (for example via
  // the inline × button on a connection).
  useEffect(() => {
    setSelectedNodeIds((prev) => {
      const next = prev.filter((id) => nodes.some((n) => n.id === id))
      return next.length === prev.length ? prev : next
    })
    setSelectedNodeId((prev) => (prev && nodes.some((n) => n.id === prev) ? prev : null))
  }, [nodes])

  useEffect(() => {
    setSelectedEdgeIds((prev) => {
      const next = prev.filter((id) => edges.some((e) => e.id === id))
      return next.length === prev.length ? prev : next
    })
  }, [edges])

  // React Flow calls onSelectionChange on every render with a fresh array.
  // Compare IDs and keep the previous state reference when nothing changed,
  // otherwise React 19 throws "Maximum update depth exceeded".
  const handleSelectionChange = useCallback(
    ({
      nodes: selectedNodes,
      edges: selectedEdges,
    }: {
      nodes: Array<{ id: string }>
      edges?: Array<{ id: string }>
    }) => {
      const nextNodeIds = selectedNodes.map((n) => n.id)
      const nextEdgeIds = (selectedEdges ?? []).map((e) => e.id)
      setSelectedNodeIds((prev) => {
        if (
          prev.length === nextNodeIds.length &&
          prev.every((id, index) => id === nextNodeIds[index])
        ) {
          return prev
        }
        return nextNodeIds
      })
      setSelectedEdgeIds((prev) => {
        if (
          prev.length === nextEdgeIds.length &&
          prev.every((id, index) => id === nextEdgeIds[index])
        ) {
          return prev
        }
        return nextEdgeIds
      })
      setSelectedNodeId((prev) => {
        if (prev && nextNodeIds.includes(prev)) return prev
        if (nextNodeIds.length > 0) return nextNodeIds[nextNodeIds.length - 1]
        return prev
      })
    },
    [],
  )

  const deleteSelection = useCallback(() => {
    const nodeIds = new Set(effectiveSelectedNodeIds)
    if (selectedNodeId) nodeIds.add(selectedNodeId)
    const edgeIds = new Set(selectedEdgeIds)
    if (nodeIds.size === 0 && edgeIds.size === 0) return
    setNodes((ns) => ns.filter((n) => !nodeIds.has(n.id)))
    setEdges((es) =>
      es.filter(
        (e) => !edgeIds.has(e.id) && !nodeIds.has(e.source) && !nodeIds.has(e.target),
      ),
    )
    setSelectedNodeId(null)
    setSelectedNodeIds([])
    setSelectedEdgeIds([])
    const count = nodeIds.size + edgeIds.size
    toast.success(t('Deleted {count} item(s)', { count }))
  }, [
    effectiveSelectedNodeIds,
    selectedEdgeIds,
    selectedNodeId,
    setEdges,
    setNodes,
    t,
  ])

  // Delete/Backspace removes the current selection while typing in inputs is
  // still safe. React Flow's built-in key handler is disabled below so both
  // nodes and connections follow the same deletion path.
  useEffect(() => {
    const onKeyDown = (event: KeyboardEvent) => {
      if (event.key !== 'Delete' && event.key !== 'Backspace') return
      if (event.metaKey || event.ctrlKey || event.altKey) return
      if (customOpen || groupOpen || deployOpen) return
      const target = event.target as HTMLElement | null
      if (target?.closest('input, textarea, select, [contenteditable="true"]')) return
      if (selectedCount === 0) return
      event.preventDefault()
      deleteSelection()
    }
    window.addEventListener('keydown', onKeyDown)
    return () => window.removeEventListener('keydown', onKeyDown)
  }, [customOpen, deleteSelection, deployOpen, groupOpen, selectedCount])

  useEffect(() => {
    if (selectedNode) {
      setJsonDraft(JSON.stringify(selectedNode.data.inputs ?? {}, null, 2))
    }
  }, [selectedNodeId]) // eslint-disable-line react-hooks/exhaustive-deps

  const currentPipe = useMemo(
    () => pipelines.find((p) => p.id === selectedPipeId) ?? null,
    [pipelines, selectedPipeId],
  )

  const buildDag = useCallback((): DagSpec => {
    const positions: Record<string, { x: number; y: number }> = {}
    const exposedPorts: Record<string, string[]> = {}
    for (const n of nodes) {
      positions[n.id] = { x: Math.round(n.position.x), y: Math.round(n.position.y) }
      if (n.data.exposedPorts && n.data.exposedPorts.length > 0) {
        exposedPorts[n.id] = [...n.data.exposedPorts]
      }
    }
    return {
      id: selectedPipeId,
      name: currentPipe?.name ?? selectedPipeId,
      execution_mode: currentPipe?.dag.execution_mode ?? 'realtime_stream',
      executionProfile,
      queue_capacity: currentPipe?.dag.queue_capacity ?? 4,
      nodes: nodes.map((n) => {
        const connected = new Set(
          edges
            .filter((e) => e.target === n.id)
            .map((e) => e.targetHandle ?? 'frame'),
        )
        const literals: Record<string, unknown> = {}
        for (const [k, v] of Object.entries(n.data.inputs ?? {})) {
          if (!connected.has(k)) literals[k] = v
        }
        return { id: n.id, type: n.data.typeId, inputs: literals }
      }),
      edges: edges.map((e) => ({
        from: e.sourceHandle ? `${e.source}:${e.sourceHandle}` : e.source,
        to: e.targetHandle ? `${e.target}:${e.targetHandle}` : e.target,
      })),
      ...(Object.keys(groups).length > 0 ? { groups } : {}),
      ui: {
        positions,
        ...(Object.keys(exposedPorts).length > 0 ? { exposedPorts } : {}),
      },
    }
  }, [currentPipe, edges, executionProfile, groups, nodes, selectedPipeId])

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
      if (sourcePort.variadic && !targetPort.variadic) return false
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
        toast.error(t('Incompatible types: {source} cannot connect to {target}', { source: sourcePort.type, target: targetPort.type }))
        return
      }
      if (sourcePort.variadic && !targetPort.variadic) {
        toast.error(t('Variadic frame output can only connect to a variadic Frame input'))
        return
      }
      const targetHandle = conn.targetHandle ?? 'frame'
      const duplicate =
        !targetPort.variadic &&
        edges.some(
          (e) => e.target === conn.target && (e.targetHandle ?? 'frame') === targetHandle,
        )
      if (duplicate) {
        toast.error(t('Target input port already has a connection'))
        return
      }
      setEdges((eds) =>
        addEdge(
          {
            ...conn,
            type: 'deletable',
            animated: true,
            style: { stroke: portStyle(sourcePort.type).color },
          },
          eds,
        ),
      )
    },
    [edges, findPort, setEdges, t],
  )

  const addOperatorNode = (op: OperatorDescriptor) => {
    const { inputPorts, outputPorts } = portsForDescriptor(op)
    const defaultInputs: Record<string, unknown> = {}
    for (const p of inputPorts) {
      if (isEditableLiteral(p)) defaultInputs[p.name] = defaultLiteralValue(p)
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
        packId: op.packId,
        packName: op.packName,
        packVersion: op.packVersion,
        task: op.task,
        exposedPorts: [],
        inputPorts,
        outputPorts,
        inputs: defaultInputs,
      },
    }
    setNodes((ns) => [
      ...ns.map((node) => (node.selected ? { ...node, selected: false } : node)),
      { ...newNode, selected: true },
    ])
    setSelectedNodeId(id)
    setSelectedNodeIds([id])
    setSelectedEdgeIds([])
    setJsonDraft(JSON.stringify(defaultInputs, null, 2))
  }

  const toggleExposedPort = (portName: string) => {
    if (!selectedNodeId) return
    setNodes((ns) =>
      ns.map((n) => {
        if (n.id !== selectedNodeId) return n
        const current = n.data.exposedPorts ?? []
        const next = current.includes(portName)
          ? current.filter((p) => p !== portName)
          : [...current, portName]
        return { ...n, data: { ...n.data, exposedPorts: next } }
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
        ns.map((n) =>
          n.id === selectedNodeId ? { ...n, data: { ...n.data, inputs: parsed } } : n,
        ),
      )
      toast.success(t('Node JSON configuration applied'))
    } catch {
      toast.error(t('Invalid JSON'))
    }
  }

  const openGroupDialog = () => {
    if (selectedNodeIds.length === 0) {
      toast.error(t('Select at least one node on the canvas (hold Shift for multi-select)'))
      return
    }
    let n = 1
    while (groups[`group_${n}`]) n += 1
    setGroupKey(`group_${n}`)
    setGroupName(t('Node Group {n}', { n }))
    setGroupOpen(true)
  }

  const safePortName = (raw: string) => raw.replace(/[^A-Za-z0-9_]+/g, '_').replace(/^_+|_+$/g, '') || 'port'

  const uniqueName = (base: string, used: Set<string>) => {
    let name = base
    let idx = 2
    while (used.has(name)) name = `${base}_${idx++}`
    used.add(name)
    return name
  }

  const parseEdgeRef = (ref: string, fallbackPort = 'frame') => {
    const idx = ref.indexOf(':')
    if (idx < 0) return { node: ref, port: fallbackPort }
    return { node: ref.slice(0, idx), port: ref.slice(idx + 1) }
  }

  const createNodeGroup = () => {
    const key = groupKey.trim()
    if (!/^[A-Za-z0-9_.-]+$/.test(key)) {
      toast.error(t('Node group key may only contain letters, digits, underscores, dots and hyphens'))
      return
    }
    if (groups[key]) {
      toast.error(t('Node group key already exists: {key}', { key }))
      return
    }
    const selectedSet = new Set(selectedNodeIds)
    const selectedNodes = nodes.filter((n) => selectedSet.has(n.id))
    if (selectedNodes.length === 0) {
      toast.error(t('No nodes selected'))
      return
    }
    const selectedEdges = edges.filter((e) => selectedSet.has(e.source) || selectedSet.has(e.target))
    const connectedInputs = new Map<string, Set<string>>()
    for (const e of selectedEdges) {
      if (!selectedSet.has(e.target)) continue
      const port = e.targetHandle ?? 'frame'
      const set = connectedInputs.get(e.target) ?? new Set<string>()
      set.add(port)
      connectedInputs.set(e.target, set)
    }
    const internalNodes: DagNodeSpec[] = selectedNodes.map((n) => {
      const omit = connectedInputs.get(n.id) ?? new Set<string>()
      const literals: Record<string, unknown> = {}
      for (const [k, v] of Object.entries(n.data.inputs ?? {})) {
        if (!omit.has(k)) literals[k] = v
      }
      return { id: n.id, type: n.data.typeId, inputs: literals }
    })
    const internalEdges: DagEdgeSpec[] = []
    const groupInputs: GroupInputSpec[] = []
    const groupOutputs: GroupOutputSpec[] = []
    const usedInputs = new Set<string>()
    const usedOutputs = new Set<string>()
    const inputEdgeName = new Map<string, string>()
    const outputEdgeName = new Map<string, string>()
    for (const e of selectedEdges) {
      const srcIn = selectedSet.has(e.source)
      const dstIn = selectedSet.has(e.target)
      const srcHandle = e.sourceHandle ?? 'frame'
      const dstHandle = e.targetHandle ?? 'frame'
      if (srcIn && dstIn) {
        internalEdges.push({ from: `${e.source}:${srcHandle}`, to: `${e.target}:${dstHandle}` })
      } else if (!srcIn && dstIn) {
        const targetNode = nodes.find((n) => n.id === e.target)
        const port = targetNode?.data.inputPorts.find((p) => p.name === dstHandle) ?? FALLBACK_IN[0]
        const name = uniqueName(safePortName(`${e.target}_${dstHandle}`), usedInputs)
        inputEdgeName.set(e.id, name)
        groupInputs.push({
          name,
          label: port.label ?? dstHandle,
          type: port.type,
          required: true,
          literal: port.literal,
          defaultValue: targetNode?.data.inputs?.[dstHandle] ?? port.defaultValue,
          valueSchema: port.valueSchema,
          ui: port.ui,
          target: `${e.target}:${dstHandle}`,
        })
      } else if (srcIn && !dstIn) {
        const sourceNode = nodes.find((n) => n.id === e.source)
        const port = sourceNode?.data.outputPorts.find((p) => p.name === srcHandle) ?? FALLBACK_OUT[0]
        const name = uniqueName(safePortName(`${e.source}_${srcHandle}`), usedOutputs)
        outputEdgeName.set(e.id, name)
        groupOutputs.push({
          name,
          label: port.label ?? srcHandle,
          type: port.type,
          source: `${e.source}:${srcHandle}`,
        })
      }
    }
    const def: NodeGroupDef = {
      name: groupName.trim() || key,
      description: '',
      inputs: groupInputs,
      outputs: groupOutputs,
      nodes: internalNodes,
      edges: internalEdges,
    }
    let n = 100 + nodes.length
    while (nodes.some((x) => x.id === `group_${key}_${n}`)) n += 1
    const groupNodeId = `group_${key}_${n}`
    const avgX = selectedNodes.reduce((acc, n2) => acc + n2.position.x, 0) / selectedNodes.length
    const avgY = selectedNodes.reduce((acc, n2) => acc + n2.position.y, 0) / selectedNodes.length
    const descriptor = groupToDescriptor(key, def)
    const defaultInputs: Record<string, unknown> = {}
    for (const p of descriptor.inputPorts) {
      if (isEditableLiteral(p)) defaultInputs[p.name] = defaultLiteralValue(p)
    }
    const groupNode = makeFlowNode(
      groupNodeId,
      { id: groupNodeId, type: descriptor.typeId, inputs: defaultInputs },
      descriptor,
      { x: avgX, y: avgY },
    )
    const keptNodes = nodes.filter((n2) => !selectedSet.has(n2.id))
    const keptEdges = edges.filter((e) => !selectedSet.has(e.source) && !selectedSet.has(e.target))
    const newEdges: Edge[] = []
    for (const e of selectedEdges) {
      const srcIn = selectedSet.has(e.source)
      const dstIn = selectedSet.has(e.target)
      if (!srcIn && dstIn) {
        const inName = inputEdgeName.get(e.id)
        if (!inName) continue
        newEdges.push({
          id: `ge_in_${Date.now()}_${newEdges.length}`,
          source: e.source,
          sourceHandle: e.sourceHandle,
          target: groupNodeId,
          targetHandle: inName,
          type: 'deletable',
          animated: true,
          style: e.style,
        })
      } else if (srcIn && !dstIn) {
        const outName = outputEdgeName.get(e.id)
        if (!outName) continue
        const outPort = descriptor.outputPorts.find((p) => p.name === outName)
        newEdges.push({
          id: `ge_out_${Date.now()}_${newEdges.length}`,
          source: groupNodeId,
          sourceHandle: outName,
          target: e.target,
          targetHandle: e.targetHandle,
          type: 'deletable',
          animated: true,
          style: { stroke: portStyle(outPort?.type ?? 'Frame').color },
        })
      }
    }
    setGroups((g) => ({ ...g, [key]: def }))
    setNodes([...keptNodes, groupNode])
    setEdges([...keptEdges, ...newEdges])
    setSelectedNodeId(groupNodeId)
    setSelectedNodeIds([groupNodeId])
    setGroupOpen(false)
    setJsonDraft(JSON.stringify(defaultInputs, null, 2))
    toast.success(t('Created node group {name} ({count} internal nodes)', { name: def.name ?? key, count: internalNodes.length }))
  }

  const ungroupSelected = () => {
    if (!selectedNodeId) return
    const groupNode = nodes.find((n) => n.id === selectedNodeId)
    if (!groupNode || !groupNode.data.typeId.startsWith('group.')) {
      toast.error(t('Select a node group node'))
      return
    }
    const key = groupNode.data.typeId.slice(6)
    const def = groups[key]
    if (!def) {
      toast.error(t('Node group definition not found: {key}', { key }))
      return
    }
    const prefix = `${groupNode.id}_`
    const idMap = new Map<string, string>()
    for (const inner of def.nodes) idMap.set(inner.id, `${prefix}${inner.id}`)
    const descForType = (typeId: string) => {
      const existing = opsMap.get(typeId)
      if (existing) return existing
      if (typeId.startsWith('group.')) {
        const nested = groups[typeId.slice(6)]
        if (nested) return groupToDescriptor(typeId.slice(6), nested)
      }
      return undefined
    }
    const newNodes = def.nodes.map((inner, idx) => {
      const flatId = idMap.get(inner.id)!
      const desc = descForType(inner.type)
      const node = makeFlowNode(
        flatId,
        inner,
        desc,
        { x: groupNode.position.x + (idx % 3) * 220, y: groupNode.position.y + Math.floor(idx / 3) * 160 },
      )
      return node
    })
    const newEdges: Edge[] = []
    const styleForPort = (nodeId: string, handle: string, dir: PortDirection) => {
      const n = newNodes.find((x) => x.id === nodeId)
      const ports = dir === 'output' ? n?.data.outputPorts : n?.data.inputPorts
      return { stroke: portStyle(ports?.find((p) => p.name === handle)?.type ?? 'Frame').color }
    }
    for (const e of def.edges) {
      const src = parseEdgeRef(e.from)
      const dst = parseEdgeRef(e.to)
      const source = idMap.get(src.node)
      const target = idMap.get(dst.node)
      if (!source || !target) continue
      newEdges.push({
        id: `ue_${Date.now()}_${newEdges.length}`,
        source,
        sourceHandle: src.port,
        target,
        targetHandle: dst.port,
        type: 'deletable',
        animated: true,
        style: styleForPort(source, src.port, 'output'),
      })
    }
    const keptEdges = edges.filter((e) => e.source !== groupNode.id && e.target !== groupNode.id)
    for (const e of edges) {
      if (e.target === groupNode.id) {
        const spec = def.inputs.find((p) => p.name === (e.targetHandle ?? 'frame'))
        if (!spec) continue
        const tgt = parseEdgeRef(spec.target)
        const target = idMap.get(tgt.node)
        if (!target) continue
        newEdges.push({
          id: `ue_in_${Date.now()}_${newEdges.length}`,
          source: e.source,
          sourceHandle: e.sourceHandle,
          target,
          targetHandle: tgt.port,
          type: 'deletable',
          animated: true,
          style: e.style,
        })
      } else if (e.source === groupNode.id) {
        const spec = def.outputs.find((p) => p.name === (e.sourceHandle ?? 'frame'))
        if (!spec) continue
        const src = parseEdgeRef(spec.source)
        const source = idMap.get(src.node)
        if (!source) continue
        newEdges.push({
          id: `ue_out_${Date.now()}_${newEdges.length}`,
          source,
          sourceHandle: src.port,
          target: e.target,
          targetHandle: e.targetHandle,
          type: 'deletable',
          animated: true,
          style: styleForPort(source, src.port, 'output'),
        })
      }
    }
    setNodes([...nodes.filter((n) => n.id !== groupNode.id), ...newNodes])
    setEdges([...keptEdges, ...newEdges])
    setSelectedNodeId(newNodes[0]?.id ?? null)
    setSelectedNodeIds([])
    toast.success(t('Expanded node group {name}', { name: def.name ?? key }))
  }

  const customTemplate = (name: string) =>
    `"""FrameDAG custom Python operator."""\nfrom framedag_sdk import FrameView, operator, with_image\n\n@operator("${name || 'my_operator'}")\ndef ${name || 'my_operator'}(frame: FrameView, config):\n    img = frame.array\n    ann = dict(frame.annotations)\n    ann["custom"] = {"operator": "${name || 'my_operator'}"}\n    return with_image(ann, img, "BGR8")\n`

  const startNewCustomOperator = () => {
    let idx = customOperators.length + 1
    let id = `my_operator_${idx}`
    while (customOperators.some((o) => o.id === id)) idx += 1
    if (customOperators.some((o) => o.id === id)) id = `my_operator_${idx}`
    setCustomId(id)
    setCustomName(id)
    setCustomDescription('')
    setCustomSource(customTemplate(id))
  }

  const openCustomDialog = () => {
    if (customOperators.length > 0 && !customId) {
      const first = customOperators[0]
      setCustomId(first.id)
      setCustomName(first.name)
      setCustomDescription(first.description)
      setCustomSource(first.source)
    } else if (customOperators.length === 0 && !customId) {
      startNewCustomOperator()
    }
    setCustomOpen(true)
  }

  const selectCustomOperator = (op: CustomOperatorInfo) => {
    setCustomId(op.id)
    setCustomName(op.name)
    setCustomDescription(op.description)
    setCustomSource(op.source)
  }

  const handleSaveCustomOperator = async () => {
    const id = customId.trim()
    if (!/^[A-Za-z_][A-Za-z0-9_.-]{0,63}$/.test(id)) {
      toast.error(t('Operator name must start with a letter/underscore and contain only letters, digits, underscores, dots and hyphens'))
      return
    }
    if (!customSource.trim()) {
      toast.error(t('Please enter operator code'))
      return
    }
    try {
      const saved = await saveCustomOperator({
        id,
        name: customName.trim() || id,
        description: customDescription.trim(),
        source: customSource,
      })
      setCustomOperators((ops) => {
        const rest = ops.filter((o) => o.id !== saved.id)
        return [saved, ...rest].sort((a, b) => b.updatedAt - a.updatedAt)
      })
      toast.success(t('Saved custom operator {id}', { id: saved.id }))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to save custom operator'))
    }
  }

  const handleDeleteCustomOperator = async () => {
    if (!customId) return
    if (!customOperators.some((o) => o.id === customId)) {
      toast.error(t('Save the custom operator first'))
      return
    }
    try {
      await deleteCustomOperator(customId)
      const rest = customOperators.filter((o) => o.id !== customId)
      setCustomOperators(rest)
      if (rest.length > 0) selectCustomOperator(rest[0])
      else startNewCustomOperator()
      toast.success(t('Deleted custom operator'))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    }
  }

  const insertCustomOperatorNode = () => {
    const id = customId.trim()
    if (!customOperators.some((o) => o.id === id)) {
      toast.error(t('Save the custom operator before inserting a node'))
      return
    }
    const desc = opsMap.get('python.custom_op')
    if (!desc) {
      toast.error(t('Worker does not provide the python.custom_op node yet'))
      return
    }
    const { inputPorts, outputPorts } = portsForDescriptor(desc)
    const defaultInputs: Record<string, unknown> = {}
    for (const p of inputPorts) {
      if (isEditableLiteral(p)) defaultInputs[p.name] = defaultLiteralValue(p)
    }
    defaultInputs.operator = id
    defaultInputs.params = {}
    defaultInputs.timeout_ms = 1500
    let n = 1
    while (nodes.some((x) => x.id === `custom_${id}_${n}`)) n += 1
    const nodeId = `custom_${id}_${n}`
    const newNode: Node<FlowNodeData> = {
      id: nodeId,
      type: 'operator',
      position: { x: 200 + (nodes.length % 5) * 40, y: 120 + (nodes.length % 6) * 36 },
      data: {
        label: customName.trim() || id,
        typeId: 'python.custom_op',
        runtime: desc.runtime,
        category: desc.category,
        description: desc.description,
        spatialEffect: desc.spatialEffect,
        inputPorts,
        outputPorts,
        inputs: defaultInputs,
      },
    }
    setNodes((ns) => [...ns, newNode])
    setSelectedNodeId(nodeId)
    setSelectedNodeIds([nodeId])
    setJsonDraft(JSON.stringify(defaultInputs, null, 2))
    setCustomOpen(false)
    toast.success(t('Inserted custom node {id}', { id }))
  }

  const handleSave = async (note = 'Saved from Studio') => {
    if (!currentPipe) return
    setBusy(true)
    try {
      const updated = await updatePipeline(currentPipe.id, {
        name: currentPipe.name,
        description: currentPipe.description,
        dag: buildDag(),
        note,
      })
      setPipelines((ps) => ps.map((p) => (p.id === updated.id ? updated : p)))
      toast.success(t('Saved v{version}', { version: updated.version }))
      if (versionsOpen) {
        setVersions(await fetchPipelineVersions(updated.id))
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Save failed'))
    } finally {
      setBusy(false)
    }
  }

  const openVersionsDialog = async () => {
    if (!currentPipe) return
    setVersionsOpen(true)
    setVersionsBusy(true)
    setVersionNote('')
    try {
      setVersions(await fetchPipelineVersions(currentPipe.id))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load pipeline versions'))
    } finally {
      setVersionsBusy(false)
    }
  }

  const handleRestoreVersion = (ver: PipelineVersionInfo) => {
    if (!currentPipe) return
    loadPipelineIntoCanvas(
      { ...currentPipe, version: ver.version, dag: ver.dag },
      operators,
    )
    setVersionsOpen(false)
    toast.success(t('Loaded version v{version}; save to publish a new version', { version: ver.version }))
  }

  const handleAddFailedSamples = async () => {
    if (!evalResult || !evalResult.datasetId) return
    const failed = (evalResult.samples ?? []).filter((s) => !s.correct)
    const sampleIds = failed.map((s) => String(s.sampleId ?? '')).filter(Boolean)
    if (sampleIds.length === 0) return
    setEvalBusy(true)
    try {
      const versions = await fetchDatasetVersions(evalResult.datasetId)
      const draft = versions.find((v) => v.status === 'draft')
      let versionId = draft?.id
      if (!versionId) {
        const latest = versions[0]
        const created = await createDatasetVersion(evalResult.datasetId, {
          copyFromVersionId: latest?.id,
          note: t('Evaluation failed samples'),
          source: 'evaluation',
        })
        versionId = created.id
      }
      const res = await importEventsToDatasetVersion(evalResult.datasetId, versionId, {
        evaluationId: evalResult.id,
        sampleIds,
      })
      toast.success(
        t('Added {count} failed samples to dataset draft v{version}', {
          count: res.imported,
          version: res.version.version,
        }),
      )
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to add failed samples'))
    } finally {
      setEvalBusy(false)
    }
  }

  const openEvalDialog = async () => {
    if (!currentPipe) return
    setEvalOpen(true)
    setEvalResult(null)
    setEvalHistory([])
    try {
      const ds = await fetchDatasets()
      setEvalDatasets(ds)
      const first = ds[0]
      setEvalDatasetId(first?.id ?? '')
      if (first) {
        const vs = await fetchDatasetVersions(first.id)
        setEvalVersions(vs)
        const frozen = vs.filter((v) => v.status === 'frozen')
        setEvalVersionId(frozen[0]?.id ?? '')
      } else {
        setEvalVersions([])
        setEvalVersionId('')
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load datasets'))
    }
  }

  const handleRunEvaluation = async () => {
    if (!currentPipe || !evalDatasetId || !evalVersionId) {
      toast.error(t('Select a dataset version first'))
      return
    }
    setEvalBusy(true)
    setEvalResult(null)
    setEvalHistory([])
    try {
      let ev = await createEvaluation({
        pipelineId: currentPipe.id,
        datasetId: evalDatasetId,
        datasetVersionId: evalVersionId,
      })
      setEvalResult(ev)
      const deadline = Date.now() + 120000
      while (ev.status === 'queued' || ev.status === 'running') {
        if (Date.now() > deadline) throw new Error(t('Evaluation timed out'))
        await new Promise((resolve) => setTimeout(resolve, 800))
        ev = await fetchEvaluation(ev.id)
        setEvalResult(ev)
      }
      setEvalHistory((prev) => [ev, ...prev].slice(0, 5))
      if (ev.status === 'succeeded') toast.success(t('Evaluation completed'))
      else if (ev.status === 'cancelled') toast.message(t('Evaluation cancelled'))
      else toast.error(ev.error || t('Evaluation failed'))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Evaluation failed'))
    } finally {
      setEvalBusy(false)
    }
  }

  const handleSwitchViewMode = (mode: 'canvas' | 'yaml') => {
    if (mode === 'yaml') {
      setYamlDraft(dagSpecToYaml(buildDag(), { name: currentPipe?.name, executionProfile }))
      setYamlError('')
    }
    setViewMode(mode)
  }

  const handleApplyYaml = () => {
    const parsed = yamlToDagSpec(yamlDraft)
    if (parsed.error || !parsed.dag) {
      setYamlError(parsed.error || t('Invalid pipeline YAML'))
      return
    }
    const nextGroups = parsed.dag.groups ?? {}
    setGroups(nextGroups)
    if (parsed.executionProfile) {
      setExecutionProfile(parsed.executionProfile)
    }
    const map = dagOpsMap(operators, nextGroups)
    const f = dagToFlow(parsed.dag, map)
    setNodes(f.nodes)
    setEdges(f.edges)
    setSelectedNodeId(f.nodes[0]?.id ?? null)
    setYamlError('')
    setViewMode('canvas')
    toast.success(t('YAML applied to canvas'))
  }

  const handleCopyYaml = async () => {
    const content = viewMode === 'yaml' ? yamlDraft : dagSpecToYaml(buildDag(), { name: currentPipe?.name, executionProfile })
    try {
      await navigator.clipboard.writeText(content)
      toast.success(t('YAML copied'))
    } catch {
      toast.error(t('Failed to copy YAML'))
    }
  }

  const handleDownloadYaml = () => {
    const content = viewMode === 'yaml' ? yamlDraft : dagSpecToYaml(buildDag(), { name: currentPipe?.name, executionProfile })
    const blob = new Blob([content], { type: 'application/x-yaml;charset=utf-8' })
    const url = URL.createObjectURL(blob)
    const a = document.createElement('a')
    a.href = url
    a.download = `${selectedPipeId || 'pipeline'}.pipeline.yaml`
    a.click()
    URL.revokeObjectURL(url)
  }

  const handleDebugFrame = async () => {
    if (!selectedPipeId) return
    setBusy(true)
    try {
      const res = await debugPipelineFrame(
        selectedPipeId,
        buildDag(),
        customImageB64,
        executionProfile,
      )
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
      toast.success(t('Single-frame debug complete ({ms} ms)', { ms: (res.totalDurationUs / 1000).toFixed(2) }))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Debug failed'))
    } finally {
      setBusy(false)
    }
  }

  const openDeployDialog = () => {
    if (!currentPipe) return
    setDeployName(t('{name} Instance', { name: currentPipe.name }))
    setDeployOpen(true)
  }

  const handleDeploy = async () => {
    if (!currentPipe) return
    setBusy(true)
    try {
      const dep = await createDeployment({
        pipelineId: currentPipe.id,
        name: deployName.trim() || t('{name} Instance', { name: currentPipe.name }),
        streamId: deployStreamId === '__builtin__' ? undefined : deployStreamId,
        policyId: deployPolicyId === '__none__' ? undefined : deployPolicyId,
        executionProfile,
        autoStart: true,
      })
      toast.success(t('Deployed and started: {name}', { name: dep.name }))
      setDeployOpen(false)
      onDeployed(dep.id)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Deployment failed'))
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
      toast.success(t('Test frame loaded: {name}', { name: file.name }))
    }
    reader.readAsDataURL(file)
  }

  const selectedConnectedInputs = useMemo(() => {
    if (!selectedNodeId) return new Set<string>()
    return new Set(
      edges
        .filter((e) => e.target === selectedNodeId)
        .map((e) => e.targetHandle ?? 'frame'),
    )
  }, [edges, selectedNodeId])

  const { packOperatorGroups, coreOperatorGroups, lowLevelOperatorGroups } = useMemo(() => {
    const q = paletteSearch.trim().toLowerCase()
    const filtered = allOperators.filter((op) => {
      if (!q) return true
      return (
        t(op.displayName).toLowerCase().includes(q) ||
        op.typeId.toLowerCase().includes(q) ||
        t(op.description).toLowerCase().includes(q) ||
        (op.packName ?? '').toLowerCase().includes(q) ||
        (op.packId ?? '').toLowerCase().includes(q) ||
        (op.task ?? '').toLowerCase().includes(q)
      )
    })
    const packMap = new Map<string, { label: string; version: string; ops: OperatorDescriptor[] }>()
    const coreMap = new Map<string, OperatorDescriptor[]>()
    const lowMap = new Map<string, OperatorDescriptor[]>()
    for (const op of filtered) {
      if (op.packId) {
        const cur = packMap.get(op.packId) ?? {
          label: op.packName || op.packId,
          version: op.packVersion || '',
          ops: [],
        }
        cur.ops.push(op)
        packMap.set(op.packId, cur)
        continue
      }
      const cat = op.category || 'other'
      const target = LOW_LEVEL_CATEGORIES.has(cat) ? lowMap : coreMap
      const list = target.get(cat) ?? []
      list.push(op)
      target.set(cat, list)
    }
    const orderMap = (mp: Map<string, OperatorDescriptor[]>) => {
      const ordered: Array<[string, OperatorDescriptor[]]> = []
      for (const cat of CATEGORY_ORDER) {
        if (mp.has(cat)) ordered.push([cat, mp.get(cat)!])
      }
      for (const [cat, list] of mp) {
        if (!CATEGORY_ORDER.includes(cat)) ordered.push([cat, list])
      }
      return ordered
    }
    return {
      packOperatorGroups: Array.from(packMap.entries()),
      coreOperatorGroups: orderMap(coreMap),
      lowLevelOperatorGroups: orderMap(lowMap),
    }
  }, [allOperators, paletteSearch, t])

  const activeDebugPortData = useMemo(() => {
    if (!activeDebugNode || !activeDebugPort) return null
    return activeDebugNode.ports?.find((p) => p.port === activeDebugPort) ?? null
  }, [activeDebugNode, activeDebugPort])

  return (
    <div className="space-y-6">
      <PageHeader
        title={t('Inference Orchestration')}
        description={t('Compose inference pipelines with typed operators, debug single frames and deploy to streams')}
        actions={
          <>
            <Select
              value={selectedPipeId}
              onValueChange={(id) => {
                setSelectedPipeId(id)
                const p = pipelines.find((x) => x.id === id)
                if (p) loadPipelineIntoCanvas(p, operators)
              }}
            >
              <SelectTrigger className="h-8 w-[min(320px,60vw)] text-xs">
                <SelectValue placeholder={t('Select a pipeline')} />
              </SelectTrigger>
              <SelectContent>
                {pipelines.map((p) => (
                  <SelectItem key={p.id} value={p.id}>
                    {p.name} (v{p.version})
                  </SelectItem>
                ))}
              </SelectContent>
            </Select>
            <Select value={executionProfile} onValueChange={setExecutionProfile}>
              <SelectTrigger className="h-8 w-[150px] text-xs" title={t('Execution Profile')}>
                <SelectValue placeholder={t('Execution Profile')} />
              </SelectTrigger>
              <SelectContent>
                {EXECUTION_PROFILES.map((ep) => (
                  <SelectItem key={ep.id} value={ep.id}>
                    {t(ep.label)}
                  </SelectItem>
                ))}
              </SelectContent>
            </Select>
            <label className="cursor-pointer">
              <input
                type="file"
                accept="image/*"
                className="hidden"
                onChange={(e) => handleUploadImage(e.target.files?.[0] ?? null)}
              />
              <span className="inline-flex h-8 items-center gap-1.5 rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs font-medium text-ink shadow-btn transition-[background-color,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover active:scale-[0.98]">
                <Upload className="h-3.5 w-3.5" />
                {customImageB64 ? t('Test Image Selected') : t('Load Test Image')}
              </span>
            </label>
            <Button variant="outline" size="sm" onClick={openCustomDialog} title={t('Manage custom Python operators')}>
              {t('Custom Operators')}
            </Button>
            <Button
              variant="outline"
              size="sm"
              onClick={openGroupDialog}
              disabled={selectedNodeIds.length === 0}
              title={t('Wrap selected nodes into a reusable node group')}
            >
              <Plus className="h-3.5 w-3.5" />
              {t('Create Node Group')}
            </Button>
            <Button variant="outline" size="sm" onClick={() => void openVersionsDialog()} title={t('Pipeline version history')}>
              <History className="h-3.5 w-3.5" />
              {t('Versions')}
            </Button>
            <Button variant="outline" size="sm" onClick={() => void openEvalDialog()} title={t('Replay evaluation on a dataset version')}>
              <Gauge className="h-3.5 w-3.5" />
              {t('Dataset Evaluation')}
            </Button>
            <Button variant="outline" size="sm" onClick={() => void handleDebugFrame()} disabled={busy}>
              <Bug className="h-3.5 w-3.5" />
              {t('Step Debug Single Frame')}
            </Button>
            <Button variant="outline" size="sm" onClick={() => void handleSave()} disabled={busy}>
              <Save className="h-3.5 w-3.5" />
              {t('Save')}
            </Button>
            <Button size="sm" onClick={openDeployDialog} disabled={busy}>
              <Play className="h-3.5 w-3.5" />
              {t('Deploy and Run')}
            </Button>
          </>
        }
      />

      <div className="grid h-[calc(100vh-137px)] min-h-[600px] max-h-[1180px] grid-cols-1 gap-4 lg:grid-cols-12">
        {/* Operator Palette */}
        <Card className="min-h-0 lg:col-span-3">
          <CardHeader className="shrink-0 gap-0 px-4 pt-1 pb-0">
            <CardTitle className="flex items-center justify-between text-sm">
              {t('Node Library')}
              <span className="font-mono text-[10.5px] font-normal text-ink-3">{allOperators.length}</span>
            </CardTitle>
            <Input
              value={paletteSearch}
              onChange={(e) => setPaletteSearch(e.target.value)}
              placeholder={t('Search nodes...')}
              className="mt-2 h-8 text-xs"
            />
          </CardHeader>
          <CardContent className="min-h-0 flex-1 p-0">
            <ScrollArea className="h-full px-3 pb-3 pt-2">
              <div className="space-y-3">
                {packOperatorGroups.length > 0 && (
                  <div className="space-y-2 rounded-control border border-emerald-500/25 bg-emerald-500/5 p-2">
                    <div className="flex items-center gap-1.5 px-0.5 text-[10px] font-semibold uppercase tracking-[0.08em] text-emerald-700 dark:text-emerald-300">
                      <Package className="size-3" />
                      {t('Installed Algorithm Packs')}
                    </div>
                    {packOperatorGroups.map(([packId, group]) => (
                      <div key={packId} className="space-y-1">
                        <div className="flex items-center justify-between gap-1 px-0.5 text-[10px] text-ink-2">
                          <span className="truncate font-medium">{group.label}</span>
                          {group.version && (
                            <span className="shrink-0 font-mono text-[9px] text-ink-3">
                              v{group.version}
                            </span>
                          )}
                        </div>
                        {group.ops.map((op) => (
                          <button
                            key={op.typeId}
                            type="button"
                            onClick={() => addOperatorNode(op)}
                            className="group w-full overflow-hidden rounded-control border border-line/80 bg-surface p-2 text-left shadow-hairline transition-[background-color,box-shadow,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover hover:shadow-btn active:scale-[0.99]"
                          >
                            <div className="flex min-w-0 items-center justify-between gap-1">
                              <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink" title={t(op.displayName)}>
                                {t(op.displayName)}
                              </span>
                              <Plus className="h-3 w-3 shrink-0 text-ink-3 transition-colors group-hover:text-ink" />
                            </div>
                            <div className="mt-1 flex min-w-0 items-center justify-between gap-1">
                              <span className="min-w-0 flex-1 truncate font-mono text-[10px] text-ink-3">
                                {op.typeId}
                              </span>
                              <div className="flex shrink-0 items-center gap-1">
                                {op.implementations && op.implementations.length > 0 && (
                                  <div className="flex items-center gap-0.5">
                                    {op.implementations.slice(0, 3).map((impl) => {
                                      const b = impl.backend.toLowerCase()
                                      const shortLabel = b.includes('tensorrt') || b === 'trt'
                                        ? 'TRT'
                                        : b.includes('openvino') || b === 'ov'
                                          ? 'OV'
                                          : b.includes('onnx') || b === 'ort'
                                            ? 'ORT'
                                            : b.includes('python')
                                              ? 'PY'
                                              : impl.backend.slice(0, 3).toUpperCase()
                                      return (
                                        <Badge
                                          key={`${op.typeId}-${impl.backend}-${impl.symbol ?? ''}`}
                                          variant="secondary"
                                          className="px-1 py-0 font-mono text-[8px]"
                                        >
                                          {shortLabel}
                                        </Badge>
                                      )
                                    })}
                                  </div>
                                )}
                                {op.task && (
                                  <Badge variant="outline" className="px-1 py-0 text-[8.5px]">
                                    {t(op.task)}
                                  </Badge>
                                )}
                                <Badge variant="success" className="px-1 py-0 text-[9px]">
                                  Pack
                                </Badge>
                              </div>
                            </div>
                          </button>
                        ))}
                      </div>
                    ))}
                  </div>
                )}

                {coreOperatorGroups.map(([category, ops]) => (
                  <div key={category}>
                    <div className="mb-1 px-0.5 text-[10px] font-semibold uppercase tracking-[0.08em] text-ink-3">
                      {t(CATEGORY_LABELS[category] ?? category)}
                    </div>
                    <div className="space-y-1.5">
                      {ops.map((op) => (
                        <button
                          key={op.typeId}
                          type="button"
                          onClick={() => addOperatorNode(op)}
                          className="group w-full overflow-hidden rounded-control border border-line/80 bg-surface p-2 text-left shadow-hairline transition-[background-color,box-shadow,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover hover:shadow-btn active:scale-[0.99]"
                        >
                          <div className="flex min-w-0 items-center justify-between gap-1">
                            <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink" title={t(op.displayName)}>
                              {t(op.displayName)}
                            </span>
                            <Plus className="h-3 w-3 shrink-0 text-ink-3 transition-colors group-hover:text-ink" />
                          </div>
                          <div className="mt-1 flex min-w-0 items-center justify-between gap-1">
                            <span className="min-w-0 flex-1 truncate font-mono text-[10px] text-ink-3">
                              {op.typeId}
                            </span>
                            <Badge variant={op.runtime === 'python' ? 'info' : 'secondary'} className="ml-1 shrink-0 px-1 py-0 text-[9px]">
                              {op.runtime === 'python' ? 'Py' : op.category === 'group' ? 'G' : 'C++'}
                            </Badge>
                          </div>
                        </button>
                      ))}
                    </div>
                  </div>
                ))}

                {lowLevelOperatorGroups.length > 0 && (
                  <div className="border-t border-line pt-2">
                    <button
                      type="button"
                      className="flex w-full items-center justify-between rounded px-1 py-1 text-[10.5px] font-semibold uppercase tracking-[0.06em] text-ink-3 hover:bg-hover hover:text-ink"
                      onClick={() => setShowLowLevelPalette((v) => !v)}
                    >
                      <span>{t('Basic Image Processing & Values')}</span>
                      {showLowLevelPalette || paletteSearch.trim() ? (
                        <ChevronDown className="size-3.5" />
                      ) : (
                        <ChevronRight className="size-3.5" />
                      )}
                    </button>
                    {(showLowLevelPalette || paletteSearch.trim().length > 0) && (
                      <div className="mt-2 space-y-3">
                        {lowLevelOperatorGroups.map(([category, ops]) => (
                          <div key={category}>
                            <div className="mb-1 px-0.5 text-[10px] font-semibold uppercase tracking-[0.08em] text-ink-3">
                              {t(CATEGORY_LABELS[category] ?? category)}
                            </div>
                            <div className="space-y-1.5">
                              {ops.map((op) => (
                                <button
                                  key={op.typeId}
                                  type="button"
                                  onClick={() => addOperatorNode(op)}
                                  className="group w-full overflow-hidden rounded-control border border-line/80 bg-surface p-2 text-left shadow-hairline transition-[background-color,box-shadow,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover hover:shadow-btn active:scale-[0.99]"
                                >
                                  <div className="flex min-w-0 items-center justify-between gap-1">
                                    <span className="min-w-0 flex-1 truncate text-[12px] font-medium text-ink" title={t(op.displayName)}>
                                      {t(op.displayName)}
                                    </span>
                                    <Plus className="h-3 w-3 shrink-0 text-ink-3 transition-colors group-hover:text-ink" />
                                  </div>
                                  <div className="mt-1 flex min-w-0 items-center justify-between gap-1">
                                    <span className="min-w-0 flex-1 truncate font-mono text-[10px] text-ink-3">
                                      {op.typeId}
                                    </span>
                                    <Badge variant={op.runtime === 'python' ? 'info' : 'secondary'} className="ml-1 shrink-0 px-1 py-0 text-[9px]">
                                      {op.runtime === 'python' ? 'Py' : op.category === 'group' ? 'G' : 'C++'}
                                    </Badge>
                                  </div>
                                </button>
                              ))}
                            </div>
                          </div>
                        ))}
                      </div>
                    )}
                  </div>
                )}
              </div>
            </ScrollArea>
          </CardContent>
        </Card>

        {/* React Flow Canvas / YAML View */}
        <Card className="min-h-0 gap-0 overflow-hidden py-0 lg:col-span-6">
          <div className="flex h-10 shrink-0 items-center justify-between border-b border-line/80 bg-surface/90 px-3">
            <div className="flex items-center gap-1 rounded-control border border-line/80 bg-bg p-0.5">
              <Button
                variant={viewMode === 'canvas' ? 'default' : 'ghost'}
                size="sm"
                className="h-6 px-2 text-[11px]"
                onClick={() => handleSwitchViewMode('canvas')}
              >
                <Workflow className="mr-1 size-3" />
                {t('Canvas')}
              </Button>
              <Button
                variant={viewMode === 'yaml' ? 'default' : 'ghost'}
                size="sm"
                className="h-6 px-2 text-[11px]"
                onClick={() => handleSwitchViewMode('yaml')}
              >
                <FileCode2 className="mr-1 size-3" />
                YAML
              </Button>
            </div>
            <div className="flex items-center gap-1.5">
              <span className="rounded-full bg-bg px-2 py-0.5 text-[10.5px] font-medium text-ink-3">
                {t('{nodes} nodes · {edges} edges', { nodes: nodes.length, edges: edges.length })}
              </span>
              {viewMode === 'yaml' && (
                <>
                  <Button
                    variant="outline"
                    size="sm"
                    className="h-7 px-2 text-[11px]"
                    onClick={() => void handleCopyYaml()}
                    title={t('Copy YAML')}
                  >
                    <Copy className="mr-1 size-3" />
                    {t('Copy')}
                  </Button>
                  <Button
                    variant="outline"
                    size="sm"
                    className="h-7 px-2 text-[11px]"
                    onClick={handleDownloadYaml}
                    title={t('Download .pipeline.yaml')}
                  >
                    <Download className="mr-1 size-3" />
                    {t('Export')}
                  </Button>
                  <Button size="sm" className="h-7 px-2.5 text-[11px]" onClick={handleApplyYaml}>
                    {t('Apply to Canvas')}
                  </Button>
                </>
              )}
              {viewMode === 'canvas' && selectedCount > 0 && (
                <Button
                  variant="outline"
                  size="sm"
                  className="h-7 rounded-full border-red/30 bg-red-tint px-2.5 text-[11px] text-red shadow-none hover:bg-red-tint/70 hover:text-red"
                  onClick={deleteSelection}
                  title={t('Delete selected nodes / edges (Delete)')}
                >
                  <Trash2 className="size-3" />
                  {deleteActionLabel}
                </Button>
              )}
            </div>
          </div>
          {viewMode === 'yaml' ? (
            <div className="flex min-h-0 flex-1 flex-col gap-2 bg-bg/40 p-3">
              {yamlError && (
                <div className="rounded-control border border-red/30 bg-red-tint px-3 py-1.5 text-xs text-red">
                  {yamlError}
                </div>
              )}
              <Textarea
                value={yamlDraft}
                onChange={(e) => setYamlDraft(e.target.value)}
                spellCheck={false}
                className="min-h-0 flex-1 resize-none font-mono text-[11.5px] leading-relaxed"
              />
            </div>
          ) : (
            <div className="surface-grid relative min-h-0 flex-1 w-full">
              <StudioModelsContext.Provider value={modelsMap}>
                <ReactFlow
                  nodes={nodes}
                  edges={edges}
                  nodeTypes={nodeTypes}
                  edgeTypes={edgeTypes}
                  deleteKeyCode={null}
                  defaultEdgeOptions={{ type: 'deletable' }}
                  onNodesChange={onNodesChange}
                  onEdgesChange={onEdgesChange}
                  onConnect={onConnect}
                  isValidConnection={isValidConnection}
                  onSelectionChange={handleSelectionChange}
                  onNodeClick={(_, n) => {
                    setSelectedNodeId(n.id)
                    setSelectedEdgeIds([])
                  }}
                  onEdgeClick={(_, edge) => {
                    setSelectedNodeId(null)
                    setSelectedNodeIds([])
                    setSelectedEdgeIds([edge.id])
                  }}
                  onPaneClick={() => {
                    setSelectedNodeId(null)
                    setSelectedNodeIds([])
                    setSelectedEdgeIds([])
                  }}
                  fitView
                  minZoom={0.25}
                  fitViewOptions={{ padding: 0.16 }}
                >
                  <Background gap={18} size={1} color="var(--line-strong)" />
                  <Controls />
                </ReactFlow>
              </StudioModelsContext.Provider>
            </div>
          )}
        </Card>

        {/* Schema Inspector */}
        <Card className="min-h-0 lg:col-span-3">
          <CardHeader className="shrink-0 flex flex-row items-center justify-between space-y-0 px-4 pt-1 pb-0">
            <CardTitle className="text-sm">
              {selectedNode ? t('Node Properties') : selectedEdge ? t('Connection') : t('Node Properties')}
            </CardTitle>
            {selectedNode && (
              <div className="flex items-center gap-1">
                {selectedNode.data.typeId.startsWith('group.') && (
                  <Button variant="outline" size="sm" className="h-7 px-2 text-[11px]" onClick={ungroupSelected}>
                    {t('Expand Node Group')}
                  </Button>
                )}
                <Button
                  variant="outline"
                  size="sm"
                  className="h-7 gap-1 border-red/25 px-2 text-[11px] text-red shadow-none hover:bg-red-tint hover:text-red"
                  onClick={deleteSelection}
                  title={t('Delete selected nodes / edges (Delete)')}
                >
                  <Trash2 className="size-3" />
                  {deleteActionLabel}
                </Button>
              </div>
            )}
          </CardHeader>
          <CardContent className="min-h-0 flex-1 px-4 pt-1 pb-1">
            <ScrollArea className="h-full pr-2">
              {!selectedNode && selectedEdge ? (
                <div className="space-y-4 py-2">
                  <div className="space-y-2 rounded-control bg-inset p-3 shadow-hairline">
                    <div className="text-[10px] font-semibold tracking-[0.08em] text-ink-3 uppercase">
                      {t('Connection')}
                    </div>
                    <div className="flex items-center gap-2 text-xs font-medium text-ink">
                      <span
                        className="min-w-0 flex-1 truncate"
                        title={
                          nodes.find((n) => n.id === selectedEdge.source)?.data.label ??
                          selectedEdge.source
                        }
                      >
                        {nodes.find((n) => n.id === selectedEdge.source)?.data.label ??
                          selectedEdge.source}
                      </span>
                      <ArrowRight className="size-3.5 shrink-0 text-ink-3" />
                      <span
                        className="min-w-0 flex-1 truncate"
                        title={
                          nodes.find((n) => n.id === selectedEdge.target)?.data.label ??
                          selectedEdge.target
                        }
                      >
                        {nodes.find((n) => n.id === selectedEdge.target)?.data.label ??
                          selectedEdge.target}
                      </span>
                    </div>
                    <div className="font-mono text-[10.5px] text-ink-3">
                      {selectedEdge.sourceHandle ?? 'frame'} → {selectedEdge.targetHandle ?? 'frame'}
                    </div>
                  </div>
                  <p className="text-[11px] leading-relaxed text-ink-3">
                    {t('Click the × on the connection or press Delete to remove it.')}
                  </p>
                  <Button
                    variant="outline"
                    size="sm"
                    className="w-full border-red/25 text-red shadow-none hover:bg-red-tint hover:text-red"
                    onClick={deleteSelection}
                  >
                    <Trash2 className="size-3.5" />
                    {t('Delete Connection')}
                  </Button>
                </div>
              ) : !selectedNode ? (
                <p className="py-6 text-xs text-ink-3">
                  {t('Select a node or connection on the canvas to inspect or delete it')}
                </p>
              ) : (() => {
                const paramPorts = selectedNode.data.inputPorts.filter((p) => !isDataPort(p))
                const basicParams = paramPorts.filter((p) => p.ui?.group !== 'advanced')
                const advancedParams = paramPorts.filter((p) => p.ui?.group === 'advanced')
                const exposedSet = new Set(selectedNode.data.exposedPorts ?? [])
                const renderParam = (p: OperatorPort) => {
                  const connected = selectedConnectedInputs.has(p.name)
                  const exposed = exposedSet.has(p.name)
                  const val = selectedNode.data.inputs[p.name] ?? p.defaultValue
                  const isModelSelect =
                    p.ui?.widget === 'model_select' || p.name === 'model_id'
                  return (
                    <div key={p.name} className="space-y-1.5">
                      <div className="flex items-center justify-between gap-1.5">
                        <Label className="min-w-0 truncate text-xs">
                          {t(p.label ?? p.name)}
                          <span className="ml-1 font-mono text-[9.5px] text-muted-foreground">
                            {isModelSelect ? 'ModelRef' : p.type}
                          </span>
                        </Label>
                        <div className="flex shrink-0 items-center gap-1">
                          {connected && (
                            <span className="text-[9.5px] text-sky-600 dark:text-sky-400">
                              {t('Driven by connection')}
                            </span>
                          )}
                          <Button
                            type="button"
                            variant={exposed ? 'secondary' : 'ghost'}
                            size="icon-sm"
                            className="size-5 text-ink-3 hover:text-ink"
                            disabled={connected}
                            title={exposed ? t('Hide port from canvas') : t('Expose as port on canvas')}
                            onClick={() => toggleExposedPort(p.name)}
                          >
                            <Plug className="size-3" />
                          </Button>
                        </div>
                      </div>
                      {p.ui?.description && (
                        <p className="text-[10px] text-ink-3">{t(p.ui.description)}</p>
                      )}
                      {isModelSelect ? (
                        <ModelPickerControl
                          models={models}
                          value={String(val ?? '')}
                          taskFilter={p.ui?.task || selectedNode.data.task}
                          packIdFilter={p.ui?.packId}
                          disabled={connected}
                          onChange={(v) => updateSelectedInput(p.name, v)}
                        />
                      ) : (
                        <LiteralControl
                          port={p}
                          value={val}
                          disabled={connected || !isEditableLiteral(p)}
                          onChange={(v) => updateSelectedInput(p.name, v)}
                        />
                      )}
                    </div>
                  )
                }
                return (
                  <div className="space-y-5 py-1">
                    <div className="rounded-md bg-muted/60 p-2.5">
                      <div className="flex items-center justify-between gap-2">
                        <div className="truncate text-xs font-semibold">{t(selectedNode.data.label)}</div>
                        {selectedNode.data.packId && (
                          <Badge variant="success" className="shrink-0 px-1.5 py-0 text-[9px]">
                            Pack
                          </Badge>
                        )}
                      </div>
                      <div className="mt-0.5 font-mono text-[10.5px] text-muted-foreground">
                        {selectedNode.id} · {selectedNode.data.typeId}
                      </div>
                      {selectedNode.data.packId && (
                        <div className="mt-0.5 text-[10px] text-ink-3">
                          {selectedNode.data.packName || selectedNode.data.packId}
                          {selectedNode.data.packVersion ? ` v${selectedNode.data.packVersion}` : ''}
                        </div>
                      )}
                      {selectedNode.data.description && (
                        <div className="mt-1 text-[10px] text-muted-foreground">
                          {t(selectedNode.data.description)}
                        </div>
                      )}
                    </div>

                    {basicParams.length > 0 && (
                      <div className="space-y-4">{basicParams.map(renderParam)}</div>
                    )}

                    {advancedParams.length > 0 && (
                      <div className="border-t border-line pt-2">
                        <button
                          type="button"
                          className="flex w-full items-center justify-between py-1 text-[11px] font-medium text-ink-2 hover:text-ink"
                          onClick={() => setShowAdvancedParams((v) => !v)}
                        >
                          <span>{t('Advanced Parameters')} ({advancedParams.length})</span>
                          {showAdvancedParams ? (
                            <ChevronDown className="size-3.5" />
                          ) : (
                            <ChevronRight className="size-3.5" />
                          )}
                        </button>
                        {showAdvancedParams && (
                          <div className="mt-3 space-y-4">{advancedParams.map(renderParam)}</div>
                        )}
                      </div>
                    )}

                    <div className="space-y-1.5 border-t border-line pt-2">
                      <button
                        type="button"
                        className="flex w-full items-center justify-between py-1 text-[11px] font-medium text-ink-3 hover:text-ink"
                        onClick={() => setShowRawJson((v) => !v)}
                      >
                        <span>{t('Raw Input JSON')}</span>
                        {showRawJson ? (
                          <ChevronDown className="size-3.5" />
                        ) : (
                          <ChevronRight className="size-3.5" />
                        )}
                      </button>
                      {showRawJson && (
                        <div className="space-y-2 pt-1">
                          <div className="flex justify-end">
                            <Button variant="outline" size="sm" className="h-6 text-[11px]" onClick={applyJsonDraft}>
                              {t('Apply JSON')}
                            </Button>
                          </div>
                          <Textarea
                            value={jsonDraft}
                            onChange={(e) => setJsonDraft(e.target.value)}
                            className="min-h-[160px] font-mono text-[11px]"
                          />
                        </div>
                      )}
                    </div>
                  </div>
                )
              })()}
            </ScrollArea>
          </CardContent>
        </Card>
      </div>

      {/* Step-by-Step Single Frame Debugger */}
      {debugRes && (
        <Card>
          <CardHeader className="py-3">
            <div className="flex flex-wrap items-center justify-between gap-2">
              <CardTitle className="flex flex-wrap items-center gap-2 text-sm">
                <span>
                  {t('Single-Frame Step Debug Result · Total')}{' '}
                  <span className="font-mono tabular-nums">
                    {(debugRes.totalDurationUs / 1000).toFixed(2)} ms
                  </span>{' '}
                  ({debugRes.imageWidth}×{debugRes.imageHeight})
                </span>
                {(debugRes.cacheHits ?? 0) > 0 && (
                  <Badge variant="success" className="text-[10px]">
                    {t('Cache hits: {count}', { count: debugRes.cacheHits ?? 0 })}
                  </Badge>
                )}
                {debugRes.executionProfile && (
                  <Badge variant="outline" className="font-mono text-[10px]">
                    {debugRes.executionProfile}
                  </Badge>
                )}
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
                    {n.cached && (
                      <Badge variant="success" className="ml-1.5 px-1 py-0 text-[9px]">
                        {t('Cached')}
                      </Badge>
                    )}
                  </Button>
                ))}
              </div>
            </div>
          </CardHeader>
          {activeDebugNode && (
            <CardContent className="space-y-3">
              {(() => {
                const route = debugRes.resolvedRoutes?.find((r) => r.nodeId === activeDebugNode.nodeId)
                if (!route) return null
                return (
                  <div className="flex flex-wrap items-center gap-2 rounded-control border border-line/80 bg-bg/60 px-2.5 py-1.5 text-[11px]">
                    <span className="font-medium text-ink-2">{t('Backend Route')}:</span>
                    <code className="font-mono text-ink">{route.logicalType}</code>
                    <ArrowRight className="size-3 text-ink-3" />
                    <code className="font-mono text-ink">{route.resolvedType}</code>
                    <Badge variant="info" className="font-mono text-[10px]">
                      {route.backend}
                    </Badge>
                    {route.artifactFormat && (
                      <Badge variant="outline" className="font-mono text-[10px]">
                        {route.artifactFormat}
                      </Badge>
                    )}
                  </div>
                )
              })()}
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
              <DebugOverlayPreview
                node={activeDebugNode}
                portData={activeDebugPortData}
                fallbackImageBase64={customImageB64}
                imageWidth={debugRes.imageWidth}
                imageHeight={debugRes.imageHeight}
              />
              {evalDatasets.length > 0 && (
                <div className="flex flex-wrap items-center justify-between gap-2 rounded-md border border-border bg-bg-1 px-2.5 py-2">
                  <span className="text-[11px] text-muted-foreground">
                    {t('Hard-Example Feedback Loop: send this debug frame & predictions to a draft dataset version')}
                  </span>
                  <div className="flex items-center gap-2">
                    <select
                      className="h-7 rounded border border-border bg-bg-0 px-2 text-[11px] text-ink"
                      value={feedbackDatasetId || evalDatasets[0]?.id || ''}
                      onChange={(e) => setFeedbackDatasetId(e.target.value)}
                    >
                      {evalDatasets.map((ds) => (
                        <option key={ds.id} value={ds.id}>
                          {ds.name} ({ds.task || 'classification'})
                        </option>
                      ))}
                    </select>
                    <Button
                      size="sm"
                      variant="outline"
                      className="h-7 text-[11px]"
                      disabled={sendingFeedback}
                      onClick={async () => {
                        const targetDsId = feedbackDatasetId || evalDatasets[0]?.id
                        const imgB64 = activeDebugNode?.previewJpegBase64 || customImageB64
                        if (!targetDsId || !imgB64) {
                          toast.error(t('No debug image or target dataset available'))
                          return
                        }
                        setSendingFeedback(true)
                        try {
                          const anns = Array.isArray(activeDebugNode?.annotations?.detections)
                            ? (activeDebugNode.annotations.detections as unknown as Record<string, unknown>[])
                            : []
                          const res = await sendDebugFrameToDataset({
                            datasetId: targetDsId,
                            imageBase64: imgB64,
                            annotations: anns,
                            pipelineId: selectedPipeId || undefined,
                            width: debugRes.imageWidth,
                            height: debugRes.imageHeight,
                          })
                          toast.success(
                            t('Sent debug frame to dataset draft version ({versionId})', {
                              versionId: res.versionId,
                            }),
                          )
                        } catch (err) {
                          toast.error(
                            err instanceof Error ? err.message : t('Failed to send debug frame'),
                          )
                        } finally {
                          setSendingFeedback(false)
                        }
                      }}
                    >
                      {sendingFeedback ? t('Sending...') : t('Send to Dataset')}
                    </Button>
                  </div>
                </div>
              )}
            </CardContent>
          )}
        </Card>
      )}

      {/* Pipeline Version History Dialog */}
      <Dialog open={versionsOpen} onOpenChange={setVersionsOpen}>
        <DialogContent className="max-w-2xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('Pipeline Version History')} · {currentPipe?.name}</DialogTitle>
            <DialogDescription>
              {t('Each saved pipeline is an immutable version. Deployments pin a saved version; restoring loads it into the canvas and requires saving a new version.')}
            </DialogDescription>
          </DialogHeader>
          <div className="flex flex-wrap items-end gap-2">
            <div className="min-w-[200px] flex-1 space-y-1.5">
              <Label className="text-xs">{t('Version Note')}</Label>
              <Input
                value={versionNote}
                onChange={(e) => setVersionNote(e.target.value)}
                placeholder={t('e.g. adjust threshold and model binding')}
                className="h-8 text-xs"
              />
            </div>
            <Button size="sm" disabled={busy} onClick={() => void handleSave(versionNote.trim() || undefined)}>
              <Save className="size-3.5" /> {t('Save New Version')}
            </Button>
          </div>
          <div className="space-y-2">
            {versionsBusy ? (
              <div className="py-6 text-center text-xs text-muted-foreground">{t('Loading...')}</div>
            ) : (
              versions.map((ver) => (
                <div
                  key={ver.id}
                  className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-inset px-3 py-2.5 shadow-hairline"
                >
                  <div className="min-w-0">
                    <div className="flex flex-wrap items-center gap-1.5 text-xs">
                      <Badge variant="outline" className="font-mono">v{ver.version}</Badge>
                      <span className="truncate font-medium">{ver.note || t('No note')}</span>
                    </div>
                    <div className="mt-0.5 font-mono text-[10px] text-ink-3">
                      {ver.id} · {new Date(ver.createdAt).toLocaleString()}
                    </div>
                  </div>
                  <Button
                    size="sm"
                    variant="outline"
                    className="h-7 text-[11px]"
                    onClick={() => handleRestoreVersion(ver)}
                  >
                    {t('Load into Canvas')}
                  </Button>
                </div>
              ))
            )}
            {!versionsBusy && versions.length === 0 && (
              <div className="py-6 text-center text-xs text-muted-foreground">
                {t('No saved versions yet')}
              </div>
            )}
          </div>
        </DialogContent>
      </Dialog>

      {/* Dataset Replay Evaluation Dialog */}
      <Dialog open={evalOpen} onOpenChange={setEvalOpen}>
        <DialogContent className="max-w-3xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{t('Dataset Replay Evaluation')} · {currentPipe?.name}</DialogTitle>
            <DialogDescription>
              {t('Replay the latest saved pipeline version on a frozen dataset version and compare predictions with ground-truth labels. Save the pipeline before evaluating.')}
            </DialogDescription>
          </DialogHeader>
          <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Dataset')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={evalDatasetId}
                onChange={(e) => {
                  const next = e.target.value
                  setEvalDatasetId(next)
                  void fetchDatasetVersions(next).then((vs) => {
                    setEvalVersions(vs)
                    const frozen = vs.filter((v) => v.status === 'frozen')
                    setEvalVersionId(frozen[0]?.id ?? '')
                  }).catch(() => {
                    setEvalVersions([])
                    setEvalVersionId('')
                  })
                }}
              >
                <option value="">{t('Select a dataset...')}</option>
                {evalDatasets.map((ds) => (
                  <option key={ds.id} value={ds.id}>{ds.name}</option>
                ))}
              </select>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Dataset Version')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={evalVersionId}
                onChange={(e) => setEvalVersionId(e.target.value)}
              >
                <option value="">{t('Select a frozen version...')}</option>
                {evalVersions
                  .filter((v) => v.status === 'frozen')
                  .map((v) => (
                    <option key={v.id} value={v.id}>
                      v{v.version} · {v.sampleCount} {t('samples')}
                    </option>
                  ))}
              </select>
            </div>
          </div>
          <div className="flex items-center justify-between gap-2">
            <span className="text-[10.5px] text-muted-foreground">
              {t('Requires an online Worker with the pipeline plugins loaded.')}
            </span>
            <Button
              size="sm"
              disabled={evalBusy || !evalDatasetId || !evalVersionId}
              onClick={() => void handleRunEvaluation()}
            >
              <Gauge className="size-3.5" />
              {evalBusy ? t('Evaluating...') : t('Run Evaluation')}
            </Button>
          </div>
          {evalResult && (
            <div className="space-y-3 rounded-control bg-inset p-3 shadow-hairline">
              <div className="flex flex-wrap items-center justify-between gap-2 text-xs">
                <div className="flex flex-wrap items-center gap-1.5">
                  <Badge
                    variant={
                      evalResult.status === 'succeeded'
                        ? 'success'
                        : evalResult.status === 'failed'
                          ? 'destructive'
                          : 'secondary'
                    }
                  >
                    {t(evalResult.status)}
                  </Badge>
                  <span className="font-mono text-[10px] text-ink-3">{evalResult.id}</span>
                </div>
                <span className="text-[10.5px] text-muted-foreground">
                  {evalResult.progress
                    ? `${evalResult.progress.processed ?? 0}/${evalResult.progress.total ?? 0}`
                    : ''}
                </span>
              </div>
              {evalResult.error && (
                <p className="text-xs text-destructive">{evalResult.error}</p>
              )}
              {evalResult.status === 'succeeded' && (
                <>
                  <div className="grid grid-cols-2 gap-2 sm:grid-cols-4">
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Accuracy')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {(Number(evalResult.metrics?.accuracy ?? 0) * 100).toFixed(1)}%
                      </div>
                    </div>
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Correct / Total')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {String(evalResult.metrics?.correct ?? 0)} / {String(evalResult.metrics?.processed ?? evalResult.metrics?.total ?? 0)}
                      </div>
                    </div>
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Errors')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {String(evalResult.metrics?.errors ?? 0)}
                      </div>
                    </div>
                    <div className="rounded-control bg-surface px-3 py-2 shadow-hairline">
                      <div className="text-[10px] text-ink-3">{t('Avg Latency')}</div>
                      <div className="text-base font-semibold tabular-nums">
                        {Number(evalResult.metrics?.avgDurationMs ?? 0).toFixed(1)} ms
                      </div>
                    </div>
                  </div>
                  {evalResult.perClass && Object.keys(evalResult.perClass).length > 0 && (
                    <div className="overflow-x-auto rounded-control bg-surface shadow-hairline">
                      <table className="w-full text-xs">
                        <thead>
                          <tr className="border-b border-line text-left text-[10px] text-ink-3">
                            <th className="px-2 py-1.5">{t('Label')}</th>
                            <th className="px-2 py-1.5">Precision</th>
                            <th className="px-2 py-1.5">Recall</th>
                            <th className="px-2 py-1.5">F1</th>
                            <th className="px-2 py-1.5">Support</th>
                          </tr>
                        </thead>
                        <tbody>
                          {Object.entries(evalResult.perClass).map(([label, m]) => (
                            <tr key={label} className="border-b border-line/60 last:border-0">
                              <td className="px-2 py-1.5 font-mono">{label}</td>
                              <td className="px-2 py-1.5 tabular-nums">{((m.precision ?? 0) * 100).toFixed(1)}%</td>
                              <td className="px-2 py-1.5 tabular-nums">{((m.recall ?? 0) * 100).toFixed(1)}%</td>
                              <td className="px-2 py-1.5 tabular-nums">{((m.f1 ?? 0) * 100).toFixed(1)}%</td>
                              <td className="px-2 py-1.5 tabular-nums">{m.support ?? 0}</td>
                            </tr>
                          ))}
                        </tbody>
                      </table>
                    </div>
                  )}
                  {evalResult.samples && evalResult.samples.length > 0 && (
                    <div className="space-y-1.5">
                      <div className="flex flex-wrap items-center justify-between gap-2 text-[10px] font-semibold uppercase tracking-wide text-ink-3">
                        <span>
                          {t('Failed Samples')} (
                          {evalResult.samples.filter((s) => !s.correct).length})
                        </span>
                        {evalResult.samples.some((s) => !s.correct) && (
                          <Button
                            size="sm"
                            variant="outline"
                            className="h-6 px-2 text-[10px] normal-case"
                            disabled={evalBusy}
                            onClick={() => void handleAddFailedSamples()}
                          >
                            <Plus className="size-3" /> {t('Add Failed Samples to Dataset Draft')}
                          </Button>
                        )}
                      </div>
                      <div className="max-h-48 space-y-1 overflow-y-auto">
                        {evalResult.samples
                          .filter((s) => !s.correct)
                          .slice(0, 50)
                          .map((s, idx) => (
                            <div
                              key={`${String(s.sampleId ?? idx)}-${idx}`}
                              className="flex flex-wrap items-center justify-between gap-2 rounded-control bg-surface px-2.5 py-1.5 text-[11px] shadow-hairline"
                            >
                              <span className="font-mono text-ink-3">{String(s.sampleId ?? '')}</span>
                              <span>
                                {t('Ground Truth')}: <b>{String(s.label ?? '')}</b> · {t('Prediction')}:{' '}
                                <b>{String(s.prediction ?? '—')}</b>
                                {s.error ? ` · ${String(s.error)}` : ''}
                              </span>
                            </div>
                          ))}
                      </div>
                    </div>
                  )}
                  {evalHistory.length > 0 && (
                    <p className="text-[10px] text-muted-foreground">
                      {t('Evaluation history')}: {evalHistory.map((h) => `${h.id} (${t(h.status)})`).join(' · ')}
                    </p>
                  )}
                </>
              )}
            </div>
          )}
        </DialogContent>
      </Dialog>

      {/* Custom Python Operator Dialog */}
      <Dialog open={customOpen} onOpenChange={setCustomOpen}>
        <DialogContent className="max-w-4xl">
          <DialogHeader>
            <DialogTitle>{t('Custom Python Operator')}</DialogTitle>
            <DialogDescription>
              {t('Define operator code and save it to the control plane. When debugging or deploying a graph containing python.custom_op, the control plane automatically sends the code to the Worker.')}
            </DialogDescription>
          </DialogHeader>
          <div className="grid min-w-0 grid-cols-1 gap-4 md:grid-cols-[240px_minmax(0,1fr)] lg:grid-cols-[260px_minmax(0,1fr)]">
            <div className="flex min-w-0 flex-col gap-2">
              <div className="flex items-center justify-between gap-2">
                <Label className="text-xs">{t('Saved Operators')}</Label>
                <Button variant="outline" size="sm" className="h-6 px-2 text-[11px]" onClick={startNewCustomOperator}>
                  {t('New')}
                </Button>
              </div>
              <ScrollArea className="h-[220px] min-w-0 rounded-control bg-inset p-2 shadow-hairline md:h-[330px]">
                <div className="space-y-1.5 pr-1">
                  {customOperators.length === 0 ? (
                    <p className="px-1 py-2 text-[11px] text-muted-foreground">{t('No custom operators yet')}</p>
                  ) : (
                    customOperators.map((op) => (
                      <button
                        key={op.id}
                        type="button"
                        onClick={() => selectCustomOperator(op)}
                        title={op.name || op.id}
                        className={`w-full min-w-0 rounded-control border px-2.5 py-2 text-left transition-colors ${
                          customId === op.id
                            ? 'border-brand/40 bg-brand-tint'
                            : 'border-transparent bg-surface shadow-hairline hover:bg-hover'
                        }`}
                      >
                        <div className="line-clamp-2 text-xs leading-snug font-medium text-ink break-words">
                          {op.name || op.id}
                        </div>
                        <div
                          className="mt-0.5 truncate font-mono text-[10px] text-ink-3"
                          title={op.id}
                        >
                          {op.id}
                        </div>
                      </button>
                    ))
                  )}
                </div>
              </ScrollArea>
            </div>
            <div className="min-w-0 space-y-3">
              <div className="grid grid-cols-1 gap-3 lg:grid-cols-2">
                <div className="min-w-0 space-y-1.5">
                  <Label className="text-xs">{t('Operator ID (@operator name)')}</Label>
                  <Input
                    value={customId}
                    onChange={(e) => setCustomId(e.target.value)}
                    className="h-8 font-mono text-xs"
                    placeholder="my_operator"
                  />
                </div>
                <div className="min-w-0 space-y-1.5">
                  <Label className="text-xs">{t('Display Name')}</Label>
                  <Input
                    value={customName}
                    onChange={(e) => setCustomName(e.target.value)}
                    className="h-8 text-xs"
                  />
                </div>
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Description')}</Label>
                <Input
                  value={customDescription}
                  onChange={(e) => setCustomDescription(e.target.value)}
                  className="h-8 text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Python Source')}</Label>
                <Textarea
                  value={customSource}
                  onChange={(e) => setCustomSource(e.target.value)}
                  className="h-[240px] resize-y font-mono text-[11px] leading-relaxed lg:h-[280px]"
                  spellCheck={false}
                />
              </div>
            </div>
          </div>
          <DialogFooter className="flex-wrap gap-2">
            <Button variant="outline" onClick={() => setCustomOpen(false)}>
              {t('Close')}
            </Button>
            <Button
              variant="destructive"
              onClick={() => void handleDeleteCustomOperator()}
              disabled={!customOperators.some((o) => o.id === customId)}
            >
              {t('Delete')}
            </Button>
            <Button variant="outline" onClick={() => void handleSaveCustomOperator()}>
              {t('Save Operator')}
            </Button>
            <Button onClick={insertCustomOperatorNode}>{t('Insert into Canvas')}</Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      {/* Create Node Group Dialog */}
      <Dialog open={groupOpen} onOpenChange={setGroupOpen}>
        <DialogContent className="max-w-md">
          <DialogHeader>
            <DialogTitle>{t('Create Node Group')}</DialogTitle>
            <DialogDescription>
              {t('Wrap the {count} selected nodes into a reusable composite node; boundary inputs/outputs are exposed as node group ports.', { count: selectedNodeIds.length })}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-4 py-1">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Node Group Key (used in node type group.<key>)')}</Label>
              <Input
                value={groupKey}
                onChange={(e) => setGroupKey(e.target.value)}
                placeholder={t('e.g. crop_gray')}
              />
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Display Name')}</Label>
              <Input
                value={groupName}
                onChange={(e) => setGroupName(e.target.value)}
                placeholder={t('e.g. Crop Grayscale Preprocess')}
              />
            </div>
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setGroupOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button onClick={createNodeGroup}>{t('Create')}</Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      {/* Deploy Dialog */}
      <Dialog open={deployOpen} onOpenChange={setDeployOpen}>
        <DialogContent className="max-w-md">
          <DialogHeader>
            <DialogTitle>{t('Deploy Pipeline Instance')}</DialogTitle>
            <DialogDescription>
              {t('Bind a video stream source and activation policy for')} <code className="font-mono text-xs">{currentPipe?.id}</code> {t('then start inference')}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-4 py-1">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Deployment Instance Name')}</Label>
              <Input
                value={deployName}
                onChange={(e) => setDeployName(e.target.value)}
                placeholder={t('e.g. Conveyor 1 QC')}
              />
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Bind Video Stream (StreamHub)')}</Label>
              <Select value={deployStreamId} onValueChange={setDeployStreamId}>
                <SelectTrigger>
                  <SelectValue placeholder={t('Select a video stream')} />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="__builtin__">{t('Use pipeline built-in source node')}</SelectItem>
                  {streams.map((s) => (
                    <SelectItem key={s.id} value={s.id}>
                      {s.name} ({s.protocol})
                    </SelectItem>
                  ))}
                </SelectContent>
              </Select>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Bind Activation Policy')}</Label>
              <Select value={deployPolicyId} onValueChange={setDeployPolicyId}>
                <SelectTrigger>
                  <SelectValue placeholder={t('Select an activation policy')} />
                </SelectTrigger>
                <SelectContent>
                  <SelectItem value="__none__">{t('No policy (always on)')}</SelectItem>
                  {policies.map((p) => (
                    <SelectItem key={p.id} value={p.id}>
                      {p.name} ({p.action_mode})
                    </SelectItem>
                  ))}
                </SelectContent>
              </Select>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Execution Profile')}</Label>
              <Select value={executionProfile} onValueChange={setExecutionProfile}>
                <SelectTrigger>
                  <SelectValue placeholder={t('Execution Profile')} />
                </SelectTrigger>
                <SelectContent>
                  {EXECUTION_PROFILES.map((ep) => (
                    <SelectItem key={ep.id} value={ep.id}>
                      {t(ep.label)}
                    </SelectItem>
                  ))}
                </SelectContent>
              </Select>
            </div>
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setDeployOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button onClick={() => void handleDeploy()} disabled={busy}>
              <Play className="h-3.5 w-3.5 mr-1.5" />
              {busy ? t('Deploying...') : t('Confirm Deploy and Run')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>
    </div>
  )
}
