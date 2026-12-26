// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import type { DagEdgeSpec, DagNodeSpec, DagSpec, NodeGroupDef } from './types'

export interface PipelineYamlMeta {
  name?: string
  executionProfile?: string
}

export interface PipelineYamlParseResult {
  dag?: DagSpec
  name?: string
  executionProfile?: string
  error?: string
}

function formatScalar(val: unknown): string {
  if (val === null || val === undefined) return 'null'
  if (typeof val === 'boolean' || typeof val === 'number') return String(val)
  if (typeof val === 'string') {
    if (
      val === '' ||
      val === 'true' ||
      val === 'false' ||
      val === 'null' ||
      /^-?\d+(?:\.\d+)?$/.test(val) ||
      /[\n\r:#{}[\],&*!|>'"%@`]|^\s|\s$/.test(val)
    ) {
      return JSON.stringify(val)
    }
    return val
  }
  return JSON.stringify(val)
}

function formatKey(key: string): string {
  return /^[A-Za-z_][A-Za-z0-9_.-]*$/.test(key) ? key : JSON.stringify(key)
}

function emitValue(val: unknown, indent: number): string[] {
  const pad = ' '.repeat(indent)
  if (val === null || val === undefined || typeof val !== 'object') {
    return [formatScalar(val)]
  }
  if (Array.isArray(val)) {
    if (val.length === 0) return ['[]']
    const allPrimitive = val.every(
      (item) => item === null || (typeof item !== 'object' && typeof item !== 'function'),
    )
    if (allPrimitive) {
      return [`[${val.map((x) => formatScalar(x)).join(', ')}]`]
    }
    return [JSON.stringify(val)]
  }
  const entries = Object.entries(val as Record<string, unknown>).filter(([, v]) => v !== undefined)
  if (entries.length === 0) return ['{}']
  const lines: string[] = []
  for (const [k, v] of entries) {
    if (v !== null && typeof v === 'object' && !Array.isArray(v) && Object.keys(v).length > 0) {
      lines.push(`${pad}${formatKey(k)}:`)
      lines.push(...emitValue(v, indent + 2))
    } else {
      const rendered = emitValue(v, indent + 2)
      lines.push(`${pad}${formatKey(k)}: ${rendered[0]}`)
    }
  }
  return lines
}

function formatEdgeRef(nodeAndPort: string, port?: string): string {
  if (!port) return nodeAndPort
  return nodeAndPort.includes(':') ? nodeAndPort : `${nodeAndPort}:${port}`
}

export function dagSpecToYaml(dag: DagSpec, meta?: PipelineYamlMeta): string {
  const lines: string[] = []
  lines.push('schema: framedag.pipeline')
  const name = meta?.name ?? dag.name
  if (name) lines.push(`name: ${formatScalar(name)}`)
  if (dag.execution_mode) lines.push(`executionMode: ${formatScalar(dag.execution_mode)}`)
  const profile = meta?.executionProfile ?? dag.executionProfile
  if (profile) lines.push(`executionProfile: ${formatScalar(profile)}`)
  if (typeof dag.queue_capacity === 'number') lines.push(`queueCapacity: ${dag.queue_capacity}`)

  lines.push('')
  lines.push('nodes:')
  if (!dag.nodes || dag.nodes.length === 0) {
    lines.push('  []')
  } else {
    for (const n of dag.nodes) {
      lines.push(`  - id: ${formatScalar(n.id)}`)
      lines.push(`    op: ${formatScalar(n.type)}`)
      const inputEntries = Object.entries(n.inputs ?? {}).filter(([, v]) => v !== undefined)
      if (inputEntries.length > 0) {
        lines.push('    with:')
        lines.push(...emitValue(Object.fromEntries(inputEntries), 6))
      }
    }
  }

  lines.push('')
  lines.push('edges:')
  if (!dag.edges || dag.edges.length === 0) {
    lines.push('  []')
  } else {
    for (const e of dag.edges) {
      const fromStr = formatEdgeRef(e.from, e.from_port)
      const toStr = formatEdgeRef(e.to, e.to_port)
      lines.push(`  - ${formatScalar(`${fromStr} -> ${toStr}`)}`)
    }
  }

  if (dag.groups && Object.keys(dag.groups).length > 0) {
    lines.push('')
    lines.push('groups:')
    lines.push(`  ${JSON.stringify(dag.groups)}`)
  }

  const hasPositions = dag.ui?.positions && Object.keys(dag.ui.positions).length > 0
  const hasExposed = dag.ui?.exposedPorts && Object.keys(dag.ui.exposedPorts).length > 0
  if (hasPositions || hasExposed) {
    lines.push('')
    lines.push('ui:')
    if (hasPositions) {
      lines.push('  positions:')
      for (const [nid, pos] of Object.entries(dag.ui!.positions!)) {
        lines.push(`    ${formatKey(nid)}: {x: ${Math.round(pos.x)}, y: ${Math.round(pos.y)}}`)
      }
    }
    if (hasExposed) {
      lines.push('  exposedPorts:')
      for (const [nid, ports] of Object.entries(dag.ui!.exposedPorts!)) {
        lines.push(`    ${formatKey(nid)}: [${ports.map((p) => formatScalar(p)).join(', ')}]`)
      }
    }
  }

  return `${lines.join('\n')}\n`
}

interface YamlLine {
  indent: number
  text: string
  lineNo: number
}

function stripComment(raw: string): string {
  let inSingle = false
  let inDouble = false
  let escaped = false
  for (let i = 0; i < raw.length; i += 1) {
    const ch = raw[i]
    if (escaped) {
      escaped = false
      continue
    }
    if (inDouble && ch === '\\') {
      escaped = true
      continue
    }
    if (!inSingle && ch === '"') inDouble = !inDouble
    else if (!inDouble && ch === "'") inSingle = !inSingle
    else if (!inSingle && !inDouble && ch === '#') {
      if (i === 0 || /\s/.test(raw[i - 1])) {
        return raw.slice(0, i)
      }
    }
  }
  return raw
}

function unquoteKey(raw: string): string {
  const s = raw.trim()
  if ((s.startsWith('"') && s.endsWith('"')) || (s.startsWith("'") && s.endsWith("'"))) {
    if (s.startsWith('"')) {
      try {
        return String(JSON.parse(s))
      } catch {
        return s.slice(1, -1)
      }
    }
    return s.slice(1, -1).replace(/''/g, "'")
  }
  return s
}

function parseInlineValue(raw: string): unknown {
  const s = raw.trim()
  if (s === '' || s === 'null' || s === '~') return null
  if (s === 'true' || s === 'True') return true
  if (s === 'false' || s === 'False') return false
  if (/^-?\d+$/.test(s)) return Number.parseInt(s, 10)
  if (/^-?\d+\.\d+(?:[eE][+-]?\d+)?$/.test(s)) return Number.parseFloat(s)
  if (s.startsWith('"') && s.endsWith('"')) {
    return JSON.parse(s)
  }
  if (s.startsWith("'") && s.endsWith("'")) {
    return s.slice(1, -1).replace(/''/g, "'")
  }
  if (s.startsWith('[') && s.endsWith(']')) {
    try {
      return JSON.parse(s)
    } catch {
      const inner = s.slice(1, -1).trim()
      if (!inner) return []
      return splitFlowItems(inner).map((item) => parseInlineValue(item))
    }
  }
  if (s.startsWith('{') && s.endsWith('}')) {
    try {
      return JSON.parse(s)
    } catch {
      const inner = s.slice(1, -1).trim()
      if (!inner) return {}
      const obj: Record<string, unknown> = {}
      for (const item of splitFlowItems(inner)) {
        const kv = splitKeyVal(item)
        if (!kv) throw new Error(`Invalid inline mapping entry: ${item}`)
        obj[kv.key] = parseInlineValue(kv.value)
      }
      return obj
    }
  }
  return s
}

function splitFlowItems(inner: string): string[] {
  const out: string[] = []
  let buf = ''
  let depth = 0
  let inSingle = false
  let inDouble = false
  let escaped = false
  for (let i = 0; i < inner.length; i += 1) {
    const ch = inner[i]
    if (escaped) {
      buf += ch
      escaped = false
      continue
    }
    if (inDouble && ch === '\\') {
      buf += ch
      escaped = true
      continue
    }
    if (!inSingle && ch === '"') inDouble = !inDouble
    else if (!inDouble && ch === "'") inSingle = !inSingle
    else if (!inSingle && !inDouble) {
      if (ch === '{' || ch === '[') depth += 1
      else if (ch === '}' || ch === ']') depth -= 1
      else if (ch === ',' && depth === 0) {
        out.push(buf.trim())
        buf = ''
        continue
      }
    }
    buf += ch
  }
  if (buf.trim()) out.push(buf.trim())
  return out
}

function splitKeyVal(text: string): { key: string; value: string } | null {
  let inSingle = false
  let inDouble = false
  let escaped = false
  for (let i = 0; i < text.length; i += 1) {
    const ch = text[i]
    if (escaped) {
      escaped = false
      continue
    }
    if (inDouble && ch === '\\') {
      escaped = true
      continue
    }
    if (!inSingle && ch === '"') inDouble = !inDouble
    else if (!inDouble && ch === "'") inSingle = !inSingle
    else if (!inSingle && !inDouble && ch === ':') {
      const next = text[i + 1]
      if (next === undefined || /\s/.test(next)) {
        return {
          key: unquoteKey(text.slice(0, i)),
          value: text.slice(i + 1).trim(),
        }
      }
    }
  }
  return null
}

function parseBlock(lines: YamlLine[], startIdx: number, expectedIndent: number): { value: unknown; nextIdx: number } {
  if (startIdx >= lines.length) return { value: null, nextIdx: startIdx }
  const first = lines[startIdx]
  if (first.indent < expectedIndent) return { value: null, nextIdx: startIdx }

  // List block
  if (first.text === '-' || first.text.startsWith('- ')) {
    const arr: unknown[] = []
    let idx = startIdx
    while (idx < lines.length) {
      const cur = lines[idx]
      if (cur.indent < first.indent) break
      if (cur.indent > first.indent) {
        throw new Error(`Unexpected indentation at line ${cur.lineNo}`)
      }
      if (!(cur.text === '-' || cur.text.startsWith('- '))) break
      const rest = cur.text === '-' ? '' : cur.text.slice(2).trim()
      idx += 1
      if (!rest) {
        if (idx < lines.length && lines[idx].indent > first.indent) {
          const child = parseBlock(lines, idx, lines[idx].indent)
          arr.push(child.value)
          idx = child.nextIdx
        } else {
          arr.push(null)
        }
        continue
      }
      const kv = splitKeyVal(rest)
      if (kv) {
        const obj: Record<string, unknown> = {}
        if (kv.value === '') {
          if (idx < lines.length && lines[idx].indent > first.indent) {
            const child = parseBlock(lines, idx, lines[idx].indent)
            obj[kv.key] = child.value
            idx = child.nextIdx
          } else {
            obj[kv.key] = null
          }
        } else {
          obj[kv.key] = parseInlineValue(kv.value)
        }
        while (idx < lines.length && lines[idx].indent > first.indent) {
          const sub = lines[idx]
          const skv = splitKeyVal(sub.text)
          if (!skv) throw new Error(`Expected key: value at line ${sub.lineNo}`)
          idx += 1
          if (skv.value === '') {
            if (idx < lines.length && lines[idx].indent > sub.indent) {
              const child = parseBlock(lines, idx, lines[idx].indent)
              obj[skv.key] = child.value
              idx = child.nextIdx
            } else {
              obj[skv.key] = null
            }
          } else {
            obj[skv.key] = parseInlineValue(skv.value)
          }
        }
        arr.push(obj)
      } else {
        arr.push(parseInlineValue(rest))
      }
    }
    return { value: arr, nextIdx: idx }
  }

  // Raw JSON object line inside block (e.g., groups payload)
  if (first.text.startsWith('{') && first.text.endsWith('}')) {
    return { value: parseInlineValue(first.text), nextIdx: startIdx + 1 }
  }
  if (first.text.startsWith('[') && first.text.endsWith(']')) {
    return { value: parseInlineValue(first.text), nextIdx: startIdx + 1 }
  }

  // Mapping block
  const obj: Record<string, unknown> = {}
  let idx = startIdx
  while (idx < lines.length) {
    const cur = lines[idx]
    if (cur.indent < first.indent) break
    if (cur.indent > first.indent) {
      throw new Error(`Unexpected indentation at line ${cur.lineNo}`)
    }
    const kv = splitKeyVal(cur.text)
    if (!kv) {
      throw new Error(`Expected key: value at line ${cur.lineNo}: "${cur.text}"`)
    }
    idx += 1
    if (kv.value === '') {
      if (idx < lines.length && lines[idx].indent > first.indent) {
        const child = parseBlock(lines, idx, lines[idx].indent)
        obj[kv.key] = child.value
        idx = child.nextIdx
      } else {
        obj[kv.key] = null
      }
    } else {
      obj[kv.key] = parseInlineValue(kv.value)
    }
  }
  return { value: obj, nextIdx: idx }
}

function normalizeEdge(raw: unknown, idx: number): DagEdgeSpec {
  if (typeof raw === 'string') {
    const arrow = raw.split('->')
    if (arrow.length !== 2) {
      throw new Error(`Invalid edge arrow syntax at edges[${idx}]: "${raw}"`)
    }
    return { from: arrow[0].trim(), to: arrow[1].trim() }
  }
  if (raw && typeof raw === 'object' && !Array.isArray(raw)) {
    const e = raw as Record<string, unknown>
    const from = typeof e.from === 'string' ? e.from.trim() : ''
    const to = typeof e.to === 'string' ? e.to.trim() : ''
    if (!from || !to) {
      throw new Error(`Edge at edges[${idx}] requires string 'from' and 'to'`)
    }
    const out: DagEdgeSpec = { from, to }
    if (typeof e.from_port === 'string') out.from_port = e.from_port
    if (typeof e.to_port === 'string') out.to_port = e.to_port
    return out
  }
  throw new Error(`Invalid edge entry at edges[${idx}]`)
}

export function yamlToDagSpec(text: string): PipelineYamlParseResult {
  try {
    const rawLines = text.replace(/\r\n/g, '\n').split('\n')
    const lines: YamlLine[] = []
    for (let i = 0; i < rawLines.length; i += 1) {
      const cleaned = stripComment(rawLines[i])
      if (!cleaned.trim()) continue
      if (cleaned.trim() === '---' || cleaned.trim() === '...') continue
      const indentMatch = cleaned.match(/^ */)
      lines.push({
        indent: indentMatch ? indentMatch[0].length : 0,
        text: cleaned.trim(),
        lineNo: i + 1,
      })
    }
    if (lines.length === 0) {
      return { error: 'YAML document is empty' }
    }
    const parsed = parseBlock(lines, 0, lines[0].indent)
    if (!parsed.value || typeof parsed.value !== 'object' || Array.isArray(parsed.value)) {
      return { error: 'Top-level YAML value must be a mapping object' }
    }
    const root = parsed.value as Record<string, unknown>
    if (!Array.isArray(root.nodes)) {
      return { error: 'Missing required "nodes" array' }
    }

    const nodes: DagNodeSpec[] = root.nodes.map((item, idx) => {
      if (!item || typeof item !== 'object' || Array.isArray(item)) {
        throw new Error(`nodes[${idx}] must be a mapping object`)
      }
      const n = item as Record<string, unknown>
      const id = typeof n.id === 'string' ? n.id.trim() : ''
      const type =
        typeof n.op === 'string'
          ? n.op.trim()
          : typeof n.type === 'string'
            ? n.type.trim()
            : ''
      if (!id || !type) {
        throw new Error(`nodes[${idx}] requires non-empty "id" and "op"/"type"`)
      }
      const inputsRaw = n.with ?? n.inputs
      const inputs =
        inputsRaw && typeof inputsRaw === 'object' && !Array.isArray(inputsRaw)
          ? (inputsRaw as Record<string, unknown>)
          : undefined
      return inputs ? { id, type, inputs } : { id, type }
    })

    const edgesRaw = Array.isArray(root.edges) ? root.edges : []
    const edges: DagEdgeSpec[] = edgesRaw.map((e, idx) => normalizeEdge(e, idx))

    const mode = root.executionMode ?? root.execution_mode
    const executionMode =
      mode === 'strict_deterministic' || mode === 'realtime_stream' ? mode : undefined
    const executionProfile =
      typeof root.executionProfile === 'string' && root.executionProfile.trim()
        ? root.executionProfile.trim()
        : undefined
    const name = typeof root.name === 'string' && root.name.trim() ? root.name.trim() : undefined

    const dag: DagSpec = { nodes, edges }
    if (name) dag.name = name
    if (executionMode) dag.execution_mode = executionMode
    if (executionProfile) dag.executionProfile = executionProfile
    const qcap = root.queueCapacity ?? root.queue_capacity
    if (typeof qcap === 'number' && Number.isFinite(qcap)) {
      dag.queue_capacity = Math.max(1, Math.min(256, Math.round(qcap)))
    }
    if (root.groups && typeof root.groups === 'object' && !Array.isArray(root.groups)) {
      dag.groups = root.groups as Record<string, NodeGroupDef>
    }
    if (root.ui && typeof root.ui === 'object' && !Array.isArray(root.ui)) {
      dag.ui = root.ui as DagSpec['ui']
    }

    return { dag, name, executionProfile }
  } catch (err) {
    return { error: err instanceof Error ? err.message : String(err) }
  }
}
