// Copyright (C) <2026> FrameDAG Platform
//
// SPDX-License-Identifier: Apache-2.0

export interface AuthUser {
  id: string
  username: string
  role: string
  scopes: string[]
}

export interface AuthConfig {
  passwordLogin: boolean
  apiKeyPrefix: string
  availableScopes: string[]
  oidc?: {
    enabled: boolean
    issuer?: string
    clientId?: string
    redirectUri?: string
  }
}

export interface ApiKeyInfo {
  id: string
  name: string
  prefix: string
  scopes: string[]
  expiresAt: number
  revoked: boolean
  lastUsedAt: number
  createdBy: string
  createdAt: number
  key?: string
}

export interface AuditLogEntry {
  id: number
  actor: string
  actorType: string
  action: string
  resource: string
  result: string
  detail: string
  createdAt: number
}

export interface OperatorPort {
  name: string
  type: string
  label?: string
  required?: boolean
  literal?: boolean
  variadic?: boolean
  defaultValue?: unknown
  valueSchema?: {
    minimum?: number
    maximum?: number
    enum?: string[]
  }
  ui?: {
    widget?: string
    step?: number
    unit?: string
    task?: string
    packId?: string
    group?: string
    hotPatch?: boolean
    description?: string
  }
}

export interface OperatorImplementationSummary {
  backend: string
  kind: string
  symbol?: string
  profiles?: string[]
  acceptsFormats?: string[]
}

export interface OperatorDescriptor {
  typeId: string
  displayName: string
  category: string
  runtime: string
  description: string
  inputPorts: OperatorPort[]
  outputPorts: OperatorPort[]
  spatialEffect?: string
  packId?: string
  packName?: string
  packVersion?: string
  task?: string
  implementations?: OperatorImplementationSummary[]
}

export interface DagNodeSpec {
  id: string
  type: string
  inputs?: Record<string, unknown>
}

export interface GroupInputSpec extends OperatorPort {
  target: string
}

export interface GroupOutputSpec extends OperatorPort {
  source: string
}

export interface NodeGroupDef {
  name?: string
  description?: string
  inputs: GroupInputSpec[]
  outputs: GroupOutputSpec[]
  nodes: DagNodeSpec[]
  edges: DagEdgeSpec[]
}

export interface DagEdgeSpec {
  from: string
  from_port?: string
  to: string
  to_port?: string
}

export interface DagSpec {
  id?: string
  name?: string
  execution_mode?: 'realtime_stream' | 'strict_deterministic'
  executionProfile?: string
  queue_capacity?: number
  nodes: DagNodeSpec[]
  edges: DagEdgeSpec[]
  groups?: Record<string, NodeGroupDef>
  ui?: {
    positions?: Record<string, { x: number; y: number }>
    exposedPorts?: Record<string, string[]>
  }
}

export interface DatasetVersionInfo {
  id: string
  datasetId: string
  version: number
  status: 'draft' | 'frozen' | 'archived' | string
  task: string
  labels: string[]
  sampleCount: number
  samples?: Record<string, unknown>[]
  metadata?: Record<string, unknown>
  source: string
  note: string
  manifestSha256: string
  createdAt: number
  frozenAt: number
}

export interface DatasetInfo {
  id: string
  name: string
  description: string
  task: string
  labels: string[]
  sampleCount?: number
  samples?: Record<string, unknown>[]
  latestVersionId?: string
  latestVersion?: number
  versionCount?: number
  createdAt: number
  updatedAt: number
}

export interface PackRecipeMetricSpec {
  key: string
  label?: string
  group?: string
}

export interface PackRecipePrimaryMetric {
  key: string
  label?: string
  direction?: 'max' | 'min' | string
}

export interface PackRecipeField {
  key: string
  label?: string
  type: 'int' | 'float' | 'string' | 'bool' | 'select' | string
  default?: unknown
  min?: number
  max?: number
  step?: number
  options?: string[]
  required?: boolean
  group?: 'basic' | 'advanced' | string
  description?: string
}

