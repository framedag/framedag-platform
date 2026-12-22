#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ORT_VERSION="${ORT_VERSION:-1.32.0}"
ORT_DIR="${ROOT_DIR}/third_party/onnxruntime"
ORT_TGZ="${ROOT_DIR}/third_party/onnxruntime-linux-x64-${ORT_VERSION}.tgz"

echo "[VisionFlow] Installing system dependencies (OpenCV, NumPy, zlib)..."
sudo apt-get update -qq
sudo apt-get install -y -qq libopencv-dev python3-numpy zlib1g-dev

if [[ ! -f "${ORT_DIR}/lib/libonnxruntime.so" ]]; then
  echo "[VisionFlow] Downloading ONNX Runtime C++ SDK v${ORT_VERSION}..."
  mkdir -p "${ROOT_DIR}/third_party"
  if command -v gh >/dev/null 2>&1; then
    gh release download "v${ORT_VERSION}" --repo microsoft/onnxruntime \
      --pattern "onnxruntime-linux-x64-${ORT_VERSION}.tgz" \
      --dir "${ROOT_DIR}/third_party" --clobber
  else
    curl -fSL -o "${ORT_TGZ}" \
      "https://github.com/microsoft/onnxruntime/releases/download/v${ORT_VERSION}/onnxruntime-linux-x64-${ORT_VERSION}.tgz"
  fi
  rm -rf "${ORT_DIR}"
  mkdir -p "${ORT_DIR}"
  tar -xzf "${ORT_TGZ}" -C "${ORT_DIR}" --strip-components=1
  rm -f "${ORT_TGZ}"
fi

echo "[VisionFlow] Dependencies ready (ONNX Runtime at ${ORT_DIR})."
