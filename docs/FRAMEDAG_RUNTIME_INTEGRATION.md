# FrameDAG Runtime Integration Design

> Status: Accepted (2026-12-25)
>
> Goal: remove the mutually exclusive `local` / `framedag_only` / `hybrid`
> input-policy mode. Local ingest is always available. FrameDAG is an optional
> integration that can be configured, enabled, disabled and updated at runtime
> without restarting the control plane.

## 1. Current State Analysis

### 1.1 Data plane already supports coexistence

Both source families publish into the same `MediaStreamHub`:

```text
local source (rtsp/rtmp/http_flv/hls/srt/mjpeg/v4l2/file/gb28181/whep/test_pattern)
  -> LiveStreamIn / WhepStreamIn / Gb28181StreamIn
  -> MediaStreamHub

framedag source (protocol=framedag)
  -> Edge API platform-sources
  -> PlatformAgentService / FramedagInternalStreamIn
  -> MediaStreamHub (StreamConfig.protocol=framedag)
```

DAG execution only consumes `source.managed_stream` from `MediaStreamHub`, so
the engine and algorithm layers are already source-agnostic.

### 1.2 Remaining mode blockers

The old mode concept is enforced in three places (plus static configuration):

- `ControlPlaneConfig::mediaInputPolicy` (`local | framedag_only | hybrid`)
- `ControlPlaneServer::startStreamInternal()` rejects non-framedag protocols in
  `framedag_only`
- `POST /v1/streams` returns `422 local_input_disabled` in `framedag_only`
- `WorkerConfig::mediaInputPolicy` + `WorkerService::StartStream()` reject
  local protocols in `framedag_only`
- `platform_agent --media-input-policy`

The following invariants are NOT mode restrictions and must remain:

- `MediaStreamHub::createIngest()` never falls back to local ingest for
  `protocol=framedag`
- ordinary Worker gRPC `StartStream` rejects `protocol=framedag`; FrameDAG
  streams are managed only through `PlatformAgent` media sessions
- `source.managed_stream` remains the only DAG media input path

Most documented `framedag_only` restrictions (device discovery, GB28181,
ingest-hook, direct `source.video_or_rtsp`) were never enforced in code.

### 1.3 FrameDAG configuration is static

Current fields in `ControlPlaneConfig`:

```cpp
std::string framedagManagementUrl = "http://127.0.0.1:3000";
std::string framedagApiKey;
std::string mediaInputPolicy = "local";
```

Limitations:

- only CLI/env (`--framedag-management`, `--framedag-api-key`,
  `FRAMEDAG_MGMT_URL`, `FRAMEDAG_MGMT_API_KEY`), no runtime API, no persistence
- no explicit enabled flag
- `framedagRequest()` reads `m_cfg` without a runtime config snapshot/lock
- `framedagReconcileLoop()` always starts and silently skips when URL is empty
- no health / last error / last check status
- Studio has no FrameDAG configuration UI and no `framedag` protocol option in
  the stream form (`StreamsPage` only has local import via FrameDAG)
- API Key is only in memory, no encrypted storage / masked API response design

### 1.4 Mixed-source deployment pitfall

`POST /v1/deployments` picks a worker from request `workerId`, first input
stream's `workerId`, or an active worker. It does not verify that all input
streams are hosted by the same Worker/Agent. If a local stream is on worker A
while a framedag stream is bound to worker B, the deployment on worker A cannot
subscribe to the framedag stream's `MediaStreamHub` data.

## 2. Goals and Principles

1. Remove `local / framedag_only / hybrid` semantics entirely.
2. Local ingest is always available.
3. FrameDAG is an optional runtime integration:
   - configurable/enabled/disabled/updated without restart
   - persisted in SQLite
   - API Key encrypted at rest and never returned in plaintext
4. FrameDAG hot config changes apply immediately:
   - enabling triggers reconciler for existing framedag streams
   - URL/key changes clear cached subscriptions and reconcile with new config
   - disabling blocks new FrameDAG operations and skips reconcile; local streams,
     deployments and devices are unaffected
5. Failure isolation:
   - FrameDAG disabled/unreachable/auth failure never blocks local flows
   - FrameDAG endpoints return explicit error codes
6. Mixed local + framedag deployment requires all input streams to be on the
   same Worker/Agent.

