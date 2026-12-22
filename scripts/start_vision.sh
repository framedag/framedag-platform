#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${VISION_BUILD_DIR:-$ROOT_DIR/build}"
DATA_DIR="${VISION_DATA_DIR:-$ROOT_DIR/vision_data}"
ADMIN_USER="${VISION_ADMIN_USER:-admin}"
ADMIN_PASSWORD="${VISION_ADMIN_PASSWORD:-vision-admin-change-me}"

CP_HTTP_PORT="${VISION_HTTP_PORT:-4000}"
CP_GRPC_PORT="${VISION_CTRL_GRPC_PORT:-50081}"
WORKER_GRPC_PORT="${VISION_WORKER_GRPC_PORT:-50080}"

cleanup() {
  echo "Stopping VisionFlow services..."
  kill "${WORKER_PID:-}" "${CP_PID:-}" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

"$BUILD_DIR/services/control_plane/vision_control_plane" \
  --host 127.0.0.1 \
  --port "$CP_HTTP_PORT" \
  --grpc-host 127.0.0.1 \
  --grpc-port "$CP_GRPC_PORT" \
  --data-dir "$DATA_DIR" \
  --admin-user "$ADMIN_USER" \
  --admin-password "$ADMIN_PASSWORD" &
CP_PID=$!

sleep 1

"$BUILD_DIR/services/engine_worker/vision_worker" \
  --worker-id "${VISION_WORKER_ID:-worker-1}" \
  --ip 127.0.0.1 \
  --port "$WORKER_GRPC_PORT" \
  --plugin-dir "$BUILD_DIR/plugins" \
  --control "127.0.0.1:$CP_GRPC_PORT" &
WORKER_PID=$!

echo "VisionFlow Control Plane: http://127.0.0.1:$CP_HTTP_PORT (gRPC :$CP_GRPC_PORT)"
echo "VisionFlow Worker:        127.0.0.1:$WORKER_GRPC_PORT"
echo "To run Studio UI:         npm --prefix studio run dev"

wait
