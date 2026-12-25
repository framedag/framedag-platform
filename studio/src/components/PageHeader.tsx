// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import type { ReactNode } from 'react'

import { cn } from '@/lib/utils'

interface PageHeaderProps {
  title: string
  description?: string
  actions?: ReactNode
  className?: string
}

/**
 * Unified page header used by every Studio page.
 *
 * Keeps a consistent left edge, title/description rhythm and max width so the
 * main content gutter stays identical across pages regardless of whether the
 * page has header icons or long descriptions.
 */
export function PageHeader({ title, description, actions, className }: PageHeaderProps) {
  return (
    <div
      className={cn(
        'flex flex-wrap items-start justify-between gap-4 pb-1 animate-fade-up',
        className,
      )}
    >
      <div className="min-w-0 space-y-1">
        <h1 className="text-[22px] leading-tight font-semibold tracking-[-0.02em] text-ink">
          {title}
        </h1>
        {description && (
          <p className="text-[13px] leading-5 text-ink-2 text-pretty">{description}</p>
        )}
      </div>
      {actions && <div className="flex flex-wrap items-center gap-2">{actions}</div>}
    </div>
  )
}