## 3. Detailed Design

### 3.1 Runtime Config Model

Replace `mediaInputPolicy` with a persisted runtime snapshot:

```cpp
struct FramedagIntegrationConfig {
    bool enabled = false;
    std::string managementUrl;   // empty = not configured
    std::string apiKey;          // plaintext only in memory; encrypted in DB
    int requestTimeoutMs = 10000;
    int64_t updatedAtMs = 0;
    std::string updatedBy;
};
```

Defaults and startup precedence:

- default: `enabled=false`, `managementUrl` empty
- DB runtime row (when present) is authoritative
- otherwise CLI/env seed is used; if `--framedag-management` /
  `FRAMEDAG_MGMT_URL` is provided, seed `enabled=true`
- no FrameDAG config means pure local operation

Persistence:

```sql
CREATE TABLE IF NOT EXISTS settings (
  key TEXT PRIMARY KEY,
  value_json TEXT NOT NULL,
  updated_at INTEGER NOT NULL,
  updated_by TEXT NOT NULL DEFAULT ''
);
```

Stored under key `framedag.integration`. API Key is encrypted via
`framedag_auth::CredentialVault::encrypt()` (`enc:v1:` envelope). API responses
only expose `hasApiKey` / `apiKeyUpdatedAtMs`, never plaintext.

### 3.2 Runtime API

New scope `settings:manage` (added to `kAllAdminScopes` and Studio scopes;
admin role bypasses scope checks as before).

```http
GET /v1/settings/framedag
```

Returns:

```json
{
  "enabled": true,
  "managementUrl": "http://127.0.0.1:3000",
  "hasApiKey": true,
  "apiKeyUpdatedAtMs": 123456789,
  "updatedAtMs": 123456789,
  "updatedBy": "admin",
  "status": {
    "reachable": true,
    "lastCheckAtMs": 123456789,
    "lastError": "",
    "version": "framedag-edge"
  }
}
```

```http
PUT /v1/settings/framedag
{
  "enabled": true,
  "managementUrl": "http://127.0.0.1:3000",
  "apiKey": "framedag_sk_...",
  "clearApiKey": false
}
```

- `enabled=true` requires non-empty valid `http://` or `https://` URL
- `apiKey` non-empty replaces; omitted/empty keeps existing;
  `clearApiKey=true` clears it
- persists + updates in-memory snapshot + audit log
  `settings.framedag.update` (no API Key in audit detail)
- best-effort DELETE old `platform-sources` subscriptions on URL/key change,
  clear `m_framedagSubs`, notify reconciler immediately

```http
POST /v1/framedag/test-connection
```

Tests supplied URL/key or current config using Edge `/health` and
`GET /v1/sessions?page=1&per_page=1` without changing state.

FrameDAG discovery proxies for Studio / API clients:

```http
GET /v1/framedag/sessions
GET /v1/framedag/sessions/:sessionId/media-streams
```

Error mapping:

| Case | HTTP | error |
|---|---|---|
| disabled / not configured | 503 | `framedag_not_configured` |
| Edge unreachable/timeout | 502 | `framedag_unavailable` |
| Edge auth failure | 502 | `framedag_auth_failed` |
| source/session missing | 404/422 | `framedag_source_not_found` |

### 3.3 Reconciler and Hot Apply

- `framedagReconcileLoop()` waits on a condition variable with 2s timeout.
- Config update notifies the CV for immediate reconciliation.
- Each tick reads a thread-safe config snapshot; skip when disabled or URL empty.
- On enable/update: existing `protocol=framedag` streams reconcile against the
  new config; cached `m_framedagSubs` are cleared.
- On disable: reconciler skips; existing stream definitions remain in DB.
  Re-enabling resumes reconciliation automatically. Local streams and DAGs are
  never affected.
- `framedagRequest()` reads a copied snapshot under mutex.

### 3.4 Control Plane and Worker Changes

Remove:

- `ControlPlaneConfig::mediaInputPolicy` and CLI/env handling
- `ControlPlaneServer` checks in `startStreamInternal()` and `POST /v1/streams`
- `WorkerConfig::mediaInputPolicy`, `WorkerService::StartStream()` mode gate and
  `platform_agent --media-input-policy`
- mode docs/tests/e2e references

Keep:

