// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import type { ReactNode } from 'react'

import { cn } from '@/lib/utils'

interface PageHeaderProps {
  title: string
  description?: string
  icon?: ReactNode
  actions?: ReactNode
  className?: string
}

export function PageHeader({ title, description, icon, actions, className }: PageHeaderProps) {
  return (
    <div
      className={cn(
        'flex flex-wrap items-start justify-between gap-4 pb-1 animate-fade-up',
        className,
      )}
    >
      <div className="flex min-w-0 items-start gap-3">
        {icon && (
          <span className="mt-0.5 hidden size-9 shrink-0 items-center justify-center rounded-control bg-surface text-ink-2 shadow-btn sm:flex [&_svg]:size-4">
            {icon}
          </span>
        )}
        <div className="min-w-0 space-y-1">
          <h1 className="text-[22px] leading-tight font-semibold tracking-[-0.02em] text-ink">
            {title}
          </h1>
          {description && (
            <p className="max-w-3xl text-[13px] leading-relaxed text-ink-2 text-pretty">
              {description}
            </p>
          )}
        </div>
      </div>
      {actions && <div className="flex flex-wrap items-center gap-2">{actions}</div>}
    </div>
  )
}
