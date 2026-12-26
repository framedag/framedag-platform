// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useMemo, useState } from 'react'
import { FolderArchive, ImagePlus } from 'lucide-react'
import { toast } from 'sonner'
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
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { createDataset, importDatasetArchive } from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'

function fileToBase64(file: File): Promise<string> {
  return new Promise((resolve, reject) => {
    const reader = new FileReader()
    reader.onload = () => {
      const raw = String(reader.result ?? '')
      resolve(raw.includes(',') ? raw.split(',')[1] : raw)
    }
    reader.onerror = () => reject(reader.error)
    reader.readAsDataURL(file)
  })
}

export function DatasetCreateDialog({
  open,
  onOpenChange,
  defaultTask = 'detection',
  onCreated,
}: {
  open: boolean
  onOpenChange: (open: boolean) => void
  defaultTask?: string
  onCreated: (datasetId: string) => void
}) {
  const { t } = useI18n()
  const [mode, setMode] = useState<'archive' | 'images'>('archive')
  const [name, setName] = useState('')
  const [description, setDescription] = useState('')
  const [task, setTask] = useState(defaultTask || 'auto')
  const [archiveFormat, setArchiveFormat] = useState('auto')
  const [archiveFile, setArchiveFile] = useState<File | null>(null)
  const [localPath, setLocalPath] = useState('')
  const [dsLabels, setDsLabels] = useState('ok,ng')
  const [files, setFiles] = useState<Array<{ file: File; label: string }>>([])
  const [submitting, setSubmitting] = useState(false)

  const labels = useMemo(
    () => dsLabels.split(',').map((s) => s.trim()).filter(Boolean),
    [dsLabels],
  )

  const reset = () => {
    setName('')
    setDescription('')
    setTask(defaultTask || 'auto')
    setArchiveFormat('auto')
    setArchiveFile(null)
    setLocalPath('')
    setDsLabels('ok,ng')
    setFiles([])
  }

  const handleSubmit = async () => {
    if (!name.trim()) {
      toast.error(t('Please enter a dataset name'))
      return
    }
    setSubmitting(true)
    try {
      if (mode === 'archive') {
        if (!archiveFile && !localPath.trim()) {
          toast.error(t('Select a .zip archive or provide a local archive path'))
          setSubmitting(false)
          return
        }
        const archiveBase64 = archiveFile ? await fileToBase64(archiveFile) : undefined
        const res = await importDatasetArchive({
          name: name.trim(),
          description: description.trim(),
          task,
          format: archiveFormat,
          archiveBase64,
          localPath: !archiveFile ? localPath.trim() : undefined,
        })
        const createdId = res.dataset?.id || res.id
        toast.success(
          t('Imported dataset {name} ({count} samples)', {
            name: res.dataset?.name || res.name,
            count: res.version?.sampleCount ?? res.sampleCount ?? 0,
          }),
        )
        reset()
        onOpenChange(false)
        onCreated(createdId)
      } else {
        const effTask = task === 'auto' ? 'classification' : task
        if (effTask === 'classification' && labels.length < 2) {
          toast.error(t('At least two labels are required'))
          setSubmitting(false)
          return
        }
        if (files.length < 1) {
          toast.error(t('Select at least 1 image'))
          setSubmitting(false)
          return
        }
        const samples = await Promise.all(
          files.map(async (item) => ({
            label: item.label || labels[0] || 'default',
            imageBase64: await fileToBase64(item.file),
          })),
        )
        const created = await createDataset({
          name: name.trim(),
          description: description.trim(),
          task: effTask,
          labels,
          samples,
        })
        toast.success(t('Dataset created'))
        reset()
        onOpenChange(false)
        onCreated(created.id)
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to create dataset'))
    } finally {
      setSubmitting(false)
    }
  }

  return (
    <Dialog open={open} onOpenChange={onOpenChange}>
      <DialogContent className="max-w-2xl max-h-[90vh] overflow-y-auto">
        <DialogHeader>
          <DialogTitle>{t('New Dataset')}</DialogTitle>
          <DialogDescription>
            {t('Import a YOLO, COCO, or class-folder ZIP archive, or upload labeled images directly.')}
          </DialogDescription>
        </DialogHeader>

        <div className="space-y-4">
          <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Dataset Name')}</Label>
              <Input
                value={name}
                onChange={(e) => setName(e.target.value)}
                placeholder={t('e.g. pcb-defect-samples')}
                className="h-8 text-xs"
              />
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Task Type')}</Label>
              <select
                className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                value={task}
                onChange={(e) => setTask(e.target.value)}
              >
                <option value="auto">{t('Auto-detect')}</option>
                <option value="classification">{t('classification')}</option>
                <option value="detection">{t('detection')}</option>
                <option value="segmentation">{t('segmentation')}</option>
                <option value="anomaly">{t('anomaly')}</option>
                <option value="custom">{t('custom')}</option>
              </select>
            </div>
          </div>

          <div className="space-y-1.5">
            <Label className="text-xs">{t('Description')}</Label>
            <Input
              value={description}
              onChange={(e) => setDescription(e.target.value)}
              className="h-8 text-xs"
            />
          </div>

          <Tabs value={mode} onValueChange={(v) => setMode(v as 'archive' | 'images')}>
            <TabsList className="grid w-full grid-cols-2">
              <TabsTrigger value="archive" className="gap-1.5 text-xs">
                <FolderArchive className="size-3.5" /> {t('Import Archive (.zip)')}
              </TabsTrigger>
              <TabsTrigger value="images" className="gap-1.5 text-xs">
                <ImagePlus className="size-3.5" /> {t('Upload Images')}
              </TabsTrigger>
            </TabsList>

            <TabsContent value="archive" className="mt-3 space-y-3">
              <div className="grid grid-cols-1 gap-3 sm:grid-cols-2">
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Archive Format')}</Label>
                  <select
                    className="h-8 w-full rounded-control border border-line-strong/80 bg-surface px-2.5 text-xs text-ink shadow-btn outline-none focus:border-brand focus:ring-2 focus:ring-brand/20"
                    value={archiveFormat}
                    onChange={(e) => setArchiveFormat(e.target.value)}
                  >
                    <option value="auto">{t('Auto-detect (YOLO / COCO / Folder)')}</option>
                    <option value="yolo">{t('YOLO (images + labels + data.yaml)')}</option>
                    <option value="coco">{t('COCO (images + annotations JSON)')}</option>
                    <option value="folder">{t('Classification Folders (class/image)')}</option>
                  </select>
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('ZIP Archive File')}</Label>
                  <input
                    type="file"
                    accept=".zip,application/zip"
                    className="block w-full cursor-pointer text-xs text-ink-2 file:mr-3 file:cursor-pointer file:rounded-control file:border-0 file:bg-secondary file:px-2.5 file:py-1.5 file:text-xs file:font-medium file:text-ink file:shadow-btn hover:file:bg-hover"
                    onChange={(e) => {
                      const f = e.target.files?.[0] ?? null
                      setArchiveFile(f)
                      if (f && !name.trim()) setName(f.name.replace(/\.zip$/i, ''))
                    }}
                  />
                </div>
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Or Server Local Archive Path')}</Label>
                <Input
                  value={localPath}
                  onChange={(e) => setLocalPath(e.target.value)}
                  placeholder="/path/to/dataset.zip"
                  className="h-8 font-mono text-xs"
                  disabled={archiveFile !== null}
                />
              </div>
              <div className="rounded-control bg-inset px-3 py-2 text-[11px] leading-relaxed text-ink-2 shadow-hairline">
                {t('Imported archives are validated against path traversal, unpacked into content-managed storage, and frozen as v1 immediately.')}
              </div>
            </TabsContent>

            <TabsContent value="images" className="mt-3 space-y-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Labels (comma-separated)')}</Label>
                <Input
                  value={dsLabels}
                  onChange={(e) => setDsLabels(e.target.value)}
                  className="h-8 text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Select Image Files')}</Label>
                <input
                  type="file"
                  accept="image/*"
                  multiple
                  className="block w-full cursor-pointer text-xs text-ink-2 file:mr-3 file:cursor-pointer file:rounded-control file:border-0 file:bg-secondary file:px-2.5 file:py-1.5 file:text-xs file:font-medium file:text-ink file:shadow-btn hover:file:bg-hover"
                  onChange={(e) => {
                    const fs = Array.from(e.target.files ?? [])
                    setFiles(fs.map((f) => ({ file: f, label: labels[0] ?? '' })))
                  }}
                />
              </div>
              <ScrollArea className="h-[200px] rounded-md border p-2">
                <div className="space-y-1.5">
                  {files.map((item, idx) => (
                    <div
                      key={`${item.file.name}-${idx}`}
                      className="flex items-center justify-between gap-2 text-xs"
                    >
                      <span className="truncate font-mono text-[11px]">{item.file.name}</span>
                      <select
                        className="h-7 rounded-chip border border-line-strong/70 bg-surface px-1.5 text-[11px] text-ink outline-none focus:border-brand"
                        value={item.label}
                        onChange={(e) => {
                          const next = [...files]
                          next[idx] = { ...item, label: e.target.value }
                          setFiles(next)
                        }}
                      >
                        {labels.map((l) => (
                          <option key={l} value={l}>
                            {l}
                          </option>
                        ))}
                      </select>
                    </div>
                  ))}
                  {files.length === 0 && (
                    <div className="py-8 text-center text-[11px] text-muted-foreground">
                      {t('No images selected')}
                    </div>
                  )}
                </div>
              </ScrollArea>
            </TabsContent>
          </Tabs>
        </div>

        <DialogFooter>
          <Button variant="outline" onClick={() => onOpenChange(false)}>
            {t('Cancel')}
          </Button>
          <Button onClick={() => void handleSubmit()} disabled={submitting}>
            {submitting ? t('Importing...') : mode === 'archive' ? t('Import Archive') : t('Create Dataset')}
          </Button>
        </DialogFooter>
      </DialogContent>
    </Dialog>
  )
}
