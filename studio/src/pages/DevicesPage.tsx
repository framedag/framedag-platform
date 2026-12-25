// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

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
import { EmptyState } from '@/components/EmptyState'
import { PageHeader } from '@/components/PageHeader'
import { StatCard } from '@/components/StatCard'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent } from '@/components/ui/card'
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
import { useI18n } from '@/i18n/I18nContext'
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
    label: 'Hikvision SADP',
    defaultPort: 80,
    defaultRtspPort: 554,
    hint: 'UDP 37020 LAN discovery + ISAPI (HTTP Digest)',
  },
  onvif: {
    label: 'ONVIF',
    defaultPort: 80,
    defaultRtspPort: 554,
    hint: 'WS-Discovery + SOAP WS-UsernameToken',
  },
  gb28181: {
    label: 'GB28181',
    defaultPort: 5060,
    defaultRtspPort: 554,
    hint: 'Built-in C++20 SIP service + RTP MPEG-PS receive',
  },
  dh_dhip: {
    label: 'Dahua DHIP',
    defaultPort: 37777,
    defaultRtspPort: 554,
    hint: 'UDP 37810 LAN discovery + RTSP pull',
  },
  mdns: {
    label: 'mDNS',
    defaultPort: 554,
    defaultRtspPort: 554,
    hint: 'Discovers _rtsp._tcp.local / _onvif._tcp.local',
  },
  v4l2: {
    label: 'USB / V4L2',
    defaultPort: 0,
    defaultRtspPort: 0,
    hint: 'Local Linux /dev/video* camera or capture card',
  },
  rtsp_manual: {
    label: 'Manual / RTSP',
    defaultPort: 80,
    defaultRtspPort: 554,
    hint: 'Manually enter address and credentials to manage the related stream',
  },
}

const SCAN_PROTO_OPTIONS = [
  { id: 'hik_sadp', label: 'Hikvision SADP' },
  { id: 'onvif', label: 'ONVIF' },
  { id: 'dh_dhip', label: 'Dahua DHIP' },
  { id: 'mdns', label: 'mDNS' },
  { id: 'v4l2', label: 'USB/V4L2' },
  { id: 'cidr', label: 'CIDR Subnet Scan' },
]

function statusBadge(status: string, translate: (key: string) => string, activated = true) {
  if (!activated) {
    return <Badge variant="warning">{translate('Unactivated')}</Badge>
  }
  switch (status) {
    case 'online':
      return <Badge variant="success">{translate('Online')}</Badge>
    case 'offline':
      return <Badge variant="secondary">{translate('Offline')}</Badge>
    case 'error':
      return <Badge variant="destructive">{translate('Error')}</Badge>
    case 'unactivated':
      return <Badge variant="warning">{translate('Unactivated')}</Badge>
    default:
      return <Badge variant="outline">{status || translate('Unknown')}</Badge>
  }
}

