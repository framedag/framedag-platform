// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import type { ReactNode } from 'react'

import { cn } from '@/lib/utils'

interface EmptyStateProps {
  icon?: ReactNode
  title: string
  description?: string
  action?: ReactNode
  className?: string
  compact?: boolean
}

export function EmptyState({
  icon,
  title,
  description,
  action,
  className,
  compact = false,
}: EmptyStateProps) {
  return (
    <div
      className={cn(
        'flex flex-col items-center justify-center gap-3 rounded-card border border-dashed border-line-strong/70 bg-canvas/50 px-6 text-center',
        compact ? 'py-6' : 'py-10',
        className,
      )}
    >
      {icon && (
        <span className="flex size-10 items-center justify-center rounded-control bg-surface text-ink-2 shadow-btn [&_svg]:size-4">
          {icon}
        </span>
      )}
      <div className="max-w-sm space-y-1">
        <div className="text-[13px] font-medium text-ink">{title}</div>
        {description && (
          <p className="text-xs leading-relaxed text-ink-2 text-pretty">{description}</p>
        )}
      </div>
      {action}
    </div>
  )
}
