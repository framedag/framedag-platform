// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { StrictMode } from 'react'
import { createRoot } from 'react-dom/client'
import './index.css'
import App from './App'
import { TooltipProvider } from './components/ui/tooltip'
import { AuthProvider } from './lib/auth-context'
import { I18nProvider } from './i18n/I18nContext'

// Apply the persisted / system theme before the first paint.
try {
  const saved = localStorage.getItem('framedag_theme')
  const prefersDark =
    typeof window.matchMedia === 'function' &&
    window.matchMedia('(prefers-color-scheme: dark)').matches
  if (saved === 'dark' || (!saved && prefersDark)) {
    document.documentElement.classList.add('dark')
  } else if (saved === 'light') {
    document.documentElement.classList.remove('dark')
  }
} catch {
  // ignore storage errors
}

createRoot(document.getElementById('root')!).render(
  <StrictMode>
    <I18nProvider>
      <TooltipProvider delayDuration={200}>
        <AuthProvider>
          <App />
        </AuthProvider>
      </TooltipProvider>
    </I18nProvider>
  </StrictMode>,
)