export interface PackExporterInfo {
  id: string
  name?: string
  description?: string
  fromFormat: string
  toFormat: string
  entry: string
  emitsContract?: boolean
}

export interface PackRecipeInfo {
  packId: string
  packName?: string
  packVersion?: string
  envStatus?: string
  id: string
  name: string
  description?: string
  task: string
  datasetFormats?: string[]
  entry?: string
  binary?: string
  runtime?: string
  framework?: string
  primaryMetric?: PackRecipePrimaryMetric
  metricSpecs?: PackRecipeMetricSpec[]
  configSchema?: PackRecipeField[]
  defaultConfig?: Record<string, unknown> | string
  exporters?: string[]
  exporterDetails?: PackExporterInfo[]
}

export interface PackOperatorSummary {
  id: string
  name?: string
  description: string
  entry?: string
  native?: boolean
  builtin?: boolean
  task?: string
  capabilities?: string[]
}

export interface PackTemplateInfo {
  id: string
  name: string
  description?: string
  path: string
}

export interface PackInfo {
  id: string
  name: string
  version: string
  description: string
  license: string
  sourceType: string
  sourceRef?: string
  installDir?: string
  envHash?: string
  envStatus: 'ready' | 'not_built' | 'error' | 'none' | string
  envPython?: string
  envError?: string
  enabled: boolean
  readOnly: boolean
  manifest: {
    schema?: string
    usageRestrictions?: string[]
    runtimeEnv?: Record<string, unknown>
    recipes?: PackRecipeInfo[]
    exporters?: PackExporterInfo[]
    operators?: PackOperatorSummary[]
    templates?: PackTemplateInfo[]
    [key: string]: unknown
  }
  createdAt: number
  updatedAt: number
}

export interface TrainingAlgorithmFieldSchema {
  key: string
  label?: string
  type: 'int' | 'float' | 'string' | 'bool' | 'select' | string
  default?: unknown
  min?: number
  max?: number
  step?: number
  options?: string[]
  required?: boolean
  group?: 'basic' | 'advanced' | string
  description?: string
}

export interface TrainingAlgorithmInfo {
  id: string
  name: string
  description: string
  task: string
  framework: string
  runtime: string
  version: string
  source: string
  configSchema: TrainingAlgorithmFieldSchema[]
  createdAt: number
  updatedAt: number
}

export interface TrainingProgress {
  status?: string
  epoch?: number
  totalEpochs?: number
  step?: number
  totalSteps?: number
  trainLoss?: number
  valLoss?: number
  valAccuracy?: number
  [key: string]: unknown
}

export interface TrainingCheckpointInfo {
  path: string
  name: string
  step?: number
  epoch?: number
  sizeBytes?: number
  sha256?: string
  metrics?: Record<string, unknown>
  isBest?: boolean
  createdAt?: number
}

export interface MetricHistoryPoint {
  ts: number
  step?: number
  epoch?: number
  split?: string
  metrics: Record<string, number>
}

export interface TrainingMetricsHistory {
  id: string
  task?: string
  primaryMetric?: PackRecipePrimaryMetric
  history: MetricHistoryPoint[]
}

export interface TrainingJobInfo {
  id: string
  name: string
  status: 'queued' | 'running' | 'succeeded' | 'failed' | 'cancelled' | string
  datasetId: string
  datasetVersionId?: string
  experimentId?: string
  packId?: string
  recipeId?: string
  task?: string
  primaryMetric?: PackRecipePrimaryMetric
  exportTargets?: string[]
  checkpoints?: TrainingCheckpointInfo[]
  trainerRuntime?: string
  algorithmId?: string
  algorithmVersion?: string
  workflow?: DagSpec | Record<string, unknown>
  config?: Record<string, unknown>
  progress?: TrainingProgress
  metrics?: Record<string, unknown>
  error?: string
  modelId?: string
  outputDir?: string
  logs?: string
  createdAt: number
  updatedAt: number
  startedAt?: number
  finishedAt?: number
}

