// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useRef, useState } from 'react'
import Hls from 'hls.js'
import { CheckCircle2, Film, Play, Plus, RefreshCw, Scissors, Square, Trash2 } from 'lucide-react'
import { toast } from 'sonner'
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
import { Dialog, DialogContent, DialogDescription, DialogFooter, DialogHeader, DialogTitle } from '@/components/ui/dialog'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { Select, SelectContent, SelectItem, SelectTrigger, SelectValue } from '@/components/ui/select'
import { Table, TableBody, TableCell, TableHead, TableHeader, TableRow } from '@/components/ui/table'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { useI18n } from '@/i18n/I18nContext'
import {
  completeMediaRecording,
  createMediaClip,
  createMediaRecording,
  deleteMediaAsset,
  deleteMediaRecording,
  fetchMediaAssets,
  fetchMediaClips,
  fetchMediaPlayback,
  fetchMediaRecordings,
  fetchStreams,
  stopMediaRecording,
} from '@/lib/api'
import type { MediaAssetInfo, MediaClipJob, MediaPlaybackInfo, MediaRecordingInfo, StreamInfo } from '@/lib/types'

function formatDuration(ms: number): string {
  if (!Number.isFinite(ms) || ms <= 0) return '—'
  const total = Math.round(ms / 1000)
  const m = Math.floor(total / 60)
  const s = total % 60
  return `${m}:${String(s).padStart(2, '0')}`
}

