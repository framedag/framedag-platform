#!/usr/bin/env bash
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

# End-to-end integration test:
#   framedag platform-source subscription -> framedag_platform_agent -> MediaStreamHub -> DAG -> events
# Uses dedicated loopback ports and temporary data/pid dirs.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FRAMEDAG_ROOT="${FRAMEDAG_ROOT:-/home/laplaceliu/Source/laplaceliu/framedag}"
FRAMEDAG_EDGE_ROOT="${FRAMEDAG_EDGE_ROOT:-/home/laplaceliu/Source/laplaceliu/framedag-edge}"
PLATFORM_BUILD="${PLATFORM_BUILD:-${ROOT_DIR}/build}"
FRAMEDAG_BUILD="${FRAMEDAG_BUILD_DIR:-${FRAMEDAG_ROOT}/build}"
FRAMEDAG_EDGE_BUILD="${FRAMEDAG_EDGE_BUILD_DIR:-${FRAMEDAG_EDGE_ROOT}/build}"

AGENT_BIN="${PLATFORM_BUILD}/services/platform_agent/framedag_platform_agent"
CP_BIN="${PLATFORM_BUILD}/services/control_plane/framedag_control_plane"
PLUGIN_DIR="${PLATFORM_BUILD}/plugins"
if [[ ! -x "${AGENT_BIN}" || ! -x "${CP_BIN}" ]]; then
  echo "Missing platform/agent binaries. Build with -DFRAMEDAG_AGENT_ROOT/-DFRAMEDAG_AGENT_BUILD first." >&2
  exit 2
fi

export FRAMEDAG_ROOT
export FRAMEDAG_BUILD_DIR="${FRAMEDAG_BUILD}"
export FRAMEDAG_IP="127.0.0.1"
export FRAMEDAG_PID_DIR="$(mktemp -d /tmp/framedag-agent-e2e-pid.XXXXXX)"
export FRAMEDAG_LOG_DIR="${FRAMEDAG_PID_DIR}/logs"
export FRAMEDAG_DB_PATH="${FRAMEDAG_PID_DIR}/framedag_edge.db"
export FRAMEDAG_RECORDING_DIR="${FRAMEDAG_PID_DIR}/recordings"
E2E_BASE="${FRAMEDAG_E2E_PORT_BASE:-$((30000 + ($$ % 20000)))}"
export FRAMEDAG_CLUSTER_PORT=$((E2E_BASE + 0))
export FRAMEDAG_WEBRTC_PORT=$((E2E_BASE + 1))
export FRAMEDAG_AUDIO_PORT=$((E2E_BASE + 2))
export FRAMEDAG_VIDEO_PORT=$((E2E_BASE + 3))
export FRAMEDAG_MEDIA_HUB_PORT=$((E2E_BASE + 4))
export FRAMEDAG_RECORDING_PORT=$((E2E_BASE + 5))
export FRAMEDAG_STREAMING_PORT=$((E2E_BASE + 6))
export FRAMEDAG_SIP_GRPC_PORT=$((E2E_BASE + 8))
export FRAMEDAG_SIP_UDP_PORT=$((E2E_BASE + 9))
export FRAMEDAG_EDGE_API_PORT=$((E2E_BASE + 10))
export FRAMEDAG_PORTAL_PORT=$((E2E_BASE + 11))
export FRAMEDAG_PLATFORM_AGENT_PORT=$((E2E_BASE + 12))
export FRAMEDAG_BOOTSTRAP_API_KEY="framedag_sk_e2e.0123456789abcdef0123456789abcdef"
export FRAMEDAG_PLATFORM_AGENT_BIN="${AGENT_BIN}"
export FRAMEDAG_PLATFORM_AGENT_ID="platform-1"
export FRAMEDAG_PLATFORM_CONTROL="127.0.0.1:$((E2E_BASE + 14))"
export FRAMEDAG_PLATFORM_PLUGIN_DIR="${PLUGIN_DIR}"

CP_PORT="${CP_PORT:-$((E2E_BASE + 13))}"
CP_GRPC_PORT="${CP_GRPC_PORT:-$((E2E_BASE + 14))}"
CP_DATA_DIR="$(mktemp -d /tmp/framedag-agent-e2e-cp.XXXXXX)"
MEDIA_FILE="${FRAMEDAG_PID_DIR}/e2e.webm"
CP_PID=""

