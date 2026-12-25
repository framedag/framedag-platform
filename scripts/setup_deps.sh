#!/usr/bin/env bash
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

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

echo "[FrameDAG] Platform core dependencies ready. Native ONNX Runtime/LibTorch backends are built by example packs."
