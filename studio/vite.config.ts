// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { defineConfig } from 'vite'
import react from '@vitejs/plugin-react'
import tailwindcss from '@tailwindcss/vite'
import path from 'node:path'

export default defineConfig({
  plugins: [react(), tailwindcss()],
  resolve: {
    alias: {
      '@': path.resolve(import.meta.dirname, './src'),
    },
  },
  server: {
    port: 5174,
    proxy: {
      '/framedag-api': {
        target: 'http://127.0.0.1:4000',
        changeOrigin: true,
        ws: true,
        rewrite: (p) => p.replace(/^\/framedag-api/, ''),
        cookiePathRewrite: {
          '/v1/auth': '/framedag-api/v1/auth',
        },
      },
    },
  },
})
