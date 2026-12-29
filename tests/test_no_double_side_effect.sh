#!/usr/bin/env bash
set -euo pipefail

# Verifies that lune-blood NEVER duplicates side effects when a script hits an
# unimplemented API:
# 1. Dynamic fallback after POST (bypasses static scanner via dynamic wss:// URL)
#    must refuse mid-script fallback, exit non-zero, and POST exactly 1 time.
# 2. Static net.socket("wss://...") after POST is pre-routed before line 1 to
#    upstream lune and POSTs exactly 1 time.
# 3. Transitive require() containing net.socket("wss://...") is pre-routed before
#    line 1 and POSTs exactly 1 time.

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${1:-$ROOT/build/lune-blood}"
TMP_DIR="$(mktemp -d)"
cleanup() {
    if [ -n "${SRV_PID:-}" ]; then
        kill "$SRV_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP_DIR"
}
trap cleanup EXIT

COUNT_FILE="$TMP_DIR/post_count"
PORT_FILE="$TMP_DIR/port"
echo 0 > "$COUNT_FILE"

# Tiny pure-Perl HTTP POST counter server (zero Python).
perl -MIO::Socket::INET -e '
    my ($count_file, $port_file) = @ARGV;
    my $srv = IO::Socket::INET->new(
        LocalAddr => "127.0.0.1",
        LocalPort => 0,
        Proto     => "tcp",
        Listen    => 16,
        ReuseAddr => 1,
    ) or die "bind: $!";
    open my $pf, ">", $port_file or die $!;
    print $pf $srv->sockport();
    close $pf;
    my $n = 0;
    while (my $c = $srv->accept()) {
        my $req = "";
        while (my $line = <$c>) {
            $req .= $line;
            last if $line =~ /^\r?\n$/;
        }
        if ($req =~ /^POST\s/) {
            $n++;
            open my $cf, ">", $count_file or die $!;
            print $cf "$n\n";
            close $cf;
        }
        print $c "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
        close $c;
    }
' "$COUNT_FILE" "$PORT_FILE" &
SRV_PID=$!

for _ in $(seq 1 40); do
    [ -s "$PORT_FILE" ] && break
    sleep 0.05
done
PORT="$(cat "$PORT_FILE")"

# Fake upstream lune binary (records if invoked and exits 0)
FAKE_UPSTREAM="$TMP_DIR/fake_lune"
UPSTREAM_LOG="$TMP_DIR/upstream.log"
cat > "$FAKE_UPSTREAM" <<EOF
#!/usr/bin/env bash
echo "UPSTREAM_CALLED \$*" >> "$UPSTREAM_LOG"
# Simulate executing the POST once when pre-routed cleanly
curl -sf -X POST "http://127.0.0.1:$PORT/count" -d "from-upstream" >/dev/null
exit 0
EOF
chmod +x "$FAKE_UPSTREAM"

# --- Test 1: Dynamic POST then net.socket("w" .. "ss://...") (runtime side-effect latch) ---
cat > "$TMP_DIR/t1_dynamic.luau" <<EOF
local net = require("@lune/net")
local r = net.request({ url = "http://127.0.0.1:$PORT/count", method = "POST", body = "once" })
assert(r.ok)
local scheme = "w" .. "ss://"
net.socket(scheme .. "example.invalid/ws")
EOF

set +e
ERR_OUT="$(LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t1_dynamic.luau" 2>&1)"
RC=$?
set -e
COUNT1="$(tr -d ' \n' < "$COUNT_FILE")"
if [ "$RC" -eq 0 ]; then
    echo "FAIL Test 1: expected non-zero exit when fallback blocked after POST, got 0" >&2
    exit 1
fi
if [ "$COUNT1" != "1" ]; then
    echo "FAIL Test 1: expected POST count=1, got $COUNT1 (err=$ERR_OUT)" >&2
    exit 1
fi
if [ -s "$UPSTREAM_LOG" ]; then
    echo "FAIL Test 1: upstream lune must NOT be invoked after side effect" >&2
    exit 1
fi
echo "PASS Test 1: runtime latch blocked mid-script fallback after POST (rc=$RC, count=$COUNT1)"

# --- Test 2: Static POST then net.socket("wss://...") (pre-run static scanner routes BEFORE line 1) ---
cat > "$TMP_DIR/t2_static.luau" <<EOF
local net = require("@lune/net")
net.request({ url = "http://127.0.0.1:$PORT/count", method = "POST", body = "static" })
net.socket("wss://example.invalid/ws")
EOF

LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t2_static.luau"
COUNT2="$(tr -d ' \n' < "$COUNT_FILE")"
# Counter started at 1 from Test 1 -> must now be exactly 2 (+1 from upstream, 0 from lune-blood)
if [ "$COUNT2" != "2" ]; then
    echo "FAIL Test 2: expected cumulative POST count=2 (+1 only), got $COUNT2" >&2
    exit 1
fi
echo "PASS Test 2: static pre-scanner routed net.socket wss:// up front before line 1 (delta=+1)"

# --- Test 3: Transitive require() using unknown @lune/* builtin (pre-run require graph scan) ---
cat > "$TMP_DIR/helper.luau" <<EOF
return function()
    return require("@lune/future_builtin")
