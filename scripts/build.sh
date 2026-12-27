#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LUAU_TAG="${LUAU_TAG:-0.751}"
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 8)}"
BLOOD_BIN="${BLOOD_BIN:-blood}"

if ! command -v "$BLOOD_BIN" >/dev/null 2>&1; then
    if [ -x "$HOME/.blood/bin/blood" ]; then
        BLOOD_BIN="$HOME/.blood/bin/blood"
    else
        echo "error: Blood compiler not found on PATH (or ~/.blood/bin/blood)" >&2
        exit 1
    fi
fi

# 1. Fetch upstream Luau (MIT) if not already present
if [ ! -f "$ROOT/third_party/luau/CMakeLists.txt" ]; then
    echo "==> Cloning luau-lang/luau @ ${LUAU_TAG}..."
    mkdir -p "$ROOT/third_party"
    git clone --depth 1 --branch "$LUAU_TAG" https://github.com/luau-lang/luau.git "$ROOT/third_party/luau"
fi

# 2. Build static Luau VM + Compiler + CodeGen + C++ bridge
echo "==> Building libluau_bridge.a (Release, native CPU opt, ${JOBS} jobs)..."
CMAKE_GEN=""
if command -v ninja >/dev/null 2>&1; then
    CMAKE_GEN="-G Ninja"
fi
cmake $CMAKE_GEN -S "$ROOT" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$ROOT/build" --target luau_bridge -j"$JOBS"

# 3. Fetch Blood dependencies and build release binary
echo "==> Building lune-blood (Blood --opt 3, BLOOD_CPU=native)..."
cd "$ROOT"
"$BLOOD_BIN" pkg fetch >/dev/null 2>&1 || true
"$BLOOD_BIN" check
BLOOD_CPU="${BLOOD_CPU:-native}" "$BLOOD_BIN" build --opt 3 -o "$ROOT/build/lune-blood"

echo "==> Built: $ROOT/build/lune-blood"
"$ROOT/build/lune-blood" --version
