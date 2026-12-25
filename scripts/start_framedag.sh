#!/usr/bin/env bash
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${FRAMEDAG_BUILD_DIR:-$ROOT_DIR/build}"
DATA_DIR="${FRAMEDAG_DATA_DIR:-$ROOT_DIR/framedag_data}"
ADMIN_USER="${FRAMEDAG_ADMIN_USER:-admin}"
GENERATED_ADMIN_PASSWORD=0
if [[ -z "${FRAMEDAG_ADMIN_PASSWORD:-}" ]]; then
  ADMIN_PASSWORD="$(openssl rand -hex 12 2>/dev/null || date +%s%N | sha256sum | cut -c1-24)"
  GENERATED_ADMIN_PASSWORD=1
else
  ADMIN_PASSWORD="$FRAMEDAG_ADMIN_PASSWORD"
fi

CP_HTTP_PORT="${FRAMEDAG_HTTP_PORT:-4000}"
CP_GRPC_PORT="${FRAMEDAG_CTRL_GRPC_PORT:-50081}"
WORKER_GRPC_PORT="${FRAMEDAG_WORKER_GRPC_PORT:-50080}"

cleanup() {
  echo "Stopping FrameDAG services..."
  kill "${WORKER_PID:-}" "${CP_PID:-}" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

"$BUILD_DIR/services/control_plane/framedag_control_plane" \
  --host 127.0.0.1 \
  --port "$CP_HTTP_PORT" \
  --grpc-host 127.0.0.1 \
  --grpc-port "$CP_GRPC_PORT" \
  --data-dir "$DATA_DIR" \
  --admin-user "$ADMIN_USER" \
  --admin-password "$ADMIN_PASSWORD" &
CP_PID=$!

sleep 1

if [[ -z "${FRAMEDAG_PYTHON_BIN:-}" && -x /opt/framedag-python/bin/python ]]; then
  export FRAMEDAG_PYTHON_BIN=/opt/framedag-python/bin/python
fi

"$BUILD_DIR/services/engine_worker/framedag_worker" \
  --worker-id "${FRAMEDAG_WORKER_ID:-worker-1}" \
  --ip 127.0.0.1 \
  --port "$WORKER_GRPC_PORT" \
  --plugin-dir "$BUILD_DIR/plugins" \
  --control "127.0.0.1:$CP_GRPC_PORT" &
WORKER_PID=$!

echo "FrameDAG Control Plane: http://127.0.0.1:$CP_HTTP_PORT (gRPC :$CP_GRPC_PORT)"
echo "FrameDAG Worker:        127.0.0.1:$WORKER_GRPC_PORT"
if [[ "$GENERATED_ADMIN_PASSWORD" == "1" ]]; then
  echo "Generated admin password (login as $ADMIN_USER): $ADMIN_PASSWORD"
  echo "  Set FRAMEDAG_ADMIN_PASSWORD to use a fixed password."
fi
echo "To run Studio UI:         npm --prefix studio run dev"

wait
