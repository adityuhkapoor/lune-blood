#!/usr/bin/env bash
set -euo pipefail

# Installs `lune-blood` to $INSTALL_DIR (default: ~/.local/bin).
# By default, existing `lune` binaries on PATH are NOT modified.
#
# Optional flags:
#   --replace-path-shims   Back up existing `$INSTALL_DIR/lune` to `lune.real`
#                          and symlink `$INSTALL_DIR/lune -> lune-blood` so
#                          callers invoking `lune` transparently accelerate via
#                          lune-blood with automatic execv fallback to `lune.real`.
#   --restore-path-shims   Restore `$INSTALL_DIR/lune.real` back to `$INSTALL_DIR/lune`.

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_SRC="$ROOT/build/lune-blood"
INSTALL_DIR="${INSTALL_DIR:-$HOME/.local/bin}"
REPLACE_SHIMS=0
RESTORE_SHIMS=0

for arg in "$@"; do
    case "$arg" in
        --replace-path-shims) REPLACE_SHIMS=1 ;;
        --restore-path-shims) RESTORE_SHIMS=1 ;;
        -h|--help)
            echo "Usage: $0 [--replace-path-shims | --restore-path-shims]"
            exit 0
            ;;
        *)
            echo "error: unknown flag: $arg" >&2
            exit 2
            ;;
    esac
done

if [ "$RESTORE_SHIMS" = "1" ]; then
    if [ -e "$INSTALL_DIR/lune.real" ]; then
        rm -f "$INSTALL_DIR/lune"
        mv "$INSTALL_DIR/lune.real" "$INSTALL_DIR/lune"
        echo "Restored $INSTALL_DIR/lune from $INSTALL_DIR/lune.real"
    else
        echo "No backup found at $INSTALL_DIR/lune.real" >&2
        exit 1
    fi
    exit 0
fi

if [ ! -x "$BIN_SRC" ]; then
    "$ROOT/scripts/build.sh"
fi

mkdir -p "$INSTALL_DIR"
TMP_BIN="$INSTALL_DIR/.lune-blood.tmp.$$"
cp "$BIN_SRC" "$TMP_BIN"
chmod 755 "$TMP_BIN"
mv -f "$TMP_BIN" "$INSTALL_DIR/lune-blood"
echo "Installed lune-blood atomically to $INSTALL_DIR/lune-blood"
"$INSTALL_DIR/lune-blood" --version

if [ "$REPLACE_SHIMS" = "1" ]; then
    SHIM="$INSTALL_DIR/lune"
    BACKUP="$INSTALL_DIR/lune.real"
    if [ -e "$SHIM" ] || [ -L "$SHIM" ]; then
        target="$(readlink "$SHIM" 2>/dev/null || true)"
        if [ "$target" != "$INSTALL_DIR/lune-blood" ] && [ "$target" != "lune-blood" ]; then
            if [ ! -e "$BACKUP" ]; then
                mv "$SHIM" "$BACKUP"
                echo "Backed up existing lune to $BACKUP"
            else
                rm -f "$SHIM"
            fi
        else
            rm -f "$SHIM"
        fi
    fi
    ln -sf "$INSTALL_DIR/lune-blood" "$SHIM"
    echo "Linked $SHIM -> $INSTALL_DIR/lune-blood (fallback binary: $BACKUP)"
fi