export interface CustomOperatorInfo {
  id: string
  name: string
  description: string
  source: string
  updatedAt: number
}

export interface PipelineInfo {
  id: string
  name: string
  description: string
  version: number
  dag: DagSpec
  createdAt: number
  updatedAt: number
}

export interface WorkerInfo {
  id: string
  host: string
  grpcPort: number
  cpuCores: number
  memoryTotalMb: number
  gpuInfo: string
  backends: string[]
  operatorCount: number
  cpuLoad: number
  activeDeployments: number
  totalFps: number
  uptimeSec: number
  status: string
  lastSeenMs: number
}

export interface ModelBenchmark {
  id: string
  backend: string
  workerId: string
  fps: number
  p50Ms: number
  p95Ms: number
  p99Ms: number
  inputWidth: number
  inputHeight: number
  createdAt: number
}

export interface ModelArtifactInfo {
  id?: string
  format: string
  path?: string
  sha256?: string
  sizeBytes?: number
  precision?: string
  primary?: boolean
}

export interface PreprocessContractInfo {
  colorSpace?: string
  resizeMode?: string
  inputSize?: number[]
  normalize?: {
    scale?: number
    mean?: number[]
    std?: number[]
  }
  [key: string]: unknown
}

export interface ModelInfo {
  id: string
  name: string
  version: string
  task: string
  framework: string
  filePath: string
  sha256: string
  sizeBytes: number
  inputShapes: unknown[]
  outputShapes: unknown[]
  labels: string[]
  runtime?: string
  device?: string
  precision?: string
  backendOptions?: Record<string, unknown>
  cacheKey?: string
  createdAt: number
  familyId?: string
  versionSeq?: number
  stage?: 'candidate' | 'validated' | 'production' | 'archived' | string
  parentModelId?: string
  trainingJobId?: string
  datasetId?: string
  datasetVersionId?: string
  packId?: string
  recipeId?: string
  artifacts?: ModelArtifactInfo[]
  preprocessContract?: PreprocessContractInfo
  benchmarks: ModelBenchmark[]
}

export interface EvaluationInfo {
  id: string
  name: string
  targetType: string
  targetId: string
  pipelineId: string
  pipelineVersionId: string
  datasetId: string
  datasetVersionId: string
  split: string
  status: 'queued' | 'running' | 'succeeded' | 'failed' | 'cancelled' | string
  progress?: { processed?: number; total?: number }
  metrics?: Record<string, unknown>
  perClass?: Record<string, Record<string, number>>
  confusionMatrix?: { labels?: string[]; matrix?: number[][] }
  samples?: Array<Record<string, unknown>>
  sampleCount?: number
  error?: string
  createdAt: number
  updatedAt: number
  startedAt?: number
  finishedAt?: number
}

export interface ModelLineageInfo {
  model: ModelInfo
  versions?: ModelInfo[]
  dataset?: DatasetInfo
  datasetVersion?: DatasetVersionInfo
  trainingJob?: TrainingJobInfo
  evaluations?: EvaluationInfo[]
}

export interface DeploymentInfo {
  id: string
  name: string
  pipelineId: string
  pipelineVersionId?: string
  workerId: string
  status: 'running' | 'stopped' | 'error'
  dag: DagSpec
  streamId?: string
  inputs?: { name: string; streamId: string }[]
  policyId?: string
  activationState?: string
  activationReason?: string
  manualOverride?: { mode?: string; expires_at_ms?: number; actor?: string }
  createdAt: number
  updatedAt: number
}

export interface DetectionAnn {
  id?: string
  class_id?: number
  label?: string
  score?: number
  bbox: [number, number, number, number]
  track_id?: number
}

