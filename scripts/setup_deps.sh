#!/usr/bin/env bash
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ORT_VERSION="${ORT_VERSION:-1.32.0}"
ORT_DIR="${ROOT_DIR}/third_party/onnxruntime"
ORT_TGZ="${ROOT_DIR}/third_party/onnxruntime-linux-x64-${ORT_VERSION}.tgz"

echo "[FrameDAG] Checking C++20 compiler (std::format required; GCC >= 13)..."
if ! printf '#include <format>\nint main(){auto s=std::format("{}",1);return s.empty();}\n' \
    | g++ -std=c++20 -x c++ - -fsyntax-only >/dev/null 2>&1; then
  echo "[FrameDAG] ERROR: g++ with C++20 <format> is required (GCC >= 13; validated with GCC 14.3)." >&2
  echo "[FrameDAG] On Ubuntu 22.04: add-apt-repository ppa:ubuntu-toolchain-r/test && apt install g++-14 && update-alternatives" >&2
  exit 1
fi

echo "[FrameDAG] Installing system dependencies (OpenCV, NumPy, zlib)..."
sudo apt-get update -qq
sudo apt-get install -y -qq libopencv-dev python3-numpy zlib1g-dev

if [[ ! -f "${ORT_DIR}/lib/libonnxruntime.so" ]]; then
  echo "[FrameDAG] Downloading ONNX Runtime C++ SDK v${ORT_VERSION}..."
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

echo "[FrameDAG] Dependencies ready (ONNX Runtime at ${ORT_DIR})."
