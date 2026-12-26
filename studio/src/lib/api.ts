// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

import type {
  ActivationPolicyInfo,
  ApiKeyInfo,
  AuditLogEntry,
  AuthConfig,
  AuthUser,
  DagSpec,
  DatasetInfo,
  DatasetVersionInfo,
  DebugFrameResponse,
  DeploymentInfo,
  DeviceChannelInfo,
  DeviceInfo,
  DeviceScanSession,
  DiscoveredDevice,
  Gb28181Info,
  HardExampleInfo,
  ModelBenchmark,
  ModelInfo,
  ModelLineageInfo,
  EvaluationInfo,
  OperatorDescriptor,
  OverviewStats,
  PackInfo,
  PackRecipeInfo,
  PipelineInfo,
  CustomOperatorInfo,
  PolicySimResult,
  StreamInfo,
  StreamProbeResult,
  FramedagSettings,
  FramedagSessionInfo,
  FramedagMediaStreamInfo,
  TriggerLogEntry,
  FrameDAGEventInfo,
  TrainingAlgorithmInfo,
  TrainingJobInfo,
  TrainingMetricsHistory,
  EventFilters,
  EventStats,
  EventSubscriptionInfo,
  EventDeliveryInfo,
  WorkerInfo,
  MediaRecordingInfo,
  MediaAssetInfo,
  MediaEventMarker,
  MediaPlaybackInfo,
  MediaClipJob,
} from './types'

const API_BASE = '/framedag-api'

let memoryAccessToken: string | null = null
let onUnauthorized: (() => void) | null = null

export function setAccessToken(token: string | null) {
  memoryAccessToken = token
}

export function getAccessToken(): string | null {
  return memoryAccessToken
}

export function setUnauthorizedHandler(fn: (() => void) | null) {
  onUnauthorized = fn
}

export function buildOverlayWsUrl(deploymentId: string): string {
  const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:'
  const tok = memoryAccessToken ? `?token=${encodeURIComponent(memoryAccessToken)}` : ''
  return `${proto}//${window.location.host}${API_BASE}/v1/ws/deployments/${encodeURIComponent(deploymentId)}/overlay${tok}`
}

async function rawFetch(path: string, init: RequestInit = {}, retryRefresh = true): Promise<Response> {
  const headers = new Headers(init.headers)
  if (memoryAccessToken && !headers.has('Authorization')) {
    headers.set('Authorization', `Bearer ${memoryAccessToken}`)
  }
  if (init.body && typeof init.body === 'string' && !headers.has('Content-Type')) {
    headers.set('Content-Type', 'application/json')
  }
  const res = await fetch(`${API_BASE}${path}`, {
    ...init,
    headers,
    credentials: 'include',
  })
  if (res.status === 401 && retryRefresh && !path.startsWith('/v1/auth/')) {
    const refreshed = await tryRefreshToken()
    if (refreshed) {
      return rawFetch(path, init, false)
    }
    onUnauthorized?.()
  }
  return res
}

async function requestJson<T>(path: string, init: RequestInit = {}): Promise<T> {
  const res = await rawFetch(path, init)
  if (!res.ok) {
    let msg = `${res.status} ${res.statusText}`
    try {
      const data = (await res.json()) as { error?: string; detail?: string }
      msg = data.detail ? `${data.error ?? 'error'}: ${data.detail}` : data.error ?? msg
    } catch {
      // ignore parse error
    }
    throw new Error(msg)
  }
  return (await res.json()) as T
}

export async function fetchAuthConfig(): Promise<AuthConfig> {
  return requestJson<AuthConfig>('/v1/auth/config')
}

export async function loginWithPassword(
  username: string,
  password: string,
): Promise<{ accessToken: string; user: AuthUser }> {
  const data = await requestJson<{ accessToken: string; user: AuthUser }>('/v1/auth/login', {
    method: 'POST',
    body: JSON.stringify({ username, password }),
  })
  memoryAccessToken = data.accessToken
  return data
}

export async function tryRefreshToken(): Promise<{ accessToken: string; user: AuthUser } | null> {
  try {
    const res = await fetch(`${API_BASE}/v1/auth/refresh`, {
      method: 'POST',
      credentials: 'include',
      headers: { 'Content-Type': 'application/json' },
      body: '{}',
    })
    if (!res.ok) return null
    const data = (await res.json()) as { accessToken: string; user: AuthUser }
    memoryAccessToken = data.accessToken
    return data
  } catch {
    return null
  }
}

export async function logout(): Promise<void> {
  try {
    await fetch(`${API_BASE}/v1/auth/logout`, {
      method: 'POST',
      credentials: 'include',
    })
  } finally {
    memoryAccessToken = null
  }
}

export async function fetchMe(): Promise<AuthUser> {
  const data = await requestJson<{
    subject: string
    role: string
    scopes: string[]
  }>('/v1/auth/me')
  return {
    id: data.subject,
    username: data.subject,
    role: data.role,
    scopes: data.scopes,
  }
}