export interface MeasurementAnn {
  name: string
  value: number
  unit?: string
  pass?: boolean
  min_tol?: number
  max_tol?: number
}

export interface ZoneAnn {
  name: string
  points: [number, number][]
}

export interface FrameAnnotations {
  detections?: DetectionAnn[]
  measurements?: MeasurementAnn[]
  classifications?: Array<{ label: string; score: number }>
  zones?: ZoneAnn[]
  events?: Array<{
    kind?: string
    eventType?: string
    category?: string
    severity?: string
    label?: string
    confidence?: number
    [key: string]: unknown
  }>
  judgement?: { ok?: boolean; pass?: boolean; reason?: string }
  hard_example?: boolean
  segmentations?: Array<Record<string, unknown>>
  reconstruction?: Record<string, unknown>
  reconstruction_pending?: Record<string, unknown>
  inference_runs?: Array<Record<string, unknown>>
}

export interface NodeDebugPortOutput {
  port: string
  type: string
  previewJpegBase64: string
  summary: Record<string, unknown>
}

export interface ResolvedRouteInfo {
  nodeId: string
  logicalType: string
  resolvedType: string
  backend: string
  profile: string
  artifactFormat?: string
}

export interface NodeDebugOutput {
  nodeId: string
  nodeType: string
  durationUs: number
  cached?: boolean
  previewJpegBase64: string
  annotations: FrameAnnotations
  ports?: NodeDebugPortOutput[]
  error: string
}

export interface DebugFrameResponse {
  ok: boolean
  totalDurationUs: number
  imageWidth: number
  imageHeight: number
  cacheHits?: number
  executionProfile?: string
  resolvedRoutes?: ResolvedRouteInfo[]
  nodes: NodeDebugOutput[]
  events?: FrameDAGEventInfo[]
  finalAnnotations: FrameAnnotations
}

export interface OverlayFrameMessage {
  deploymentId: string
  frameId: number
  timestampMs: number
  width: number
  height: number
  fps: number
  droppedFrames: number
  previewJpegBase64: string
  annotations: FrameAnnotations
  nodeTimings: Record<string, number> | Array<{ node_id: string; duration_us: number }>
  activationState?: string
  activationReason?: string
  alertEnabled?: boolean
  events?: FrameDAGEventInfo[]
}

export interface StreamPreviewMessage {
  streamId: string
  frameId: number
  timestampMs: number
  width: number
  height: number
  fps: number
  previewJpegBase64: string
}

export interface StreamInfo {
  id: string
  name: string
  description: string
  protocol: string
  uri: string
  hasAuth: boolean
  ingestMode: 'pull' | 'push' | 'webrtc' | 'gateway'
  lifecycleMode: 'always_on' | 'on_demand'
  idleTimeoutSec: number
  preRollSec: number
  reconnect?: { initial_ms?: number; max_ms?: number; max_retries?: number }
  extra?: Record<string, unknown>
  source?: Record<string, unknown>
  probeInfo?: {
    codec?: string
    width?: number
    height?: number
    fps?: number
    bitrateKbps?: number
    probedAtMs?: number
  }
  tags: string[]
  workerId: string
  status: string
  fps: number
  bitrateKbps: number
  width: number
  height: number
  codec: string
  lastError: string
  lastFrameMs: number
  boundDeployments: number
  deviceId?: string
  channelId?: string
  streamProfile?: string
  inheritDeviceAuth?: boolean
  deviceName?: string
  ptzSupported?: boolean
  createdAt: number
  updatedAt: number
}

export interface FramedagSettingsStatus {
  reachable: boolean
  lastCheckAtMs: number
  lastError: string
  version: string
}

export interface FramedagSettings {
  enabled: boolean
  managementUrl: string
  hasApiKey: boolean
  apiKeyUpdatedAtMs: number
  requestTimeoutMs: number
  updatedAtMs: number
  updatedBy: string
  status: FramedagSettingsStatus
}