cleanup() {
  set +e
  if [[ -n "${CP_PID}" ]] && kill -0 "${CP_PID}" 2>/dev/null; then
    kill "${CP_PID}" 2>/dev/null || true
    wait "${CP_PID}" 2>/dev/null || true
  fi
  FRAMEDAG_EDGE_BUILD_DIR="${FRAMEDAG_EDGE_BUILD}" FRAMEDAG_PID_DIR="${FRAMEDAG_PID_DIR}" \
    bash "${FRAMEDAG_EDGE_ROOT}/scripts/start_edge.sh" stop >/dev/null 2>&1 || true
  FRAMEDAG_PID_DIR="${FRAMEDAG_PID_DIR}" FRAMEDAG_PLATFORM_AGENT_BIN="${AGENT_BIN}" \
    FRAMEDAG_PLATFORM_AGENT_ID="platform-1" bash "${FRAMEDAG_ROOT}/scripts/start_framedag.sh" stop >/dev/null 2>&1 || true
  rm -rf "${CP_DATA_DIR}"
}
trap cleanup EXIT INT TERM

echo "[1/8] Generating test media (VP8 + Opus)"
ffmpeg -y -hide_banner -loglevel error \
  -f lavfi -i testsrc=size=320x240:rate=15 \
  -f lavfi -i sine=frequency=440:sample_rate=48000 \
  -t 75 -c:v libvpx -b:v 300k -deadline realtime -cpu-used 8 -g 15 \
  -c:a libopus -ac 2 "${MEDIA_FILE}"

echo "[2/8] Starting framedag media core + framedag-edge + framedag_platform_agent"
bash "${FRAMEDAG_ROOT}/scripts/start_framedag.sh" start >/dev/null
FRAMEDAG_EDGE_BUILD_DIR="${FRAMEDAG_EDGE_BUILD}" bash "${FRAMEDAG_EDGE_ROOT}/scripts/start_edge.sh" start >/dev/null
for i in $(seq 1 40); do
  if curl -fsS -m 1 "http://127.0.0.1:${FRAMEDAG_EDGE_API_PORT}/health" >/dev/null 2>&1; then break; fi
  sleep 0.25
done
sleep 1
if ! kill -0 "$(cat "${FRAMEDAG_PID_DIR}/platform_agent.pid" 2>/dev/null)" 2>/dev/null; then
  echo "platform_agent failed to start; see ${FRAMEDAG_PID_DIR}/logs/platform_agent.log" >&2
  exit 1
fi

echo "[3/8] Starting platform control plane (runtime-configured FrameDAG)"
"${CP_BIN}" --host 127.0.0.1 --port "${CP_PORT}" \
  --grpc-host 127.0.0.1 --grpc-port "${CP_GRPC_PORT}" \
  --data-dir "${CP_DATA_DIR}" --admin-user admin --admin-password e2e-pass \
  >"${FRAMEDAG_PID_DIR}/platform_cp.log" 2>&1 &
CP_PID=$!
for i in $(seq 1 40); do
  if curl -fsS -m 1 "http://127.0.0.1:${CP_PORT}/health" >/dev/null 2>&1; then break; fi
  sleep 0.25
done
sleep 1

KEY="${FRAMEDAG_BOOTSTRAP_API_KEY}"
MGMT="http://127.0.0.1:${FRAMEDAG_EDGE_API_PORT}"
CP="http://127.0.0.1:${CP_PORT}"
TOKEN_JSON="$(curl -fsS -m 10 -H 'Content-Type: application/json' \
  -d '{"username":"admin","password":"e2e-pass"}' "${CP}/v1/auth/login")"
TOKEN="$(printf '%s' "${TOKEN_JSON}" | python3 -c 'import sys,json;print(json.load(sys.stdin)["accessToken"])')"

