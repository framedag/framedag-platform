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
  Package,
  Radio,
  Settings,
  Sun,
  TriangleAlert,
  Video,
} from 'lucide-react'
import { BrandMark } from '@/components/BrandMark'
import { LanguageSwitcher } from '@/components/LanguageSwitcher'
import { LoadingState } from '@/components/LoadingState'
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
import { PacksPage } from '@/pages/PacksPage'
import { PipelineStudioPage } from '@/pages/PipelineStudioPage'
import { PoliciesPage } from '@/pages/PoliciesPage'
import { ReconstructionPage } from '@/pages/ReconstructionPage'
import { SettingsPage } from '@/pages/SettingsPage'
import { StreamsPage } from '@/pages/StreamsPage'
import { TrainingPage } from '@/pages/TrainingPage'

const NAV_GROUPS = [
  {
    label: 'Workspace',
    items: [
      { id: 'overview', label: 'Overview', icon: LayoutDashboard },
      { id: 'devices', label: 'Devices', icon: HardDrive },
      { id: 'streams', label: 'Streams', icon: Radio },
      { id: 'policies', label: 'Policies', icon: CalendarClock },
    ],
  },
  {
    label: 'Algorithm Development',
    items: [
      { id: 'packs', label: 'Algorithm Packs', icon: Package },
      { id: 'training', label: 'Model Training', icon: GraduationCap },
      { id: 'models', label: 'Model Library', icon: Box },
      { id: 'studio', label: 'Inference Orchestration', icon: GitBranch },
    ],
  },
  {
    label: 'Operations & Assets',
    items: [
      { id: 'monitor', label: 'Live Monitor', icon: Video },
      { id: 'events', label: 'Events & Hard Examples', icon: TriangleAlert },
      { id: 'media', label: 'Media Library', icon: Film },
      { id: 'reconstruction', label: '3D Reconstruction', icon: Cuboid },
    ],
  },
  {
    label: 'System',
    items: [{ id: 'settings', label: 'Settings', icon: Settings }],
  },
] as const

