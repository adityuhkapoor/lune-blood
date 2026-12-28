#ifndef LUNE_BLOOD_LUAU_BRIDGE_H
#define LUNE_BLOOD_LUAU_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// Out-buffer helper: Blood @export host callbacks write return bytes into a
// C++-owned stack buffer via this handle so there are zero cross-FFI leaks.
// ---------------------------------------------------------------------------
void lb_outbuf_set(uint64_t handle, const uint8_t* data, size_t len);
void lb_outbuf_append(uint64_t handle, const uint8_t* data, size_t len);

// ---------------------------------------------------------------------------
// Luau Compiler & Runtime Entrypoints (Blood -> C++)
// ---------------------------------------------------------------------------
int32_t lb_codegen_supported(void);

// Compile Luau source to bytecode into an out-buffer handle.
// Returns 0 on success, 1 on compile error (error string in out_handle).
int32_t lb_compile_source(
    const uint8_t* src,
    size_t src_len,
    int32_t opt_level,
    int32_t debug_level,
    int32_t coverage_level,
    uint64_t out_handle
);

// Run a Luau script (source or precompiled bytecode) in an isolated lua_State.
// Returns process exit code (0 = ok, non-zero = script error or process.exit(code)).
// flags bitmask:
//   bit 0 (1): enable Luau native codegen (JIT)
//   bit 1 (2): enable BLAKE3 bytecode disk cache
//   bit 2 (4): input is precompiled bytecode
int32_t lb_run_script(
    const uint8_t* chunk_name,
    size_t chunk_name_len,
    const uint8_t* script_path,
    size_t script_path_len,
    const uint8_t* code,
    size_t code_len,
    const uint8_t* args_packed,
    size_t args_packed_len,
    uint32_t flags
);

// Return code indicating the script hit an unimplemented API and should
// transparently fall back to real upstream `lune` via execv (ONLY when no
// side effects have occurred yet).
#define LB_RC_FALLBACK 199
// Return code indicating the script hit an unimplemented API AFTER side effects
// already occurred; fallback is refused so mutations are never duplicated.
#define LB_RC_FALLBACK_BLOCKED 198

// Mark/query whether the currently running Luau script has performed a host
// side effect (non-GET HTTP, filesystem write/copy/move/remove, process.exec,
// or stdin read). Thread-local to support concurrent `batch` workers.
void lb_mark_side_effect(void);
int32_t lb_had_side_effect(void);
void lb_flush_stdio(void);
size_t lb_last_fallback_reason(uint8_t* dst, size_t cap);

// Replace current process with `bin_path` and packed argv ([len:u32, bytes]...).
// Only returns (non-zero) if execv fails.
int32_t lb_execv(
    const uint8_t* bin_path,
    size_t bin_path_len,
    const uint8_t* argv_packed,
    size_t argv_packed_len
);

// Allocate/free a temporary C++ out-buffer when Blood wants to call lb_compile_source directly.
uint64_t lb_buf_create(void);
void lb_buf_destroy(uint64_t handle);
size_t lb_buf_len(uint64_t handle);
size_t lb_buf_copy(uint64_t handle, uint8_t* dst, size_t cap);

// ---------------------------------------------------------------------------
// Blood Host Callbacks (C++ -> Blood @export)
// Every callback takes an op / input bytes and writes response bytes to out_handle.
// Returns 0 on success, negative/positive error code on failure (error msg in out_handle).
// ---------------------------------------------------------------------------
extern int32_t lb_blood_dispatch(
    uint32_t op,
    const uint8_t* req_ptr,
    size_t req_len,
    uint64_t out_handle
);

// Opcode table shared between Blood (host_dispatch.blood) and C++ (luau_bridge.cpp):
enum LbHostOp {
    // Bytecode cache & module resolver (1..19)
    LB_OP_CACHE_GET           = 1,   // req: [opt:u8, dbg:u8, src...] -> resp: bytecode
    LB_OP_CACHE_PUT           = 2,   // req: [opt:u8, dbg:u8, src_len:u32, src..., bc...] -> resp: empty
    LB_OP_RESOLVE_REQUIRE     = 3,   // req: [from_len:u32, from..., req_path...] -> resp: resolved path
    LB_OP_CACHE_STATS         = 4,   // req: empty -> resp: json stats

    // @lune/fs (20..39)
    LB_OP_FS_READ_FILE        = 20,  // req: path -> resp: raw bytes
    LB_OP_FS_WRITE_FILE       = 21,  // req: [path_len:u32, path..., data...] -> resp: empty
    LB_OP_FS_READ_DIR         = 22,  // req: path -> resp: packed strings [len:u32, bytes...]...
    LB_OP_FS_WRITE_DIR        = 23,  // req: path -> resp: empty
    LB_OP_FS_REMOVE_FILE      = 24,  // req: path -> resp: empty
    LB_OP_FS_REMOVE_DIR       = 25,  // req: path -> resp: empty
    LB_OP_FS_IS_FILE          = 26,  // req: path -> resp: "1" or "0"
    LB_OP_FS_IS_DIR           = 27,  // req: path -> resp: "1" or "0"
    LB_OP_FS_COPY             = 28,  // req: [from_len:u32, from..., to_len:u32, to..., overwrite:u8]
    LB_OP_FS_MOVE             = 29,  // req: [from_len:u32, from..., to_len:u32, to..., overwrite:u8]
    LB_OP_FS_METADATA         = 30,  // req: path -> resp: json metadata

