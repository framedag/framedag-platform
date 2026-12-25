// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import type {
  CameraPosesArtifact,
  ReconstructionPayload,
} from './types'

export interface NormalizedCameraPoses {
  schema: string
  frameIds: number[]
  extrinsics: number[][][]
  intrinsics: number[][][] | null
  imageSize: [number, number] | null
}

export function normalizeReconstructionPayload(
  payload: Record<string, unknown> | null | undefined,
): ReconstructionPayload {
  if (!payload || typeof payload !== 'object') return {}
  const nested = payload.reconstruction
  if (nested && typeof nested === 'object' && !Array.isArray(nested)) {
    return nested as ReconstructionPayload
  }
  return payload as ReconstructionPayload
}

function isMatrix3x4(value: unknown): value is number[][] {
  return (
    Array.isArray(value) &&
    value.length === 3 &&
    value.every((row) => Array.isArray(row) && row.length === 4)
  )
}

function isMatrix3x3(value: unknown): value is number[][] {
  return (
    Array.isArray(value) &&
    value.length === 3 &&
    value.every((row) => Array.isArray(row) && row.length === 3)
  )
}

export function normalizeCameraPoses(
  source: ReconstructionPayload | CameraPosesArtifact | null | undefined,
): NormalizedCameraPoses | null {
  if (!source || typeof source !== 'object') return null
  const raw = source as Record<string, unknown>
  const extremes = raw.extrinsics
  if (!Array.isArray(extremes)) return null
  const extrinsics = extremes.filter(isMatrix3x4)
  if (extrinsics.length === 0) return null
  const intrinsicsRaw = raw.intrinsics
  const intrinsics =
    Array.isArray(intrinsicsRaw) && intrinsicsRaw.every(isMatrix3x3)
      ? (intrinsicsRaw as number[][][])
      : null
  const frameIdsRaw = raw.frameIds ?? raw.frame_ids
  const frameIds = Array.isArray(frameIdsRaw)
    ? frameIdsRaw.map((v) => Number(v)).filter((v) => Number.isFinite(v))
    : extrinsics.map((_, i) => i)
  const sizeRaw = raw.imageSize ?? raw.input_size ?? raw.image_size
  let imageSize: [number, number] | null = null
  if (Array.isArray(sizeRaw) && sizeRaw.length >= 2) {
    const h = Number(sizeRaw[0])
    const w = Number(sizeRaw[1])
    if (Number.isFinite(h) && Number.isFinite(w) && h > 0 && w > 0) {
      imageSize = [h, w]
    }
  }
  return {
    schema: String(raw.schema ?? 'framedag.cameras.v1'),
    frameIds,
    extrinsics,
    intrinsics: intrinsics && intrinsics.length >= extrinsics.length ? intrinsics : null,
    imageSize,
  }
}

// Camera center in world coordinates for an OpenCV world-to-camera
// extrinsic [R|t]: Xc = R * Xw + t => C = -R^T * t.
export function cameraCenterFromExtrinsic(ext: number[][]): [number, number, number] | null {
  if (!isMatrix3x4(ext)) return null
  const tx = ext[0][3]
  const ty = ext[1][3]
  const tz = ext[2][3]
  return [
    -(ext[0][0] * tx + ext[1][0] * ty + ext[2][0] * tz),
    -(ext[0][1] * tx + ext[1][1] * ty + ext[2][1] * tz),
    -(ext[0][2] * tx + ext[1][2] * ty + ext[2][2] * tz),
  ]
}

export function formatNumber(value: number | null | undefined, digits = 2): string {
  if (value === null || value === undefined || !Number.isFinite(value)) return '—'
  return value.toFixed(digits)
}