export interface FramedagSessionInfo {
  id: string
  name?: string
  endpointCount?: number
}

export interface FramedagMediaStreamInfo {
  id: string
  type?: string
  info?: Record<string, unknown>
  media?: {
    tracks?: Array<{ id?: string; type?: string; status?: string; format?: { codec?: string } }>
  }
}

export interface StreamProbeResult {
  ok: boolean
  info: {
    codec: string
    width: number
    height: number
    fps: number
    bitrateKbps: number
    probedAtMs: number
  }
  firstFrameJpegBase64: string
  stream: StreamInfo
}

export interface ScheduleWindow {
  days: number[] // 1=Mon..7=Sun
  start: string  // HH:MM
  end: string    // HH:MM
}

export interface PolicyRule {
  id: string
  type: 'time_schedule' | 'external_event' | 'motion_detect' | 'upstream_framedag_event'
  windows?: ScheduleWindow[]
  exclude_dates?: string[]
  event_types?: string[]
  source_filter?: string
  hold_sec?: number
  cooldown_sec?: number
  pre_roll_sec?: number
  sensitivity?: number
  min_area_ratio?: number
  roi?: [number, number][]
  source_deployment_id?: string
  event_kinds?: string[]
  min_confidence?: number
}

export interface ActivationPolicyInfo {
  id: string
  name: string
  description: string
  timezone: string
  action_mode: 'compute_gate' | 'fps_profile' | 'alert_gate'
  active_fps: number
  standby_fps: number
  logic: 'ANY' | 'ALL' | 'NOT'
  rules: PolicyRule[]
  createdAt: number
  updatedAt: number
}

export interface PolicySimResult {
  activationState: string
  active: boolean
  targetFps: number
  alertEnabled: boolean
  reason: string
  matchedRules: string[]
}

export interface TriggerLogEntry {
  id: string
  eventType: string
  source: string
  streamId: string
  deploymentId: string
  payload: Record<string, unknown>
  matchedDeployments: string[]
  timestampMs: number
}

export interface EventArtifactInfo {
  kind: string
  path: string
  mimeType?: string
  sizeBytes?: number
  sha256?: string
  metadata?: Record<string, unknown>
}

export interface FrameDAGEventSource {
  runtime?: string
  backend?: string
  precision?: string
  operatorType?: string
  nodeId?: string
  modelId?: string
  plugin?: string
}

export interface FrameDAGEventInfo {
  id: string
  schemaVersion?: string
  deploymentId: string
  pipelineId: string
  pipelineVersion?: string
  workerId: string
  kind: string
  eventType?: string
  category?: string
  severity: string
  label: string
  subject?: string
  confidence: number
  objectCount?: number
  value?: number
  unit?: string
  groupKey?: string
  frameId?: number
  streamId?: string
  nodeId?: string
  traceId?: string
  durationUs?: number
  modelId?: string
  sourceRuntime?: string
  sourceBackend?: string
  sourcePrecision?: string
  operatorType?: string
  source?: FrameDAGEventSource
  tags?: string[]
  artifacts?: EventArtifactInfo[]
  hasArtifacts?: boolean
  notify?: boolean
  payload: Record<string, unknown>
  snapshotUrl?: string
  hasSnapshot: boolean
  imageWidth: number
  imageHeight: number
  isHardExample: boolean
  feedback: string
  timestampMs: number
}

export interface EventFilters {
  deploymentId?: string
  pipelineId?: string
  kind?: string
  eventType?: string
  category?: string
  severity?: string
  sourceRuntime?: string
  sourceBackend?: string
  operatorType?: string
  nodeId?: string
  streamId?: string
  label?: string
  groupKey?: string
  search?: string
  minConfidence?: number
  maxConfidence?: number
  fromMs?: number
  toMs?: number
  limit?: number
  offset?: number
  order?: 'asc' | 'desc'
}

