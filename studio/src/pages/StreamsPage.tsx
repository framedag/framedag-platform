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
  fetchPipelines,
  fetchPolicies,
  fetchStreams,
  probeStream,
  startStream,
  stopStream,
  updateStream,
} from '@/lib/api'
import type {
  ActivationPolicyInfo,
  DeviceInfo,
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
] as const

const PROTOCOL_META: Record<
  string,
  { label: string; placeholder: string; hint: string; ingestMode: 'pull' | 'push' | 'webrtc' }
> = {
  rtsp: {
    label: 'RTSP',
    placeholder: 'rtsp://192.168.1.100:554/stream1',
    hint: '标准安防摄像机 / NVR 拉流（FFmpeg libavformat + 超时重连）',
    ingestMode: 'pull',
  },
  whep: {
    label: 'WebRTC WHEP',
    placeholder: 'https://media.example.com/whep/cam01',
    hint: '原生 C++20 WHEP 客户端（libnice + OpenSSL DTLS + libsrtp2）',
    ingestMode: 'webrtc',
  },
  rtmp: {
    label: 'RTMP',
    placeholder: 'rtmp://127.0.0.1:1935/live/cam01',
    hint: '直播服务器或推流网关 RTMP 拉流',
    ingestMode: 'pull',
  },
  http_flv: {
    label: 'HTTP-FLV',
    placeholder: 'http://127.0.0.1:8080/live/cam01.flv',
    hint: '低延迟 HTTP-FLV 实时拉流',
    ingestMode: 'pull',
  },
  hls: {
    label: 'HLS',
    placeholder: 'https://example.com/live/cam01/index.m3u8',
    hint: 'HLS (m3u8) 切片流接入',
    ingestMode: 'pull',
  },
  srt: {
    label: 'SRT',
    placeholder: 'srt://127.0.0.1:9000?mode=caller',
    hint: 'SRT 弱网可靠传输流',
    ingestMode: 'pull',
  },
  mjpeg: {
    label: 'HTTP MJPEG',
    placeholder: 'http://192.168.1.101/video.mjpg',
    hint: 'IP 摄像机或嵌入式设备 MJPEG 流',
    ingestMode: 'pull',
  },
  v4l2: {
    label: 'USB / V4L2',
    placeholder: '/dev/video0',
    hint: '本地 Linux USB 摄像头或采集卡设备',
    ingestMode: 'pull',
  },
  file: {
    label: '本地视频文件',
    placeholder: '/data/videos/sample.mp4',
    hint: '离线回归测试视频文件，可开启循环播放',
    ingestMode: 'pull',
  },
  test_pattern: {
    label: '合成测试流',
    placeholder: 'test_pattern://conveyor',
    hint: '内置零依赖合成传送带测试画面，适合联调与演示',
    ingestMode: 'pull',
  },
}

