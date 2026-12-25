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