echo "[4/8] Verifying local source with FrameDAG disabled, then enabling FrameDAG at runtime"
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d "{\"id\":\"str_local_e2e\",\"name\":\"Local file camera\",\"protocol\":\"file\",\"uri\":\"${MEDIA_FILE}\",\"ingestMode\":\"pull\",\"lifecycleMode\":\"always_on\",\"workerId\":\"platform-1\",\"extra\":{\"loop\":true}}" \
  "${CP}/v1/streams" >/dev/null
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -X POST "${CP}/v1/streams/str_local_e2e/start" >/dev/null
LOCAL_ONLINE=0
for i in $(seq 1 80); do
  LOCAL_STATUS_JSON="$(curl -fsS -m 5 -H "Authorization: Bearer ${TOKEN}" "${CP}/v1/streams/str_local_e2e")"
  LOCAL_ONLINE="$(printf '%s' "${LOCAL_STATUS_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);print(1 if d.get("status")=="online" and int(d.get("width",0))>0 else 0)')"
  if [[ "${LOCAL_ONLINE}" == "1" ]]; then break; fi
  sleep 0.25
done
[[ "${LOCAL_ONLINE}" == "1" ]] || { echo "Local file stream did not go online while FrameDAG disabled: ${LOCAL_STATUS_JSON}" >&2; exit 1; }

FD_CFG_JSON="$(curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" "${CP}/v1/settings/framedag")"
printf '%s' "${FD_CFG_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);assert d.get("enabled") is False and d.get("managementUrl")=="", d'
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' -X PUT \
  -d "{\"enabled\":true,\"managementUrl\":\"http://127.0.0.1:${FRAMEDAG_EDGE_API_PORT}\",\"apiKey\":\"${KEY}\"}" \
  "${CP}/v1/settings/framedag" >/dev/null
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d '{}' "${CP}/v1/framedag/test-connection" \
  | python3 -c 'import sys,json;d=json.load(sys.stdin);assert d.get("ok"), d'

echo "[4b/8] Importing local video via Platform -> FrameDAG upload/session/streaming-in"
python3 - "${MEDIA_FILE}" "${FRAMEDAG_PID_DIR}/import_local_video.json" <<'PY'
import base64, json, sys
data = open(sys.argv[1], "rb").read()
payload = {
    "id": "str_fd_e2e",
    "name": "FrameDAG camera",
    "filename": "e2e.webm",
    "contentBase64": base64.b64encode(data).decode("ascii"),
    "workerId": "platform-1",
    "transportProtocol": "tcp",
    "autoStart": True,
}
with open(sys.argv[2], "w", encoding="utf-8") as out:
    json.dump(payload, out)
PY
IMPORT_JSON="$(curl -fsS -m 60 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  --data-binary @"${FRAMEDAG_PID_DIR}/import_local_video.json" "${CP}/v1/framedag/local-video")"
SESSION_ID="$(printf '%s' "${IMPORT_JSON}" | python3 -c 'import sys,json;print(json.load(sys.stdin)["sessionId"])')"
SRC_STREAM_ID="$(printf '%s' "${IMPORT_JSON}" | python3 -c 'import sys,json;print(json.load(sys.stdin)["mediaStreamId"])')"
printf '%s' "${IMPORT_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);assert d.get("createdSession") and d["stream"]["protocol"]=="framedag" and d["stream"]["extra"]["framedag"]["managedStreamingIn"], d'

echo "[5/8] Verifying imported framedag stream and subscription"
# Stream is created and started by /v1/framedag/local-video; just wait until it is online.
ONLINE=0
for i in $(seq 1 60); do
  STATUS_JSON="$(curl -fsS -m 5 -H "Authorization: Bearer ${TOKEN}" "${CP}/v1/streams/str_fd_e2e")"
  ONLINE="$(printf '%s' "${STATUS_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);print(1 if d.get("status")=="online" and int(d.get("width",0))>0 and int(d.get("height",0))>0 else 0)')"
  if [[ "${ONLINE}" == "1" ]]; then break; fi
  sleep 0.25
done
if [[ "${ONLINE}" != "1" ]]; then
  echo "Stream did not reach online with video frames: ${STATUS_JSON}" >&2
  tail -40 "${FRAMEDAG_PID_DIR}/platform_cp.log" >&2 || true
  tail -40 "${FRAMEDAG_PID_DIR}/logs/platform_agent.log" >&2 || true
  exit 1
