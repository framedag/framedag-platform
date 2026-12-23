import { useCallback, useEffect, useMemo, useState } from 'react'
import {
  CalendarClock,
  Check,
  Copy,
  Play,
  Plus,
  RefreshCw,
  Save,
  Send,
  Sparkles,
  Trash2,
} from 'lucide-react'
import { toast } from 'sonner'
import { Badge } from '@/components/ui/badge'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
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
  createPolicy,
  deletePolicy,
  fetchDeployments,
  fetchPolicies,
  fetchStreams,
  fetchTriggerHistory,
  fireTrigger,
  simulatePolicy,
  updatePolicy,
} from '@/lib/api'
import type {
  ActivationPolicyInfo,
  DeploymentInfo,
  PolicyRule,
  PolicySimResult,
  ScheduleWindow,
  StreamInfo,
  TriggerLogEntry,
} from '@/lib/types'

const DAY_LABELS = ['周一', '周二', '周三', '周四', '周五', '周六', '周日']
const HOURS = Array.from({ length: 24 }, (_, i) => i)

function createEmptyGrid(): boolean[][] {
  return Array.from({ length: 7 }, () => Array.from({ length: 24 }, () => false))
}

function windowsToGrid(windows: ScheduleWindow[] | undefined): boolean[][] {
  const g = createEmptyGrid()
  if (!windows || windows.length === 0) return g
  for (const w of windows) {
    const [sh = 0, sm = 0] = (w.start || '00:00').split(':').map(Number)
    const [eh = 23, em = 59] = (w.end || '23:59').split(':').map(Number)
    const startMin = sh * 60 + sm
    const endMin = eh * 60 + em
    const days = w.days && w.days.length > 0 ? w.days : [1, 2, 3, 4, 5, 6, 7]
    for (const d of days) {
      const r = d - 1
      if (r < 0 || r > 6) continue
      if (startMin <= endMin) {
        for (let h = 0; h < 24; h++) {
          const hs = h * 60
          const he = h * 60 + 59
          if (he >= startMin && hs <= endMin) g[r][h] = true
        }
      } else {
        // Overnight window (e.g. 22:00 - 06:00)
        for (let h = sh; h < 24; h++) g[r][h] = true
        const nextR = (r + 1) % 7
        for (let h = 0; h < 24; h++) {
          if (h * 60 < endMin || (endMin % 60 === 59 && h === eh)) g[nextR][h] = true
        }
      }
    }
  }
  return g
}

function gridToWindows(grid: boolean[][]): ScheduleWindow[] {
  const out: ScheduleWindow[] = []
  for (let r = 0; r < 7; r++) {
    let h = 0
    while (h < 24) {
      if (!grid[r][h]) {
        h++
        continue
      }
      const startH = h
      while (h < 24 && grid[r][h]) h++
      const endH = h - 1
      out.push({
        days: [r + 1],
        start: `${String(startH).padStart(2, '0')}:00`,
        end: `${String(endH).padStart(2, '0')}:59`,
      })
    }
  }
  return out
}

