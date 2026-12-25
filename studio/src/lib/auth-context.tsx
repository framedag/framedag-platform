// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { createContext, useContext, useEffect, useState, type ReactNode } from 'react'
import {
  fetchAuthConfig,
  loginWithPassword,
  logout as apiLogout,
  setAccessToken,
  setUnauthorizedHandler,
  tryRefreshToken,
} from './api'
import type { AuthConfig, AuthUser } from './types'

interface AuthCtx {
  user: AuthUser | null
  config: AuthConfig | null
  loading: boolean
  login: (username: string, password: string) => Promise<void>
  loginWithApiKey: (key: string) => Promise<void>
  logout: () => Promise<void>
  hasScope: (scope: string) => boolean
}

const AuthContext = createContext<AuthCtx | null>(null)

export function AuthProvider({ children }: { children: ReactNode }) {
  const [user, setUser] = useState<AuthUser | null>(null)
  const [config, setConfig] = useState<AuthConfig | null>(null)
  const [loading, setLoading] = useState(true)

  useEffect(() => {
    setUnauthorizedHandler(() => setUser(null))
    void (async () => {
      try {
        const cfg = await fetchAuthConfig()
        setConfig(cfg)
      } catch {
        // ignore
      }
      const ref = await tryRefreshToken()
      if (ref) setUser(ref.user)
      setLoading(false)
    })()
    return () => setUnauthorizedHandler(null)
  }, [])

  const login = async (username: string, password: string) => {
    const res = await loginWithPassword(username, password)
    setUser(res.user)
  }

  const loginWithApiKey = async (key: string) => {
    setAccessToken(key.trim())
    const { fetchMe } = await import('./api')
    const me = await fetchMe()
    setUser(me)
  }

  const logout = async () => {
    await apiLogout()
    setUser(null)
  }

  const hasScope = (scope: string) => {
    if (!user) return false
    if (user.role === 'admin') return true
    return user.scopes.includes('*') || user.scopes.includes(scope)
  }

  return (
    <AuthContext.Provider value={{ user, config, loading, login, loginWithApiKey, logout, hasScope }}>
      {children}
    </AuthContext.Provider>
  )
}

export function useAuth(): AuthCtx {
  const ctx = useContext(AuthContext)
  if (!ctx) throw new Error('useAuth must be used inside AuthProvider')
  return ctx
}
