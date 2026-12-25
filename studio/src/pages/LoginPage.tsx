// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useState, type FormEvent } from 'react'
import { KeyRound, ShieldCheck } from 'lucide-react'
import { toast } from 'sonner'
import { BrandMark } from '@/components/BrandMark'
import { LanguageSwitcher } from '@/components/LanguageSwitcher'
import { Button } from '@/components/ui/button'
import { Card, CardContent, CardDescription, CardHeader, CardTitle } from '@/components/ui/card'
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

  return (
    <div className="relative min-h-screen flex items-center justify-center bg-muted/40 p-4">
      <LanguageSwitcher className="absolute right-4 top-4" />
      <Card className="w-full max-w-md shadow-sm">
        <CardHeader className="space-y-3 text-center">
          <BrandMark className="mx-auto h-12 w-12" />
          <div>
            <CardTitle className="text-xl tracking-tight">FrameDAG Studio</CardTitle>
            <CardDescription className="mt-1">
              {t('Frame-level Visual DAG Platform · C++20 visual algorithm orchestration and inference')}
            </CardDescription>
          </div>
        </CardHeader>
        <CardContent>
          <Tabs defaultValue="password" className="w-full">
            <TabsList className="grid w-full grid-cols-2 mb-4">
              <TabsTrigger value="password" className="gap-1.5">
                <ShieldCheck className="h-3.5 w-3.5" />
                {t('Account Sign-in')}
              </TabsTrigger>
              <TabsTrigger value="apikey" className="gap-1.5">
                <KeyRound className="h-3.5 w-3.5" />
                API Key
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
                <Button type="submit" className="w-full" disabled={submitting}>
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
                <p className="text-xs text-muted-foreground">
                  {t('Kept in memory for this tab only and validated against least-privilege scopes.')}
                </p>
                <Button type="submit" className="w-full" disabled={submitting}>
                  {submitting ? t('Connecting...') : t('Sign in with Key')}
                </Button>
              </form>
            </TabsContent>
          </Tabs>
        </CardContent>
      </Card>
    </div>
  )
}
