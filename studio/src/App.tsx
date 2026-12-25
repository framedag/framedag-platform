// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useEffect, useState } from 'react'
import {
  Box,
  CalendarClock,
  Cuboid,
  GitBranch,
  GraduationCap,
  HardDrive,
  Film,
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
import { LanguageSwitcher } from '@/components/LanguageSwitcher'
import { Button } from '@/components/ui/button'
import { Toaster } from '@/components/ui/sonner'
import { useAuth } from '@/lib/auth-context'
import { useI18n } from '@/i18n/I18nContext'
import { DashboardPage } from '@/pages/DashboardPage'
import { DevicesPage } from '@/pages/DevicesPage'
import { EventsAndDataPage } from '@/pages/EventsAndDataPage'
import { LiveMonitorPage } from '@/pages/LiveMonitorPage'
import { MediaAssetsPage } from '@/pages/MediaAssetsPage'
import { LoginPage } from '@/pages/LoginPage'
import { ModelsPage } from '@/pages/ModelsPage'
import { PipelineStudioPage } from '@/pages/PipelineStudioPage'
import { PoliciesPage } from '@/pages/PoliciesPage'
import { ReconstructionPage } from '@/pages/ReconstructionPage'
import { SettingsPage } from '@/pages/SettingsPage'
import { StreamsPage } from '@/pages/StreamsPage'
import { TrainingPage } from '@/pages/TrainingPage'

const NAV_ITEMS = [
  { id: 'overview', label: 'Overview', icon: LayoutDashboard },
  { id: 'devices', label: 'Devices', icon: HardDrive },
  { id: 'streams', label: 'Streams', icon: Radio },
  { id: 'policies', label: 'Policies', icon: CalendarClock },
  { id: 'studio', label: 'Pipeline Studio', icon: GitBranch },
  { id: 'training', label: 'Training', icon: GraduationCap },
  { id: 'monitor', label: 'Live Monitor', icon: Video },
  { id: 'media', label: 'Media Library', icon: Film },
  { id: 'reconstruction', label: '3D Reconstruction', icon: Cuboid },
  { id: 'models', label: 'Models', icon: Box },
  { id: 'events', label: 'Events & Hard Examples', icon: TriangleAlert },
  { id: 'settings', label: 'Settings', icon: Settings },
]

export function App() {
  const { t } = useI18n()
  const { user, loading, logout } = useAuth()
  const [tab, setTab] = useState('overview')
  const [monitorDepId, setMonitorDepId] = useState<string | undefined>(undefined)
  const [reconstructionEventId, setReconstructionEventId] = useState<string | undefined>(undefined)
  const [streamsFilterDeviceId, setStreamsFilterDeviceId] = useState<string | undefined>(undefined)
  const [mediaSearch, setMediaSearch] = useState<string | undefined>(undefined)
  const [mediaSeekMs, setMediaSeekMs] = useState<number | undefined>(undefined)
  const [dark, setDark] = useState(() => document.documentElement.classList.contains('dark'))

  useEffect(() => {
    document.documentElement.classList.toggle('dark', dark)
  }, [dark])

  if (loading) {
    return (
      <div className="min-h-screen flex items-center justify-center text-sm text-muted-foreground">
        {t('Initializing FrameDAG Studio...')}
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

  const openMediaForEvent = (streamId: string, timestampMs: number) => {
    setMediaSearch(streamId)
    setMediaSeekMs(timestampMs)
    setTab('media')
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
                {t(item.label)}
              </button>
            )
          })}
        </nav>

        <div className="border-t p-3 space-y-2">
          <LanguageSwitcher className="w-full justify-center" />
          <div className="flex items-center justify-between px-1">
            <div className="text-xs truncate">
              <div className="font-medium truncate">{user.username}</div>
              <div className="text-[10px] text-muted-foreground">{user.role}</div>
            </div>
            <Button
              variant="ghost"
              size="icon"
              className="h-7 w-7"
              title={dark ? t('Switch to light mode') : t('Switch to dark mode')}
              onClick={() => setDark((d) => !d)}
            >
              {dark ? <Sun className="h-3.5 w-3.5" /> : <Moon className="h-3.5 w-3.5" />}
            </Button>
          </div>
          <Button variant="outline" size="sm" className="w-full" onClick={() => void logout()}>
            <LogOut className="h-3.5 w-3.5 mr-1.5" />
            {t('Sign out')}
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
          {tab === 'media' && <MediaAssetsPage initialSearch={mediaSearch} initialSeekMs={mediaSeekMs} />}
          {tab === 'reconstruction' && (
            <ReconstructionPage initialEventId={reconstructionEventId} />
          )}
          {tab === 'models' && <ModelsPage />}
          {tab === 'events' && <EventsAndDataPage onOpen3D={openReconstruction} onOpenMedia={openMediaForEvent} />}
          {tab === 'settings' && <SettingsPage />}
        </div>
      </main>

      <Toaster richColors position="top-right" />
    </div>
  )
}

export default App
