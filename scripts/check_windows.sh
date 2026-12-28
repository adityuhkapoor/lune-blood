#!/usr/bin/env bash
set -euo pipefail

# Cross-compile-checks all C++ bridge sources against Windows x86_64 via MinGW-w64.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX_WIN="${MINGW_CXX:-x86_64-w64-mingw32-g++}"

if ! command -v "$CXX_WIN" >/dev/null 2>&1; then
    if [ -x "/opt/homebrew/bin/x86_64-w64-mingw32-g++" ]; then
        CXX_WIN="/opt/homebrew/bin/x86_64-w64-mingw32-g++"
    else
        echo "error: $CXX_WIN not found on PATH (install mingw-w64)" >&2
        exit 1
    fi
fi

LUAU_SRC_DIR="${LUAU_SRC_DIR:-$ROOT/third_party/luau}"
if [ ! -f "$LUAU_SRC_DIR/VM/include/lua.h" ]; then
    echo "error: Luau headers not found at LUAU_SRC_DIR=$LUAU_SRC_DIR" >&2
    echo "hint: run scripts/build.sh or set LUAU_SRC_DIR=/path/to/luau" >&2
    exit 1
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

cd "$ROOT"
echo "==> Cross-compile checking Windows x86_64 C++ bridge sources with $CXX_WIN..."
for src in csrc/luau_bridge.cpp csrc/roblox_types.cpp; do
    base="$(basename "$src" .cpp)"
    "$CXX_WIN" -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter \
        -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_CRT_SECURE_NO_WARNINGS \
        -Icsrc \
        -I"$LUAU_SRC_DIR/VM/include" \
        -I"$LUAU_SRC_DIR/Compiler/include" \
        -I"$LUAU_SRC_DIR/CodeGen/include" \
        -I"$LUAU_SRC_DIR/Common/include" \
        -I"$LUAU_SRC_DIR/Ast/include" \
        -c "$src" -o "$TMP/${base}.obj"
    echo "  OK: $src -> ${base}.obj"
done
echo "==> Windows x86_64 C++ cross-compile check PASSED (0 errors)"
