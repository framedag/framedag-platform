// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useCallback, useEffect, useMemo, useRef, useState } from 'react'
import {
  Activity,
  Camera,
  Eye,
  Lock,
  Pencil,
  Play,
  Plus,
  Radio,
  RefreshCw,
  Search,
  Square,
  Trash2,
  Upload,
  Wifi,
  WifiOff,
} from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader } from '@/components/ui/card'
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
import {
  Select,
  SelectContent,
  SelectItem,
  SelectTrigger,
  SelectValue,
} from '@/components/ui/select'
import { Switch } from '@/components/ui/switch'
import {
  Table,
  TableBody,
  TableCell,
  TableHead,
  TableHeader,
  TableRow,
} from '@/components/ui/table'
import {
  buildStreamPreviewWsUrl,
  createDeployment,
  createStream,
  deleteStream,
  fetchDevices,
  fetchFramedagMediaStreams,
  fetchFramedagSessions,
  fetchFramedagSettings,
  fetchPipelines,
  fetchPolicies,
  fetchStreams,
  importFramedagLocalVideo,
  probeStream,
  startStream,
  stopStream,
  updateStream,
} from '@/lib/api'
import { useI18n } from '@/i18n/I18nContext'
import type {
  ActivationPolicyInfo,
  DeviceInfo,
  FramedagMediaStreamInfo,
  FramedagSessionInfo,
  FramedagSettings,
  PipelineInfo,
  StreamInfo,
  StreamPreviewMessage,
  StreamProbeResult,
} from '@/lib/types'

interface Props {
  initialDeviceId?: string
  onNavigate?: (tab: string) => void
  onOpenMonitor?: (depId: string) => void
}

const PROTOCOLS = [
  'all',
  'rtsp',
  'whep',
  'rtmp',
  'http_flv',
  'hls',
  'srt',
  'mjpeg',
  'v4l2',
  'file',
  'test_pattern',
  'framedag',
] as const

const PROTOCOL_META: Record<
  string,
  { label: string; placeholder: string; hint: string; ingestMode: 'pull' | 'push' | 'webrtc' | 'gateway' }
> = {
  rtsp: {
    label: 'RTSP',
    placeholder: 'rtsp://192.168.1.100:554/stream1',
    hint: 'Standard security camera / NVR pull (FFmpeg libavformat + reconnect on timeout)',
    ingestMode: 'pull',
  },
  whep: {
    label: 'WebRTC WHEP',
    placeholder: 'https://media.example.com/whep/cam01',
    hint: 'Native C++20 WHEP client (libnice + OpenSSL DTLS + libsrtp2)',
    ingestMode: 'webrtc',
  },
  rtmp: {
    label: 'RTMP',
    placeholder: 'rtmp://127.0.0.1:1935/live/cam01',
    hint: 'RTMP pull from live servers or streaming gateways',
    ingestMode: 'pull',
  },
  http_flv: {
    label: 'HTTP-FLV',
    placeholder: 'http://127.0.0.1:8080/live/cam01.flv',
    hint: 'Low-latency HTTP-FLV live pull',
    ingestMode: 'pull',
  },
  hls: {
    label: 'HLS',
    placeholder: 'https://example.com/live/cam01/index.m3u8',
    hint: 'HLS (m3u8) segmented stream ingest',
    ingestMode: 'pull',
  },
  srt: {
    label: 'SRT',
    placeholder: 'srt://127.0.0.1:9000?mode=caller',
    hint: 'SRT reliable transport for lossy networks',
    ingestMode: 'pull',
  },
  mjpeg: {
    label: 'HTTP MJPEG',
    placeholder: 'http://192.168.1.101/video.mjpg',
    hint: 'MJPEG stream from IP cameras or embedded devices',
    ingestMode: 'pull',
  },
  v4l2: {
    label: 'USB / V4L2',
    placeholder: '/dev/video0',
    hint: 'Local Linux USB camera or capture card device',
    ingestMode: 'pull',
  },
  file: {
    label: 'Local Video File',
    placeholder: '/data/videos/sample.mp4',
    hint: 'Offline regression test video file with optional looping',
    ingestMode: 'pull',
  },
  test_pattern: {
    label: 'Synthetic Test Stream',
    placeholder: 'test_pattern://conveyor',
    hint: 'Built-in zero-dependency synthetic conveyor test pattern for integration and demos',
    ingestMode: 'pull',
  },
  framedag: {
    label: 'FrameDAG',
    placeholder: 'framedag://<sessionId>/<mediaStreamId>',
    hint: 'Managed FrameDAG media stream via PlatformAgent subscription',
    ingestMode: 'gateway',
  },
}

function statusBadge(status: string, translate: (key: string) => string) {
  switch (status) {
    case 'online':
      return <Badge className="bg-emerald-600 hover:bg-emerald-600 text-white">{translate('Online')}</Badge>
    case 'idle':
      return <Badge variant="secondary">{translate('Standby')}</Badge>
    case 'reconnecting':
    case 'connecting':
      return <Badge className="bg-amber-500 hover:bg-amber-500 text-white">{translate('Reconnecting')}</Badge>
    case 'error':
    case 'offline':
      return <Badge variant="destructive">{translate('Error')}</Badge>
    case 'stopped':
    default:
      return <Badge variant="outline">{translate('Stopped')}</Badge>
  }
}

interface FormState {
  id?: string
  name: string
  description: string
  protocol: string
  uri: string
  tags: string
  lifecycleMode: 'on_demand' | 'always_on'
  idleTimeoutSec: number
  preRollSec: number
  authUsername: string
  authPassword: string
  authBearerToken: string
  rtspTransport: 'tcp' | 'udp'
  patternWidth: number
  patternHeight: number
  patternFps: number
  fileLoop: boolean
  frameSessionId: string
  frameMediaStreamId: string
  frameVideo: boolean
  frameAudio: boolean
}

const EMPTY_FORM: FormState = {
  name: '',
  description: '',
  protocol: 'rtsp',
  uri: '',
  tags: '',
  lifecycleMode: 'on_demand',
  idleTimeoutSec: 30,
  preRollSec: 2,
  authUsername: '',
  authPassword: '',
  authBearerToken: '',
  rtspTransport: 'tcp',
  patternWidth: 640,
  patternHeight: 360,
  patternFps: 15,
  fileLoop: true,
  frameSessionId: '',
  frameMediaStreamId: '',
  frameVideo: true,
  frameAudio: true,
}