function statusBadge(status: string) {
  switch (status) {
    case 'online':
      return <Badge className="bg-emerald-600 hover:bg-emerald-600 text-white">在线</Badge>
    case 'idle':
      return <Badge variant="secondary">待机</Badge>
    case 'reconnecting':
    case 'connecting':
      return <Badge className="bg-amber-500 hover:bg-amber-500 text-white">重连中</Badge>
    case 'error':
    case 'offline':
      return <Badge variant="destructive">异常</Badge>
    case 'stopped':
    default:
      return <Badge variant="outline">已停止</Badge>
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
}

export function StreamsPage({ initialDeviceId, onOpenMonitor }: Props) {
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
      const [sList, dList, pList, polList] = await Promise.all([
        fetchStreams(),
        fetchDevices().catch(() => [] as DeviceInfo[]),
        fetchPipelines().catch(() => [] as PipelineInfo[]),
        fetchPolicies().catch(() => [] as ActivationPolicyInfo[]),
      ])
      setStreams(sList)
      setDevices(dList)
      setPipelines(pList)
      setPolicies(polList)
      if (pList.length > 0 && !mountPipeId) setMountPipeId(pList[0].id)
      if (polList.length > 0 && !mountPolicyId) setMountPolicyId(polList[0].id)
      setDetailStream((prev) => (prev ? (sList.find((x) => x.id === prev.id) ?? prev) : null))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载视频流列表失败')
    } finally {
      setLoading(false)
    }
  }, [mountPipeId, mountPolicyId])

  useEffect(() => {
    void load()
    const id = window.setInterval(() => void load(), 5000)
    return () => window.clearInterval(id)
  }, [load])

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
      { label: '视频流总数', value: total, icon: Camera, hint: '已注册多协议流资产' },
      { label: '在线拉流', value: online, icon: Radio, hint: '正在实时解包与分发' },
      { label: '按需待机', value: idle, icon: Activity, hint: '空闲自动释放解码资源' },
      { label: '重连 / 异常', value: fault, icon: WifiOff, hint: '需检查网络或鉴权凭据' },
    ]
  }, [streams])

  const openCreate = () => {
    setEditingStream(null)
    setForm(EMPTY_FORM)
    setEditOpen(true)
  }

  const openEdit = (s: StreamInfo) => {
    setEditingStream(s)
    const extra = s.extra ?? {}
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
    })
    setEditOpen(true)
  }

  const handleSave = async () => {
    if (!form.name.trim() || !form.uri.trim()) {
      toast.error('请填写名称和流地址')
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
      } else {
        if (form.authUsername.trim()) auth.username = form.authUsername.trim()
        if (form.authPassword) auth.password = form.authPassword
      }

      const payload: Record<string, unknown> = {
        name: form.name.trim(),
        description: form.description.trim(),
        protocol: form.protocol,
        uri: form.uri.trim(),
        ingestMode: meta.ingestMode,
        lifecycleMode: form.lifecycleMode,
        idleTimeoutSec: Number(form.idleTimeoutSec) || 30,
        preRollSec: Number(form.preRollSec) || 0,
        tags: form.tags
          .split(',')
          .map((t) => t.trim())
          .filter(Boolean),
        extra,
      }
      if (Object.keys(auth).length > 0) {
        payload.auth = auth
      }

      if (editingStream) {
        await updateStream(editingStream.id, payload)
        toast.success(`已更新视频流 ${form.name}`)
      } else {
        await createStream(payload)
        toast.success(`已创建视频流 ${form.name}`)
      }
      setEditOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '保存视频流失败')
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
      setMountName(`${res.stream.name} 检测`)
      if (res.ok) {
        toast.success(
          `探测成功: ${res.info.width}×${res.info.height} @ ${res.info.fps.toFixed(1)} FPS (${res.info.codec})`,
        )
      } else {
        toast.error('探测失败')
      }
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '探测失败')
    } finally {
      setProbingId(null)
    }
  }

  const handleToggle = async (s: StreamInfo) => {
    try {
      if (s.status === 'online' || s.status === 'connecting' || s.status === 'reconnecting') {
        await stopStream(s.id)
        toast.success(`已停止 ${s.name}`)
      } else {
        await startStream(s.id)
        toast.success(`已启动 ${s.name}`)
      }
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '启停视频流失败')
    }
  }

  const handleDelete = async (s: StreamInfo) => {
    if (!window.confirm(`确定删除视频流「${s.name}」吗？`)) return
    try {
      await deleteStream(s.id)
      toast.success(`已删除 ${s.name}`)
      if (detailStream?.id === s.id) setDetailStream(null)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '删除失败')
    }
  }

  const handleOpenPreview = (s: StreamInfo) => {
    setProbeResult(null)
    setPreviewFrame(null)
    setDetailStream(s)
    setMountName(`${s.name} 检测`)
  }

  const handleQuickMount = async () => {
    if (!detailStream || !mountPipeId) return
    setMounting(true)
    try {
      const dep = await createDeployment({
        pipelineId: mountPipeId,
        name: mountName.trim() || `${detailStream.name} 检测`,
        streamId: detailStream.id,
        policyId: mountPolicyId || undefined,
        autoStart: true,
      })
      toast.success(`已挂载并启动: ${dep.name}`)
      setDetailStream(null)
      onOpenMonitor?.(dep.id)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '挂载流水线失败')
    } finally {
      setMounting(false)
    }
  }

  const currentMeta = PROTOCOL_META[form.protocol] ?? PROTOCOL_META.rtsp

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">视频流管理</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            多协议统一接入（RTSP / 原生 C++20 WHEP / RTMP / HTTP-FLV / HLS / SRT / MJPEG）与 1-to-N 零拷贝分发
          </p>
        </div>
        <div className="flex gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            刷新
          </Button>
          <Button size="sm" onClick={openCreate}>
            <Plus className="h-3.5 w-3.5 mr-1.5" />
            新增视频流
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
            const label = p === 'all' ? '全部协议' : (PROTOCOL_META[p]?.label ?? p.toUpperCase())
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
              <SelectValue placeholder="全部设备" />
            </SelectTrigger>
            <SelectContent>
              <SelectItem value="all">全部设备</SelectItem>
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
              placeholder="搜索名称、ID、设备或标签"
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
                <TableHead>视频流名称</TableHead>
                <TableHead>所属设备 / 通道</TableHead>
                <TableHead>协议</TableHead>
                <TableHead>流地址（已脱敏）</TableHead>
                <TableHead>生命周期</TableHead>
                <TableHead>状态</TableHead>
                <TableHead>媒体参数</TableHead>
                <TableHead>绑定任务</TableHead>
                <TableHead className="text-right">操作</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {filtered.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={9} className="text-center text-muted-foreground py-10">
                    暂无匹配的视频流，点击「新增视频流」接入摄像机或合成测试源。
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
                            独立流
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
                            <span title="已加密存储鉴权凭据">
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
                        <div>{s.lifecycleMode === 'always_on' ? '常驻保活' : '按需拉流'}</div>
                        <div className="text-[11px] text-muted-foreground">
                          预录 {s.preRollSec}s
                        </div>
                      </TableCell>
                      <TableCell>{statusBadge(s.status)}</TableCell>
                      <TableCell className="text-xs font-mono tabular-nums text-muted-foreground">
                        {w > 0 && h > 0 ? `${w}×${h}` : '—'}
                        {fps > 0 ? ` @ ${fps.toFixed(1)}` : ''}
                        <div className="text-[10px]">{codec}</div>
                      </TableCell>
                      <TableCell className="text-xs tabular-nums">
                        <Badge variant={s.boundDeployments > 0 ? 'secondary' : 'outline'}>
                          {s.boundDeployments} 个任务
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
                            {probingId === s.id ? '探测中' : '探测'}
                          </Button>
                          <Button
                            variant="secondary"
                            size="sm"
                            className="h-7 px-2 text-xs"
                            onClick={() => handleOpenPreview(s)}
                          >
                            <Eye className="h-3 w-3 mr-1" />
                            预览
                          </Button>
                          <Button
                            variant="outline"
                            size="icon"
                            className="h-7 w-7"
                            title={isActive ? '停止拉流' : '启动拉流'}
                            onClick={() => void handleToggle(s)}
                          >
                            {isActive ? <Square className="h-3 w-3" /> : <Play className="h-3 w-3" />}
                          </Button>
                          <Button
                            variant="ghost"
                            size="icon"
                            className="h-7 w-7"
                            title="编辑"
                            onClick={() => openEdit(s)}
                          >
                            <Pencil className="h-3 w-3" />
                          </Button>
                          <Button
                            variant="ghost"
                            size="icon"
                            className="h-7 w-7 text-destructive"
                            title="删除"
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

      {/* Create / Edit Dialog */}
      <Dialog open={editOpen} onOpenChange={setEditOpen}>
        <DialogContent className="max-w-xl max-h-[88vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{editingStream ? '编辑视频流' : '新增视频流'}</DialogTitle>
            <DialogDescription>
              所有密码与 Token 在列表与日志中均会自动脱敏为 <code className="font-mono">***</code>
            </DialogDescription>
          </DialogHeader>

          <div className="space-y-4 py-1">
            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">名称 *</Label>
                <Input
                  value={form.name}
                  onChange={(e) => setForm((f) => ({ ...f, name: e.target.value }))}
                  placeholder="例如：1号产线传送带相机"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">接入协议</Label>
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
                        {m.label} ({k})
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
            </div>

            <div className="space-y-1.5">
              <Label className="text-xs">流地址 (URI) *</Label>
              <Input
                value={form.uri}
                onChange={(e) => setForm((f) => ({ ...f, uri: e.target.value }))}
                placeholder={currentMeta.placeholder}
                className="font-mono text-xs"
              />
              <p className="text-[11px] text-muted-foreground">{currentMeta.hint}</p>
            </div>

            {/* Dynamic Auth Fields */}
            {(form.protocol === 'rtsp' || form.protocol === 'http_flv' || form.protocol === 'mjpeg') && (
              <div className="grid grid-cols-2 gap-3 rounded-md border p-3 bg-muted/30">
                <div className="space-y-1.5">
                  <Label className="text-xs">用户名（可选）</Label>
                  <Input
                    value={form.authUsername}
                    onChange={(e) => setForm((f) => ({ ...f, authUsername: e.target.value }))}
                    placeholder={editingStream?.hasAuth ? '留空保持不变' : 'admin'}
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">密码（可选）</Label>
                  <Input
                    type="password"
                    value={form.authPassword}
                    onChange={(e) => setForm((f) => ({ ...f, authPassword: e.target.value }))}
                    placeholder={editingStream?.hasAuth ? '留空保持不变' : '••••••'}
                  />
                </div>
              </div>
            )}

            {form.protocol === 'whep' && (
              <div className="space-y-1.5 rounded-md border p-3 bg-muted/30">
                <Label className="text-xs">Bearer Token（可选）</Label>
                <Input
                  type="password"
                  value={form.authBearerToken}
                  onChange={(e) => setForm((f) => ({ ...f, authBearerToken: e.target.value }))}
                  placeholder={editingStream?.hasAuth ? '留空保持不变' : 'eyJ...'}
                  className="font-mono text-xs"
                />
              </div>
            )}

            {/* Dynamic Extra Options */}
            {form.protocol === 'rtsp' && (
              <div className="grid grid-cols-2 gap-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">RTSP 传输层</Label>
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
                      <SelectItem value="tcp">TCP（推荐，抗丢包）</SelectItem>
                      <SelectItem value="udp">UDP（超低延迟）</SelectItem>
                    </SelectContent>
                  </Select>
                </div>
              </div>
            )}

            {form.protocol === 'test_pattern' && (
              <div className="grid grid-cols-3 gap-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">宽度 (px)</Label>
                  <Input
                    type="number"
                    value={form.patternWidth}
                    onChange={(e) => setForm((f) => ({ ...f, patternWidth: Number(e.target.value) || 640 }))}
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">高度 (px)</Label>
                  <Input
                    type="number"
                    value={form.patternHeight}
                    onChange={(e) => setForm((f) => ({ ...f, patternHeight: Number(e.target.value) || 360 }))}
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">帧率 (FPS)</Label>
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
                  <Label className="text-xs">循环播放</Label>
                  <p className="text-[11px] text-muted-foreground">文件到达末尾后自动从头继续</p>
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
                <Label className="text-xs">生命周期策略</Label>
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
                    <SelectItem value="on_demand">按需拉流</SelectItem>
                    <SelectItem value="always_on">常驻保活</SelectItem>
                  </SelectContent>
                </Select>
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">空闲释放 (秒)</Label>
                <Input
                  type="number"
                  min={5}
                  value={form.idleTimeoutSec}
                  onChange={(e) => setForm((f) => ({ ...f, idleTimeoutSec: Number(e.target.value) || 30 }))}
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">预录缓冲 (秒)</Label>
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
                <Label className="text-xs">分组标签（逗号分隔）</Label>
                <Input
                  value={form.tags}
                  onChange={(e) => setForm((f) => ({ ...f, tags: e.target.value }))}
                  placeholder="产线A, 入口, 质检"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">描述</Label>
                <Input
                  value={form.description}
                  onChange={(e) => setForm((f) => ({ ...f, description: e.target.value }))}
                  placeholder="可选说明"
                />
              </div>
            </div>
          </div>

          <DialogFooter>
            <Button variant="outline" onClick={() => setEditOpen(false)}>
              取消
            </Button>
            <Button onClick={() => void handleSave()} disabled={saving}>
              {saving ? '保存中...' : editingStream ? '保存修改' : '创建视频流'}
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
                      {statusBadge(detailStream.status)}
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
                    {previewConnected ? '裸流 WS 已连接' : '预览未连接'}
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
                      alt="探测首帧"
                      className="max-h-[360px] w-full object-contain"
                    />
                  ) : (
                    <p className="text-xs text-zinc-400">
                      正在通过 StreamHub 拉取裸流预览帧...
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
                    <div className="text-muted-foreground">编码</div>
                    <div className="font-mono font-medium mt-0.5">
                      {probeResult?.info.codec || detailStream.codec || detailStream.probeInfo?.codec || '—'}
                    </div>
                  </div>
                  <div className="rounded-md border p-2.5">
                    <div className="text-muted-foreground">分辨率</div>
                    <div className="font-mono font-medium mt-0.5 tabular-nums">
                      {(probeResult?.info.width || detailStream.width || detailStream.probeInfo?.width || 0) > 0
                        ? `${probeResult?.info.width || detailStream.width || detailStream.probeInfo?.width}×${probeResult?.info.height || detailStream.height || detailStream.probeInfo?.height}`
                        : '—'}
                    </div>
                  </div>
                  <div className="rounded-md border p-2.5">
                    <div className="text-muted-foreground">帧率</div>
                    <div className="font-mono font-medium mt-0.5 tabular-nums">
                      {(probeResult?.info.fps || detailStream.fps || detailStream.probeInfo?.fps || 0).toFixed(1)} FPS
                    </div>
                  </div>
                  <div className="rounded-md border p-2.5">
                    <div className="text-muted-foreground">预录缓冲</div>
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
                    {probingId === detailStream.id ? '探测中...' : '重新探测'}
                  </Button>
                  <Button
                    variant="outline"
                    size="sm"
                    onClick={() => void handleToggle(detailStream)}
                  >
                    {detailStream.status === 'online' ? (
                      <>
                        <Square className="h-3.5 w-3.5 mr-1.5" />
                        停止拉流
                      </>
                    ) : (
                      <>
                        <Play className="h-3.5 w-3.5 mr-1.5" />
                        启动拉流
                      </>
                    )}
                  </Button>
                </div>

                {/* Quick Mount Pipeline + Policy */}
                <div className="rounded-lg border p-4 space-y-3 bg-muted/20">
                  <div className="text-sm font-medium">快速挂载流水线 + 生效策略</div>
                  <div className="grid grid-cols-1 sm:grid-cols-3 gap-3">
                    <div className="space-y-1">
                      <Label className="text-xs">部署名称</Label>
                      <Input
                        value={mountName}
                        onChange={(e) => setMountName(e.target.value)}
                        className="h-8 text-xs"
                        placeholder="任务实例名"
                      />
                    </div>
                    <div className="space-y-1">
                      <Label className="text-xs">算法流水线</Label>
                      <Select value={mountPipeId} onValueChange={setMountPipeId}>
                        <SelectTrigger className="h-8 text-xs">
                          <SelectValue placeholder="选择流水线" />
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
                      <Label className="text-xs">生效策略</Label>
                      <Select value={mountPolicyId} onValueChange={setMountPolicyId}>
                        <SelectTrigger className="h-8 text-xs">
                          <SelectValue placeholder="选择策略" />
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
                      {mounting ? '挂载中...' : '挂载并启动监控'}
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