fi
echo "    stream online: $(printf '%s' "${STATUS_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);print(d.get("status"), d.get("width"), "x", d.get("height"))')"

echo "[6/8] Deploying pipeline and waiting for events"
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d '{"id":"pipe_fd_e2e","name":"fd e2e contour","dag":{"id":"fd-e2e","nodes":[{"id":"src","type":"source.test_pattern","inputs":{}},{"id":"prep","type":"cv.preprocess","inputs":{"blur_kernel":3}},{"id":"contour","type":"cv.threshold_contour","inputs":{"threshold":150,"min_area":50,"label":"block"}}],"edges":[{"from":"src","to":"prep"},{"from":"prep","to":"contour"}]}}' \
  "${CP}/v1/pipelines" >/dev/null
curl -fsS -m 15 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d '{"id":"dep_fd_e2e","name":"fd e2e dep","pipelineId":"pipe_fd_e2e","streamId":"str_fd_e2e","workerId":"platform-1","autoStart":true}' \
  "${CP}/v1/deployments" >/dev/null

EVENT_COUNT=0
for i in $(seq 1 80); do
  EVENTS_JSON="$(curl -fsS -m 5 -H "Authorization: Bearer ${TOKEN}" "${CP}/v1/events?deploymentId=dep_fd_e2e&limit=5")"
  EVENT_COUNT="$(printf '%s' "${EVENTS_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);print(int(d.get("count",0)))')"
  if [[ "${EVENT_COUNT}" -gt 0 ]]; then break; fi
  sleep 0.25
done
if [[ "${EVENT_COUNT}" -le 0 ]]; then
  echo "No events generated from framedag-sourced stream" >&2
  exit 1
fi
printf '%s' "${EVENTS_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);e=d["events"][0];print("    event:", e["eventType"], "stream=", e["streamId"], "deploy=", e["deploymentId"], "size=", e["imageWidth"], "x", e["imageHeight"])'

# Deploy the same DAG on the local file stream while the framedag stream is active.
curl -fsS -m 15 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d '{"id":"dep_local_e2e","name":"local e2e dep","pipelineId":"pipe_fd_e2e","streamId":"str_local_e2e","workerId":"platform-1","autoStart":true}' \
  "${CP}/v1/deployments" >/dev/null
LOCAL_EVENT_COUNT=0
for i in $(seq 1 80); do
  LOCAL_EVENTS_JSON="$(curl -fsS -m 5 -H "Authorization: Bearer ${TOKEN}" "${CP}/v1/events?deploymentId=dep_local_e2e&limit=5")"
  LOCAL_EVENT_COUNT="$(printf '%s' "${LOCAL_EVENTS_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);print(int(d.get("count",0)))')"
  if [[ "${LOCAL_EVENT_COUNT}" -gt 0 ]]; then break; fi
  sleep 0.25
done
[[ "${LOCAL_EVENT_COUNT}" -gt 0 ]] || { echo "No events generated from local-sourced stream while FrameDAG active" >&2; exit 1; }
printf '%s' "${LOCAL_EVENTS_JSON}" | python3 -c 'import sys,json;d=json.load(sys.stdin);e=d["events"][0];print("    local event:", e["eventType"], "stream=", e["streamId"], "deploy=", e["deploymentId"])'

echo "[6b/8] Deploying Python audio_probe_py operator to verify FramePacket.audio -> Python SDK audio view"
PY_SANDBOX="${ROOT_DIR}/python_sandbox"
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d "{\"id\":\"pipe_fd_audio\",\"name\":\"fd e2e audio\",\"dag\":{\"id\":\"fd-audio\",\"nodes\":[{\"id\":\"src\",\"type\":\"source.test_pattern\",\"inputs\":{}},{\"id\":\"py\",\"type\":\"python.sandbox_op\",\"inputs\":{\"operator\":\"audio_probe_py\",\"sandbox_dir\":\"${PY_SANDBOX}\",\"label\":\"e2e_audio\",\"timeout_ms\":3000}}],\"edges\":[{\"from\":\"src\",\"to\":\"py\"}]}}" \
  "${CP}/v1/pipelines" >/dev/null
curl -fsS -m 15 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d '{"id":"dep_fd_audio","name":"fd e2e audio dep","pipelineId":"pipe_fd_audio","streamId":"str_fd_e2e","workerId":"platform-1","autoStart":true}' \
  "${CP}/v1/deployments" >/dev/null