export function StreamsPage({ initialDeviceId, onOpenMonitor }: Props) {
  const { t } = useI18n()
  const [streams, setStreams] = useState<StreamInfo[]>([])
  const [devices, setDevices] = useState<DeviceInfo[]>([])
  const [pipelines, setPipelines] = useState<PipelineInfo[]>([])
  const [policies, setPolicies] = useState<ActivationPolicyInfo[]>([])
  const [loading, setLoading] = useState(true)
  const [protoFilter, setProtoFilter] = useState<string>('all')
  const [deviceFilter, setDeviceFilter] = useState<string>(initialDeviceId || 'all')
  const [search, setSearch] = useState('')

  useEffect(() => {
    if (initialDeviceId) {
      setDeviceFilter(initialDeviceId)
    } else if (initialDeviceId === undefined) {
      setDeviceFilter('all')
    }
  }, [initialDeviceId])

  // Create / Edit Dialog
  const [editOpen, setEditOpen] = useState(false)
  const [editingStream, setEditingStream] = useState<StreamInfo | null>(null)
  const [form, setForm] = useState<FormState>(EMPTY_FORM)
  const [saving, setSaving] = useState(false)

  // FrameDAG optional integration state
  const [fdSettings, setFdSettings] = useState<FramedagSettings | null>(null)
  const [fdSessions, setFdSessions] = useState<FramedagSessionInfo[]>([])
  const [fdMediaStreams, setFdMediaStreams] = useState<FramedagMediaStreamInfo[]>([])
  const [fdLoadingSessions, setFdLoadingSessions] = useState(false)
  const [fdLoadingStreams, setFdLoadingStreams] = useState(false)
  const [fdDiscoveryError, setFdDiscoveryError] = useState('')

  // FrameDAG local video import dialog
  const [importOpen, setImportOpen] = useState(false)
  const [importName, setImportName] = useState('')
  const [importFile, setImportFile] = useState<File | null>(null)
  const [importing, setImporting] = useState(false)

  // Detail / Preview / Probe Dialog
  const [detailStream, setDetailStream] = useState<StreamInfo | null>(null)
  const [probeResult, setProbeResult] = useState<StreamProbeResult | null>(null)
  const [probingId, setProbingId] = useState<string | null>(null)
  const [previewConnected, setPreviewConnected] = useState(false)
  const [previewFrame, setPreviewFrame] = useState<StreamPreviewMessage | null>(null)
  const canvasRef = useRef<HTMLCanvasElement | null>(null)
  const imgRef = useRef<HTMLImageElement | null>(null)

  // Quick mount form in detail dialog
  const [mountPipeId, setMountPipeId] = useState<string>('')
  const [mountPolicyId, setMountPolicyId] = useState<string>('')
  const [mountName, setMountName] = useState<string>('')
  const [mounting, setMounting] = useState(false)

  const load = useCallback(async () => {
    try {
      const [sList, dList, pList, polList, fd] = await Promise.all([
        fetchStreams(),
        fetchDevices().catch(() => [] as DeviceInfo[]),
        fetchPipelines().catch(() => [] as PipelineInfo[]),
        fetchPolicies().catch(() => [] as ActivationPolicyInfo[]),
        fetchFramedagSettings().catch(() => null),
      ])
      setStreams(sList)
      setDevices(dList)
      setPipelines(pList)
      setPolicies(polList)
      setFdSettings(fd)
      if (pList.length > 0 && !mountPipeId) setMountPipeId(pList[0].id)
      if (polList.length > 0 && !mountPolicyId) setMountPolicyId(polList[0].id)
      setDetailStream((prev) => (prev ? (sList.find((x) => x.id === prev.id) ?? prev) : null))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to load streams'))
    } finally {
      setLoading(false)
    }
  }, [mountPipeId, mountPolicyId, t])

  useEffect(() => {
    void load()
    const id = window.setInterval(() => void load(), 5000)
    return () => window.clearInterval(id)
  }, [load])

  useEffect(() => {
    if (!editOpen || form.protocol !== 'framedag') return
    let cancelled = false
    setFdDiscoveryError('')
    setFdLoadingSessions(true)
    fetchFramedagSessions()
      .then((list) => {
        if (!cancelled) setFdSessions(list)
      })
      .catch((err) => {
        if (!cancelled) {
          setFdSessions([])
          setFdDiscoveryError(err instanceof Error ? err.message : t('Failed to load FrameDAG sessions'))
        }
      })
      .finally(() => {
        if (!cancelled) setFdLoadingSessions(false)
      })
    return () => {
      cancelled = true
    }
  }, [editOpen, form.protocol, t])

  useEffect(() => {
    if (!editOpen || form.protocol !== 'framedag' || !form.frameSessionId.trim()) {
      setFdMediaStreams([])
      return
    }
    let cancelled = false
    setFdLoadingStreams(true)
    fetchFramedagMediaStreams(form.frameSessionId.trim())
      .then((list) => {
        if (!cancelled) setFdMediaStreams(list)
      })
      .catch((err) => {
        if (!cancelled) {
          setFdMediaStreams([])
          setFdDiscoveryError(
            err instanceof Error ? err.message : t('Failed to load FrameDAG media streams'),
          )
        }
      })
      .finally(() => {
        if (!cancelled) setFdLoadingStreams(false)
      })
    return () => {
      cancelled = true
    }
  }, [editOpen, form.protocol, form.frameSessionId, t])

  // Bare-stream live WS preview when detail dialog is open
  useEffect(() => {
    if (!detailStream) {
      setPreviewConnected(false)
      setPreviewFrame(null)
      return
    }
    const ws = new WebSocket(buildStreamPreviewWsUrl(detailStream.id))
    ws.onopen = () => setPreviewConnected(true)
    ws.onclose = () => setPreviewConnected(false)
    ws.onerror = () => setPreviewConnected(false)
    ws.onmessage = (evt) => {
      try {
        const msg = JSON.parse(String(evt.data)) as StreamPreviewMessage
        setPreviewFrame(msg)
      } catch {
        // ignore malformed packet
      }
    }
    return () => {
      ws.close()
      setPreviewConnected(false)
    }
  }, [detailStream?.id]) // eslint-disable-line react-hooks/exhaustive-deps

  useEffect(() => {
    const canvas = canvasRef.current
    if (!canvas || !previewFrame?.previewJpegBase64) return
    const ctx = canvas.getContext('2d')
    if (!ctx) return
    const w = previewFrame.width || 640
    const h = previewFrame.height || 360
    if (canvas.width !== w || canvas.height !== h) {
      canvas.width = w
      canvas.height = h
    }
    if (!imgRef.current) imgRef.current = new Image()
    const img = imgRef.current
    img.onload = () => {
      ctx.drawImage(img, 0, 0, w, h)
    }
    img.src = `data:image/jpeg;base64,${previewFrame.previewJpegBase64}`
  }, [previewFrame])

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    return streams.filter((s) => {
      if (protoFilter !== 'all' && s.protocol !== protoFilter) return false
      if (deviceFilter !== 'all' && s.deviceId !== deviceFilter) return false
      if (!q) return true
      return (
        s.name.toLowerCase().includes(q) ||
        s.id.toLowerCase().includes(q) ||
        s.uri.toLowerCase().includes(q) ||
        (s.deviceName ?? '').toLowerCase().includes(q) ||
        s.tags.some((t) => t.toLowerCase().includes(q))
      )
    })
  }, [streams, protoFilter, deviceFilter, search])

  const kpis = useMemo(() => {
    const total = streams.length
    const online = streams.filter((s) => s.status === 'online').length
    const idle = streams.filter((s) => s.status === 'idle' || s.status === 'stopped').length
    const fault = streams.filter(
      (s) => s.status === 'reconnecting' || s.status === 'connecting' || s.status === 'error' || s.status === 'offline',
    ).length
    return [
      { label: t('Total Streams'), value: total, icon: Camera, hint: t('Registered multi-protocol stream assets') },
      { label: t('Online Pulls'), value: online, icon: Radio, hint: t('Live demuxing and fan-out in progress') },
      { label: t('On-Demand Standby'), value: idle, icon: Activity, hint: t('Decoding resources released when idle') },
      { label: t('Reconnecting / Error'), value: fault, icon: WifiOff, hint: t('Check network or authentication credentials') },
    ]
  }, [streams, t])

  const openCreate = () => {
    setEditingStream(null)
    setForm(EMPTY_FORM)
    setEditOpen(true)
  }

  const openEdit = (s: StreamInfo) => {
    setEditingStream(s)
    const extra = s.extra ?? {}
    const framedagExtra = (extra.framedag ?? {}) as Record<string, unknown>
    const src = (s.source ?? framedagExtra) as Record<string, unknown>
    const tracks = (src.tracks ?? {}) as Record<string, unknown>
    setForm({
      id: s.id,
      name: s.name,
      description: s.description,
      protocol: s.protocol,
      uri: s.uri,
      tags: s.tags.join(', '),
      lifecycleMode: s.lifecycleMode,
      idleTimeoutSec: s.idleTimeoutSec,
      preRollSec: s.preRollSec,
      authUsername: '',
      authPassword: '',
      authBearerToken: '',
      rtspTransport: extra.rtsp_transport === 'udp' ? 'udp' : 'tcp',
      patternWidth: Number(extra.width ?? 640) || 640,
      patternHeight: Number(extra.height ?? 360) || 360,
      patternFps: Number(extra.fps ?? 15) || 15,
      fileLoop: extra.loop !== false,
      frameSessionId: String(src.sessionId ?? ''),
      frameMediaStreamId: String(src.mediaStreamId ?? src.media_stream_id ?? ''),
      frameVideo: tracks.video !== false,
      frameAudio: tracks.audio !== false,
    })
    setEditOpen(true)
  }

  const handleSave = async () => {
    if (!form.name.trim()) {
      toast.error(t('Please enter a stream name'))
      return
    }
    if (form.protocol === 'framedag') {
      if (fdSettings && !fdSettings.enabled) {
        toast.error(t('Enable FrameDAG integration in Settings first'))
        return
      }
      if (!form.frameSessionId.trim() || !form.frameMediaStreamId.trim()) {
        toast.error(t('Please select a FrameDAG session and media stream'))
        return
      }
      if (!form.frameVideo && !form.frameAudio) {
        toast.error(t('Select at least one track (video or audio)'))
        return
      }
    } else if (!form.uri.trim()) {
      toast.error(t('Please enter a stream URL'))
      return
    }
    setSaving(true)
    try {
      const meta = PROTOCOL_META[form.protocol] ?? PROTOCOL_META.rtsp
      const extra: Record<string, unknown> = {}
      if (form.protocol === 'rtsp') {
        extra.rtsp_transport = form.rtspTransport
      } else if (form.protocol === 'test_pattern') {
        extra.width = form.patternWidth
        extra.height = form.patternHeight
        extra.fps = form.patternFps
      } else if (form.protocol === 'file') {
        extra.loop = form.fileLoop
      }

      const auth: Record<string, string> = {}
      if (form.protocol === 'whep') {
        if (form.authBearerToken.trim()) auth.bearer_token = form.authBearerToken.trim()
      } else if (form.protocol !== 'framedag') {
        if (form.authUsername.trim()) auth.username = form.authUsername.trim()
        if (form.authPassword) auth.password = form.authPassword
      }

      let uri = form.uri.trim()
      let source: Record<string, unknown> | undefined
      if (form.protocol === 'framedag') {
        const sessionId = form.frameSessionId.trim()
        const mediaStreamId = form.frameMediaStreamId.trim()
        uri = `framedag://default/${sessionId}/${mediaStreamId}`
        source = {
          type: 'framedag',
          instanceId: 'default',
          sessionId,
          mediaStreamId,
          tracks: { video: form.frameVideo, audio: form.frameAudio },
        }
      }

      const payload: Record<string, unknown> = {
        name: form.name.trim(),
        description: form.description.trim(),
        protocol: form.protocol,
        uri,
        ingestMode: form.protocol === 'framedag' ? 'gateway' : meta.ingestMode,
        lifecycleMode: form.lifecycleMode,
        idleTimeoutSec: Number(form.idleTimeoutSec) || 30,
        preRollSec: Number(form.preRollSec) || 0,
        tags: form.tags
          .split(',')
          .map((t) => t.trim())
          .filter(Boolean),
        extra,
      }
      if (source) payload.source = source
      if (Object.keys(auth).length > 0) {
        payload.auth = auth
      }

      if (editingStream) {
        await updateStream(editingStream.id, payload)
        toast.success(t('Updated stream {name}', { name: form.name }))
      } else {
        await createStream(payload)
        toast.success(t('Created stream {name}', { name: form.name }))
      }
      setEditOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to save stream'))
    } finally {
      setSaving(false)
    }
  }

  const handleProbe = async (s: StreamInfo) => {
    setProbingId(s.id)
    try {
      const res = await probeStream(s.id)
      setProbeResult(res)
      setDetailStream(res.stream)
      setMountName(t('{name} Inspection', { name: res.stream.name }))
      if (res.ok) {
        toast.success(
          t('Probe succeeded: {width}×{height} @ {fps} FPS ({codec})', { width: res.info.width, height: res.info.height, fps: res.info.fps.toFixed(1), codec: res.info.codec }),
        )
      } else {
        toast.error(t('Probe failed'))
      }
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Probe failed'))
    } finally {
      setProbingId(null)
    }
  }

  const handleToggle = async (s: StreamInfo) => {
    try {
      if (s.status === 'online' || s.status === 'connecting' || s.status === 'reconnecting') {
        await stopStream(s.id)
        toast.success(t('Stopped {name}', { name: s.name }))
      } else {
        await startStream(s.id)
        toast.success(t('Started {name}', { name: s.name }))
      }
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to start/stop stream'))
    }
  }

  const handleDelete = async (s: StreamInfo) => {
    if (!window.confirm(t('Delete stream "{name}"?', { name: s.name }))) return
    try {
      await deleteStream(s.id)
      toast.success(t('Deleted {name}', { name: s.name }))
      if (detailStream?.id === s.id) setDetailStream(null)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Delete failed'))
    }
  }

  const handleOpenPreview = (s: StreamInfo) => {
    setProbeResult(null)
    setPreviewFrame(null)
    setDetailStream(s)
    setMountName(t('{name} Inspection', { name: s.name }))
  }

  const handleQuickMount = async () => {
    if (!detailStream || !mountPipeId) return
    setMounting(true)
    try {
      const dep = await createDeployment({
        pipelineId: mountPipeId,
        name: mountName.trim() || t('{name} Inspection', { name: detailStream.name }),
        streamId: detailStream.id,
        policyId: mountPolicyId || undefined,
        autoStart: true,
      })
      toast.success(t('Mounted and started: {name}', { name: dep.name }))
      setDetailStream(null)
      onOpenMonitor?.(dep.id)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to mount pipeline'))
    } finally {
      setMounting(false)
    }
  }

  const handleImportLocalVideo = async () => {
    if (!importFile) {
      toast.error(t('Please select a local video file'))
      return
    }
    setImporting(true)
    try {
      const dataUrl = await new Promise<string>((resolve, reject) => {
        const reader = new FileReader()
        reader.onload = () => resolve(String(reader.result ?? ''))
        reader.onerror = () => reject(reader.error ?? new Error('Failed to read file'))
        reader.readAsDataURL(importFile)
      })
      const b64 = dataUrl.includes(',') ? dataUrl.slice(dataUrl.indexOf(',') + 1) : dataUrl
      const res = await importFramedagLocalVideo({
        name: importName.trim() || importFile.name,
        filename: importFile.name,
        contentBase64: b64,
      })
      toast.success(t('Local video imported via FrameDAG: {name}', { name: res.stream.name }))
      setImportOpen(false)
      setImportName('')
      setImportFile(null)
      await load()
      if (res.stream) setDetailStream(res.stream)
    } catch (err) {
      toast.error(
        err instanceof Error ? err.message : t('Failed to import local video via FrameDAG'),
      )
    } finally {
      setImporting(false)
    }
  }

  const currentMeta = PROTOCOL_META[form.protocol] ?? PROTOCOL_META.rtsp

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">{t('Stream Management')}</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            {t('Unified multi-protocol ingest (RTSP / native C++20 WHEP / RTMP / HTTP-FLV / HLS / SRT / MJPEG) with 1-to-N zero-copy fan-out')}
          </p>
        </div>
        <div className="flex gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            {t('Refresh')}
          </Button>
          <Button
            variant="outline"
            size="sm"
            onClick={() => setImportOpen(true)}
            disabled={fdSettings !== null && !fdSettings.enabled}
            title={
              fdSettings !== null && !fdSettings.enabled
                ? t('Enable FrameDAG integration in Settings first')
                : undefined
            }
          >
            <Upload className="h-3.5 w-3.5 mr-1.5" />
            {t('Import Local Video')}
          </Button>
          <Button size="sm" onClick={openCreate}>
            <Plus className="h-3.5 w-3.5 mr-1.5" />
            {t('Add Stream')}
          </Button>
        </div>
      </div>

      {/* KPI Strip */}
      <div className="grid grid-cols-1 gap-4 sm:grid-cols-2 lg:grid-cols-4">
        {kpis.map((k) => {
          const Icon = k.icon
          return (
            <Card key={k.label}>
              <CardHeader className="flex flex-row items-center justify-between pb-2 space-y-0">
                <CardDescription className="text-xs font-medium">{k.label}</CardDescription>
                <Icon className="h-4 w-4 text-muted-foreground" />
              </CardHeader>
              <CardContent>
                <div className="text-2xl font-semibold tabular-nums">{k.value}</div>
                <p className="text-xs text-muted-foreground mt-1">{k.hint}</p>
              </CardContent>
            </Card>
          )
        })}
      </div>

      {/* Filters */}
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-wrap gap-1.5">
          {PROTOCOLS.map((p) => {
            const active = protoFilter === p
            const label = p === 'all' ? t('All Protocols') : t(PROTOCOL_META[p]?.label ?? p.toUpperCase())
            return (
              <Button
                key={p}
                size="sm"
                variant={active ? 'default' : 'outline'}
                className="h-7 text-xs px-2.5"
                onClick={() => setProtoFilter(p)}
              >
                {label}
              </Button>
            )
          })}
        </div>
        <div className="flex flex-wrap items-center gap-2">
          <Select value={deviceFilter} onValueChange={setDeviceFilter}>
            <SelectTrigger className="h-8 w-44 text-xs">
              <SelectValue placeholder={t('All Devices')} />
            </SelectTrigger>
            <SelectContent>
              <SelectItem value="all">{t('All Devices')}</SelectItem>
              {devices.map((d) => (
                <SelectItem key={d.id} value={d.id}>
                  {d.name}
                </SelectItem>
              ))}
            </SelectContent>
          </Select>
          <div className="relative w-60">
            <Search className="h-3.5 w-3.5 absolute left-2.5 top-1/2 -translate-y-1/2 text-muted-foreground" />
            <Input
              value={search}
              onChange={(e) => setSearch(e.target.value)}
              placeholder={t('Search name, ID, device or tag')}
              className="h-8 pl-8 text-xs"
            />
          </div>
        </div>
      </div>

      {/* Streams Table */}
      <Card>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>{t('Stream Name')}</TableHead>
                <TableHead>{t('Device / Channel')}</TableHead>
                <TableHead>{t('Protocol')}</TableHead>
                <TableHead>{t('Stream URL (masked)')}</TableHead>
                <TableHead>{t('Lifecycle')}</TableHead>
                <TableHead>{t('Status')}</TableHead>
                <TableHead>{t('Media Parameters')}</TableHead>
                <TableHead>{t('Bound Tasks')}</TableHead>
                <TableHead className="text-right">{t('Actions')}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {filtered.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={9} className="text-center text-muted-foreground py-10">
                    {t('No matching streams. Click Add Stream to connect a camera or synthetic test source.')}
                  </TableCell>
                </TableRow>
              ) : (
                filtered.map((s) => {
                  const isActive =
                    s.status === 'online' || s.status === 'connecting' || s.status === 'reconnecting'
                  const w = s.width || s.probeInfo?.width || 0
                  const h = s.height || s.probeInfo?.height || 0
                  const fps = s.fps || s.probeInfo?.fps || 0
                  const codec = s.codec || s.probeInfo?.codec || '—'
                  return (
                    <TableRow key={s.id}>
                      <TableCell>
                        <div className="font-medium text-sm">{s.name}</div>
                        <div className="flex flex-wrap items-center gap-1 mt-0.5">
                          <span className="text-[11px] font-mono text-muted-foreground">{s.id}</span>
                          {s.tags.map((t) => (
                            <Badge key={t} variant="outline" className="text-[10px] px-1 py-0">
                              {t}
                            </Badge>
                          ))}
                        </div>
                      </TableCell>
                      <TableCell>
                        {s.deviceId ? (
                          <div className="space-y-0.5">
                            <div className="text-xs font-medium truncate max-w-[160px]" title={s.deviceName || s.deviceId}>
                              {s.deviceName || s.deviceId}
                            </div>
                            <div className="flex items-center gap-1">
                              <Badge variant="outline" className="text-[10px] font-mono px-1 py-0">
                                {s.streamProfile || 'main'}
                              </Badge>
                              {s.channelId && (
                                <span className="text-[10px] font-mono text-muted-foreground truncate max-w-[96px]">
                                  {s.channelId}
                                </span>
                              )}
                            </div>
                          </div>
                        ) : (
                          <Badge variant="outline" className="text-[10px] text-muted-foreground">
                            {t('Standalone Stream')}
                          </Badge>
                        )}
                      </TableCell>
                      <TableCell>
                        <Badge variant="secondary" className="font-mono text-[11px]">
                          {PROTOCOL_META[s.protocol]?.label ?? s.protocol}
                        </Badge>
                      </TableCell>
                      <TableCell className="max-w-[260px]">
                        <div className="flex items-center gap-1.5">
                          {s.hasAuth && (
                            <span title={t('Authentication credentials stored encrypted')}>
                              <Lock className="h-3 w-3 shrink-0 text-amber-500" />
                            </span>
                          )}
                          <span className="text-xs font-mono text-muted-foreground truncate" title={s.uri}>
                            {s.uri}
                          </span>
                        </div>
                        {s.lastError && (
                          <div className="text-[11px] text-destructive truncate mt-0.5" title={s.lastError}>
                            {s.lastError}
                          </div>
                        )}
                      </TableCell>
                      <TableCell className="text-xs tabular-nums">
                        <div>{s.lifecycleMode === 'always_on' ? t('Always On') : t('On Demand')}</div>
                        <div className="text-[11px] text-muted-foreground">
                          {t('Pre-roll')} {s.preRollSec}s
                        </div>
                      </TableCell>
                      <TableCell>{statusBadge(s.status, t)}</TableCell>
                      <TableCell className="text-xs font-mono tabular-nums text-muted-foreground">
                        {w > 0 && h > 0 ? `${w}×${h}` : '—'}
                        {fps > 0 ? ` @ ${fps.toFixed(1)}` : ''}
                        <div className="text-[10px]">{codec}</div>
                      </TableCell>
                      <TableCell className="text-xs tabular-nums">
                        <Badge variant={s.boundDeployments > 0 ? 'secondary' : 'outline'}>
                          {t('{count} tasks', { count: s.boundDeployments })}
                        </Badge>
                      </TableCell>
                      <TableCell className="text-right">
                        <div className="flex items-center justify-end gap-1">
                          <Button
                            variant="outline"
                            size="sm"
                            className="h-7 px-2 text-xs"
                            disabled={probingId === s.id}
                            onClick={() => void handleProbe(s)}
                          >
                            <Activity className="h-3 w-3 mr-1" />
                            {probingId === s.id ? t('Probing') : t('Probe')}
                          </Button>
                          <Button
                            variant="secondary"
                            size="sm"
                            className="h-7 px-2 text-xs"
                            onClick={() => handleOpenPreview(s)}
                          >
                            <Eye className="h-3 w-3 mr-1" />
                            {t('Preview')}
                          </Button>
                          <Button
                            variant="outline"
                            size="icon"
                            className="h-7 w-7"
                            title={isActive ? t('Stop Pull') : t('Start Pull')}
                            onClick={() => void handleToggle(s)}
                          >
                            {isActive ? <Square className="h-3 w-3" /> : <Play className="h-3 w-3" />}
                          </Button>
                          <Button
                            variant="ghost"
                            size="icon"
                            className="h-7 w-7"
                            title={t('Edit')}
                            onClick={() => openEdit(s)}
                          >
                            <Pencil className="h-3 w-3" />
                          </Button>
                          <Button
                            variant="ghost"
                            size="icon"
                            className="h-7 w-7 text-destructive"
                            title={t('Delete')}
                            onClick={() => void handleDelete(s)}
                          >
                            <Trash2 className="h-3 w-3" />
                          </Button>
                        </div>
                      </TableCell>
                    </TableRow>
                  )
                })
              )}
            </TableBody>
          </Table>
        </CardContent>
      </Card>

      {/* Import local video through FrameDAG streaming-in */}
      <Dialog open={importOpen} onOpenChange={setImportOpen}>
        <DialogContent className="max-w-lg">
          <DialogHeader>
            <DialogTitle>{t('Import Local Video via FrameDAG')}</DialogTitle>
            <DialogDescription>
              {t('Upload a local video file to FrameDAG streaming-in and register it as a managed framedag stream. The file is stored on the FrameDAG host and played as a one-shot video source.')}
            </DialogDescription>
          </DialogHeader>
          <div className="space-y-4 py-1">
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Video File *')}</Label>
              <Input
                type="file"
                accept="video/*,.webm,.mp4,.mkv,.mov,.ts,.m3u8"
                onChange={(e) => {
                  const file = e.target.files?.[0] ?? null
                  setImportFile(file)
                  if (file && !importName) setImportName(file.name)
                }}
              />
              <p className="text-[11px] text-muted-foreground">
                {t('Supports video formats accepted by FrameDAG StreamingDemuxer (VP8/VP9/H.264/H.265/AV1 + Opus).')}
              </p>
            </div>
            <div className="space-y-1.5">
              <Label className="text-xs">{t('Stream Name')}</Label>
              <Input
                value={importName}
                onChange={(e) => setImportName(e.target.value)}
                placeholder={t('Defaults to the selected filename')}
              />
            </div>
          </div>
          <DialogFooter>
            <Button variant="outline" onClick={() => setImportOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button onClick={() => void handleImportLocalVideo()} disabled={importing || !importFile}>
              <Upload className="h-3.5 w-3.5 mr-1.5" />
              {importing ? t('Importing...') : t('Import Local Video')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      {/* Create / Edit Dialog */}
      <Dialog open={editOpen} onOpenChange={setEditOpen}>
        <DialogContent className="max-w-xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{editingStream ? t('Edit Stream') : t('Add Stream')}</DialogTitle>
            <DialogDescription>
              {t('All passwords and tokens are automatically masked as')} <code className="font-mono">***</code> {t('in lists and logs.')}
            </DialogDescription>
          </DialogHeader>

          <div className="space-y-4 py-1">
            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Name *')}</Label>
                <Input
                  value={form.name}
                  onChange={(e) => setForm((f) => ({ ...f, name: e.target.value }))}
                  placeholder={t('e.g. Line 1 Conveyor Camera')}
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Ingest Protocol')}</Label>
                <Select
                  value={form.protocol}
                  onValueChange={(v) =>
                    setForm((f) => ({
                      ...f,
                      protocol: v,
                      uri:
                        editingStream
                          ? f.uri
                          : v === 'test_pattern'
                            ? 'test_pattern://conveyor'
                            : v === 'framedag'
                              ? f.uri
                              : '',
                    }))
                  }
                >
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    {Object.entries(PROTOCOL_META).map(([k, m]) => (
                      <SelectItem key={k} value={k}>
                        {t(m.label)} ({k})
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
            </div>

            {form.protocol !== 'framedag' && (
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Stream URL (URI) *')}</Label>
                <Input
                  value={form.uri}
                  onChange={(e) => setForm((f) => ({ ...f, uri: e.target.value }))}
                  placeholder={currentMeta.placeholder}
                  className="font-mono text-xs"
                />
                <p className="text-[11px] text-muted-foreground">{t(currentMeta.hint)}</p>
              </div>
            )}

            {form.protocol === 'framedag' && (
              <div className="space-y-3 rounded-md border p-3 bg-muted/30">
                {fdSettings && !fdSettings.enabled && (
                  <p className="text-xs text-amber-600 dark:text-amber-400">
                    {t('FrameDAG integration is disabled in Settings. Enable it before starting this stream.')}
                  </p>
                )}
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('FrameDAG Session')}</Label>
                  {fdSessions.length > 0 ? (
                    <Select
                      value={form.frameSessionId}
                      onValueChange={(v) =>
                        setForm((f) => ({
                          ...f,
                          frameSessionId: v,
                          frameMediaStreamId: '',
                        }))
                      }
                    >
                      <SelectTrigger>
                        <SelectValue placeholder={t('Select a FrameDAG session')} />
                      </SelectTrigger>
                      <SelectContent>
                        {form.frameSessionId &&
                          !fdSessions.some((sess) => sess.id === form.frameSessionId) && (
                            <SelectItem value={form.frameSessionId}>
                              {form.frameSessionId}
                            </SelectItem>
                          )}
                        {fdSessions.map((sess) => (
                          <SelectItem key={sess.id} value={sess.id}>
                            {sess.name ? `${sess.name} (${sess.id})` : sess.id}
                          </SelectItem>
                        ))}
                      </SelectContent>
                    </Select>
                  ) : (
                    <Input
                      value={form.frameSessionId}
                      onChange={(e) =>
                        setForm((f) => ({
                          ...f,
                          frameSessionId: e.target.value,
                          frameMediaStreamId: '',
                        }))
                      }
                      placeholder="session_xxx"
                      className="font-mono text-xs"
                    />
                  )}
                  {fdLoadingSessions && (
                    <p className="text-[11px] text-muted-foreground">{t('Loading sessions...')}</p>
                  )}
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('FrameDAG Media Stream')}</Label>
                  {fdMediaStreams.length > 0 ? (
                    <Select
                      value={form.frameMediaStreamId}
                      onValueChange={(v) =>
                        setForm((f) => ({ ...f, frameMediaStreamId: v }))
                      }
                    >
                      <SelectTrigger>
                        <SelectValue placeholder={t('Select a media stream')} />
                      </SelectTrigger>
                      <SelectContent>
                        {form.frameMediaStreamId &&
                          !fdMediaStreams.some((ms) => ms.id === form.frameMediaStreamId) && (
                            <SelectItem value={form.frameMediaStreamId}>
                              {form.frameMediaStreamId}
                            </SelectItem>
                          )}
                        {fdMediaStreams.map((ms) => (
                          <SelectItem key={ms.id} value={ms.id}>
                            {ms.id} {ms.type ? `(${ms.type})` : ''}
                          </SelectItem>
                        ))}
                      </SelectContent>
                    </Select>
                  ) : (
                    <Input
                      value={form.frameMediaStreamId}
                      onChange={(e) =>
                        setForm((f) => ({ ...f, frameMediaStreamId: e.target.value }))
                      }
                      placeholder="sin_1"
                      className="font-mono text-xs"
                    />
                  )}
                  {fdLoadingStreams && (
                    <p className="text-[11px] text-muted-foreground">
                      {t('Loading media streams...')}
                    </p>
                  )}
                </div>
                <div className="flex items-center gap-5 text-xs">
                  <label className="flex items-center gap-1.5">
                    <input
                      type="checkbox"
                      checked={form.frameVideo}
                      onChange={(e) =>
                        setForm((f) => ({ ...f, frameVideo: e.target.checked }))
                      }
                    />
                    {t('Video')}
                  </label>
                  <label className="flex items-center gap-1.5">
                    <input
                      type="checkbox"
                      checked={form.frameAudio}
                      onChange={(e) =>
                        setForm((f) => ({ ...f, frameAudio: e.target.checked }))
                      }
                    />
                    {t('Audio')}
                  </label>
                </div>
                {fdDiscoveryError && (
                  <p className="text-[11px] text-destructive">{fdDiscoveryError}</p>
                )}
              </div>
            )}

            {/* Dynamic Auth Fields */}
            {(form.protocol === 'rtsp' || form.protocol === 'http_flv' || form.protocol === 'mjpeg') && (
              <div className="grid grid-cols-2 gap-3 rounded-md border p-3 bg-muted/30">
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Username (optional)')}</Label>
                  <Input
                    value={form.authUsername}
                    onChange={(e) => setForm((f) => ({ ...f, authUsername: e.target.value }))}
                    placeholder={editingStream?.hasAuth ? t('Leave blank to keep unchanged') : 'admin'}
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Password (optional)')}</Label>
                  <Input
                    type="password"
                    value={form.authPassword}
                    onChange={(e) => setForm((f) => ({ ...f, authPassword: e.target.value }))}
                    placeholder={editingStream?.hasAuth ? t('Leave blank to keep unchanged') : '••••••'}
                  />
                </div>
              </div>
            )}

            {form.protocol === 'whep' && (
              <div className="space-y-1.5 rounded-md border p-3 bg-muted/30">
                <Label className="text-xs">{t('Bearer Token (optional)')}</Label>
                <Input
                  type="password"
                  value={form.authBearerToken}
                  onChange={(e) => setForm((f) => ({ ...f, authBearerToken: e.target.value }))}
                  placeholder={editingStream?.hasAuth ? t('Leave blank to keep unchanged') : 'eyJ...'}
                  className="font-mono text-xs"
                />
              </div>
            )}

            {/* Dynamic Extra Options */}
            {form.protocol === 'rtsp' && (
              <div className="grid grid-cols-2 gap-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('RTSP Transport')}</Label>
                  <Select
                    value={form.rtspTransport}
                    onValueChange={(v) =>
                      setForm((f) => ({ ...f, rtspTransport: v === 'udp' ? 'udp' : 'tcp' }))
                    }
                  >
                    <SelectTrigger>
                      <SelectValue />
                    </SelectTrigger>
                    <SelectContent>
                      <SelectItem value="tcp">{t('TCP (recommended, loss resilient)')}</SelectItem>
                      <SelectItem value="udp">{t('UDP (ultra low latency)')}</SelectItem>
                    </SelectContent>
                  </Select>
                </div>
              </div>
            )}

            {form.protocol === 'test_pattern' && (
              <div className="grid grid-cols-3 gap-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Width (px)')}</Label>
                  <Input
                    type="number"
                    value={form.patternWidth}
                    onChange={(e) => setForm((f) => ({ ...f, patternWidth: Number(e.target.value) || 640 }))}
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Height (px)')}</Label>
                  <Input
                    type="number"
                    value={form.patternHeight}
                    onChange={(e) => setForm((f) => ({ ...f, patternHeight: Number(e.target.value) || 360 }))}
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">{t('Frame Rate (FPS)')}</Label>
                  <Input
                    type="number"
                    value={form.patternFps}
                    onChange={(e) => setForm((f) => ({ ...f, patternFps: Number(e.target.value) || 15 }))}
                  />
                </div>
              </div>
            )}

            {form.protocol === 'file' && (
              <div className="flex items-center justify-between rounded-md border p-3">
                <div>
                  <Label className="text-xs">{t('Loop Playback')}</Label>
                  <p className="text-[11px] text-muted-foreground">{t('Restart from the beginning after reaching the end')}</p>
                </div>
                <Switch
                  checked={form.fileLoop}
                  onCheckedChange={(checked) => setForm((f) => ({ ...f, fileLoop: checked }))}
                />
              </div>
            )}

            {/* Lifecycle */}
            <div className="grid grid-cols-3 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Lifecycle Policy')}</Label>
                <Select
                  value={form.lifecycleMode}
                  onValueChange={(v) =>
                    setForm((f) => ({
                      ...f,
                      lifecycleMode: v === 'always_on' ? 'always_on' : 'on_demand',
                    }))
                  }
                >
                  <SelectTrigger>
                    <SelectValue />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectItem value="on_demand">{t('On Demand')}</SelectItem>
                    <SelectItem value="always_on">{t('Always On')}</SelectItem>
                  </SelectContent>
                </Select>
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Idle Timeout (s)')}</Label>
                <Input
                  type="number"
                  min={5}
                  value={form.idleTimeoutSec}
                  onChange={(e) => setForm((f) => ({ ...f, idleTimeoutSec: Number(e.target.value) || 30 }))}
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Pre-roll Buffer (s)')}</Label>
                <Input
                  type="number"
                  min={0}
                  max={10}
                  value={form.preRollSec}
                  onChange={(e) => setForm((f) => ({ ...f, preRollSec: Number(e.target.value) || 0 }))}
                />
              </div>
            </div>

            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Group Tags (comma-separated)')}</Label>
                <Input
                  value={form.tags}
                  onChange={(e) => setForm((f) => ({ ...f, tags: e.target.value }))}
                  placeholder={t('line-a, entrance, qc')}
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Description')}</Label>
                <Input
                  value={form.description}
                  onChange={(e) => setForm((f) => ({ ...f, description: e.target.value }))}
                  placeholder={t('Optional description')}
                />
              </div>
            </div>
          </div>

          <DialogFooter>
            <Button variant="outline" onClick={() => setEditOpen(false)}>
              {t('Cancel')}
            </Button>
            <Button onClick={() => void handleSave()} disabled={saving}>
              {saving ? t('Saving...') : editingStream ? t('Save Changes') : t('Create Stream')}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      {/* Detail / Bare-Stream Preview / Probe Dialog */}
      <Dialog open={!!detailStream} onOpenChange={(open) => !open && setDetailStream(null)}>
        <DialogContent className="max-w-3xl max-h-[90vh] overflow-y-auto">
          {detailStream && (
            <>
              <DialogHeader>
                <div className="flex flex-wrap items-center justify-between gap-2 pr-6">
                  <div>
                    <DialogTitle className="flex items-center gap-2">
                      {detailStream.name}
                      {statusBadge(detailStream.status, t)}
                    </DialogTitle>
                    <DialogDescription className="font-mono text-xs mt-1">
                      {detailStream.id} · {detailStream.uri}
                    </DialogDescription>
                  </div>
                  <Badge
                    variant={previewConnected ? 'default' : 'outline'}
                    className={previewConnected ? 'bg-emerald-600 text-white' : ''}
                  >
                    {previewConnected ? <Wifi className="h-3 w-3 mr-1" /> : <WifiOff className="h-3 w-3 mr-1" />}
                    {previewConnected ? t('Raw Stream WS Connected') : t('Preview Disconnected')}
                  </Badge>
                </div>
              </DialogHeader>

              <div className="space-y-4">
                {/* Live Canvas Preview */}
                <div className="overflow-hidden rounded-lg border bg-zinc-950 flex items-center justify-center min-h-[280px] relative">
                  {previewFrame?.previewJpegBase64 ? (
                    <canvas
                      ref={canvasRef}
                      className="max-h-[360px] w-full object-contain"
                    />
                  ) : probeResult?.firstFrameJpegBase64 ? (
                    <img
                      src={`data:image/jpeg;base64,${probeResult.firstFrameJpegBase64}`}
                      alt={t('Probe first frame')}
                      className="max-h-[360px] w-full object-contain"
                    />
                  ) : (
                    <p className="text-xs text-zinc-400">
                      {t('Pulling raw stream preview frames via StreamHub...')}
                    </p>
                  )}
                  {previewFrame && (
                    <div className="absolute bottom-2 left-2 rounded bg-black/70 px-2 py-0.5 text-[11px] font-mono text-zinc-100 tabular-nums">
                      #{previewFrame.frameId} · {previewFrame.width}×{previewFrame.height} ·{' '}
                      {previewFrame.fps.toFixed(1)} FPS
                    </div>
                  )}
                </div>

                {/* Probe Metadata */}
                <div className="grid grid-cols-2 sm:grid-cols-4 gap-2 text-xs">
                  <div className="rounded-md border p-2.5">
                    <div className="text-muted-foreground">{t('Codec')}</div>
                    <div className="font-mono font-medium mt-0.5">
                      {probeResult?.info.codec || detailStream.codec || detailStream.probeInfo?.codec || '—'}
                    </div>
                  </div>
                  <div className="rounded-md border p-2.5">
                    <div className="text-muted-foreground">{t('Resolution')}</div>
                    <div className="font-mono font-medium mt-0.5 tabular-nums">
                      {(probeResult?.info.width || detailStream.width || detailStream.probeInfo?.width || 0) > 0
                        ? `${probeResult?.info.width || detailStream.width || detailStream.probeInfo?.width}×${probeResult?.info.height || detailStream.height || detailStream.probeInfo?.height}`
                        : '—'}
                    </div>
                  </div>
                  <div className="rounded-md border p-2.5">
                    <div className="text-muted-foreground">{t('Frame Rate')}</div>
                    <div className="font-mono font-medium mt-0.5 tabular-nums">
                      {(probeResult?.info.fps || detailStream.fps || detailStream.probeInfo?.fps || 0).toFixed(1)} FPS
                    </div>
                  </div>
                  <div className="rounded-md border p-2.5">
                    <div className="text-muted-foreground">{t('Pre-roll Buffer')}</div>
                    <div className="font-mono font-medium mt-0.5 tabular-nums">
                      {detailStream.preRollSec} s
                    </div>
                  </div>
                </div>

                <div className="flex flex-wrap gap-2">
                  <Button
                    variant="outline"
                    size="sm"
                    disabled={probingId === detailStream.id}
                    onClick={() => void handleProbe(detailStream)}
                  >
                    <Activity className="h-3.5 w-3.5 mr-1.5" />
                    {probingId === detailStream.id ? t('Probing...') : t('Probe Again')}
                  </Button>
                  <Button
                    variant="outline"
                    size="sm"
                    onClick={() => void handleToggle(detailStream)}
                  >
                    {detailStream.status === 'online' ? (
                      <>
                        <Square className="h-3.5 w-3.5 mr-1.5" />
                        {t('Stop Pull')}
                      </>
                    ) : (
                      <>
                        <Play className="h-3.5 w-3.5 mr-1.5" />
                        {t('Start Pull')}
                      </>
                    )}
                  </Button>
                </div>

                {/* Quick Mount Pipeline + Policy */}
                <div className="rounded-lg border p-4 space-y-3 bg-muted/20">
                  <div className="text-sm font-medium">{t('Quick Mount Pipeline + Activation Policy')}</div>
                  <div className="grid grid-cols-1 sm:grid-cols-3 gap-3">
                    <div className="space-y-1">
                      <Label className="text-xs">{t('Deployment Name')}</Label>
                      <Input
                        value={mountName}
                        onChange={(e) => setMountName(e.target.value)}
                        className="h-8 text-xs"
                        placeholder={t('Task instance name')}
                      />
                    </div>
                    <div className="space-y-1">
                      <Label className="text-xs">{t('Algorithm Pipeline')}</Label>
                      <Select value={mountPipeId} onValueChange={setMountPipeId}>
                        <SelectTrigger className="h-8 text-xs">
                          <SelectValue placeholder={t('Select a pipeline')} />
                        </SelectTrigger>
                        <SelectContent>
                          {pipelines.map((p) => (
                            <SelectItem key={p.id} value={p.id}>
                              {p.name}
                            </SelectItem>
                          ))}
                        </SelectContent>
                      </Select>
                    </div>
                    <div className="space-y-1">
                      <Label className="text-xs">{t('Activation Policy')}</Label>
                      <Select value={mountPolicyId} onValueChange={setMountPolicyId}>
                        <SelectTrigger className="h-8 text-xs">
                          <SelectValue placeholder={t('Select a policy')} />
                        </SelectTrigger>
                        <SelectContent>
                          {policies.map((p) => (
                            <SelectItem key={p.id} value={p.id}>
                              {p.name}
                            </SelectItem>
                          ))}
                        </SelectContent>
                      </Select>
                    </div>
                  </div>
                  <div className="flex justify-end">
                    <Button
                      size="sm"
                      disabled={mounting || !mountPipeId}
                      onClick={() => void handleQuickMount()}
                    >
                      <Play className="h-3.5 w-3.5 mr-1.5" />
                      {mounting ? t('Mounting...') : t('Mount and Start Monitoring')}
                    </Button>
                  </div>
                </div>
              </div>
            </>
          )}
        </DialogContent>
      </Dialog>
    </div>
  )
}