    // @lune/process (40..59)
    LB_OP_PROC_CWD            = 40,  // req: empty -> resp: cwd path
    LB_OP_PROC_ENV_ALL        = 41,  // req: empty -> resp: packed [klen:u32, k, vlen:u32, v]...
    LB_OP_PROC_ENV_GET        = 42,  // req: key -> resp: value (rc=1 if not found)
    LB_OP_PROC_ENV_SET        = 43,  // req: [klen:u32, k, vlen:u32, v]
    LB_OP_PROC_EXEC           = 44,  // [json_len:u32, has_stdin:u8, json, stdin] -> [code:u32, stdout_len:u32, stdout, stderr]
    LB_OP_PROC_OS_INFO        = 45,  // req: empty -> resp: json {os, arch, endianness}
    LB_OP_PROC_PREPARE        = 46,  // req: json {program, args, cwd, shell, env, stdio} -> resp: packed spawn spec

    // @lune/serde (60..79)
    LB_OP_SERDE_JSON_PRETTY   = 60,  // req: json -> resp: pretty json
    LB_OP_SERDE_TOML_TO_JSON  = 61,  // req: toml -> resp: json
    LB_OP_SERDE_JSON_TO_TOML  = 62,  // req: json -> resp: toml
    LB_OP_SERDE_YAML_TO_JSON  = 63,  // req: yaml -> resp: json
    LB_OP_SERDE_JSON_TO_YAML  = 64,  // req: json -> resp: yaml
    LB_OP_SERDE_COMPRESS      = 65,  // req: [fmt_len:u32, fmt, level:i32, data...] -> resp: compressed
    LB_OP_SERDE_DECOMPRESS    = 66,  // req: [fmt_len:u32, fmt, data...] -> resp: decompressed
    LB_OP_SERDE_HASH          = 67,  // req: [algo_len:u32, algo, data...] -> resp: hex hash
    LB_OP_SERDE_HMAC          = 68,  // req: [algo_len:u32, algo, key_len:u32, key, data...] -> resp: hex hmac

    // @lune/stdio (80..89)
    LB_OP_STDIO_WRITE         = 80,  // req: bytes
    LB_OP_STDIO_EWRITE        = 81,  // req: bytes
    LB_OP_STDIO_PROMPT        = 82,  // req: json {kind, message, default} -> resp: answer

    // @lune/datetime (90..99)
    LB_OP_DT_NOW              = 90,  // req: empty -> resp: unix_sec_f64 as decimal string
    LB_OP_DT_FROM_ISO         = 91,  // req: iso str -> resp: unix_sec_f64 as decimal string
    LB_OP_DT_TO_ISO           = 92,  // req: unix_sec_f64 str -> resp: iso str
    LB_OP_DT_FORMAT           = 93,  // req: [unix_len:u32, unix_str, is_local:u8, fmt...] -> resp: formatted
    LB_OP_DT_TO_PARTS         = 94,  // req: [unix_len:u32, unix_str, is_local:u8] -> resp: json {year,month,day,hour,minute,second,millisecond}
    LB_OP_DT_FROM_PARTS       = 95,  // req: json {year,month,day,hour,minute,second,millisecond,is_local} -> resp: unix_sec_f64 str

    // @lune/regex (100..109)
    LB_OP_REGEX_VALIDATE      = 100, // req: pattern -> resp: empty (rc!=0 if invalid)
    LB_OP_REGEX_IS_MATCH      = 101, // req: [pat_len:u32, pat, text...] -> resp: "1"/"0"
    LB_OP_REGEX_FIND          = 102, // req: [pat_len:u32, pat, text...] -> resp: json {start, finish, text} or empty
    LB_OP_REGEX_CAPTURES      = 103, // req: [pat_len:u32, pat, text...] -> resp: json array of captures
    LB_OP_REGEX_REPLACE       = 104, // req: [pat_len:u32, pat, repl_len:u32, repl, all:u8, text...] -> resp: replaced

    // @lune/net (110..119)
    LB_OP_NET_REQUEST         = 110, // req: json {url, method, headers, body} -> resp: json {ok, statusCode, statusMessage, headers, body}
    LB_OP_NET_URL_ENCODE      = 111, // req: [binary:u8, text...] -> resp: encoded
    LB_OP_NET_URL_DECODE      = 112, // req: [binary:u8, text...] -> resp: decoded
    LB_OP_NET_HTTP_PARSE      = 113, // req: raw HTTP/1.1 request bytes -> resp: [status:u8, ...]
    LB_OP_NET_HTTP_FORMAT     = 114, // req: [status:u16, hdr_count:u32, (k,v)*, body] -> resp: HTTP/1.1 bytes
    LB_OP_NET_WS_ACCEPT_KEY   = 115, // req: Sec-WebSocket-Key -> resp: Sec-WebSocket-Accept
    LB_OP_NET_WS_ENCODE       = 116, // req: [opcode:u8, masked:u8, mask:4B, payload...] -> resp: WS frame
    LB_OP_NET_WS_DECODE       = 117, // req: raw WS bytes -> resp: [status:u8, ...]

    // @lune/roblox binary deserializer / serializer (120..129)
    LB_OP_RBXL_DESERIALIZE    = 120, // req: raw .rbxl/.rbxm bytes -> resp: "RBXB" v1 wire buffer
    LB_OP_RBXL_SERIALIZE      = 121, // req: [is_place:u8, "RBXB" v1 wire buffer] -> resp: raw .rbxl/.rbxm bytes
};

#ifdef __cplusplus
}
#endif

#endif // LUNE_BLOOD_LUAU_BRIDGE_H