export interface EventStatsGroupRow {
  count: number
  avgConfidence?: number
  eventType?: string
  category?: string
  severity?: string
  kind?: string
  runtime?: string
  backend?: string
  nodeId?: string
  operatorType?: string
  avgDurationUs?: number
  label?: string
}

export interface EventStats {
  total: number
  confidence: { avg: number; min: number; max: number }
  byEventType: EventStatsGroupRow[]
  byCategory: EventStatsGroupRow[]
  bySeverity: EventStatsGroupRow[]
  byKind: EventStatsGroupRow[]
  bySource: EventStatsGroupRow[]
  byNode: EventStatsGroupRow[]
  byLabel: EventStatsGroupRow[]
  timeline: Array<{ bucketMs: number; count: number }>
  bucketMs: number
}

export interface EventSubscriptionInfo {
  id: string
  name: string
  url: string
  hasSecret: boolean
  enabled: boolean
  eventTypes: string[]
  categories: string[]
  minSeverity: string
  deploymentId: string
  headers: Record<string, string>
  timeoutMs: number
  maxAttempts: number
  createdAtMs: number
  updatedAtMs: number
}

export interface EventDeliveryInfo {
  id: string
  eventId: string
  endpointId: string
  eventType: string
  status: string
  attempts: number
  httpStatus: number
  responseBody: string
  error: string
  createdAtMs: number
  deliveredAtMs: number
}

export interface HardExampleInfo {
  id: string
  eventId: string
  pipelineId: string
  deploymentId: string
  label: string
  confidence: number
  imageWidth: number
  imageHeight: number
  annotations: FrameAnnotations
  status: string
  timestampMs: number
}

export interface OverviewStats {
  models: number
  pipelines: number
  devices?: number
  onlineDevices?: number
  deviceChannels?: number
  streams?: number
  onlineStreams?: number
  policies?: number
  deployments: number
  activeDeployments: number
  workers: number
  events: number
  hardExamples: number
  apiKeys: number
}

export interface DeviceChannelProfile {
  profile: string
  token?: string
  name?: string
  codec?: string
  width?: number
  height?: number
  fps?: number
  uri?: string
}

export interface DeviceChannelInfo {
  id: string
  deviceId: string
  channelNo: number
  externalId: string
  name: string
  status: string
  ptzSupported: boolean
  profiles: DeviceChannelProfile[]
  streams?: Array<{ id: string; name: string; streamProfile: string; status: string }>
}

export interface DeviceInfo {
  id: string
  name: string
  protocol: string
  vendor: string
  model: string
  serialNumber: string
  macAddress: string
  gbDeviceId: string
  host: string
  port: number
  rtspPort: number
  xaddr: string
  endpointUuid: string
  firmwareVersion: string
  hasAuth: boolean
  workerId: string
  status: string
  activated: boolean
  capabilities: Record<string, unknown>
  lastError: string
  lastSeenMs: number
  channelCount: number
  streamCount: number
  channels?: DeviceChannelInfo[]
  streams?: StreamInfo[]
  createdAt: number
  updatedAt: number
}

export interface DiscoveredDevice {
  protocol: string
  vendor: string
  model: string
  serialNumber: string
  macAddress: string
  gbDeviceId?: string
  host: string
  port: number
  rtspPort: number
  xaddr: string
  endpointUuid: string
  firmwareVersion: string
  activated: boolean
  channelCount: number
  extra?: Record<string, unknown>
  workerId?: string
  matchStatus?: 'new' | 'adopted' | 'ip_changed' | 'unactivated'
  matchedDeviceId?: string
  matchedDeviceName?: string
  previousHost?: string
}

export interface DeviceScanSession {
  scanId: string
  workerId: string
  status: string
  devices: DiscoveredDevice[]
  finishedAtMs: number
}

