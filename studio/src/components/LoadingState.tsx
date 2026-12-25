// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useEffect, useState } from 'react'

import { cn } from '@/lib/utils'

interface LoadingStateProps {
  label?: string
  className?: string
  /** Show a compact inline variant (for cards/toolbars) instead of the full-screen state. */
  compact?: boolean
  /** Hide the elapsed-seconds counter. */
  hideElapsed?: boolean
}

/**
 * Pixel-grid loading state inspired by Beautiful UI's Loading State primitive:
 * a 3×3 grid of pulsing dots, shimmering label text and an elapsed-time readout.
 */
export function LoadingState({
  label = 'Loading',
  className,
  compact = false,
  hideElapsed = false,
}: LoadingStateProps) {
  const [elapsed, setElapsed] = useState(0)

  useEffect(() => {
    if (hideElapsed) return
    const started = performance.now()
    const id = window.setInterval(() => {
      setElapsed((performance.now() - started) / 1000)
    }, 100)
    return () => window.clearInterval(id)
  }, [hideElapsed])

  return (
    <div
      role="status"
      aria-live="polite"
      className={cn(
        'flex items-center gap-2.5',
        compact ? 'justify-start' : 'justify-center',
        className,
      )}
    >
      <span aria-hidden="true" className="pixel-grid grid shrink-0 grid-cols-3 gap-[2px]">
        {Array.from({ length: 9 }).map((_, index) => (
          <span
            key={index}
            className="size-[3.5px] rounded-[1px] bg-ink-2"
            style={{ animationDelay: `${(index % 3) * 90}ms` }}
          />
        ))}
      </span>
      <span className="shimmer-text text-[13px] font-medium whitespace-nowrap">{label}</span>
      {!hideElapsed && (
        <span className="font-mono text-[11.5px] text-ink-3 tabular-nums">
          {elapsed.toFixed(1)}s
        </span>
      )}
    </div>
  )
}
