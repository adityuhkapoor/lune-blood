#!/usr/bin/env bash
set -euo pipefail

# Verifies that stdout and stderr are flushed before EVERY exit path when
# redirected to files or pipes:
#   - process.exit(0), process.exit(1), process.exit(2)
#   - uncaught runtime error
#   - refused fallback after side effect (exit 2)

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${1:-$ROOT/build/lune-blood}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

cat > "$TMP_DIR/exit_test.luau" <<'EOF'
local p = require("@lune/process")
print("line one")
print("line two")
p.exit(tonumber(p.args[1]))
EOF

EXPECTED=$'line one\nline two'

for code in 0 1 2; do
    # 1. File redirection
    OUT_FILE="$TMP_DIR/out_${code}.txt"
    set +e
    "$BIN" run "$TMP_DIR/exit_test.luau" -- "$code" > "$OUT_FILE" 2>&1
    RC=$?
    set -e
    if [ "$RC" -ne "$code" ]; then
        echo "FAIL file code=$code: expected rc=$code got $RC" >&2
        exit 1
    fi
    GOT="$(cat "$OUT_FILE")"
    if [ "$GOT" != "$EXPECTED" ]; then
        echo "FAIL file code=$code: expected 18B '$EXPECTED', got '${GOT}' ($(wc -c < "$OUT_FILE")B)" >&2
        exit 1
    fi

    # 2. Pipe redirection
    set +e
    GOT_PIPE="$("$BIN" run "$TMP_DIR/exit_test.luau" -- "$code" | cat)"
    RC_PIPE="${PIPESTATUS[0]}"
    set -e
    if [ "$RC_PIPE" -ne "$code" ]; then
        echo "FAIL pipe code=$code: expected rc=$code got $RC_PIPE" >&2
        exit 1
    fi
    if [ "$GOT_PIPE" != "$EXPECTED" ]; then
        echo "FAIL pipe code=$code: expected '$EXPECTED', got '${GOT_PIPE}'" >&2
        exit 1
    fi
    echo "PASS file+pipe flush for process.exit($code) (18 bytes)"
done

# 3. Uncaught runtime error with stdout redirected to file
cat > "$TMP_DIR/err_test.luau" <<'EOF'
print("before boom")
error("intentional_boom")
EOF
set +e
"$BIN" run "$TMP_DIR/err_test.luau" > "$TMP_DIR/err_out.txt" 2> "$TMP_DIR/err_err.txt"
RC_ERR=$?
set -e
if [ "$RC_ERR" -eq 0 ]; then
    echo "FAIL uncaught error: expected non-zero rc" >&2
    exit 1
fi
if [ "$(cat "$TMP_DIR/err_out.txt")" != "before boom" ]; then
    echo "FAIL uncaught error: stdout lost: '$(cat "$TMP_DIR/err_out.txt")'" >&2
    exit 1
fi
if ! grep -q "intentional_boom" "$TMP_DIR/err_err.txt"; then
    echo "FAIL uncaught error: stderr lost: '$(cat "$TMP_DIR/err_err.txt")'" >&2
    exit 1
fi
echo "PASS file flush on uncaught runtime error (rc=$RC_ERR)"

# 4. Refused fallback after side effect (fs.writeFile -> dynamic net.socket wss://)
cat > "$TMP_DIR/refused_test.luau" <<EOF
local fs = require("@lune/fs")
local net = require("@lune/net")
print("before refused fallback")
fs.writeFile("$TMP_DIR/touched.txt", "x")
local scheme = "w" .. "ss://"
net.socket(scheme .. "example.invalid/ws")
EOF
set +e
"$BIN" run "$TMP_DIR/refused_test.luau" > "$TMP_DIR/ref_out.txt" 2> "$TMP_DIR/ref_err.txt"
RC_REF=$?
set -e
if [ "$RC_REF" -ne 2 ]; then
    echo "FAIL refused fallback: expected rc=2 got $RC_REF" >&2
    exit 1
fi
if [ "$(cat "$TMP_DIR/ref_out.txt")" != "before refused fallback" ]; then
    echo "FAIL refused fallback: stdout lost: '$(cat "$TMP_DIR/ref_out.txt")'" >&2
    exit 1
fi
echo "PASS file flush on refused fallback (rc=$RC_REF)"
echo "ALL_STDIO_FLUSH_TESTS=PASS"