function toDatetimeLocalValue(d: Date): string {
  const pad = (n: number) => String(n).padStart(2, '0')
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}T${pad(d.getHours())}:${pad(d.getMinutes())}`
}

function activationBadge(state: string) {
  switch (state.toUpperCase()) {
    case 'ACTIVE':
      return <Badge className="bg-emerald-600 text-white">ACTIVE · 生效中</Badge>
    case 'MANUAL_FORCE_ON':
    case 'FORCED_ON':
      return <Badge className="bg-sky-600 text-white">MANUAL_FORCE_ON · 强制开启</Badge>
    case 'STANDBY':
      return <Badge className="bg-amber-500 text-white">STANDBY · 待机</Badge>
    case 'MANUAL_SUPPRESSED':
    case 'SUPPRESSED':
      return <Badge variant="secondary">MANUAL_SUPPRESSED · 维护静默</Badge>
    case 'SUSPENDED_OFFLINE':
      return <Badge variant="destructive">SUSPENDED_OFFLINE · 离线挂起</Badge>
    default:
      return <Badge variant="outline">{state}</Badge>
  }
}

export function PoliciesPage() {
  const [policies, setPolicies] = useState<ActivationPolicyInfo[]>([])
  const [streams, setStreams] = useState<StreamInfo[]>([])
  const [deployments, setDeployments] = useState<DeploymentInfo[]>([])
  const [triggers, setTriggers] = useState<TriggerLogEntry[]>([])
  const [selectedId, setSelectedId] = useState<string>('')
  const [isNew, setIsNew] = useState(false)
  const [saving, setSaving] = useState(false)

  // Editable draft fields
  const [draftId, setDraftId] = useState('')
  const [name, setName] = useState('')
  const [description, setDescription] = useState('')
  const [timezone, setTimezone] = useState('UTC+8')
  const [actionMode, setActionMode] = useState<'compute_gate' | 'fps_profile' | 'alert_gate'>('compute_gate')
  const [activeFps, setActiveFps] = useState(15)
  const [standbyFps, setStandbyFps] = useState(1)
  const [logic, setLogic] = useState<'ANY' | 'ALL' | 'NOT'>('ANY')

  // Schedule Grid state
  const [scheduleEnabled, setScheduleEnabled] = useState(false)
  const [grid, setGrid] = useState<boolean[][]>(createEmptyGrid)
  const [excludeDates, setExcludeDates] = useState('')
  const [painting, setPainting] = useState<boolean | null>(null)

  // Other rules (external_event / motion_detect / upstream_framedag_event)
  const [extraRules, setExtraRules] = useState<PolicyRule[]>([])

  // Dry-run Simulator
  const [simTime, setSimTime] = useState(() => toDatetimeLocalValue(new Date()))
  const [simEvents, setSimEvents] = useState('')
  const [simMotion, setSimMotion] = useState(false)
  const [simResult, setSimResult] = useState<PolicySimResult | null>(null)
  const [simulating, setSimulating] = useState(false)

  // Fire test trigger
  const [trigType, setTrigType] = useState('plc_trigger')
  const [trigSource, setTrigSource] = useState('plc-line-1')
  const [trigStreamId, setTrigStreamId] = useState('__none__')
  const [trigDepId, setTrigDepId] = useState('__none__')
  const [firing, setFiring] = useState(false)
  const [copied, setCopied] = useState(false)

  const loadIntoDraft = useCallback((p: ActivationPolicyInfo) => {
    setIsNew(false)
    setSelectedId(p.id)
    setDraftId(p.id)
    setName(p.name)
    setDescription(p.description ?? '')
    setTimezone(p.timezone || 'UTC+8')
    setActionMode(p.action_mode || 'compute_gate')
    setActiveFps(p.active_fps ?? 15)
    setStandbyFps(p.standby_fps ?? 1)
    setLogic(p.logic || 'ANY')
    const sched = (p.rules ?? []).find((r) => r.type === 'time_schedule')
    if (sched) {
      setScheduleEnabled(true)
      setGrid(windowsToGrid(sched.windows))
      setExcludeDates((sched.exclude_dates ?? []).join(', '))
    } else {
      setScheduleEnabled(false)
      setGrid(createEmptyGrid())
      setExcludeDates('')
    }
    setExtraRules((p.rules ?? []).filter((r) => r.type !== 'time_schedule'))
    setSimResult(null)
  }, [])

  const loadAll = useCallback(
    async (keepSelection = true) => {
      try {
        const [pList, sList, dList, tList] = await Promise.all([
          fetchPolicies(),
          fetchStreams().catch(() => [] as StreamInfo[]),
          fetchDeployments().catch(() => [] as DeploymentInfo[]),
          fetchTriggerHistory(30).catch(() => [] as TriggerLogEntry[]),
        ])
        setPolicies(pList)
        setStreams(sList)
        setDeployments(dList)
        setTriggers(tList)
        if (!keepSelection || !selectedId) {
          if (pList.length > 0 && !isNew) {
            loadIntoDraft(pList[0])
          }
        }
      } catch (err) {
        toast.error(err instanceof Error ? err.message : '加载生效策略失败')
      }
    },
    [isNew, loadIntoDraft, selectedId],
  )

  useEffect(() => {
    void loadAll(false)
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [])

  useEffect(() => {
    const up = () => setPainting(null)
    window.addEventListener('pointerup', up)
    return () => window.removeEventListener('pointerup', up)
  }, [])

  const startNewPolicy = () => {
    const nid = `pol-${Math.random().toString(36).slice(2, 8)}`
    setIsNew(true)
    setSelectedId('')
    setDraftId(nid)
    setName('新建生效策略')
    setDescription('')
    setTimezone('UTC+8')
    setActionMode('compute_gate')
    setActiveFps(15)
    setStandbyFps(1)
    setLogic('ANY')
    setScheduleEnabled(true)
    setGrid(windowsToGrid([{ days: [1, 2, 3, 4, 5], start: '08:00', end: '18:59' }]))
    setExcludeDates('')
    setExtraRules([])
    setSimResult(null)
  }

  const buildDraftPolicy = (): Omit<ActivationPolicyInfo, 'createdAt' | 'updatedAt'> => {
    const rules: PolicyRule[] = []
    if (scheduleEnabled) {
      rules.push({
        id: 'rule-schedule',
        type: 'time_schedule',
        windows: gridToWindows(grid),
        exclude_dates: excludeDates
          .split(',')
          .map((s) => s.trim())
          .filter(Boolean),
      })
    }
    for (const r of extraRules) rules.push(r)
    return {
      id: draftId.trim() || `pol-${Date.now()}`,
      name: name.trim() || '未命名策略',
      description: description.trim(),
      timezone: timezone.trim() || 'UTC+8',
      action_mode: actionMode,
      active_fps: Number(activeFps) || 15,
      standby_fps: Number(standbyFps) || 0,
      logic,
      rules,
    }
  }

  const handleSave = async () => {
    setSaving(true)
    try {
      const payload = buildDraftPolicy()
      const saved = isNew
        ? await createPolicy(payload)
        : await updatePolicy(payload.id, payload)
      toast.success(isNew ? `已创建策略 ${saved.name}` : `已保存策略 ${saved.name}`)
      await loadAll(true)
      loadIntoDraft(saved)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '保存策略失败')
    } finally {
      setSaving(false)
    }
  }

  const handleDelete = async () => {
    if (isNew || !selectedId) return
    if (!window.confirm(`确定删除策略「${name}」吗？`)) return
    try {
      await deletePolicy(selectedId)
      toast.success(`已删除策略 ${name}`)
      setSelectedId('')
      setIsNew(false)
      await loadAll(false)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '删除策略失败')
    }
  }

  const applyPreset = (preset: 'workday' | 'night' | 'all' | 'clear') => {
    setScheduleEnabled(true)
    if (preset === 'workday') {
      setGrid(windowsToGrid([{ days: [1, 2, 3, 4, 5], start: '08:00', end: '17:59' }]))
    } else if (preset === 'night') {
      setGrid(windowsToGrid([{ days: [1, 2, 3, 4, 5, 6, 7], start: '22:00', end: '05:59' }]))
    } else if (preset === 'all') {
      setGrid(Array.from({ length: 7 }, () => Array.from({ length: 24 }, () => true)))
    } else {
      setGrid(createEmptyGrid())
    }
  }

  const toggleCell = (r: number, h: number, val: boolean) => {
    setGrid((prev) => {
      if (prev[r][h] === val) return prev
      const next = prev.map((row, ri) => (ri === r ? row.map((c, hi) => (hi === h ? val : c)) : row))
      return next
    })
  }

  const addRule = (type: 'external_event' | 'motion_detect' | 'upstream_framedag_event') => {
    const id = `${type.split('_')[0]}-${Math.random().toString(36).slice(2, 6)}`
    if (type === 'external_event') {
      setExtraRules((rs) => [
        ...rs,
        { id, type, event_types: ['plc_trigger'], source_filter: '', hold_sec: 15, cooldown_sec: 2, pre_roll_sec: 2 },
      ])
    } else if (type === 'motion_detect') {
      setExtraRules((rs) => [
        ...rs,
        { id, type, sensitivity: 0.4, min_area_ratio: 0.02, hold_sec: 10 },
      ])
    } else {
      setExtraRules((rs) => [
        ...rs,
        { id, type, source_deployment_id: deployments[0]?.id ?? '', event_kinds: ['defect'], min_confidence: 0.5, hold_sec: 15 },
      ])
    }
  }

  const updateRule = (idx: number, patch: Partial<PolicyRule>) => {
    setExtraRules((rs) => rs.map((r, i) => (i === idx ? { ...r, ...patch } : r)))
  }

  const removeRule = (idx: number) => {
    setExtraRules((rs) => rs.filter((_, i) => i !== idx))
  }

  const handleSimulate = async () => {
    setSimulating(true)
    try {
      const targetId = isNew ? 'draft' : selectedId || draftId || 'draft'
      const epochMs = simTime ? new Date(simTime).getTime() : Date.now()
      const events = simEvents
        .split(',')
        .map((s) => s.trim())
        .filter(Boolean)
      const res = await simulatePolicy(targetId, {
        epochMs,
        events,
        motion: simMotion,
        policy: buildDraftPolicy(),
      })
      setSimResult(res)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '模拟评估失败')
    } finally {
      setSimulating(false)
    }
  }

  const handleFireTrigger = async () => {
    if (!trigType.trim()) {
      toast.error('请填写触发事件类型')
      return
    }
    setFiring(true)
    try {
      const res = await fireTrigger({
        eventType: trigType.trim(),
        source: trigSource.trim() || 'studio_ui',
        streamId: trigStreamId === '__none__' ? undefined : trigStreamId,
        deploymentId: trigDepId === '__none__' ? undefined : trigDepId,
        payload: { test: true, sentFrom: 'PoliciesPage' },
      })
      toast.success(
        `已触发 ${res.eventType}（命中 ${res.matchedDeployments.length} 个部署实例）`,
      )
      const history = await fetchTriggerHistory(30)
      setTriggers(history)
    } catch (err) {
      toast.error(err instanceof Error ? err.message : '触发失败')
    } finally {
      setFiring(false)
    }
  }

  const curlSnippet = useMemo(() => {
    const origin = window.location.origin
    return `curl -X POST "${origin}/framedag-api/v1/triggers/fire" -H "Content-Type: application/json" -H "Authorization: Bearer <API_KEY>" -d '{"eventType":"${trigType || 'plc_trigger'}","source":"${trigSource || 'plc-line-1'}"}'`
  }, [trigSource, trigType])

  const copyCurl = async () => {
    try {
      await navigator.clipboard.writeText(curlSnippet)
      setCopied(true)
      window.setTimeout(() => setCopied(false), 1500)
      toast.success('已复制 Webhook curl 命令')
    } catch {
      toast.error('复制失败')
    }
  }

  const activeHoursCount = useMemo(
    () => grid.reduce((sum, row) => sum + row.filter(Boolean).length, 0),
    [grid],
  )

  return (
    <div className="space-y-6">
      <div className="flex flex-wrap items-center justify-between gap-3">
        <div>
          <h1 className="text-2xl font-semibold tracking-tight">算法生效策略</h1>
          <p className="text-sm text-muted-foreground mt-0.5">
            配置 7×24 时间窗、Webhook/PLC 外部事件、运动侦测预触发、上游级联与 Dry-Run 仿真
          </p>
        </div>
        <div className="flex gap-2">
          <Button variant="outline" size="sm" onClick={() => void loadAll(true)}>
            <RefreshCw className="h-3.5 w-3.5 mr-1.5" />
            刷新
          </Button>
          <Button size="sm" onClick={startNewPolicy}>
            <Plus className="h-3.5 w-3.5 mr-1.5" />
            新建策略
          </Button>
        </div>
      </div>

      <div className="grid grid-cols-1 gap-5 lg:grid-cols-12">
        {/* Left Policy List */}
        <Card className="lg:col-span-3">
          <CardHeader className="py-3 px-4">
            <CardTitle className="text-sm">策略列表 ({policies.length})</CardTitle>
          </CardHeader>
          <CardContent className="p-2">
            <div className="space-y-1.5 max-h-[520px] overflow-y-auto pr-1">
              {policies.map((p) => {
                const active = !isNew && selectedId === p.id
                return (
                  <button
                    key={p.id}
                    type="button"
                    onClick={() => loadIntoDraft(p)}
                    className={`w-full block overflow-hidden rounded-md border p-2.5 text-left transition-colors ${
                      active ? 'bg-accent border-foreground/30' : 'bg-card hover:bg-accent/50'
                    }`}
                  >
                    <div className="flex min-w-0 items-center justify-between gap-2">
                      <span className="min-w-0 flex-1 text-sm font-medium truncate" title={p.name}>
                        {p.name}
                      </span>
                      <Badge variant="secondary" className="text-[10px] font-mono shrink-0 px-1.5">
                        {p.logic}
                      </Badge>
                    </div>
                    <div className="mt-1 flex min-w-0 items-center justify-between gap-2 text-[11px] text-muted-foreground">
                      <span className="min-w-0 flex-1 font-mono truncate">{p.id}</span>
                      <span className="shrink-0">{p.rules.length} 条规则</span>
                    </div>
                  </button>
                )
              })}
              {isNew && (
                <div className="rounded-md border border-dashed p-2.5 bg-accent/40 text-xs">
                  <div className="font-medium">● {name || '新建生效策略'}</div>
                  <div className="font-mono text-muted-foreground mt-0.5">{draftId}（未保存）</div>
                </div>
              )}
            </div>
          </CardContent>
        </Card>

        {/* Right Policy Editor */}
        <div className="lg:col-span-9 space-y-5">
          {/* Basic Config */}
          <Card>
            <CardHeader className="py-3 px-4 flex flex-row flex-wrap items-center justify-between gap-2 space-y-0">
              <div>
                <CardTitle className="text-base flex items-center gap-2">
                  <CalendarClock className="h-4 w-4" />
                  基础配置
                </CardTitle>
                <CardDescription className="text-xs font-mono mt-0.5">{draftId}</CardDescription>
              </div>
              <div className="flex gap-2">
                {!isNew && selectedId && (
                  <Button variant="ghost" size="sm" className="text-destructive" onClick={() => void handleDelete()}>
                    <Trash2 className="h-3.5 w-3.5 mr-1" />
                    删除
                  </Button>
                )}
                <Button size="sm" onClick={() => void handleSave()} disabled={saving}>
                  <Save className="h-3.5 w-3.5 mr-1.5" />
                  {saving ? '保存中...' : '保存策略'}
                </Button>
              </div>
            </CardHeader>
            <CardContent className="space-y-4">
              <div className="grid grid-cols-1 sm:grid-cols-3 gap-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">策略名称</Label>
                  <Input value={name} onChange={(e) => setName(e.target.value)} className="h-8 text-xs" />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">时区</Label>
                  <Select value={timezone} onValueChange={setTimezone}>
                    <SelectTrigger className="h-8 text-xs">
                      <SelectValue />
                    </SelectTrigger>
                    <SelectContent>
                      <SelectItem value="Asia/Shanghai">Asia/Shanghai (UTC+8)</SelectItem>
                      <SelectItem value="UTC+8">UTC+8</SelectItem>
                      <SelectItem value="Asia/Tokyo">Asia/Tokyo (UTC+9)</SelectItem>
                      <SelectItem value="UTC+9">UTC+9</SelectItem>
                      <SelectItem value="UTC">UTC</SelectItem>
                      <SelectItem value="UTC+0">UTC+0</SelectItem>
                      <SelectItem value="UTC-5">UTC-5</SelectItem>
                    </SelectContent>
                  </Select>
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">规则组合逻辑</Label>
                  <Select
                    value={logic}
                    onValueChange={(v) => setLogic(v === 'ALL' ? 'ALL' : v === 'NOT' ? 'NOT' : 'ANY')}
                  >
                    <SelectTrigger className="h-8 text-xs">
                      <SelectValue />
                    </SelectTrigger>
                    <SelectContent>
                      <SelectItem value="ANY">ANY（任一命中即生效）</SelectItem>
                      <SelectItem value="ALL">ALL（全部命中才生效）</SelectItem>
                      <SelectItem value="NOT">NOT（反选 / 排除时段）</SelectItem>
                    </SelectContent>
                  </Select>
                </div>
              </div>

              <div className="grid grid-cols-1 sm:grid-cols-4 gap-3">
                <div className="space-y-1.5 sm:col-span-2">
                  <Label className="text-xs">生效模式 (Action Mode)</Label>
                  <Select
                    value={actionMode}
                    onValueChange={(v) =>
                      setActionMode(
                        v === 'fps_profile' ? 'fps_profile' : v === 'alert_gate' ? 'alert_gate' : 'compute_gate',
                      )
                    }
                  >
                    <SelectTrigger className="h-8 text-xs">
                      <SelectValue />
                    </SelectTrigger>
                    <SelectContent>
                      <SelectItem value="compute_gate">compute_gate · 算力门控（非生效期跳过推理）</SelectItem>
                      <SelectItem value="fps_profile">fps_profile · 动态帧率（待机降频）</SelectItem>
                      <SelectItem value="alert_gate">alert_gate · 告警门控（照常推理静默告警）</SelectItem>
                    </SelectContent>
                  </Select>
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">生效帧率 (FPS)</Label>
                  <Input
                    type="number"
                    min={1}
                    max={60}
                    value={activeFps}
                    onChange={(e) => setActiveFps(Number(e.target.value) || 15)}
                    className="h-8 text-xs tabular-nums"
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">待机帧率 (FPS)</Label>
                  <Input
                    type="number"
                    min={0}
                    max={60}
                    value={standbyFps}
                    onChange={(e) => setStandbyFps(Number(e.target.value) || 0)}
                    className="h-8 text-xs tabular-nums"
                  />
                </div>
              </div>

              <div className="space-y-1.5">
                <Label className="text-xs">策略说明</Label>
                <Input
                  value={description}
                  onChange={(e) => setDescription(e.target.value)}
                  className="h-8 text-xs"
                  placeholder="可选说明"
                />
              </div>
            </CardContent>
          </Card>

          {/* 7x24 Interactive Weekly Schedule Grid */}
          <Card>
            <CardHeader className="py-3 px-4 flex flex-row flex-wrap items-center justify-between gap-2 space-y-0">
              <div className="flex items-center gap-3">
                <Switch checked={scheduleEnabled} onCheckedChange={setScheduleEnabled} id="sched-toggle" />
                <div>
                  <Label htmlFor="sched-toggle" className="text-sm font-semibold cursor-pointer">
                    7×24 时间窗调度
                  </Label>
                  <p className="text-[11px] text-muted-foreground tabular-nums">
                    点击或拖拽格子切换生效小时（已选 {activeHoursCount} / 168 小时）
                  </p>
                </div>
              </div>
              <div className="flex flex-wrap gap-1.5">
                <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => applyPreset('workday')}>
                  工作日白班 (08-18)
                </Button>
                <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => applyPreset('night')}>
                  夜间布防 (22-06)
                </Button>
                <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => applyPreset('all')}>
                  7×24 全天
                </Button>
                <Button variant="ghost" size="sm" className="h-7 text-xs" onClick={() => applyPreset('clear')}>
                  清空
                </Button>
              </div>
            </CardHeader>
            {scheduleEnabled && (
              <CardContent className="space-y-3">
                <div className="overflow-x-auto select-none">
                  <div className="min-w-[660px]">
                    <div className="grid grid-cols-[52px_repeat(24,minmax(0,1fr))] gap-0.5 mb-1">
                      <div />
                      {HOURS.map((h) => (
                        <div key={h} className="text-[10px] font-mono text-center text-muted-foreground tabular-nums">
                          {String(h).padStart(2, '0')}
                        </div>
                      ))}
                    </div>
                    <div className="space-y-0.5">
                      {DAY_LABELS.map((day, r) => (
                        <div key={day} className="grid grid-cols-[52px_repeat(24,minmax(0,1fr))] gap-0.5 items-center">
                          <div className="text-[11px] font-medium text-muted-foreground">{day}</div>
                          {HOURS.map((h) => {
                            const on = grid[r][h]
                            return (
                              <button
                                key={h}
                                type="button"
                                aria-label={`${day} ${String(h).padStart(2, '0')}:00`}
                                onPointerDown={(e) => {
                                  e.preventDefault()
                                  const nextVal = !on
                                  setPainting(nextVal)
                                  toggleCell(r, h, nextVal)
                                }}
                                onPointerEnter={() => {
                                  if (painting !== null) toggleCell(r, h, painting)
                                }}
                                className={`h-6 rounded-[3px] border transition-colors ${
                                  on
                                    ? 'bg-emerald-600 border-emerald-700/60 dark:bg-emerald-500/90 dark:border-emerald-400/50'
                                    : 'bg-muted/40 border-border hover:bg-accent'
                                }`}
                              />
                            )
                          })}
                        </div>
                      ))}
                    </div>
                  </div>
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">排除日期（逗号分隔 YYYY-MM-DD，节假日停产等）</Label>
                  <Input
                    value={excludeDates}
                    onChange={(e) => setExcludeDates(e.target.value)}
                    placeholder="2026-10-01, 2026-10-02"
                    className="h-8 text-xs font-mono"
                  />
                </div>
              </CardContent>
            )}
          </Card>

          {/* Event / Motion / Cascade Trigger Rules */}
          <Card>
            <CardHeader className="py-3 px-4 flex flex-row flex-wrap items-center justify-between gap-2 space-y-0">
              <div>
                <CardTitle className="text-sm">事件与级联触发规则 ({extraRules.length})</CardTitle>
                <CardDescription className="text-xs">
                  支持 Webhook/PLC 信号、Worker 轻量运动侦测预触发、上游算法告警级联
                </CardDescription>
              </div>
              <div className="flex flex-wrap gap-1.5">
                <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => addRule('external_event')}>
                  + 外部事件
                </Button>
                <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => addRule('motion_detect')}>
                  + 运动侦测
                </Button>
                <Button variant="outline" size="sm" className="h-7 text-xs" onClick={() => addRule('upstream_framedag_event')}>
                  + 上游级联
                </Button>
              </div>
            </CardHeader>
            <CardContent className="space-y-3">
              {extraRules.length === 0 ? (
                <p className="text-xs text-muted-foreground py-2">
                  暂未添加事件触发规则（若未启用时间窗且无规则，策略将保持常驻生效）。
                </p>
              ) : (
                extraRules.map((r, idx) => (
                  <div key={r.id} className="rounded-lg border p-3 space-y-2.5 bg-muted/20">
                    <div className="flex items-center justify-between">
                      <div className="flex items-center gap-2">
                        <Badge variant="secondary" className="font-mono text-[10px]">
                          {r.type}
                        </Badge>
                        <span className="text-xs font-mono text-muted-foreground">{r.id}</span>
                      </div>
                      <Button variant="ghost" size="icon" className="h-6 w-6 text-destructive" onClick={() => removeRule(idx)}>
                        <Trash2 className="h-3 w-3" />
                      </Button>
                    </div>

                    {r.type === 'external_event' && (
                      <div className="grid grid-cols-2 sm:grid-cols-5 gap-2">
                        <div className="space-y-1 sm:col-span-2">
                          <Label className="text-[11px]">事件类型（逗号分隔）</Label>
                          <Input
                            className="h-7 text-xs font-mono"
                            value={(r.event_types ?? []).join(', ')}
                            onChange={(e) =>
                              updateRule(idx, {
                                event_types: e.target.value.split(',').map((s) => s.trim()).filter(Boolean),
                              })
                            }
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">保持 (s)</Label>
                          <Input
                            type="number"
                            className="h-7 text-xs tabular-nums"
                            value={r.hold_sec ?? 15}
                            onChange={(e) => updateRule(idx, { hold_sec: Number(e.target.value) || 15 })}
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">冷却 (s)</Label>
                          <Input
                            type="number"
                            className="h-7 text-xs tabular-nums"
                            value={r.cooldown_sec ?? 0}
                            onChange={(e) => updateRule(idx, { cooldown_sec: Number(e.target.value) || 0 })}
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">预录 (s)</Label>
                          <Input
                            type="number"
                            className="h-7 text-xs tabular-nums"
                            value={r.pre_roll_sec ?? 0}
                            onChange={(e) => updateRule(idx, { pre_roll_sec: Number(e.target.value) || 0 })}
                          />
                        </div>
                      </div>
                    )}

                    {r.type === 'motion_detect' && (
                      <div className="grid grid-cols-3 gap-2">
                        <div className="space-y-1">
                          <Label className="text-[11px]">灵敏度 (0.05-1)</Label>
                          <Input
                            type="number"
                            step="0.05"
                            className="h-7 text-xs tabular-nums"
                            value={r.sensitivity ?? 0.4}
                            onChange={(e) => updateRule(idx, { sensitivity: Number(e.target.value) || 0.4 })}
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">最小面积占比</Label>
                          <Input
                            type="number"
                            step="0.01"
                            className="h-7 text-xs tabular-nums"
                            value={r.min_area_ratio ?? 0.02}
                            onChange={(e) => updateRule(idx, { min_area_ratio: Number(e.target.value) || 0.02 })}
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">保持 (s)</Label>
                          <Input
                            type="number"
                            className="h-7 text-xs tabular-nums"
                            value={r.hold_sec ?? 10}
                            onChange={(e) => updateRule(idx, { hold_sec: Number(e.target.value) || 10 })}
                          />
                        </div>
                      </div>
                    )}

                    {r.type === 'upstream_framedag_event' && (
                      <div className="grid grid-cols-2 sm:grid-cols-4 gap-2">
                        <div className="space-y-1">
                          <Label className="text-[11px]">上游部署 ID</Label>
                          <Input
                            className="h-7 text-xs font-mono"
                            value={r.source_deployment_id ?? ''}
                            onChange={(e) => updateRule(idx, { source_deployment_id: e.target.value })}
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">事件类别</Label>
                          <Input
                            className="h-7 text-xs font-mono"
                            value={(r.event_kinds ?? []).join(', ')}
                            onChange={(e) =>
                              updateRule(idx, {
                                event_kinds: e.target.value.split(',').map((s) => s.trim()).filter(Boolean),
                              })
                            }
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">最低置信度</Label>
                          <Input
                            type="number"
                            step="0.05"
                            className="h-7 text-xs tabular-nums"
                            value={r.min_confidence ?? 0.5}
                            onChange={(e) => updateRule(idx, { min_confidence: Number(e.target.value) || 0.5 })}
                          />
                        </div>
                        <div className="space-y-1">
                          <Label className="text-[11px]">保持 (s)</Label>
                          <Input
                            type="number"
                            className="h-7 text-xs tabular-nums"
                            value={r.hold_sec ?? 15}
                            onChange={(e) => updateRule(idx, { hold_sec: Number(e.target.value) || 15 })}
                          />
                        </div>
                      </div>
                    )}
                  </div>
                ))
              )}

              {/* Copyable Webhook snippet */}
              <div className="rounded-md border bg-muted/40 p-2.5 flex items-center justify-between gap-2">
                <code className="text-[11px] font-mono text-muted-foreground truncate flex-1">
                  {curlSnippet}
                </code>
                <Button variant="outline" size="sm" className="h-7 px-2 shrink-0 text-xs" onClick={() => void copyCurl()}>
                  {copied ? <Check className="h-3 w-3 mr-1" /> : <Copy className="h-3 w-3 mr-1" />}
                  {copied ? '已复制' : '复制 curl'}
                </Button>
              </div>
            </CardContent>
          </Card>

          {/* Dry-Run Simulator + Live Test Trigger */}
          <div className="grid grid-cols-1 gap-5 md:grid-cols-2">
            <Card>
              <CardHeader className="py-3 px-4">
                <CardTitle className="text-sm flex items-center gap-1.5">
                  <Sparkles className="h-4 w-4" />
                  Dry-Run 仿真评估器
                </CardTitle>
                <CardDescription className="text-xs">
                  基于当前编辑草稿实时模拟指定时刻与信号输入
                </CardDescription>
              </CardHeader>
              <CardContent className="space-y-3">
                <div className="space-y-1.5">
                  <Label className="text-xs">模拟时刻</Label>
                  <Input
                    type="datetime-local"
                    value={simTime}
                    onChange={(e) => setSimTime(e.target.value)}
                    className="h-8 text-xs font-mono"
                  />
                </div>
                <div className="space-y-1.5">
                  <Label className="text-xs">模拟触发事件（逗号分隔）</Label>
                  <Input
                    value={simEvents}
                    onChange={(e) => setSimEvents(e.target.value)}
                    placeholder="plc_trigger, door_open"
                    className="h-8 text-xs font-mono"
                  />
                </div>
                <div className="flex items-center justify-between">
                  <Label htmlFor="sim-motion" className="text-xs cursor-pointer">
                    模拟画面运动 (motion_detect)
                  </Label>
                  <Switch id="sim-motion" checked={simMotion} onCheckedChange={setSimMotion} />
                </div>
                <Button size="sm" className="w-full" onClick={() => void handleSimulate()} disabled={simulating}>
                  <Play className="h-3.5 w-3.5 mr-1.5" />
                  {simulating ? '评估中...' : '模拟评估 (Dry-Run)'}
                </Button>

                {simResult && (
                  <div className="rounded-lg border p-3 space-y-2 bg-muted/30 text-xs">
                    <div className="flex items-center justify-between">
                      <span className="text-muted-foreground">评估结果</span>
                      {activationBadge(simResult.activationState)}
                    </div>
                    <div className="flex justify-between tabular-nums">
                      <span className="text-muted-foreground">目标帧率</span>
                      <span className="font-mono font-medium">{simResult.targetFps} FPS</span>
                    </div>
                    <div className="flex justify-between">
                      <span className="text-muted-foreground">告警开关</span>
                      <span className="font-mono">{simResult.alertEnabled ? 'ENABLED' : 'MUTED'}</span>
                    </div>
                    <div className="flex justify-between gap-2">
                      <span className="text-muted-foreground shrink-0">命中原因</span>
                      <span className="font-mono text-right truncate" title={simResult.reason}>
                        {simResult.reason}
                      </span>
                    </div>
                    {simResult.matchedRules.length > 0 && (
                      <div className="flex flex-wrap gap-1 pt-1">
                        {simResult.matchedRules.map((mr) => (
                          <Badge key={mr} variant="outline" className="text-[10px] font-mono">
                            {mr}
                          </Badge>
                        ))}
                      </div>
                    )}
                  </div>
                )}
              </CardContent>
            </Card>

            <Card>
              <CardHeader className="py-3 px-4">
                <CardTitle className="text-sm flex items-center gap-1.5">
                  <Send className="h-4 w-4" />
                  发送测试触发事件
                </CardTitle>
                <CardDescription className="text-xs">
                  调用 <code className="font-mono">POST /v1/triggers/fire</code> 验证联动唤醒
                </CardDescription>
              </CardHeader>
              <CardContent className="space-y-3">
                <div className="grid grid-cols-2 gap-2">
                  <div className="space-y-1">
                    <Label className="text-xs">事件类型</Label>
                    <Input
                      value={trigType}
                      onChange={(e) => setTrigType(e.target.value)}
                      className="h-8 text-xs font-mono"
                    />
                  </div>
                  <div className="space-y-1">
                    <Label className="text-xs">来源标识</Label>
                    <Input
                      value={trigSource}
                      onChange={(e) => setTrigSource(e.target.value)}
                      className="h-8 text-xs font-mono"
                    />
                  </div>
                </div>
                <div className="grid grid-cols-2 gap-2">
                  <div className="space-y-1">
                    <Label className="text-xs">限定视频流（可选）</Label>
                    <Select value={trigStreamId} onValueChange={setTrigStreamId}>
                      <SelectTrigger className="h-8 text-xs">
                        <SelectValue />
                      </SelectTrigger>
                      <SelectContent>
                        <SelectItem value="__none__">全部视频流</SelectItem>
                        {streams.map((s) => (
                          <SelectItem key={s.id} value={s.id}>
                            {s.name}
                          </SelectItem>
                        ))}
                      </SelectContent>
                    </Select>
                  </div>
                  <div className="space-y-1">
                    <Label className="text-xs">限定部署（可选）</Label>
                    <Select value={trigDepId} onValueChange={setTrigDepId}>
                      <SelectTrigger className="h-8 text-xs">
                        <SelectValue />
                      </SelectTrigger>
                      <SelectContent>
                        <SelectItem value="__none__">全部部署</SelectItem>
                        {deployments.map((d) => (
                          <SelectItem key={d.id} value={d.id}>
                            {d.name}
                          </SelectItem>
                        ))}
                      </SelectContent>
                    </Select>
                  </div>
                </div>
                <Button size="sm" variant="secondary" className="w-full" onClick={() => void handleFireTrigger()} disabled={firing}>
                  <Send className="h-3.5 w-3.5 mr-1.5" />
                  {firing ? '发送中...' : '发送测试触发事件'}
                </Button>
              </CardContent>
            </Card>
          </div>

          {/* Trigger History Table */}
          <Card>
            <CardHeader className="py-3 px-4">
              <CardTitle className="text-sm">最近触发历史 ({triggers.length})</CardTitle>
            </CardHeader>
            <CardContent className="p-0">
              <Table>
                <TableHeader>
                  <TableRow>
                    <TableHead>时间</TableHead>
                    <TableHead>事件类型</TableHead>
                    <TableHead>来源</TableHead>
                    <TableHead>限定流 / 部署</TableHead>
                    <TableHead>命中部署数</TableHead>
                  </TableRow>
                </TableHeader>
                <TableBody>
                  {triggers.length === 0 ? (
                    <TableRow>
                      <TableCell colSpan={5} className="text-center text-muted-foreground py-6 text-xs">
                        暂无外部触发记录
                      </TableCell>
                    </TableRow>
                  ) : (
                    triggers.slice(0, 15).map((t) => (
                      <TableRow key={t.id}>
                        <TableCell className="text-xs font-mono tabular-nums text-muted-foreground">
                          {new Date(t.timestampMs).toLocaleTimeString()}
                        </TableCell>
                        <TableCell>
                          <Badge variant="outline" className="font-mono text-[11px]">
                            {t.eventType}
                          </Badge>
                        </TableCell>
                        <TableCell className="text-xs font-mono">{t.source || '—'}</TableCell>
                        <TableCell className="text-xs font-mono text-muted-foreground">
                          {t.streamId || t.deploymentId || '全局广播'}
                        </TableCell>
                        <TableCell className="text-xs tabular-nums">
                          {t.matchedDeployments?.length ?? 0}
                        </TableCell>
                      </TableRow>
                    ))
                  )}
                </TableBody>
              </Table>
            </CardContent>
          </Card>
        </div>
      </div>
    </div>
  )
}
