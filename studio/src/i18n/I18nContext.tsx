// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useState,
  type ReactNode,
} from 'react'

import { zh } from './zh'

export type Locale = 'en' | 'zh'

const STORAGE_KEY = 'framedag_locale'

interface I18nContextValue {
  locale: Locale
  localeTag: string
  setLocale: (locale: Locale) => void
  t: (key: string, params?: Record<string, string | number>) => string
  formatNumber: (value: number, options?: Intl.NumberFormatOptions) => string
  formatDate: (value: number | string | Date, options?: Intl.DateTimeFormatOptions) => string
  formatTime: (value: number | string | Date, options?: Intl.DateTimeFormatOptions) => string
  formatDateTime: (value: number | string | Date, options?: Intl.DateTimeFormatOptions) => string
}

const I18nContext = createContext<I18nContextValue | null>(null)

function loadLocale(): Locale {
  try {
    const saved = localStorage.getItem(STORAGE_KEY)
    if (saved === 'zh' || saved === 'en') return saved
  } catch {
    // ignore storage errors
  }
  return 'en'
}

function interpolate(template: string, params?: Record<string, string | number>): string {
  if (!params) return template
  return template.replace(/\{(\w+)\}/g, (_, name: string) =>
    Object.prototype.hasOwnProperty.call(params, name) ? String(params[name]) : `{${name}}`,
  )
}

export function I18nProvider({ children }: { children: ReactNode }) {
  const [locale, setLocaleState] = useState<Locale>(loadLocale)
  useEffect(() => {
    document.documentElement.lang = locale === 'zh' ? 'zh-CN' : 'en'
    try {
      localStorage.setItem(STORAGE_KEY, locale)
    } catch {
      // ignore storage errors
    }
  }, [locale])

  const setLocale = useCallback((next: Locale) => {
    setLocaleState(next)
  }, [])

  const localeTag = locale === 'zh' ? 'zh-CN' : 'en-US'

  const t = useCallback(
    (key: string, params?: Record<string, string | number>) => {
      const template = locale === 'zh' ? (zh[key] ?? key) : key
      return interpolate(template, params)
    },
    [locale],
  )

  const value = useMemo<I18nContextValue>(() => {
    const toDate = (value: number | string | Date) => (value instanceof Date ? value : new Date(value))
    const formatDate = (value: number | string | Date, options?: Intl.DateTimeFormatOptions) =>
      toDate(value).toLocaleDateString(localeTag, options)
    const formatTime = (value: number | string | Date, options?: Intl.DateTimeFormatOptions) =>
      toDate(value).toLocaleTimeString(localeTag, options)
    const formatDateTime = (value: number | string | Date, options?: Intl.DateTimeFormatOptions) =>
      toDate(value).toLocaleString(localeTag, options)
    const formatNumber = (value: number, options?: Intl.NumberFormatOptions) =>
      Number.isFinite(value)
        ? value.toLocaleString(localeTag, options)
        : '0'
    return {
      locale,
      localeTag,
      setLocale,
      t,
      formatNumber,
      formatDate,
      formatTime,
      formatDateTime,
    }
  }, [locale, localeTag, setLocale, t])

  return <I18nContext.Provider value={value}>{children}</I18nContext.Provider>
}

export function useI18n(): I18nContextValue {
  const ctx = useContext(I18nContext)
  if (!ctx) throw new Error('useI18n must be used within I18nProvider')
  return ctx
}
