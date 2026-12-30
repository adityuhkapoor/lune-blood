# lune-blood

A high-performance standalone **Luau** runtime and drop-in **Lune** CLI replacement rebuilt in **[Blood](https://blood-lang.org) v0.0.26**, embedding the official open-source [`luau-lang/luau`](https://github.com/luau-lang/luau) VM, compiler, and native ARM64/x86-64 CodeGen JIT (`0.751`) behind a thin static C++ bridge (`libluau_bridge.a`).

Designed for low startup latency, fast serialization/crypto/compression, persistent bytecode caching across repeated script runs, and built-in multi-core batch execution.

---

## Key Optimizations

- **Zero-Tokio Cold Startup (~6.2 ms):** Direct Blood host runtime (`std.sys.Host`) with single-process VM boot — no heavy async runtime spin-up on short-lived CLI scripts.
- **Native Luau CodeGen JIT ON by default (`arm64` & `x86_64`):** Uses `luau_codegen_create` + `luau_codegen_compile` with `luaL_sandbox` (`safeenv`) so `math.*`, `bit32.*`, `buffer.*`, `vector.*`, and hot numeric loops lower straight to native machine code.
- **Persistent BLAKE3 Bytecode Disk Cache:** Every compiled entry script, `require()`d module, and `luau.compile()` call is content-addressed with Blood's native `std.hash.blake3` (`~/.cache/lune-blood/bc-v1/`), skipping Luau AST parsing and compilation on unchanged files.
- **Native Blood `@lune/*` Standard Library:**
  - `@lune/serde`: Zero-intermediate-AST JSON stack codec + Blood `std.json` pretty printer, Blood `toml` package, Blood `std.compress.{gzip,deflate,zstd}`, and Blood `std.crypto.{md5,sha1,sha256,sha384,sha512,sha3,hmac}` + `std.hash.blake3`.
  - `@lune/fs`: Direct `std.sys.Fs` I/O without redundant per-write `F_FULLFSYNC` stalls.
  - `@lune/regex`: Native Blood `regex` DFA/SIMD engine.
  - `@lune/datetime`: Native Blood `std.time` + `std.sys.Clock` RFC 3339 & civil formatting.
  - `@lune/process`, `@lune/stdio`, `@lune/net`, `@lune/task`, `@lune/luau`, `@lune/roblox`.
- **Built-in Parallel Batch Runner (`lune-blood batch`):** Executes multiple scripts concurrently using Blood's native `std.sys.run_batch` with core-aware worker width (`-j N`) sharing the BLAKE3 bytecode cache.

---

## Benchmarks vs Stock `lune 0.11.1`

Measured on Apple Silicon (M5 Max, 18 cores, macOS, Release `-O3 -mcpu=native` + `BLOOD_CPU=native --opt 3`). Reproducible via `./scripts/bench.sh`:

| Workload | Stock `lune 0.11.1` | `lune-blood` | Speedup |
|---|---:|---:|---:|
| Cold startup (`bench_startup.luau`, 20 runs) | 17.07 ms | **6.22 ms** | **2.74×** |
| Hot numeric loop, 4M iters (`bench_compute.luau`, 5 runs) | 87.40 ms | **64.25 ms** (ARM64 JIT) | **1.36×** |
| Serde JSON + SHA-256 + Zstd (`bench_serde_json.luau`, 5 runs) | 1,077.50 ms | **27.25 ms** | **39.5×** |
| FS 200 file writes + 1,000 reads (`bench_fs_walk.luau`, 5 runs) | 144.67 ms | **72.45 ms** | **2.00×** |
| Dynamic compile+load 40 modules (`bench_require_graph.luau`, warm cache) | 19.41 ms | **10.50 ms** | **1.85×** |
| Parallel batch (`8× bench_compute.luau`, `batch -j 8` vs sequential) | 710.03 ms | **86.69 ms** | **8.19×** |

---

## Architecture

```
CLI & Host Runtime (Pure Blood v0.0.24)
├── main.blood             CLI (run, eval, batch, list, cache, fallback-stats/gaps, --version)
├── cache.blood            BLAKE3 content-addressed bytecode disk cache
├── fallback_ledger.blood  JSONL fallback ledger, rotation, and aggregation CLI
├── rbxl_binary.blood      Pure-Blood binary .rbxl/.rbxm deserializer (raw/ZSTD/LZ4)
├── rbxl_writer.blood      Pure-Blood binary .rbxl/.rbxm serializer (raw/ZSTD/LZ4)
├── resolver.blood         require() resolver (.luaurc aliases, @self, relative, init.luau)
├── host_fs.blood        @lune/fs (std.sys.Fs)
├── host_process.blood   @lune/process (std.sys.Process, std.sys.Env)
├── host_serde.blood     @lune/serde (std.json, toml, yaml, std.compress.*, std.crypto.*, blake3)
├── host_datetime.blood  @lune/datetime (std.time, std.sys.Clock)
├── host_stdio.blood     @lune/stdio (std.sys.Stdio)
├── host_regex.blood     @lune/regex (Blood regex package)
├── host_net.blood       @lune/net (std.enc percent codec + pure-Blood http:// client + curl TLS/redirect fallback)
├── host_net_srv.blood   Pure-Blood HTTP/1.1 parser/formatter + RFC 6455 WebSocket handshake & frame codec
├── host_dispatch.blood  @export("lb_blood_dispatch") host FFI router
└── ffi_bridge.blood     extern service LuauBridge

Static Native Bridge (C++17 + upstream luau-lang/luau 0.751)
├── csrc/luau_bridge.h / .cpp   Luau VM, Compiler, CodeGen JIT, task scheduler, JSON stack codec
└── csrc/roblox_types.h / .cpp  @lune/roblox value types, Instance tree, Enum, XML serialize/deserialize
```

---

## Feature Support Matrix

| Module / Feature | Status | Notes |
|---|---|---|
| `lune-blood run / eval / batch / list / cache / fallback-stats` | Full | Supports `--no-jit`, `--no-cache`, `-j N`, `-- <args>`, `gaps` alias (`--json`, `--clear`) |
| `require()` | Full | `@lune/*`, `@self/*`, `.luaurc` `@alias/*`, relative paths, `.luau`/`.lua`/`init.luau` |
| `@lune/fs` | Full | `readFile`, `writeFile`, `readDir`, `writeDir`, `removeFile`, `removeDir`, `isFile`, `isDir`, `copy`, `move`, `metadata` |
| `@lune/process` | Full | `args`, `cwd`, `env`, `os`, `arch`, `endianness`, `exit`, `exec` (binary-safe capture, `cwd`, `env`, `shell`, `stdio.stdin`), `create` (`stdin:write`/`close`, `stdout`/`stderr:read`/`readToEnd`, `status`, `kill`, `cwd`, `env`, `shell`, `stdio`) |
| `@lune/serde` | Full | `json`, `toml`, `yaml` (basic), `gzip`, `zlib`, `zstd`, `md5`, `sha1`, `sha256`, `sha384`, `sha512`, `sha3-*`, `blake3`, `hmac` |
| `@lune/luau` | Full | `compile`, `load` (`debugName`, `environment`, `injectGlobals`, `codegenEnabled`, opt/debug levels) |
| `@lune/task` | Full | Cooperative coroutine scheduler: `spawn`, `defer`, `delay`, `wait`, `cancel` |
| `@lune/datetime` | Full | `now`, `fromUnixTimestamp`, `fromIsoDate`, `fromUniversalTime`, `fromLocalTime`, `toIsoDate`, `format*`, `to*Time`, comparisons |
| `@lune/stdio` | Full | `write`, `ewrite`, `format`, `color`, `style`, `prompt` |
| `@lune/regex` | Full | `new`, `isMatch`, `find`, `captures`, `replace`, `replaceAll` |
| `@lune/net` | Partial | `request` (pure-Blood `http://` fast-path; `curl` fallback for `https://`, redirects, proxies), `serve` (HTTP/1.1 + `ws://` upgrade), `socket` (`ws://` client; `wss://` delegates to upstream), `jsonEncode`, `jsonDecode`, `urlEncode`, `urlDecode` |
| `@lune/roblox` | Full | `Vector2`, `Vector3`, `CFrame`, `Color3`, `UDim`, `UDim2`, `Enum`, `Instance` (default properties, `CFrame`/`Position` sync, `FindFirstAncestor*`, `GetPropertyChangedSignal`, `GetService`), `NumberRange`, `NumberSequence`, `ColorSequence`, `Font`, `Rect`, `Ray`, `Region3`, `BrickColor`, `PhysicalProperties`, `RaycastParams`, `implementMethod`, `implementProperty`, `typeof`, `getReflectionDatabase`, native binary `.rbxl`/`.rbxm` `serialize*`/`deserialize*` (raw/ZSTD/LZ4), XML `.rbxlx`/`.rbxmx` `serialize*`/`deserialize*` |

---

## Build & Install

### Prerequisites
- [Blood](https://blood-lang.org) `0.0.24` (`blood` on `PATH` or `~/.blood/bin/blood`)
- CMake 3.16+, C++17 compiler (`clang++` or `g++`), and optionally `ninja`
- `git` (for fetching upstream `luau-lang/luau` at build time)

### Build
```sh
./scripts/build.sh
```
This clones `luau-lang/luau` (`0.751`) into `third_party/luau/` (gitignored), compiles `build/lib/libluau_bridge.a` with `-O3 -mcpu=native`, verifies Blood types, and produces a standalone release binary at `build/lune-blood` (~3.8 MB).

### Install
```sh
# Install lune-blood alongside any existing lune (default — does NOT touch `lune`)
./scripts/install.sh

# Optional: replace `$INSTALL_DIR/lune` with a transparent drop-in shim
# (backs up the previous `lune` to `lune.real` for automatic execv fallback)
./scripts/install.sh --replace-path-shims

# Restore the original `lune` binary at any time
./scripts/install.sh --restore-path-shims
```
Installs `lune-blood` to `~/.local/bin/lune-blood` (override via `INSTALL_DIR=...`). By default, existing `lune` installations are untouched.

### Transparent Drop-In Fallback
When invoked as a drop-in replacement for `lune`, `lune-blood` guarantees deterministic compatibility by transparently calling POSIX `execv` into the upstream `lune` binary (discovered via `LUNE_BLOOD_REAL_BIN`, sibling `lune.real`, or `PATH` with self-recursion protection) whenever:
- `LUNE_BLOOD_PASSTHROUGH=1` is set in the environment,
- An upstream-only subcommand (`setup`, `build`, `repl`) is invoked, or
- A script invokes an API not yet implemented natively (`net.socket` with `wss://`, or unknown `@lune/*` modules).

### Usage
```sh
# Run a script with arguments
lune-blood run path/to/script.luau -- arg1 arg2

# Evaluate inline Luau
lune-blood eval 'print(require("@lune/serde").hash("blake3", "hello"))'

# Run multiple scripts in parallel across CPU cores
lune-blood batch -j 8 tests/a.luau tests/b.luau tests/c.luau

# Inspect or clear the BLAKE3 bytecode cache
lune-blood cache stats
lune-blood cache clear

# Inspect or clear the fallback ledger (alias: `gaps`)
lune-blood fallback-stats
lune-blood fallback-stats --json
lune-blood fallback-stats --clear
```

### Environment Variables
- `LUNE_BLOOD_JIT=0` — disable native Luau CodeGen JIT
- `LUNE_BLOOD_NO_CACHE=1` — bypass persistent BLAKE3 bytecode disk cache
- `LUNE_BLOOD_CACHE_DIR=/path` — override bytecode cache directory
- `LUNE_BLOOD_REAL_BIN=/path/to/lune` — explicit upstream `lune` binary used for transparent fallback
- `LUNE_BLOOD_PASSTHROUGH=1` — bypass `lune-blood` and `execv` upstream `lune` directly
- `LUNE_BLOOD_UPSTREAM_ROBLOX=1` — delegate `@lune/roblox` scripts to upstream `lune` (native is enabled by default)
- `LUNE_BLOOD_FALLBACK_LOG=/path` — override JSONL fallback ledger path (`0`/`off`/`false` disables logging; defaults to `$XDG_CACHE_HOME/lune-blood/fallbacks.jsonl` or `~/.cache/lune-blood/fallbacks.jsonl`)
- `LUNE_BLOOD_FALLBACK_WARN=1` — emit a 1-line stderr warning whenever a fallback or blocked fallback occurs

---

## Testing

```sh
# Run Blood unit tests
blood test

# Exercise the native modules, @lune/roblox, and require resolution
./build/lune-blood run tests/luau/test_all.luau

# Exercise end-to-end binary .rbxl/.rbxm serialize/deserialize and Instance parity
./build/lune-blood run tests/luau/test_rbxl_binary.luau

# Exercise native process.create child streams, status, kill, and options
./build/lune-blood run tests/luau/test_process_create.luau

# Exercise simultaneous binary streams and early exits with POSIX tools
./build/lune-blood run tests/luau/test_process_streams.luau

# Exercise native HTTP/1.1 client, net.serve, and ws:// net.socket
./build/lune-blood run tests/luau/test_net_serve_socket.luau

# Run head-to-head benchmarks against stock lune
./scripts/bench.sh
```

---

## License

MIT — see [LICENSE](LICENSE). Upstream [Luau](https://github.com/luau-lang/luau) is also MIT-licensed.
