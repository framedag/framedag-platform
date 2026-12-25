// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import { useState } from 'react'
import { Check, Copy } from 'lucide-react'
import { toast } from 'sonner'

import { Button } from '@/components/ui/button'
import { Tooltip, TooltipContent, TooltipTrigger } from '@/components/ui/tooltip'
import { useI18n } from '@/i18n/I18nContext'
import { copyToClipboard } from '@/lib/utils'

interface CopyButtonProps {
  value: string
  label?: string
  className?: string
  size?: 'sm' | 'icon-sm'
}

export function CopyButton({ value, label, className, size = 'icon-sm' }: CopyButtonProps) {
  const { t } = useI18n()
  const [copied, setCopied] = useState(false)
  const effectiveLabel = label ?? t('Copy')

  const handleCopy = async () => {
    const ok = await copyToClipboard(value)
    if (ok) {
      setCopied(true)
      toast.success(t('Copied to clipboard'))
      setTimeout(() => setCopied(false), 1500)
    } else {
      toast.error(t('Copy failed'))
    }
  }

  return (
    <Tooltip>
      <TooltipTrigger asChild>
        <Button
          type="button"
          variant="ghost"
          size={size}
          onClick={handleCopy}
          className={className}
          aria-label={effectiveLabel}
        >
          {copied ? <Check className="size-3.5 text-emerald-600 dark:text-emerald-400" /> : <Copy className="size-3.5" />}
          {size === 'sm' && <span>{copied ? t('Copied') : effectiveLabel}</span>}
        </Button>
      </TooltipTrigger>
      <TooltipContent>{effectiveLabel}</TooltipContent>
    </Tooltip>
  )
}
