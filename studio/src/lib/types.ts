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
}

export interface OperatorDescriptor {
  typeId: string
  displayName: string
  category: string
  runtime: string
  description: string
  configJsonSchema: {
    type?: string
    properties?: Record<
      string,
      {
        type?: string
        title?: string
        default?: unknown
        minimum?: number
        maximum?: number
        enum?: string[]
        description?: string
      }
    >
  }
  inputPorts: OperatorPort[]
  outputPorts: OperatorPort[]
}

export interface DagNodeSpec {
  id: string
  type: string
  config: Record<string, unknown>
}

export interface DagEdgeSpec {
  from: string
  from_port?: string
  to: string
  to_port?: string
}

export interface DagSpec {
  schema_version?: string
  id?: string
  name?: string
  execution_mode?: 'realtime_stream' | 'strict_deterministic'
  queue_capacity?: number
  nodes: DagNodeSpec[]
  edges: DagEdgeSpec[]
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
  createdAt: number
  benchmarks: ModelBenchmark[]
}

export interface DeploymentInfo {
  id: string
  name: string
  pipelineId: string
  workerId: string
  status: 'running' | 'stopped' | 'error'
  dag: DagSpec
  streamId?: string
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
  events?: Array<{ kind: string; severity?: string; label?: string; confidence?: number }>
  judgement?: { ok?: boolean; pass?: boolean; reason?: string }
  hard_example?: boolean
}

export interface NodeDebugOutput {
  nodeId: string
  nodeType: string
  durationUs: number
  previewJpegBase64: string
  annotations: FrameAnnotations
  error: string
}

export interface DebugFrameResponse {
  ok: boolean
  totalDurationUs: number
  imageWidth: number
  imageHeight: number
  nodes: NodeDebugOutput[]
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
  ingestMode: 'pull' | 'push' | 'webrtc'
  lifecycleMode: 'always_on' | 'on_demand'
  idleTimeoutSec: number
  preRollSec: number
  reconnect?: { initial_ms?: number; max_ms?: number; max_retries?: number }
  extra?: Record<string, unknown>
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
  createdAt: number
  updatedAt: number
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
  type: 'time_schedule' | 'external_event' | 'motion_detect' | 'upstream_vision_event'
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

export interface VisionEventInfo {
  id: string
  deploymentId: string
  pipelineId: string
  workerId: string
  kind: string
  severity: string
  label: string
  confidence: number
  payload: Record<string, unknown>
  hasSnapshot: boolean
  imageWidth: number
  imageHeight: number
  isHardExample: boolean
  feedback: string
  timestampMs: number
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
