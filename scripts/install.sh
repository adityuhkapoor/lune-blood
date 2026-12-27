#!/usr/bin/env bash
set -euo pipefail

# Installs the `lune-blood` binary without modifying any existing `lune` installation.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_SRC="$ROOT/build/lune-blood"
INSTALL_DIR="${INSTALL_DIR:-$HOME/.local/bin}"

if [ ! -x "$BIN_SRC" ]; then
    "$ROOT/scripts/build.sh"
fi

mkdir -p "$INSTALL_DIR"
cp "$BIN_SRC" "$INSTALL_DIR/lune-blood"
chmod 755 "$INSTALL_DIR/lune-blood"

echo "Installed lune-blood to $INSTALL_DIR/lune-blood"
"$INSTALL_DIR/lune-blood" --version
