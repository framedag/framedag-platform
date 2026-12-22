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
      '/vision-api': {
        target: 'http://127.0.0.1:4000',
        changeOrigin: true,
        ws: true,
        rewrite: (p) => p.replace(/^\/vision-api/, ''),
        cookiePathRewrite: {
          '/v1/auth': '/vision-api/v1/auth',
        },
      },
    },
  },
})
