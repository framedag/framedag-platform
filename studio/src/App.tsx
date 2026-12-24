import { useEffect, useState } from 'react'
import {
  Box,
  CalendarClock,
  Cuboid,
  GitBranch,
  GraduationCap,
  HardDrive,
  LayoutDashboard,
  LogOut,
  Moon,
  Radio,
  Settings,
  Sun,
  TriangleAlert,
  Video,
} from 'lucide-react'
import { BrandMark } from '@/components/BrandMark'
import { Button } from '@/components/ui/button'
import { Toaster } from '@/components/ui/sonner'
import { useAuth } from '@/lib/auth-context'
import { DashboardPage } from '@/pages/DashboardPage'
import { DevicesPage } from '@/pages/DevicesPage'
import { EventsAndDataPage } from '@/pages/EventsAndDataPage'
import { LiveMonitorPage } from '@/pages/LiveMonitorPage'
import { LoginPage } from '@/pages/LoginPage'
import { ModelsPage } from '@/pages/ModelsPage'
import { PipelineStudioPage } from '@/pages/PipelineStudioPage'
import { PoliciesPage } from '@/pages/PoliciesPage'
import { ReconstructionPage } from '@/pages/ReconstructionPage'
import { SettingsPage } from '@/pages/SettingsPage'
import { StreamsPage } from '@/pages/StreamsPage'
import { TrainingPage } from '@/pages/TrainingPage'

const NAV_ITEMS = [
  { id: 'overview', label: '概览', icon: LayoutDashboard },
  { id: 'devices', label: '设备管理', icon: HardDrive },
  { id: 'streams', label: '视频流管理', icon: Radio },
  { id: 'policies', label: '生效策略', icon: CalendarClock },
  { id: 'studio', label: '流程编排', icon: GitBranch },
  { id: 'training', label: '训练工作流', icon: GraduationCap },
  { id: 'monitor', label: '实时监控', icon: Video },
  { id: 'reconstruction', label: '三维重建', icon: Cuboid },
  { id: 'models', label: '模型库', icon: Box },
  { id: 'events', label: '告警与难例', icon: TriangleAlert },
  { id: 'settings', label: '系统设置', icon: Settings },
]

export function App() {
  const { user, loading, logout } = useAuth()
  const [tab, setTab] = useState('overview')
  const [monitorDepId, setMonitorDepId] = useState<string | undefined>(undefined)
  const [reconstructionEventId, setReconstructionEventId] = useState<string | undefined>(undefined)
  const [streamsFilterDeviceId, setStreamsFilterDeviceId] = useState<string | undefined>(undefined)
  const [dark, setDark] = useState(() => document.documentElement.classList.contains('dark'))

  useEffect(() => {
    document.documentElement.classList.toggle('dark', dark)
  }, [dark])

  if (loading) {
    return (
      <div className="min-h-screen flex items-center justify-center text-sm text-muted-foreground">
        正在初始化 FrameDAG Studio...
      </div>
    )
  }

  if (!user) {
    return (
      <>
        <LoginPage />
        <Toaster richColors position="top-right" />
      </>
    )
  }

  const openMonitor = (depId: string) => {
    setMonitorDepId(depId)
    setTab('monitor')
  }

  const openStreamsForDevice = (deviceId: string) => {
    setStreamsFilterDeviceId(deviceId)
    setTab('streams')
  }

  const openReconstruction = (eventId: string) => {
    setReconstructionEventId(eventId)
    setTab('reconstruction')
  }

  return (
    <div className="min-h-screen flex bg-background text-foreground">
      <aside className="w-56 shrink-0 border-r bg-card flex flex-col">
        <div className="h-14 px-4 flex items-center gap-2.5 border-b">
          <BrandMark className="h-7 w-7 shrink-0" />
          <div className="leading-tight">
            <div className="text-sm font-semibold tracking-tight">FrameDAG</div>
            <div className="text-[10px] text-muted-foreground">Visual DAG Studio</div>
          </div>
        </div>

        <nav className="flex-1 p-2.5 space-y-1">
          {NAV_ITEMS.map((item) => {
            const Icon = item.icon
            const active = tab === item.id
            return (
              <button
                key={item.id}
                type="button"
                onClick={() => {
                  if (item.id === 'streams') setStreamsFilterDeviceId(undefined)
                  if (item.id === 'reconstruction') setReconstructionEventId(undefined)
                  setTab(item.id)
                }}
                className={`w-full flex items-center gap-2.5 rounded-md px-3 py-2 text-sm transition-colors ${
                  active
                    ? 'bg-accent text-accent-foreground font-medium'
                    : 'text-muted-foreground hover:bg-accent/50 hover:text-foreground'
                }`}
              >
                <Icon className="h-4 w-4" />
                {item.label}
              </button>
            )
          })}
        </nav>

        <div className="border-t p-3 space-y-2">
          <div className="flex items-center justify-between px-1">
            <div className="text-xs truncate">
              <div className="font-medium truncate">{user.username}</div>
              <div className="text-[10px] text-muted-foreground">{user.role}</div>
            </div>
            <Button
              variant="ghost"
              size="icon"
              className="h-7 w-7"
              title={dark ? '切换浅色模式' : '切换深色模式'}
              onClick={() => setDark((d) => !d)}
            >
              {dark ? <Sun className="h-3.5 w-3.5" /> : <Moon className="h-3.5 w-3.5" />}
            </Button>
          </div>
          <Button variant="outline" size="sm" className="w-full" onClick={() => void logout()}>
            <LogOut className="h-3.5 w-3.5 mr-1.5" />
            退出登录
          </Button>
        </div>
      </aside>

      <main className="flex-1 overflow-auto p-6">
        <div className="mx-auto max-w-[1440px]">
          {tab === 'overview' && (
            <DashboardPage onOpenMonitor={openMonitor} onNavigate={setTab} />
          )}
          {tab === 'devices' && (
            <DevicesPage onOpenStreamsForDevice={openStreamsForDevice} />
          )}
          {tab === 'streams' && (
            <StreamsPage
              initialDeviceId={streamsFilterDeviceId}
              onNavigate={setTab}
              onOpenMonitor={openMonitor}
            />
          )}
          {tab === 'policies' && <PoliciesPage />}
          {tab === 'studio' && <PipelineStudioPage onDeployed={openMonitor} />}
          {tab === 'training' && <TrainingPage />}
          {tab === 'monitor' && <LiveMonitorPage initialDeploymentId={monitorDepId} />}
          {tab === 'reconstruction' && (
            <ReconstructionPage initialEventId={reconstructionEventId} />
          )}
          {tab === 'models' && <ModelsPage />}
          {tab === 'events' && <EventsAndDataPage onOpen3D={openReconstruction} />}
          {tab === 'settings' && <SettingsPage />}
        </div>
      </main>

      <Toaster richColors position="top-right" />
    </div>
  )
}

export default App
