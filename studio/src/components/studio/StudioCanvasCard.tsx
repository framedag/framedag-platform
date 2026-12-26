// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import {
  Background,
  Controls,
  ReactFlow,
  type Connection,
  type Edge,
  type EdgeChange,
  type Node,
  type NodeChange,
  type OnSelectionChangeParams,
} from '@xyflow/react'
import { Copy, Download, FileCode2, Trash2, Workflow } from 'lucide-react'
import {
  StudioModelsContext,
  studioEdgeTypes,
  studioNodeTypes,
} from '@/components/studio/StudioFlowElements'
import type { FlowNodeData } from '@/components/studio/studioGraph'
import { Button } from '@/components/ui/button'
import { Card } from '@/components/ui/card'
import { Textarea } from '@/components/ui/textarea'
import { useI18n } from '@/i18n/I18nContext'
import type { ModelInfo } from '@/lib/types'

interface StudioCanvasCardProps {
  viewMode: 'canvas' | 'yaml'
  onSwitchViewMode: (mode: 'canvas' | 'yaml') => void
  nodes: Node<FlowNodeData>[]
  edges: Edge[]
  selectedCount: number
  deleteActionLabel: string
  onDeleteSelection: () => void
  yamlDraft: string
  onYamlDraftChange: (val: string) => void
  yamlError: string
  onCopyYaml: () => void
  onDownloadYaml: () => void
  onApplyYaml: () => void
  modelsMap: Map<string, ModelInfo>
  onNodesChange: (changes: NodeChange<Node<FlowNodeData>>[]) => void
  onEdgesChange: (changes: EdgeChange[]) => void
  onConnect: (connection: Connection) => void
  isValidConnection: (edgeOrConn: Edge | Connection) => boolean
  onSelectionChange: (params: OnSelectionChangeParams) => void
  onNodeClick: (nodeId: string) => void
  onEdgeClick: (edgeId: string) => void
  onPaneClick: () => void
}

export function StudioCanvasCard({
  viewMode,
  onSwitchViewMode,
  nodes,
  edges,
  selectedCount,
  deleteActionLabel,
  onDeleteSelection,
  yamlDraft,
  onYamlDraftChange,
  yamlError,
  onCopyYaml,
  onDownloadYaml,
  onApplyYaml,
  modelsMap,
  onNodesChange,
  onEdgesChange,
  onConnect,
  isValidConnection,
  onSelectionChange,
  onNodeClick,
  onEdgeClick,
  onPaneClick,
}: StudioCanvasCardProps) {
  const { t } = useI18n()

  return (
    <Card className="min-h-0 gap-0 overflow-hidden py-0 lg:col-span-6">
      <div className="flex h-10 shrink-0 items-center justify-between border-b border-line/80 bg-surface/90 px-3">
        <div className="flex items-center gap-1 rounded-control border border-line/80 bg-bg p-0.5">
          <Button
            variant={viewMode === 'canvas' ? 'default' : 'ghost'}
            size="sm"
            className="h-6 px-2 text-[11px]"
            onClick={() => onSwitchViewMode('canvas')}
          >
            <Workflow className="mr-1 size-3" />
            {t('Canvas')}
          </Button>
          <Button
            variant={viewMode === 'yaml' ? 'default' : 'ghost'}
            size="sm"
            className="h-6 px-2 text-[11px]"
            onClick={() => onSwitchViewMode('yaml')}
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
                onClick={onCopyYaml}
                title={t('Copy YAML')}
              >
                <Copy className="mr-1 size-3" />
                {t('Copy')}
              </Button>
              <Button
                variant="outline"
                size="sm"
                className="h-7 px-2 text-[11px]"
                onClick={onDownloadYaml}
                title={t('Download .pipeline.yaml')}
              >
                <Download className="mr-1 size-3" />
                {t('Export')}
              </Button>
              <Button size="sm" className="h-7 px-2.5 text-[11px]" onClick={onApplyYaml}>
                {t('Apply to Canvas')}
              </Button>
            </>
          )}
          {viewMode === 'canvas' && selectedCount > 0 && (
            <Button
              variant="outline"
              size="sm"
              className="h-7 rounded-full border-red/30 bg-red-tint px-2.5 text-[11px] text-red shadow-none hover:bg-red-tint/70 hover:text-red"
              onClick={onDeleteSelection}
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
            onChange={(e) => onYamlDraftChange(e.target.value)}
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
              nodeTypes={studioNodeTypes}
              edgeTypes={studioEdgeTypes}
              deleteKeyCode={null}
              defaultEdgeOptions={{ type: 'deletable' }}
              onNodesChange={onNodesChange}
              onEdgesChange={onEdgesChange}
              onConnect={onConnect}
              isValidConnection={isValidConnection}
              onSelectionChange={onSelectionChange}
              onNodeClick={(_, n) => onNodeClick(n.id)}
              onEdgeClick={(_, edge) => onEdgeClick(edge.id)}
              onPaneClick={onPaneClick}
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
  )
}