export async function fetchOverview(): Promise<{ stats: OverviewStats; workers: number }> {
  return requestJson('/v1/overview')
}

export async function fetchMetricsText(): Promise<string> {
  const res = await rawFetch('/metrics')
  return res.text()
}

export async function fetchWorkers(): Promise<WorkerInfo[]> {
  const d = await requestJson<{ workers: WorkerInfo[] }>('/v1/workers')
  return d.workers
}

export async function fetchOperators(): Promise<OperatorDescriptor[]> {
  const d = await requestJson<{ operators: OperatorDescriptor[] }>('/v1/operators')
  return d.operators
}

export async function fetchDatasets(): Promise<DatasetInfo[]> {
  const d = await requestJson<{ datasets: DatasetInfo[] }>('/v1/datasets')
  return d.datasets
}

export async function fetchDataset(id: string): Promise<DatasetInfo> {
  return requestJson(`/v1/datasets/${encodeURIComponent(id)}`)
}

export async function createDataset(payload: {
  name: string
  description?: string
  task?: string
  labels: string[]
  samples: Array<{ label: string; imageBase64: string }>
}): Promise<DatasetInfo> {
  return requestJson('/v1/datasets', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function deleteDataset(id: string): Promise<void> {
  await requestJson(`/v1/datasets/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function fetchDatasetVersions(datasetId: string): Promise<DatasetVersionInfo[]> {
  const d = await requestJson<{ versions: DatasetVersionInfo[] }>(
    `/v1/datasets/${encodeURIComponent(datasetId)}/versions`,
  )
  return d.versions
}

export async function fetchDatasetVersion(
  datasetId: string,
  versionId: string,
): Promise<DatasetVersionInfo> {
  return requestJson(
    `/v1/datasets/${encodeURIComponent(datasetId)}/versions/${encodeURIComponent(versionId)}`,
  )
}

export async function createDatasetVersion(
  datasetId: string,
  payload: {
    copyFromVersionId?: string
    note?: string
    source?: string
    labels?: string[]
  } = {},
): Promise<DatasetVersionInfo> {
  return requestJson(`/v1/datasets/${encodeURIComponent(datasetId)}/versions`, {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function freezeDatasetVersion(
  datasetId: string,
  versionId: string,
): Promise<DatasetVersionInfo> {
  return requestJson(
    `/v1/datasets/${encodeURIComponent(datasetId)}/versions/${encodeURIComponent(versionId)}/freeze`,
    { method: 'POST', body: JSON.stringify({}) },
  )
}

export async function importEventsToDatasetVersion(
  datasetId: string,
  versionId: string,
  payload: {
    eventIds?: string[]
    hardExampleIds?: string[]
    evaluationId?: string
    sampleIds?: string[]
    label?: string
  },
): Promise<{ version: DatasetVersionInfo; imported: number; errors: Array<Record<string, unknown>> }> {
  return requestJson(
    `/v1/datasets/${encodeURIComponent(datasetId)}/versions/${encodeURIComponent(versionId)}/import-events`,
    { method: 'POST', body: JSON.stringify(payload) },
  )
}

export async function importDatasetArchive(payload: {
  id?: string
  name: string
  description?: string
  task?: string
  format?: string
  archiveBase64?: string
  localPath?: string
  note?: string
}): Promise<{ dataset: DatasetInfo; version: DatasetVersionInfo; stats: Record<string, unknown> } & DatasetInfo> {
  return requestJson('/v1/datasets/import-archive', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fetchDatasetSampleImageBlobUrl(
  datasetId: string,
  versionId: string,
  sampleId: string,
): Promise<string> {
  const res = await rawFetch(
    `/v1/datasets/${encodeURIComponent(datasetId)}/versions/${encodeURIComponent(versionId)}/samples/${encodeURIComponent(sampleId)}/image`,
  )
  if (!res.ok) {
    throw new Error(`${res.status} ${res.statusText}`)
  }
  const blob = await res.blob()
  return URL.createObjectURL(blob)
}

export async function fetchPacks(): Promise<PackInfo[]> {
  const d = await requestJson<{ packs: PackInfo[] }>('/v1/packs')
  return d.packs
}

export async function fetchPack(id: string): Promise<PackInfo> {
  return requestJson(`/v1/packs/${encodeURIComponent(id)}`)
}

export async function fetchPackRecipes(): Promise<PackRecipeInfo[]> {
  const d = await requestJson<{ recipes: PackRecipeInfo[] }>('/v1/packs/recipes')
  return d.recipes
}

export async function installPack(payload: {
  localPath?: string
  archiveBase64?: string
  link?: boolean
  syncEnv?: boolean
}): Promise<PackInfo> {
  return requestJson('/v1/packs/install', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function syncPackEnv(id: string): Promise<PackInfo> {
  return requestJson(`/v1/packs/${encodeURIComponent(id)}/sync-env`, {
    method: 'POST',
    body: JSON.stringify({}),
  })
}

export async function setPackEnabled(id: string, enabled: boolean): Promise<PackInfo> {
  return requestJson(`/v1/packs/${encodeURIComponent(id)}`, {
    method: 'PATCH',
    body: JSON.stringify({ enabled }),
  })
}

export async function deletePack(id: string): Promise<void> {
  await requestJson(`/v1/packs/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function fetchTrainingJobs(): Promise<TrainingJobInfo[]> {
  const d = await requestJson<{ jobs: TrainingJobInfo[] }>('/v1/training-jobs')
  return d.jobs
}

export async function fetchTrainingJob(id: string): Promise<TrainingJobInfo> {
  return requestJson(`/v1/training-jobs/${encodeURIComponent(id)}`)
}

export async function fetchTrainingArtifacts(
  id: string,
): Promise<{ id: string; outputDir: string; artifacts: Array<{ name: string; sizeBytes: number }> }> {
  return requestJson(`/v1/training-jobs/${encodeURIComponent(id)}/artifacts`)
}

export async function fetchTrainingMetricsHistory(id: string): Promise<TrainingMetricsHistory> {
  return requestJson(`/v1/training-jobs/${encodeURIComponent(id)}/metrics-history`)
}

export async function fetchTrainingAlgorithms(): Promise<TrainingAlgorithmInfo[]> {
  const d = await requestJson<{ algorithms: TrainingAlgorithmInfo[] }>('/v1/training-algorithms')
  return d.algorithms
}

export async function saveTrainingAlgorithm(payload: {
  id: string
  name: string
  description?: string
  task?: string
  framework?: string
  runtime?: string
  version?: string
  source: string
  configSchema: unknown[]
}): Promise<TrainingAlgorithmInfo> {
  return requestJson('/v1/training-algorithms', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function deleteTrainingAlgorithm(id: string): Promise<void> {
  await requestJson(`/v1/training-algorithms/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function createTrainingJob(payload: {
  name: string
  datasetId: string
  datasetVersionId?: string
  experimentId?: string
  packId?: string
  recipeId?: string
  exportTargets?: string[]
  autoExport?: boolean
  algorithmId?: string
  config: Record<string, unknown>
  workflow?: Record<string, unknown>
  modelName?: string
  trainerRuntime?: string
}): Promise<TrainingJobInfo> {
  return requestJson('/v1/training-jobs', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function cancelTrainingJob(id: string): Promise<TrainingJobInfo> {
  return requestJson(`/v1/training-jobs/${encodeURIComponent(id)}/cancel`, {
    method: 'POST',
    body: JSON.stringify({}),
  })
}

export async function fetchCustomOperators(): Promise<CustomOperatorInfo[]> {
  const d = await requestJson<{ customOperators: CustomOperatorInfo[] }>('/v1/custom-operators')
  return d.customOperators
}

export async function saveCustomOperator(payload: {
  id: string
  name?: string
  description?: string
  source: string
}): Promise<CustomOperatorInfo> {
  return requestJson('/v1/custom-operators', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function deleteCustomOperator(id: string): Promise<void> {
  await requestJson(`/v1/custom-operators/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function fetchPipelines(): Promise<PipelineInfo[]> {
  const d = await requestJson<{ pipelines: PipelineInfo[] }>('/v1/pipelines')
  return d.pipelines
}

export async function createPipeline(payload: {
  id?: string
  name: string
  description?: string
  dag: DagSpec
}): Promise<PipelineInfo> {
  return requestJson('/v1/pipelines', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function updatePipeline(
  id: string,
  payload: { name: string; description?: string; dag: DagSpec; note?: string },
): Promise<PipelineInfo> {
  return requestJson(`/v1/pipelines/${encodeURIComponent(id)}`, {
    method: 'PUT',
    body: JSON.stringify(payload),
  })
}

export async function deletePipeline(id: string): Promise<void> {
  await requestJson(`/v1/pipelines/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export interface PipelineVersionInfo {
  id: string
  pipelineId: string
  version: number
  dag: DagSpec
  note: string
  createdAt: number
}

export async function fetchPipelineVersions(pipelineId: string): Promise<PipelineVersionInfo[]> {
  const d = await requestJson<{ versions: PipelineVersionInfo[] }>(
    `/v1/pipelines/${encodeURIComponent(pipelineId)}/versions`,
  )
  return d.versions
}

export async function fetchEvaluations(): Promise<EvaluationInfo[]> {
  const d = await requestJson<{ evaluations: EvaluationInfo[] }>('/v1/evaluations')
  return d.evaluations
}

export async function fetchEvaluation(id: string): Promise<EvaluationInfo> {
  return requestJson(`/v1/evaluations/${encodeURIComponent(id)}`)
}

export async function createEvaluation(payload: {
  name?: string
  targetType?: 'pipeline_version' | 'pipeline'
  pipelineId: string
  pipelineVersionId?: string
  datasetId: string
  datasetVersionId?: string
  split?: string
}): Promise<EvaluationInfo> {
  return requestJson('/v1/evaluations', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function cancelEvaluation(id: string): Promise<EvaluationInfo> {
  return requestJson(`/v1/evaluations/${encodeURIComponent(id)}/cancel`, {
    method: 'POST',
    body: JSON.stringify({}),
  })
}

export async function debugPipelineFrame(
  pipelineId: string,
  dag: DagSpec,
  imageBase64?: string,
  executionProfile?: string,
): Promise<DebugFrameResponse> {
  const payload: Record<string, unknown> = { dag }
  if (imageBase64) payload.imageBase64 = imageBase64
  if (executionProfile) payload.executionProfile = executionProfile
  return requestJson(`/v1/pipelines/${encodeURIComponent(pipelineId)}/debug-frame`, {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fetchModels(): Promise<ModelInfo[]> {
  const d = await requestJson<{ models: ModelInfo[] }>('/v1/models')
  return d.models
}

export async function uploadModel(payload: {
  name: string
  version?: string
  task: string
  framework?: string
  runtime?: string
  device?: string
  precision?: string
  backendOptions?: Record<string, unknown>
  labels?: string[]
  contentBase64: string
}): Promise<ModelInfo> {
  return requestJson('/v1/models', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function deleteModel(id: string): Promise<void> {
  await requestJson(`/v1/models/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function setModelStage(
  id: string,
  stage: 'candidate' | 'validated' | 'production' | 'archived',
  reason?: string,
): Promise<ModelInfo> {
  return requestJson(`/v1/models/${encodeURIComponent(id)}/stage`, {
    method: 'POST',
    body: JSON.stringify(reason ? { stage, reason } : { stage }),
  })
}

export async function rollbackModel(id: string, reason?: string): Promise<ModelInfo> {
  return requestJson(`/v1/models/${encodeURIComponent(id)}/rollback`, {
    method: 'POST',
    body: JSON.stringify(reason ? { reason } : {}),
  })
}

export async function fetchModelLineage(id: string): Promise<ModelLineageInfo> {
  return requestJson(`/v1/models/${encodeURIComponent(id)}/lineage`)
}

export async function benchmarkModel(
  id: string,
  params: { backend: string; inputWidth: number; inputHeight: number; warmupRuns: number; benchmarkRuns: number },
): Promise<ModelBenchmark> {
  return requestJson(`/v1/models/${encodeURIComponent(id)}/benchmark`, {
    method: 'POST',
    body: JSON.stringify(params),
  })
}

export async function fetchDeployments(): Promise<DeploymentInfo[]> {
  const d = await requestJson<{ deployments: DeploymentInfo[] }>('/v1/deployments')
  return d.deployments
}

export function buildStreamPreviewWsUrl(streamId: string): string {
  const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:'
  const tok = memoryAccessToken ? `?token=${encodeURIComponent(memoryAccessToken)}` : ''
  return `${proto}//${window.location.host}${API_BASE}/v1/ws/streams/${encodeURIComponent(streamId)}/preview${tok}`
}

export async function createDeployment(payload: {
  pipelineId: string
  pipelineVersionId?: string
  name: string
  streamId?: string
  inputs?: { name: string; streamId: string }[]
  policyId?: string
  executionProfile?: string
  autoStart?: boolean
}): Promise<DeploymentInfo> {
  return requestJson('/v1/deployments', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function startDeployment(id: string): Promise<DeploymentInfo> {
  return requestJson(`/v1/deployments/${encodeURIComponent(id)}/start`, { method: 'POST' })
}

export async function stopDeployment(id: string): Promise<DeploymentInfo> {
  return requestJson(`/v1/deployments/${encodeURIComponent(id)}/stop`, { method: 'POST' })
}

export async function deleteDeployment(id: string): Promise<void> {
  await requestJson(`/v1/deployments/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function patchDeploymentNode(
  deploymentId: string,
  nodeId: string,
  patch: Record<string, unknown>,
): Promise<{ ok: boolean; liveUpdated: boolean; detail: string; deployment: DeploymentInfo }> {
  return requestJson(
    `/v1/deployments/${encodeURIComponent(deploymentId)}/nodes/${encodeURIComponent(nodeId)}`,
    {
      method: 'PATCH',
      body: JSON.stringify(patch),
    },
  )
}

export async function bindDeploymentPolicy(
  deploymentId: string,
  policyId: string,
  streamId?: string,
): Promise<DeploymentInfo> {
  return requestJson(`/v1/deployments/${encodeURIComponent(deploymentId)}/policy`, {
    method: 'PATCH',
    body: JSON.stringify(streamId ? { policyId, streamId } : { policyId }),
  })
}

export async function setDeploymentOverride(
  deploymentId: string,
  mode: 'force_on' | 'suppress' | 'clear',
  durationSec = 1800,
): Promise<DeploymentInfo> {
  return requestJson(`/v1/deployments/${encodeURIComponent(deploymentId)}/override`, {
    method: 'POST',
    body: JSON.stringify({ mode, durationSec }),
  })
}

// Streams Management
export async function fetchStreams(): Promise<StreamInfo[]> {
  const d = await requestJson<{ streams: StreamInfo[] }>('/v1/streams')
  return d.streams
}

export async function createStream(payload: Record<string, unknown>): Promise<StreamInfo> {
  return requestJson('/v1/streams', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fetchFramedagSettings(): Promise<FramedagSettings> {
  return requestJson('/v1/settings/framedag')
}

export async function updateFramedagSettings(payload: {
  enabled?: boolean
  managementUrl?: string
  apiKey?: string
  clearApiKey?: boolean
  requestTimeoutMs?: number
}): Promise<FramedagSettings> {
  return requestJson('/v1/settings/framedag', {
    method: 'PUT',
    body: JSON.stringify(payload),
  })
}

export async function testFramedagConnection(payload: {
  managementUrl?: string
  apiKey?: string
} = {}): Promise<{
  ok: boolean
  error?: string
  detail?: string
  sessionsAccessible?: boolean
  version?: string
}> {
  return requestJson('/v1/framedag/test-connection', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fetchFramedagSessions(): Promise<FramedagSessionInfo[]> {
  const d = await requestJson<{ sessions: Array<Record<string, unknown>> }>('/v1/framedag/sessions')
  return (d.sessions ?? []).map((s) => ({
    id: String(s._id ?? s.id ?? ''),
    name: typeof s.name === 'string' ? s.name : undefined,
    endpointCount: typeof s.endpointCount === 'number' ? s.endpointCount : undefined,
  })).filter((s) => s.id)
}

export async function fetchFramedagMediaStreams(sessionId: string): Promise<FramedagMediaStreamInfo[]> {
  const d = await requestJson<{ mediaStreams: Array<Record<string, unknown>> }>(
    `/v1/framedag/sessions/${encodeURIComponent(sessionId)}/media-streams`,
  )
  return (d.mediaStreams ?? [])
    .map((s) => ({
      id: String(s.id ?? ''),
      type: typeof s.type === 'string' ? s.type : undefined,
      info: typeof s.info === 'object' && s.info ? (s.info as Record<string, unknown>) : undefined,
      media: typeof s.media === 'object' && s.media ? (s.media as FramedagMediaStreamInfo['media']) : undefined,
    }))
    .filter((s) => s.id)
}

export async function importFramedagLocalVideo(payload: {
  name?: string
  filename: string
  contentBase64: string
  workerId?: string
  transportProtocol?: string
  id?: string
  autoStart?: boolean
}): Promise<{
  id: string
  stream: StreamInfo
  sessionId: string
  streamingInId: string
  mediaStreamId: string
  createdSession: boolean
}> {
  return requestJson('/v1/framedag/local-video', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function updateStream(id: string, payload: Record<string, unknown>): Promise<StreamInfo> {
  return requestJson(`/v1/streams/${encodeURIComponent(id)}`, {
    method: 'PUT',
    body: JSON.stringify(payload),
  })
}

export async function deleteStream(id: string): Promise<void> {
  await requestJson(`/v1/streams/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function probeStream(id: string): Promise<StreamProbeResult> {
  return requestJson(`/v1/streams/${encodeURIComponent(id)}/probe`, {
    method: 'POST',
    body: '{}',
  })
}

export async function startStream(id: string): Promise<StreamInfo> {
  return requestJson(`/v1/streams/${encodeURIComponent(id)}/start`, { method: 'POST' })
}

export async function stopStream(id: string): Promise<StreamInfo> {
  return requestJson(`/v1/streams/${encodeURIComponent(id)}/stop`, { method: 'POST' })
}

// Activation Policies
export async function fetchPolicies(): Promise<ActivationPolicyInfo[]> {
  const d = await requestJson<{ policies: ActivationPolicyInfo[] }>('/v1/policies')
  return d.policies
}

export async function createPolicy(
  payload: Omit<ActivationPolicyInfo, 'createdAt' | 'updatedAt'>,
): Promise<ActivationPolicyInfo> {
  return requestJson('/v1/policies', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function updatePolicy(
  id: string,
  payload: Partial<ActivationPolicyInfo>,
): Promise<ActivationPolicyInfo> {
  return requestJson(`/v1/policies/${encodeURIComponent(id)}`, {
    method: 'PUT',
    body: JSON.stringify(payload),
  })
}

export async function deletePolicy(id: string): Promise<void> {
  await requestJson(`/v1/policies/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function simulatePolicy(
  id: string,
  payload: { epochMs?: number; events?: string[]; motion?: boolean; policy?: Partial<ActivationPolicyInfo> },
): Promise<PolicySimResult> {
  return requestJson(`/v1/policies/${encodeURIComponent(id)}/simulate`, {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fireTrigger(payload: {
  eventType: string
  source?: string
  streamId?: string
  deploymentId?: string
  payload?: Record<string, unknown>
}): Promise<{ ok: boolean; id: string; eventType: string; matchedDeployments: string[] }> {
  return requestJson('/v1/triggers/fire', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fetchTriggerHistory(limit = 50): Promise<TriggerLogEntry[]> {
  const d = await requestJson<{ triggers: TriggerLogEntry[] }>(`/v1/triggers/history?limit=${limit}`)
  return d.triggers
}

function buildEventQuery(params: EventFilters): string {
  const sp = new URLSearchParams()
  Object.entries(params).forEach(([k, v]) => {
    if (v === undefined || v === null || v === '') return
    sp.set(k, String(v))
  })
  return sp.toString()
}

export async function fetchEventsPage(
  filters: EventFilters = {},
): Promise<{ events: FrameDAGEventInfo[]; total: number; count: number }> {
  const q = buildEventQuery(filters)
  const d = await requestJson<{ events: FrameDAGEventInfo[]; total?: number; count?: number }>(
    `/v1/events${q ? `?${q}` : ''}`,
  )
  return { events: d.events, total: d.total ?? d.events.length, count: d.count ?? d.events.length }
}

export async function fetchEvents(limit = 100, filters: EventFilters = {}): Promise<FrameDAGEventInfo[]> {
  const d = await fetchEventsPage({ ...filters, limit: filters.limit ?? limit })
  return d.events
}

export async function fetchEventDetail(id: string): Promise<FrameDAGEventInfo> {
  return requestJson<FrameDAGEventInfo>(`/v1/events/${encodeURIComponent(id)}`)
}

export async function fetchEventStats(filters: EventFilters = {}): Promise<EventStats> {
  const q = buildEventQuery(filters)
  return requestJson<EventStats>(`/v1/events/stats${q ? `?${q}` : ''}`)
}

export async function fetchEventSubscriptions(): Promise<EventSubscriptionInfo[]> {
  const d = await requestJson<{ subscriptions: EventSubscriptionInfo[] }>('/v1/events/subscriptions')
  return d.subscriptions
}

export async function createEventSubscription(payload: {
  name: string
  url: string
  secret?: string
  enabled?: boolean
  eventTypes?: string[]
  categories?: string[]
  minSeverity?: string
  deploymentId?: string
  headers?: Record<string, string>
  timeoutMs?: number
  maxAttempts?: number
}): Promise<EventSubscriptionInfo> {
  return requestJson<EventSubscriptionInfo>('/v1/events/subscriptions', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function updateEventSubscription(
  id: string,
  patch: Partial<EventSubscriptionInfo> & { secret?: string },
): Promise<EventSubscriptionInfo> {
  return requestJson<EventSubscriptionInfo>(`/v1/events/subscriptions/${encodeURIComponent(id)}`, {
    method: 'PATCH',
    body: JSON.stringify(patch),
  })
}

export async function deleteEventSubscription(id: string): Promise<{ ok: boolean }> {
  return requestJson<{ ok: boolean }>(`/v1/events/subscriptions/${encodeURIComponent(id)}`, {
    method: 'DELETE',
  })
}

export async function testEventSubscription(
  id: string,
): Promise<{ ok: boolean; httpStatus: number; responseBody: string; error: string }> {
  return requestJson(`/v1/events/subscriptions/${encodeURIComponent(id)}/test`, {
    method: 'POST',
    body: '{}',
  })
}

export async function fetchEventDeliveries(params: {
  eventId?: string
  endpointId?: string
  limit?: number
} = {}): Promise<EventDeliveryInfo[]> {
  const q = buildEventQuery(params)
  const d = await requestJson<{ deliveries: EventDeliveryInfo[] }>(
    `/v1/events/deliveries${q ? `?${q}` : ''}`,
  )
  return d.deliveries
}

export async function fetchAuthedBlobUrl(path: string): Promise<string> {
  const res = await rawFetch(path)
  if (!res.ok) throw new Error(`HTTP ${res.status}`)
  const blob = await res.blob()
  return URL.createObjectURL(blob)
}

export async function submitEventFeedback(
  eventId: string,
  feedback: 'confirm' | 'false_positive' | 'add_hard_example',
): Promise<FrameDAGEventInfo> {
  return requestJson(`/v1/events/${encodeURIComponent(eventId)}/feedback`, {
    method: 'POST',
    body: JSON.stringify({ feedback, addHardExample: feedback === 'add_hard_example' }),
  })
}

export async function fetchHardExamples(limit = 200): Promise<HardExampleInfo[]> {
  const d = await requestJson<{ items: HardExampleInfo[] }>(`/v1/hard-examples?limit=${limit}`)
  return d.items
}

export async function exportHardExamples(format: 'yolo' | 'coco'): Promise<Blob> {
  const res = await rawFetch(`/v1/hard-examples/export?format=${format}`, {
    method: 'POST',
    body: '{}',
  })
  if (!res.ok) throw new Error(`Export failed: HTTP ${res.status}`)
  return res.blob()
}

export async function autoCollectHardExamples(payload: {
  datasetId: string
  versionId?: string
  hardExampleIds?: string[]
  minConfidence?: number
  maxConfidence?: number
  status?: string
  autoLabel?: boolean
}): Promise<{
  datasetId: string
  versionId: string
  imported: number
  skipped: number
  version: DatasetVersionInfo
}> {
  return requestJson('/v1/hard-examples/auto-collect', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function sendDebugFrameToDataset(payload: {
  datasetId: string
  imageBase64: string
  label?: string
  annotations?: Record<string, unknown>[]
  pipelineId?: string
  confidence?: number
  width?: number
  height?: number
}): Promise<{
  hardExampleId: string
  datasetId: string
  versionId: string
  imported: number
  version: DatasetVersionInfo
}> {
  return requestJson('/v1/hard-examples/from-debug', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fetchApiKeys(): Promise<ApiKeyInfo[]> {
  const d = await requestJson<{ keys: ApiKeyInfo[] }>('/v1/api-keys')
  return d.keys
}

export async function createApiKey(payload: {
  name: string
  scopes: string[]
  expiresInDays?: number
}): Promise<ApiKeyInfo> {
  return requestJson('/v1/api-keys', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function revokeApiKey(id: string): Promise<void> {
  await requestJson(`/v1/api-keys/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function fetchAuditLogs(limit = 100): Promise<AuditLogEntry[]> {
  const d = await requestJson<{ logs: AuditLogEntry[] }>(`/v1/audit-logs?limit=${limit}`)
  return d.logs
}

// Device Management
export async function fetchDevices(protocol?: string): Promise<DeviceInfo[]> {
  const qs = protocol && protocol !== 'all' ? `?protocol=${encodeURIComponent(protocol)}` : ''
  const d = await requestJson<{ devices: DeviceInfo[] }>(`/v1/devices${qs}`)
  return d.devices
}

export async function fetchDevice(id: string): Promise<DeviceInfo> {
  return requestJson(`/v1/devices/${encodeURIComponent(id)}`)
}

export async function createDevice(payload: Record<string, unknown>): Promise<DeviceInfo> {
  return requestJson('/v1/devices', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function updateDevice(
  id: string,
  payload: Record<string, unknown>,
): Promise<DeviceInfo & { syncedStreams?: number }> {
  return requestJson(`/v1/devices/${encodeURIComponent(id)}`, {
    method: 'PUT',
    body: JSON.stringify(payload),
  })
}

export async function deleteDevice(id: string, cascadeStreams = false): Promise<void> {
  await requestJson(
    `/v1/devices/${encodeURIComponent(id)}?cascadeStreams=${cascadeStreams ? 'true' : 'false'}`,
    { method: 'DELETE' },
  )
}

export async function scanDevices(payload: {
  workerId?: string
  protocols: string[]
  cidr?: string
  timeoutMs?: number
}): Promise<DeviceScanSession> {
  return requestJson('/v1/devices/scan', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function batchAdoptDevices(payload: {
  devices: DiscoveredDevice[]
  auth?: { username?: string; password?: string }
  workerId?: string
  createMainStream?: boolean
}): Promise<{ adopted: DeviceInfo[]; count: number }> {
  return requestJson('/v1/devices/batch-adopt', {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function fetchGb28181Info(): Promise<Gb28181Info> {
  return requestJson('/v1/devices/gb28181/info')
}

export async function syncDeviceChannels(
  id: string,
): Promise<{ ok: boolean; error?: string; channels: DeviceChannelInfo[] }> {
  return requestJson(`/v1/devices/${encodeURIComponent(id)}/sync-channels`, {
    method: 'POST',
    body: '{}',
  })
}

export async function createStreamFromChannel(
  deviceId: string,
  channelId: string,
  profile: 'main' | 'sub' | 'third' = 'main',
): Promise<StreamInfo> {
  return requestJson(
    `/v1/devices/${encodeURIComponent(deviceId)}/channels/${encodeURIComponent(channelId)}/create-stream`,
    {
      method: 'POST',
      body: JSON.stringify({ profile }),
    },
  )
}

export async function controlDevicePtz(
  deviceId: string,
  payload: {
    action: 'up' | 'down' | 'left' | 'right' | 'zoom_in' | 'zoom_out' | 'stop' | 'preset_goto'
    speed?: number
    presetId?: number
    channelExternalId?: string
    channelNo?: number
  },
): Promise<{ ok: boolean; message: string }> {
  return requestJson(`/v1/devices/${encodeURIComponent(deviceId)}/ptz`, {
    method: 'POST',
    body: JSON.stringify(payload),
  })
}

export async function deviceMaintenance(
  deviceId: string,
  action: 'sync_time' | 'reboot' | 'test_connection',
): Promise<{ ok: boolean; message: string }> {
  return requestJson(`/v1/devices/${encodeURIComponent(deviceId)}/maintenance`, {
    method: 'POST',
    body: JSON.stringify({ action }),
  })
}

export async function fetchAuthedJson<T>(path: string): Promise<T> {
  const res = await rawFetch(path)
  if (!res.ok) {
    let msg = `HTTP ${res.status}`
    try {
      const data = (await res.json()) as { error?: string; detail?: string }
      msg = data.detail ? `${data.error ?? 'error'}: ${data.detail}` : data.error ?? msg
    } catch {
      // ignore parse error
    }
    throw new Error(msg)
  }
  return (await res.json()) as T
}

export function eventArtifactPath(eventId: string, kind: string): string {
  return `/v1/events/${encodeURIComponent(eventId)}/artifacts/${encodeURIComponent(kind)}`
}

export async function downloadEventArtifact(
  eventId: string,
  kind: string,
  filename?: string,
): Promise<void> {
  const url = await fetchAuthedBlobUrl(eventArtifactPath(eventId, kind))
  try {
    const a = document.createElement('a')
    a.href = url
    a.download = filename || `${eventId}_${kind}`
    a.click()
  } finally {
    URL.revokeObjectURL(url)
  }
}

// Media assets, recordings, playback and clips
export async function fetchMediaRecordings(params: { status?: string; sessionId?: string; limit?: number } = {}): Promise<MediaRecordingInfo[]> {
  const sp = new URLSearchParams()
  if (params.status) sp.set('status', params.status)
  if (params.sessionId) sp.set('sessionId', params.sessionId)
  if (params.limit) sp.set('limit', String(params.limit))
  const q = sp.toString()
  const d = await requestJson<{ recordings: MediaRecordingInfo[] }>(`/v1/recordings${q ? `?${q}` : ''}`)
  return d.recordings
}

export async function createMediaRecording(payload: Record<string, unknown>): Promise<MediaRecordingInfo> {
  return requestJson<MediaRecordingInfo>('/v1/recordings', { method: 'POST', body: JSON.stringify(payload) })
}

export async function stopMediaRecording(id: string): Promise<MediaRecordingInfo> {
  return requestJson<MediaRecordingInfo>(`/v1/recordings/${encodeURIComponent(id)}/stop`, { method: 'POST', body: '{}' })
}

export async function completeMediaRecording(id: string): Promise<{ recording: MediaRecordingInfo; asset: MediaAssetInfo }> {
  return requestJson(`/v1/recordings/${encodeURIComponent(id)}/complete`, { method: 'POST', body: '{}' })
}

export async function deleteMediaRecording(id: string): Promise<void> {
  await requestJson(`/v1/recordings/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function fetchMediaAssets(params: { kind?: string; recordingId?: string; search?: string; limit?: number } = {}): Promise<MediaAssetInfo[]> {
  const sp = new URLSearchParams()
  if (params.kind) sp.set('kind', params.kind)
  if (params.recordingId) sp.set('recordingId', params.recordingId)
  if (params.search) sp.set('search', params.search)
  if (params.limit) sp.set('limit', String(params.limit))
  const q = sp.toString()
  const d = await requestJson<{ assets: MediaAssetInfo[] }>(`/v1/assets${q ? `?${q}` : ''}`)
  return d.assets
}

export async function fetchMediaAsset(id: string): Promise<MediaAssetInfo> {
  return requestJson<MediaAssetInfo>(`/v1/assets/${encodeURIComponent(id)}`)
}

export async function deleteMediaAsset(id: string): Promise<void> {
  await requestJson(`/v1/assets/${encodeURIComponent(id)}`, { method: 'DELETE' })
}

export async function fetchMediaPlayback(assetId: string): Promise<MediaPlaybackInfo> {
  return requestJson<MediaPlaybackInfo>(`/v1/assets/${encodeURIComponent(assetId)}/playback`)
}

export async function fetchMediaAssetEvents(assetId: string): Promise<MediaEventMarker[]> {
  const d = await requestJson<{ events: MediaEventMarker[] }>(`/v1/assets/${encodeURIComponent(assetId)}/events`)
  return d.events
}

export async function createMediaClip(assetId: string, payload: Record<string, unknown>): Promise<MediaClipJob> {
  return requestJson<MediaClipJob>(`/v1/assets/${encodeURIComponent(assetId)}/clips`, { method: 'POST', body: JSON.stringify(payload) })
}

export async function fetchMediaClips(params: { status?: string; recordingId?: string; limit?: number } = {}): Promise<MediaClipJob[]> {
  const sp = new URLSearchParams()
  if (params.status) sp.set('status', params.status)
  if (params.recordingId) sp.set('recordingId', params.recordingId)
  if (params.limit) sp.set('limit', String(params.limit))
  const q = sp.toString()
  const d = await requestJson<{ clips: MediaClipJob[] }>(`/v1/clips${q ? `?${q}` : ''}`)
  return d.clips
}
