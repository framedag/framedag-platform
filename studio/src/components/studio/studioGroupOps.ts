// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import type { Edge, Node } from '@xyflow/react'
import {
  FALLBACK_IN,
  FALLBACK_OUT,
  type FlowNodeData,
  type PortDirection,
  defaultLiteralValue,
  groupToDescriptor,
  isEditableLiteral,
  makeFlowNode,
  parseEdgeRef,
  portStyle,
  safePortName,
  uniqueName,
} from '@/components/studio/studioGraph'
import type {
  DagEdgeSpec,
  DagNodeSpec,
  GroupInputSpec,
  GroupOutputSpec,
  NodeGroupDef,
  OperatorDescriptor,
} from '@/lib/types'

export interface CreateNodeGroupResult {
  key: string
  def: NodeGroupDef
  groupNodeId: string
  defaultInputs: Record<string, unknown>
  nextNodes: Node<FlowNodeData>[]
  nextEdges: Edge[]
  internalNodeCount: number
}

export function computeCreateNodeGroup(params: {
  key: string
  groupName: string
  nodes: Node<FlowNodeData>[]
  edges: Edge[]
  selectedNodeIds: string[]
}): CreateNodeGroupResult {
  const { key, groupName, nodes, edges, selectedNodeIds } = params
  const selectedSet = new Set(selectedNodeIds)
  const selectedNodes = nodes.filter((n) => selectedSet.has(n.id))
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
  return {
    key,
    def,
    groupNodeId,
    defaultInputs,
    nextNodes: [...keptNodes, groupNode],
    nextEdges: [...keptEdges, ...newEdges],
    internalNodeCount: internalNodes.length,
  }
}

export interface UngroupNodeResult {
  key: string
  def: NodeGroupDef
  nextNodes: Node<FlowNodeData>[]
  nextEdges: Edge[]
  firstNewNodeId: string | null
}

export function computeUngroupNode(params: {
  groupNode: Node<FlowNodeData>
  key: string
  def: NodeGroupDef
  nodes: Node<FlowNodeData>[]
  edges: Edge[]
  groups: Record<string, NodeGroupDef>
  opsMap: Map<string, OperatorDescriptor>
}): UngroupNodeResult {
  const { groupNode, key, def, nodes, edges, groups, opsMap } = params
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
    return makeFlowNode(flatId, inner, desc, {
      x: groupNode.position.x + (idx % 3) * 220,
      y: groupNode.position.y + Math.floor(idx / 3) * 160,
    })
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
  return {
    key,
    def,
    nextNodes: [...nodes.filter((n) => n.id !== groupNode.id), ...newNodes],
    nextEdges: [...keptEdges, ...newEdges],
    firstNewNodeId: newNodes[0]?.id ?? null,
  }
}
