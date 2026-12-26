// Copyright (C) <2026> FrameDAG Platform
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useState } from 'react'
import {
  AlertTriangle,
  Box,
  Cpu,
  FlaskConical,
  FolderArchive,
  FolderOpen,
  GraduationCap,
  Package,
  Plus,
  RefreshCw,
  Trash2,
} from 'lucide-react'
import { toast } from 'sonner'
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { Badge, type BadgeProps } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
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
import { Switch } from '@/components/ui/switch'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { deletePack, fetchPacks, installPack, setPackEnabled, syncPackEnv } from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type { PackInfo } from '@/lib/types'

function envBadgeVariant(status: string): NonNullable<BadgeProps['variant']> {
  if (status === 'ready') return 'success'
  if (status === 'error') return 'destructive'
  if (status === 'not_built') return 'warning'
  return 'outline'
}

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

export function PacksPage({
  onTrainWithRecipe,
}: {
  onTrainWithRecipe?: (packId: string, recipeId: string) => void
}) {
  const { t } = useI18n()
  const [packs, setPacks] = useState<PackInfo[]>([])
  const [loading, setLoading] = useState(true)
  const [busyId, setBusyId] = useState<string | null>(null)
  const [installOpen, setInstallOpen] = useState(false)
  const [installMode, setInstallMode] = useState<'zip' | 'local'>('zip')
  const [zipFile, setZipFile] = useState<File | null>(null)
  const [localPath, setLocalPath] = useState('')
  const [linkLocal, setLinkLocal] = useState(false)
  const [syncEnvNow, setSyncEnvNow] = useState(true)
  const [installing, setInstalling] = useState(false)
  const [detailPack, setDetailPack] = useState<PackInfo | null>(null)

  const load = useCallback(async () => {
    setLoading(true)
    try {
      setPacks(await fetchPacks())
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load packs'))
    } finally {
      setLoading(false)
    }
  }, [t])

  useEffect(() => {
    void load()
  }, [load])

  const handleInstall = async () => {
    setInstalling(true)
    try {
      if (installMode === 'zip') {
        if (!zipFile) {
          toast.error(t('Select a pack .zip archive first'))
          setInstalling(false)
          return
        }
        const archiveBase64 = await fileToBase64(zipFile)
        await installPack({ archiveBase64, syncEnv: syncEnvNow })
      } else {
        if (!localPath.trim()) {
          toast.error(t('Enter a local pack directory path'))
          setInstalling(false)
          return
        }
        await installPack({
          localPath: localPath.trim(),
          link: linkLocal,
          syncEnv: syncEnvNow,
        })
      }
      toast.success(t('Algorithm pack installed'))
      setInstallOpen(false)
      setZipFile(null)
      setLocalPath('')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to install pack'))
    } finally {
      setInstalling(false)
    }
  }

  const handleSyncEnv = async (pack: PackInfo) => {
    setBusyId(pack.id)
    try {
      await syncPackEnv(pack.id)
      toast.success(t('Synced environment for {name}', { name: pack.name }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Environment sync failed'))
      await load()
    } finally {
      setBusyId(null)
    }
  }

  const handleToggleEnabled = async (pack: PackInfo, enabled: boolean) => {
    setBusyId(pack.id)
    try {
      await setPackEnabled(pack.id, enabled)
      setPacks((prev) => prev.map((p) => (p.id === pack.id ? { ...p, enabled } : p)))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Update failed'))
    } finally {
      setBusyId(null)
    }
  }

  const handleDelete = async (pack: PackInfo) => {
    setBusyId(pack.id)
    try {
      await deletePack(pack.id)
      toast.success(t('Deleted pack {name}', { name: pack.name }))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    } finally {
      setBusyId(null)
    }
  }

  return (
    <div className="space-y-6">
      <PageHeader
        title={t('Algorithm Packs')}
        description={t('Install, inspect, and manage reusable training recipes, exporters, inference operators, and uv-isolated Python environments')}
        actions={
          <>
            <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
              <RefreshCw className={`size-3.5 ${loading ? 'animate-spin' : ''}`} />
              {t('Refresh')}
            </Button>
            <Button size="sm" onClick={() => setInstallOpen(true)}>
              <Plus className="size-3.5" />
              {t('Install Pack')}
            </Button>
          </>
        }
      />

      {packs.length === 0 && !loading ? (
        <Card>
          <CardContent className="py-10">
            <EmptyState
              icon={<Package />}
              title={t('No algorithm packs installed')}
              description={t('Install a pack archive or local directory to unlock task-specific training recipes, exporters, and inference operators.')}
              action={
                <Button size="sm" onClick={() => setInstallOpen(true)}>
                  <Plus className="size-3.5" /> {t('Install Pack')}
                </Button>
              }
            />
          </CardContent>
        </Card>
      ) : (
        <div className="grid grid-cols-1 gap-4 lg:grid-cols-2">
          {packs.map((pack) => {
            const recipes = pack.manifest?.recipes ?? []
            const exporters = pack.manifest?.exporters ?? []
            const operators = pack.manifest?.operators ?? []
            const templates = pack.manifest?.templates ?? []
            const restrictions = pack.manifest?.usageRestrictions ?? []
            return (
              <Card key={pack.id} className="flex flex-col">
                <CardHeader className="pb-3">
                  <div className="flex items-start justify-between gap-3">
                    <div className="min-w-0 space-y-1">
                      <div className="flex flex-wrap items-center gap-1.5">
                        <CardTitle className="text-base">{pack.name}</CardTitle>
                        <Badge variant="outline" className="font-mono text-[10px]">
                          v{pack.version}
                        </Badge>
                        {pack.readOnly && (
                          <Badge variant="secondary" className="text-[10px]">
                            {t('Preinstalled')}
                          </Badge>
                        )}
                      </div>
                      <div className="font-mono text-[11px] text-ink-3">
                        {pack.id} · {pack.license || '—'}
                      </div>
                    </div>
                    <Switch
                      checked={pack.enabled}
                      disabled={busyId === pack.id}
                      onCheckedChange={(checked) => void handleToggleEnabled(pack, checked)}
                    />
                  </div>
                  <CardDescription className="line-clamp-2 text-xs">
                    {pack.description}
                  </CardDescription>
                </CardHeader>

                <CardContent className="flex flex-1 flex-col gap-3">
                  <div className="flex flex-wrap items-center gap-1.5">
                    <Badge variant={envBadgeVariant(pack.envStatus)} className="font-mono text-[10px]">
                      uv: {t(pack.envStatus || 'none')}
                      {pack.envHash ? ` · ${pack.envHash.slice(0, 8)}` : ''}
                    </Badge>
                    <Badge variant="outline" className="gap-1 text-[10px]">
                      <GraduationCap className="size-3" /> {recipes.length} {t('Recipes')}
                    </Badge>
                    <Badge variant="outline" className="gap-1 text-[10px]">
                      <Box className="size-3" /> {exporters.length} {t('Exporters')}
                    </Badge>
                    <Badge variant="outline" className="gap-1 text-[10px]">
                      <Cpu className="size-3" /> {operators.length} {t('Operators')}
                    </Badge>
                    {templates.length > 0 && (
                      <Badge variant="outline" className="gap-1 text-[10px]">
                        <FlaskConical className="size-3" /> {templates.length} {t('Templates')}
                      </Badge>
                    )}
                  </div>

                  {pack.envError && (
                    <div className="rounded-control bg-red-tint px-2.5 py-1.5 text-[11px] text-red">
                      {pack.envError}
                    </div>
                  )}

                  {restrictions.length > 0 && (
                    <div className="flex items-start gap-2 rounded-control bg-inset px-2.5 py-2 text-[10.5px] text-amber-700 dark:text-amber-300 shadow-hairline">
                      <AlertTriangle className="mt-0.5 size-3.5 shrink-0" />
                      <span className="line-clamp-2">{restrictions[0]}</span>
                    </div>
                  )}

                  {recipes.length > 0 && (
                    <div className="space-y-1.5">
                      {recipes.map((rec) => (
                        <div
                          key={rec.id}
                          className="flex items-center justify-between gap-2 rounded-control bg-inset px-2.5 py-2 shadow-hairline"
                        >
                          <div className="min-w-0">
                            <div className="flex items-center gap-1.5 text-xs font-medium text-ink">
                              <span className="truncate">{rec.name}</span>
                              <Badge variant="secondary" className="text-[9px]">
                                {t(rec.task)}
                              </Badge>
                            </div>
                            <div className="truncate font-mono text-[10px] text-ink-3">{rec.id}</div>
                          </div>
                          {onTrainWithRecipe && pack.enabled && (
                            <Button
                              size="sm"
                              variant="outline"
                              className="h-7 shrink-0 text-[11px]"
                              onClick={() => onTrainWithRecipe(pack.id, rec.id)}
                            >
                              {t('Train')}
                            </Button>
                          )}
                        </div>
                      ))}
                    </div>
                  )}

                  <div className="mt-auto flex flex-wrap items-center justify-end gap-1.5 pt-1">
                    {pack.envStatus !== 'none' && (
                      <Button
                        size="sm"
                        variant="outline"
                        className="h-7 text-[11px]"
                        disabled={busyId === pack.id}
                        onClick={() => void handleSyncEnv(pack)}
                      >
                        <RefreshCw className={`size-3 ${busyId === pack.id ? 'animate-spin' : ''}`} />
                        {t('Sync Env')}
                      </Button>
                    )}
                    <Button
                      size="sm"
                      variant="outline"
                      className="h-7 text-[11px]"
                      onClick={() => setDetailPack(pack)}
                    >
                      {t('Details')}
                    </Button>
                    {!pack.readOnly && (
                      <Button
                        size="sm"
                        variant="ghost"
                        className="h-7 px-2 text-destructive"
                        disabled={busyId === pack.id}
                        onClick={() => void handleDelete(pack)}
                      >
                        <Trash2 className="size-3.5" />
                      </Button>
                    )}
                  </div>
                </CardContent>
              </Card>
            )
          })}
        </div>
      )}

      <Dialog open={installOpen} onOpenChange={setInstallOpen}>
        <DialogContent className="max-w-lg">
          <DialogHeader>
            <DialogTitle>{t('Install Algorithm Pack')}</DialogTitle>
            <DialogDescription>
              {t('Install from a .zip archive or a local directory containing framedag-pack.json.')}
            </DialogDescription>
          </DialogHeader>

          <div className="space-y-4">
            <Tabs value={installMode} onValueChange={(v) => setInstallMode(v as 'zip' | 'local')}>
              <TabsList className="grid w-full grid-cols-2">
                <TabsTrigger value="zip" className="gap-1.5 text-xs">
                  <FolderArchive className="size-3.5" /> {t('ZIP Archive')}
                </TabsTrigger>
                <TabsTrigger value="local" className="gap-1.5 text-xs">
                  <FolderOpen className="size-3.5" /> {t('Local Path')}
                </TabsTrigger>
              </TabsList>

              <TabsContent value="zip" className="mt-3 space-y-2">
                <Label className="text-xs">{t('Pack Archive (.zip)')}</Label>
                <input
                  type="file"
                  accept=".zip,application/zip"
                  className="block w-full cursor-pointer text-xs text-ink-2 file:mr-3 file:cursor-pointer file:rounded-control file:border-0 file:bg-secondary file:px-2.5 file:py-1.5 file:text-xs file:font-medium file:text-ink file:shadow-btn hover:file:bg-hover"
                  onChange={(e) => setZipFile(e.target.files?.[0] ?? null)}
                />
              </TabsContent>

              <TabsContent value="local" className="mt-3 space-y-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Server Pack Directory')}</Label>
                  <Input
                    value={localPath}
                    onChange={(e) => setLocalPath(e.target.value)}
                    placeholder="/path/to/my-algorithm-pack"
                    className="h-8 font-mono text-xs"
                  />
                </div>
                <label className="flex items-center gap-2 text-xs text-ink-2">
                  <input
                    type="checkbox"
                    checked={linkLocal}
                    onChange={(e) => setLinkLocal(e.target.checked)}
                  />
                  {t('Link directory in place (developer mode)')}
                </label>
              </TabsContent>
            </Tabs>

            <label className="flex items-center gap-2 text-xs text-ink-2">
              <input
                type="checkbox"
                checked={syncEnvNow}
                onChange={(e) => setSyncEnvNow(e.target.checked)}
              />
              {t('Provision isolated uv Python environment on install')}
            </label>
          </div>

          <DialogFooter>
            <Button variant="outline" onClick={() => setInstallOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button disabled={installing} onClick={() => void handleInstall()}>
              {installing ? t('Installing...') : t('Install Pack')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      <Dialog open={detailPack !== null} onOpenChange={(open) => !open && setDetailPack(null)}>
        <DialogContent className="max-w-3xl max-h-[88vh] flex flex-col overflow-hidden">
          <DialogHeader>
            <DialogTitle>
              {detailPack?.name} · <span className="font-mono text-sm">v{detailPack?.version}</span>
            </DialogTitle>
            <DialogDescription>
              {detailPack?.id} · {detailPack?.installDir || ''}
            </DialogDescription>
          </DialogHeader>
          {detailPack && (
            <Tabs defaultValue="capabilities" className="min-h-0 flex-1 flex flex-col overflow-hidden">
              <TabsList className="grid w-full grid-cols-2">
                <TabsTrigger value="capabilities" className="text-xs">
                  {t('Capabilities')}
                </TabsTrigger>
                <TabsTrigger value="manifest" className="text-xs">
                  {t('Manifest JSON')}
                </TabsTrigger>
              </TabsList>
              <TabsContent value="capabilities" className="min-h-0 flex-1 overflow-hidden mt-3">
                <ScrollArea className="h-[360px] pr-2">
                  <div className="space-y-4">
                    <div>
                      <div className="mb-1.5 text-xs font-semibold text-ink">
                        {t('Recipes')} ({detailPack.manifest?.recipes?.length ?? 0})
                      </div>
                      <div className="space-y-1.5">
                        {(detailPack.manifest?.recipes ?? []).map((r) => (
                          <div key={r.id} className="rounded-control bg-inset p-2.5 text-xs shadow-hairline">
                            <div className="flex items-center gap-2 font-medium text-ink">
                              <span>{r.name}</span>
                              <Badge variant="secondary" className="text-[9px]">{t(r.task)}</Badge>
                              <span className="font-mono text-[10px] text-ink-3">{r.id}</span>
                            </div>
                            {r.description && (
                              <p className="mt-1 text-[11px] text-ink-2">{r.description}</p>
                            )}
                          </div>
                        ))}
                      </div>
                    </div>
                    <div>
                      <div className="mb-1.5 text-xs font-semibold text-ink">
                        {t('Exporters')} ({detailPack.manifest?.exporters?.length ?? 0})
                      </div>
                      <div className="space-y-1.5">
                        {(detailPack.manifest?.exporters ?? []).map((e) => (
                          <div key={e.id} className="flex items-center justify-between rounded-control bg-inset p-2.5 text-xs shadow-hairline">
                            <span className="font-medium text-ink">{e.name || e.id}</span>
                            <Badge variant="outline" className="font-mono text-[10px]">
                              {e.fromFormat} → {e.toFormat}
                            </Badge>
                          </div>
                        ))}
                      </div>
                    </div>
                    <div>
                      <div className="mb-1.5 text-xs font-semibold text-ink">
                        {t('Operators')} ({detailPack.manifest?.operators?.length ?? 0})
                      </div>
                      <div className="space-y-1.5">
                        {(detailPack.manifest?.operators ?? []).map((op) => (
                          <div key={op.id} className="rounded-control bg-inset p-2.5 text-xs shadow-hairline">
                            <div className="flex items-center gap-2">
                              <span className="font-mono font-medium text-ink">{op.id}</span>
                              {op.native && <Badge variant="info" className="text-[9px]">native</Badge>}
                              {op.task && <Badge variant="secondary" className="text-[9px]">{t(op.task)}</Badge>}
                            </div>
                            <p className="mt-1 text-[11px] text-ink-2">{op.description}</p>
                          </div>
                        ))}
                      </div>
                    </div>
                  </div>
                </ScrollArea>
              </TabsContent>
              <TabsContent value="manifest" className="min-h-0 flex-1 overflow-hidden mt-3">
                <ScrollArea className="h-[360px] rounded-control bg-inset p-3 shadow-hairline">
                  <pre className="font-mono text-[11px] whitespace-pre-wrap">
                    {JSON.stringify(detailPack.manifest, null, 2)}
                  </pre>
                </ScrollArea>
              </TabsContent>
            </Tabs>
          )}
        </DialogContent>
      </Dialog>
    </div>
  )
}