AUDIO_OK=0
for i in $(seq 1 80); do
  AEVENTS_JSON="$(curl -fsS -m 5 -H "Authorization: Bearer ${TOKEN}" "${CP}/v1/events?deploymentId=dep_fd_audio&limit=10")"
  AUDIO_OK="$(printf '%s' "${AEVENTS_JSON}" | python3 -c 'import sys,json
d=json.load(sys.stdin)
for e in d.get("events",[]):
    p=e.get("payload",{})
    ap=p.get("audio_probe") if isinstance(p,dict) else None
    if not isinstance(ap,dict) and isinstance(p,dict) and p.get("has_audio"):
        ap=p
    if isinstance(ap,dict) and ap.get("has_audio") and int(ap.get("samples_per_channel",0))>0 and float(ap.get("rms",0) or 0)>0:
        print(1); break
else: print(0)')"
  if [[ "${AUDIO_OK}" == "1" ]]; then break; fi
  sleep 0.25
done
if [[ "${AUDIO_OK}" != "1" ]]; then
  echo "Python audio_probe_py did not receive PCM audio: ${AEVENTS_JSON}" >&2
  tail -40 "${FRAMEDAG_PID_DIR}/logs/platform_agent.log" >&2 || true
  exit 1
fi
printf '%s' "${AEVENTS_JSON}" | python3 -c 'import sys,json
d=json.load(sys.stdin)
for e in d.get("events",[]):
    p=(e.get("payload") or {})
    ap=p.get("audio_probe") if isinstance(p,dict) else None
    if not isinstance(ap,dict) and isinstance(p,dict) and p.get("has_audio"):
        ap=p
    if isinstance(ap,dict):
        print("    audio_probe:", "rate=", ap.get("sample_rate"), "ch=", ap.get("channels"), "samples=", ap.get("samples_per_channel"), "rms=", ap.get("rms")); break'

echo "[7/8] Verifying audio+video frames reached framedag_platform_agent / MediaStreamHub"
cat > "${FRAMEDAG_PID_DIR}/agent_query.cpp" <<'CPP'
#include <iostream>
#include <grpcpp/grpcpp.h>
#include "platform_agent.grpc.pb.h"
int main(int argc, char** argv) {
  const std::string addr = argc > 1 ? argv[1] : "127.0.0.1:51080";
  auto ch = grpc::CreateChannel(addr, grpc::InsecureChannelCredentials());
  auto stub = framedag::platform_agent::PlatformAgent::NewStub(ch);
  grpc::ClientContext ctx;
  framedag::Empty req;
  framedag::platform_agent::MediaSessionList rep;
  auto st = stub->ListMediaSessions(&ctx, req, &rep);
  if (!st.ok()) { std::cerr << st.error_message() << "\n"; return 1; }
  for (const auto& s : rep.sessions()) {
    std::cout << s.platform_stream_id() << " video=" << s.videoframes()
              << " audio=" << s.audioframes() << " status=" << s.status() << "\n";
  }
  return 0;
}
CPP
g++ -std=c++20 -O2 "${FRAMEDAG_PID_DIR}/agent_query.cpp" \
  -I"${FRAMEDAG_BUILD}/source/protos" \
  "${FRAMEDAG_BUILD}/source/protos/libframedag_protos.a" \
  -lgrpc++ -lgrpc -lgpr -lprotobuf -pthread -o "${FRAMEDAG_PID_DIR}/agent_query"
AGENT_STATUS="$("${FRAMEDAG_PID_DIR}/agent_query" "127.0.0.1:${FRAMEDAG_PLATFORM_AGENT_PORT}")"
echo "    ${AGENT_STATUS}"
printf '%s' "${AGENT_STATUS}" | python3 -c 'import sys,re;t=sys.stdin.read();m=re.search(r"video=(\d+)\s+audio=(\d+)",t);assert m and int(m.group(1))>0 and int(m.group(2))>0, t'

