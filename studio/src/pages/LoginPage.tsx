// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useState, type FormEvent } from 'react'
import { KeyRound, Layers, Moon, Radio, ShieldCheck, Sun, Workflow } from 'lucide-react'
import { toast } from 'sonner'
import { BrandMark } from '@/components/BrandMark'
import { LanguageSwitcher } from '@/components/LanguageSwitcher'
import { Button } from '@/components/ui/button'
import { Input } from '@/components/ui/input'
import { Label } from '@/components/ui/label'
import { Tabs, TabsContent, TabsList, TabsTrigger } from '@/components/ui/tabs'
import { useAuth } from '@/lib/auth-context'
import { useI18n } from '@/i18n/I18nContext'

export function LoginPage() {
  const { t } = useI18n()
  const { login, loginWithApiKey } = useAuth()
  const [username, setUsername] = useState('admin')
  const [password, setPassword] = useState('')
  const [apiKey, setApiKey] = useState('')
  const [submitting, setSubmitting] = useState(false)
  const [dark, setDark] = useState(() => document.documentElement.classList.contains('dark'))

  const toggleTheme = () => {
    setDark((current) => {
      const next = !current
      document.documentElement.classList.toggle('dark', next)
      try {
        localStorage.setItem('framedag_theme', next ? 'dark' : 'light')
      } catch {
        // ignore storage errors
      }
      return next
    })
  }

  const handlePasswordSubmit = async (e: FormEvent) => {
    e.preventDefault()
    setSubmitting(true)
    try {
      await login(username, password)
      toast.success(t('Signed in to FrameDAG Studio'))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Sign in failed'))
    } finally {
      setSubmitting(false)
    }
  }

  const handleKeySubmit = async (e: FormEvent) => {
    e.preventDefault()
    if (!apiKey.trim()) return
    setSubmitting(true)
    try {
      await loginWithApiKey(apiKey)
      toast.success(t('Connected using API Key'))
    } catch (err) {
      toast.error(err instanceof Error ? err.message : t('Invalid or revoked API Key'))
    } finally {
      setSubmitting(false)
    }
  }

  const highlights = [
    { icon: Workflow, title: t('Type-safe DAG nodes'), detail: t('Compose frame-level pipelines with typed sockets and live validation') },
    { icon: Layers, title: t('Native & Python operators'), detail: t('Load pluggable operators through the unified FrameDAG SDK') },
    { icon: Radio, title: t('Live inference & event loops'), detail: t('Monitor streams, replay events and curate hard examples') },
  ]

  return (
    <div className="relative flex min-h-screen items-center justify-center bg-page p-4 sm:p-8">
      <div
        aria-hidden="true"
        className="pointer-events-none absolute inset-0 opacity-60"
        style={{
          backgroundImage:
            'radial-gradient(circle at 20% 15%, color-mix(in oklab, var(--brand) 12%, transparent), transparent 42%), radial-gradient(circle at 85% 90%, color-mix(in oklab, var(--green) 10%, transparent), transparent 38%)',
        }}
      />
      <div className="absolute top-4 right-4 z-10 flex items-center gap-2 sm:top-6 sm:right-6">
        <LanguageSwitcher />
        <Button
          variant="outline"
          size="icon-sm"
          className="size-8 rounded-full"
          title={dark ? t('Switch to light mode') : t('Switch to dark mode')}
          aria-label={dark ? t('Switch to light mode') : t('Switch to dark mode')}
          onClick={toggleTheme}
        >
          {dark ? <Sun className="size-3.5" /> : <Moon className="size-3.5" />}
        </Button>
      </div>

      <div className="relative z-10 grid w-full max-w-5xl overflow-hidden rounded-window bg-surface shadow-overlay lg:grid-cols-[1.05fr_1fr]">
        {/* Brand / story panel */}
        <div className="surface-grid relative hidden flex-col justify-between border-r border-line p-9 lg:flex">
          <div className="space-y-8">
            <div className="flex items-center gap-2.5">
              <BrandMark className="h-9 w-9 rounded-[10px] shadow-btn" />
              <div className="leading-tight">
                <div className="text-[14px] font-semibold tracking-[-0.015em] text-ink">FrameDAG</div>
                <div className="text-[10.5px] text-ink-3">{t('Visual DAG Studio')}</div>
              </div>
            </div>

            <div className="space-y-3">
              <span className="inline-flex items-center gap-1.5 rounded-full bg-surface px-2.5 py-1 text-[11px] font-medium text-ink-2 shadow-btn">
                <span className="size-1.5 rounded-full bg-green" />
                {t('Plugin-driven visual DAG orchestration')}
              </span>
              <h1 className="max-w-sm text-[28px] leading-[1.15] font-semibold tracking-[-0.03em] text-ink">
                {t('Build, deploy and observe vision pipelines in one studio.')}
              </h1>
              <p className="max-w-sm text-[13px] leading-relaxed text-ink-2 text-pretty">
                {t(
                  'Frame-level computer vision orchestration with a C++20 execution engine, isolated Python sandbox and pluggable native inference backends.',
                )}
              </p>
            </div>

            <div className="space-y-3">
              {highlights.map((item) => {
                const Icon = item.icon
                return (
                  <div key={item.title} className="flex items-start gap-3">
                    <span className="flex size-8 shrink-0 items-center justify-center rounded-control bg-surface text-ink-2 shadow-btn">
                      <Icon className="size-4" />
                    </span>
                    <div className="min-w-0">
                      <div className="text-[12.5px] font-medium text-ink">{item.title}</div>
                      <div className="text-[11.5px] leading-relaxed text-ink-3">{item.detail}</div>
                    </div>
                  </div>
                )
              })}
            </div>
          </div>

          <div className="flex items-center justify-between border-t border-line pt-5 text-[11px] text-ink-3">
            <span>FrameDAG Platform</span>
            <span className="font-mono">framedag.com</span>
          </div>
        </div>

        {/* Sign-in panel */}
        <div className="flex flex-col justify-center p-6 sm:p-9">
          <div className="mb-7 flex items-center gap-3 lg:hidden">
            <BrandMark className="h-10 w-10 rounded-[11px] shadow-btn" />
            <div>
              <div className="text-[15px] font-semibold tracking-[-0.015em] text-ink">FrameDAG Studio</div>
              <div className="text-[11px] text-ink-3">{t('Frame-level Visual DAG Platform')}</div>
            </div>
          </div>

          <div className="mb-6 space-y-1.5">
            <h2 className="text-[20px] leading-tight font-semibold tracking-[-0.02em] text-ink">
              {t('Welcome back')}
            </h2>
            <p className="text-[13px] leading-relaxed text-ink-2">
              {t('Sign in to manage devices, pipelines and inference deployments.')}
            </p>
          </div>

          <Tabs defaultValue="password" className="w-full">
            <TabsList className="mb-5 grid w-full grid-cols-2">
              <TabsTrigger value="password" className="gap-1.5">
                <ShieldCheck className="h-3.5 w-3.5" />
                {t('Account Sign-in')}
              </TabsTrigger>
              <TabsTrigger value="apikey" className="gap-1.5">
                <KeyRound className="h-3.5 w-3.5" />
                {t('API Key')}
              </TabsTrigger>
            </TabsList>

            <TabsContent value="password">
              <form onSubmit={handlePasswordSubmit} className="space-y-4">
                <div className="space-y-2">
                  <Label htmlFor="username">{t('Username')}</Label>
                  <Input
                    id="username"
                    value={username}
                    onChange={(e) => setUsername(e.target.value)}
                    autoComplete="username"
                    required
                  />
                </div>
                <div className="space-y-2">
                  <Label htmlFor="password">{t('Password')}</Label>
                  <Input
                    id="password"
                    type="password"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                    autoComplete="current-password"
                    placeholder={t('Enter admin password')}
                    required
                  />
                </div>
                <Button type="submit" className="mt-1 w-full" disabled={submitting}>
                  {submitting ? t('Verifying...') : t('Sign in')}
                </Button>
              </form>
            </TabsContent>

            <TabsContent value="apikey">
              <form onSubmit={handleKeySubmit} className="space-y-4">
                <div className="space-y-2">
                  <Label htmlFor="apikey">{t('Prefixed API Key')}</Label>
                  <Input
                    id="apikey"
                    type="password"
                    value={apiKey}
                    onChange={(e) => setApiKey(e.target.value)}
                    placeholder="framedag_sk_..."
                    required
                  />
                </div>
                <p className="rounded-control bg-field px-3 py-2 text-[11.5px] leading-relaxed text-ink-2 text-pretty">
                  {t('Kept in memory for this tab only and validated against least-privilege scopes.')}
                </p>
                <Button type="submit" className="w-full" disabled={submitting}>
                  {submitting ? t('Connecting...') : t('Sign in with Key')}
                </Button>
              </form>
            </TabsContent>
          </Tabs>

          <p className="mt-6 text-center text-[11px] leading-relaxed text-ink-3">
            {t('Frame-level Visual DAG Platform · C++20 visual algorithm orchestration and inference')}
          </p>
        </div>
      </div>
    </div>
  )
}
