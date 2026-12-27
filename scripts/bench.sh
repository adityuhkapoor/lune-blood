#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LB="${LB:-$ROOT/build/lune-blood}"
STOCK="${STOCK:-$(command -v lune || true)}"

if [ ! -x "$LB" ]; then
    echo "error: $LB not built; run ./scripts/build.sh first" >&2
    exit 1
fi

bench_cmd() {
    local label="$1"; shift
    local iters="$1"; shift
    local t0 t1
    t0=$(perl -MTime::HiRes=time -e 'printf "%.6f", time')
    local i=0
    while [ "$i" -lt "$iters" ]; do
        "$@" >/dev/null
        i=$((i + 1))
    done
    t1=$(perl -MTime::HiRes=time -e 'printf "%.6f", time')
    perl -e "printf \"%-38s %7.2f ms/run  (%d runs, %.1f ms total)\\n\", \"$label\", (($t1 - $t0) * 1000.0) / $iters, $iters, ($t1 - $t0) * 1000.0"
}

cd "$ROOT"
"$LB" cache clear >/dev/null

echo "=== 1. Cold Startup (20 runs) ==="
[ -n "$STOCK" ] && bench_cmd "stock lune" 20 "$STOCK" run tests/luau/bench/bench_startup.luau
bench_cmd "lune-blood (no-cache)" 20 "$LB" run --no-cache tests/luau/bench/bench_startup.luau
"$LB" run tests/luau/bench/bench_startup.luau >/dev/null
bench_cmd "lune-blood (BLAKE3 cache)" 20 "$LB" run tests/luau/bench/bench_startup.luau

echo ""
echo "=== 2. Hot Numeric Loop 4M iters (5 runs) ==="
[ -n "$STOCK" ] && bench_cmd "stock lune" 5 "$STOCK" run tests/luau/bench/bench_compute.luau
bench_cmd "lune-blood (--no-jit)" 5 "$LB" run --no-jit tests/luau/bench/bench_compute.luau
bench_cmd "lune-blood (native JIT)" 5 "$LB" run tests/luau/bench/bench_compute.luau

echo ""
echo "=== 3. Serde JSON + SHA-256 + Zstd (5 runs) ==="
[ -n "$STOCK" ] && bench_cmd "stock lune" 5 "$STOCK" run tests/luau/bench/bench_serde_json.luau
bench_cmd "lune-blood (Blood native)" 5 "$LB" run tests/luau/bench/bench_serde_json.luau

echo ""
echo "=== 4. FS 200 Writes + 1000 Reads (5 runs) ==="
[ -n "$STOCK" ] && bench_cmd "stock lune" 5 "$STOCK" run tests/luau/bench/bench_fs_walk.luau
bench_cmd "lune-blood (Blood std.sys.Fs)" 5 "$LB" run tests/luau/bench/bench_fs_walk.luau

echo ""
echo "=== 5. Compile+Load 40 Modules (5 runs) ==="
"$LB" cache clear >/dev/null
[ -n "$STOCK" ] && bench_cmd "stock lune" 5 "$STOCK" run tests/luau/bench/bench_require_graph.luau
bench_cmd "lune-blood (cold cache)" 1 "$LB" run tests/luau/bench/bench_require_graph.luau
bench_cmd "lune-blood (warm BLAKE3 cache)" 5 "$LB" run tests/luau/bench/bench_require_graph.luau

echo ""
echo "=== 6. Batch Parallel (8x numeric sim) ==="
if [ -n "$STOCK" ]; then
    bench_cmd "stock lune (8x sequential)" 1 sh -c "for k in 1 2 3 4 5 6 7 8; do $STOCK run tests/luau/bench/bench_compute.luau; done"
fi
bench_cmd "lune-blood batch -j 8" 1 "$LB" batch -j 8 \
    tests/luau/bench/bench_compute.luau tests/luau/bench/bench_compute.luau \
    tests/luau/bench/bench_compute.luau tests/luau/bench/bench_compute.luau \
    tests/luau/bench/bench_compute.luau tests/luau/bench/bench_compute.luau \
    tests/luau/bench/bench_compute.luau tests/luau/bench/bench_compute.luau
