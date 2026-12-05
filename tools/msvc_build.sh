#!/bin/bash
# Configures and builds the add-on with MSVC under Wine, inside the client's hailstone-msvc-build image (the client's
# docs/ci.md "MSVC under Wine"): its tools/docker/msvc_build.sh without the client's own release settings, which need
# the client's update key.
#   msvc_build.sh <client dir> <build dir> [cmake configure args ...]
# MSVC_DIR is msvc-wine's install (bin/x64/cl ...); JOBS the parallel jobs (default 20).
set -euo pipefail
client=$1 build=$2
shift 2
export PATH="${MSVC_DIR:?set MSVC_DIR to the msvc-wine install}/bin/x64:$PATH" WINEDEBUG=-all
wineserver -p 2>/dev/null || true
wine wineboot >/dev/null 2>&1 || true
# The include folders in the compiles' response files as z: paths (the client's msvc_launcher.sh).
launcher=$client/tools/docker/msvc_launcher.sh
CC=cl CXX=cl cmake -S . -B "$build" -G Ninja -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_BUILD_TYPE=Release \
  "-DCMAKE_C_COMPILER_LAUNCHER=$launcher" "-DCMAKE_CXX_COMPILER_LAUNCHER=$launcher" "$@"
cmake --build "$build" -j "${JOBS:-20}"