export function App() {
  const { t } = useI18n()
  const { user, loading, logout } = useAuth()
  const [tab, setTab] = useState('overview')
  const [monitorDepId, setMonitorDepId] = useState<string | undefined>(undefined)
  const [reconstructionEventId, setReconstructionEventId] = useState<string | undefined>(undefined)
  const [streamsFilterDeviceId, setStreamsFilterDeviceId] = useState<string | undefined>(undefined)
  const [mediaSearch, setMediaSearch] = useState<string | undefined>(undefined)
  const [mediaSeekMs, setMediaSeekMs] = useState<number | undefined>(undefined)
  const [trainPackId, setTrainPackId] = useState<string | undefined>(undefined)
  const [trainRecipeId, setTrainRecipeId] = useState<string | undefined>(undefined)
  const [studioModelId, setStudioModelId] = useState<string | undefined>(undefined)
  const [dark, setDark] = useState(() => document.documentElement.classList.contains('dark'))

  useEffect(() => {
    document.documentElement.classList.toggle('dark', dark)
    try {
      localStorage.setItem('framedag_theme', dark ? 'dark' : 'light')
    } catch {
      // ignore storage errors
    }
  }, [dark])

  if (loading) {
    return (
      <div className="flex min-h-screen flex-col items-center justify-center gap-5 bg-page text-foreground">
        <BrandMark className="h-11 w-11 shadow-card rounded-[10px]" />
        <LoadingState label={t('Initializing FrameDAG Studio...')} />
      </div>
    )
  }

  if (!user) {
    return (
      <>
        <LoginPage />
        <Toaster />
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

  const openTrainingWithRecipe = (packId: string, recipeId: string) => {
    setTrainPackId(packId)
    setTrainRecipeId(recipeId)
    setTab('training')
  }

  const openStudioWithModel = (modelId: string) => {
    setStudioModelId(modelId)
    setTab('studio')
  }

  return (
    <div className="flex min-h-screen bg-page text-foreground">
      <aside className="sticky top-0 flex h-screen w-[248px] shrink-0 flex-col border-r border-line bg-page">
        <div className="flex h-16 shrink-0 items-center gap-2.5 border-b border-line px-4">
          <BrandMark className="h-8 w-8 shrink-0 rounded-[9px] shadow-btn" />
          <div className="min-w-0 leading-tight">
            <div className="truncate text-[14px] font-semibold tracking-[-0.015em] text-ink">
              FrameDAG
            </div>
            <div className="truncate text-[10.5px] font-medium tracking-[0.01em] text-ink-3">
              {t('Visual DAG Studio')}
            </div>
          </div>
        </div>

        <div className="mx-3 mt-3 mb-1 flex shrink-0 items-center gap-2 rounded-control bg-surface px-2.5 py-1.5 text-[11px] font-medium text-ink-2 shadow-hairline">
          <span className="relative flex size-1.5">
            <span className="absolute inline-flex size-full rounded-full bg-green opacity-60" />
            <span className="relative inline-flex size-1.5 rounded-full bg-green" />
          </span>
          {t('Local workspace')}
        </div>

        <nav className="flex-1 space-y-4 overflow-y-auto px-3 py-2">
          {NAV_GROUPS.map((group) => (
            <div key={group.label}>
              <div className="mb-1 px-2.5 text-[10px] font-semibold tracking-[0.12em] text-ink-3 uppercase">
                {t(group.label)}
              </div>
              <div className="space-y-0.5">
                {group.items.map((item) => {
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
                      aria-current={active ? 'page' : undefined}
                      className={`group flex w-full items-center gap-2.5 rounded-control px-2.5 py-2 text-left text-[13px] whitespace-nowrap transition-[background-color,color,box-shadow,transform] duration-150 ease-[cubic-bezier(0.23,1,0.32,1)] active:scale-[0.985] ${
                        active
                          ? 'bg-surface font-medium text-ink shadow-btn'
                          : 'text-ink-2 hover:bg-hover hover:text-ink'
                      }`}
                    >
                      <Icon
                        className={`size-4 shrink-0 transition-colors ${
                          active ? 'text-brand-ink' : 'text-ink-3 group-hover:text-ink-2'
                        }`}
                      />
                      <span className="truncate">{t(item.label)}</span>
                    </button>
                  )
                })}
              </div>
            </div>
          ))}
        </nav>

        <div className="shrink-0 space-y-2.5 border-t border-line p-3">
          <LanguageSwitcher className="w-full" />
          <div className="flex items-center gap-2 rounded-control bg-surface px-2.5 py-2 shadow-hairline">
            <span className="flex size-7 shrink-0 items-center justify-center rounded-full bg-field text-[11px] font-semibold text-ink-2 uppercase">
              {user.username.slice(0, 1)}
            </span>
            <div className="min-w-0 flex-1 leading-tight">
              <div className="truncate text-[12px] font-medium text-ink">{user.username}</div>
              <div className="truncate text-[10.5px] text-ink-3">{user.role}</div>
            </div>
            <Button
              variant="ghost"
              size="icon-sm"
              className="size-7 shrink-0 text-ink-2"
              title={dark ? t('Switch to light mode') : t('Switch to dark mode')}
              onClick={() => setDark((d) => !d)}
            >
              {dark ? <Sun className="size-3.5" /> : <Moon className="size-3.5" />}
            </Button>
          </div>
          <Button variant="outline" size="sm" className="w-full justify-center" onClick={() => void logout()}>
            <LogOut className="size-3.5" />
            {t('Sign out')}
          </Button>
        </div>
      </aside>

      <main className="app-main min-w-0 flex-1 overflow-auto">
        <div className="mx-auto w-full max-w-[1600px] p-5 sm:p-6 xl:p-7">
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
          {tab === 'studio' && (
            <PipelineStudioPage
              onDeployed={openMonitor}
              initialModelId={studioModelId}
              onConsumedInitialModel={() => setStudioModelId(undefined)}
            />
          )}
          {tab === 'packs' && <PacksPage onTrainWithRecipe={openTrainingWithRecipe} />}
          {tab === 'training' && (
            <TrainingPage
              initialPackId={trainPackId}
              initialRecipeId={trainRecipeId}
              onNavigate={setTab}
              onUseInInference={openStudioWithModel}
            />
          )}
          {tab === 'monitor' && <LiveMonitorPage initialDeploymentId={monitorDepId} />}
          {tab === 'media' && <MediaAssetsPage initialSearch={mediaSearch} initialSeekMs={mediaSeekMs} />}
          {tab === 'reconstruction' && (
            <ReconstructionPage initialEventId={reconstructionEventId} />
          )}
          {tab === 'models' && <ModelsPage onUseInInference={openStudioWithModel} />}
          {tab === 'events' && <EventsAndDataPage onOpen3D={openReconstruction} onOpenMedia={openMediaForEvent} />}
          {tab === 'settings' && <SettingsPage />}
        </div>
      </main>

      <Toaster />
    </div>
  )
}

export default App
