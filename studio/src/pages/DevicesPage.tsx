import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  ArrowDown,
  ArrowLeft,
  ArrowRight,
  ArrowUp,
  CheckCircle2,
  Clock,
  Copy,
  HardDrive,
  Link2,
  Lock,
  Move,
  Pencil,
  Plus,
  Power,
  Radar,
  RefreshCw,
  Search,
  Server,
  Square,
  Trash2,
  Wifi,
  WifiOff,
  ZoomIn,
  ZoomOut,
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
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import {
  batchAdoptDevices,
  controlDevicePtz,
  createDevice,
  createStreamFromChannel,
  deleteDevice,
  deviceMaintenance,
  fetchDevice,
  fetchDevices,
  fetchGb28181Info,
  fetchWorkers,
  scanDevices,
  syncDeviceChannels,
  updateDevice,
} from '@/lib/api'
import type {
  DeviceInfo,
  DiscoveredDevice,
  Gb28181Info,
  WorkerInfo,
} from '@/lib/types'

interface Props {
  onOpenStreamsForDevice?: (deviceId: string) => void
}

const DEVICE_PROTOCOLS = [
  'all',
  'hik_sadp',
  'onvif',
  'gb28181',
  'dh_dhip',
  'mdns',
  'v4l2',
  'rtsp_manual',
] as const

const PROTOCOL_META: Record<
  string,
  { label: string; defaultPort: number; defaultRtspPort: number; hint: string }
> = {
  hik_sadp: {
    label: '海康 SADP',
    defaultPort: 80,
    defaultRtspPort: 554,
    hint: 'UDP 37020 局域网发现 + ISAPI (HTTP Digest)',
  },
  onvif: {
    label: 'ONVIF',
    defaultPort: 80,
    defaultRtspPort: 554,
    hint: 'WS-Discovery 发现 + SOAP WS-UsernameToken',
  },
  gb28181: {
    label: 'GB28181',
    defaultPort: 5060,
    defaultRtspPort: 554,
    hint: '内置 C++20 SIP 服务 + RTP MPEG-PS 接收',
  },
  dh_dhip: {
    label: '大华 DHIP',
    defaultPort: 37777,
    defaultRtspPort: 554,
    hint: 'UDP 37810 局域网发现 + RTSP 拉流',
  },
  mdns: {
    label: 'mDNS',
    defaultPort: 554,
    defaultRtspPort: 554,
    hint: '发现 _rtsp._tcp.local / _onvif._tcp.local',
  },
  v4l2: {
    label: 'USB / V4L2',
    defaultPort: 0,
    defaultRtspPort: 0,
    hint: '本地 Linux /dev/video* 摄像头或采集卡',
  },
  rtsp_manual: {
    label: '手动 / RTSP',
    defaultPort: 80,
    defaultRtspPort: 554,
    hint: '手动录入地址与凭据并管理对应视频流',
  },
}

const SCAN_PROTO_OPTIONS = [
  { id: 'hik_sadp', label: '海康 SADP' },
  { id: 'onvif', label: 'ONVIF' },
  { id: 'dh_dhip', label: '大华 DHIP' },
  { id: 'mdns', label: 'mDNS' },
  { id: 'v4l2', label: 'USB/V4L2' },
  { id: 'cidr', label: 'CIDR 网段探测' },
]

function statusBadge(status: string, activated = true) {
  if (!activated) {
    return <Badge className="bg-amber-500 hover:bg-amber-500 text-white">未激活</Badge>
  }
  switch (status) {
    case 'online':
      return <Badge className="bg-emerald-600 hover:bg-emerald-600 text-white">在线</Badge>
    case 'offline':
      return <Badge variant="secondary">离线</Badge>
    case 'error':
      return <Badge variant="destructive">异常</Badge>
    case 'unactivated':
      return <Badge className="bg-amber-500 hover:bg-amber-500 text-white">未激活</Badge>
    default:
      return <Badge variant="outline">{status || '未知'}</Badge>
  }
}

function matchStatusBadge(matchStatus?: DiscoveredDevice['matchStatus']) {
  switch (matchStatus) {
    case 'adopted':
      return <Badge variant="secondary">已纳管</Badge>
    case 'ip_changed':
      return <Badge className="bg-sky-600 hover:bg-sky-600 text-white">IP 变更</Badge>
    case 'unactivated':
      return <Badge className="bg-amber-500 hover:bg-amber-500 text-white">未激活</Badge>
    case 'new':
    default:
      return <Badge className="bg-emerald-600 hover:bg-emerald-600 text-white">新设备</Badge>
  }
}

function formatTime(ms?: number) {
  if (!ms) return '—'
  try {
    return new Date(ms).toLocaleString('zh-CN', { hour12: false })
  } catch {
    return String(ms)
  }
}

function discoveredKey(d: DiscoveredDevice, idx: number) {
  return `${d.protocol}:${d.macAddress || d.serialNumber || d.endpointUuid || d.host}:${d.port}:${idx}`
}

interface DeviceFormState {
  name: string
  protocol: string
  host: string
  port: number
  rtspPort: number
  vendor: string
  model: string
  serialNumber: string
  macAddress: string
  gbDeviceId: string
  xaddr: string
  workerId: string
  username: string
  password: string
}

const EMPTY_DEVICE_FORM: DeviceFormState = {
  name: '',
  protocol: 'hik_sadp',
  host: '',
  port: 80,
  rtspPort: 554,
  vendor: '',
  model: '',
  serialNumber: '',
  macAddress: '',
  gbDeviceId: '',
  xaddr: '',
  workerId: '',
  username: '',
  password: '',
}