end
EOF
cat > "$TMP_DIR/t3_require.luau" <<EOF
local net = require("@lune/net")
local start = require("./helper")
net.request({ url = "http://127.0.0.1:$PORT/count", method = "POST", body = "req" })
start()
EOF

LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t3_require.luau"
COUNT3="$(tr -d ' \n' < "$COUNT_FILE")"
if [ "$COUNT3" != "3" ]; then
    echo "FAIL Test 3: expected cumulative POST count=3 (+1 only), got $COUNT3" >&2
    exit 1
fi
echo "PASS Test 3: transitive require() pre-scanner routed unknown builtin up front before line 1 (delta=+1)"

# --- Test 4: @lune/roblox runs natively with default BasePart properties (no upstream) ---
cat > "$TMP_DIR/t4_roblox.luau" <<EOF
local net = require("@lune/net")
local roblox = require("@lune/roblox")
net.request({ url = "http://127.0.0.1:$PORT/count", method = "POST", body = "rbx" })
local mp = roblox.Instance.new("MeshPart")
assert(mp.Color ~= nil)
assert(mp.Material ~= nil)
assert(mp.CFrame ~= nil)
assert(mp.Position ~= nil)
mp.CFrame = roblox.CFrame.new(3, 4, 5)
assert(mp.Position.X == 3 and mp.Position.Y == 4 and mp.Position.Z == 5)
mp.Position = roblox.Vector3.new(7, 8, 9)
assert(mp.Position.X == 7 and mp.Position.Y == 8 and mp.Position.Z == 9)
assert(mp.CFrame.X == 3 and mp.CFrame.Y == 4 and mp.CFrame.Z == 5)
mp.CFrame = roblox.CFrame.new(1, 2, 3)
assert(mp.Position.X == 7 and mp.Position.Y == 8 and mp.Position.Z == 9)
EOF

: > "$UPSTREAM_LOG"
LEDGER_FILE="$TMP_DIR/fallbacks.jsonl"
LUNE_BLOOD_FALLBACK_LOG="$LEDGER_FILE" LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t4_roblox.luau"
COUNT4="$(tr -d ' \n' < "$COUNT_FILE")"
if [ "$COUNT4" != "4" ]; then
    echo "FAIL Test 4: expected cumulative POST count=4 (+1 only), got $COUNT4" >&2
    exit 1
fi
if [ -s "$UPSTREAM_LOG" ]; then
    echo "FAIL Test 4: @lune/roblox must run natively without invoking upstream" >&2
    exit 1
fi
echo "PASS Test 4: @lune/roblox MeshPart.Color runs natively without upstream (delta=+1)"

# --- Test 5: Fallback ledger records entries and fallback-stats --json aggregates ---
rm -f "$LEDGER_FILE" "$LEDGER_FILE.1"
LUNE_BLOOD_FALLBACK_LOG="$LEDGER_FILE" LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t2_static.luau"
LUNE_BLOOD_FALLBACK_LOG="$LEDGER_FILE" LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t3_require.luau"
set +e
LUNE_BLOOD_FALLBACK_LOG="$LEDGER_FILE" LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t1_dynamic.luau" >/dev/null 2>&1
set -e
if [ ! -s "$LEDGER_FILE" ]; then
    echo "FAIL Test 5: fallback ledger was not created at $LEDGER_FILE" >&2
    exit 1
fi
STATS_JSON="$(LUNE_BLOOD_FALLBACK_LOG="$LEDGER_FILE" "$BIN" fallback-stats --json)"
if ! printf '%s' "$STATS_JSON" | grep -q '"total":3'; then
    echo "FAIL Test 5: expected total:3 in fallback-stats JSON, got: $STATS_JSON" >&2
    exit 1
fi
if ! printf '%s' "$STATS_JSON" | grep -q '"mode":"prescan"'; then
    echo "FAIL Test 5: expected prescan mode in fallback-stats JSON, got: $STATS_JSON" >&2
    exit 1
fi
if ! printf '%s' "$STATS_JSON" | grep -q '"mode":"blocked"'; then
    echo "FAIL Test 5: expected blocked mode in fallback-stats JSON, got: $STATS_JSON" >&2
    exit 1
fi
if printf '%s' "$STATS_JSON" | grep -q "$TMP_DIR"; then
    # log_path contains TMP_DIR; verify script examples do NOT contain full paths
    SCRIPTS_PART="$(printf '%s' "$STATS_JSON" | sed 's/"log_path":"[^"]*"//')"
    if printf '%s' "$SCRIPTS_PART" | grep -q "$TMP_DIR"; then
        echo "FAIL Test 5: full path leaked in ledger script field: $SCRIPTS_PART" >&2
        exit 1
    fi
fi
LUNE_BLOOD_FALLBACK_LOG="$LEDGER_FILE" "$BIN" gaps --clear >/dev/null
if [ -e "$LEDGER_FILE" ]; then
    echo "FAIL Test 5: gaps --clear did not remove ledger file" >&2
    exit 1
fi
echo "PASS Test 5: fallback ledger + fallback-stats --json + gaps --clear verified"
echo "ALL_NO_DOUBLE_SIDE_EFFECT_TESTS=PASS"
