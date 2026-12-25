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
      className={cn(
        'inline-flex items-center gap-0.5 rounded-full bg-field p-0.5 shadow-hairline',
        className,
      )}
      role="group"
      aria-label={t('Language')}
    >
      <Languages className="mx-1 size-3 text-ink-3" aria-hidden="true" />
      {LOCALES.map((item) => (
        <button
          key={item.id}
          type="button"
          lang={item.id === 'zh' ? 'zh-CN' : 'en'}
          aria-label={item.aria}
          aria-pressed={locale === item.id}
          onClick={() => setLocale(item.id)}
          className={cn(
            'flex-1 rounded-full px-2.5 py-1 text-[11px] font-medium whitespace-nowrap transition-[background-color,color,box-shadow] duration-150 cursor-pointer outline-none focus-visible:ring-2 focus-visible:ring-brand/30',
            locale === item.id
              ? 'bg-surface text-ink shadow-btn'
              : 'text-ink-3 hover:text-ink',
          )}
        >
          {item.label}
        </button>
      ))}
    </div>
  )
}
