// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

export function BrandMark({ className = 'h-7 w-7' }: { className?: string }) {
  return (
    <svg viewBox="0 0 64 64" className={className} role="img" aria-label="FrameDAG">
      <rect width="64" height="64" rx="14" fill="#18181b" />
      <g
        fill="none"
        stroke="#fafafa"
        strokeWidth="2.6"
        strokeLinecap="round"
        strokeLinejoin="round"
        opacity="0.92"
      >
        <path d="M12 22V14a2 2 0 0 1 2-2h8" />
        <path d="M42 12h8a2 2 0 0 1 2 2v8" />
        <path d="M52 42v8a2 2 0 0 1-2 2h-8" />
        <path d="M22 52h-8a2 2 0 0 1-2-2v-8" />
      </g>
      <g fill="none" stroke="#fafafa" strokeWidth="2.4" strokeLinecap="round" opacity="0.72">
        <path d="M23.4 21.8 39.6 23.6" />
        <path d="M22.1 24.7 29.4 39.1" />
        <path d="M41.2 28.3 34.8 39.8" />
      </g>
      <circle cx="20.5" cy="20.5" r="4.6" fill="#10b981" />
      <circle cx="43.5" cy="24.5" r="4.6" fill="#34d399" />
      <circle cx="32" cy="43.5" r="4.6" fill="#a7f3d0" />
    </svg>
  )
}