export interface Gb28181Info {
  enabled: boolean
  sipId: string
  realm: string
  host: string
  port: number
  autoAdopt: boolean
  registeredDevices: Array<{
    gbDeviceId: string
    remoteIp: string
    remotePort: number
    status: string
    lastRegisterMs: number
    lastKeepaliveMs: number
    channelCount: number
    channels: Array<{ deviceId: string; name: string; status: string; ptzSupported: boolean }>
    adopted: boolean
    matchedDeviceId: string
  }>
}

export interface ReconstructionDepthStat {
  frame: number
  min?: number | null
  max?: number | null
  mean?: number | null
  confidence_mean?: number
}

export interface ReconstructionPointCloud {
  path?: string
  glb_path?: string
  sampled_points?: number
  total_valid_points?: number
  max_points?: number
}

export interface ReconstructionPayload {
  model?: string
  frame_count?: number
  frame_ids?: number[]
  preprocess_mode?: string
  input_size?: [number, number]
  extrinsics?: number[][][]
  intrinsics?: number[][][] | null
  depth_stats?: ReconstructionDepthStat[]
  point_cloud?: ReconstructionPointCloud
  camera_poses?: { path?: string; schema?: string; frame_count?: number }
  device?: string
  dtype?: string
  elapsed_ms?: number
  [key: string]: unknown
}

export interface CameraPosesArtifact {
  schema?: string
  coordinateSystem?: string
  frameIds?: number[]
  extrinsics?: number[][][]
  intrinsics?: number[][][] | null
  imageSize?: [number, number]
  convention?: string
  [key: string]: unknown
}

export interface Viewer3DStats {
  points: number
  triangles: number
  meshes: number
  cameras: number
  radius: number
  center: [number, number, number]
}

export interface MediaRecordingInfo {
  id: string
  name: string
  sessionId: string
  streamId: string
  mode: string
  status: string
  container: string
  outputPath: string
  playlistPath: string
  metadataPath: string
  storagePrefix: string
  startedAtMs: number
  stoppedAtMs: number
  durationMs: number
  retentionSec: number
  segmentDurationSec: number
  source?: Record<string, unknown>
  error?: string
  assetId?: string
  createdAtMs: number
  updatedAtMs: number
  segments?: MediaSegmentInfo[]
}

export interface MediaSegmentInfo {
  recordingId: string
  seq: number
  filePath: string
  storageKey?: string
  startMs: number
  durationMs: number
  startedAtMs: number
  sizeBytes: number
  keyframe?: boolean
  uploaded?: boolean
}

export interface MediaAssetInfo {
  id: string
  kind: string
  recordingId: string
  sessionId: string
  streamId: string
  name: string
  status: string
  playlistPath: string
  storagePrefix?: string
  thumbnailPath?: string
  durationMs: number
  startedAtMs: number
  stoppedAtMs: number
  sizeBytes: number
  codecVideo?: string
  codecAudio?: string
  width?: number
  height?: number
  tags?: string[]
  sourceEventId?: string
  createdAtMs: number
  updatedAtMs: number
  events?: MediaEventMarker[]
  segments?: MediaSegmentInfo[]
}

export interface MediaEventMarker {
  id: string
  assetId: string
  recordingId?: string
  eventId?: string
  eventType: string
  severity: string
  assetTimeMs: number
  wallclockMs: number
  label?: string
  payload?: Record<string, unknown>
  createdAtMs: number
}

export interface MediaPlaybackInfo {
  asset: MediaAssetInfo
  events: MediaEventMarker[]
  playback: {
    mode: string
    ready: boolean
    playlistUrl?: string
    baseUrl?: string
    token?: string
    expiresAtMs?: number
  }
}

export interface MediaClipJob {
  id: string
  recordingId: string
  assetId?: string
  startMs: number
  endMs: number
  preRollMs: number
  postRollMs: number
  reason?: string
  status: string
  outputAssetId?: string
  error?: string
  createdAtMs: number
  updatedAtMs: number
}
