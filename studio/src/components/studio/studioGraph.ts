// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import type { Edge } from '@xyflow/react'
import type { Node } from '@xyflow/react'
import type {
  DagNodeSpec,
  DagSpec,
  NodeGroupDef,
  OperatorDescriptor,
  OperatorPort,
} from '@/lib/types'

export type PortDirection = 'input' | 'output'

export const DATA_PORT_TYPES = new Set([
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

export const LOW_LEVEL_CATEGORIES = new Set([
  'image.color',
  'image.geometry',
  'image',
  'image.mask',
  'image.filter',
  'value',
  'preprocess',
])

export interface FlowNodeData extends Record<string, unknown> {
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

export const CATEGORY_COLORS: Record<string, string> = {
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

export const EXECUTION_PROFILES = [
  { id: 'auto_best', label: 'Auto Best' },
  { id: 'nvidia_trt_fp16', label: 'TensorRT FP16' },
  { id: 'intel_ov', label: 'OpenVINO' },
  { id: 'cpu_ort', label: 'ONNX Runtime' },
  { id: 'python_debug', label: 'Python Sandbox' },
]

export const CATEGORY_ORDER = [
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

export const CATEGORY_LABELS: Record<string, string> = {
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

export const TYPE_STYLE: Record<string, { color: string; shape: string; label: string }> = {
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

export function portStyle(type: string) {
  return TYPE_STYLE[type] ?? { color: '#71717a', shape: 'rounded-[3px]', label: type }
}

export const FALLBACK_IN: OperatorPort[] = [{ name: 'frame', type: 'Frame', label: 'Frame', required: true }]
export const FALLBACK_OUT: OperatorPort[] = [{ name: 'frame', type: 'Frame', label: 'Frame' }]


export function defaultLiteralValue(port: OperatorPort): unknown {
  if (port.defaultValue !== undefined) return port.defaultValue
  if (port.type === 'Bool') return false
  if (port.type === 'Int' || port.type === 'Float') return 0
  if (port.type === 'Enum') return port.valueSchema?.enum?.[0] ?? ''
  if (port.type === 'Color') return '#000000'
  if (port.type === 'String') return ''
  return undefined
}

export function isEditableLiteral(port: OperatorPort) {
  return Boolean(port.literal) && !DATA_PORT_TYPES.has(port.type)
}

export function isDataPort(port: OperatorPort) {
  return DATA_PORT_TYPES.has(port.type) || !port.literal
}

export function splitEndpoint(value: string): { node: string; port?: string } {
  const idx = value.indexOf(':')
  if (idx < 0) return { node: value }
  return { node: value.slice(0, idx), port: value.slice(idx + 1) }
}

export function portsForDescriptor(desc: OperatorDescriptor | undefined): {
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

export function dagOpsMap(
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


export function makeFlowNode(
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

export function dagToFlow(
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

export function typeCompatible(source: string, target: string) {
  return source === target || (source === 'Int' && target === 'Float')
}

export function safePortName(raw: string): string {
  return raw.replace(/[^A-Za-z0-9_]+/g, '_').replace(/^_+|_+$/g, '') || 'port'
}

export function uniqueName(base: string, used: Set<string>): string {
  let name = base
  let i = 2
  while (used.has(name)) {
    name = `${base}_${i++}`
  }
  used.add(name)
  return name
}

export function parseEdgeRef(ref: string, fallbackPort = 'frame'): { node: string; port: string } {
  const s = splitEndpoint(ref)
  return { node: s.node, port: s.port ?? fallbackPort }
}
