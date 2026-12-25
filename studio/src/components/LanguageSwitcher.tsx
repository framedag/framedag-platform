// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { Languages } from 'lucide-react'

import { useI18n, type Locale } from '@/i18n/I18nContext'
import { cn } from '@/lib/utils'

const LOCALES: Array<{ id: Locale; label: string; aria: string }> = [
  { id: 'en', label: 'EN', aria: 'English' },
  { id: 'zh', label: '中文', aria: '简体中文' },
]

export function LanguageSwitcher({ className }: { className?: string }) {
  const { locale, setLocale, t } = useI18n()
  return (
    <div
      className={cn('inline-flex items-center gap-0.5 rounded-md border bg-muted/40 p-0.5', className)}
      role="group"
      aria-label={t('Language')}
    >
      <Languages className="mx-1 size-3.5 text-muted-foreground" aria-hidden="true" />
      {LOCALES.map((item) => (
        <button
          key={item.id}
          type="button"
          lang={item.id === 'zh' ? 'zh-CN' : 'en'}
          aria-label={item.aria}
          aria-pressed={locale === item.id}
          onClick={() => setLocale(item.id)}
          className={cn(
            'rounded px-2 py-0.5 text-[11px] font-medium transition-colors cursor-pointer',
            locale === item.id
              ? 'bg-background text-foreground shadow-xs'
              : 'text-muted-foreground hover:text-foreground',
          )}
        >
          {item.label}
        </button>
      ))}
    </div>
  )
}