export function DevicesPage({ onOpenStreamsForDevice }: Props) {
  const [devices, setDevices] = useState<DeviceInfo[]>([])
  const [workers, setWorkers] = useState<WorkerInfo[]>([])
  const [loading, setLoading] = useState(true)
  const [protoFilter, setProtoFilter] = useState<string>('all')
  const [search, setSearch] = useState('')

  // Add / Edit Dialog
  const [editOpen, setEditOpen] = useState(false)
  const [editingDevice, setEditingDevice] = useState<DeviceInfo | null>(null)
  const [form, setForm] = useState<DeviceFormState>(EMPTY_DEVICE_FORM)
  const [saving, setSaving] = useState(false)

  // LAN Scan & GB28181 Dialog
  const [scanOpen, setScanOpen] = useState(false)
  const [scanTab, setScanTab] = useState<'lan' | 'gb28181'>('lan')
  const [scanWorkerId, setScanWorkerId] = useState<string>('')
  const [scanProtocols, setScanProtocols] = useState<string[]>([
    'hik_sadp',
    'onvif',
    'dh_dhip',
    'mdns',
    'v4l2',
  ])
  const [scanCidr, setScanCidr] = useState('')
  const [scanTimeoutMs, setScanTimeoutMs] = useState(2500)
  const [scanning, setScanning] = useState(false)
  const [discovered, setDiscovered] = useState<DiscoveredDevice[]>([])
  const [selectedKeys, setSelectedKeys] = useState<Record<string, boolean>>({})
  const [adoptUser, setAdoptUser] = useState('admin')
  const [adoptPassword, setAdoptPassword] = useState('')
  const [adoptCreateStream, setAdoptCreateStream] = useState(true)
  const [adopting, setAdopting] = useState(false)
  const [gbInfo, setGbInfo] = useState<Gb28181Info | null>(null)
  const [loadingGb, setLoadingGb] = useState(false)

  // Device Detail Dialog
  const [detailDevice, setDetailDevice] = useState<DeviceInfo | null>(null)
  const [detailTab, setDetailTab] = useState<'channels' | 'ptz' | 'maintenance'>('channels')
  const [loadingDetail, setLoadingDetail] = useState(false)
  const [syncingId, setSyncingId] = useState<string | null>(null)
  const [creatingStreamKey, setCreatingStreamKey] = useState<string | null>(null)
  const [ptzChannelId, setPtzChannelId] = useState<string>('')
  const [ptzSpeed, setPtzSpeed] = useState(4)
  const [ptzBusy, setPtzBusy] = useState(false)
  const [maintBusy, setMaintBusy] = useState<string | null>(null)
  const [maintOutput, setMaintOutput] = useState<{ ok: boolean; action: string; message: string } | null>(null)

  const load = useCallback(async () => {
    try {
      const [dList, wList] = await Promise.all([
        fetchDevices(),
        fetchWorkers().catch(() => [] as WorkerInfo[]),
      ])
      setDevices(dList)
      setWorkers(wList)
      if (!scanWorkerId && wList.length > 0) {
        setScanWorkerId(wList[0].id)
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载设备列表失败')
    } finally {
      setLoading(false)
    }
  }, [scanWorkerId])

  useEffect(() => {
    void load()
    const id = window.setInterval(() => void load(), 8000)
    return () => window.clearInterval(id)
  }, [load])

  const loadGbInfo = useCallback(async () => {
    setLoadingGb(true)
    try {
      const info = await fetchGb28181Info()
      setGbInfo(info)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载 GB28181 注册信息失败')
    } finally {
      setLoadingGb(false)
    }
  }, [])

  const openScanDialog = () => {
    setScanOpen(true)
    setScanTab('lan')
    void loadGbInfo()
  }

  const refreshDetail = useCallback(async (id: string) => {
    setLoadingDetail(true)
    try {
      const d = await fetchDevice(id)
      setDetailDevice(d)
      if (d.channels && d.channels.length > 0) {
        setPtzChannelId((prev) => prev || d.channels![0].id)
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '加载设备详情失败')
    } finally {
      setLoadingDetail(false)
    }
  }, [])

  const openDetail = (d: DeviceInfo) => {
    setDetailDevice(d)
    setDetailTab('channels')
    setPtzChannelId('')
    setMaintOutput(null)
    void refreshDetail(d.id)
  }

  const openCreate = () => {
    setEditingDevice(null)
    setForm({
      ...EMPTY_DEVICE_FORM,
      workerId: workers[0]?.id ?? '',
    })
    setEditOpen(true)
  }

  const openEdit = (d: DeviceInfo) => {
    setEditingDevice(d)
    setForm({
      name: d.name,
      protocol: d.protocol,
      host: d.host,
      port: d.port,
      rtspPort: d.rtspPort || 554,
      vendor: d.vendor || '',
      model: d.model || '',
      serialNumber: d.serialNumber || '',
      macAddress: d.macAddress || '',
      gbDeviceId: d.gbDeviceId || '',
      xaddr: d.xaddr || '',
      workerId: d.workerId || '',
      username: '',
      password: '',
    })
    setEditOpen(true)
  }

  const handleSave = async () => {
    if (!form.name.trim() || !form.host.trim()) {
      toast.error('请填写设备名称和主机地址')
      return
    }
    if (form.protocol === 'gb28181' && !form.gbDeviceId.trim()) {
      toast.error('GB28181 设备请填写 20 位国标设备编码')
      return
    }
    setSaving(true)
    try {
      const payload: Record<string, unknown> = {
        name: form.name.trim(),
        protocol: form.protocol,
        host: form.host.trim(),
        port: Number(form.port) || 0,
        rtspPort: Number(form.rtspPort) || 554,
        vendor: form.vendor.trim(),
        model: form.model.trim(),
        serialNumber: form.serialNumber.trim(),
        macAddress: form.macAddress.trim(),
        gbDeviceId: form.gbDeviceId.trim(),
        xaddr: form.xaddr.trim(),
      }
      if (form.workerId && form.workerId !== '__auto__') {
        payload.workerId = form.workerId
      }
      const auth: Record<string, string> = {}
      if (form.username.trim()) auth.username = form.username.trim()
      if (form.password) auth.password = form.password
      if (Object.keys(auth).length > 0) {
        payload.auth = auth
      }

      if (editingDevice) {
        const res = await updateDevice(editingDevice.id, payload)
        toast.success(
          res.syncedStreams && res.syncedStreams > 0
            ? `已更新设备 ${form.name}，并同步 ${res.syncedStreams} 条关联视频流`
            : `已更新设备 ${form.name}`,
        )
        if (detailDevice?.id === editingDevice.id) {
          void refreshDetail(editingDevice.id)
        }
      } else {
        await createDevice(payload)
        toast.success(`已纳管设备 ${form.name}`)
      }
      setEditOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '保存设备失败')
    } finally {
      setSaving(false)
    }
  }

  const handleDelete = async (d: DeviceInfo) => {
    if (!window.confirm(`确定删除设备「${d.name}」吗？（将解除关联视频流绑定，不会误删流记录）`)) {
      return
    }
    try {
      await deleteDevice(d.id, false)
      toast.success(`已删除设备 ${d.name}`)
      if (detailDevice?.id === d.id) setDetailDevice(null)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '删除设备失败')
    }
  }

  const handleToggleScanProtocol = (protoId: string) => {
    setScanProtocols((prev) =>
      prev.includes(protoId) ? prev.filter((p) => p !== protoId) : [...prev, protoId],
    )
  }

  const handleRunScan = async () => {
    if (scanProtocols.length === 0) {
      toast.error('请至少选择一个扫描协议')
      return
    }
    if (scanProtocols.includes('cidr') && !scanCidr.trim()) {
      toast.error('已勾选 CIDR 网段探测，请填写如 192.168.1.0/24')
      return
    }
    setScanning(true)
    try {
      const session = await scanDevices({
        workerId: scanWorkerId && scanWorkerId !== '__auto__' ? scanWorkerId : undefined,
        protocols: scanProtocols,
        cidr: scanProtocols.includes('cidr') ? scanCidr.trim() : undefined,
        timeoutMs: Number(scanTimeoutMs) || 2500,
      })
      setDiscovered(session.devices ?? [])
      const defaults: Record<string, boolean> = {}
      ;(session.devices ?? []).forEach((item, idx) => {
        if (item.matchStatus !== 'adopted') {
          defaults[discoveredKey(item, idx)] = true
        }
      })
      setSelectedKeys(defaults)
      toast.success(`扫描完成，发现 ${session.devices?.length ?? 0} 台设备`)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '局域网扫描失败')
    } finally {
      setScanning(false)
    }
  }

  const selectedDiscovered = useMemo(
    () => discovered.filter((item, idx) => selectedKeys[discoveredKey(item, idx)]),
    [discovered, selectedKeys],
  )

  const handleBatchAdopt = async () => {
    if (selectedDiscovered.length === 0) {
      toast.error('请先勾选要纳管的设备')
      return
    }
    setAdopting(true)
    try {
      const auth =
        adoptUser.trim() || adoptPassword
          ? { username: adoptUser.trim() || undefined, password: adoptPassword || undefined }
          : undefined
      const res = await batchAdoptDevices({
        devices: selectedDiscovered,
        auth,
        workerId: scanWorkerId && scanWorkerId !== '__auto__' ? scanWorkerId : undefined,
        createMainStream: adoptCreateStream,
      })
      toast.success(`成功纳管 ${res.count} 台设备`)
      setScanOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '批量纳管失败')
    } finally {
      setAdopting(false)
    }
  }

  const handleAdoptGbDevice = async (reg: Gb28181Info['registeredDevices'][number]) => {
    try {
      await createDevice({
        name: `GB28181-${reg.gbDeviceId.slice(-6)}`,
        protocol: 'gb28181',
        host: reg.remoteIp,
        port: reg.remotePort,
        gbDeviceId: reg.gbDeviceId,
        workerId: workers[0]?.id || undefined,
      })
      toast.success(`已纳管国标设备 ${reg.gbDeviceId}`)
      await Promise.all([load(), loadGbInfo()])
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '纳管国标设备失败')
    }
  }

  const handleSyncChannels = async (d: DeviceInfo) => {
    setSyncingId(d.id)
    try {
      const res = await syncDeviceChannels(d.id)
      if (res.ok) {
        toast.success(`已同步 ${res.channels?.length ?? 0} 个通道`)
      } else {
        toast.error(res.error || '同步通道失败')
      }
      await load()
      if (detailDevice?.id === d.id) {
        await refreshDetail(d.id)
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '同步通道失败')
    } finally {
      setSyncingId(null)
    }
  }

  const handleCreateStream = async (
    deviceId: string,
    channelId: string,
    profile: 'main' | 'sub',
  ) => {
    const key = `${channelId}:${profile}`
    setCreatingStreamKey(key)
    try {
      const stream = await createStreamFromChannel(deviceId, channelId, profile)
      toast.success(`已生成${profile === 'main' ? '主码流' : '子码流'}: ${stream.name}`)
      await Promise.all([refreshDetail(deviceId), load()])
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '生成视频流失败')
    } finally {
      setCreatingStreamKey(null)
    }
  }

  const handlePtz = async (
    action: 'up' | 'down' | 'left' | 'right' | 'zoom_in' | 'zoom_out' | 'stop' | 'preset_goto',
    presetId?: number,
  ) => {
    if (!detailDevice) return
    setPtzBusy(true)
    try {
      const ch = detailDevice.channels?.find((c) => c.id === ptzChannelId)
      const res = await controlDevicePtz(detailDevice.id, {
        action,
        speed: ptzSpeed,
        presetId,
        channelExternalId: ch?.externalId,
        channelNo: ch?.channelNo,
      })
      if (res.ok) {
        toast.success(res.message || `已发送 PTZ 指令: ${action}`)
      } else {
        toast.error(res.message || 'PTZ 指令执行失败')
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : 'PTZ 控制失败')
    } finally {
      setPtzBusy(false)
    }
  }

  const handleMaintenance = async (action: 'sync_time' | 'reboot' | 'test_connection') => {
    if (!detailDevice) return
    if (action === 'reboot' && !window.confirm(`确定重启设备「${detailDevice.name}」吗？`)) {
      return
    }
    setMaintBusy(action)
    setMaintOutput(null)
    try {
      const res = await deviceMaintenance(detailDevice.id, action)
      setMaintOutput({ ok: res.ok, action, message: res.message })
      if (res.ok) {
        toast.success(res.message || '运维操作成功')
      } else {
        toast.error(res.message || '运维操作失败')
      }
      await refreshDetail(detailDevice.id)
    } catch (err) {
      const msg = err instanceof Error ? err.message : '运维操作失败'
      setMaintOutput({ ok: false, action, message: msg })
      toast.error(msg)
    } finally {
      setMaintBusy(null)
    }
  }

  const copyText = (label: string, val: string) => {
    if (!navigator.clipboard) {
      toast.info(`${label}: ${val}`)
      return
    }
    navigator.clipboard
      .writeText(val)
      .then(() => toast.success(`已复制${label}`))
      .catch(() => toast.info(`${label}: ${val}`))
  }

  const filtered = useMemo(() => {
    const q = search.trim().toLowerCase()
    return devices.filter((d) => {
      if (protoFilter !== 'all' && d.protocol !== protoFilter) return false
      if (!q) return true
      return (
        d.name.toLowerCase().includes(q) ||
        d.id.toLowerCase().includes(q) ||
        d.host.toLowerCase().includes(q) ||
        (d.macAddress ?? '').toLowerCase().includes(q) ||
        (d.serialNumber ?? '').toLowerCase().includes(q) ||
        (d.gbDeviceId ?? '').toLowerCase().includes(q) ||
        (d.vendor ?? '').toLowerCase().includes(q) ||
        (d.model ?? '').toLowerCase().includes(q)
      )
    })
  }, [devices, protoFilter, search])

  const kpis = useMemo(() => {
    const total = devices.length
    const online = devices.filter((d) => d.status === 'online' && d.activated).length
    const fault = devices.filter(
      (d) => d.status === 'offline' || d.status === 'error' || !d.activated,
    ).length
    const mappedStreams = devices.reduce((sum, d) => sum + (d.streamCount || 0), 0)
    return [
      { label: '设备总数', value: total, icon: HardDrive, hint: '已纳管多协议前端设备' },
      { label: '在线设备', value: online, icon: Wifi, hint: '心跳正常或探测可达' },
      { label: '离线或异常', value: fault, icon: WifiOff, hint: '含未激活与离线联动告警' },
      { label: '已映射视频流数', value: mappedStreams, icon: Link2, hint: 'Device → Channel → Stream' },
    ]
  }, [devices])

  const currentMeta = PROTOCOL_META[form.protocol] ?? PROTOCOL_META.rtsp_manual

  return (
    <div className="space-y-6">
      {/* Header */}
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">设备管理</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            局域网自动发现（海康 SADP / ONVIF / GB28181 / 大华 DHIP / mDNS / V4L2）、通道映射与 PTZ 运维
          </p>
        </div>
        <div className="flex flex-wrap gap-2">
          <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            刷新
          </Button>
          <Button variant="secondary" size="sm" onClick={openScanDialog}>
            <Radar className="h-3.5 w-3.5 mr-1.5" />
            扫描局域网设备
          </Button>
          <Button size="sm" onClick={openCreate}>
            <Plus className="h-3.5 w-3.5 mr-1.5" />
            手动添加设备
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

      {/* Filter Bar */}
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-wrap gap-1.5">
          {DEVICE_PROTOCOLS.map((p) => {
            const active = protoFilter === p
            const label = p === 'all' ? '全部协议' : (PROTOCOL_META[p]?.label ?? p)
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
        <div className="relative w-64">
          <Search className="h-3.5 w-3.5 absolute left-2.5 top-1/2 -translate-y-1/2 text-muted-foreground" />
          <Input
            value={search}
            onChange={(e) => setSearch(e.target.value)}
            placeholder="搜索名称、IP、MAC、SN 或国标 ID"
            className="h-8 pl-8 text-xs"
          />
        </div>
      </div>

      {/* Devices Table */}
      <Card>
        <CardContent className="p-0">
          <Table>
            <TableHeader>
              <TableRow>
                <TableHead>设备名称 / 型号</TableHead>
                <TableHead>协议</TableHead>
                <TableHead>网络地址 / 指纹</TableHead>
                <TableHead>状态</TableHead>
                <TableHead>通道 / 关联流</TableHead>
                <TableHead>所属 Worker</TableHead>
                <TableHead className="text-right">操作</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {filtered.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={7} className="text-center text-muted-foreground py-10">
                    暂无匹配的设备，点击「扫描局域网设备」或「手动添加设备」纳管前端摄像机 / NVR。
                  </TableCell>
                </TableRow>
              ) : (
                filtered.map((d) => (
                  <TableRow key={d.id}>
                    <TableCell>
                      <div className="flex items-center gap-1.5">
                        <span className="font-medium text-sm">{d.name}</span>
                        {d.hasAuth && (
                          <span title="凭据已通过 AES-256-GCM 加密存储">
                            <Lock className="h-3 w-3 text-amber-500 shrink-0" />
                          </span>
                        )}
                      </div>
                      <div className="text-[11px] text-muted-foreground flex flex-wrap items-center gap-1.5 mt-0.5">
                        <span className="font-mono">{d.id}</span>
                        {(d.vendor || d.model) && (
                          <span>· {[d.vendor, d.model].filter(Boolean).join(' ')}</span>
                        )}
                      </div>
                    </TableCell>
                    <TableCell>
                      <Badge variant="secondary" className="font-mono text-[11px]">
                        {PROTOCOL_META[d.protocol]?.label ?? d.protocol}
                      </Badge>
                    </TableCell>
                    <TableCell className="text-xs font-mono">
                      <div>
                        {d.host}
                        {d.port > 0 ? `:${d.port}` : ''}
                      </div>
                      <div className="text-[11px] text-muted-foreground truncate max-w-[210px]">
                        {d.gbDeviceId
                          ? `GB: ${d.gbDeviceId}`
                          : d.macAddress
                            ? `MAC: ${d.macAddress}`
                            : d.serialNumber
                              ? `SN: ${d.serialNumber}`
                              : '—'}
                      </div>
                    </TableCell>
                    <TableCell>{statusBadge(d.status, d.activated)}</TableCell>
                    <TableCell className="text-xs tabular-nums">
                      <button
                        type="button"
                        onClick={() => onOpenStreamsForDevice?.(d.id)}
                        className="inline-flex items-center gap-1 rounded-md border px-2 py-0.5 hover:bg-accent transition-colors"
                        title="点击跳转至该设备关联的视频流列表"
                      >
                        <Link2 className="h-3 w-3 text-muted-foreground" />
                        <span>{d.channelCount} 通道</span>
                        <span className="text-muted-foreground">/</span>
                        <span className="font-medium">{d.streamCount} 流</span>
                      </button>
                    </TableCell>
                    <TableCell className="text-xs font-mono text-muted-foreground">
                      {d.workerId || 'auto'}
                    </TableCell>
                    <TableCell className="text-right">
                      <div className="flex items-center justify-end gap-1">
                        <Button
                          variant="secondary"
                          size="sm"
                          className="h-7 px-2 text-xs"
                          onClick={() => openDetail(d)}
                        >
                          详情
                        </Button>
                        <Button
                          variant="outline"
                          size="sm"
                          className="h-7 px-2 text-xs"
                          disabled={syncingId === d.id}
                          onClick={() => void handleSyncChannels(d)}
                        >
                          <RefreshCw
                            className={`h-3 w-3 mr-1 ${syncingId === d.id ? 'animate-spin' : ''}`}
                          />
                          同步
                        </Button>
                        <Button
                          variant="ghost"
                          size="icon"
                          className="h-7 w-7"
                          title="编辑"
                          onClick={() => openEdit(d)}
                        >
                          <Pencil className="h-3 w-3" />
                        </Button>
                        <Button
                          variant="ghost"
                          size="icon"
                          className="h-7 w-7 text-destructive"
                          title="删除"
                          onClick={() => void handleDelete(d)}
                        >
                          <Trash2 className="h-3 w-3" />
                        </Button>
                      </div>
                    </TableCell>
                  </TableRow>
                ))
              )}
            </TableBody>
          </Table>
        </CardContent>
      </Card>

      {/* 2-Tab LAN Scan & GB28181 Registration Dialog */}
      <Dialog open={scanOpen} onOpenChange={setScanOpen}>
        <DialogContent className="max-w-4xl max-h-[90vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle className="flex items-center gap-2">
              <Radar className="h-4 w-4" />
              发现与纳管前端设备
            </DialogTitle>
            <DialogDescription>
              支持 Worker 侧多协议局域网广播扫描与控制面内置 GB/T 28181 SIP 国标注册接入
            </DialogDescription>
          </DialogHeader>

          <Tabs value={scanTab} onValueChange={(v) => setScanTab(v === 'gb28181' ? 'gb28181' : 'lan')}>
            <TabsList className="grid w-full grid-cols-2">
              <TabsTrigger value="lan">多协议局域网扫描</TabsTrigger>
              <TabsTrigger value="gb28181">GB28181 国标注册</TabsTrigger>
            </TabsList>

            {/* Tab 1: Multi-protocol LAN Scan */}
            <TabsContent value="lan" className="space-y-4 mt-3">
              <div className="rounded-lg border p-3.5 space-y-3 bg-muted/20">
                <div className="flex flex-wrap items-center justify-between gap-2">
                  <Label className="text-xs font-medium">扫描协议</Label>
                  <div className="flex items-center gap-2">
                    <span className="text-[11px] text-muted-foreground">执行节点</span>
                    <Select value={scanWorkerId || '__auto__'} onValueChange={setScanWorkerId}>
                      <SelectTrigger className="h-7 w-40 text-xs">
                        <SelectValue placeholder="自动选择" />
                      </SelectTrigger>
                      <SelectContent>
                        <SelectItem value="__auto__">自动选择 Worker</SelectItem>
                        {workers.map((w) => (
                          <SelectItem key={w.id} value={w.id}>
                            {w.id}
                          </SelectItem>
                        ))}
                      </SelectContent>
                    </Select>
                  </div>
                </div>

                <div className="flex flex-wrap gap-1.5">
                  {SCAN_PROTO_OPTIONS.map((opt) => {
                    const active = scanProtocols.includes(opt.id)
                    return (
                      <Button
                        key={opt.id}
                        type="button"
                        size="sm"
                        variant={active ? 'default' : 'outline'}
                        className="h-7 text-xs px-2.5"
                        onClick={() => handleToggleScanProtocol(opt.id)}
                      >
                        {opt.label}
                      </Button>
                    )
                  })}
                </div>

                <div className="grid grid-cols-1 sm:grid-cols-3 gap-3 items-end">
                  <div className="space-y-1">
                    <Label className="text-xs">CIDR / 网段（可选，最多 /24）</Label>
                    <Input
                      value={scanCidr}
                      onChange={(e) => setScanCidr(e.target.value)}
                      placeholder="192.168.1.0/24"
                      className="h-8 text-xs font-mono"
                    />
                  </div>
                  <div className="space-y-1">
                    <Label className="text-xs">超时时间 (ms)</Label>
                    <Input
                      type="number"
                      min={500}
                      max={10000}
                      value={scanTimeoutMs}
                      onChange={(e) => setScanTimeoutMs(Number(e.target.value) || 2500)}
                      className="h-8 text-xs font-mono"
                    />
                  </div>
                  <Button size="sm" className="h-8" disabled={scanning} onClick={() => void handleRunScan()}>
                    <Radar className={`h-3.5 w-3.5 mr-1.5 ${scanning ? 'animate-spin' : ''}`} />
                    {scanning ? '扫描中...' : '开始扫描'}
                  </Button>
                </div>
              </div>

              {/* Discovered Results */}
              <div className="rounded-lg border">
                <div className="flex items-center justify-between px-3 py-2 border-b bg-muted/30 text-xs">
                  <span className="font-medium">发现结果（{discovered.length}）</span>
                  <span className="text-muted-foreground">已勾选 {selectedDiscovered.length} 台</span>
                </div>
                <div className="max-h-60 overflow-y-auto divide-y">
                  {discovered.length === 0 ? (
                    <div className="py-8 text-center text-xs text-muted-foreground">
                      {scanning ? '正在发送 SADP / WS-Discovery / DHIP / mDNS 探测报文...' : '点击「开始扫描」发现局域网摄像机或本地 V4L2 设备。'}
                    </div>
                  ) : (
                    discovered.map((item, idx) => {
                      const key = discoveredKey(item, idx)
                      const checked = !!selectedKeys[key]
                      return (
                        <div key={key} className="flex items-center justify-between gap-3 px-3 py-2.5 text-xs">
                          <div className="flex items-center gap-3 min-w-0">
                            <Switch
                              checked={checked}
                              onCheckedChange={(v) => setSelectedKeys((prev) => ({ ...prev, [key]: v }))}
                            />
                            <div className="min-w-0">
                              <div className="flex flex-wrap items-center gap-1.5">
                                <Badge variant="outline" className="text-[10px] font-mono">
                                  {PROTOCOL_META[item.protocol]?.label ?? item.protocol}
                                </Badge>
                                {matchStatusBadge(item.matchStatus)}
                                <span className="font-mono font-medium">
                                  {item.host}
                                  {item.port > 0 ? `:${item.port}` : ''}
                                </span>
                                {(item.vendor || item.model) && (
                                  <span className="text-muted-foreground truncate">
                                    {[item.vendor, item.model].filter(Boolean).join(' ')}
                                  </span>
                                )}
                              </div>
                              <div className="text-[11px] text-muted-foreground font-mono mt-0.5 truncate">
                                {item.macAddress ? `MAC ${item.macAddress}` : ''}
                                {item.serialNumber ? ` · SN ${item.serialNumber}` : ''}
                                {item.channelCount ? ` · ${item.channelCount} 通道` : ''}
                                {item.matchStatus === 'ip_changed' && item.previousHost
                                  ? ` · 原 IP: ${item.previousHost}`
                                  : ''}
                              </div>
                            </div>
                          </div>
                        </div>
                      )
                    })
                  )}
                </div>
              </div>

              {/* Batch Adopt Controls */}
              <div className="rounded-lg border p-3 bg-muted/20 flex flex-wrap items-end justify-between gap-3">
                <div className="flex flex-wrap items-end gap-3">
                  <div className="space-y-1">
                    <Label className="text-xs">默认用户名</Label>
                    <Input
                      value={adoptUser}
                      onChange={(e) => setAdoptUser(e.target.value)}
                      placeholder="admin"
                      className="h-8 w-32 text-xs"
                    />
                  </div>
                  <div className="space-y-1">
                    <Label className="text-xs">默认密码</Label>
                    <Input
                      type="password"
                      value={adoptPassword}
                      onChange={(e) => setAdoptPassword(e.target.value)}
                      placeholder="加密保存"
                      className="h-8 w-36 text-xs"
                    />
                  </div>
                  <div className="flex items-center gap-2 pb-1">
                    <Switch
                      id="adopt-main-stream"
                      checked={adoptCreateStream}
                      onCheckedChange={setAdoptCreateStream}
                    />
                    <Label htmlFor="adopt-main-stream" className="text-xs cursor-pointer">
                      自动创建主码流
                    </Label>
                  </div>
                </div>
                <Button
                  size="sm"
                  disabled={adopting || selectedDiscovered.length === 0}
                  onClick={() => void handleBatchAdopt()}
                >
                  <CheckCircle2 className="h-3.5 w-3.5 mr-1.5" />
                  {adopting ? '纳管中...' : `批量纳管 (${selectedDiscovered.length})`}
                </Button>
              </div>
            </TabsContent>

            {/* Tab 2: GB28181 SIP Registration */}
            <TabsContent value="gb28181" className="space-y-4 mt-3">
              <div className="rounded-lg border p-4 space-y-3 bg-muted/20">
                <div className="flex items-center justify-between">
                  <div className="flex items-center gap-2 text-sm font-medium">
                    <Server className="h-4 w-4" />
                    内置 GB/T 28181 SIP 信令服务信息
                  </div>
                  <div className="flex items-center gap-2">
                    <Badge
                      variant={gbInfo?.enabled ? 'default' : 'secondary'}
                      className={gbInfo?.enabled ? 'bg-emerald-600 text-white' : ''}
                    >
                      {gbInfo?.enabled ? '运行中' : '未启用'}
                    </Badge>
                    <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => void loadGbInfo()} disabled={loadingGb}>
                      <RefreshCw className={`h-3 w-3 mr-1 ${loadingGb ? 'animate-spin' : ''}`} />
                      刷新
                    </Button>
                  </div>
                </div>

                <div className="grid grid-cols-1 sm:grid-cols-3 gap-3 text-xs">
                  <div className="rounded-md border bg-background p-2.5">
                    <div className="text-muted-foreground flex items-center justify-between">
                      <span>SIP 国标 ID</span>
                      {gbInfo?.sipId && (
                        <button type="button" onClick={() => copyText('SIP ID', gbInfo.sipId)} className="hover:text-foreground">
                          <Copy className="h-3 w-3" />
                        </button>
                      )}
                    </div>
                    <div className="font-mono font-medium mt-1 break-all">{gbInfo?.sipId || '—'}</div>
                  </div>
                  <div className="rounded-md border bg-background p-2.5">
                    <div className="text-muted-foreground flex items-center justify-between">
                      <span>SIP 域 (Realm)</span>
                      {gbInfo?.realm && (
                        <button type="button" onClick={() => copyText('Realm', gbInfo.realm)} className="hover:text-foreground">
                          <Copy className="h-3 w-3" />
                        </button>
                      )}
                    </div>
                    <div className="font-mono font-medium mt-1 break-all">{gbInfo?.realm || '—'}</div>
                  </div>
                  <div className="rounded-md border bg-background p-2.5">
                    <div className="text-muted-foreground flex items-center justify-between">
                      <span>监听地址 (UDP)</span>
                      {gbInfo && (
                        <button
                          type="button"
                          onClick={() => copyText('SIP 地址', `${gbInfo.host}:${gbInfo.port}`)}
                          className="hover:text-foreground"
                        >
                          <Copy className="h-3 w-3" />
                        </button>
                      )}
                    </div>
                    <div className="font-mono font-medium mt-1">
                      {gbInfo ? `${gbInfo.host}:${gbInfo.port}` : '—'}
                    </div>
                  </div>
                </div>
                <p className="text-[11px] text-muted-foreground">
                  在海康/大华/宇视摄像机或 NVR 的「平台接入 → GB/T 28181」中填入上方 SIP ID、域和监听地址:端口即可自动注册并上报 Catalog。
                  {gbInfo?.autoAdopt ? '（当前已开启自动纳管）' : '（当前为手动确认纳管）'}
                </p>
              </div>

              <div className="rounded-lg border">
                <div className="px-3 py-2 border-b bg-muted/30 text-xs font-medium">
                  已注册国标设备（{gbInfo?.registeredDevices?.length ?? 0}）
                </div>
                <div className="max-h-64 overflow-y-auto">
                  <Table>
                    <TableHeader>
                      <TableRow>
                        <TableHead>国标设备 ID</TableHead>
                        <TableHead>来源地址</TableHead>
                        <TableHead>状态</TableHead>
                        <TableHead>通道数</TableHead>
                        <TableHead>最后心跳</TableHead>
                        <TableHead className="text-right">操作</TableHead>
                      </TableRow>
                    </TableHeader>
                    <TableBody>
                      {!gbInfo?.registeredDevices?.length ? (
                        <TableRow>
                          <TableCell colSpan={6} className="text-center text-xs text-muted-foreground py-8">
                            暂无国标设备注册，请配置前端 IPC/NVR 向上述 SIP 服务发起 REGISTER。
                          </TableCell>
                        </TableRow>
                      ) : (
                        gbInfo.registeredDevices.map((r) => (
                          <TableRow key={r.gbDeviceId}>
                            <TableCell className="font-mono text-xs">{r.gbDeviceId}</TableCell>
                            <TableCell className="font-mono text-xs">
                              {r.remoteIp}:{r.remotePort}
                            </TableCell>
                            <TableCell>{statusBadge(r.status)}</TableCell>
                            <TableCell className="text-xs tabular-nums">{r.channelCount}</TableCell>
                            <TableCell className="text-xs text-muted-foreground tabular-nums">
                              {formatTime(r.lastKeepaliveMs || r.lastRegisterMs)}
                            </TableCell>
                            <TableCell className="text-right">
                              {r.adopted ? (
                                <Badge variant="secondary">已纳管</Badge>
                              ) : (
                                <Button
                                  size="sm"
                                  className="h-7 text-xs"
                                  onClick={() => void handleAdoptGbDevice(r)}
                                >
                                  纳管设备
                                </Button>
                              )}
                            </TableCell>
                          </TableRow>
                        ))
                      )}
                    </TableBody>
                  </Table>
                </div>
              </div>
            </TabsContent>
          </Tabs>
        </DialogContent>
      </Dialog>

      {/* Add / Edit Device Dialog */}
      <Dialog open={editOpen} onOpenChange={setEditOpen}>
        <DialogContent className="max-w-xl max-h-[90vh] overflow-y-auto">
          <DialogHeader>
            <DialogTitle>{editingDevice ? '编辑设备' : '手动添加设备'}</DialogTitle>
            <DialogDescription>
              设备凭据使用 <code className="font-mono">AES-256-GCM</code> 静态加密存储，接口绝不回显明文密码
            </DialogDescription>
          </DialogHeader>

          <div className="space-y-4 py-1">
            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">设备名称 *</Label>
                <Input
                  value={form.name}
                  onChange={(e) => setForm((f) => ({ ...f, name: e.target.value }))}
                  placeholder="例如：测试海康NVR"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">接入协议</Label>
                <Select
                  value={form.protocol}
                  onValueChange={(v) => {
                    const meta = PROTOCOL_META[v] ?? PROTOCOL_META.rtsp_manual
                    setForm((f) => ({
                      ...f,
                      protocol: v,
                      port: editingDevice ? f.port : meta.defaultPort,
                      rtspPort: editingDevice ? f.rtspPort : meta.defaultRtspPort,
                    }))
                  }}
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

            <p className="text-[11px] text-muted-foreground -mt-2">{currentMeta.hint}</p>

            <div className="grid grid-cols-3 gap-3">
              <div className="space-y-1.5 col-span-1">
                <Label className="text-xs">主机 IP / 路径 *</Label>
                <Input
                  value={form.host}
                  onChange={(e) => setForm((f) => ({ ...f, host: e.target.value }))}
                  placeholder={form.protocol === 'v4l2' ? '/dev/video0' : '192.168.1.200'}
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">控制端口</Label>
                <Input
                  type="number"
                  value={form.port}
                  onChange={(e) => setForm((f) => ({ ...f, port: Number(e.target.value) || 0 }))}
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">RTSP 端口</Label>
                <Input
                  type="number"
                  value={form.rtspPort}
                  onChange={(e) => setForm((f) => ({ ...f, rtspPort: Number(e.target.value) || 554 }))}
                  className="font-mono text-xs"
                />
              </div>
            </div>

            {form.protocol === 'gb28181' && (
              <div className="space-y-1.5 rounded-md border p-3 bg-muted/20">
                <Label className="text-xs">GB28181 国标设备编码 (20 位) *</Label>
                <Input
                  value={form.gbDeviceId}
                  onChange={(e) => setForm((f) => ({ ...f, gbDeviceId: e.target.value }))}
                  placeholder="34020000001320000001"
                  className="font-mono text-xs"
                />
              </div>
            )}

            <div className="grid grid-cols-2 gap-3 rounded-md border p-3 bg-muted/30">
              <div className="space-y-1.5">
                <Label className="text-xs">设备用户名（可选）</Label>
                <Input
                  value={form.username}
                  onChange={(e) => setForm((f) => ({ ...f, username: e.target.value }))}
                  placeholder={editingDevice?.hasAuth ? '留空保持不变' : 'admin'}
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">设备密码（可选）</Label>
                <Input
                  type="password"
                  value={form.password}
                  onChange={(e) => setForm((f) => ({ ...f, password: e.target.value }))}
                  placeholder={editingDevice?.hasAuth ? '留空保持不变' : '••••••'}
                />
              </div>
            </div>

            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">厂商（可选）</Label>
                <Input
                  value={form.vendor}
                  onChange={(e) => setForm((f) => ({ ...f, vendor: e.target.value }))}
                  placeholder="Hikvision / Dahua"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">型号（可选）</Label>
                <Input
                  value={form.model}
                  onChange={(e) => setForm((f) => ({ ...f, model: e.target.value }))}
                  placeholder="DS-2CD3T46WDV3"
                />
              </div>
            </div>

            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">序列号（可选）</Label>
                <Input
                  value={form.serialNumber}
                  onChange={(e) => setForm((f) => ({ ...f, serialNumber: e.target.value }))}
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">MAC 地址（可选）</Label>
                <Input
                  value={form.macAddress}
                  onChange={(e) => setForm((f) => ({ ...f, macAddress: e.target.value }))}
                  placeholder="AA:BB:CC:DD:EE:FF"
                  className="font-mono text-xs"
                />
              </div>
            </div>

            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">ONVIF XAddr（可选）</Label>
                <Input
                  value={form.xaddr}
                  onChange={(e) => setForm((f) => ({ ...f, xaddr: e.target.value }))}
                  placeholder="http://192.168.1.200/onvif/device_service"
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">关联 Worker</Label>
                <Select
                  value={form.workerId || '__auto__'}
                  onValueChange={(v) => setForm((f) => ({ ...f, workerId: v === '__auto__' ? '' : v }))}
                >
                  <SelectTrigger>
                    <SelectValue placeholder="自动分配" />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectItem value="__auto__">自动分配</SelectItem>
                    {workers.map((w) => (
                      <SelectItem key={w.id} value={w.id}>
                        {w.id}
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
            </div>
          </div>

          <DialogFooter>
            <Button variant="outline" onClick={() => setEditOpen(false)}>
              取消
            </Button>
            <Button onClick={() => void handleSave()} disabled={saving}>
              {saving ? '保存中...' : editingDevice ? '保存修改' : '纳管设备'}
            </Button>
          </DialogFooter>
        </DialogContent>
      </Dialog>

      {/* 3-Tab Device Detail Dialog */}
      <Dialog open={!!detailDevice} onOpenChange={(open) => !open && setDetailDevice(null)}>
        <DialogContent className="max-w-3xl max-h-[90vh] overflow-y-auto">
          {detailDevice && (
            <>
              <DialogHeader>
                <div className="flex flex-wrap items-center justify-between gap-2 pr-6">
                  <div>
                    <DialogTitle className="flex items-center gap-2">
                      {detailDevice.name}
                      {statusBadge(detailDevice.status, detailDevice.activated)}
                      <Badge variant="outline" className="font-mono text-[11px]">
                        {PROTOCOL_META[detailDevice.protocol]?.label ?? detailDevice.protocol}
                      </Badge>
                    </DialogTitle>
                    <DialogDescription className="font-mono text-xs mt-1">
                      {detailDevice.id} · {detailDevice.host}
                      {detailDevice.port > 0 ? `:${detailDevice.port}` : ''}
                      {detailDevice.macAddress ? ` · ${detailDevice.macAddress}` : ''}
                    </DialogDescription>
                  </div>
                  <Button
                    variant="outline"
                    size="sm"
                    disabled={syncingId === detailDevice.id || loadingDetail}
                    onClick={() => void handleSyncChannels(detailDevice)}
                  >
                    <RefreshCw
                      className={`h-3.5 w-3.5 mr-1.5 ${syncingId === detailDevice.id ? 'animate-spin' : ''}`}
                    />
                    同步通道
                  </Button>
                </div>
              </DialogHeader>

              <Tabs
                value={detailTab}
                onValueChange={(v) => setDetailTab(v as 'channels' | 'ptz' | 'maintenance')}
              >
                <TabsList className="grid w-full grid-cols-3">
                  <TabsTrigger value="channels">通道与视频流</TabsTrigger>
                  <TabsTrigger value="ptz">云台 PTZ</TabsTrigger>
                  <TabsTrigger value="maintenance">基础信息与运维</TabsTrigger>
                </TabsList>

                {/* Tab 1: Channels & Linked Streams */}
                <TabsContent value="channels" className="space-y-3 mt-3">
                  <div className="flex items-center justify-between text-xs text-muted-foreground">
                    <span>共 {detailDevice.channels?.length ?? 0} 个通道</span>
                    <Button
                      variant="ghost"
                      size="sm"
                      className="h-7 text-xs"
                      onClick={() => {
                        const id = detailDevice.id
                        setDetailDevice(null)
                        onOpenStreamsForDevice?.(id)
                      }}
                    >
                      <Link2 className="h-3 w-3 mr-1" />
                      在视频流管理中查看全部关联流
                    </Button>
                  </div>

                  <div className="rounded-lg border overflow-x-auto">
                    <Table>
                      <TableHeader>
                        <TableRow>
                          <TableHead>通道</TableHead>
                          <TableHead>外部 ID</TableHead>
                          <TableHead>状态</TableHead>
                          <TableHead>已关联视频流</TableHead>
                          <TableHead className="text-right">快捷生成</TableHead>
                        </TableRow>
                      </TableHeader>
                      <TableBody>
                        {!detailDevice.channels?.length ? (
                          <TableRow>
                            <TableCell colSpan={5} className="text-center text-xs text-muted-foreground py-8">
                              暂无通道记录，点击右上角「同步通道」从设备拉取。
                            </TableCell>
                          </TableRow>
                        ) : (
                          detailDevice.channels.map((ch) => (
                            <TableRow key={ch.id}>
                              <TableCell>
                                <div className="text-sm font-medium flex items-center gap-1.5">
                                  <span>{ch.name || `通道 ${ch.channelNo}`}</span>
                                  {ch.ptzSupported && (
                                    <Badge variant="outline" className="text-[10px] px-1 py-0">
                                      PTZ
                                    </Badge>
                                  )}
                                </div>
                                <div className="text-[11px] font-mono text-muted-foreground">
                                  #{ch.channelNo} · {ch.id}
                                </div>
                              </TableCell>
                              <TableCell className="text-xs font-mono text-muted-foreground">
                                {ch.externalId || '—'}
                              </TableCell>
                              <TableCell>{statusBadge(ch.status)}</TableCell>
                              <TableCell>
                                <div className="flex flex-wrap gap-1">
                                  {ch.streams && ch.streams.length > 0 ? (
                                    ch.streams.map((st) => (
                                      <Badge key={st.id} variant="secondary" className="text-[10px] font-mono">
                                        {st.streamProfile || 'main'}: {st.id}
                                      </Badge>
                                    ))
                                  ) : (
                                    <span className="text-xs text-muted-foreground">未生成</span>
                                  )}
                                </div>
                              </TableCell>
                              <TableCell className="text-right">
                                <div className="flex items-center justify-end gap-1">
                                  <Button
                                    variant="outline"
                                    size="sm"
                                    className="h-7 text-xs px-2"
                                    disabled={creatingStreamKey === `${ch.id}:main`}
                                    onClick={() => void handleCreateStream(detailDevice.id, ch.id, 'main')}
                                  >
                                    生成主码流
                                  </Button>
                                  <Button
                                    variant="secondary"
                                    size="sm"
                                    className="h-7 text-xs px-2"
                                    disabled={creatingStreamKey === `${ch.id}:sub`}
                                    onClick={() => void handleCreateStream(detailDevice.id, ch.id, 'sub')}
                                  >
                                    生成子码流
                                  </Button>
                                </div>
                              </TableCell>
                            </TableRow>
                          ))
                        )}
                      </TableBody>
                    </Table>
                  </div>
                </TabsContent>

                {/* Tab 2: PTZ Control */}
                <TabsContent value="ptz" className="space-y-4 mt-3">
                  <div className="flex flex-wrap items-center justify-between gap-3 rounded-lg border p-3 bg-muted/20">
                    <div className="flex items-center gap-2">
                      <Label className="text-xs">控制通道</Label>
                      <Select value={ptzChannelId} onValueChange={setPtzChannelId}>
                        <SelectTrigger className="h-8 w-52 text-xs">
                          <SelectValue placeholder="默认通道" />
                        </SelectTrigger>
                        <SelectContent>
                          {(detailDevice.channels ?? []).map((ch) => (
                            <SelectItem key={ch.id} value={ch.id}>
                              #{ch.channelNo} {ch.name}
                              {ch.ptzSupported ? ' (PTZ)' : ''}
                            </SelectItem>
                          ))}
                        </SelectContent>
                      </Select>
                    </div>
                    <div className="flex items-center gap-2">
                      <Label className="text-xs">速度</Label>
                      <Select value={String(ptzSpeed)} onValueChange={(v) => setPtzSpeed(Number(v) || 4)}>
                        <SelectTrigger className="h-8 w-24 text-xs font-mono">
                          <SelectValue />
                        </SelectTrigger>
                        <SelectContent>
                          {[1, 2, 3, 4, 5, 6, 7, 8].map((n) => (
                            <SelectItem key={n} value={String(n)}>
                              {n} / 8
                            </SelectItem>
                          ))}
                        </SelectContent>
                      </Select>
                    </div>
                  </div>

                  <div className="grid grid-cols-1 sm:grid-cols-2 gap-4">
                    <div className="rounded-lg border p-4 flex flex-col items-center gap-2">
                      <div className="text-xs font-medium text-muted-foreground flex items-center gap-1.5 mb-1">
                        <Move className="h-3.5 w-3.5" />
                        方向控制
                      </div>
                      <div className="grid grid-cols-3 gap-2">
                        <div />
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('up')} title="上">
                          <ArrowUp className="h-4 w-4" />
                        </Button>
                        <div />
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('left')} title="左">
                          <ArrowLeft className="h-4 w-4" />
                        </Button>
                        <Button variant="secondary" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('stop')} title="停止">
                          <Square className="h-3.5 w-3.5" />
                        </Button>
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('right')} title="右">
                          <ArrowRight className="h-4 w-4" />
                        </Button>
                        <div />
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('down')} title="下">
                          <ArrowDown className="h-4 w-4" />
                        </Button>
                        <div />
                      </div>
                    </div>

                    <div className="rounded-lg border p-4 space-y-4">
                      <div>
                        <div className="text-xs font-medium text-muted-foreground mb-2">变焦控制</div>
                        <div className="flex gap-2">
                          <Button variant="outline" size="sm" className="flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_in')}>
                            <ZoomIn className="h-3.5 w-3.5 mr-1.5" />
                            放大 +
                          </Button>
                          <Button variant="outline" size="sm" className="flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_out')}>
                            <ZoomOut className="h-3.5 w-3.5 mr-1.5" />
                            缩小 -
                          </Button>
                        </div>
                      </div>
                      <div>
                        <div className="text-xs font-medium text-muted-foreground mb-2">预置位调用</div>
                        <div className="grid grid-cols-2 gap-2">
                          {[1, 2, 3, 4].map((p) => (
                            <Button
                              key={p}
                              variant="secondary"
                              size="sm"
                              disabled={ptzBusy}
                              onClick={() => void handlePtz('preset_goto', p)}
                            >
                              预置位 {p}
                            </Button>
                          ))}
                        </div>
                      </div>
                    </div>
                  </div>
                </TabsContent>

                {/* Tab 3: Info & Maintenance */}
                <TabsContent value="maintenance" className="space-y-4 mt-3">
                  <div className="grid grid-cols-2 sm:grid-cols-3 gap-2.5 text-xs">
                    {[
                      { label: '厂商', value: detailDevice.vendor || '—' },
                      { label: '型号', value: detailDevice.model || '—' },
                      { label: '固件版本', value: detailDevice.firmwareVersion || '—' },
                      { label: '序列号', value: detailDevice.serialNumber || '—' },
                      { label: 'MAC 地址', value: detailDevice.macAddress || '—' },
                      { label: 'GB28181 ID', value: detailDevice.gbDeviceId || '—' },
                      { label: '激活状态', value: detailDevice.activated ? '已激活' : '未激活' },
                      { label: '凭据状态', value: detailDevice.hasAuth ? 'AES-256-GCM 已加密' : '未配置' },
                      { label: '最后在线', value: formatTime(detailDevice.lastSeenMs) },
                    ].map((item) => (
                      <div key={item.label} className="rounded-md border p-2.5">
                        <div className="text-muted-foreground">{item.label}</div>
                        <div className="font-mono font-medium mt-0.5 break-all">{item.value}</div>
                      </div>
                    ))}
                  </div>

                  {detailDevice.xaddr && (
                    <div className="rounded-md border p-2.5 text-xs">
                      <div className="text-muted-foreground">ONVIF XAddr</div>
                      <div className="font-mono mt-0.5 break-all">{detailDevice.xaddr}</div>
                    </div>
                  )}

                  {detailDevice.lastError && (
                    <div className="rounded-md border border-destructive/40 bg-destructive/10 p-2.5 text-xs text-destructive">
                      最近错误：{detailDevice.lastError}
                    </div>
                  )}

                  <div className="rounded-lg border p-4 space-y-3 bg-muted/20">
                    <div className="text-sm font-medium">设备运维操作</div>
                    <div className="flex flex-wrap gap-2">
                      <Button
                        variant="outline"
                        size="sm"
                        disabled={maintBusy !== null}
                        onClick={() => void handleMaintenance('test_connection')}
                      >
                        <Wifi className="h-3.5 w-3.5 mr-1.5" />
                        {maintBusy === 'test_connection' ? '测试中...' : '测试连接'}
                      </Button>
                      <Button
                        variant="outline"
                        size="sm"
                        disabled={maintBusy !== null}
                        onClick={() => void handleMaintenance('sync_time')}
                      >
                        <Clock className="h-3.5 w-3.5 mr-1.5" />
                        {maintBusy === 'sync_time' ? '校时中...' : '校时同步'}
                      </Button>
                      <Button
                        variant="destructive"
                        size="sm"
                        disabled={maintBusy !== null}
                        onClick={() => void handleMaintenance('reboot')}
                      >
                        <Power className="h-3.5 w-3.5 mr-1.5" />
                        {maintBusy === 'reboot' ? '下发中...' : '重启设备'}
                      </Button>
                    </div>
                    {maintOutput && (
                      <div
                        className={`rounded-md border px-3 py-2 text-xs font-mono ${
                          maintOutput.ok
                            ? 'border-emerald-600/30 bg-emerald-600/10 text-emerald-700 dark:text-emerald-400'
                            : 'border-destructive/40 bg-destructive/10 text-destructive'
                        }`}
                      >
                        [{maintOutput.action}] {maintOutput.message}
                      </div>
                    )}
                  </div>
                </TabsContent>
              </Tabs>
            </>
          )}
        </DialogContent>
      </Dialog>
    </div>
  )
}