export function MediaAssetsPage({ initialSearch, initialSeekMs }: { initialSearch?: string; initialSeekMs?: number } = {}) {
  const { t, formatDateTime } = useI18n()
  const [seekTargetMs, setSeekTargetMs] = useState(initialSeekMs ?? 0)
  const autoOpenedRef = useRef(false)
  const [recordings, setRecordings] = useState<MediaRecordingInfo[]>([])
  const [assets, setAssets] = useState<MediaAssetInfo[]>([])
  const [clips, setClips] = useState<MediaClipJob[]>([])
  const [streams, setStreams] = useState<StreamInfo[]>([])
  const [search, setSearch] = useState('')
  const [loading, setLoading] = useState(false)
  const [createOpen, setCreateOpen] = useState(false)
  const [recName, setRecName] = useState('')
  const [recStreamId, setRecStreamId] = useState('')
  const [recMode, setRecMode] = useState('on_demand')
  const [recSegSec, setRecSegSec] = useState('4')
  const [recRetentionSec, setRecRetentionSec] = useState('86400')
  const [creating, setCreating] = useState(false)
  const [playbackOpen, setPlaybackOpen] = useState(false)
  const [playback, setPlayback] = useState<MediaPlaybackInfo | null>(null)
  const videoRef = useRef<HTMLVideoElement | null>(null)
  const [clipOpen, setClipOpen] = useState(false)
  const [clipAssetId, setClipAssetId] = useState('')
  const [clipStart, setClipStart] = useState('0')
  const [clipEnd, setClipEnd] = useState('5000')
  const [clipPre, setClipPre] = useState('0')
  const [clipPost, setClipPost] = useState('0')
  const [clipReason, setClipReason] = useState('manual')
  const load = useCallback(async () => {
    setLoading(true)
    try {
      const [recs, assetList, clipList, streamList] = await Promise.all([
        fetchMediaRecordings({ limit: 200 }),
        fetchMediaAssets({ search: search.trim(), limit: 200 }),
        fetchMediaClips({ limit: 200 }),
        fetchStreams().catch(() => []),
      ])
      setRecordings(recs)
      setAssets(assetList)
      setClips(clipList)
      setStreams(streamList)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load media assets'))
    } finally {
      setLoading(false)
    }
  }, [search, t])

  useEffect(() => {
    void load()
  }, [load])

  useEffect(() => {
    const url = playback?.playback.playlistUrl
    const video = videoRef.current
    if (!playbackOpen || !url || !video) return
    let hls: Hls | null = null
    const applySeek = () => {
      if (seekTargetMs > 0) video.currentTime = seekTargetMs / 1000
    }
    video.addEventListener('loadedmetadata', applySeek)
    if (Hls.isSupported()) {
      hls = new Hls({ enableWorker: true })
      hls.on(Hls.Events.MANIFEST_PARSED, applySeek)
      hls.loadSource(url)
      hls.attachMedia(video)
    } else {
      video.src = url
    }
    return () => {
      video.removeEventListener('loadedmetadata', applySeek)
      if (hls) hls.destroy()
      video.removeAttribute('src')
      video.load()
    }
  }, [playback, playbackOpen, seekTargetMs])

  useEffect(() => {
    if (initialSearch) setSearch(initialSearch)
  }, [initialSearch])

  useEffect(() => {
    if (!initialSearch || autoOpenedRef.current || assets.length === 0) return
    const match = assets.find((a) => a.streamId === initialSearch || a.recordingId === initialSearch || a.sessionId === initialSearch)
    if (match) {
      autoOpenedRef.current = true
      const seek = initialSeekMs && match.startedAtMs > 0
        ? Math.max(0, initialSeekMs - match.startedAtMs)
        : initialSeekMs
      void openPlayback(match.id, seek)
    }
  }, [assets, initialSearch, initialSeekMs])

  const handleCreate = async (e: React.FormEvent) => {
    e.preventDefault()
    if (!recName.trim()) {
      toast.error(t('Please enter a recording name'))
      return
    }
    setCreating(true)
    try {
      const payload: Record<string, unknown> = {
        name: recName.trim(),
        mode: recMode,
        container: 'hls',
        segmentDurationSec: Number(recSegSec) || 4,
        retentionSec: Number(recRetentionSec) || 0,
      }
      if (recStreamId) payload.streamId = recStreamId
      await createMediaRecording(payload)
      toast.success(t('Recording started'))
      setCreateOpen(false)
      setRecName('')
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to start recording'))
    } finally {
      setCreating(false)
    }
  }
  const handleStop = async (id: string) => {
    try {
      await stopMediaRecording(id)
      toast.success(t('Recording stopped'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Stop failed'))
    }
  }

  const handleComplete = async (id: string) => {
    try {
      await completeMediaRecording(id)
      toast.success(t('Recording finalized into asset'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Complete failed'))
    }
  }

  const handleDeleteRecording = async (id: string) => {
    if (!window.confirm(t('Delete this recording?'))) return
    try {
      await deleteMediaRecording(id)
      toast.success(t('Recording deleted'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    }
  }

  const handleDeleteAsset = async (id: string) => {
    if (!window.confirm(t('Delete this media asset?'))) return
    try {
      await deleteMediaAsset(id)
      toast.success(t('Asset deleted'))
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    }
  }

  const openPlayback = async (assetId: string, seekMs?: number) => {
    try {
      const data = await fetchMediaPlayback(assetId)
      setSeekTargetMs(seekMs ?? 0)
      setPlayback(data)
      setPlaybackOpen(true)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load playback'))
    }
  }

  const openClip = (asset: MediaAssetInfo, markerMs?: number) => {
    const start = markerMs ?? 0
    setClipAssetId(asset.id)
    setClipStart(String(start))
    setClipEnd(String(Math.min(asset.durationMs || start + 5000, start + 5000)))
    setClipPre('1000')
    setClipPost('1000')
    setClipReason('manual')
    setClipOpen(true)
  }
  const handleCreateClip = async (e: React.FormEvent) => {
    e.preventDefault()
    try {
      await createMediaClip(clipAssetId, {
        startMs: Number(clipStart) || 0,
        endMs: Number(clipEnd) || 0,
        preRollMs: Number(clipPre) || 0,
        postRollMs: Number(clipPost) || 0,
        reason: clipReason,
      })
      toast.success(t('Clip job created'))
      setClipOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to create clip'))
    }
  }

  const seekTo = (ms: number) => {
    if (videoRef.current) videoRef.current.currentTime = Math.max(0, ms / 1000)
  }

  return (
    <div className="space-y-5">
      <PageHeader
        title={t('Media Library')}
        description={t('Recordings, playback, VOD assets and event-linked clips')}
        icon={<Film />}
        actions={
          <>
            <Input
              value={search}
              onChange={(e) => setSearch(e.target.value)}
              placeholder={t('Search assets...')}
              className="h-8 w-52 text-xs"
            />
            <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
              <RefreshCw className={`size-3.5 ${loading ? 'animate-spin' : ''}`} /> {t('Refresh')}
            </Button>
            <Button size="sm" onClick={() => setCreateOpen(true)}>
              <Plus className="size-3.5" /> {t('New Recording')}
            </Button>
          </>
        }
      />

      <Tabs defaultValue="recordings">
        <TabsList>
          <TabsTrigger value="recordings">{t('Recordings')} ({recordings.length})</TabsTrigger>
          <TabsTrigger value="assets">{t('VOD Assets')} ({assets.length})</TabsTrigger>
          <TabsTrigger value="clips">{t('Clips')} ({clips.length})</TabsTrigger>
        </TabsList>
        <TabsContent value="recordings">
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-base">{t('Recordings')}</CardTitle>
              <CardDescription>{t('HLS segmented recordings and one-click asset finalization')}</CardDescription>
            </CardHeader>
            <CardContent className="p-0">
              {recordings.length === 0 ? (
                <div className="p-4">
                  <EmptyState
                    icon={<Film />}
                    title={t('No recordings yet')}
                    description={t('Start a segmented HLS recording from a platform stream, or import media through the API.')}
                    action={
                      <Button size="sm" variant="outline" onClick={() => setCreateOpen(true)}>
                        <Plus className="size-3.5" /> {t('New Recording')}
                      </Button>
                    }
                  />
                </div>
              ) : (
                <Table>
                  <TableHeader>
                    <TableRow>
                      <TableHead>{t('Name')}</TableHead>
                      <TableHead>{t('Status')}</TableHead>
                      <TableHead>{t('Stream')}</TableHead>
                      <TableHead>{t('Duration')}</TableHead>
                      <TableHead>{t('Created')}</TableHead>
                      <TableHead className="text-right">{t('Actions')}</TableHead>
                    </TableRow>
                  </TableHeader>
                  <TableBody>
                    {recordings.map((r) => (
                      <TableRow key={r.id}>
                        <TableCell>
                          <div className="font-medium">{r.name || r.id}</div>
                          <div className="font-mono text-[10px] text-muted-foreground">{r.id}</div>
                        </TableCell>
                        <TableCell>
                          <Badge
                            variant={
                              r.status === 'recording' || r.status === 'starting'
                                ? 'info'
                                : r.status === 'error'
                                  ? 'destructive'
                                  : r.status === 'completed'
                                    ? 'success'
                                    : 'secondary'
                            }
                          >
                            {r.status}
                          </Badge>
                        </TableCell>
                        <TableCell className="font-mono text-xs">{r.streamId || r.sessionId || '—'}</TableCell>
                        <TableCell className="tabular-nums text-xs">{formatDuration(r.durationMs)}</TableCell>
                        <TableCell className="text-xs text-muted-foreground">{r.createdAtMs ? formatDateTime(r.createdAtMs) : '—'}</TableCell>
                        <TableCell className="text-right">
                          <div className="inline-flex items-center gap-1">
                            {(r.status === 'recording' || r.status === 'starting') && (
                              <Button size="sm" variant="outline" onClick={() => void handleStop(r.id)}>
                                <Square className="h-3 w-3 mr-1" /> {t('Stop')}
                              </Button>
                            )}
                            <Button size="sm" variant="outline" onClick={() => void handleComplete(r.id)}>
                              <CheckCircle2 className="h-3 w-3 mr-1" /> {t('Complete')}
                            </Button>
                            <Button size="icon" variant="ghost" onClick={() => void handleDeleteRecording(r.id)}>
                              <Trash2 className="h-3.5 w-3.5 text-destructive" />
                            </Button>
                          </div>
                        </TableCell>
                      </TableRow>
                    ))}
                  </TableBody>
                </Table>
              )}
            </CardContent>
          </Card>
        </TabsContent>
        <TabsContent value="assets">
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-base">{t('VOD Assets')}</CardTitle>
              <CardDescription>{t('Recorded archives and clips available for playback')}</CardDescription>
            </CardHeader>
            <CardContent className="p-0">
              {assets.length === 0 ? (
                <div className="p-4">
                  <EmptyState
                    icon={<Film />}
                    title={t('No media assets yet')}
                    description={t('Finalize a completed recording to create a playable VOD asset.')}
                  />
                </div>
              ) : (
                <Table>
                  <TableHeader>
                    <TableRow>
                      <TableHead>{t('Name')}</TableHead>
                      <TableHead>{t('Kind')}</TableHead>
                      <TableHead>{t('Status')}</TableHead>
                      <TableHead>{t('Duration')}</TableHead>
                      <TableHead>{t('Codecs')}</TableHead>
                      <TableHead className="text-right">{t('Actions')}</TableHead>
                    </TableRow>
                  </TableHeader>
                  <TableBody>
                    {assets.map((a) => (
                      <TableRow key={a.id}>
                        <TableCell>
                          <div className="font-medium">{a.name || a.id}</div>
                          <div className="font-mono text-[10px] text-muted-foreground">{a.id}</div>
                        </TableCell>
                        <TableCell><Badge variant="outline">{a.kind}</Badge></TableCell>
                        <TableCell>
                          <Badge variant={a.status === 'ready' ? 'success' : a.status === 'error' ? 'destructive' : 'secondary'}>
                            {a.status}
                          </Badge>
                        </TableCell>
                        <TableCell className="tabular-nums text-xs">{formatDuration(a.durationMs)}</TableCell>
                        <TableCell className="font-mono text-[10px] text-muted-foreground">
                          {a.codecVideo || '—'}/{a.codecAudio || '—'}
                        </TableCell>
                        <TableCell className="text-right">
                          <div className="inline-flex items-center gap-1">
                            <Button size="sm" variant="outline" onClick={() => void openPlayback(a.id)}>
                              <Play className="h-3 w-3 mr-1" /> {t('Play')}
                            </Button>
                            <Button size="sm" variant="outline" onClick={() => openClip(a)}>
                              <Scissors className="h-3 w-3 mr-1" /> {t('Clip')}
                            </Button>
                            <Button size="icon" variant="ghost" onClick={() => void handleDeleteAsset(a.id)}>
                              <Trash2 className="h-3.5 w-3.5 text-destructive" />
                            </Button>
                          </div>
                        </TableCell>
                      </TableRow>
                    ))}
                  </TableBody>
                </Table>
              )}
            </CardContent>
          </Card>
        </TabsContent>
        <TabsContent value="clips">
          <Card>
            <CardHeader className="pb-2">
              <CardTitle className="text-base">{t('Clip Jobs')}</CardTitle>
              <CardDescription>{t('Event-linked and manual highlight clip extraction')}</CardDescription>
            </CardHeader>
            <CardContent className="p-0">
              {clips.length === 0 ? (
                <div className="p-4">
                  <EmptyState
                    icon={<Scissors />}
                    title={t('No clip jobs yet')}
                    description={t('Create a clip from a VOD asset or trigger an event-linked clip.')}
                  />
                </div>
              ) : (
                <Table>
                  <TableHeader>
                    <TableRow>
                      <TableHead>{t('Clip ID')}</TableHead>
                      <TableHead>{t('Recording')}</TableHead>
                      <TableHead>{t('Range')}</TableHead>
                      <TableHead>{t('Reason')}</TableHead>
                      <TableHead>{t('Status')}</TableHead>
                    </TableRow>
                  </TableHeader>
                  <TableBody>
                    {clips.map((c) => (
                      <TableRow key={c.id}>
                        <TableCell className="font-mono text-xs">{c.id}</TableCell>
                        <TableCell className="font-mono text-xs">{c.recordingId}</TableCell>
                        <TableCell className="tabular-nums text-xs">{formatDuration(c.startMs)} - {formatDuration(c.endMs)}</TableCell>
                        <TableCell className="text-xs">{c.reason || '—'}</TableCell>
                        <TableCell>
                          <Badge
                            variant={
                              c.status === 'error'
                                ? 'destructive'
                                : c.status === 'completed' || c.status === 'done'
                                  ? 'success'
                                  : c.status === 'running'
                                    ? 'info'
                                    : 'secondary'
                            }
                          >
                            {c.status}
                          </Badge>
                        </TableCell>
                      </TableRow>
                    ))}
                  </TableBody>
                </Table>
              )}
            </CardContent>
          </Card>
        </TabsContent>
      </Tabs>

      <Dialog open={createOpen} onOpenChange={setCreateOpen}>
        <DialogContent className="sm:max-w-[460px]">
          <form onSubmit={handleCreate}>
            <DialogHeader>
              <DialogTitle>{t('New Recording')}</DialogTitle>
              <DialogDescription>{t('Record a platform stream as segmented HLS')}</DialogDescription>
            </DialogHeader>
            <div className="grid gap-3 py-4">
              <div className="grid gap-1.5">
                <Label>{t('Name')}</Label>
                <Input value={recName} onChange={(e) => setRecName(e.target.value)} />
              </div>
              <div className="grid gap-1.5">
                <Label>{t('Source Stream')}</Label>
                <Select value={recStreamId} onValueChange={setRecStreamId}>
                  <SelectTrigger><SelectValue placeholder={t('Select stream')} /></SelectTrigger>
                  <SelectContent>
                    {streams.map((s) => (
                      <SelectItem key={s.id} value={s.id}>{s.name} ({s.protocol})</SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
              <div className="grid grid-cols-2 gap-3">
                <div className="grid gap-1.5">
                  <Label>{t('Mode')}</Label>
                  <Select value={recMode} onValueChange={setRecMode}>
                    <SelectTrigger><SelectValue /></SelectTrigger>
                    <SelectContent>
                      <SelectItem value="on_demand">{t('On demand')}</SelectItem>
                      <SelectItem value="always_on">{t('Always on')}</SelectItem>
                      <SelectItem value="event_triggered">{t('Event triggered')}</SelectItem>
                    </SelectContent>
                  </Select>
                </div>
                <div className="grid gap-1.5">
                  <Label>{t('Segment seconds')}</Label>
                  <Input type="number" value={recSegSec} onChange={(e) => setRecSegSec(e.target.value)} />
                </div>
              </div>
              <div className="grid gap-1.5">
                <Label>{t('Retention seconds')}</Label>
                <Input type="number" value={recRetentionSec} onChange={(e) => setRecRetentionSec(e.target.value)} />
              </div>
            </div>
            <DialogFooter>
              <Button type="button" variant="ghost" onClick={() => setCreateOpen(false)}>{t('Cancel')}</Button>
              <Button type="submit" disabled={creating}>{creating ? t('Starting...') : t('Start Recording')}</Button>
            </DialogFooter>
          </form>
        </DialogContent>
      </Dialog>
      <Dialog open={playbackOpen} onOpenChange={setPlaybackOpen}>
        <DialogContent className="sm:max-w-[860px]">
          <DialogHeader>
            <DialogTitle>{playback?.asset.name || t('Playback')}</DialogTitle>
            <DialogDescription>
              {t('HLS playback with event timeline markers')}
            </DialogDescription>
          </DialogHeader>
          {!playback?.playback.ready ? (
            <EmptyState compact icon={<Play />} title={t('Playback is not ready for this asset')} />
          ) : (
            <div className="space-y-3">
              <video ref={videoRef} controls className="w-full rounded-md bg-black max-h-[460px]" />
              {playback.events.length > 0 && (
                <div className="space-y-2">
                  <div className="text-xs font-medium text-muted-foreground">{t('Event markers')}</div>
                  <div className="flex flex-wrap gap-1.5">
                    {playback.events.map((ev) => (
                      <Button key={ev.id} size="sm" variant="outline" onClick={() => seekTo(ev.assetTimeMs)}>
                        {formatDuration(ev.assetTimeMs)} · {ev.eventType}
                      </Button>
                    ))}
                  </div>
                </div>
              )}
              <div className="flex flex-wrap gap-2">
                {playback.events.map((ev) => (
                  <Button key={`clip-${ev.id}`} size="sm" variant="secondary"
                    onClick={() => { setPlaybackOpen(false); openClip(playback.asset, ev.assetTimeMs) }}>
                    <Scissors className="h-3 w-3 mr-1" /> {t('Clip around')} {ev.eventType}
                  </Button>
                ))}
              </div>
            </div>
          )}
        </DialogContent>
      </Dialog>

      <Dialog open={clipOpen} onOpenChange={setClipOpen}>
        <DialogContent className="sm:max-w-[460px]">
          <form onSubmit={handleCreateClip}>
            <DialogHeader>
              <DialogTitle>{t('Create Clip')}</DialogTitle>
              <DialogDescription>{clipAssetId}</DialogDescription>
            </DialogHeader>
            <div className="grid gap-3 py-4">
              <div className="grid grid-cols-2 gap-3">
                <div className="grid gap-1.5">
                  <Label>{t('Start (ms)')}</Label>
                  <Input type="number" value={clipStart} onChange={(e) => setClipStart(e.target.value)} />
                </div>
                <div className="grid gap-1.5">
                  <Label>{t('End (ms)')}</Label>
                  <Input type="number" value={clipEnd} onChange={(e) => setClipEnd(e.target.value)} />
                </div>
              </div>
              <div className="grid grid-cols-2 gap-3">
                <div className="grid gap-1.5">
                  <Label>{t('Pre-roll (ms)')}</Label>
                  <Input type="number" value={clipPre} onChange={(e) => setClipPre(e.target.value)} />
                </div>
                <div className="grid gap-1.5">
                  <Label>{t('Post-roll (ms)')}</Label>
                  <Input type="number" value={clipPost} onChange={(e) => setClipPost(e.target.value)} />
                </div>
              </div>
              <div className="grid gap-1.5">
                <Label>{t('Reason')}</Label>
                <Input value={clipReason} onChange={(e) => setClipReason(e.target.value)} />
              </div>
            </div>
            <DialogFooter>
              <Button type="button" variant="ghost" onClick={() => setClipOpen(false)}>{t('Cancel')}</Button>
              <Button type="submit">{t('Create Clip')}</Button>
            </DialogFooter>
          </form>
        </DialogContent>
      </Dialog>
    </div>
  )
}
