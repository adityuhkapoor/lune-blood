#!/usr/bin/env bash
set -euo pipefail

# Verifies that lune-blood NEVER duplicates side effects when a script hits an
# unimplemented API:
# 1. Dynamic fallback after POST (bypasses static scanner via dynamic key lookup)
#    must refuse mid-script fallback, exit non-zero, and POST exactly 1 time.
# 2. Static process.create after POST is pre-routed before line 1 to upstream
#    lune and POSTs exactly 1 time.
# 3. Transitive require() containing net.serve is pre-routed before line 1 and
#    POSTs exactly 1 time.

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

# --- Test 1: Dynamic POST then process["cre" .. "ate"] (runtime side-effect latch) ---
cat > "$TMP_DIR/t1_dynamic.luau" <<EOF
local net = require("@lune/net")
local process = require("@lune/process")
local r = net.request({ url = "http://127.0.0.1:$PORT/count", method = "POST", body = "once" })
assert(r.ok)
local key = "cre" .. "ate"
process[key]("echo", { "hi" })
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

# --- Test 2: Static POST then process.create (pre-run static scanner routes BEFORE line 1) ---
cat > "$TMP_DIR/t2_static.luau" <<EOF
local net = require("@lune/net")
local process = require("@lune/process")
net.request({ url = "http://127.0.0.1:$PORT/count", method = "POST", body = "static" })
process.create("echo", { "hi" })
EOF

LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t2_static.luau"
COUNT2="$(tr -d ' \n' < "$COUNT_FILE")"
# Counter started at 1 from Test 1 -> must now be exactly 2 (+1 from upstream, 0 from lune-blood)
if [ "$COUNT2" != "2" ]; then
    echo "FAIL Test 2: expected cumulative POST count=2 (+1 only), got $COUNT2" >&2
    exit 1
fi
echo "PASS Test 2: static pre-scanner routed process.create up front before line 1 (delta=+1)"

# --- Test 3: Transitive require() using net.serve (pre-run require graph scan) ---
cat > "$TMP_DIR/helper.luau" <<EOF
local net = require("@lune/net")
return function()
    return net.serve(0, function() return "ok" end)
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
echo "PASS Test 3: transitive require() pre-scanner routed net.serve up front before line 1 (delta=+1)"

# --- Test 4: @lune/roblox pre-routed before line 1 (no silent nil property reads) ---
cat > "$TMP_DIR/t4_roblox.luau" <<EOF
local net = require("@lune/net")
local roblox = require("@lune/roblox")
net.request({ url = "http://127.0.0.1:$PORT/count", method = "POST", body = "rbx" })
local mp = roblox.Instance.new("MeshPart")
assert(mp.Color ~= nil)
EOF

LUNE_BLOOD_REAL_BIN="$FAKE_UPSTREAM" "$BIN" run "$TMP_DIR/t4_roblox.luau"
COUNT4="$(tr -d ' \n' < "$COUNT_FILE")"
if [ "$COUNT4" != "4" ]; then
    echo "FAIL Test 4: expected cumulative POST count=4 (+1 only), got $COUNT4" >&2
    exit 1
fi
echo "PASS Test 4: @lune/roblox pre-routed before line 1 (delta=+1)"
echo "ALL_NO_DOUBLE_SIDE_EFFECT_TESTS=PASS"
