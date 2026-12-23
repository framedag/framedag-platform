#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${FRAMEDAG_BUILD_DIR:-$ROOT_DIR/build}"
DATA_DIR="${FRAMEDAG_DATA_DIR:-$ROOT_DIR/framedag_data}"
ADMIN_USER="${FRAMEDAG_ADMIN_USER:-admin}"
ADMIN_PASSWORD="${FRAMEDAG_ADMIN_PASSWORD:-framedag-admin-change-me}"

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
echo "To run Studio UI:         npm --prefix studio run dev"

wait
