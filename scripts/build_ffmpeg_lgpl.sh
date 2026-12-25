#!/usr/bin/env bash
# Copyright (C) <2026> FrameDAG Platform
# SPDX-License-Identifier: Apache-2.0
#
# Build and verify an LGPL-only FFmpeg (default 6.1.2, pinned commit) for
# FrameDAG Platform binary/container redistribution.
#
#   --disable-gpl --disable-nonfree --disable-version3
#
# Optional external libraries are enabled only when their development
# pkg-config files are present (libvpx, libopus, libaom, libsvtav1, openh264,
# OpenSSL, zlib). GPL-licensed libraries (libx264/libx265) are never enabled.
#
# Usage:
#   scripts/build_ffmpeg_lgpl.sh [--prefix DIR] [--build-dir DIR] [--jobs N]
set -euo pipefail

PREFIX="${FFMPEG_PREFIX:-/opt/framedag-deps/ffmpeg}"
BUILD_DIR="${FFMPEG_BUILD_DIR:-/tmp/framedag-ffmpeg-build}"
JOBS="${JOBS:-$(nproc)}"
FFMPEG_REPO="${FFMPEG_REPO:-https://git.ffmpeg.org/ffmpeg.git}"
# FFmpeg n6.1.2 (tag object 74a316ad..., commit b1a45341...).
FFMPEG_COMMIT="${FFMPEG_COMMIT:-b1a4534186ca51b0457579fc05a5739eb2cc45cd}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --prefix) PREFIX="$2"; shift 2 ;;
    --build-dir) BUILD_DIR="$2"; shift 2 ;;
    --jobs) JOBS="$2"; shift 2 ;;
    -h|--help) sed -n '1,25p' "$0"; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; exit 2 ;;
  esac
done

SRC_DIR="${BUILD_DIR}/ffmpeg-src"
mkdir -p "${BUILD_DIR}"

if [[ ! -f "${SRC_DIR}/.framedag-ffmpeg-pinned" ]]; then
  echo "[ffmpeg-lgpl] Fetching FFmpeg ${FFMPEG_COMMIT}"
  rm -rf "${SRC_DIR}"
  mkdir -p "${SRC_DIR}"
  git -C "${SRC_DIR}" init -q
  git -C "${SRC_DIR}" remote add origin "${FFMPEG_REPO}"
  git -C "${SRC_DIR}" fetch --depth 1 origin "${FFMPEG_COMMIT}"
  git -C "${SRC_DIR}" checkout -q FETCH_HEAD
  ACTUAL="$(git -C "${SRC_DIR}" rev-parse HEAD)"
  if [[ "${ACTUAL}" != "${FFMPEG_COMMIT}" ]]; then
    echo "[ffmpeg-lgpl] commit mismatch: expected ${FFMPEG_COMMIT}, got ${ACTUAL}" >&2
    exit 1
  fi
  touch "${SRC_DIR}/.framedag-ffmpeg-pinned"
fi

EXTRA_FLAGS=()
add_opt() {
  local pc="$1" flag="$2"
  if pkg-config --exists "${pc}" && [[ " ${EXTRA_FLAGS[*]:-} " != *" ${flag} "* ]]; then
    EXTRA_FLAGS+=("${flag}")
  fi
}
add_opt openssl --enable-openssl
add_opt zlib --enable-zlib
add_opt vpx --enable-libvpx
add_opt opus --enable-libopus
add_opt aom --enable-libaom
add_opt SvtAv1Enc --enable-libsvtav1
add_opt openh264 --enable-libopenh264
add_opt libopenh264 --enable-libopenh264

echo "[ffmpeg-lgpl] Configuring in ${SRC_DIR} (prefix=${PREFIX}, extra=${EXTRA_FLAGS[*]:-none})"
cd "${SRC_DIR}"
./configure \
  --prefix="${PREFIX}" \
  --enable-shared \
  --disable-static \
  --disable-gpl \
  --disable-nonfree \
  --disable-version3 \
  --disable-autodetect \
  --disable-doc \
  --disable-programs \
  --disable-debug \
  "${EXTRA_FLAGS[@]}"

make -j"${JOBS}"
make install

install -Dm644 COPYING.LGPLv2.1 "${PREFIX}/share/licenses/FFmpeg-COPYING.LGPLv2.1"
install -Dm644 COPYING.GPLv2 "${PREFIX}/share/licenses/FFmpeg-COPYING.GPLv2"

# Verify the produced library is LGPL-only and lacks GPL software encoders.
echo "[ffmpeg-lgpl] Verifying build configuration"
cat > "${BUILD_DIR}/verify_lgpl.c" <<'EOF'
#include <libavcodec/avcodec.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    const char* cfg = avcodec_configuration();
    printf("FFmpeg configuration: %s\n", cfg ? cfg : "(null)");
    if (!cfg || strstr(cfg, "--enable-gpl") || strstr(cfg, "--enable-nonfree")) {
        fprintf(stderr, "ERROR: FFmpeg build is not LGPL-only\n");
        return 1;
    }
    if (avcodec_find_encoder_by_name("libx264") != NULL ||
        avcodec_find_encoder_by_name("libx265") != NULL) {
        fprintf(stderr, "ERROR: GPL encoders (libx264/libx265) are present\n");
        return 1;
    }
    printf("LGPL-only FFmpeg verification OK\n");
    return 0;
}
EOF
PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig" cc \
  "${BUILD_DIR}/verify_lgpl.c" \
  -o "${BUILD_DIR}/verify_lgpl" \
  $(PKG_CONFIG_PATH="${PREFIX}/lib/pkgconfig" pkg-config --cflags --libs libavcodec libavutil)
LD_LIBRARY_PATH="${PREFIX}/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" \
  "${BUILD_DIR}/verify_lgpl"

echo "[ffmpeg-lgpl] Done: ${PREFIX}"
