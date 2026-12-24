#!/usr/bin/env bash
# Builds the Switch NRO: run in devkitPro's MSYS2 bash (packages in /opt/devkitpro).
# TARGET=fable_host_check compiles only the host and runtime; JOBS lowers the parallel jobs if GCC runs out of memory.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
# needs MSYS2's own cmake and ninja (pacman -S cmake ninja), not the ucrt64 ones
export PATH="$DEVKITPRO/tools/bin:$DEVKITPRO/devkitA64/bin:$PATH"
BUILD="${BUILD_DIR:-$ROOT/build-switch}"
cmake -S "$HERE" -B "$BUILD" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$DEVKITPRO/cmake/Switch.cmake" \
    -DCMAKE_BUILD_TYPE=Release -DPORT_VERBOSE_LOG=${VERBOSE:-OFF} -DPORT_NVK=${NVK:-OFF}
ninja -C "$BUILD" -j"${JOBS:-6}" ${TARGET:-fable_nro}