echo "[8/8] Verifying local-video validation, runtime disable isolation, reconciler drift replacement, and subscription cleanup"
HTTP_CODE="$(curl -sS -m 10 -o "${FRAMEDAG_PID_DIR}/reject-local-video.json" -w '%{http_code}' \
  -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d '{}' "${CP}/v1/framedag/local-video")"
[[ "${HTTP_CODE}" == "400" ]] || { echo "Expected 400 for missing local-video source, got ${HTTP_CODE}" >&2; exit 1; }
# Runtime disable: FrameDAG endpoints reject new work, local stream remains online.
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' -X PUT \
  -d '{"enabled":false}' "${CP}/v1/settings/framedag" >/dev/null
HTTP_CODE="$(curl -sS -m 10 -o "${FRAMEDAG_PID_DIR}/reject-disabled.json" -w '%{http_code}' \
  -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' \
  -d '{"filename":"x.webm","contentBase64":"eA=="}' "${CP}/v1/framedag/local-video")"
[[ "${HTTP_CODE}" == "503" ]] || { echo "Expected 503 for FrameDAG local-video while disabled, got ${HTTP_CODE}" >&2; exit 1; }
LOCAL_AFTER_DISABLE="$(curl -fsS -m 5 -H "Authorization: Bearer ${TOKEN}" "${CP}/v1/streams/str_local_e2e")"
printf '%s' "${LOCAL_AFTER_DISABLE}" | python3 -c 'import sys,json;d=json.load(sys.stdin);assert d.get("status") in ("online","connecting","reconnecting"), d'
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' -X PUT \
  -d '{"enabled":true}' "${CP}/v1/settings/framedag" >/dev/null
# Create a second publisher stream in the same media session and repoint the platform
# source to it; the control-plane reconciler must replace the subscription.
STREAM2_JSON="$(curl -fsS -m 15 -H "Authorization: Bearer ${KEY}" -H 'Content-Type: application/json' \
  -d "{\"url\":\"${MEDIA_FILE}\",\"transportProtocol\":\"tcp\"}" \
  "${MGMT}/v1/sessions/${SESSION_ID}/streaming-ins")"
SRC_STREAM2_ID="$(printf '%s' "${STREAM2_JSON}" | python3 -c 'import sys,json;print(json.load(sys.stdin)["id"])')"
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -H 'Content-Type: application/json' -X PUT \
  -d "{\"source\":{\"type\":\"framedag\",\"instanceId\":\"default\",\"sessionId\":\"${SESSION_ID}\",\"mediaStreamId\":\"${SRC_STREAM2_ID}\",\"tracks\":{\"video\":true,\"audio\":true}}}" \
  "${CP}/v1/streams/str_fd_e2e" >/dev/null
REPLACED=0
for i in $(seq 1 40); do
  SUBS="$(curl -fsS -m 10 -H "Authorization: Bearer ${KEY}" "${MGMT}/v1/sessions/${SESSION_ID}/platform-sources")"
  REPLACED="$(printf '%s' "${SUBS}" | python3 -c "import sys,json
d=json.load(sys.stdin)
print(1 if len(d)==1 and d[0].get('platformStreamId')=='str_fd_e2e' and d[0].get('fromMediaStreamId')=='${SRC_STREAM2_ID}' else 0)")"
  if [[ "${REPLACED}" == "1" ]]; then break; fi
  sleep 0.5
done
if [[ "${REPLACED}" != "1" ]]; then
  echo "Reconciler did not replace subscription on source drift: ${SUBS}" >&2
  exit 1
fi
echo "    reconciler replaced platform-source subscription (${SRC_STREAM_ID} -> ${SRC_STREAM2_ID})"
curl -fsS -m 10 -H "Authorization: Bearer ${TOKEN}" -X POST "${CP}/v1/streams/str_fd_e2e/stop" >/dev/null
sleep 0.5
SUBS="$(curl -fsS -m 10 -H "Authorization: Bearer ${KEY}" "${MGMT}/v1/sessions/${SESSION_ID}/platform-sources")"
printf '%s' "${SUBS}" | python3 -c 'import sys,json;d=json.load(sys.stdin);assert d==[], d'
echo "    runtime disable rejected FrameDAG (503), local stream stayed online, subscription removed after stop"
echo "PASS: framedag PlatformAgent -> MediaStreamHub video+audio -> DAG/events end-to-end"
