// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { Bug, Gauge, History, Play, Plus, Save, Upload } from 'lucide-react'
import { EXECUTION_PROFILES } from '@/components/studio/studioGraph'
import { Button } from '@/components/ui/button'
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import { useI18n } from '@/i18n/I18nContext'
import type { PipelineInfo } from '@/lib/types'

interface StudioToolbarActionsProps {
  pipelines: PipelineInfo[]
  selectedPipeId: string
  onSelectPipeline: (id: string) => void
  executionProfile: string
  onExecutionProfileChange: (profile: string) => void
  customImageB64?: string
  onUploadImage: (file: File | null) => void
  onOpenCustomDialog: () => void
  selectedNodeCount: number
  onOpenGroupDialog: () => void
  onOpenVersionsDialog: () => void
  onOpenEvalDialog: () => void
  busy: boolean
  onDebugFrame: () => void
  onSave: () => void
  onOpenDeployDialog: () => void
}

export function StudioToolbarActions({
  pipelines,
  selectedPipeId,
  onSelectPipeline,
  executionProfile,
  onExecutionProfileChange,
  customImageB64,
  onUploadImage,
  onOpenCustomDialog,
  selectedNodeCount,
  onOpenGroupDialog,
  onOpenVersionsDialog,
  onOpenEvalDialog,
  busy,
  onDebugFrame,
  onSave,
  onOpenDeployDialog,
}: StudioToolbarActionsProps) {
  const { t } = useI18n()

  return (
    <>
      <Select value={selectedPipeId} onValueChange={onSelectPipeline}>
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
      <Select value={executionProfile} onValueChange={onExecutionProfileChange}>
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
          onChange={(e) => onUploadImage(e.target.files?.[0] ?? null)}
        />
        <span className="inline-flex h-8 items-center gap-1.5 rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs font-medium text-ink shadow-btn transition-[background-color,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] hover:bg-hover active:scale-[0.98]">
          <Upload className="h-3.5 w-3.5" />
          {customImageB64 ? t('Test Image Selected') : t('Load Test Image')}
        </span>
      </label>
      <Button
        variant="outline"
        size="sm"
        onClick={onOpenCustomDialog}
        title={t('Manage custom Python operators')}
      >
        {t('Custom Operators')}
      </Button>
      <Button
        variant="outline"
        size="sm"
        onClick={onOpenGroupDialog}
        disabled={selectedNodeCount === 0}
        title={t('Wrap selected nodes into a reusable node group')}
      >
        <Plus className="h-3.5 w-3.5" />
        {t('Create Node Group')}
      </Button>
      <Button
        variant="outline"
        size="sm"
        onClick={onOpenVersionsDialog}
        title={t('Pipeline version history')}
      >
        <History className="h-3.5 w-3.5" />
        {t('Versions')}
      </Button>
      <Button
        variant="outline"
        size="sm"
        onClick={onOpenEvalDialog}
        title={t('Replay evaluation on a dataset version')}
      >
        <Gauge className="h-3.5 w-3.5" />
        {t('Dataset Evaluation')}
      </Button>
      <Button variant="outline" size="sm" onClick={onDebugFrame} disabled={busy}>
        <Bug className="h-3.5 w-3.5" />
        {t('Step Debug Single Frame')}
      </Button>
      <Button variant="outline" size="sm" onClick={onSave} disabled={busy}>
        <Save className="h-3.5 w-3.5" />
        {t('Save')}
      </Button>
      <Button size="sm" onClick={onOpenDeployDialog} disabled={busy}>
        <Play className="h-3.5 w-3.5" />
        {t('Deploy and Run')}
      </Button>
    </>
  )
}