function matchStatusBadge(
  matchStatus: DiscoveredDevice['matchStatus'] | undefined,
  translate: (key: string) => string,
) {
  switch (matchStatus) {
    case 'adopted':
      return <Badge variant="secondary">{translate('Managed')}</Badge>
    case 'ip_changed':
      return <Badge variant="info">{translate('IP Changed')}</Badge>
    case 'unactivated':
      return <Badge variant="warning">{translate('Unactivated')}</Badge>
    case 'new':
    default:
      return <Badge variant="success">{translate('New Device')}</Badge>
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
  const { t, formatDateTime } = useI18n()
  const formatTime = (ms?: number) => {
    if (!ms) return '—'
    try {
      return formatDateTime(ms, { hour12: false })
    } catch {
      return String(ms)
    }
  }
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
      toast.error(err instanceof Error ? err.message : t('Failed to load devices'))
    } finally {
      setLoading(false)
    }
  }, [scanWorkerId, t])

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
      toast.error(err instanceof Error ? err.message : t('Failed to load GB28181 registration info'))
    } finally {
      setLoadingGb(false)
    }
  }, [t])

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
      toast.error(err instanceof Error ? err.message : t('Failed to load device details'))
    } finally {
      setLoadingDetail(false)
    }
  }, [t])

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
      toast.error(t('Please enter a device name and host address'))
      return
    }
    if (form.protocol === 'gb28181' && !form.gbDeviceId.trim()) {
      toast.error(t('GB28181 devices require a 20-digit national device code'))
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
            ? t('Updated device {name} and synced {count} related streams', { name: form.name, count: res.syncedStreams })
            : t('Updated device {name}', { name: form.name }),
        )
        if (detailDevice?.id === editingDevice.id) {
          void refreshDetail(editingDevice.id)
        }
      } else {
        await createDevice(payload)
        toast.success(t('Adopted device {name}', { name: form.name }))
      }
      setEditOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to save device'))
    } finally {
      setSaving(false)
    }
  }

  const handleDelete = async (d: DeviceInfo) => {
    if (!window.confirm(t('Delete device "{name}"? Related stream bindings will be removed, but stream records will not be deleted.', { name: d.name }))) {
      return
    }
    try {
      await deleteDevice(d.id, false)
      toast.success(t('Deleted device {name}', { name: d.name }))
      if (detailDevice?.id === d.id) setDetailDevice(null)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to delete device'))
    }
  }

  const handleToggleScanProtocol = (protoId: string) => {
    setScanProtocols((prev) =>
      prev.includes(protoId) ? prev.filter((p) => p !== protoId) : [...prev, protoId],
    )
  }

  const handleRunScan = async () => {
    if (scanProtocols.length === 0) {
      toast.error(t('Select at least one scan protocol'))
      return
    }
    if (scanProtocols.includes('cidr') && !scanCidr.trim()) {
      toast.error(t('CIDR scan is selected; enter a subnet such as 192.168.1.0/24'))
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
      toast.success(t('Scan complete, {count} devices discovered', { count: session.devices?.length ?? 0 }))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('LAN scan failed'))
    } finally {
      setScanning(false)
    }
  }

  const selectedDiscovered = useMemo(
    () => discovered.filter((item, idx) => selectedKeys[discoveredKey(item, idx)]),
    [discovered, selectedKeys],
  )

  const allDiscoveredSelected =
    discovered.length > 0 &&
    discovered.every((item, idx) => selectedKeys[discoveredKey(item, idx)])

  const handleSelectAllDiscovered = () => {
    const next: Record<string, boolean> = {}
    discovered.forEach((item, idx) => {
      next[discoveredKey(item, idx)] = true
    })
    setSelectedKeys(next)
  }

  const handleDeselectAllDiscovered = () => {
    const next: Record<string, boolean> = {}
    discovered.forEach((item, idx) => {
      next[discoveredKey(item, idx)] = false
    })
    setSelectedKeys(next)
  }

  const handleInvertDiscoveredSelection = () => {
    setSelectedKeys((prev) => {
      const next: Record<string, boolean> = {}
      discovered.forEach((item, idx) => {
        const key = discoveredKey(item, idx)
        next[key] = !prev[key]
      })
      return next
    })
  }

  const handleBatchAdopt = async () => {
    if (selectedDiscovered.length === 0) {
      toast.error(t('Select devices to adopt first'))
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
      toast.success(t('Adopted {count} devices', { count: res.count }))
      setScanOpen(false)
      await load()
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Batch adopt failed'))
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
      toast.success(t('Adopted GB28181 device {id}', { id: reg.gbDeviceId }))
      await Promise.all([load(), loadGbInfo()])
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to adopt GB28181 device'))
    }
  }

  const handleSyncChannels = async (d: DeviceInfo) => {
    setSyncingId(d.id)
    try {
      const res = await syncDeviceChannels(d.id)
      if (res.ok) {
        toast.success(t('Synced {count} channels', { count: res.channels?.length ?? 0 }))
      } else {
        toast.error(res.error || t('Failed to sync channels'))
      }
      await load()
      if (detailDevice?.id === d.id) {
        await refreshDetail(d.id)
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to sync channels'))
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
      toast.success(t('Generated {profile} stream: {name}', { profile: profile === 'main' ? t('main stream') : t('sub stream'), name: stream.name }))
      await Promise.all([refreshDetail(deviceId), load()])
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Failed to generate stream'))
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
        toast.success(res.message || t('PTZ command sent: {action}', { action }))
      } else {
        toast.error(res.message || t('PTZ command failed'))
      }
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('PTZ control failed'))
    } finally {
      setPtzBusy(false)
    }
  }

  const handleMaintenance = async (action: 'sync_time' | 'reboot' | 'test_connection') => {
    if (!detailDevice) return
    if (action === 'reboot' && !window.confirm(t('Reboot device "{name}"?', { name: detailDevice.name }))) {
      return
    }
    setMaintBusy(action)
    setMaintOutput(null)
    try {
      const res = await deviceMaintenance(detailDevice.id, action)
      setMaintOutput({ ok: res.ok, action, message: res.message })
      if (res.ok) {
        toast.success(res.message || t('Maintenance operation succeeded'))
      } else {
        toast.error(res.message || t('Maintenance operation failed'))
      }
      await refreshDetail(detailDevice.id)
    } catch (err) {
      const msg = err instanceof Error ? err.message : t('Maintenance operation failed')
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
      .then(() => toast.success(t('Copied {label}', { label })))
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
      { label: t('Total Devices'), value: total, icon: HardDrive, tone: 'default' as const, hint: t('Managed multi-protocol frontend devices') },
      { label: t('Online Devices'), value: online, icon: Wifi, tone: 'green' as const, hint: t('Healthy heartbeat or reachable by probe') },
      { label: t('Offline or Error'), value: fault, icon: WifiOff, tone: 'orange' as const, hint: t('Includes unactivated and offline alert linkage') },
      { label: t('Mapped Streams'), value: mappedStreams, icon: Link2, tone: 'brand' as const, hint: 'Device → Channel → Stream' },
    ]
  }, [devices, t])

  const currentMeta = PROTOCOL_META[form.protocol] ?? PROTOCOL_META.rtsp_manual

  return (
    <div className="space-y-6">
      {/* Header */}
      <PageHeader
        title={t('Device Management')}
        description={t('Automatic LAN discovery (Hikvision SADP / ONVIF / GB28181 / Dahua DHIP / mDNS / V4L2), channel mapping and PTZ maintenance')}
        actions={
          <>
            <Button variant="outline" size="sm" onClick={() => void load()} disabled={loading}>
              <RefreshCw className={`size-3.5 ${loading ? 'animate-spin' : ''}`} />
              {t('Refresh')}
            </Button>
            <Button variant="secondary" size="sm" onClick={openScanDialog}>
              <Radar className="size-3.5" />
              {t('Scan LAN Devices')}
            </Button>
            <Button size="sm" onClick={openCreate}>
              <Plus className="size-3.5" />
              {t('Add Device Manually')}
            </Button>
          </>
        }
      />

      {/* KPI Strip */}
      <div className="grid grid-cols-1 gap-3 sm:grid-cols-2 lg:grid-cols-4">
        {kpis.map((k) => {
          const Icon = k.icon
          return (
            <StatCard
              key={k.label}
              label={k.label}
              value={k.value}
              hint={k.hint}
              tone={k.tone}
              icon={<Icon />}
            />
          )
        })}
      </div>

      {/* Filter Bar */}
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div className="flex flex-wrap gap-1.5">
          {DEVICE_PROTOCOLS.map((p) => {
            const active = protoFilter === p
            const label = p === 'all' ? t('All Protocols') : t(PROTOCOL_META[p]?.label ?? p)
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
            placeholder={t('Search name, IP, MAC, SN or GB ID')}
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
                <TableHead>{t('Device Name / Model')}</TableHead>
                <TableHead>{t('Protocol')}</TableHead>
                <TableHead>{t('Network Address / Fingerprint')}</TableHead>
                <TableHead>{t('Status')}</TableHead>
                <TableHead>{t('Channels / Streams')}</TableHead>
                <TableHead>{t('Assigned Worker')}</TableHead>
                <TableHead className="text-right">{t('Actions')}</TableHead>
              </TableRow>
            </TableHeader>
            <TableBody>
              {filtered.length === 0 ? (
                <TableRow>
                  <TableCell colSpan={7} className="py-4">
                    <EmptyState
                      compact
                      icon={<HardDrive />}
                      title={t('No matching devices. Click Scan LAN Devices or Add Device Manually to manage frontend cameras / NVRs.')}
                    />
                  </TableCell>
                </TableRow>
              ) : (
                filtered.map((d) => (
                  <TableRow key={d.id}>
                    <TableCell>
                      <div className="flex items-center gap-1.5">
                        <span className="font-medium text-sm">{d.name}</span>
                        {d.hasAuth && (
                          <span title={t('Credentials are encrypted at rest with AES-256-GCM')}>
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
                        {t(PROTOCOL_META[d.protocol]?.label ?? d.protocol)}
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
                    <TableCell>{statusBadge(d.status, t, d.activated)}</TableCell>
                    <TableCell className="text-xs tabular-nums">
                      <button
                        type="button"
                        onClick={() => onOpenStreamsForDevice?.(d.id)}
                        className="inline-flex items-center gap-1 rounded-md border px-2 py-0.5 hover:bg-accent transition-colors"
                        title={t('Open the stream list for this device')}
                      >
                        <Link2 className="h-3 w-3 text-muted-foreground" />
                        <span>{d.channelCount} {t('channels')}</span>
                        <span className="text-muted-foreground">/</span>
                        <span className="font-medium">{d.streamCount} {t('streams')}</span>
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
                          {t('Details')}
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
                          {t('Sync')}
                        </Button>
                        <Button
                          variant="ghost"
                          size="icon"
                          className="h-7 w-7"
                          title={t('Edit')}
                          onClick={() => openEdit(d)}
                        >
                          <Pencil className="h-3 w-3" />
                        </Button>
                        <Button
                          variant="ghost"
                          size="icon"
                          className="h-7 w-7 text-destructive"
                          title={t('Delete')}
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
              {t('Discover & Adopt Frontend Devices')}
            </DialogTitle>
            <DialogDescription>
              {t('Supports multi-protocol LAN broadcast scanning on Workers and the built-in GB/T 28181 SIP registration service in the control plane')}
            </DialogDescription>
          </DialogHeader>

          <Tabs
            value={scanTab}
            onValueChange={(v) => setScanTab(v === 'gb28181' ? 'gb28181' : 'lan')}
            className="min-w-0"
          >
            <TabsList className="grid w-full grid-cols-2">
              <TabsTrigger value="lan" className="min-w-0 text-center leading-tight whitespace-normal">
                {t('Multi-Protocol LAN Scan')}
              </TabsTrigger>
              <TabsTrigger value="gb28181" className="min-w-0 text-center leading-tight whitespace-normal">
                {t('GB28181 National Registration')}
              </TabsTrigger>
            </TabsList>

            {/* Tab 1: Multi-protocol LAN Scan */}
            <TabsContent value="lan" className="min-w-0 space-y-4">
              <div className="min-w-0 space-y-3 rounded-control bg-inset p-3.5 shadow-hairline">
                <div className="flex flex-wrap items-center justify-between gap-2">
                  <Label className="text-xs font-medium">{t('Scan Protocols')}</Label>
                  <div className="flex min-w-0 items-center gap-2">
                    <span className="shrink-0 text-[11px] whitespace-nowrap text-muted-foreground">
                      {t('Executor Node')}
                    </span>
                    <Select value={scanWorkerId || '__auto__'} onValueChange={setScanWorkerId}>
                      <SelectTrigger className="h-7 w-40 max-w-[52vw] text-xs">
                        <SelectValue placeholder={t('Auto Select')} />
                      </SelectTrigger>
                      <SelectContent>
                        <SelectItem value="__auto__">{t('Auto Select Worker')}</SelectItem>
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
                        {t(opt.label)}
                      </Button>
                    )
                  })}
                </div>

                <div className="grid grid-cols-1 sm:grid-cols-3 gap-3 items-end">
                  <div className="space-y-1">
                    <Label className="text-xs">{t('CIDR / Subnet (optional, up to /24)')}</Label>
                    <Input
                      value={scanCidr}
                      onChange={(e) => setScanCidr(e.target.value)}
                      placeholder="192.168.1.0/24"
                      className="h-8 text-xs font-mono"
                    />
                  </div>
                  <div className="space-y-1">
                    <Label className="text-xs">{t('Timeout (ms)')}</Label>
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
                    {scanning ? t('Scanning...') : t('Start Scan')}
                  </Button>
                </div>
              </div>

              {/* Discovered Results */}
              <div className="min-w-0 overflow-hidden rounded-control bg-surface shadow-hairline">
                <div className="flex min-w-0 flex-wrap items-center justify-between gap-2 border-b border-line bg-inset px-3 py-2 text-xs">
                  <div className="flex min-w-0 flex-wrap items-center gap-x-2 gap-y-0.5">
                    <span className="font-medium">{t('Discovered ({count})', { count: discovered.length })}</span>
                    <span className="text-muted-foreground">{t('{count} selected', { count: selectedDiscovered.length })}</span>
                  </div>
                  {discovered.length > 0 && (
                    <div
                      className="flex min-w-0 flex-wrap items-center gap-0.5"
                      role="group"
                      aria-label={t('Selection Actions')}
                    >
                      <Button
                        type="button"
                        variant="ghost"
                        size="sm"
                        className="h-6 px-2 text-[11px]"
                        disabled={allDiscoveredSelected}
                        onClick={handleSelectAllDiscovered}
                      >
                        {t('Select All')}
                      </Button>
                      <Button
                        type="button"
                        variant="ghost"
                        size="sm"
                        className="h-6 px-2 text-[11px]"
                        disabled={selectedDiscovered.length === 0}
                        onClick={handleDeselectAllDiscovered}
                      >
                        {t('Deselect All')}
                      </Button>
                      <Button
                        type="button"
                        variant="ghost"
                        size="sm"
                        className="h-6 px-2 text-[11px]"
                        onClick={handleInvertDiscoveredSelection}
                      >
                        {t('Invert Selection')}
                      </Button>
                    </div>
                  )}
                </div>
                <div className="max-h-60 divide-y divide-line overflow-y-auto">
                  {discovered.length === 0 ? (
                    <div className="py-8 text-center text-xs text-muted-foreground">
                      {scanning ? t('Sending SADP / WS-Discovery / DHIP / mDNS probe packets...') : t('Click Start Scan to discover LAN cameras or local V4L2 devices.')}
                    </div>
                  ) : (
                    discovered.map((item, idx) => {
                      const key = discoveredKey(item, idx)
                      const checked = !!selectedKeys[key]
                      return (
                        <div key={key} className="flex min-w-0 items-center justify-between gap-3 px-3 py-2.5 text-xs">
                          <div className="flex min-w-0 flex-1 items-center gap-3">
                            <Switch
                              checked={checked}
                              onCheckedChange={(v) => setSelectedKeys((prev) => ({ ...prev, [key]: v }))}
                            />
                            <div className="min-w-0 flex-1">
                              <div className="flex min-w-0 flex-wrap items-center gap-1.5">
                                <Badge variant="outline" className="text-[10px] font-mono">
                                  {t(PROTOCOL_META[item.protocol]?.label ?? item.protocol)}
                                </Badge>
                                {matchStatusBadge(item.matchStatus, t)}
                                <span className="font-mono font-medium">
                                  {item.host}
                                  {item.port > 0 ? `:${item.port}` : ''}
                                </span>
                                {(item.vendor || item.model) && (
                                  <span className="min-w-0 max-w-full truncate text-muted-foreground">
                                    {[item.vendor, item.model].filter(Boolean).join(' ')}
                                  </span>
                                )}
                              </div>
                              <div
                                className="mt-0.5 min-w-0 truncate font-mono text-[11px] text-muted-foreground"
                                title={[
                                  item.macAddress ? `MAC ${item.macAddress}` : '',
                                  item.serialNumber ? `SN ${item.serialNumber}` : '',
                                  item.channelCount ? `${item.channelCount} ${t('channels')}` : '',
                                ]
                                  .filter(Boolean)
                                  .join(' · ')}
                              >
                                {item.macAddress ? `MAC ${item.macAddress}` : ''}
                                {item.serialNumber ? ` · SN ${item.serialNumber}` : ''}
                                {item.channelCount ? ` · ${item.channelCount} ${t('channels')}` : ''}
                                {item.matchStatus === 'ip_changed' && item.previousHost
                                  ? ` · ${t('Previous IP')}: ${item.previousHost}`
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
              <div className="flex min-w-0 flex-wrap items-end justify-between gap-3 rounded-control bg-inset p-3 shadow-hairline">
                <div className="flex min-w-0 flex-wrap items-end gap-3">
                  <div className="space-y-1">
                    <Label className="text-xs">{t('Default Username')}</Label>
                    <Input
                      value={adoptUser}
                      onChange={(e) => setAdoptUser(e.target.value)}
                      placeholder="admin"
                      className="h-8 w-32 text-xs"
                    />
                  </div>
                  <div className="space-y-1">
                    <Label className="text-xs">{t('Default Password')}</Label>
                    <Input
                      type="password"
                      value={adoptPassword}
                      onChange={(e) => setAdoptPassword(e.target.value)}
                      placeholder={t('Stored encrypted')}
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
                      {t('Auto-create Main Stream')}
                    </Label>
                  </div>
                </div>
                <Button
                  size="sm"
                  disabled={adopting || selectedDiscovered.length === 0}
                  onClick={() => void handleBatchAdopt()}
                >
                  <CheckCircle2 className="h-3.5 w-3.5 mr-1.5" />
                  {adopting ? t('Adopting...') : t('Batch Adopt ({count})', { count: selectedDiscovered.length })}
                </Button>
              </div>
            </TabsContent>

            {/* Tab 2: GB28181 SIP Registration */}
            <TabsContent value="gb28181" className="min-w-0 space-y-4">
              <div className="min-w-0 space-y-3 rounded-control bg-inset p-4 shadow-hairline">
                <div className="flex items-center justify-between">
                  <div className="flex items-center gap-2 text-sm font-medium">
                    <Server className="h-4 w-4" />
                    {t('Built-in GB/T 28181 SIP Signaling Service')}
                  </div>
                  <div className="flex items-center gap-2">
                    <Badge variant={gbInfo?.enabled ? 'success' : 'secondary'}>
                      {gbInfo?.enabled ? t('Running') : t('Disabled')}
                    </Badge>
                    <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => void loadGbInfo()} disabled={loadingGb}>
                      <RefreshCw className={`h-3 w-3 mr-1 ${loadingGb ? 'animate-spin' : ''}`} />
                      {t('Refresh')}
                    </Button>
                  </div>
                </div>

                <div className="grid grid-cols-1 sm:grid-cols-3 gap-3 text-xs">
                  <div className="rounded-md border bg-background p-2.5">
                    <div className="text-muted-foreground flex items-center justify-between">
                      <span>{t('SIP National ID')}</span>
                      {gbInfo?.sipId && (
                        <button type="button" onClick={() => copyText(t('SIP ID'), gbInfo.sipId)} className="hover:text-foreground">
                          <Copy className="h-3 w-3" />
                        </button>
                      )}
                    </div>
                    <div className="font-mono font-medium mt-1 break-all">{gbInfo?.sipId || '—'}</div>
                  </div>
                  <div className="rounded-md border bg-background p-2.5">
                    <div className="text-muted-foreground flex items-center justify-between">
                      <span>{t('SIP Domain (Realm)')}</span>
                      {gbInfo?.realm && (
                        <button type="button" onClick={() => copyText(t('Realm'), gbInfo.realm)} className="hover:text-foreground">
                          <Copy className="h-3 w-3" />
                        </button>
                      )}
                    </div>
                    <div className="font-mono font-medium mt-1 break-all">{gbInfo?.realm || '—'}</div>
                  </div>
                  <div className="rounded-md border bg-background p-2.5">
                    <div className="text-muted-foreground flex items-center justify-between">
                      <span>{t('Listen Address (UDP)')}</span>
                      {gbInfo && (
                        <button
                          type="button"
                          onClick={() => copyText(t('SIP Address'), `${gbInfo.host}:${gbInfo.port}`)}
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
                  {t('Enter the SIP ID, domain and listen address:port above in the camera or NVR under Platform Access → GB/T 28181 to register automatically and report Catalog.')}
                  {gbInfo?.autoAdopt ? t('(auto-adopt is enabled)') : t('(manual adoption is required)')}
                </p>
              </div>

              <div className="rounded-lg border">
                <div className="px-3 py-2 border-b bg-muted/30 text-xs font-medium">
                  {t('Registered GB28181 Devices ({count})', { count: gbInfo?.registeredDevices?.length ?? 0 })}
                </div>
                <div className="max-h-64 overflow-y-auto">
                  <Table>
                    <TableHeader>
                      <TableRow>
                        <TableHead>{t('GB Device ID')}</TableHead>
                        <TableHead>{t('Source Address')}</TableHead>
                        <TableHead>{t('Status')}</TableHead>
                        <TableHead>{t('Channels')}</TableHead>
                        <TableHead>{t('Last Heartbeat')}</TableHead>
                        <TableHead className="text-right">{t('Actions')}</TableHead>
                      </TableRow>
                    </TableHeader>
                    <TableBody>
                      {!gbInfo?.registeredDevices?.length ? (
                        <TableRow>
                          <TableCell colSpan={6} className="text-center text-xs text-muted-foreground py-8">
                            {t('No GB28181 devices registered. Configure frontend IPC/NVR to send REGISTER to the SIP service above.')}
                          </TableCell>
                        </TableRow>
                      ) : (
                        gbInfo.registeredDevices.map((r) => (
                          <TableRow key={r.gbDeviceId}>
                            <TableCell className="font-mono text-xs">{r.gbDeviceId}</TableCell>
                            <TableCell className="font-mono text-xs">
                              {r.remoteIp}:{r.remotePort}
                            </TableCell>
                            <TableCell>{statusBadge(r.status, t)}</TableCell>
                            <TableCell className="text-xs tabular-nums">{r.channelCount}</TableCell>
                            <TableCell className="text-xs text-muted-foreground tabular-nums">
                              {formatTime(r.lastKeepaliveMs || r.lastRegisterMs)}
                            </TableCell>
                            <TableCell className="text-right">
                              {r.adopted ? (
                                <Badge variant="secondary">{t('Managed')}</Badge>
                              ) : (
                                <Button
                                  size="sm"
                                  className="h-7 text-xs"
                                  onClick={() => void handleAdoptGbDevice(r)}
                                >
                                  {t('Adopt Device')}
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
            <DialogTitle>{editingDevice ? t('Edit Device') : t('Add Device Manually')}</DialogTitle>
            <DialogDescription>
              {t('Device credentials are encrypted at rest with')} <code className="font-mono">AES-256-GCM</code> {t('and plaintext passwords are never returned by the API')}
            </DialogDescription>
          </DialogHeader>

          <div className="space-y-4 py-1">
            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Device Name *')}</Label>
                <Input
                  value={form.name}
                  onChange={(e) => setForm((f) => ({ ...f, name: e.target.value }))}
                  placeholder={t('e.g. Test Hikvision NVR')}
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Ingest Protocol')}</Label>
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
                        {t(m.label)} ({k})
                      </SelectItem>
                    ))}
                  </SelectContent>
                </Select>
              </div>
            </div>

            <p className="text-[11px] text-muted-foreground -mt-2">{t(currentMeta.hint)}</p>

            <div className="grid grid-cols-3 gap-3">
              <div className="space-y-1.5 col-span-1">
                <Label className="text-xs">{t('Host IP / Path *')}</Label>
                <Input
                  value={form.host}
                  onChange={(e) => setForm((f) => ({ ...f, host: e.target.value }))}
                  placeholder={form.protocol === 'v4l2' ? '/dev/video0' : '192.168.1.200'}
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Control Port')}</Label>
                <Input
                  type="number"
                  value={form.port}
                  onChange={(e) => setForm((f) => ({ ...f, port: Number(e.target.value) || 0 }))}
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('RTSP Port')}</Label>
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
                <Label className="text-xs">{t('GB28181 National Device Code (20 digits) *')}</Label>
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
                <Label className="text-xs">{t('Device Username (optional)')}</Label>
                <Input
                  value={form.username}
                  onChange={(e) => setForm((f) => ({ ...f, username: e.target.value }))}
                  placeholder={editingDevice?.hasAuth ? t('Leave blank to keep unchanged') : 'admin'}
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Device Password (optional)')}</Label>
                <Input
                  type="password"
                  value={form.password}
                  onChange={(e) => setForm((f) => ({ ...f, password: e.target.value }))}
                  placeholder={editingDevice?.hasAuth ? t('Leave blank to keep unchanged') : '••••••'}
                />
              </div>
            </div>

            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Vendor (optional)')}</Label>
                <Input
                  value={form.vendor}
                  onChange={(e) => setForm((f) => ({ ...f, vendor: e.target.value }))}
                  placeholder="Hikvision / Dahua"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Model (optional)')}</Label>
                <Input
                  value={form.model}
                  onChange={(e) => setForm((f) => ({ ...f, model: e.target.value }))}
                  placeholder="DS-2CD3T46WDV3"
                />
              </div>
            </div>

            <div className="grid grid-cols-2 gap-3">
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Serial Number (optional)')}</Label>
                <Input
                  value={form.serialNumber}
                  onChange={(e) => setForm((f) => ({ ...f, serialNumber: e.target.value }))}
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('MAC Address (optional)')}</Label>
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
                <Label className="text-xs">{t('ONVIF XAddr (optional)')}</Label>
                <Input
                  value={form.xaddr}
                  onChange={(e) => setForm((f) => ({ ...f, xaddr: e.target.value }))}
                  placeholder="http://192.168.1.200/onvif/device_service"
                  className="font-mono text-xs"
                />
              </div>
              <div className="space-y-1.5">
                <Label className="text-xs">{t('Assigned Worker')}</Label>
                <Select
                  value={form.workerId || '__auto__'}
                  onValueChange={(v) => setForm((f) => ({ ...f, workerId: v === '__auto__' ? '' : v }))}
                >
                  <SelectTrigger>
                    <SelectValue placeholder={t('Auto Assign')} />
                  </SelectTrigger>
                  <SelectContent>
                    <SelectItem value="__auto__">{t('Auto Assign')}</SelectItem>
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
              {t('Cancel')}
            </Button>
            <Button onClick={() => void handleSave()} disabled={saving}>
              {saving ? t('Saving...') : editingDevice ? t('Save Changes') : t('Adopt Device')}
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
                      {statusBadge(detailDevice.status, t, detailDevice.activated)}
                      <Badge variant="outline" className="font-mono text-[11px]">
                        {t(PROTOCOL_META[detailDevice.protocol]?.label ?? detailDevice.protocol)}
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
                    {t('Sync Channels')}
                  </Button>
                </div>
              </DialogHeader>

              <Tabs
                value={detailTab}
                onValueChange={(v) => setDetailTab(v as 'channels' | 'ptz' | 'maintenance')}
              >
                <TabsList className="grid w-full grid-cols-3">
                  <TabsTrigger value="channels">{t('Channels & Streams')}</TabsTrigger>
                  <TabsTrigger value="ptz">{t('PTZ Control')}</TabsTrigger>
                  <TabsTrigger value="maintenance">{t('Info & Maintenance')}</TabsTrigger>
                </TabsList>

                {/* Tab 1: Channels & Linked Streams */}
                <TabsContent value="channels" className="space-y-3 mt-3">
                  <div className="flex items-center justify-between text-xs text-muted-foreground">
                    <span>{t('{count} channels total', { count: detailDevice.channels?.length ?? 0 })}</span>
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
                      {t('View all related streams in Stream Management')}
                    </Button>
                  </div>

                  <div className="rounded-lg border overflow-x-auto">
                    <Table>
                      <TableHeader>
                        <TableRow>
                          <TableHead>{t('Channel')}</TableHead>
                          <TableHead>{t('External ID')}</TableHead>
                          <TableHead>{t('Status')}</TableHead>
                          <TableHead>{t('Linked Streams')}</TableHead>
                          <TableHead className="text-right">{t('Quick Create')}</TableHead>
                        </TableRow>
                      </TableHeader>
                      <TableBody>
                        {!detailDevice.channels?.length ? (
                          <TableRow>
                            <TableCell colSpan={5} className="text-center text-xs text-muted-foreground py-8">
                              {t('No channel records. Click Sync Channels in the top right to pull from the device.')}
                            </TableCell>
                          </TableRow>
                        ) : (
                          detailDevice.channels.map((ch) => (
                            <TableRow key={ch.id}>
                              <TableCell>
                                <div className="text-sm font-medium flex items-center gap-1.5">
                                  <span>{ch.name || t('Channel {number}', { number: ch.channelNo })}</span>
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
                              <TableCell>{statusBadge(ch.status, t)}</TableCell>
                              <TableCell>
                                <div className="flex flex-wrap gap-1">
                                  {ch.streams && ch.streams.length > 0 ? (
                                    ch.streams.map((st) => (
                                      <Badge key={st.id} variant="secondary" className="text-[10px] font-mono">
                                        {st.streamProfile || 'main'}: {st.id}
                                      </Badge>
                                    ))
                                  ) : (
                                    <span className="text-xs text-muted-foreground">{t('Not generated')}</span>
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
                                    {t('Create Main Stream')}
                                  </Button>
                                  <Button
                                    variant="secondary"
                                    size="sm"
                                    className="h-7 text-xs px-2"
                                    disabled={creatingStreamKey === `${ch.id}:sub`}
                                    onClick={() => void handleCreateStream(detailDevice.id, ch.id, 'sub')}
                                  >
                                    {t('Create Sub Stream')}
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
                      <Label className="text-xs">{t('Control Channel')}</Label>
                      <Select value={ptzChannelId} onValueChange={setPtzChannelId}>
                        <SelectTrigger className="h-8 w-52 text-xs">
                          <SelectValue placeholder={t('Default Channel')} />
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
                      <Label className="text-xs">{t('Speed')}</Label>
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
                        {t('Direction Control')}
                      </div>
                      <div className="grid grid-cols-3 gap-2">
                        <div />
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('up')} title={t('Up')}>
                          <ArrowUp className="h-4 w-4" />
                        </Button>
                        <div />
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('left')} title={t('Left')}>
                          <ArrowLeft className="h-4 w-4" />
                        </Button>
                        <Button variant="secondary" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('stop')} title={t('Stop')}>
                          <Square className="h-3.5 w-3.5" />
                        </Button>
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('right')} title={t('Right')}>
                          <ArrowRight className="h-4 w-4" />
                        </Button>
                        <div />
                        <Button variant="outline" size="icon" disabled={ptzBusy} onClick={() => void handlePtz('down')} title={t('Down')}>
                          <ArrowDown className="h-4 w-4" />
                        </Button>
                        <div />
                      </div>
                    </div>

                    <div className="rounded-lg border p-4 space-y-4">
                      <div>
                        <div className="text-xs font-medium text-muted-foreground mb-2">{t('Zoom Control')}</div>
                        <div className="flex gap-2">
                          <Button variant="outline" size="sm" className="flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_in')}>
                            <ZoomIn className="h-3.5 w-3.5 mr-1.5" />
                            {t('Zoom In +')}
                          </Button>
                          <Button variant="outline" size="sm" className="flex-1" disabled={ptzBusy} onClick={() => void handlePtz('zoom_out')}>
                            <ZoomOut className="h-3.5 w-3.5 mr-1.5" />
                            {t('Zoom Out -')}
                          </Button>
                        </div>
                      </div>
                      <div>
                        <div className="text-xs font-medium text-muted-foreground mb-2">{t('Recall Presets')}</div>
                        <div className="grid grid-cols-2 gap-2">
                          {[1, 2, 3, 4].map((p) => (
                            <Button
                              key={p}
                              variant="secondary"
                              size="sm"
                              disabled={ptzBusy}
                              onClick={() => void handlePtz('preset_goto', p)}
                            >
                              {t('Preset {number}', { number: p })}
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
                      { label: t('Vendor'), value: detailDevice.vendor || '—' },
                      { label: t('Model'), value: detailDevice.model || '—' },
                      { label: t('Firmware Version'), value: detailDevice.firmwareVersion || '—' },
                      { label: t('Serial Number'), value: detailDevice.serialNumber || '—' },
                      { label: t('MAC Address'), value: detailDevice.macAddress || '—' },
                      { label: 'GB28181 ID', value: detailDevice.gbDeviceId || '—' },
                      { label: t('Activation State'), value: detailDevice.activated ? t('Activated') : t('Unactivated') },
                      { label: t('Credential State'), value: detailDevice.hasAuth ? t('Encrypted with AES-256-GCM') : t('Not configured') },
                      { label: t('Last Online'), value: formatTime(detailDevice.lastSeenMs) },
                    ].map((item) => (
                      <div key={item.label} className="rounded-md border p-2.5">
                        <div className="text-muted-foreground">{item.label}</div>
                        <div className="font-mono font-medium mt-0.5 break-all">{item.value}</div>
                      </div>
                    ))}
                  </div>

                  {detailDevice.xaddr && (
                    <div className="rounded-md border p-2.5 text-xs">
                      <div className="text-muted-foreground">{t('ONVIF XAddr')}</div>
                      <div className="font-mono mt-0.5 break-all">{detailDevice.xaddr}</div>
                    </div>
                  )}

                  {detailDevice.lastError && (
                    <div className="rounded-md border border-destructive/40 bg-destructive/10 p-2.5 text-xs text-destructive">
                      {t('Last error')}: {detailDevice.lastError}
                    </div>
                  )}

                  <div className="rounded-lg border p-4 space-y-3 bg-muted/20">
                    <div className="text-sm font-medium">{t('Device Maintenance')}</div>
                    <div className="flex flex-wrap gap-2">
                      <Button
                        variant="outline"
                        size="sm"
                        disabled={maintBusy !== null}
                        onClick={() => void handleMaintenance('test_connection')}
                      >
                        <Wifi className="h-3.5 w-3.5 mr-1.5" />
                        {maintBusy === 'test_connection' ? t('Testing...') : t('Test Connection')}
                      </Button>
                      <Button
                        variant="outline"
                        size="sm"
                        disabled={maintBusy !== null}
                        onClick={() => void handleMaintenance('sync_time')}
                      >
                        <Clock className="h-3.5 w-3.5 mr-1.5" />
                        {maintBusy === 'sync_time' ? t('Syncing...') : t('Sync Time')}
                      </Button>
                      <Button
                        variant="destructive"
                        size="sm"
                        disabled={maintBusy !== null}
                        onClick={() => void handleMaintenance('reboot')}
                      >
                        <Power className="h-3.5 w-3.5 mr-1.5" />
                        {maintBusy === 'reboot' ? t('Sending...') : t('Reboot Device')}
                      </Button>
                    </div>
                    {maintOutput && (
                      <div
                        className={`rounded-control px-3 py-2 text-xs font-mono ${
                          maintOutput.ok
                            ? 'bg-green-tint text-green'
                            : 'bg-red-tint text-red'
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
