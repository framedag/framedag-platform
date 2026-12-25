// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import type { ReactNode } from 'react'

import { cn } from '@/lib/utils'

interface StatCardProps {
  label: string
  value: ReactNode
  hint?: ReactNode
  icon?: ReactNode
  className?: string
  tone?: 'default' | 'brand' | 'green' | 'orange'
}

const iconTone: Record<NonNullable<StatCardProps['tone']>, string> = {
  default: 'bg-field text-ink-2',
  brand: 'bg-brand-tint text-brand-ink',
  green: 'bg-green-tint text-green',
  orange: 'bg-orange-tint text-orange',
}

export function StatCard({ label, value, hint, icon, className, tone = 'default' }: StatCardProps) {
  return (
    <div
      className={cn(
        'group flex min-w-0 flex-col gap-2 rounded-card bg-card px-4 py-3.5 shadow-card transition-shadow duration-200 hover:shadow-raised',
        className,
      )}
    >
      <div className="flex items-start justify-between gap-2">
        <span className="text-[11.5px] leading-snug font-medium text-ink-2">{label}</span>
        {icon && (
          <span
            className={cn(
              'flex size-7 shrink-0 items-center justify-center rounded-control shadow-hairline [&_svg]:size-3.5',
              iconTone[tone],
            )}
          >
            {icon}
          </span>
        )}
      </div>
      <div className="text-[25px] leading-none font-semibold tracking-[-0.03em] text-ink tabular-nums">
        {value}
      </div>
      {hint && <p className="text-[11.5px] leading-snug text-ink-3 text-pretty">{hint}</p>}
    </div>
  )
}
