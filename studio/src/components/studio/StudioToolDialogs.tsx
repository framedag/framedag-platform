// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { Play } from 'lucide-react'
import { EXECUTION_PROFILES } from '@/components/studio/studioGraph'
import { Button } from '@/components/ui/button'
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
import { ScrollArea } from '@/components/ui/scroll-area'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import { Textarea } from '@/components/ui/textarea'
import { useI18n } from '@/i18n/I18nContext'
import type {
  ActivationPolicyInfo,
  CustomOperatorInfo,
  PipelineInfo,
  StreamInfo,
} from '@/lib/types'

interface StudioToolDialogsProps {
  currentPipe: PipelineInfo | null
  busy: boolean
  customOpen: boolean
  onCustomOpenChange: (open: boolean) => void
  customOperators: CustomOperatorInfo[]
  customId: string
  onCustomIdChange: (id: string) => void
  customName: string
  onCustomNameChange: (name: string) => void
  customDescription: string
  onCustomDescriptionChange: (desc: string) => void
  customSource: string
  onCustomSourceChange: (src: string) => void
  onStartNewCustomOperator: () => void
  onSelectCustomOperator: (op: CustomOperatorInfo) => void
  onDeleteCustomOperator: () => Promise<void>
  onSaveCustomOperator: () => Promise<void>
  onInsertCustomOperatorNode: () => void
  groupOpen: boolean
  onGroupOpenChange: (open: boolean) => void
  selectedNodeCount: number
  groupKey: string
  onGroupKeyChange: (key: string) => void
  groupName: string
  onGroupNameChange: (name: string) => void
  onCreateNodeGroup: () => void
  deployOpen: boolean
  onDeployOpenChange: (open: boolean) => void
  deployName: string
  onDeployNameChange: (name: string) => void
  deployStreamId: string
  onDeployStreamIdChange: (id: string) => void
  deployPolicyId: string
  onDeployPolicyIdChange: (id: string) => void
  streams: StreamInfo[]
  policies: ActivationPolicyInfo[]
  executionProfile: string
  onExecutionProfileChange: (profile: string) => void
  onDeploy: () => Promise<void>
}

export function StudioToolDialogs({
  currentPipe,
  busy,
  customOpen,
  onCustomOpenChange,
  customOperators,
  customId,
  onCustomIdChange,
  customName,
  onCustomNameChange,
  customDescription,
  onCustomDescriptionChange,
  customSource,
  onCustomSourceChange,
  onStartNewCustomOperator,
  onSelectCustomOperator,
  onDeleteCustomOperator,
  onSaveCustomOperator,
  onInsertCustomOperatorNode,
  groupOpen,
  onGroupOpenChange,
  selectedNodeCount,
  groupKey,
  onGroupKeyChange,
  groupName,
  onGroupNameChange,
  onCreateNodeGroup,
  deployOpen,
  onDeployOpenChange,
  deployName,
  onDeployNameChange,
  deployStreamId,
  onDeployStreamIdChange,
  deployPolicyId,
  onDeployPolicyIdChange,
  streams,
  policies,
  executionProfile,
  onExecutionProfileChange,
  onDeploy,
}: StudioToolDialogsProps) {
  const { t } = useI18n()
  const setCustomOpen = onCustomOpenChange
  const setCustomId = onCustomIdChange
  const setCustomName = onCustomNameChange
  const setCustomDescription = onCustomDescriptionChange
  const setCustomSource = onCustomSourceChange
  const startNewCustomOperator = onStartNewCustomOperator
  const selectCustomOperator = onSelectCustomOperator
  const handleDeleteCustomOperator = onDeleteCustomOperator
  const handleSaveCustomOperator = onSaveCustomOperator
  const insertCustomOperatorNode = onInsertCustomOperatorNode
  const setGroupOpen = onGroupOpenChange
  const selectedNodeIds = { length: selectedNodeCount }
  const setGroupKey = onGroupKeyChange
  const setGroupName = onGroupNameChange
  const createNodeGroup = onCreateNodeGroup
  const setDeployOpen = onDeployOpenChange
  const setDeployName = onDeployNameChange
  const setDeployStreamId = onDeployStreamIdChange
  const setDeployPolicyId = onDeployPolicyIdChange
  const setExecutionProfile = onExecutionProfileChange
  const handleDeploy = onDeploy

  return (
    <>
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
    </>
  )
}