- `protocol=framedag` rejected by ordinary Worker `StartStream`
- `MediaStreamHub::createIngest()` returns nullptr for `protocol=framedag`
- local protocol handling unchanged

FrameDAG only guards FrameDAG-specific paths:

- `startFramedagStream()`, `POST /v1/framedag/local-video`, FrameDAG discovery
  proxies, FrameDAG-specific connection test
- creation of framedag streams may be persisted while disabled; start fails with
  `503 framedag_not_configured`

### 3.5 Mixed-Source Deployment Validation

Validate all deployment input streams resolve to one target worker on
create/start/reconcile:

- explicit request `workerId` wins
- otherwise collect non-empty input `workerId`s; if multiple distinct values ->
  reject `409 mixed_worker_inputs`
- framedag streams require the deployment target worker to match the
  PlatformAgent hosting the subscription; empty worker is assigned during
  startup
- local streams with empty worker can use the target worker

### 3.6 Studio Changes

Settings page adds a FrameDAG Integration tab:

- enabled toggle, Edge API URL, API Key password input (write-only placeholder),
  clear API key option
- Save / Test Connection
- status badge: enabled/disabled, reachable/unreachable, last check/error

Streams page:

- add `framedag` protocol option/meta
- when FrameDAG disabled, show disabled hint and link to Settings; local
  protocols remain fully usable
- when enabled, support:
  - importing local video (`POST /v1/framedag/local-video`)
  - creating a framedag stream from existing session/media stream via discovery
    proxy APIs (tracks video/audio + worker selection)
- edit form preserves framedag source fields

### 3.7 Compatibility and Migration

- Existing local streams require no migration and remain usable regardless of
  FrameDAG configuration.
- Existing `protocol=framedag` stream definitions remain in DB; once configured
  and enabled, reconciler reattaches subscriptions.
- `--media-input-policy` / `FRAMEDAG_MEDIA_INPUT_POLICY`: semantics removed;
  temporary accept with deprecated warning without effect, then docs/scripts
  removed.
- `--framedag-management` / `--framedag-api-key` remain as initial seed; DB
  runtime config wins after startup.

## 4. Test Plan

### 4.1 Config and Persistence

- default disabled + local works
- CLI/env seed enables when URL provided
- `PUT/GET /v1/settings/framedag` persistence across restart
- API key encrypted (`enc:v1:`) in DB, never returned plaintext
- invalid URL / enabled without URL -> 400
- `settings:manage` authorization
- `test-connection` success/failure against mock Edge

### 4.2 Mode Removal

- local protocols accepted while FrameDAG enabled/disabled
- Worker local `StartStream` works
- Worker ordinary `StartStream` with `protocol=framedag` still rejected

### 4.3 Runtime FrameDAG Lifecycle

Mock Edge server test:

1. start with FrameDAG disabled, local stream works
2. runtime enable -> local-video import / framedag stream + platform-sources
3. URL/key update -> old subscription cleanup, new config used
4. disable -> new FrameDAG calls 503, local stream remains running
5. re-enable -> existing framedag stream reconciles

### 4.4 Mixed-Source DAG

- one worker with local + framedag inputs: both can run and feed multi-input DAG
- different workers -> `409 mixed_worker_inputs`
- FrameDAG disabled/unreachable: local-only DAG runs; framedag-bound deployment
  reports source unavailable

### 4.5 E2E

`scripts/e2e_framedag_agent.sh`:

1. start control plane without `--media-input-policy`
2. verify local source works before FrameDAG config
3. runtime configure FrameDAG via settings API
4. import local video through `/v1/framedag/local-video`
5. verify local + framedag simultaneously online and DAG events
6. disable FrameDAG: local still works, new FrameDAG calls rejected
7. re-enable resumes

### 4.6 Studio

- `npm run build`
- Settings can save/clear/test without exposing API key
- Streams shows local always; FrameDAG options gated by enabled state

## 5. Implementation Phases

1. Remove mode policy from control plane, worker, platform_agent, tests/docs.
2. Add settings persistence, encrypted API key, runtime config snapshot,
   settings/test-connection APIs, reconciler hot apply.
3. Add Studio settings UI and Streams FrameDAG source support + discovery proxies.
4. Add mixed-worker deployment validation, mixed-source tests, e2e update and
   documentation sync.
