#include "luau_bridge.h"
#include "roblox_types.h"
#include "lua.h"
#include "lualib.h"
#include "luacode.h"
#include "luacodegen.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <io.h>
#include <process.h>
#include <direct.h>
#else
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// ---------------------------------------------------------------------------
// Cross-platform socket & error shims (POSIX <-> Winsock2)
// ---------------------------------------------------------------------------
#if defined(_WIN32)
using lb_sock_t = SOCKET;
using lb_ssize_t = ptrdiff_t;
using lb_pollfd = WSAPOLLFD;
static constexpr lb_sock_t kLbInvalidSock = INVALID_SOCKET;

static void lb_sock_init() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}
static inline bool lb_sock_valid(lb_sock_t s) { return s != INVALID_SOCKET; }
static inline void lb_sock_close(lb_sock_t s) { closesocket(s); }
static inline int lb_sock_last_error() { return WSAGetLastError(); }
static inline bool lb_sock_err_interrupted(int e) { return e == WSAEINTR; }
static inline bool lb_sock_err_would_block(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
static inline bool lb_sock_err_in_progress(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
static inline int lb_sock_poll(lb_pollfd* fds, size_t nfds, int timeout_ms) {
    return WSAPoll(fds, static_cast<ULONG>(nfds), timeout_ms);
}
static std::string lb_sock_strerror(int e) {
    char buf[256] = {};
    DWORD n = FormatMessageA(
        FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        static_cast<DWORD>(e),
        0,
        buf,
        static_cast<DWORD>(sizeof(buf) - 1),
        nullptr
    );
    while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }
    if (n == 0) {
        snprintf(buf, sizeof(buf), "WSA error %d", e);
    }
    return std::string(buf);
}
static std::string lb_win32_strerror(DWORD e) {
    return lb_sock_strerror(static_cast<int>(e));
}
static std::string lb_win_quote_arg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out;
    out.push_back('"');
    size_t bs = 0;
    for (char c : arg) {
        if (c == '\\') {
            ++bs;
        } else if (c == '"') {
            out.append(bs * 2 + 1, '\\');
            out.push_back('"');
            bs = 0;
        } else {
            out.append(bs, '\\');
            bs = 0;
            out.push_back(c);
        }
    }
    out.append(bs * 2, '\\');
    out.push_back('"');
    return out;
}
#else
using lb_sock_t = int;
using lb_ssize_t = ssize_t;
using lb_pollfd = struct pollfd;
static constexpr lb_sock_t kLbInvalidSock = -1;

static inline void lb_sock_init() {}
static inline bool lb_sock_valid(lb_sock_t s) { return s >= 0; }
static inline void lb_sock_close(lb_sock_t s) { close(s); }
static inline int lb_sock_last_error() { return errno; }
static inline bool lb_sock_err_interrupted(int e) { return e == EINTR; }
static inline bool lb_sock_err_would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
static inline bool lb_sock_err_in_progress(int e) { return e == EINPROGRESS; }
static inline int lb_sock_poll(lb_pollfd* fds, size_t nfds, int timeout_ms) {
    return ::poll(fds, nfds, timeout_ms);
}
static std::string lb_sock_strerror(int e) {
    return std::string(strerror(e));
}
#endif

// ---------------------------------------------------------------------------
// Out-buffer transport between Blood @export callbacks and C++
// ---------------------------------------------------------------------------
struct LbBuf {
    std::string data;
};

static inline uint64_t buf_handle(LbBuf* b) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(b));
}

static inline int32_t host_call(uint32_t op, const void* req, size_t req_len, std::string& out) {
    LbBuf b;
    int32_t rc = lb_blood_dispatch(op, reinterpret_cast<const uint8_t*>(req), req_len, buf_handle(&b));
    out = std::move(b.data);
    return rc;
}

static inline int32_t host_call_str(uint32_t op, const std::string& req, std::string& out) {
    return host_call(op, req.data(), req.size(), out);
}

static inline void append_u32_le(std::string& s, uint32_t v) {
    char b[4];
    b[0] = static_cast<char>(v & 0xFFu);
    b[1] = static_cast<char>((v >> 8) & 0xFFu);
    b[2] = static_cast<char>((v >> 16) & 0xFFu);
    b[3] = static_cast<char>((v >> 24) & 0xFFu);
    s.append(b, 4);
}

static inline uint32_t read_u32_le(const std::string& s, size_t off) {
    if (off + 4 > s.size()) return 0;
    return static_cast<uint32_t>(static_cast<uint8_t>(s[off]))
        | (static_cast<uint32_t>(static_cast<uint8_t>(s[off + 1])) << 8)
        | (static_cast<uint32_t>(static_cast<uint8_t>(s[off + 2])) << 16)
        | (static_cast<uint32_t>(static_cast<uint8_t>(s[off + 3])) << 24);
}

// ---------------------------------------------------------------------------
// Per-lua_State Runtime Context & Cooperative Task Scheduler
// ---------------------------------------------------------------------------
static const char* kCtxKey = "__lune_blood_ctx";
static const char* kExitSentinel = "__LUNE_BLOOD_EXIT__";
static const char* kFallbackSentinel = "__LUNE_BLOOD_FALLBACK__";

static double monotonic_now_sec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

struct ScheduledTask {
    lua_State* co = nullptr;
    int thread_ref = LUA_NOREF;
    double wake_at = 0.0;
    double started_at = 0.0;
    int nargs = 0;
    bool is_wait = false;
    bool cancelled = false;
};

#if defined(_WIN32)
struct ChildHandle {
    HANDLE process_handle = nullptr;
    HANDLE stdin_h = nullptr;
    HANDLE stdout_h = nullptr;
    HANDLE stderr_h = nullptr;
    bool reaped = false;
    bool ok = false;
    int exit_code = -1;

    void close_stdin() {
        if (stdin_h && stdin_h != INVALID_HANDLE_VALUE) {
            CloseHandle(stdin_h);
            stdin_h = nullptr;
        }
    }
    void close_stdout() {
        if (stdout_h && stdout_h != INVALID_HANDLE_VALUE) {
            CloseHandle(stdout_h);
            stdout_h = nullptr;
        }
    }
    void close_stderr() {
        if (stderr_h && stderr_h != INVALID_HANDLE_VALUE) {
            CloseHandle(stderr_h);
            stderr_h = nullptr;
        }
    }
    void record_exit_code() {
        DWORD code = 0;
        if (GetExitCodeProcess(process_handle, &code)) {
            exit_code = static_cast<int>(code);
            ok = (code == 0);
        } else {
            exit_code = -1;
            ok = false;
        }
        CloseHandle(process_handle);
        process_handle = nullptr;
        reaped = true;
    }
    void wait_reap() {
        if (reaped || !process_handle) return;
        WaitForSingleObject(process_handle, INFINITE);
        record_exit_code();
    }
    void kill_child() {
        if (!reaped && process_handle) {
            TerminateProcess(process_handle, 1);
        }
    }
    void teardown() {
        close_stdin();
        close_stdout();
        close_stderr();
        if (!reaped && process_handle) {
            DWORD r = WaitForSingleObject(process_handle, 0);
            if (r == WAIT_OBJECT_0) {
                record_exit_code();
            } else if (r == WAIT_TIMEOUT) {
                TerminateProcess(process_handle, 1);
                wait_reap();
            } else {
                CloseHandle(process_handle);
                process_handle = nullptr;
                reaped = true;
            }
        }
    }
    ~ChildHandle() { teardown(); }
};
#else
struct ChildHandle {
    pid_t pid = -1;
    int stdin_fd = -1;
    int stdout_fd = -1;
    int stderr_fd = -1;
    bool reaped = false;
    bool ok = false;
    int exit_code = -1;

    void close_stdin() {
        if (stdin_fd >= 0) {
            close(stdin_fd);
            stdin_fd = -1;
        }
    }
    void close_stdout() {
        if (stdout_fd >= 0) {
            close(stdout_fd);
            stdout_fd = -1;
        }
    }
    void close_stderr() {
        if (stderr_fd >= 0) {
            close(stderr_fd);
            stderr_fd = -1;
        }
    }
    void record_status(int st) {
        reaped = true;
        if (WIFEXITED(st)) {
            exit_code = WEXITSTATUS(st);
            ok = (exit_code == 0);
        } else if (WIFSIGNALED(st)) {
            exit_code = WTERMSIG(st);
            ok = false;
        } else {
            exit_code = -1;
            ok = false;
        }
    }
    void wait_reap() {
        if (reaped || pid <= 0) return;
        int st = 0;
        pid_t r;
        do {
            r = waitpid(pid, &st, 0);
        } while (r < 0 && errno == EINTR);
        if (r == pid) {
            record_status(st);
        } else if (r < 0 && errno == ECHILD) {
            reaped = true;
        }
    }
    void kill_child() {
        if (!reaped && pid > 0) {
            kill(pid, SIGKILL);
        }
    }
    void teardown() {
        close_stdin();
        close_stdout();
        close_stderr();
        if (!reaped && pid > 0) {
            int st = 0;
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid) {
                record_status(st);
            } else if (r == 0) {
                kill(pid, SIGKILL);
                wait_reap();
            } else {
                reaped = true;
            }
        }
    }
    ~ChildHandle() { teardown(); }
};
#endif

struct HttpServer {
    uint64_t id = 0;
    lb_sock_t listen_fd = kLbInvalidSock;
    std::string ip;
    uint16_t port = 0;
    bool stopped = false;
    int handle_request_ref = LUA_NOREF;
    int handle_ws_ref = LUA_NOREF;
    int wrapper_ref = LUA_NOREF;
};

struct HttpConn {
    uint64_t id = 0;
    uint64_t server_id = 0;
    lb_sock_t fd = kLbInvalidSock;
    bool keep_alive = false;
    bool handling = false;
    bool close_after_tx = false;
    std::string rx_buf;
    std::string tx_buf;
};

struct WsConn {
    uint64_t id = 0;
    lb_sock_t fd = kLbInvalidSock;
    bool is_client = false;
    bool tcp_connected = true;
    bool handshake_done = true;
    bool closed = false;
    bool close_sent = false;
    bool has_close_code = false;
    int close_code = 0;
    std::string rx_buf;
    std::string tx_buf;
    std::string ws_key;
    std::string frag_buf;
    std::deque<std::string> inbox;
    std::deque<ScheduledTask> waiters;
    bool has_connect_waiter = false;
    ScheduledTask connect_waiter;
    int table_ref = LUA_NOREF;
};

struct LoopbackHttpReq {
    lb_sock_t fd = kLbInvalidSock;
    bool tcp_connected = false;
    bool is_head = false;
    std::string req_bytes;
    size_t sent = 0;
    std::string rx_buf;
    ScheduledTask waiter;
};

struct RuntimeCtx {
    lua_State* main_L = nullptr;
    bool jit_enabled = true;
    bool cache_enabled = true;
    bool exited = false;
    bool fallback = false;
    bool had_side_effect = false;
    bool fallback_blocked = false;
    int32_t exit_code = 0;
    std::string fallback_reason;
    std::string script_path;
    std::vector<std::string> script_args;
    std::unordered_map<std::string, int> module_cache;
    std::unordered_map<std::string, int> builtin_cache;
    std::vector<ScheduledTask> deferred;
    std::vector<ScheduledTask> timers;
    std::vector<std::unique_ptr<ChildHandle>> children;
    uint64_t next_net_id = 1;
    std::vector<std::unique_ptr<HttpServer>> servers;
    std::vector<std::unique_ptr<HttpConn>> http_conns;
    std::vector<std::unique_ptr<WsConn>> ws_conns;
    std::vector<std::unique_ptr<LoopbackHttpReq>> loopback_reqs;

    void close_all_net() {
        for (auto& s : servers) {
            if (lb_sock_valid(s->listen_fd)) { lb_sock_close(s->listen_fd); s->listen_fd = kLbInvalidSock; }
            s->stopped = true;
        }
        for (auto& c : http_conns) {
            if (lb_sock_valid(c->fd)) { lb_sock_close(c->fd); c->fd = kLbInvalidSock; }
        }
        for (auto& w : ws_conns) {
            if (lb_sock_valid(w->fd)) { lb_sock_close(w->fd); w->fd = kLbInvalidSock; }
            w->closed = true;
        }
        for (auto& r : loopback_reqs) {
            if (lb_sock_valid(r->fd)) { lb_sock_close(r->fd); r->fd = kLbInvalidSock; }
        }
    }
};

static thread_local RuntimeCtx* tl_active_ctx = nullptr;
static thread_local std::string tl_last_fallback_reason;

struct ActiveCtxGuard {
    RuntimeCtx* prev;
    explicit ActiveCtxGuard(RuntimeCtx* cur) : prev(tl_active_ctx) { tl_active_ctx = cur; }
    ~ActiveCtxGuard() { tl_active_ctx = prev; }
};

static RuntimeCtx* get_ctx(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, kCtxKey);
    auto* ctx = reinterpret_cast<RuntimeCtx*>(lua_touserdata(L, -1));
    lua_pop(L, 1);
    return ctx;
}

static int l_trigger_fallback(lua_State* L) {
    auto* ctx = get_ctx(L);
    const char* api = lua_isstring(L, 1) ? lua_tostring(L, 1) : "unimplemented API";
    if (ctx) {
        ctx->fallback_reason = api;
        if (ctx->had_side_effect) {
            ctx->fallback_blocked = true;
            luaL_error(
                L,
                "lune-blood: refusing mid-script fallback to upstream lune for '%s' after side effects already occurred (re-running from line 1 would duplicate mutations). Set LUNE_BLOOD_PASSTHROUGH=1 to run directly on upstream lune.",
                api
            );
            return 0;
        }
        ctx->fallback = true;
    }
    lua_pushstring(L, kFallbackSentinel);
    lua_error(L);
    return 0;
}

static const char* const kDisabledBuiltins[] = { "typeof", "type", nullptr };

static std::string compile_with_cache(RuntimeCtx* ctx, const char* src, size_t len, int opt, int dbg, int cov, int type_info = 1) {
    bool can_cache = ctx && ctx->cache_enabled && cov == 0 && type_info == 1;
    if (can_cache) {
        std::string req;
        req.reserve(2 + len);
        req.push_back(static_cast<char>(opt));
        req.push_back(static_cast<char>(dbg));
        req.append(src, len);
        std::string cached;
        if (host_call_str(LB_OP_CACHE_GET, req, cached) == 0 && !cached.empty()) {
            return cached;
        }
    }
    lua_CompileOptions opts = {};
    opts.optimizationLevel = opt;
    opts.debugLevel = dbg;
    opts.typeInfoLevel = type_info;
    opts.coverageLevel = cov;
    opts.disabledBuiltins = kDisabledBuiltins;
    size_t out_len = 0;
    char* raw = luau_compile(src, len, &opts, &out_len);
    std::string bc;
    if (raw) {
        bc.assign(raw, out_len);
        free(raw);
    }
    if (can_cache && !bc.empty() && static_cast<uint8_t>(bc[0]) != 0) {
        std::string req;
        req.reserve(6 + len + bc.size());
        req.push_back(static_cast<char>(opt));
        req.push_back(static_cast<char>(dbg));
        append_u32_le(req, static_cast<uint32_t>(len));
        req.append(src, len);
        req.append(bc);
        std::string ignored;
        host_call_str(LB_OP_CACHE_PUT, req, ignored);
    }
    return bc;
}

// ---------------------------------------------------------------------------
// High-speed Direct JSON <-> Lua Stack Codec (zero intermediate AST)
// ---------------------------------------------------------------------------
static void json_append_escaped(std::string& out, const char* s, size_t len) {
    out.push_back('"');
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out.append(buf, 6);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

static bool lua_to_json(lua_State* L, int idx, std::string& out, int depth, std::string& err) {
    if (depth > 128) {
        err = "JSON encoding exceeded maximum nesting depth";
        return false;
    }
    idx = lua_absindex(L, idx);
    int t = lua_type(L, idx);
    switch (t) {
        case LUA_TNIL:
            out.append("null");
            return true;
        case LUA_TBOOLEAN:
            out.append(lua_toboolean(L, idx) ? "true" : "false");
            return true;
        case LUA_TNUMBER: {
            double v = lua_tonumber(L, idx);
            if (!std::isfinite(v)) {
                out.append("null");
                return true;
            }
            double iv = std::trunc(v);
            char buf[64];
            if (v == iv && v >= -9007199254740992.0 && v <= 9007199254740992.0) {
                snprintf(buf, sizeof(buf), "%.0f", v == 0.0 ? 0.0 : v);
            } else {
                snprintf(buf, sizeof(buf), "%.17g", v);
            }
            out.append(buf);
            return true;
        }
        case LUA_TSTRING: {
            size_t len = 0;
            const char* s = lua_tolstring(L, idx, &len);
            json_append_escaped(out, s, len);
            return true;
        }
        case LUA_TTABLE: {
            // Determine whether table is an array (contiguous 1..N integer keys and no non-integer keys)
            size_t count = 0;
            size_t max_i = 0;
            bool is_array = true;
            std::vector<std::string> keys;
            lua_pushnil(L);
            while (lua_next(L, idx) != 0) {
                lua_pop(L, 1);
                ++count;
                if (lua_type(L, -1) == LUA_TNUMBER) {
                    double k = lua_tonumber(L, -1);
                    if (k >= 1.0 && std::floor(k) == k && k <= 2147483647.0) {
                        size_t ki = static_cast<size_t>(k);
                        if (ki > max_i) max_i = ki;
                    } else {
                        is_array = false;
                    }
                } else {
                    is_array = false;
                    if (lua_type(L, -1) == LUA_TSTRING) {
                        size_t len = 0;
                        const char* key = lua_tolstring(L, -1, &len);
                        keys.emplace_back(key, len);
                    }
                }
            }
            if (count == 0) {
                out.append("{}");
                return true;
            }
            if (is_array && max_i == count) {
                out.push_back('[');
                for (size_t i = 1; i <= count; ++i) {
                    if (i > 1) out.push_back(',');
                    lua_rawgeti(L, idx, static_cast<int>(i));
                    bool ok = lua_to_json(L, -1, out, depth + 1, err);
                    lua_pop(L, 1);
                    if (!ok) return false;
                }
                out.push_back(']');
                return true;
            }
            // Luau hash iteration depends on table history. Order the unescaped
            // keys by bytes, then fetch each value without invoking __index.
            std::sort(keys.begin(), keys.end());
            out.push_back('{');
            bool first = true;
            for (const auto& key : keys) {
                if (!first) out.push_back(',');
                first = false;
                json_append_escaped(out, key.data(), key.size());
                out.push_back(':');
                lua_pushlstring(L, key.data(), key.size());
                lua_rawget(L, idx);
                const bool ok = lua_to_json(L, -1, out, depth + 1, err);
                lua_pop(L, 1);
                if (!ok) return false;
            }
            out.push_back('}');
            return true;
        }
        default:
            err = std::string("Cannot JSON-encode value of type ") + lua_typename(L, t);
            return false;
    }
}

struct JsonParser {
    const char* s;
    size_t len;
    size_t pos;
    std::string err;

    void skip_ws() {
        while (pos < len) {
            char c = s[pos];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos;
            else break;
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (pos + 4 > len) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[pos++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }

    static void append_utf8(std::string& dst, uint32_t cp) {
        if (cp <= 0x7F) {
            dst.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            dst.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            dst.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            dst.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_string(std::string& out) {
        if (pos >= len || s[pos] != '"') { err = "expected '\"'"; return false; }
        ++pos;
        out.clear();
        while (pos < len) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= len) { err = "unterminated escape"; return false; }
                char e = s[pos++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) { err = "invalid unicode escape"; return false; }
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= len && s[pos] == '\\' && s[pos + 1] == 'u') {
                            pos += 2;
                            uint32_t lo = 0;
                            if (!parse_hex4(lo)) { err = "invalid surrogate escape"; return false; }
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: err = "invalid escape character"; return false;
                }
            } else {
                out.push_back(c);
            }
        }
        err = "unterminated string";
        return false;
    }

    bool parse_value(lua_State* L, int depth) {
        if (depth > 128) { err = "JSON nesting too deep"; return false; }
        skip_ws();
        if (pos >= len) { err = "unexpected end of JSON"; return false; }
        char c = s[pos];
        if (c == '"') {
            std::string str;
            if (!parse_string(str)) return false;
            lua_pushlstring(L, str.data(), str.size());
            return true;
        }
        if (c == '{') {
            ++pos;
            lua_newtable(L);
            skip_ws();
            if (pos < len && s[pos] == '}') { ++pos; return true; }
            while (pos < len) {
                skip_ws();
                std::string key;
                if (!parse_string(key)) { lua_pop(L, 1); return false; }
                skip_ws();
                if (pos >= len || s[pos] != ':') { lua_pop(L, 1); err = "expected ':'"; return false; }
                ++pos;
                lua_pushlstring(L, key.data(), key.size());
                if (!parse_value(L, depth + 1)) { lua_pop(L, 2); return false; }
                lua_rawset(L, -3);
                skip_ws();
                if (pos < len && s[pos] == ',') { ++pos; continue; }
                if (pos < len && s[pos] == '}') { ++pos; return true; }
                lua_pop(L, 1);
                err = "expected ',' or '}'";
                return false;
            }
            lua_pop(L, 1);
            err = "unterminated object";
            return false;
        }
        if (c == '[') {
            ++pos;
            lua_newtable(L);
            skip_ws();
            if (pos < len && s[pos] == ']') { ++pos; return true; }
            int idx = 1;
            while (pos < len) {
                if (!parse_value(L, depth + 1)) { lua_pop(L, 1); return false; }
                lua_rawseti(L, -2, idx++);
                skip_ws();
                if (pos < len && s[pos] == ',') { ++pos; continue; }
                if (pos < len && s[pos] == ']') { ++pos; return true; }
                lua_pop(L, 1);
                err = "expected ',' or ']'";
                return false;
            }
            lua_pop(L, 1);
            err = "unterminated array";
            return false;
        }
        if (c == 't' && pos + 4 <= len && memcmp(s + pos, "true", 4) == 0) {
            pos += 4;
            lua_pushboolean(L, 1);
            return true;
        }
        if (c == 'f' && pos + 5 <= len && memcmp(s + pos, "false", 5) == 0) {
            pos += 5;
            lua_pushboolean(L, 0);
            return true;
        }
        if (c == 'n' && pos + 4 <= len && memcmp(s + pos, "null", 4) == 0) {
            pos += 4;
            lua_pushnil(L);
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            size_t start = pos;
            if (s[pos] == '-') ++pos;
            while (pos < len && s[pos] >= '0' && s[pos] <= '9') ++pos;
            if (pos < len && s[pos] == '.') {
                ++pos;
                while (pos < len && s[pos] >= '0' && s[pos] <= '9') ++pos;
            }
            if (pos < len && (s[pos] == 'e' || s[pos] == 'E')) {
                ++pos;
                if (pos < len && (s[pos] == '+' || s[pos] == '-')) ++pos;
                while (pos < len && s[pos] >= '0' && s[pos] <= '9') ++pos;
            }
            std::string num_s(s + start, pos - start);
            char* endp = nullptr;
            double v = strtod(num_s.c_str(), &endp);
            if (!endp || static_cast<size_t>(endp - num_s.c_str()) != num_s.size()) {
                err = "invalid number";
                return false;
            }
            lua_pushnumber(L, v);
            return true;
        }
        err = "unexpected character in JSON";
        return false;
    }
};

static bool json_to_lua(lua_State* L, const char* s, size_t len, std::string& err) {
    JsonParser p{s, len, 0, ""};
    if (!p.parse_value(L, 0)) {
        err = p.err;
        return false;
    }
    p.skip_ws();
    if (p.pos != p.len) {
        lua_pop(L, 1);
        err = "trailing characters after JSON value";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// @lune/fs
// ---------------------------------------------------------------------------
static int l_fs_readFile(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    if (host_call(LB_OP_FS_READ_FILE, p, len, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_fs_writeFile(lua_State* L) {
    size_t plen = 0, dlen = 0;
    const char* p = luaL_checklstring(L, 1, &plen);
    const char* d = nullptr;
    if (lua_isbuffer(L, 2)) {
        d = static_cast<const char*>(lua_tobuffer(L, 2, &dlen));
    } else {
        d = luaL_checklstring(L, 2, &dlen);
    }
    std::string req;
    req.reserve(4 + plen + dlen);
    append_u32_le(req, static_cast<uint32_t>(plen));
    req.append(p, plen);
    req.append(d, dlen);
    std::string out;
    if (host_call_str(LB_OP_FS_WRITE_FILE, req, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    return 0;
}

static int l_fs_readDir(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    if (host_call(LB_OP_FS_READ_DIR, p, len, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    lua_newtable(L);
    size_t off = 0;
    int idx = 1;
    while (off + 4 <= out.size()) {
        uint32_t slen = read_u32_le(out, off);
        off += 4;
        if (off + slen > out.size()) break;
        lua_pushlstring(L, out.data() + off, slen);
        lua_rawseti(L, -2, idx++);
        off += slen;
    }
    return 1;
}

static int l_fs_writeDir(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    if (host_call(LB_OP_FS_WRITE_DIR, p, len, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    return 0;
}

static int l_fs_removeFile(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    if (host_call(LB_OP_FS_REMOVE_FILE, p, len, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    return 0;
}

static int l_fs_removeDir(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    if (host_call(LB_OP_FS_REMOVE_DIR, p, len, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    return 0;
}

static int l_fs_isFile(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    host_call(LB_OP_FS_IS_FILE, p, len, out);
    lua_pushboolean(L, !out.empty() && out[0] == '1');
    return 1;
}

static int l_fs_isDir(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    host_call(LB_OP_FS_IS_DIR, p, len, out);
    lua_pushboolean(L, !out.empty() && out[0] == '1');
    return 1;
}

static int l_fs_copy_or_move(lua_State* L, uint32_t op) {
    size_t flen = 0, tlen = 0;
    const char* f = luaL_checklstring(L, 1, &flen);
    const char* t = luaL_checklstring(L, 2, &tlen);
    bool overwrite = false;
    if (lua_isboolean(L, 3)) {
        overwrite = lua_toboolean(L, 3) != 0;
    } else if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "overwrite");
        overwrite = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);
    }
    std::string req;
    req.reserve(9 + flen + tlen);
    append_u32_le(req, static_cast<uint32_t>(flen));
    req.append(f, flen);
    append_u32_le(req, static_cast<uint32_t>(tlen));
    req.append(t, tlen);
    req.push_back(overwrite ? 1 : 0);
    std::string out;
    if (host_call_str(op, req, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    return 0;
}

static int l_fs_copy(lua_State* L) { return l_fs_copy_or_move(L, LB_OP_FS_COPY); }
static int l_fs_move(lua_State* L) { return l_fs_copy_or_move(L, LB_OP_FS_MOVE); }

static void push_datetime_obj(lua_State* L, double unix_sec);

static int l_fs_metadata(lua_State* L) {
    size_t len = 0;
    const char* p = luaL_checklstring(L, 1, &len);
    std::string out;
    host_call(LB_OP_FS_METADATA, p, len, out);
    std::string err;
    if (!json_to_lua(L, out.data(), out.size(), err)) {
        luaL_error(L, "fs.metadata error: %s", err.c_str());
    }
    if (lua_istable(L, -1)) {
        static const char* kTimeFields[] = {"modifiedAt", "createdAt", "accessedAt"};
        for (const char* field : kTimeFields) {
            lua_getfield(L, -1, field);
            if (lua_isnumber(L, -1)) {
                double ms = lua_tonumber(L, -1);
                lua_pop(L, 1);
                push_datetime_obj(L, ms / 1000.0);
                lua_setfield(L, -2, field);
            } else {
                lua_pop(L, 1);
            }
        }
    }
    return 1;
}

static int open_lune_fs(lua_State* L) {
    static const luaL_Reg funcs[] = {
        {"readFile", l_fs_readFile},
        {"writeFile", l_fs_writeFile},
        {"readDir", l_fs_readDir},
        {"writeDir", l_fs_writeDir},
        {"removeFile", l_fs_removeFile},
        {"removeDir", l_fs_removeDir},
        {"isFile", l_fs_isFile},
        {"isDir", l_fs_isDir},
        {"copy", l_fs_copy},
        {"move", l_fs_move},
        {"metadata", l_fs_metadata},
        {nullptr, nullptr},
    };
    lua_newtable(L);
    luaL_register(L, nullptr, funcs);
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/process
// ---------------------------------------------------------------------------
static int l_process_exit(lua_State* L) {
    int code = luaL_optinteger(L, 1, 0);
    auto* ctx = get_ctx(L);
    if (ctx) {
        ctx->exited = true;
        ctx->exit_code = code;
    }
    lua_pushstring(L, kExitSentinel);
    lua_error(L);
    return 0;
}

static int l_process_exec(lua_State* L) {
    size_t plen = 0;
    const char* prog = luaL_checklstring(L, 1, &plen);
    std::string req = "{\"program\":";
    json_append_escaped(req, prog, plen);

    // Optional args array (arg 2)
    if (lua_istable(L, 2)) {
        req.append(",\"args\":[");
        int n = lua_objlen(L, 2);
        for (int i = 1; i <= n; ++i) {
            if (i > 1) req.push_back(',');
            lua_rawgeti(L, 2, i);
            size_t alen = 0;
            const char* as = luaL_tolstring(L, -1, &alen);
            json_append_escaped(req, as, alen);
            lua_pop(L, 2);
        }
        req.push_back(']');
    }

    // Optional options table (arg 3)
    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "cwd");
        if (lua_isstring(L, -1)) {
            size_t l = 0;
            const char* s = lua_tolstring(L, -1, &l);
            req.append(",\"cwd\":");
            json_append_escaped(req, s, l);
        }
        lua_pop(L, 1);

        lua_getfield(L, 3, "shell");
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) {
            req.append(",\"shell\":\"true\"");
        } else if (lua_isstring(L, -1)) {
            size_t l = 0;
            const char* s = lua_tolstring(L, -1, &l);
            req.append(",\"shell\":");
            json_append_escaped(req, s, l);
        }
        lua_pop(L, 1);

        lua_getfield(L, 3, "env");
        if (lua_istable(L, -1)) {
            std::string env_json, err;
            if (lua_to_json(L, -1, env_json, 0, err)) {
                req.append(",\"env\":");
                req.append(env_json);
            }
        }
        lua_pop(L, 1);
    }

    req.push_back('}');
    if (req.size() > UINT32_MAX) luaL_error(L, "process.exec metadata too long");
    std::string packet;
    append_u32_le(packet, static_cast<uint32_t>(req.size()));
    packet.push_back(0);
    packet.append(req);

    if (lua_istable(L, 3)) {
        // Prefer Lune's stdio.stdin and keep the original top-level alias.
        lua_getfield(L, 3, "stdio");
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "stdin");
            lua_remove(L, -2);
        } else {
            lua_pop(L, 1);
            lua_pushnil(L);
        }
        if (lua_isnil(L, -1)) {
            lua_pop(L, 1);
            lua_getfield(L, 3, "stdin");
        }
        if (!lua_isnil(L, -1)) {
            size_t len = 0;
            const char* input;
            if (lua_isbuffer(L, -1)) {
                input = static_cast<const char*>(lua_tobuffer(L, -1, &len));
            } else {
                input = luaL_checklstring(L, -1, &len);
            }
            packet[4] = 1;
            if (len != 0) packet.append(input, len);
        }
        lua_pop(L, 1);
    }

    std::string out;
    if (host_call_str(LB_OP_PROC_EXEC, packet, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    const uint32_t code = read_u32_le(out, 0);
    const size_t stdout_len = read_u32_le(out, 4);
    if (out.size() < 8 || stdout_len > out.size() - 8) {
        luaL_error(L, "truncated process.exec result");
    }
    lua_createtable(L, 0, 4);
    lua_pushboolean(L, code == 0);
    lua_setfield(L, -2, "ok");
    lua_pushinteger(L, code == UINT32_MAX ? -1 : static_cast<int>(code));
    lua_setfield(L, -2, "code");
    lua_pushlstring(L, out.data() + 8, stdout_len);
    lua_setfield(L, -2, "stdout");
    lua_pushlstring(L, out.data() + 8 + stdout_len, out.size() - 8 - stdout_len);
    lua_setfield(L, -2, "stderr");
    return 1;
}

static int l_env_index(lua_State* L) {
    size_t klen = 0;
    const char* k = luaL_checklstring(L, 2, &klen);
    std::string out;
    if (host_call(LB_OP_PROC_ENV_GET, k, klen, out) == 0) {
        lua_pushlstring(L, out.data(), out.size());
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

static int l_env_newindex(lua_State* L) {
    const char* k = luaL_checkstring(L, 2);
#if defined(_WIN32)
    if (lua_isnil(L, 3)) {
        _putenv_s(k, "");
    } else {
        const char* v = luaL_checkstring(L, 3);
        _putenv_s(k, v);
    }
#else
    if (lua_isnil(L, 3)) {
        unsetenv(k);
    } else {
        const char* v = luaL_checkstring(L, 3);
        setenv(k, v, 1);
    }
#endif
    return 0;
}

#if !defined(_WIN32)
static void set_cloexec(int fd) {
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFD, 0);
        if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    }
}
#endif

struct ChildWriterUD {
    ChildHandle* child;
};

struct ChildReaderUD {
    ChildHandle* child;
    bool is_stderr;
};

static int l_child_writer_write(lua_State* L) {
    auto* ud = reinterpret_cast<ChildWriterUD*>(luaL_checkudata(L, 1, "ChildProcessWriter"));
#if defined(_WIN32)
    if (!ud || !ud->child || !ud->child->stdin_h) {
        return 0;
    }
    size_t len = 0;
    const char* data = nullptr;
    if (lua_isbuffer(L, 2)) {
        data = static_cast<const char*>(lua_tobuffer(L, 2, &len));
    } else {
        data = luaL_checklstring(L, 2, &len);
    }
    size_t off = 0;
    while (off < len) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - off, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(ud->child->stdin_h, data + off, chunk, &written, nullptr)) {
            DWORD e = GetLastError();
            if (e == ERROR_BROKEN_PIPE || e == ERROR_NO_DATA) break;
            luaL_error(L, "ChildProcess stdin write failed: %s", lb_win32_strerror(e).c_str());
            return 0;
        }
        off += static_cast<size_t>(written);
    }
#else
    if (!ud || !ud->child || ud->child->stdin_fd < 0) {
        return 0;
    }
    size_t len = 0;
    const char* data = nullptr;
    if (lua_isbuffer(L, 2)) {
        data = static_cast<const char*>(lua_tobuffer(L, 2, &len));
    } else {
        data = luaL_checklstring(L, 2, &len);
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(ud->child->stdin_fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EPIPE) break;
            luaL_error(L, "ChildProcess stdin write failed: %s", strerror(errno));
            return 0;
        }
        off += static_cast<size_t>(n);
    }
#endif
    return 0;
}

static int l_child_writer_close(lua_State* L) {
    auto* ud = reinterpret_cast<ChildWriterUD*>(luaL_checkudata(L, 1, "ChildProcessWriter"));
    if (ud && ud->child) {
        ud->child->close_stdin();
    }
    return 0;
}

static int l_child_reader_read(lua_State* L) {
    auto* ud = reinterpret_cast<ChildReaderUD*>(luaL_checkudata(L, 1, "ChildProcessReader"));
    if (!ud || !ud->child) {
        lua_pushnil(L);
        return 1;
    }
#if defined(_WIN32)
    HANDLE& h = ud->is_stderr ? ud->child->stderr_h : ud->child->stdout_h;
    if (!h) {
        lua_pushnil(L);
        return 1;
    }
    size_t chunk_size = 65536;
    if (!lua_isnoneornil(L, 2)) {
        int requested = luaL_checkinteger(L, 2);
        if (requested <= 0) {
            lua_pushlstring(L, "", 0);
            return 1;
        }
        chunk_size = static_cast<size_t>(requested);
    }
    std::string buf(chunk_size, '\0');
    DWORD got = 0;
    BOOL ok = ReadFile(h, &buf[0], static_cast<DWORD>(std::min<size_t>(chunk_size, 1u << 24)), &got, nullptr);
    if (!ok || got == 0) {
        if (!ok && GetLastError() == ERROR_BROKEN_PIPE) {
            if (ud->is_stderr) ud->child->close_stderr();
            else ud->child->close_stdout();
        } else if (got == 0) {
            if (ud->is_stderr) ud->child->close_stderr();
            else ud->child->close_stdout();
        }
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, buf.data(), static_cast<size_t>(got));
    return 1;
#else
    int& fd = ud->is_stderr ? ud->child->stderr_fd : ud->child->stdout_fd;
    if (fd < 0) {
        lua_pushnil(L);
        return 1;
    }
    size_t chunk_size = 65536;
    if (!lua_isnoneornil(L, 2)) {
        int requested = luaL_checkinteger(L, 2);
        if (requested <= 0) {
            lua_pushlstring(L, "", 0);
            return 1;
        }
        chunk_size = static_cast<size_t>(requested);
    }
    std::string buf(chunk_size, '\0');
    ssize_t n;
    do {
        n = read(fd, &buf[0], chunk_size);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
        if (n == 0) {
            if (ud->is_stderr) ud->child->close_stderr();
            else ud->child->close_stdout();
        }
        lua_pushnil(L);
        return 1;
    }
    lua_pushlstring(L, buf.data(), static_cast<size_t>(n));
    return 1;
#endif
}

static int l_child_reader_read_to_end(lua_State* L) {
    auto* ud = reinterpret_cast<ChildReaderUD*>(luaL_checkudata(L, 1, "ChildProcessReader"));
    if (!ud || !ud->child) {
        lua_pushlstring(L, "", 0);
        return 1;
    }
#if defined(_WIN32)
    HANDLE& h = ud->is_stderr ? ud->child->stderr_h : ud->child->stdout_h;
    if (!h) {
        lua_pushlstring(L, "", 0);
        return 1;
    }
    std::string out;
    char tmp[16384];
    while (true) {
        DWORD got = 0;
        if (ReadFile(h, tmp, static_cast<DWORD>(sizeof(tmp)), &got, nullptr)) {
            if (got == 0) break;
            out.append(tmp, static_cast<size_t>(got));
        } else {
            break;
        }
    }
    if (ud->is_stderr) ud->child->close_stderr();
    else ud->child->close_stdout();
    lua_pushlstring(L, out.data(), out.size());
    return 1;
#else
    int& fd = ud->is_stderr ? ud->child->stderr_fd : ud->child->stdout_fd;
    if (fd < 0) {
        lua_pushlstring(L, "", 0);
        return 1;
    }
    std::string out;
    char tmp[16384];
    while (true) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n > 0) {
            out.append(tmp, static_cast<size_t>(n));
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (ud->is_stderr) ud->child->close_stderr();
    else ud->child->close_stdout();
    lua_pushlstring(L, out.data(), out.size());
    return 1;
#endif
}

static void ensure_child_stream_mets(lua_State* L) {
    if (luaL_newmetatable(L, "ChildProcessWriter")) {
        lua_newtable(L);
        lua_pushcfunction(L, l_child_writer_write, "ChildProcessWriter.write");
        lua_setfield(L, -2, "write");
        lua_pushcfunction(L, l_child_writer_close, "ChildProcessWriter.close");
        lua_setfield(L, -2, "close");
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);

    if (luaL_newmetatable(L, "ChildProcessReader")) {
        lua_newtable(L);
        lua_pushcfunction(L, l_child_reader_read, "ChildProcessReader.read");
        lua_setfield(L, -2, "read");
        lua_pushcfunction(L, l_child_reader_read_to_end, "ChildProcessReader.readToEnd");
        lua_setfield(L, -2, "readToEnd");
        lua_setfield(L, -2, "__index");
    }
    lua_pop(L, 1);
}

static int l_child_status(lua_State* L) {
    auto* child = reinterpret_cast<ChildHandle*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (!child) {
        luaL_error(L, "Invalid ChildProcess handle");
        return 0;
    }
    child->wait_reap();
    lua_createtable(L, 0, 2);
    lua_pushboolean(L, child->ok ? 1 : 0);
    lua_setfield(L, -2, "ok");
    lua_pushinteger(L, child->exit_code);
    lua_setfield(L, -2, "code");
    return 1;
}

static int l_child_kill(lua_State* L) {
    auto* child = reinterpret_cast<ChildHandle*>(lua_touserdata(L, lua_upvalueindex(1)));
    if (child) {
        child->kill_child();
    }
    return 0;
}

static int l_process_create(lua_State* L) {
    auto* ctx = get_ctx(L);
    if (!ctx) {
        luaL_error(L, "Missing runtime context");
        return 0;
    }
    size_t plen = 0;
    const char* prog = luaL_checklstring(L, 1, &plen);
    std::string req = "{\"program\":";
    json_append_escaped(req, prog, plen);

    if (lua_istable(L, 2)) {
        req.append(",\"args\":[");
        int n = lua_objlen(L, 2);
        for (int i = 1; i <= n; ++i) {
            if (i > 1) req.push_back(',');
            lua_rawgeti(L, 2, i);
            size_t alen = 0;
            const char* as = luaL_tolstring(L, -1, &alen);
            json_append_escaped(req, as, alen);
            lua_pop(L, 2);
        }
        req.push_back(']');
    }

    if (lua_istable(L, 3)) {
        lua_getfield(L, 3, "cwd");
        if (lua_isstring(L, -1)) {
            size_t l = 0;
            const char* s = lua_tolstring(L, -1, &l);
            req.append(",\"cwd\":");
            json_append_escaped(req, s, l);
        }
        lua_pop(L, 1);

        lua_getfield(L, 3, "shell");
        if (lua_isboolean(L, -1) && lua_toboolean(L, -1)) {
            req.append(",\"shell\":\"true\"");
        } else if (lua_isstring(L, -1)) {
            size_t l = 0;
            const char* s = lua_tolstring(L, -1, &l);
            req.append(",\"shell\":");
            json_append_escaped(req, s, l);
        }
        lua_pop(L, 1);

        lua_getfield(L, 3, "env");
        if (lua_istable(L, -1)) {
            std::string env_json, err;
            if (lua_to_json(L, -1, env_json, 0, err)) {
                req.append(",\"env\":");
                req.append(env_json);
            }
        }
        lua_pop(L, 1);

        lua_getfield(L, 3, "stdio");
        if (lua_isstring(L, -1)) {
            size_t l = 0;
            const char* s = lua_tolstring(L, -1, &l);
            req.append(",\"stdio\":");
            json_append_escaped(req, s, l);
        } else if (lua_istable(L, -1)) {
            std::string stdio_json, err;
            if (lua_to_json(L, -1, stdio_json, 0, err)) {
                req.append(",\"stdio\":");
                req.append(stdio_json);
            }
        }
        lua_pop(L, 1);
    }
    req.push_back('}');

    // Parse/wrap shell/merge env/normalize stdio and mark side effect in pure Blood.
    std::string spec;
    if (host_call_str(LB_OP_PROC_PREPARE, req, spec) != 0) {
        luaL_error(L, "%s", spec.c_str());
        return 0;
    }

    size_t off = 0;
    auto read_str = [&](std::string& dst) -> bool {
        if (off + 4 > spec.size()) return false;
        uint32_t l = read_u32_le(spec, off);
        off += 4;
        if (off + l > spec.size()) return false;
        dst.assign(spec.data() + off, l);
        off += l;
        return true;
    };

    if (spec.size() < 4) {
        luaL_error(L, "Invalid spawn spec from host");
        return 0;
    }
    uint32_t argc = read_u32_le(spec, off);
    off += 4;
    std::vector<std::string> args(argc);
    for (uint32_t i = 0; i < argc; ++i) {
        if (!read_str(args[i])) {
            luaL_error(L, "Truncated spawn spec args");
            return 0;
        }
    }
    std::string cwd;
    if (!read_str(cwd) || off + 5 > spec.size()) {
        luaL_error(L, "Truncated spawn spec cwd/env");
        return 0;
    }
    bool has_env = spec[off++] != 0;
    uint32_t envc = read_u32_le(spec, off);
    off += 4;
    std::vector<std::string> envs(envc);
    for (uint32_t i = 0; i < envc; ++i) {
        if (!read_str(envs[i])) {
            luaL_error(L, "Truncated spawn spec env");
            return 0;
        }
    }
    if (off + 3 > spec.size() || args.empty()) {
        luaL_error(L, "Truncated spawn spec stdio");
        return 0;
    }
    uint8_t stdin_mode = static_cast<uint8_t>(spec[off++]);
    uint8_t stdout_mode = static_cast<uint8_t>(spec[off++]);
    uint8_t stderr_mode = static_cast<uint8_t>(spec[off++]);

#if defined(_WIN32)
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE in_r = nullptr, in_w = nullptr;
    HANDLE out_r = nullptr, out_w = nullptr;
    HANDLE err_r = nullptr, err_w = nullptr;
    HANDLE nul_r = nullptr, nul_w = nullptr;

    auto close_h = [](HANDLE& h) {
        if (h && h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = nullptr;
        }
    };
    auto cleanup_handles = [&]() {
        close_h(in_r); close_h(in_w);
        close_h(out_r); close_h(out_w);
        close_h(err_r); close_h(err_w);
        close_h(nul_r); close_h(nul_w);
    };

    if (stdin_mode == 0) {
        if (!CreatePipe(&in_r, &in_w, &sa, 0)) {
            cleanup_handles();
            luaL_error(L, "CreatePipe(stdin) failed: %s", lb_win32_strerror(GetLastError()).c_str());
            return 0;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    }
    if (stdout_mode == 0) {
        if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
            cleanup_handles();
            luaL_error(L, "CreatePipe(stdout) failed: %s", lb_win32_strerror(GetLastError()).c_str());
            return 0;
        }
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    }
    if (stderr_mode == 0) {
        if (!CreatePipe(&err_r, &err_w, &sa, 0)) {
            cleanup_handles();
            luaL_error(L, "CreatePipe(stderr) failed: %s", lb_win32_strerror(GetLastError()).c_str());
            return 0;
        }
        SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    }
    if (stdin_mode == 2) {
        nul_r = CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (stdout_mode == 2 || stderr_mode == 2) {
        nul_w = CreateFileA("NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = (stdin_mode == 0) ? in_r : (stdin_mode == 2 && nul_r && nul_r != INVALID_HANDLE_VALUE ? nul_r : GetStdHandle(STD_INPUT_HANDLE));
    si.hStdOutput = (stdout_mode == 0) ? out_w : (stdout_mode == 2 && nul_w && nul_w != INVALID_HANDLE_VALUE ? nul_w : GetStdHandle(STD_OUTPUT_HANDLE));
    si.hStdError = (stderr_mode == 0) ? err_w : (stderr_mode == 2 && nul_w && nul_w != INVALID_HANDLE_VALUE ? nul_w : GetStdHandle(STD_ERROR_HANDLE));

    std::string cmdline;
    if (args.size() == 3 && args[0] == "cmd" && args[1] == "/C") {
        cmdline = "cmd /C " + args[2];
    } else {
        for (size_t i = 0; i < args.size(); ++i) {
            if (i > 0) cmdline.push_back(' ');
            cmdline += lb_win_quote_arg(args[i]);
        }
    }

    std::string env_block;
    if (has_env) {
        for (const auto& e : envs) {
            env_block.append(e);
            env_block.push_back('\0');
        }
        env_block.push_back('\0');
    }

    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessA(
        nullptr,
        &cmdline[0],
        nullptr,
        nullptr,
        TRUE,
        0,
        has_env ? static_cast<LPVOID>(&env_block[0]) : nullptr,
        cwd.empty() ? nullptr : cwd.c_str(),
        &si,
        &pi
    );
    DWORD spawn_err = ok ? 0 : GetLastError();

    close_h(in_r);
    close_h(out_w);
    close_h(err_w);
    close_h(nul_r);
    close_h(nul_w);

    if (!ok) {
        cleanup_handles();
        luaL_error(L, "Failed to spawn '%s': %s", args[0].c_str(), lb_win32_strerror(spawn_err).c_str());
        return 0;
    }

    CloseHandle(pi.hThread);
    auto handle = std::make_unique<ChildHandle>();
    handle->process_handle = pi.hProcess;
    handle->stdin_h = in_w;
    handle->stdout_h = out_r;
    handle->stderr_h = err_r;
    ChildHandle* raw_child = handle.get();
    ctx->children.push_back(std::move(handle));
#else
    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    int exec_err_pipe[2] = {-1, -1};

    auto cleanup_pipes = [&]() {
        int* fds[8] = {&in_pipe[0], &in_pipe[1], &out_pipe[0], &out_pipe[1], &err_pipe[0], &err_pipe[1], &exec_err_pipe[0], &exec_err_pipe[1]};
        for (int* p : fds) {
            if (*p >= 0) { close(*p); *p = -1; }
        }
    };

    if (pipe(exec_err_pipe) != 0) {
        luaL_error(L, "Failed to create exec error pipe: %s", strerror(errno));
        return 0;
    }
    set_cloexec(exec_err_pipe[0]);
    set_cloexec(exec_err_pipe[1]);

    if (stdin_mode == 0) {
        if (pipe(in_pipe) != 0) { cleanup_pipes(); luaL_error(L, "pipe(stdin) failed"); return 0; }
        set_cloexec(in_pipe[0]);
        set_cloexec(in_pipe[1]);
#ifdef F_SETNOSIGPIPE
        fcntl(in_pipe[1], F_SETNOSIGPIPE, 1);
#endif
    }
    if (stdout_mode == 0) {
        if (pipe(out_pipe) != 0) { cleanup_pipes(); luaL_error(L, "pipe(stdout) failed"); return 0; }
        set_cloexec(out_pipe[0]);
        set_cloexec(out_pipe[1]);
    }
    if (stderr_mode == 0) {
        if (pipe(err_pipe) != 0) { cleanup_pipes(); luaL_error(L, "pipe(stderr) failed"); return 0; }
        set_cloexec(err_pipe[0]);
        set_cloexec(err_pipe[1]);
    }

    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(args.size() + 1);
    for (auto& a : args) argv_ptrs.push_back(const_cast<char*>(a.c_str()));
    argv_ptrs.push_back(nullptr);

    std::vector<char*> env_ptrs;
    if (has_env) {
        env_ptrs.reserve(envs.size() + 1);
        for (auto& e : envs) env_ptrs.push_back(const_cast<char*>(e.c_str()));
        env_ptrs.push_back(nullptr);
    }

    pid_t pid = fork();
    if (pid < 0) {
        int e = errno;
        cleanup_pipes();
        luaL_error(L, "fork() failed: %s", strerror(e));
        return 0;
    }

    if (pid == 0) {
        // Child process: wire stdio, chdir, env, exec.
        auto fail_child = [&](int err) {
            ssize_t ignored = write(exec_err_pipe[1], &err, sizeof(err));
            (void)ignored;
            _exit(127);
        };
        if (stdin_mode == 0) {
            dup2(in_pipe[0], STDIN_FILENO);
        } else if (stdin_mode == 2) {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) { dup2(dn, STDIN_FILENO); close(dn); }
        }
        if (stdout_mode == 0) {
            dup2(out_pipe[1], STDOUT_FILENO);
        } else if (stdout_mode == 2) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, STDOUT_FILENO); close(dn); }
        }
        if (stderr_mode == 0) {
            dup2(err_pipe[1], STDERR_FILENO);
        } else if (stderr_mode == 2) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        }
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) {
            fail_child(errno);
        }
        if (has_env) {
            extern char** environ;
            environ = env_ptrs.data();
        }
        execvp(argv_ptrs[0], argv_ptrs.data());
        fail_child(errno);
    }

    // Parent process
    close(exec_err_pipe[1]); exec_err_pipe[1] = -1;
    if (in_pipe[0] >= 0) { close(in_pipe[0]); in_pipe[0] = -1; }
    if (out_pipe[1] >= 0) { close(out_pipe[1]); out_pipe[1] = -1; }
    if (err_pipe[1] >= 0) { close(err_pipe[1]); err_pipe[1] = -1; }

    int child_errno = 0;
    ssize_t en;
    do {
        en = read(exec_err_pipe[0], &child_errno, sizeof(child_errno));
    } while (en < 0 && errno == EINTR);
    close(exec_err_pipe[0]); exec_err_pipe[0] = -1;

    if (en == sizeof(child_errno)) {
        cleanup_pipes();
        int st = 0;
        waitpid(pid, &st, 0);
        luaL_error(L, "Failed to spawn '%s': %s", args[0].c_str(), strerror(child_errno));
        return 0;
    }

    auto handle = std::make_unique<ChildHandle>();
    handle->pid = pid;
    handle->stdin_fd = in_pipe[1];
    handle->stdout_fd = out_pipe[0];
    handle->stderr_fd = err_pipe[0];
    ChildHandle* raw_child = handle.get();
    ctx->children.push_back(std::move(handle));
#endif

    ensure_child_stream_mets(L);

    lua_createtable(L, 0, 5);

    auto* wud = reinterpret_cast<ChildWriterUD*>(lua_newuserdata(L, sizeof(ChildWriterUD)));
    wud->child = raw_child;
    luaL_getmetatable(L, "ChildProcessWriter");
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "stdin");

    auto* rud_out = reinterpret_cast<ChildReaderUD*>(lua_newuserdata(L, sizeof(ChildReaderUD)));
    rud_out->child = raw_child;
    rud_out->is_stderr = false;
    luaL_getmetatable(L, "ChildProcessReader");
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "stdout");

    auto* rud_err = reinterpret_cast<ChildReaderUD*>(lua_newuserdata(L, sizeof(ChildReaderUD)));
    rud_err->child = raw_child;
    rud_err->is_stderr = true;
    luaL_getmetatable(L, "ChildProcessReader");
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "stderr");

    lua_pushlightuserdata(L, raw_child);
    lua_pushcclosure(L, l_child_status, "ChildProcess.status", 1);
    lua_setfield(L, -2, "status");

    lua_pushlightuserdata(L, raw_child);
    lua_pushcclosure(L, l_child_kill, "ChildProcess.kill", 1);
    lua_setfield(L, -2, "kill");

    return 1;
}

static int open_lune_process(lua_State* L) {
    auto* ctx = get_ctx(L);
    lua_newtable(L);

    // os, arch, endianness
    std::string os_json;
    host_call(LB_OP_PROC_OS_INFO, "", 0, os_json);
    std::string err;
    if (json_to_lua(L, os_json.data(), os_json.size(), err)) {
        lua_getfield(L, -1, "os"); lua_setfield(L, -3, "os");
        lua_getfield(L, -1, "arch"); lua_setfield(L, -3, "arch");
        lua_getfield(L, -1, "endianness"); lua_setfield(L, -3, "endianness");
        lua_pop(L, 1);
    }

    // cwd
    std::string cwd;
    host_call(LB_OP_PROC_CWD, "", 0, cwd);
    lua_pushlstring(L, cwd.data(), cwd.size());
    lua_setfield(L, -2, "cwd");

    // args
    lua_newtable(L);
    if (ctx) {
        for (size_t i = 0; i < ctx->script_args.size(); ++i) {
            lua_pushlstring(L, ctx->script_args[i].data(), ctx->script_args[i].size());
            lua_rawseti(L, -2, static_cast<int>(i + 1));
        }
    }
    lua_setfield(L, -2, "args");

    // env (populated snapshot + live __index/__newindex metatable so both `for k,v in process.env` and live reads/writes work!)
    lua_newtable(L);
    std::string env_packed;
    host_call(LB_OP_PROC_ENV_ALL, "", 0, env_packed);
    size_t off = 0;
    while (off + 4 <= env_packed.size()) {
        uint32_t klen = read_u32_le(env_packed, off); off += 4;
        if (off + klen + 4 > env_packed.size()) break;
        const char* kp = env_packed.data() + off; off += klen;
        uint32_t vlen = read_u32_le(env_packed, off); off += 4;
        if (off + vlen > env_packed.size()) break;
        const char* vp = env_packed.data() + off; off += vlen;
        lua_pushlstring(L, kp, klen);
        lua_pushlstring(L, vp, vlen);
        lua_rawset(L, -3);
    }
    lua_newtable(L);
    lua_pushcfunction(L, l_env_index, "env.__index");
    lua_setfield(L, -2, "__index");
    lua_pushcfunction(L, l_env_newindex, "env.__newindex");
    lua_setfield(L, -2, "__newindex");
    lua_setmetatable(L, -2);
    lua_setfield(L, -2, "env");

    lua_pushcfunction(L, l_process_exit, "process.exit");
    lua_setfield(L, -2, "exit");
    lua_pushcfunction(L, l_process_exec, "process.exec");
    lua_setfield(L, -2, "exec");
    lua_pushcfunction(L, l_process_create, "process.create");
    lua_setfield(L, -2, "create");
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/serde
// ---------------------------------------------------------------------------
static int l_serde_encode(lua_State* L) {
    const char* fmt = luaL_checkstring(L, 1);
    bool pretty = lua_toboolean(L, 3) != 0;
    std::string json, err;
    if (!lua_to_json(L, 2, json, 0, err)) {
        luaL_error(L, "serde.encode: %s", err.c_str());
    }
    if (strcmp(fmt, "json") == 0) {
        if (pretty) {
            std::string pretty_out;
            if (host_call_str(LB_OP_SERDE_JSON_PRETTY, json, pretty_out) == 0) {
                lua_pushlstring(L, pretty_out.data(), pretty_out.size());
                return 1;
            }
        }
        lua_pushlstring(L, json.data(), json.size());
        return 1;
    }
    if (strcmp(fmt, "toml") == 0) {
        std::string out;
        if (host_call_str(LB_OP_SERDE_JSON_TO_TOML, json, out) != 0) {
            luaL_error(L, "%s", out.c_str());
        }
        lua_pushlstring(L, out.data(), out.size());
        return 1;
    }
    if (strcmp(fmt, "yaml") == 0) {
        std::string out;
        if (host_call_str(LB_OP_SERDE_JSON_TO_YAML, json, out) != 0) {
            luaL_error(L, "%s", out.c_str());
        }
        lua_pushlstring(L, out.data(), out.size());
        return 1;
    }
    luaL_error(L, "Unsupported encode format: %s", fmt);
    return 0;
}

static int l_serde_decode(lua_State* L) {
    const char* fmt = luaL_checkstring(L, 1);
    size_t len = 0;
    const char* data = nullptr;
    if (lua_isbuffer(L, 2)) {
        data = static_cast<const char*>(lua_tobuffer(L, 2, &len));
    } else {
        data = luaL_checklstring(L, 2, &len);
    }
    if (strcmp(fmt, "json") == 0) {
        std::string err;
        if (!json_to_lua(L, data, len, err)) {
            luaL_error(L, "serde.decode(json): %s", err.c_str());
        }
        return 1;
    }
    if (strcmp(fmt, "toml") == 0) {
        std::string json_out;
        if (host_call(LB_OP_SERDE_TOML_TO_JSON, data, len, json_out) != 0) {
            luaL_error(L, "%s", json_out.c_str());
        }
        std::string err;
        if (!json_to_lua(L, json_out.data(), json_out.size(), err)) {
            luaL_error(L, "serde.decode(toml): %s", err.c_str());
        }
        return 1;
    }
    if (strcmp(fmt, "yaml") == 0) {
        std::string json_out;
        if (host_call(LB_OP_SERDE_YAML_TO_JSON, data, len, json_out) != 0) {
            luaL_error(L, "%s", json_out.c_str());
        }
        std::string err;
        if (!json_to_lua(L, json_out.data(), json_out.size(), err)) {
            luaL_error(L, "serde.decode(yaml): %s", err.c_str());
        }
        return 1;
    }
    luaL_error(L, "Unsupported decode format: %s", fmt);
    return 0;
}

#if !defined(_WIN32)
using zstd_compress_fn = size_t (*)(void*, size_t, const void*, size_t, int);
using zstd_bound_fn = size_t (*)(size_t);
using zstd_is_error_fn = unsigned (*)(size_t);

struct LibZstd {
    zstd_compress_fn compress = nullptr;
    zstd_bound_fn compress_bound = nullptr;
    zstd_is_error_fn is_error = nullptr;
};

static const LibZstd& get_libzstd() {
    static LibZstd api;
    static std::once_flag once;
    std::call_once(once, []() {
#if defined(__APPLE__)
        static const char* kCandidates[] = {
            "libzstd.1.dylib",
            "/opt/homebrew/lib/libzstd.1.dylib",
            "/opt/homebrew/opt/zstd/lib/libzstd.1.dylib",
            "/usr/local/lib/libzstd.1.dylib",
            "/usr/local/opt/zstd/lib/libzstd.1.dylib",
            "libzstd.dylib",
        };
#else
        static const char* kCandidates[] = {
            "libzstd.so.1",
            "libzstd.so",
        };
#endif
        for (const char* name : kCandidates) {
            void* handle = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
            if (!handle) continue;
            auto c = reinterpret_cast<zstd_compress_fn>(dlsym(handle, "ZSTD_compress"));
            auto b = reinterpret_cast<zstd_bound_fn>(dlsym(handle, "ZSTD_compressBound"));
            auto e = reinterpret_cast<zstd_is_error_fn>(dlsym(handle, "ZSTD_isError"));
            if (c && b && e) {
                api.compress = c;
                api.compress_bound = b;
                api.is_error = e;
                return;
            }
            dlclose(handle);
        }
    });
    return api;
}
#endif

static int l_serde_compress(lua_State* L) {
    size_t flen = 0, dlen = 0;
    const char* fmt = luaL_checklstring(L, 1, &flen);
    const char* data = lua_isbuffer(L, 2)
        ? static_cast<const char*>(lua_tobuffer(L, 2, &dlen))
        : luaL_checklstring(L, 2, &dlen);
    bool has_level = !lua_isnoneornil(L, 3);
    int32_t level = has_level ? luaL_checkinteger(L, 3) : -1;
#if !defined(_WIN32)
    if (flen == 4 && memcmp(fmt, "zstd", 4) == 0) {
        const LibZstd& z = get_libzstd();
        if (z.compress) {
            int zlevel = has_level ? level : 3;
            size_t cap = z.compress_bound(dlen);
            std::string out(cap, '\0');
            size_t written = z.compress(out.data(), cap, data, dlen, zlevel);
            if (z.is_error(written)) {
                luaL_error(L, "zstd compression failed");
                return 0;
            }
            out.resize(written);
            lua_pushlstring(L, out.data(), out.size());
            return 1;
        }
    }
#endif
    std::string req;
    req.reserve(8 + flen + dlen);
    append_u32_le(req, static_cast<uint32_t>(flen));
    req.append(fmt, flen);
    append_u32_le(req, static_cast<uint32_t>(level));
    req.append(data, dlen);
    std::string out;
    if (host_call_str(LB_OP_SERDE_COMPRESS, req, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_serde_decompress(lua_State* L) {
    size_t flen = 0, dlen = 0;
    const char* fmt = luaL_checklstring(L, 1, &flen);
    const char* data = lua_isbuffer(L, 2)
        ? static_cast<const char*>(lua_tobuffer(L, 2, &dlen))
        : luaL_checklstring(L, 2, &dlen);
    std::string req;
    req.reserve(4 + flen + dlen);
    append_u32_le(req, static_cast<uint32_t>(flen));
    req.append(fmt, flen);
    req.append(data, dlen);
    std::string out;
    if (host_call_str(LB_OP_SERDE_DECOMPRESS, req, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_serde_hash(lua_State* L) {
    size_t alen = 0, dlen = 0;
    const char* algo = luaL_checklstring(L, 1, &alen);
    const char* data = lua_isbuffer(L, 2)
        ? static_cast<const char*>(lua_tobuffer(L, 2, &dlen))
        : luaL_checklstring(L, 2, &dlen);
    std::string req;
    req.reserve(4 + alen + dlen);
    append_u32_le(req, static_cast<uint32_t>(alen));
    req.append(algo, alen);
    req.append(data, dlen);
    std::string out;
    if (host_call_str(LB_OP_SERDE_HASH, req, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_serde_hmac(lua_State* L) {
    size_t alen = 0, dlen = 0, klen = 0;
    const char* algo = luaL_checklstring(L, 1, &alen);
    const char* data = lua_isbuffer(L, 2)
        ? static_cast<const char*>(lua_tobuffer(L, 2, &dlen))
        : luaL_checklstring(L, 2, &dlen);
    const char* key = lua_isbuffer(L, 3)
        ? static_cast<const char*>(lua_tobuffer(L, 3, &klen))
        : luaL_checklstring(L, 3, &klen);
    std::string req;
    req.reserve(8 + alen + klen + dlen);
    append_u32_le(req, static_cast<uint32_t>(alen));
    req.append(algo, alen);
    append_u32_le(req, static_cast<uint32_t>(klen));
    req.append(key, klen);
    req.append(data, dlen);
    std::string out;
    if (host_call_str(LB_OP_SERDE_HMAC, req, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int open_lune_serde(lua_State* L) {
    static const luaL_Reg funcs[] = {
        {"encode", l_serde_encode},
        {"decode", l_serde_decode},
        {"compress", l_serde_compress},
        {"decompress", l_serde_decompress},
        {"hash", l_serde_hash},
        {"hmac", l_serde_hmac},
        {nullptr, nullptr},
    };
    lua_newtable(L);
    luaL_register(L, nullptr, funcs);
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/luau
// ---------------------------------------------------------------------------
static int l_luau_compile(lua_State* L) {
    size_t len = 0;
    const char* src = luaL_checklstring(L, 1, &len);
    int opt = 1, dbg = 1, cov = 0, type_info = 0;
    if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "optimizationLevel");
        if (lua_isnumber(L, -1)) opt = lua_tointeger(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "debugLevel");
        if (lua_isnumber(L, -1)) dbg = lua_tointeger(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "coverageLevel");
        if (lua_isnumber(L, -1)) cov = lua_tointeger(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "typeInfoLevel");
        if (lua_isnumber(L, -1)) type_info = lua_tointeger(L, -1);
        lua_pop(L, 1);
    }
    auto* ctx = get_ctx(L);
    std::string bc = compile_with_cache(ctx, src, len, opt, dbg, cov, type_info);
    if (!bc.empty() && static_cast<uint8_t>(bc[0]) == 0) {
        luaL_error(L, "%s", bc.c_str() + 1);
    }
    lua_pushlstring(L, bc.data(), bc.size());
    return 1;
}

static int l_luau_load(lua_State* L) {
    size_t len = 0;
    const char* input = luaL_checklstring(L, 1, &len);
    std::string debug_name = "luau.load";
    bool inject_globals = true;
    auto* ctx = get_ctx(L);
    bool codegen = ctx ? ctx->jit_enabled : true;
    bool has_env = false;

    if (lua_isstring(L, 2)) {
        debug_name = lua_tostring(L, 2);
    } else if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "debugName");
        if (lua_isstring(L, -1)) debug_name = lua_tostring(L, -1);
        lua_pop(L, 1);

        lua_getfield(L, 2, "injectGlobals");
        if (lua_isboolean(L, -1)) inject_globals = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);

        lua_getfield(L, 2, "codegenEnabled");
        if (lua_isboolean(L, -1)) codegen = lua_toboolean(L, -1) != 0;
        lua_pop(L, 1);

        lua_getfield(L, 2, "environment");
        has_env = lua_istable(L, -1);
        lua_pop(L, 1);
    }

    // Detect whether input is already compiled Luau bytecode (version byte 3..31, non-whitespace control byte)
    std::string bc;
    uint8_t b0 = len >= 2 ? static_cast<uint8_t>(input[0]) : 0;
    bool looks_like_bc = (len >= 2 && b0 >= 3 && b0 <= 31 && b0 != '\t' && b0 != '\n' && b0 != '\r');
    if (looks_like_bc) {
        bc.assign(input, len);
    } else {
        bc = compile_with_cache(ctx, input, len, 2, 1, 0);
        if (!bc.empty() && static_cast<uint8_t>(bc[0]) == 0) {
            luaL_error(L, "%s", bc.c_str() + 1);
        }
    }

    std::string chunk = "=" + debug_name;
    int status = luau_load(L, chunk.c_str(), bc.data(), bc.size(), 0);
    if (status != 0) {
        // Fallback: if heuristic guessed bytecode wrongly on source text, recompile as source
        if (looks_like_bc) {
            lua_pop(L, 1);
            bc = compile_with_cache(ctx, input, len, 2, 1, 0);
            if (!bc.empty() && static_cast<uint8_t>(bc[0]) == 0) {
                luaL_error(L, "%s", bc.c_str() + 1);
            }
            status = luau_load(L, chunk.c_str(), bc.data(), bc.size(), 0);
        }
        if (status != 0) {
            lua_error(L);
        }
    }

    if (has_env) {
        if (!inject_globals) {
            // Preserve the caller's environment table directly (keeping any metatable & live mutations)
            lua_getfield(L, 2, "environment");
            lua_setfenv(L, -2);
        } else {
            // Create sandboxed environment table backed by global fallback if injectGlobals is true
            lua_newtable(L);
            lua_getfield(L, 2, "environment");
            lua_pushnil(L);
            while (lua_next(L, -2) != 0) {
                lua_pushvalue(L, -2);
                lua_insert(L, -2);
                lua_rawset(L, -5);
            }
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushvalue(L, LUA_GLOBALSINDEX);
            lua_setfield(L, -2, "__index");
            lua_setmetatable(L, -2);
            lua_setfenv(L, -2);
        }
    }

    if (codegen && luau_codegen_supported()) {
        luau_codegen_compile(L, -1);
    }
    return 1;
}

static int l_collectgarbage(lua_State* L) {
    const char* opt = luaL_optstring(L, 1, "collect");
    if (strcmp(opt, "count") == 0) {
        int kb = lua_gc(L, LUA_GCCOUNT, 0);
        int b = lua_gc(L, LUA_GCCOUNTB, 0);
        lua_pushnumber(L, static_cast<double>(kb) + static_cast<double>(b) / 1024.0);
        return 1;
    } else if (strcmp(opt, "collect") == 0) {
        lua_gc(L, LUA_GCCOLLECT, 0);
        lua_pushnumber(L, 0);
        return 1;
    } else if (strcmp(opt, "step") == 0) {
        int step = luaL_optinteger(L, 2, 0);
        int res = lua_gc(L, LUA_GCSTEP, step);
        lua_pushboolean(L, res);
        return 1;
    } else if (strcmp(opt, "stop") == 0) {
        lua_gc(L, LUA_GCSTOP, 0);
        lua_pushnumber(L, 0);
        return 1;
    } else if (strcmp(opt, "restart") == 0) {
        lua_gc(L, LUA_GCRESTART, 0);
        lua_pushnumber(L, 0);
        return 1;
    }
    luaL_argerror(L, 1, "invalid collectgarbage option");
    return 0;
}

static int l_loadstring(lua_State* L) {
    size_t len = 0;
    const char* src = luaL_checklstring(L, 1, &len);
    const char* chunk_arg = luaL_optstring(L, 2, "loadstring");
    std::string chunk = chunk_arg;
    if (chunk.empty() || (chunk[0] != '@' && chunk[0] != '=')) {
        chunk = "=" + chunk;
    }
    auto* ctx = get_ctx(L);
    std::string bc = compile_with_cache(ctx, src, len, 2, 1, 0);
    if (!bc.empty() && static_cast<uint8_t>(bc[0]) == 0) {
        lua_pushnil(L);
        lua_pushlstring(L, bc.data() + 1, bc.size() - 1);
        return 2;
    }
    int status = luau_load(L, chunk.c_str(), bc.data(), bc.size(), 0);
    if (status != 0) {
        lua_pushnil(L);
        lua_insert(L, -2);
        return 2;
    }
    lua_pushvalue(L, LUA_GLOBALSINDEX);
    lua_setfenv(L, -2);
    if (ctx && ctx->jit_enabled && luau_codegen_supported()) {
        luau_codegen_compile(L, -1);
    }
    return 1;
}

static int open_lune_luau(lua_State* L) {
    static const luaL_Reg funcs[] = {
        {"compile", l_luau_compile},
        {"load", l_luau_load},
        {nullptr, nullptr},
    };
    lua_newtable(L);
    luaL_register(L, nullptr, funcs);
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/stdio
// ---------------------------------------------------------------------------
static std::string lua_format_value(lua_State* L, int idx) {
    size_t len = 0;
    const char* s = luaL_tolstring(L, idx, &len);
    std::string res(s, len);
    lua_pop(L, 1);
    return res;
}

static int l_stdio_write(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    std::string ignored;
    host_call(LB_OP_STDIO_WRITE, s, len, ignored);
    return 0;
}

static int l_stdio_ewrite(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    std::string ignored;
    host_call(LB_OP_STDIO_EWRITE, s, len, ignored);
    return 0;
}

static int l_stdio_format(lua_State* L) {
    int n = lua_gettop(L);
    std::string out;
    for (int i = 1; i <= n; ++i) {
        if (i > 1) out.push_back(' ');
        out.append(lua_format_value(L, i));
    }
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_stdio_color(lua_State* L) {
    const char* c = luaL_checkstring(L, 1);
    if (strcmp(c, "reset") == 0) lua_pushstring(L, "\x1b[0m");
    else if (strcmp(c, "black") == 0) lua_pushstring(L, "\x1b[30m");
    else if (strcmp(c, "red") == 0) lua_pushstring(L, "\x1b[31m");
    else if (strcmp(c, "green") == 0) lua_pushstring(L, "\x1b[32m");
    else if (strcmp(c, "yellow") == 0) lua_pushstring(L, "\x1b[33m");
    else if (strcmp(c, "blue") == 0) lua_pushstring(L, "\x1b[34m");
    else if (strcmp(c, "purple") == 0) lua_pushstring(L, "\x1b[35m");
    else if (strcmp(c, "cyan") == 0) lua_pushstring(L, "\x1b[36m");
    else if (strcmp(c, "white") == 0) lua_pushstring(L, "\x1b[37m");
    else lua_pushstring(L, "");
    return 1;
}

static int l_stdio_style(lua_State* L) {
    const char* s = luaL_checkstring(L, 1);
    if (strcmp(s, "reset") == 0) lua_pushstring(L, "\x1b[0m");
    else if (strcmp(s, "bold") == 0) lua_pushstring(L, "\x1b[1m");
    else if (strcmp(s, "dim") == 0) lua_pushstring(L, "\x1b[2m");
    else lua_pushstring(L, "");
    return 1;
}

static int l_stdio_prompt(lua_State* L) {
    const char* kind = luaL_optstring(L, 1, "text");
    const char* msg = luaL_optstring(L, 2, "");
    std::string ans;
    host_call(LB_OP_STDIO_PROMPT, msg, strlen(msg), ans);
    if (strcmp(kind, "confirm") == 0) {
        bool yes = (!ans.empty() && (ans[0] == 'y' || ans[0] == 'Y'));
        lua_pushboolean(L, yes);
        return 1;
    }
    lua_pushlstring(L, ans.data(), ans.size());
    return 1;
}

static int open_lune_stdio(lua_State* L) {
    static const luaL_Reg funcs[] = {
        {"write", l_stdio_write},
        {"ewrite", l_stdio_ewrite},
        {"format", l_stdio_format},
        {"color", l_stdio_color},
        {"style", l_stdio_style},
        {"prompt", l_stdio_prompt},
        {nullptr, nullptr},
    };
    lua_newtable(L);
    luaL_register(L, nullptr, funcs);
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/datetime
// ---------------------------------------------------------------------------
static const char* kDateTimeMT = "lune.DateTime";

static double dt_get_unix(lua_State* L, int idx) {
    lua_getfield(L, idx, "unixTimestampMillis");
    if (lua_isnumber(L, -1)) {
        double ms = lua_tonumber(L, -1);
        lua_pop(L, 1);
        return ms / 1000.0;
    }
    lua_pop(L, 1);
    lua_getfield(L, idx, "unixTimestamp");
    double v = lua_tonumber(L, -1);
    lua_pop(L, 1);
    return v;
}

static std::string double_to_sec_str(double sec) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.3f", sec);
    return std::string(buf);
}

static int l_dt_toIsoDate(lua_State* L) {
    std::string s = double_to_sec_str(dt_get_unix(L, 1));
    std::string out;
    if (host_call_str(LB_OP_DT_TO_ISO, s, out) != 0) luaL_error(L, "%s", out.c_str());
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_dt_format(lua_State* L, bool is_local) {
    std::string u = double_to_sec_str(dt_get_unix(L, 1));
    size_t flen = 0;
    const char* fmt = luaL_optlstring(L, 2, "%Y-%m-%d %H:%M:%S", &flen);
    std::string req;
    append_u32_le(req, static_cast<uint32_t>(u.size()));
    req.append(u);
    req.push_back(is_local ? 1 : 0);
    req.append(fmt, flen);
    std::string out;
    if (host_call_str(LB_OP_DT_FORMAT, req, out) != 0) luaL_error(L, "%s", out.c_str());
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_dt_formatUniversal(lua_State* L) { return l_dt_format(L, false); }
static int l_dt_formatLocal(lua_State* L) { return l_dt_format(L, true); }

static int l_dt_toParts(lua_State* L, bool is_local) {
    std::string u = double_to_sec_str(dt_get_unix(L, 1));
    std::string req;
    append_u32_le(req, static_cast<uint32_t>(u.size()));
    req.append(u);
    req.push_back(is_local ? 1 : 0);
    std::string out;
    if (host_call_str(LB_OP_DT_TO_PARTS, req, out) != 0) luaL_error(L, "%s", out.c_str());
    std::string err;
    if (!json_to_lua(L, out.data(), out.size(), err)) luaL_error(L, "%s", err.c_str());
    return 1;
}

static int l_dt_toUniversal(lua_State* L) { return l_dt_toParts(L, false); }
static int l_dt_toLocal(lua_State* L) { return l_dt_toParts(L, true); }
static int l_dt_eq(lua_State* L) { lua_pushboolean(L, dt_get_unix(L, 1) == dt_get_unix(L, 2)); return 1; }
static int l_dt_lt(lua_State* L) { lua_pushboolean(L, dt_get_unix(L, 1) < dt_get_unix(L, 2)); return 1; }
static int l_dt_le(lua_State* L) { lua_pushboolean(L, dt_get_unix(L, 1) <= dt_get_unix(L, 2)); return 1; }

static void push_datetime_obj(lua_State* L, double unix_sec) {
    lua_newtable(L);
    lua_pushnumber(L, std::floor(unix_sec));
    lua_setfield(L, -2, "unixTimestamp");
    lua_pushnumber(L, std::floor(unix_sec * 1000.0 + 0.5));
    lua_setfield(L, -2, "unixTimestampMillis");
    if (luaL_newmetatable(L, kDateTimeMT)) {
        lua_pushstring(L, "DateTime");
        lua_setfield(L, -2, "__type");
        lua_newtable(L);
        lua_pushcfunction(L, l_dt_toIsoDate, "toIsoDate"); lua_setfield(L, -2, "toIsoDate");
        lua_pushcfunction(L, l_dt_formatUniversal, "formatUniversalTime"); lua_setfield(L, -2, "formatUniversalTime");
        lua_pushcfunction(L, l_dt_formatLocal, "formatLocalTime"); lua_setfield(L, -2, "formatLocalTime");
        lua_pushcfunction(L, l_dt_toUniversal, "toUniversalTime"); lua_setfield(L, -2, "toUniversalTime");
        lua_pushcfunction(L, l_dt_toLocal, "toLocalTime"); lua_setfield(L, -2, "toLocalTime");
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, l_dt_toIsoDate, "__tostring"); lua_setfield(L, -2, "__tostring");
        lua_pushcfunction(L, l_dt_eq, "__eq"); lua_setfield(L, -2, "__eq");
        lua_pushcfunction(L, l_dt_lt, "__lt"); lua_setfield(L, -2, "__lt");
        lua_pushcfunction(L, l_dt_le, "__le"); lua_setfield(L, -2, "__le");
    }
    lua_setmetatable(L, -2);
}

static int l_dt_now(lua_State* L) {
    std::string out;
    host_call(LB_OP_DT_NOW, "", 0, out);
    push_datetime_obj(L, strtod(out.c_str(), nullptr));
    return 1;
}

static int l_dt_fromUnixTimestamp(lua_State* L) {
    double v = luaL_checknumber(L, 1);
    push_datetime_obj(L, v);
    return 1;
}

static int l_dt_fromIsoDate(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    std::string out;
    if (host_call(LB_OP_DT_FROM_ISO, s, len, out) != 0) luaL_error(L, "%s", out.c_str());
    push_datetime_obj(L, strtod(out.c_str(), nullptr));
    return 1;
}

static int l_dt_fromParts(lua_State* L, bool is_local) {
    luaL_checktype(L, 1, LUA_TTABLE);
    std::string json, err;
    if (!lua_to_json(L, 1, json, 0, err)) luaL_error(L, "%s", err.c_str());
    if (!json.empty() && json.back() == '}') {
        json.pop_back();
        if (json.size() > 1) json.push_back(',');
        json.append("\"is_local\":");
        json.append(is_local ? "true}" : "false}");
    }
    std::string out;
    if (host_call_str(LB_OP_DT_FROM_PARTS, json, out) != 0) luaL_error(L, "%s", out.c_str());
    push_datetime_obj(L, strtod(out.c_str(), nullptr));
    return 1;
}

static int l_dt_fromUniversalTime(lua_State* L) { return l_dt_fromParts(L, false); }
static int l_dt_fromLocalTime(lua_State* L) { return l_dt_fromParts(L, true); }

static int open_lune_datetime(lua_State* L) {
    static const luaL_Reg funcs[] = {
        {"now", l_dt_now},
        {"fromUnixTimestamp", l_dt_fromUnixTimestamp},
        {"fromIsoDate", l_dt_fromIsoDate},
        {"fromUniversalTime", l_dt_fromUniversalTime},
        {"fromLocalTime", l_dt_fromLocalTime},
        {nullptr, nullptr},
    };
    lua_newtable(L);
    luaL_register(L, nullptr, funcs);
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/regex
// ---------------------------------------------------------------------------
static const char* kRegexMT = "lune.Regex";

static std::string rx_get_pattern(lua_State* L, int idx) {
    lua_getfield(L, idx, "_pattern");
    size_t len = 0;
    const char* s = lua_tolstring(L, -1, &len);
    std::string res(s ? s : "", len);
    lua_pop(L, 1);
    return res;
}

static int l_rx_isMatch(lua_State* L) {
    std::string pat = rx_get_pattern(L, 1);
    size_t tlen = 0;
    const char* txt = luaL_checklstring(L, 2, &tlen);
    std::string req;
    append_u32_le(req, static_cast<uint32_t>(pat.size()));
    req.append(pat);
    req.append(txt, tlen);
    std::string out;
    if (host_call_str(LB_OP_REGEX_IS_MATCH, req, out) != 0) luaL_error(L, "%s", out.c_str());
    lua_pushboolean(L, !out.empty() && out[0] == '1');
    return 1;
}

static int l_rx_find(lua_State* L) {
    std::string pat = rx_get_pattern(L, 1);
    size_t tlen = 0;
    const char* txt = luaL_checklstring(L, 2, &tlen);
    std::string req;
    append_u32_le(req, static_cast<uint32_t>(pat.size()));
    req.append(pat);
    req.append(txt, tlen);
    std::string out;
    if (host_call_str(LB_OP_REGEX_FIND, req, out) != 0) luaL_error(L, "%s", out.c_str());
    if (out.empty()) { lua_pushnil(L); return 1; }
    std::string err;
    if (!json_to_lua(L, out.data(), out.size(), err)) luaL_error(L, "%s", err.c_str());
    return 1;
}

static int l_rx_captures_get(lua_State* L) {
    int i = luaL_checkinteger(L, 2);
    lua_getfield(L, 1, "_list");
    lua_rawgeti(L, -1, i + 1);
    return 1;
}

static int l_rx_captures(lua_State* L) {
    std::string pat = rx_get_pattern(L, 1);
    size_t tlen = 0;
    const char* txt = luaL_checklstring(L, 2, &tlen);
    std::string req;
    append_u32_le(req, static_cast<uint32_t>(pat.size()));
    req.append(pat);
    req.append(txt, tlen);
    std::string out;
    if (host_call_str(LB_OP_REGEX_CAPTURES, req, out) != 0) luaL_error(L, "%s", out.c_str());
    if (out.empty()) { lua_pushnil(L); return 1; }
    lua_newtable(L);
    std::string err;
    if (!json_to_lua(L, out.data(), out.size(), err)) luaL_error(L, "%s", err.c_str());
    lua_setfield(L, -2, "_list");
    lua_pushcfunction(L, l_rx_captures_get, "captures.get");
    lua_setfield(L, -2, "get");
    return 1;
}

static int l_rx_replace_impl(lua_State* L, bool all) {
    std::string pat = rx_get_pattern(L, 1);
    size_t tlen = 0, rlen = 0;
    const char* txt = luaL_checklstring(L, 2, &tlen);
    const char* repl = luaL_checklstring(L, 3, &rlen);
    std::string req;
    append_u32_le(req, static_cast<uint32_t>(pat.size()));
    req.append(pat);
    append_u32_le(req, static_cast<uint32_t>(rlen));
    req.append(repl, rlen);
    req.push_back(all ? 1 : 0);
    req.append(txt, tlen);
    std::string out;
    if (host_call_str(LB_OP_REGEX_REPLACE, req, out) != 0) luaL_error(L, "%s", out.c_str());
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_rx_replace(lua_State* L) { return l_rx_replace_impl(L, false); }
static int l_rx_replaceAll(lua_State* L) { return l_rx_replace_impl(L, true); }

static int l_rx_new(lua_State* L) {
    size_t plen = 0;
    const char* pat = luaL_checklstring(L, 1, &plen);
    std::string out;
    if (host_call(LB_OP_REGEX_VALIDATE, pat, plen, out) != 0) {
        luaL_error(L, "%s", out.c_str());
    }
    lua_newtable(L);
    lua_pushlstring(L, pat, plen);
    lua_setfield(L, -2, "_pattern");
    if (luaL_newmetatable(L, kRegexMT)) {
        lua_pushstring(L, "Regex");
        lua_setfield(L, -2, "__type");
        lua_newtable(L);
        lua_pushcfunction(L, l_rx_isMatch, "isMatch"); lua_setfield(L, -2, "isMatch");
        lua_pushcfunction(L, l_rx_find, "find"); lua_setfield(L, -2, "find");
        lua_pushcfunction(L, l_rx_captures, "captures"); lua_setfield(L, -2, "captures");
        lua_pushcfunction(L, l_rx_replace, "replace"); lua_setfield(L, -2, "replace");
        lua_pushcfunction(L, l_rx_replaceAll, "replaceAll"); lua_setfield(L, -2, "replaceAll");
        lua_setfield(L, -2, "__index");
    }
    lua_setmetatable(L, -2);
    return 1;
}

static int open_lune_regex(lua_State* L) {
    lua_newtable(L);
    lua_pushcfunction(L, l_rx_new, "regex.new");
    lua_setfield(L, -2, "new");
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/net
// ---------------------------------------------------------------------------
static int l_net_jsonEncode(lua_State* L) {
    bool pretty = lua_toboolean(L, 2) != 0;
    std::string json, err;
    if (!lua_to_json(L, 1, json, 0, err)) luaL_error(L, "%s", err.c_str());
    if (pretty) {
        std::string out;
        if (host_call_str(LB_OP_SERDE_JSON_PRETTY, json, out) == 0) {
            lua_pushlstring(L, out.data(), out.size());
            return 1;
        }
    }
    lua_pushlstring(L, json.data(), json.size());
    return 1;
}

static int l_net_jsonDecode(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    std::string err;
    if (!json_to_lua(L, s, len, err)) luaL_error(L, "%s", err.c_str());
    return 1;
}

static int l_net_urlEncode(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    bool bin = lua_toboolean(L, 2) != 0;
    std::string req;
    req.push_back(bin ? 1 : 0);
    req.append(s, len);
    std::string out;
    host_call_str(LB_OP_NET_URL_ENCODE, req, out);
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static int l_net_urlDecode(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    bool bin = lua_toboolean(L, 2) != 0;
    std::string req;
    req.push_back(bin ? 1 : 0);
    req.append(s, len);
    std::string out;
    if (host_call_str(LB_OP_NET_URL_DECODE, req, out) != 0) luaL_error(L, "%s", out.c_str());
    lua_pushlstring(L, out.data(), out.size());
    return 1;
}

static inline void append_u16_le(std::string& s, uint16_t v) {
    char b[2];
    b[0] = static_cast<char>(v & 0xFFu);
    b[1] = static_cast<char>((v >> 8) & 0xFFu);
    s.append(b, 2);
}

static bool lb_set_nonblocking(lb_sock_t fd) {
#if defined(_WIN32)
    u_long mode = 1;
    return ioctlsocket(fd, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

static void lb_set_cloexec(lb_sock_t fd) {
#if defined(_WIN32)
    SetHandleInformation(reinterpret_cast<HANDLE>(fd), HANDLE_FLAG_INHERIT, 0);
#else
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
#endif
}

static void lb_set_nosigpipe(lb_sock_t fd) {
#if !defined(_WIN32) && defined(SO_NOSIGPIPE)
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void)fd;
#endif
}

static lb_ssize_t lb_sock_send(lb_sock_t fd, const char* data, size_t len) {
#if defined(_WIN32)
    int chunk = static_cast<int>(std::min<size_t>(len, 1u << 24));
    return static_cast<lb_ssize_t>(send(fd, data, chunk, 0));
#elif defined(MSG_NOSIGNAL)
    return send(fd, data, len, MSG_NOSIGNAL);
#else
    return send(fd, data, len, 0);
#endif
}

static lb_ssize_t lb_sock_recv(lb_sock_t fd, char* buf, size_t len) {
#if defined(_WIN32)
    int chunk = static_cast<int>(std::min<size_t>(len, 1u << 24));
    return static_cast<lb_ssize_t>(recv(fd, buf, chunk, 0));
#else
    return recv(fd, buf, len, 0);
#endif
}

static bool lb_sock_flush(lb_sock_t fd, std::string& tx_buf) {
    while (lb_sock_valid(fd) && !tx_buf.empty()) {
        lb_ssize_t n = lb_sock_send(fd, tx_buf.data(), tx_buf.size());
        if (n > 0) {
            tx_buf.erase(0, static_cast<size_t>(n));
        } else if (n < 0) {
            int e = lb_sock_last_error();
            if (lb_sock_err_interrupted(e)) continue;
            if (lb_sock_err_would_block(e)) return true;
            return false;
        } else {
            return false;
        }
    }
    return true;
}

static void lb_random_bytes(uint8_t* dst, size_t n) {
    static thread_local std::mt19937 rng{ std::random_device{}() };
    for (size_t i = 0; i < n; ++i) {
        dst[i] = static_cast<uint8_t>(rng() & 0xFFu);
    }
}

static std::string lb_base64_encode(const uint8_t* src, size_t len) {
    static const char* kTbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(src[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(src[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(src[i + 2]);
        out.push_back(kTbl[(v >> 18) & 0x3Fu]);
        out.push_back(kTbl[(v >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kTbl[(v >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2 < len) ? kTbl[v & 0x3Fu] : '=');
    }
    return out;
}

static bool lb_ascii_eq_ci(const std::string& a, const char* b) {
    size_t blen = strlen(b);
    if (a.size() != blen) return false;
    for (size_t i = 0; i < blen; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
    }
    return true;
}

static bool lb_starts_with_ci(const std::string& s, const char* prefix) {
    size_t plen = strlen(prefix);
    if (s.size() < plen) return false;
    for (size_t i = 0; i < plen; ++i) {
        unsigned char ca = static_cast<unsigned char>(s[i]);
        unsigned char cb = static_cast<unsigned char>(prefix[i]);
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
    }
    return true;
}

static bool lb_parse_url_basic(
    const std::string& url,
    const char* scheme,
    std::string& out_host,
    uint16_t& out_port,
    uint16_t default_port,
    std::string& out_host_hdr,
    std::string& out_target
) {
    if (!lb_starts_with_ci(url, scheme)) return false;
    size_t off = strlen(scheme);
    size_t auth_end = url.find_first_of("/?#", off);
    if (auth_end == std::string::npos) auth_end = url.size();
    if (auth_end == off) return false;
    std::string auth = url.substr(off, auth_end - off);
    out_host_hdr = auth;

    size_t frag = url.find('#', auth_end);
    if (frag == std::string::npos) frag = url.size();
    if (auth_end >= frag) {
        out_target = "/";
    } else if (url[auth_end] == '?') {
        out_target = "/" + url.substr(auth_end, frag - auth_end);
    } else {
        out_target = url.substr(auth_end, frag - auth_end);
    }

    out_port = default_port;
    if (auth[0] == '[') {
        size_t close_b = auth.find(']');
        if (close_b == std::string::npos || close_b <= 1) return false;
        out_host = auth.substr(1, close_b - 1);
        if (close_b + 1 < auth.size()) {
            if (auth[close_b + 1] != ':') return false;
            int p = atoi(auth.substr(close_b + 2).c_str());
            if (p <= 0 || p > 65535) return false;
            out_port = static_cast<uint16_t>(p);
        }
    } else {
        size_t colon = auth.rfind(':');
        if (colon != std::string::npos) {
            out_host = auth.substr(0, colon);
            int p = atoi(auth.substr(colon + 1).c_str());
            if (p <= 0 || p > 65535) return false;
            out_port = static_cast<uint16_t>(p);
        } else {
            out_host = auth;
        }
    }
    return !out_host.empty();
}

static bool lb_has_proxy_env() {
    const char* keys[] = { "HTTP_PROXY", "http_proxy", "ALL_PROXY", "all_proxy", nullptr };
    for (int i = 0; keys[i]; ++i) {
        const char* v = getenv(keys[i]);
        if (v && v[0] != '\0') return true;
    }
    return false;
}

static bool lb_is_loopback_host(const std::string& host) {
    return host == "127.0.0.1" || host == "::1" || lb_ascii_eq_ci(host, "localhost");
}

static HttpServer* find_server(RuntimeCtx* ctx, uint64_t id) {
    for (auto& s : ctx->servers) {
        if (s->id == id) return s.get();
    }
    return nullptr;
}

static HttpConn* find_http_conn(RuntimeCtx* ctx, uint64_t id) {
    for (auto& c : ctx->http_conns) {
        if (c->id == id) return c.get();
    }
    return nullptr;
}

static WsConn* find_ws_conn(RuntimeCtx* ctx, uint64_t id) {
    for (auto& w : ctx->ws_conns) {
        if (w->id == id) return w.get();
    }
    return nullptr;
}

static void ws_wake_all_nil(RuntimeCtx* ctx, WsConn* ws) {
    while (!ws->waiters.empty()) {
        ScheduledTask t = ws->waiters.front();
        ws->waiters.pop_front();
        lua_pushnil(t.co);
        t.nargs = 1;
        ctx->deferred.push_back(t);
    }
}

static void ws_deliver_message(RuntimeCtx* ctx, WsConn* ws, const std::string& msg) {
    if (!ws->waiters.empty()) {
        ScheduledTask t = ws->waiters.front();
        ws->waiters.pop_front();
        lua_pushlstring(t.co, msg.data(), msg.size());
        t.nargs = 1;
        ctx->deferred.push_back(t);
    } else {
        ws->inbox.push_back(msg);
    }
}

static void ws_queue_frame(WsConn* ws, uint8_t opcode, const char* data, size_t len) {
    if (!lb_sock_valid(ws->fd)) return;
    std::string req;
    req.reserve(6 + len);
    req.push_back(static_cast<char>(opcode));
    req.push_back(ws->is_client ? 1 : 0);
    uint8_t mask[4] = {0, 0, 0, 0};
    if (ws->is_client) lb_random_bytes(mask, 4);
    req.append(reinterpret_cast<const char*>(mask), 4);
    if (len > 0) req.append(data, len);
    std::string frame;
    if (host_call_str(LB_OP_NET_WS_ENCODE, req, frame) == 0) {
        ws->tx_buf.append(frame);
        if (ws->tcp_connected) {
            if (!lb_sock_flush(ws->fd, ws->tx_buf)) {
                lb_sock_close(ws->fd);
                ws->fd = kLbInvalidSock;
                ws->closed = true;
            }
        }
    }
}

static void ws_mark_closed(RuntimeCtx* ctx, WsConn* ws) {
    ws->closed = true;
    if (lb_sock_valid(ws->fd) && ws->tx_buf.empty()) {
        lb_sock_close(ws->fd);
        ws->fd = kLbInvalidSock;
    }
    ws_wake_all_nil(ctx, ws);
}

static void ws_pump_rx(RuntimeCtx* ctx, WsConn* ws) {
    while (!ws->closed && !ws->rx_buf.empty()) {
        std::string out;
        if (host_call_str(LB_OP_NET_WS_DECODE, ws->rx_buf, out) != 0) {
            ws_mark_closed(ctx, ws);
            return;
        }
        if (out.empty() || static_cast<uint8_t>(out[0]) == 0) {
            return;
        }
        if (out.size() < 12) {
            ws_mark_closed(ctx, ws);
            return;
        }
        uint32_t consumed = read_u32_le(out, 1);
        uint8_t fin = static_cast<uint8_t>(out[5]);
        uint8_t opcode = static_cast<uint8_t>(out[6]);
        uint32_t plen = read_u32_le(out, 8);
        if (12 + plen > out.size() || consumed > ws->rx_buf.size()) {
            ws_mark_closed(ctx, ws);
            return;
        }
        const char* pdata = out.data() + 12;
        std::string payload(pdata, plen);
        ws->rx_buf.erase(0, consumed);

        if (opcode == 0x8) {
            if (payload.size() >= 2) {
                ws->has_close_code = true;
                ws->close_code = (static_cast<uint8_t>(payload[0]) << 8)
                    | static_cast<uint8_t>(payload[1]);
            }
            if (!ws->close_sent) {
                ws->close_sent = true;
                ws_queue_frame(ws, 0x8, payload.data(), payload.size());
            }
            ws_mark_closed(ctx, ws);
            return;
        } else if (opcode == 0x9) {
            ws_queue_frame(ws, 0xA, payload.data(), payload.size());
        } else if (opcode == 0xA) {
            // Pong: ignore
        } else if (opcode == 0x1 || opcode == 0x2) {
            if (fin) {
                if (!ws->frag_buf.empty()) {
                    ws->frag_buf.append(payload);
                    ws_deliver_message(ctx, ws, ws->frag_buf);
                    ws->frag_buf.clear();
                } else {
                    ws_deliver_message(ctx, ws, payload);
                }
            } else {
                ws->frag_buf = std::move(payload);
            }
        } else if (opcode == 0x0) {
            ws->frag_buf.append(payload);
            if (fin) {
                ws_deliver_message(ctx, ws, ws->frag_buf);
                ws->frag_buf.clear();
            }
        }
    }
}

static int l_ws_send(lua_State* L) {
    auto* ctx = get_ctx(L);
    uint64_t ws_id = static_cast<uint64_t>(lua_tonumber(L, lua_upvalueindex(1)));
    WsConn* ws = ctx ? find_ws_conn(ctx, ws_id) : nullptr;
    if (!ws || ws->closed || !lb_sock_valid(ws->fd)) {
        luaL_error(L, "WebSocket is closed");
    }
    ctx->had_side_effect = true;
    size_t len = 0;
    const char* data = luaL_checklstring(L, 1, &len);
    bool as_binary = lua_toboolean(L, 2) != 0;
    ws_queue_frame(ws, as_binary ? 0x2 : 0x1, data, len);
    return 0;
}

static int l_ws_next(lua_State* L) {
    auto* ctx = get_ctx(L);
    uint64_t ws_id = static_cast<uint64_t>(lua_tonumber(L, lua_upvalueindex(1)));
    WsConn* ws = ctx ? find_ws_conn(ctx, ws_id) : nullptr;
    if (!ws) {
        lua_pushnil(L);
        return 1;
    }
    if (!ws->inbox.empty()) {
        std::string msg = std::move(ws->inbox.front());
        ws->inbox.pop_front();
        lua_pushlstring(L, msg.data(), msg.size());
        return 1;
    }
    if (ws->closed) {
        lua_pushnil(L);
        return 1;
    }
    if (L == ctx->main_L) {
        luaL_error(L, "ws.next() cannot yield on main thread");
    }
    lua_pushthread(L);
    int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    ScheduledTask t;
    t.co = L;
    t.thread_ref = ref;
    t.nargs = 1;
    ws->waiters.push_back(t);
    return lua_yield(L, 0);
}

static int l_ws_close(lua_State* L) {
    auto* ctx = get_ctx(L);
    uint64_t ws_id = static_cast<uint64_t>(lua_tonumber(L, lua_upvalueindex(1)));
    WsConn* ws = ctx ? find_ws_conn(ctx, ws_id) : nullptr;
    if (!ws) return 0;
    ctx->had_side_effect = true;
    if (ws->close_sent) return 0;
    int code = lua_isnumber(L, 1) ? static_cast<int>(lua_tointeger(L, 1)) : 1000;
    char close_body[2];
    close_body[0] = static_cast<char>((code >> 8) & 0xFF);
    close_body[1] = static_cast<char>(code & 0xFF);
    ws->has_close_code = true;
    ws->close_code = code;
    ws->close_sent = true;
    ws_queue_frame(ws, 0x8, close_body, 2);
    ws_mark_closed(ctx, ws);
    return 0;
}

static int l_ws_index(lua_State* L) {
    auto* ctx = get_ctx(L);
    uint64_t ws_id = static_cast<uint64_t>(lua_tonumber(L, lua_upvalueindex(1)));
    size_t klen = 0;
    const char* key = luaL_checklstring(L, 2, &klen);
    if (klen == 9 && memcmp(key, "closeCode", 9) == 0) {
        WsConn* ws = ctx ? find_ws_conn(ctx, ws_id) : nullptr;
        if (ws && ws->has_close_code) {
            lua_pushinteger(L, ws->close_code);
        } else {
            lua_pushnil(L);
        }
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

static void push_ws_handle(lua_State* L, WsConn* ws) {
    lua_newtable(L);
    double id_d = static_cast<double>(ws->id);

    lua_pushnumber(L, id_d);
    lua_pushcclosure(L, l_ws_send, "ws.send", 1);
    lua_setfield(L, -2, "send");

    lua_pushnumber(L, id_d);
    lua_pushcclosure(L, l_ws_next, "ws.next", 1);
    lua_setfield(L, -2, "next");

    lua_pushnumber(L, id_d);
    lua_pushcclosure(L, l_ws_close, "ws.close", 1);
    lua_setfield(L, -2, "close");

    lua_newtable(L);
    lua_pushnumber(L, id_d);
    lua_pushcclosure(L, l_ws_index, "ws.__index", 1);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
}

static std::string format_http_response_blood(
    uint16_t status,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body
) {
    std::string req;
    req.reserve(64 + body.size() + headers.size() * 32);
    append_u16_le(req, status);
    append_u32_le(req, static_cast<uint32_t>(headers.size()));
    for (const auto& kv : headers) {
        append_u32_le(req, static_cast<uint32_t>(kv.first.size()));
        req.append(kv.first);
        append_u32_le(req, static_cast<uint32_t>(kv.second.size()));
        req.append(kv.second);
    }
    append_u32_le(req, static_cast<uint32_t>(body.size()));
    req.append(body);
    std::string resp;
    if (host_call_str(LB_OP_NET_HTTP_FORMAT, req, resp) != 0) {
        return "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    }
    return resp;
}

static int l_http_finish(lua_State* L) {
    auto* ctx = get_ctx(L);
    uint64_t conn_id = static_cast<uint64_t>(lua_tonumber(L, lua_upvalueindex(1)));
    HttpConn* conn = ctx ? find_http_conn(ctx, conn_id) : nullptr;
    if (!conn || !lb_sock_valid(conn->fd)) return 0;

    bool ok = lua_toboolean(L, 1) != 0;
    uint16_t status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    if (!ok) {
        const char* err = lua_tostring(L, 2);
        fprintf(stderr, "net.serve handler error: %s\n", err ? err : "unknown error");
        status = 500;
        headers.emplace_back("Content-Type", "text/plain");
        body = "Internal Server Error";
    } else if (lua_isstring(L, 2)) {
        size_t blen = 0;
        const char* b = lua_tolstring(L, 2, &blen);
        body.assign(b, blen);
        headers.emplace_back("Content-Type", "text/plain; charset=utf-8");
    } else if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "status");
        if (lua_isnumber(L, -1)) {
            int st = static_cast<int>(lua_tointeger(L, -1));
            if (st >= 100 && st <= 599) status = static_cast<uint16_t>(st);
        }
        lua_pop(L, 1);

        lua_getfield(L, 2, "headers");
        if (lua_istable(L, -1)) {
            lua_pushnil(L);
            while (lua_next(L, -2) != 0) {
                if (lua_isstring(L, -2) && lua_isstring(L, -1)) {
                    size_t kl = 0, vl = 0;
                    const char* k = lua_tolstring(L, -2, &kl);
                    const char* v = lua_tolstring(L, -1, &vl);
                    headers.emplace_back(std::string(k, kl), std::string(v, vl));
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);

        lua_getfield(L, 2, "body");
        if (lua_isstring(L, -1)) {
            size_t blen = 0;
            const char* b = lua_tolstring(L, -1, &blen);
            body.assign(b, blen);
        }
        lua_pop(L, 1);
    }

    conn->handling = false;
    conn->tx_buf.append(format_http_response_blood(status, headers, body));
    conn->close_after_tx = true;
    if (!lb_sock_flush(conn->fd, conn->tx_buf)) {
        lb_sock_close(conn->fd);
        conn->fd = kLbInvalidSock;
    } else if (conn->close_after_tx && conn->tx_buf.empty()) {
        lb_sock_close(conn->fd);
        conn->fd = kLbInvalidSock;
    }
    return 0;
}

static int l_server_stop(lua_State* L) {
    auto* ctx = get_ctx(L);
    uint64_t sid = static_cast<uint64_t>(lua_tonumber(L, lua_upvalueindex(1)));
    HttpServer* s = ctx ? find_server(ctx, sid) : nullptr;
    if (s && !s->stopped) {
        s->stopped = true;
        if (lb_sock_valid(s->listen_fd)) {
            lb_sock_close(s->listen_fd);
            s->listen_fd = kLbInvalidSock;
        }
    }
    return 0;
}

static int l_server_index(lua_State* L) {
    auto* ctx = get_ctx(L);
    uint64_t sid = static_cast<uint64_t>(lua_tonumber(L, lua_upvalueindex(1)));
    size_t klen = 0;
    const char* key = luaL_checklstring(L, 2, &klen);
    if (klen == 7 && memcmp(key, "stopped", 7) == 0) {
        HttpServer* s = ctx ? find_server(ctx, sid) : nullptr;
        lua_pushboolean(L, (!s || s->stopped) ? 1 : 0);
        return 1;
    }
    lua_pushnil(L);
    return 1;
}

static int l_net_serve(lua_State* L) {
    auto* ctx = get_ctx(L);
    if (!ctx) luaL_error(L, "net.serve requires active runtime");
    ctx->had_side_effect = true;

    int port_in = static_cast<int>(luaL_checkinteger(L, 1));
    if (port_in < 0 || port_in > 65535) {
        luaL_error(L, "net.serve port must be in 0..65535");
    }

    std::string address = "127.0.0.1";
    int req_ref = LUA_NOREF;
    int ws_ref = LUA_NOREF;

    if (lua_isfunction(L, 2)) {
        lua_pushvalue(L, 2);
        req_ref = lua_ref(L, -1);
        lua_pop(L, 1);
    } else if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "address");
        if (lua_isstring(L, -1)) {
            size_t al = 0;
            const char* a = lua_tolstring(L, -1, &al);
            address.assign(a, al);
        }
        lua_pop(L, 1);

        lua_getfield(L, 2, "handleRequest");
        if (lua_isfunction(L, -1)) {
            req_ref = lua_ref(L, -1);
        }
        lua_pop(L, 1);

        lua_getfield(L, 2, "handleWebSocket");
        if (lua_isfunction(L, -1)) {
            ws_ref = lua_ref(L, -1);
        }
        lua_pop(L, 1);
    } else {
        luaL_error(L, "net.serve expects a handler function or config table");
    }

    if (req_ref == LUA_NOREF && ws_ref == LUA_NOREF) {
        luaL_error(L, "net.serve requires handleRequest or handleWebSocket");
    }

    // Strip http:// prefix if user passed "http://127.0.0.1"
    if (lb_starts_with_ci(address, "http://")) address = address.substr(7);
    if (lb_ascii_eq_ci(address, "localhost")) address = "127.0.0.1";

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(static_cast<uint16_t>(port_in));
    if (inet_pton(AF_INET, address.c_str(), &sin.sin_addr) != 1) {
        if (req_ref != LUA_NOREF) lua_unref(L, req_ref);
        if (ws_ref != LUA_NOREF) lua_unref(L, ws_ref);
        luaL_error(L, "Invalid bind address for net.serve: %s", address.c_str());
    }

    lb_sock_init();
    lb_sock_t lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (!lb_sock_valid(lfd)) {
        int e = lb_sock_last_error();
        if (req_ref != LUA_NOREF) lua_unref(L, req_ref);
        if (ws_ref != LUA_NOREF) lua_unref(L, ws_ref);
        luaL_error(L, "net.serve socket() failed: %s", lb_sock_strerror(e).c_str());
    }
    int one = 1;
#if defined(_WIN32)
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
#else
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
    lb_set_cloexec(lfd);
    lb_set_nonblocking(lfd);
    if (bind(lfd, reinterpret_cast<struct sockaddr*>(&sin), sizeof(sin)) != 0) {
        int e = lb_sock_last_error();
        lb_sock_close(lfd);
        if (req_ref != LUA_NOREF) lua_unref(L, req_ref);
        if (ws_ref != LUA_NOREF) lua_unref(L, ws_ref);
        luaL_error(L, "net.serve bind(%s:%d) failed: %s", address.c_str(), port_in, lb_sock_strerror(e).c_str());
    }
    if (listen(lfd, 128) != 0) {
        int e = lb_sock_last_error();
        lb_sock_close(lfd);
        if (req_ref != LUA_NOREF) lua_unref(L, req_ref);
        if (ws_ref != LUA_NOREF) lua_unref(L, ws_ref);
        luaL_error(L, "net.serve listen() failed: %s", lb_sock_strerror(e).c_str());
    }

    struct sockaddr_in bound;
    socklen_t blen = sizeof(bound);
    uint16_t actual_port = static_cast<uint16_t>(port_in);
    if (getsockname(lfd, reinterpret_cast<struct sockaddr*>(&bound), &blen) == 0) {
        actual_port = ntohs(bound.sin_port);
    }

    // Small Luau wrapper so handleRequest runs inside pcall and can yield via task.wait() etc.
    static const char* kWrapperSrc =
        "return function(fn, arg, finish)\n"
        "  local ok, res = pcall(fn, arg)\n"
        "  finish(ok, res)\n"
        "end\n";
    size_t wbc_sz = 0;
    lua_CompileOptions copts = {};
    copts.optimizationLevel = 2;
    copts.debugLevel = 1;
    char* wbc = luau_compile(kWrapperSrc, strlen(kWrapperSrc), &copts, &wbc_sz);
    int wrapper_ref = LUA_NOREF;
    if (wbc && luau_load(L, "=net_serve_wrap", wbc, wbc_sz, 0) == 0) {
        lua_call(L, 0, 1);
        wrapper_ref = lua_ref(L, -1);
        lua_pop(L, 1);
    }
    free(wbc);

    auto srv = std::make_unique<HttpServer>();
    srv->id = ctx->next_net_id++;
    srv->listen_fd = lfd;
    srv->ip = address;
    srv->port = actual_port;
    srv->stopped = false;
    srv->handle_request_ref = req_ref;
    srv->handle_ws_ref = ws_ref;
    srv->wrapper_ref = wrapper_ref;
    uint64_t sid = srv->id;
    ctx->servers.push_back(std::move(srv));

    lua_newtable(L);
    lua_pushlstring(L, address.data(), address.size());
    lua_setfield(L, -2, "ip");
    lua_pushinteger(L, actual_port);
    lua_setfield(L, -2, "port");

    lua_pushnumber(L, static_cast<double>(sid));
    lua_pushcclosure(L, l_server_stop, "server.stop", 1);
    lua_setfield(L, -2, "stop");

    lua_newtable(L);
    lua_pushnumber(L, static_cast<double>(sid));
    lua_pushcclosure(L, l_server_index, "server.__index", 1);
    lua_setfield(L, -2, "__index");
    lua_setmetatable(L, -2);
    return 1;
}

static lb_sock_t lb_connect_nonblocking_tcp(const std::string& host, uint16_t port, bool& out_connected) {
    lb_sock_init();
    out_connected = false;
    char port_buf[16];
    snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned>(port));
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), port_buf, &hints, &res) != 0 || !res) {
        return kLbInvalidSock;
    }
    lb_sock_t chosen = kLbInvalidSock;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        lb_sock_t fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (!lb_sock_valid(fd)) continue;
        lb_set_cloexec(fd);
        lb_set_nosigpipe(fd);
        lb_set_nonblocking(fd);
        int rc = connect(fd, ai->ai_addr, static_cast<int>(ai->ai_addrlen));
        if (rc == 0) {
            chosen = fd;
            out_connected = true;
            break;
        }
        if (lb_sock_err_in_progress(lb_sock_last_error())) {
            chosen = fd;
            out_connected = false;
            break;
        }
        lb_sock_close(fd);
    }
    freeaddrinfo(res);
    return chosen;
}

static int l_net_socket(lua_State* L) {
    auto* ctx = get_ctx(L);
    if (!ctx) luaL_error(L, "net.socket requires active runtime");

    size_t ulen = 0;
    const char* url_c = nullptr;
    if (lua_isstring(L, 1)) {
        url_c = lua_tolstring(L, 1, &ulen);
    } else if (lua_istable(L, 1)) {
        lua_getfield(L, 1, "url");
        if (lua_isstring(L, -1)) {
            url_c = lua_tolstring(L, -1, &ulen);
        }
        lua_pop(L, 1);
    }
    if (!url_c || ulen == 0) {
        luaL_error(L, "net.socket expects a WebSocket URL string");
    }
    std::string url(url_c, ulen);

    if (lb_starts_with_ci(url, "wss://")) {
        lua_pushstring(L, "net.socket wss://");
        lua_replace(L, 1);
        return l_trigger_fallback(L);
    }

    std::string host, host_hdr, target;
    uint16_t port = 80;
    if (!lb_parse_url_basic(url, "ws://", host, port, 80, host_hdr, target)) {
        luaL_error(L, "net.socket invalid ws:// URL: %s", url.c_str());
    }

    ctx->had_side_effect = true;
    if (L == ctx->main_L) {
        luaL_error(L, "net.socket() cannot yield on main thread");
    }

    bool connected = false;
    lb_sock_t fd = lb_connect_nonblocking_tcp(host, port, connected);
    if (!lb_sock_valid(fd)) {
        luaL_error(L, "net.socket failed to connect to %s:%u", host.c_str(), static_cast<unsigned>(port));
    }

    uint8_t key_raw[16];
    lb_random_bytes(key_raw, sizeof(key_raw));
    std::string ws_key = lb_base64_encode(key_raw, sizeof(key_raw));

    std::string hs = "GET " + target + " HTTP/1.1\r\n"
        + "Host: " + host_hdr + "\r\n"
        + "Upgrade: websocket\r\n"
        + "Connection: Upgrade\r\n"
        + "Sec-WebSocket-Key: " + ws_key + "\r\n"
        + "Sec-WebSocket-Version: 13\r\n\r\n";

    auto ws = std::make_unique<WsConn>();
    ws->id = ctx->next_net_id++;
    ws->fd = fd;
    ws->is_client = true;
    ws->tcp_connected = connected;
    ws->handshake_done = false;
    ws->closed = false;
    ws->ws_key = ws_key;
    ws->tx_buf = std::move(hs);

    if (connected) {
        if (!lb_sock_flush(ws->fd, ws->tx_buf)) {
            lb_sock_close(ws->fd);
            ws->fd = kLbInvalidSock;
            luaL_error(L, "net.socket failed to send WebSocket handshake");
        }
    }

    lua_pushthread(L);
    int tref = lua_ref(L, -1);
    lua_pop(L, 1);
    ws->has_connect_waiter = true;
    ws->connect_waiter.co = L;
    ws->connect_waiter.thread_ref = tref;
    ws->connect_waiter.nargs = 1;

    ctx->ws_conns.push_back(std::move(ws));
    return lua_yield(L, 0);
}

static int l_net_request(lua_State* L) {
    auto* ctx = get_ctx(L);
    std::string req_json;
    std::string url;
    std::string method = "GET";
    std::string body_str;
    std::vector<std::pair<std::string, std::string>> headers;

    if (lua_isstring(L, 1)) {
        size_t len = 0;
        const char* u = lua_tolstring(L, 1, &len);
        url.assign(u, len);
        req_json = "{\"url\":";
        json_append_escaped(req_json, u, len);
        req_json.push_back('}');
    } else if (lua_istable(L, 1)) {
        std::string err;
        if (!lua_to_json(L, 1, req_json, 0, err)) luaL_error(L, "%s", err.c_str());
        lua_getfield(L, 1, "url");
        if (lua_isstring(L, -1)) {
            size_t len = 0;
            const char* u = lua_tolstring(L, -1, &len);
            url.assign(u, len);
        }
        lua_pop(L, 1);
        lua_getfield(L, 1, "method");
        if (lua_isstring(L, -1)) {
            size_t len = 0;
            const char* m = lua_tolstring(L, -1, &len);
            method.assign(m, len);
        }
        lua_pop(L, 1);
        lua_getfield(L, 1, "body");
        if (lua_isstring(L, -1)) {
            size_t len = 0;
            const char* b = lua_tolstring(L, -1, &len);
            body_str.assign(b, len);
        }
        lua_pop(L, 1);
        lua_getfield(L, 1, "headers");
        if (lua_istable(L, -1)) {
            lua_pushnil(L);
            while (lua_next(L, -2) != 0) {
                if (lua_isstring(L, -2) && lua_isstring(L, -1)) {
                    size_t kl = 0, vl = 0;
                    const char* k = lua_tolstring(L, -2, &kl);
                    const char* v = lua_tolstring(L, -1, &vl);
                    headers.emplace_back(std::string(k, kl), std::string(v, vl));
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);
    } else {
        luaL_error(L, "net.request expects a URL string or request table");
    }

    // Cooperative loopback path: when calling an in-process net.serve() listener from a coroutine,
    // use a non-blocking TCP socket so drain_scheduler drives both server and client concurrently
    // with zero deadlock. External http:// requests go straight to pure-Blood LB_OP_NET_REQUEST.
    if (ctx && L != ctx->main_L && !lb_has_proxy_env() && !ctx->servers.empty()) {
        std::string host, host_hdr, target;
        uint16_t port = 80;
        if (lb_parse_url_basic(url, "http://", host, port, 80, host_hdr, target)) {
            bool matches_local_server = false;
            for (const auto& s : ctx->servers) {
                if (!s->stopped && s->port == port && (lb_is_loopback_host(host) || host == s->ip)) {
                    matches_local_server = true;
                    break;
                }
            }
            if (matches_local_server) {
                if (!lb_ascii_eq_ci(method, "GET")) ctx->had_side_effect = true;
                std::string raw_req = method + " " + target + " HTTP/1.1\r\n";
                bool has_host = false, has_conn = false, has_clen = false;
                for (const auto& kv : headers) {
                    if (lb_ascii_eq_ci(kv.first, "host")) has_host = true;
                    if (lb_ascii_eq_ci(kv.first, "connection")) has_conn = true;
                    if (lb_ascii_eq_ci(kv.first, "content-length")) has_clen = true;
                    raw_req += kv.first + ": " + kv.second + "\r\n";
                }
                if (!has_host) raw_req += "Host: " + host_hdr + "\r\n";
                if (!has_conn) raw_req += "Connection: close\r\n";
                if (!has_clen && (!body_str.empty() || lb_ascii_eq_ci(method, "POST")
                    || lb_ascii_eq_ci(method, "PUT") || lb_ascii_eq_ci(method, "PATCH"))) {
                    raw_req += "Content-Length: " + std::to_string(body_str.size()) + "\r\n";
                }
                raw_req += "\r\n";
                raw_req += body_str;

                bool connected = false;
                lb_sock_t fd = lb_connect_nonblocking_tcp(host, port, connected);
                if (!lb_sock_valid(fd)) {
                    luaL_error(L, "Network request failed (loopback connect)");
                }
                auto lr = std::make_unique<LoopbackHttpReq>();
                lr->fd = fd;
                lr->tcp_connected = connected;
                lr->is_head = lb_ascii_eq_ci(method, "HEAD");
                lr->req_bytes = std::move(raw_req);
                if (connected) {
                    while (lr->sent < lr->req_bytes.size()) {
                        lb_ssize_t n = lb_sock_send(fd, lr->req_bytes.data() + lr->sent, lr->req_bytes.size() - lr->sent);
                        if (n > 0) lr->sent += static_cast<size_t>(n);
                        else if (n < 0 && lb_sock_err_interrupted(lb_sock_last_error())) continue;
                        else break;
                    }
                }
                lua_pushthread(L);
                int tref = lua_ref(L, -1);
                lua_pop(L, 1);
                lr->waiter.co = L;
                lr->waiter.thread_ref = tref;
                lr->waiter.nargs = 1;
                ctx->loopback_reqs.push_back(std::move(lr));
                return lua_yield(L, 0);
            }
        }
    }

    std::string out;
    if (host_call_str(LB_OP_NET_REQUEST, req_json, out) != 0) luaL_error(L, "%s", out.c_str());
    std::string err;
    if (!json_to_lua(L, out.data(), out.size(), err)) luaL_error(L, "%s", err.c_str());
    return 1;
}

static int open_lune_net(lua_State* L) {
    static const luaL_Reg funcs[] = {
        {"request", l_net_request},
        {"jsonEncode", l_net_jsonEncode},
        {"jsonDecode", l_net_jsonDecode},
        {"urlEncode", l_net_urlEncode},
        {"urlDecode", l_net_urlDecode},
        {"serve", l_net_serve},
        {"socket", l_net_socket},
        {nullptr, nullptr},
    };
    lua_newtable(L);
    luaL_register(L, nullptr, funcs);
    return 1;
}

// ---------------------------------------------------------------------------
// @lune/task (Cooperative coroutine scheduler)
// ---------------------------------------------------------------------------
static lua_State* make_thread_from_arg(lua_State* L, int fn_idx, int first_arg, int& out_nargs, int& out_ref) {
    int top = lua_gettop(L);
    out_nargs = top >= first_arg ? (top - first_arg + 1) : 0;
    lua_State* co = nullptr;
    if (lua_isthread(L, fn_idx)) {
        co = lua_tothread(L, fn_idx);
        lua_pushvalue(L, fn_idx);
        out_ref = lua_ref(L, -1);
        lua_pop(L, 1);
    } else {
        luaL_checktype(L, fn_idx, LUA_TFUNCTION);
        co = lua_newthread(L);
        out_ref = lua_ref(L, -1);
        lua_pop(L, 1);
        lua_pushvalue(L, fn_idx);
        lua_xmove(L, co, 1);
    }
    for (int i = first_arg; i <= top; ++i) {
        lua_pushvalue(L, i);
        lua_xmove(L, co, 1);
    }
    return co;
}

static int l_task_spawn(lua_State* L) {
    auto* ctx = get_ctx(L);
    int nargs = 0, ref = LUA_NOREF;
    lua_State* co = make_thread_from_arg(L, 1, 2, nargs, ref);
    int status = lua_resume(co, L, nargs);
    if (status == LUA_YIELD) {
        // Yielded via task.wait() (already registered) or manual yield
        lua_getref(L, ref);
        return 1;
    }
    if (status != LUA_OK) {
        const char* err = lua_tostring(co, -1);
        if (err && strcmp(err, kExitSentinel) != 0) {
            fprintf(stderr, "%s\n", err);
        }
    }
    lua_getref(L, ref);
    lua_unref(L, ref);
    return 1;
}

static int l_task_defer(lua_State* L) {
    auto* ctx = get_ctx(L);
    int nargs = 0, ref = LUA_NOREF;
    lua_State* co = make_thread_from_arg(L, 1, 2, nargs, ref);
    ScheduledTask t;
    t.co = co;
    t.thread_ref = ref;
    t.wake_at = monotonic_now_sec();
    t.started_at = t.wake_at;
    t.nargs = nargs;
    ctx->deferred.push_back(t);
    lua_getref(L, ref);
    return 1;
}

static int l_task_delay(lua_State* L) {
    auto* ctx = get_ctx(L);
    double dur = luaL_checknumber(L, 1);
    if (dur < 0.0) dur = 0.0;
    int nargs = 0, ref = LUA_NOREF;
    lua_State* co = make_thread_from_arg(L, 2, 3, nargs, ref);
    double now = monotonic_now_sec();
    ScheduledTask t;
    t.co = co;
    t.thread_ref = ref;
    t.started_at = now;
    t.wake_at = now + dur;
    t.nargs = nargs;
    ctx->timers.push_back(t);
    lua_getref(L, ref);
    return 1;
}

static int l_task_wait(lua_State* L) {
    double dur = luaL_optnumber(L, 1, 0.0);
    if (dur < 0.0) dur = 0.0;
    auto* ctx = get_ctx(L);
    // If called on main thread (cannot yield across C boundary), sleep directly
    if (!ctx || L == ctx->main_L) {
        double t0 = monotonic_now_sec();
        if (dur > 0.0) {
            std::this_thread::sleep_for(std::chrono::duration<double>(dur));
        }
        lua_pushnumber(L, monotonic_now_sec() - t0);
        return 1;
    }
    double now = monotonic_now_sec();
    lua_pushthread(L);
    int ref = lua_ref(L, -1);
    lua_pop(L, 1);
    ScheduledTask t;
    t.co = L;
    t.thread_ref = ref;
    t.started_at = now;
    t.wake_at = now + dur;
    t.nargs = 1;
    t.is_wait = true;
    ctx->timers.push_back(t);
    return lua_yield(L, 0);
}

static int l_task_cancel(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTHREAD);
    lua_State* target = lua_tothread(L, 1);
    auto* ctx = get_ctx(L);
    if (ctx) {
        for (auto& t : ctx->deferred) {
            if (t.co == target) t.cancelled = true;
        }
        for (auto& t : ctx->timers) {
            if (t.co == target) t.cancelled = true;
        }
    }
    return 0;
}

static int open_lune_task(lua_State* L) {
    static const luaL_Reg funcs[] = {
        {"spawn", l_task_spawn},
        {"defer", l_task_defer},
        {"delay", l_task_delay},
        {"wait", l_task_wait},
        {"cancel", l_task_cancel},
        {nullptr, nullptr},
    };
    lua_newtable(L);
    luaL_register(L, nullptr, funcs);
    return 1;
}

static bool push_parsed_http_req_table(lua_State* L, const std::string& wire, bool& out_is_ws, std::string& out_ws_key, bool& out_keep_alive, uint32_t& out_consumed) {
    if (wire.empty() || static_cast<uint8_t>(wire[0]) == 0) return false;
    size_t off = 1;
    auto need = [&](size_t n) -> bool { return off + n <= wire.size(); };
    auto rd_u32 = [&](uint32_t& v) -> bool {
        if (!need(4)) return false;
        v = read_u32_le(wire, off);
        off += 4;
        return true;
    };
    auto rd_str = [&](std::string& s) -> bool {
        uint32_t len = 0;
        if (!rd_u32(len) || !need(len)) return false;
        s.assign(wire.data() + off, len);
        off += len;
        return true;
    };

    std::string method, path, raw_target, body;
    if (!rd_u32(out_consumed) || !rd_str(method) || !rd_str(path) || !rd_str(raw_target)) return false;

    lua_newtable(L);
    lua_pushlstring(L, method.data(), method.size());
    lua_setfield(L, -2, "method");
    lua_pushlstring(L, path.data(), path.size());
    lua_setfield(L, -2, "path");

    uint32_t hdr_count = 0;
    if (!rd_u32(hdr_count)) { lua_pop(L, 1); return false; }
    lua_newtable(L);
    for (uint32_t i = 0; i < hdr_count; ++i) {
        std::string k, v;
        if (!rd_str(k) || !rd_str(v)) { lua_pop(L, 2); return false; }
        lua_pushlstring(L, k.data(), k.size());
        lua_pushlstring(L, v.data(), v.size());
        lua_rawset(L, -3);
    }
    lua_setfield(L, -2, "headers");

    uint32_t q_count = 0;
    if (!rd_u32(q_count)) { lua_pop(L, 1); return false; }
    lua_newtable(L);
    for (uint32_t i = 0; i < q_count; ++i) {
        std::string k, v;
        if (!rd_str(k) || !rd_str(v)) { lua_pop(L, 2); return false; }
        lua_pushlstring(L, k.data(), k.size());
        lua_pushlstring(L, v.data(), v.size());
        lua_rawset(L, -3);
    }
    lua_setfield(L, -2, "query");

    if (!rd_str(body)) { lua_pop(L, 1); return false; }
    lua_pushlstring(L, body.data(), body.size());
    lua_setfield(L, -2, "body");

    if (!need(1)) { lua_pop(L, 1); return false; }
    out_is_ws = wire[off++] != 0;
    if (!rd_str(out_ws_key)) { lua_pop(L, 1); return false; }
    if (!need(1)) { lua_pop(L, 1); return false; }
    out_keep_alive = wire[off++] != 0;
    return true;
}

static void push_loopback_http_response(lua_State* co, const std::string& raw, bool is_head) {
    size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos) {
        lua_newtable(co);
        lua_pushboolean(co, 0);
        lua_setfield(co, -2, "ok");
        lua_pushinteger(co, 0);
        lua_setfield(co, -2, "statusCode");
        lua_pushstring(co, "");
        lua_setfield(co, -2, "statusMessage");
        lua_newtable(co);
        lua_setfield(co, -2, "headers");
        lua_pushstring(co, "");
        lua_setfield(co, -2, "body");
        return;
    }
    std::string hdr_block = raw.substr(0, sep);
    std::string body = is_head ? std::string() : raw.substr(sep + 4);
    int status_code = 0;
    std::string status_msg;

    lua_newtable(co);
    lua_newtable(co); // headers
    size_t pos = 0;
    bool first_line = true;
    while (pos <= hdr_block.size()) {
        size_t eol = hdr_block.find("\r\n", pos);
        if (eol == std::string::npos) eol = hdr_block.size();
        std::string line = hdr_block.substr(pos, eol - pos);
        if (first_line) {
            first_line = false;
            size_t sp1 = line.find(' ');
            if (sp1 != std::string::npos) {
                size_t sp2 = line.find(' ', sp1 + 1);
                if (sp2 != std::string::npos) {
                    status_code = atoi(line.substr(sp1 + 1, sp2 - sp1 - 1).c_str());
                    status_msg = line.substr(sp2 + 1);
                } else {
                    status_code = atoi(line.substr(sp1 + 1).c_str());
                }
            }
        } else if (!line.empty()) {
            size_t col = line.find(':');
            if (col != std::string::npos) {
                std::string k = line.substr(0, col);
                std::string v = line.substr(col + 1);
                while (!v.empty() && (v[0] == ' ' || v[0] == '\t')) v.erase(0, 1);
                while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
                lua_pushlstring(co, k.data(), k.size());
                lua_pushlstring(co, v.data(), v.size());
                lua_rawset(co, -3);
            }
        }
        if (eol == hdr_block.size()) break;
        pos = eol + 2;
    }
    lua_setfield(co, -2, "headers");
    lua_pushboolean(co, (status_code >= 200 && status_code < 300) ? 1 : 0);
    lua_setfield(co, -2, "ok");
    lua_pushinteger(co, status_code);
    lua_setfield(co, -2, "statusCode");
    lua_pushlstring(co, status_msg.data(), status_msg.size());
    lua_setfield(co, -2, "statusMessage");
    lua_pushlstring(co, body.data(), body.size());
    lua_setfield(co, -2, "body");
}

static bool has_active_net(RuntimeCtx* ctx) {
    for (const auto& s : ctx->servers) {
        if (!s->stopped && lb_sock_valid(s->listen_fd)) return true;
    }
    if (!ctx->loopback_reqs.empty()) return true;
    for (const auto& w : ctx->ws_conns) {
        if (w->has_connect_waiter || !w->waiters.empty() || (lb_sock_valid(w->fd) && !w->tx_buf.empty())) return true;
    }
    for (const auto& c : ctx->http_conns) {
        if (c->handling || (lb_sock_valid(c->fd) && !c->tx_buf.empty())) return true;
    }
    return false;
}

static void poll_net(RuntimeCtx* ctx, int timeout_ms) {
    lua_State* L = ctx->main_L;
    std::vector<lb_pollfd> pfds;
    enum PollKind { PK_SERVER, PK_HTTP, PK_WS, PK_LOOPBACK };
    struct PollEntry { PollKind kind; size_t idx; };
    std::vector<PollEntry> entries;

    auto sock_get_error = [](lb_sock_t s) -> int {
        int err = 0;
        socklen_t elen = sizeof(err);
#if defined(_WIN32)
        getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &elen);
#else
        getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen);
#endif
        return err;
    };

    for (size_t i = 0; i < ctx->servers.size(); ++i) {
        auto& s = ctx->servers[i];
        if (!s->stopped && lb_sock_valid(s->listen_fd)) {
            pfds.push_back({ s->listen_fd, POLLIN, 0 });
            entries.push_back({ PK_SERVER, i });
        }
    }
    for (size_t i = 0; i < ctx->http_conns.size(); ++i) {
        auto& c = ctx->http_conns[i];
        if (!lb_sock_valid(c->fd)) continue;
        short ev = 0;
        if (!c->handling && !c->close_after_tx) ev |= POLLIN;
        if (!c->tx_buf.empty()) ev |= POLLOUT;
        if (ev) {
            pfds.push_back({ c->fd, ev, 0 });
            entries.push_back({ PK_HTTP, i });
        }
    }
    for (size_t i = 0; i < ctx->ws_conns.size(); ++i) {
        auto& w = ctx->ws_conns[i];
        if (!lb_sock_valid(w->fd)) continue;
        short ev = 0;
        if (!w->tcp_connected || !w->tx_buf.empty()) ev |= POLLOUT;
        if (w->tcp_connected && !w->closed) ev |= POLLIN;
        if (ev) {
            pfds.push_back({ w->fd, ev, 0 });
            entries.push_back({ PK_WS, i });
        }
    }
    for (size_t i = 0; i < ctx->loopback_reqs.size(); ++i) {
        auto& r = ctx->loopback_reqs[i];
        if (!lb_sock_valid(r->fd)) continue;
        short ev = 0;
        if (!r->tcp_connected || r->sent < r->req_bytes.size()) ev |= POLLOUT;
        else ev |= POLLIN;
        pfds.push_back({ r->fd, ev, 0 });
        entries.push_back({ PK_LOOPBACK, i });
    }

    if (pfds.empty()) {
        if (timeout_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
        }
        return;
    }

    int prc = lb_sock_poll(pfds.data(), pfds.size(), timeout_ms);
    if (prc <= 0) return;

    // 1. Accept new connections on active listeners
    for (size_t pi = 0; pi < entries.size(); ++pi) {
        if (entries[pi].kind != PK_SERVER) continue;
        if (!(pfds[pi].revents & POLLIN)) continue;
        HttpServer* srv = ctx->servers[entries[pi].idx].get();
        while (!srv->stopped && lb_sock_valid(srv->listen_fd)) {
            lb_sock_t cfd = accept(srv->listen_fd, nullptr, nullptr);
            if (!lb_sock_valid(cfd)) break;
            lb_set_cloexec(cfd);
            lb_set_nosigpipe(cfd);
            lb_set_nonblocking(cfd);
            auto hc = std::make_unique<HttpConn>();
            hc->id = ctx->next_net_id++;
            hc->server_id = srv->id;
            hc->fd = cfd;
            ctx->http_conns.push_back(std::move(hc));
        }
    }

    // 2. Service HTTP connections (read request / parse / upgrade WS / flush response)
    char buf[16384];
    for (size_t pi = 0; pi < entries.size(); ++pi) {
        if (entries[pi].kind != PK_HTTP) continue;
        HttpConn* c = ctx->http_conns[entries[pi].idx].get();
        short re = pfds[pi].revents;
        if (lb_sock_valid(c->fd) && (re & POLLOUT) && !c->tx_buf.empty()) {
            if (!lb_sock_flush(c->fd, c->tx_buf)) {
                lb_sock_close(c->fd);
                c->fd = kLbInvalidSock;
            } else if (c->close_after_tx && c->tx_buf.empty()) {
                lb_sock_close(c->fd);
                c->fd = kLbInvalidSock;
            }
        }
        if (lb_sock_valid(c->fd) && (re & (POLLIN | POLLHUP | POLLERR)) && !c->handling && !c->close_after_tx) {
            while (lb_sock_valid(c->fd)) {
                lb_ssize_t n = lb_sock_recv(c->fd, buf, sizeof(buf));
                if (n > 0) {
                    c->rx_buf.append(buf, static_cast<size_t>(n));
                } else if (n == 0) {
                    lb_sock_close(c->fd);
                    c->fd = kLbInvalidSock;
                    break;
                } else {
                    int e = lb_sock_last_error();
                    if (lb_sock_err_interrupted(e)) continue;
                    if (lb_sock_err_would_block(e)) break;
                    lb_sock_close(c->fd);
                    c->fd = kLbInvalidSock;
                    break;
                }
            }
            if (lb_sock_valid(c->fd) && !c->rx_buf.empty()) {
                std::string wire;
                if (host_call_str(LB_OP_NET_HTTP_PARSE, c->rx_buf, wire) != 0) {
                    std::vector<std::pair<std::string, std::string>> h;
                    c->tx_buf.append(format_http_response_blood(400, h, "Bad Request"));
                    c->close_after_tx = true;
                    if (!lb_sock_flush(c->fd, c->tx_buf) || c->tx_buf.empty()) {
                        lb_sock_close(c->fd);
                        c->fd = kLbInvalidSock;
                    }
                    continue;
                }
                if (!wire.empty() && static_cast<uint8_t>(wire[0]) == 1) {
                    HttpServer* srv = find_server(ctx, c->server_id);
                    if (!srv || srv->stopped) {
                        lb_sock_close(c->fd);
                        c->fd = kLbInvalidSock;
                        continue;
                    }
                    lua_State* co = lua_newthread(L);
                    int coref = lua_ref(L, -1);
                    lua_pop(L, 1);

                    bool is_ws = false, keep_alive = false;
                    std::string ws_key;
                    uint32_t consumed = 0;
                    if (!push_parsed_http_req_table(co, wire, is_ws, ws_key, keep_alive, consumed)) {
                        lua_unref(L, coref);
                        lb_sock_close(c->fd);
                        c->fd = kLbInvalidSock;
                        continue;
                    }
                    c->rx_buf.erase(0, consumed);

                    if (is_ws && srv->handle_ws_ref != LUA_NOREF) {
                        lua_pop(co, 1); // drop req table
                        std::string accept_key;
                        host_call_str(LB_OP_NET_WS_ACCEPT_KEY, ws_key, accept_key);
                        std::vector<std::pair<std::string, std::string>> wh = {
                            {"Upgrade", "websocket"},
                            {"Connection", "Upgrade"},
                            {"Sec-WebSocket-Accept", accept_key},
                        };
                        std::string resp101 = format_http_response_blood(101, wh, "");

                        auto ws = std::make_unique<WsConn>();
                        ws->id = ctx->next_net_id++;
                        ws->fd = c->fd;
                        ws->is_client = false;
                        ws->tcp_connected = true;
                        ws->handshake_done = true;
                        ws->rx_buf = std::move(c->rx_buf);
                        ws->tx_buf = std::move(resp101);
                        c->fd = kLbInvalidSock; // ownership moved to WsConn

                        lb_sock_flush(ws->fd, ws->tx_buf);
                        WsConn* wsp = ws.get();
                        ctx->ws_conns.push_back(std::move(ws));

                        lua_getref(co, srv->handle_ws_ref);
                        push_ws_handle(co, wsp);
                        ScheduledTask t;
                        t.co = co;
                        t.thread_ref = coref;
                        t.nargs = 1;
                        ctx->deferred.push_back(t);

                        ws_pump_rx(ctx, wsp);
                    } else if (srv->handle_request_ref != LUA_NOREF && srv->wrapper_ref != LUA_NOREF) {
                        c->handling = true;
                        c->keep_alive = keep_alive;
                        // Stack of `co` currently has [req_table]. Build wrapper(handler, req, finish).
                        lua_getref(co, srv->wrapper_ref);
                        lua_getref(co, srv->handle_request_ref);
                        lua_pushvalue(co, 1); // req
                        lua_pushnumber(co, static_cast<double>(c->id));
                        lua_pushcclosure(co, l_http_finish, "http.finish", 1);
                        lua_remove(co, 1); // remove original req copy; now [wrapper, handler, req, finish]
                        ScheduledTask t;
                        t.co = co;
                        t.thread_ref = coref;
                        t.nargs = 3;
                        ctx->deferred.push_back(t);
                    } else {
                        lua_unref(L, coref);
                        std::vector<std::pair<std::string, std::string>> h;
                        uint16_t st = is_ws ? 426 : 404;
                        c->tx_buf.append(format_http_response_blood(st, h, is_ws ? "Upgrade Required" : "Not Found"));
                        c->close_after_tx = true;
                        if (!lb_sock_flush(c->fd, c->tx_buf) || c->tx_buf.empty()) {
                            lb_sock_close(c->fd);
                            c->fd = kLbInvalidSock;
                        }
                    }
                }
            }
        }
    }

    // 3. Service WebSocket connections (client handshake + bidirectional frames)
    for (size_t pi = 0; pi < entries.size(); ++pi) {
        if (entries[pi].kind != PK_WS) continue;
        WsConn* w = ctx->ws_conns[entries[pi].idx].get();
        short re = pfds[pi].revents;
        if (lb_sock_valid(w->fd) && !w->tcp_connected && (re & (POLLOUT | POLLERR | POLLHUP))) {
            int err = sock_get_error(w->fd);
            if (err != 0) {
                lb_sock_close(w->fd);
                w->fd = kLbInvalidSock;
                w->closed = true;
                if (w->has_connect_waiter) {
                    w->has_connect_waiter = false;
                    lua_pushnil(w->connect_waiter.co);
                    w->connect_waiter.nargs = 1;
                    ctx->deferred.push_back(w->connect_waiter);
                }
                continue;
            }
            w->tcp_connected = true;
            lb_sock_flush(w->fd, w->tx_buf);
        } else if (lb_sock_valid(w->fd) && (re & POLLOUT) && !w->tx_buf.empty()) {
            if (!lb_sock_flush(w->fd, w->tx_buf)) {
                lb_sock_close(w->fd);
                w->fd = kLbInvalidSock;
                ws_mark_closed(ctx, w);
            } else if (w->closed && w->tx_buf.empty()) {
                lb_sock_close(w->fd);
                w->fd = kLbInvalidSock;
            }
        }
        if (lb_sock_valid(w->fd) && w->tcp_connected && (re & (POLLIN | POLLHUP | POLLERR))) {
            while (lb_sock_valid(w->fd)) {
                lb_ssize_t n = lb_sock_recv(w->fd, buf, sizeof(buf));
                if (n > 0) {
                    w->rx_buf.append(buf, static_cast<size_t>(n));
                } else if (n == 0) {
                    lb_sock_close(w->fd);
                    w->fd = kLbInvalidSock;
                    if (w->handshake_done && !w->rx_buf.empty()) {
                        ws_pump_rx(ctx, w);
                    }
                    ws_mark_closed(ctx, w);
                    if (w->has_connect_waiter) {
                        w->has_connect_waiter = false;
                        lua_pushnil(w->connect_waiter.co);
                        w->connect_waiter.nargs = 1;
                        ctx->deferred.push_back(w->connect_waiter);
                    }
                    break;
                } else {
                    int e = lb_sock_last_error();
                    if (lb_sock_err_interrupted(e)) continue;
                    if (lb_sock_err_would_block(e)) break;
                    lb_sock_close(w->fd);
                    w->fd = kLbInvalidSock;
                    ws_mark_closed(ctx, w);
                    break;
                }
            }
            if (!w->handshake_done) {
                size_t sep = w->rx_buf.find("\r\n\r\n");
                if (sep != std::string::npos) {
                    std::string hdr = w->rx_buf.substr(0, sep);
                    w->rx_buf.erase(0, sep + 4);
                    std::string expected;
                    host_call_str(LB_OP_NET_WS_ACCEPT_KEY, w->ws_key, expected);
                    bool ok101 = (hdr.find(" 101 ") != std::string::npos || hdr.find(" 101\r\n") != std::string::npos);
                    bool okacc = (hdr.find(expected) != std::string::npos);
                    if (ok101 && okacc) {
                        w->handshake_done = true;
                        if (w->has_connect_waiter) {
                            w->has_connect_waiter = false;
                            push_ws_handle(w->connect_waiter.co, w);
                            w->connect_waiter.nargs = 1;
                            ctx->deferred.push_back(w->connect_waiter);
                        }
                        ws_pump_rx(ctx, w);
                    } else {
                        if (lb_sock_valid(w->fd)) { lb_sock_close(w->fd); w->fd = kLbInvalidSock; }
                        ws_mark_closed(ctx, w);
                        if (w->has_connect_waiter) {
                            w->has_connect_waiter = false;
                            lua_pushnil(w->connect_waiter.co);
                            w->connect_waiter.nargs = 1;
                            ctx->deferred.push_back(w->connect_waiter);
                        }
                    }
                }
            } else {
                ws_pump_rx(ctx, w);
            }
        }
    }

    // 4. Service loopback HTTP client requests (non-blocking same-process net.request)
    for (size_t pi = 0; pi < entries.size(); ++pi) {
        if (entries[pi].kind != PK_LOOPBACK) continue;
        LoopbackHttpReq* r = ctx->loopback_reqs[entries[pi].idx].get();
        short re = pfds[pi].revents;
        if (lb_sock_valid(r->fd) && !r->tcp_connected && (re & (POLLOUT | POLLERR | POLLHUP))) {
            int err = sock_get_error(r->fd);
            if (err != 0) {
                lb_sock_close(r->fd);
                r->fd = kLbInvalidSock;
                push_loopback_http_response(r->waiter.co, "", r->is_head);
                r->waiter.nargs = 1;
                ctx->deferred.push_back(r->waiter);
                continue;
            }
            r->tcp_connected = true;
        }
        if (lb_sock_valid(r->fd) && r->tcp_connected && r->sent < r->req_bytes.size() && (re & POLLOUT)) {
            while (r->sent < r->req_bytes.size()) {
                lb_ssize_t n = lb_sock_send(r->fd, r->req_bytes.data() + r->sent, r->req_bytes.size() - r->sent);
                if (n > 0) r->sent += static_cast<size_t>(n);
                else {
                    int e = lb_sock_last_error();
                    if (n < 0 && lb_sock_err_interrupted(e)) continue;
                    if (n < 0 && lb_sock_err_would_block(e)) break;
                    lb_sock_close(r->fd);
                    r->fd = kLbInvalidSock;
                    push_loopback_http_response(r->waiter.co, r->rx_buf, r->is_head);
                    r->waiter.nargs = 1;
                    ctx->deferred.push_back(r->waiter);
                    break;
                }
            }
        }
        if (lb_sock_valid(r->fd) && r->tcp_connected && r->sent >= r->req_bytes.size() && (re & (POLLIN | POLLHUP | POLLERR))) {
            while (lb_sock_valid(r->fd)) {
                lb_ssize_t n = lb_sock_recv(r->fd, buf, sizeof(buf));
                if (n > 0) {
                    r->rx_buf.append(buf, static_cast<size_t>(n));
                } else if (n == 0) {
                    lb_sock_close(r->fd);
                    r->fd = kLbInvalidSock;
                    push_loopback_http_response(r->waiter.co, r->rx_buf, r->is_head);
                    r->waiter.nargs = 1;
                    ctx->deferred.push_back(r->waiter);
                    break;
                } else {
                    int e = lb_sock_last_error();
                    if (lb_sock_err_interrupted(e)) continue;
                    if (lb_sock_err_would_block(e)) break;
                    lb_sock_close(r->fd);
                    r->fd = kLbInvalidSock;
                    push_loopback_http_response(r->waiter.co, r->rx_buf, r->is_head);
                    r->waiter.nargs = 1;
                    ctx->deferred.push_back(r->waiter);
                    break;
                }
            }
        }
    }

    // Reap completed http_conns and loopback_reqs
    ctx->http_conns.erase(
        std::remove_if(ctx->http_conns.begin(), ctx->http_conns.end(),
            [](const std::unique_ptr<HttpConn>& c) { return !lb_sock_valid(c->fd) && !c->handling; }),
        ctx->http_conns.end()
    );
    ctx->loopback_reqs.erase(
        std::remove_if(ctx->loopback_reqs.begin(), ctx->loopback_reqs.end(),
            [](const std::unique_ptr<LoopbackHttpReq>& r) { return !lb_sock_valid(r->fd); }),
        ctx->loopback_reqs.end()
    );
}

static void drain_scheduler(RuntimeCtx* ctx) {
    lua_State* L = ctx->main_L;
    while (!ctx->exited && (!ctx->deferred.empty() || !ctx->timers.empty() || has_active_net(ctx))) {
        // 1. Drain deferred tasks first
        if (!ctx->deferred.empty()) {
            auto batch = std::move(ctx->deferred);
            ctx->deferred.clear();
            for (auto& t : batch) {
                if (ctx->exited) break;
                if (!t.cancelled) {
                    int status = lua_resume(t.co, L, t.nargs);
                    if (status != LUA_OK && status != LUA_YIELD) {
                        const char* err = lua_tostring(t.co, -1);
                        if (err && strcmp(err, kExitSentinel) != 0) {
                            fprintf(stderr, "%s\n", err);
                        }
                    }
                }
                if (t.thread_ref != LUA_NOREF) lua_unref(L, t.thread_ref);
            }
            continue;
        }
        // 2. If timers exist, check earliest timer
        bool has_timer = !ctx->timers.empty();
        size_t best = 0;
        double wait_sec = 0.05;
        if (has_timer) {
            for (size_t i = 1; i < ctx->timers.size(); ++i) {
                if (ctx->timers[i].wake_at < ctx->timers[best].wake_at) best = i;
            }
            double now = monotonic_now_sec();
            wait_sec = ctx->timers[best].wake_at - now;
            if (wait_sec <= 0.0 || ctx->timers[best].cancelled) {
                ScheduledTask t = ctx->timers[best];
                ctx->timers.erase(ctx->timers.begin() + static_cast<ptrdiff_t>(best));
                if (!t.cancelled) {
                    if (t.is_wait) {
                        lua_pushnumber(t.co, monotonic_now_sec() - t.started_at);
                    }
                    int status = lua_resume(t.co, L, t.nargs);
                    if (status != LUA_OK && status != LUA_YIELD) {
                        const char* err = lua_tostring(t.co, -1);
                        if (err && strcmp(err, kExitSentinel) != 0) {
                            fprintf(stderr, "%s\n", err);
                        }
                    }
                }
                if (t.thread_ref != LUA_NOREF) lua_unref(L, t.thread_ref);
                continue;
            }
        }
        // 3. Poll network fds (capped at 20 ms when timers or servers are active)
        int timeout_ms = static_cast<int>(wait_sec * 1000.0);
        if (timeout_ms < 1) timeout_ms = 1;
        if (has_active_net(ctx)) {
            if (timeout_ms > 20) timeout_ms = 20;
            poll_net(ctx, timeout_ms);
        } else {
            std::this_thread::sleep_for(std::chrono::duration<double>(wait_sec));
        }
    }
}

// ---------------------------------------------------------------------------
// Global require(), print(), warn(), typeof(), tick()
// ---------------------------------------------------------------------------
static std::string caller_source_path(lua_State* L) {
    lua_Debug ar;
    for (int level = 1; lua_getinfo(L, level, "s", &ar); ++level) {
        if (ar.source && ar.source[0] == '@') {
            return std::string(ar.source + 1);
        }
    }
    auto* ctx = get_ctx(L);
    return ctx ? ctx->script_path : std::string();
}

static int l_require(lua_State* L) {
    size_t len = 0;
    const char* mod_c = luaL_checklstring(L, 1, &len);
    std::string mod(mod_c, len);
    auto* ctx = get_ctx(L);

    // 1. Built-in @lune/* modules
    if (mod.rfind("@lune/", 0) == 0) {
        auto it = ctx->builtin_cache.find(mod);
        if (it != ctx->builtin_cache.end()) {
            lua_getref(L, it->second);
            return 1;
        }
        std::string sub = mod.substr(6);
        int pushed = 0;
        if (sub == "fs") pushed = open_lune_fs(L);
        else if (sub == "process") pushed = open_lune_process(L);
        else if (sub == "serde") pushed = open_lune_serde(L);
        else if (sub == "luau") pushed = open_lune_luau(L);
        else if (sub == "stdio") pushed = open_lune_stdio(L);
        else if (sub == "datetime") pushed = open_lune_datetime(L);
        else if (sub == "regex") pushed = open_lune_regex(L);
        else if (sub == "net") pushed = open_lune_net(L);
        else if (sub == "task") pushed = open_lune_task(L);
        else if (sub == "roblox") pushed = lb_open_roblox(L);
        else return l_trigger_fallback(L);

        if (pushed == 1) {
            int ref = lua_ref(L, -1);
            ctx->builtin_cache[mod] = ref;
        }
        return 1;
    }

    // 2. File module resolution via Blood resolver (supports .luaurc aliases, @self, relative paths)
    std::string from = caller_source_path(L);
    std::string req;
    append_u32_le(req, static_cast<uint32_t>(from.size()));
    req.append(from);
    req.append(mod);
    std::string resolved;
    if (host_call_str(LB_OP_RESOLVE_REQUIRE, req, resolved) != 0) {
        luaL_error(L, "%s", resolved.c_str());
    }

    // Check VM module cache
    auto it = ctx->module_cache.find(resolved);
    if (it != ctx->module_cache.end()) {
        lua_getref(L, it->second);
        return 1;
    }

    // Read file via Blood Fs
    std::string src;
    if (host_call_str(LB_OP_FS_READ_FILE, resolved, src) != 0) {
        luaL_error(L, "%s", src.c_str());
    }

    // Compile via BLAKE3 bytecode disk cache
    std::string bc = compile_with_cache(ctx, src.data(), src.size(), 2, 1, 0);
    if (!bc.empty() && static_cast<uint8_t>(bc[0]) == 0) {
        luaL_error(L, "%s", bc.c_str() + 1);
    }

    std::string chunk = "@" + resolved;
    int status = luau_load(L, chunk.c_str(), bc.data(), bc.size(), 0);
    if (status != 0) {
        lua_error(L);
    }
    if (ctx->jit_enabled && luau_codegen_supported()) {
        luau_codegen_compile(L, -1);
    }

    lua_call(L, 0, 1);
    int ref = lua_ref(L, -1);
    ctx->module_cache[resolved] = ref;
    return 1;
}

static int l_warn(lua_State* L) {
    int n = lua_gettop(L);
    std::string out = "[WARN] ";
    for (int i = 1; i <= n; ++i) {
        if (i > 1) out.push_back('\t');
        out.append(lua_format_value(L, i));
    }
    out.push_back('\n');
    std::string ignored;
    host_call_str(LB_OP_STDIO_EWRITE, out, ignored);
    return 0;
}

static const char kRobloxMtSetKey = 0;

int lb_register_roblox_mt_lua(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushlightuserdata(L, const_cast<char*>(&kRobloxMtSetKey));
    lua_rawget(L, LUA_REGISTRYINDEX);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_newtable(L);
        lua_pushliteral(L, "k");
        lua_setfield(L, -2, "__mode");
        lua_setmetatable(L, -2);
        lua_pushlightuserdata(L, const_cast<char*>(&kRobloxMtSetKey));
        lua_pushvalue(L, -2);
        lua_rawset(L, LUA_REGISTRYINDEX);
    }
    lua_pushvalue(L, 1);
    lua_pushboolean(L, 1);
    lua_rawset(L, -3);
    lua_pop(L, 1);
    return 0;
}

int lb_rawtype_lua(lua_State* L) {
    luaL_checkany(L, 1);
    lua_pushstring(L, luaL_typename(L, 1));
    return 1;
}

static int l_type(lua_State* L) {
    luaL_checkany(L, 1);
    if (lua_type(L, 1) == LUA_TTABLE && lua_getmetatable(L, 1)) {
        lua_pushlightuserdata(L, const_cast<char*>(&kRobloxMtSetKey));
        lua_rawget(L, LUA_REGISTRYINDEX);
        if (lua_istable(L, -1)) {
            lua_pushvalue(L, -2); // metatable
            lua_rawget(L, -2);
            bool is_rbx = lua_toboolean(L, -1) != 0;
            lua_pop(L, 3); // bool, set, mt
            if (is_rbx) {
                lua_pushliteral(L, "userdata");
                return 1;
            }
            lua_pushliteral(L, "table");
            return 1;
        }
        lua_pop(L, 2); // nil, mt
    }
    lua_pushstring(L, luaL_typename(L, 1));
    return 1;
}

static int l_typeof(lua_State* L) {
    luaL_checkany(L, 1);
    if (lua_getmetatable(L, 1)) {
        lua_getfield(L, -1, "__type");
        if (lua_isstring(L, -1)) {
            return 1;
        }
        lua_pop(L, 2);
    }
    lua_pushstring(L, luaL_typename(L, 1));
    return 1;
}

static int l_tick(lua_State* L) {
    using namespace std::chrono;
    double sec = duration<double>(system_clock::now().time_since_epoch()).count();
    lua_pushnumber(L, sec);
    return 1;
}

static int l_version(lua_State* L) {
    lua_pushstring(L, "lune-blood 0.1.0");
    return 1;
}

// ---------------------------------------------------------------------------
// Public C ABI Exports (called from Blood via extern service LuauBridge)
// ---------------------------------------------------------------------------
extern "C" {

void lb_outbuf_set(uint64_t handle, const uint8_t* data, size_t len) {
    if (!handle) return;
    auto* b = reinterpret_cast<LbBuf*>(static_cast<uintptr_t>(handle));
    b->data.assign(reinterpret_cast<const char*>(data), len);
}

void lb_outbuf_append(uint64_t handle, const uint8_t* data, size_t len) {
    if (!handle) return;
    auto* b = reinterpret_cast<LbBuf*>(static_cast<uintptr_t>(handle));
    b->data.append(reinterpret_cast<const char*>(data), len);
}

uint64_t lb_buf_create(void) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(new LbBuf()));
}

void lb_buf_destroy(uint64_t handle) {
    if (!handle) return;
    delete reinterpret_cast<LbBuf*>(static_cast<uintptr_t>(handle));
}

size_t lb_buf_len(uint64_t handle) {
    if (!handle) return 0;
    return reinterpret_cast<LbBuf*>(static_cast<uintptr_t>(handle))->data.size();
}

size_t lb_buf_copy(uint64_t handle, uint8_t* dst, size_t cap) {
    if (!handle || !dst) return 0;
    auto* b = reinterpret_cast<LbBuf*>(static_cast<uintptr_t>(handle));
    size_t n = b->data.size() < cap ? b->data.size() : cap;
    if (n > 0) memcpy(dst, b->data.data(), n);
    return n;
}

int32_t lb_codegen_supported(void) {
    return luau_codegen_supported();
}

int32_t lb_compile_source(
    const uint8_t* src,
    size_t src_len,
    int32_t opt_level,
    int32_t debug_level,
    int32_t coverage_level,
    uint64_t out_handle
) {
    lua_CompileOptions opts = {};
    opts.optimizationLevel = opt_level;
    opts.debugLevel = debug_level;
    opts.typeInfoLevel = 0;
    opts.coverageLevel = coverage_level;
    opts.disabledBuiltins = kDisabledBuiltins;
    size_t bc_size = 0;
    char* bc = luau_compile(reinterpret_cast<const char*>(src), src_len, &opts, &bc_size);
    if (!bc) return 1;
    lb_outbuf_set(out_handle, reinterpret_cast<const uint8_t*>(bc), bc_size);
    int32_t rc = (bc_size > 0 && static_cast<uint8_t>(bc[0]) == 0) ? 1 : 0;
    free(bc);
    return rc;
}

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
) {
    lua_State* L = luaL_newstate();
    luaL_openlibs(L);

    RuntimeCtx ctx;
    ActiveCtxGuard ctx_guard(&ctx);
    ctx.main_L = L;
    ctx.jit_enabled = (flags & 1u) != 0;
    ctx.cache_enabled = (flags & 2u) != 0;
    ctx.script_path.assign(reinterpret_cast<const char*>(script_path), script_path_len);

    // Unpack CLI script args
    std::string ap(reinterpret_cast<const char*>(args_packed), args_packed_len);
    size_t off = 0;
    while (off + 4 <= ap.size()) {
        uint32_t alen = read_u32_le(ap, off);
        off += 4;
        if (off + alen > ap.size()) break;
        ctx.script_args.emplace_back(ap.data() + off, alen);
        off += alen;
    }

    lua_pushlightuserdata(L, &ctx);
    lua_setfield(L, LUA_REGISTRYINDEX, kCtxKey);

    if (ctx.jit_enabled && luau_codegen_supported()) {
        luau_codegen_create(L);
    }

    // Install global runtime functions
    lua_pushcfunction(L, l_require, "require");
    lua_setglobal(L, "require");
    lua_pushcfunction(L, l_warn, "warn");
    lua_setglobal(L, "warn");
    lua_pushcfunction(L, l_type, "type");
    lua_setglobal(L, "type");
    lua_pushcfunction(L, l_typeof, "typeof");
    lua_setglobal(L, "typeof");
    lua_pushcfunction(L, l_tick, "tick");
    lua_setglobal(L, "tick");
    lua_pushcfunction(L, l_version, "version");
    lua_setglobal(L, "version");
    lua_pushcfunction(L, l_loadstring, "loadstring");
    lua_setglobal(L, "loadstring");
    lua_pushcfunction(L, l_collectgarbage, "collectgarbage");
    lua_setglobal(L, "collectgarbage");
    lua_pushcfunction(L, l_trigger_fallback, "__lb_trigger_fallback");
    lua_setglobal(L, "__lb_trigger_fallback");

    // Global `_G` table
    lua_newtable(L);
    lua_setglobal(L, "_G");

    // Freeze standard library tables & enable safeenv so Luau FASTCALL + ARM64/x86-64
    // native CodeGen inline math.*, bit32.*, buffer.*, vector.*, table.* at full speed.
    luaL_sandbox(L);

    // Keep `_G` writable (luaL_sandbox freezes all existing global tables).
    lua_getglobal(L, "_G");
    lua_setreadonly(L, -1, 0);
    lua_pop(L, 1);

    // Load bytecode or compile source
    std::string chunk(reinterpret_cast<const char*>(chunk_name), chunk_name_len);
    std::string bc;
    if (flags & 4u) {
        bc.assign(reinterpret_cast<const char*>(code), code_len);
    } else {
        bc = compile_with_cache(&ctx, reinterpret_cast<const char*>(code), code_len, 2, 1, 0);
    }

    int32_t rc = 0;
    int status = luau_load(L, chunk.c_str(), bc.data(), bc.size(), 0);
    if (status == 0) {
        // Run entry script inside a sandboxed coroutine so top-level globals are writable
        // while keeping safeenv=true AND supporting top-level task.wait().
        lua_State* entry_co = lua_newthread(L);
        int entry_ref = lua_ref(L, -1);
        lua_pop(L, 1);
        luaL_sandboxthread(entry_co);
        lua_xmove(L, entry_co, 1);
        // Set entry function's env to the thread's writable safeenv table
        lua_pushvalue(entry_co, LUA_GLOBALSINDEX);
        lua_setfenv(entry_co, -2);
        if (ctx.jit_enabled && luau_codegen_supported()) {
            luau_codegen_compile(entry_co, -1);
        }
        status = lua_resume(entry_co, L, 0);
        if (status == LUA_OK || status == LUA_YIELD) {
            drain_scheduler(&ctx);
        } else {
            const char* err = lua_tostring(entry_co, -1);
            if (!ctx.exited && !ctx.fallback) {
                if (err && strcmp(err, kExitSentinel) != 0 && strcmp(err, kFallbackSentinel) != 0) {
                    fprintf(stderr, "%s\n", err);
                }
                rc = 1;
            }
        }
        lua_unref(L, entry_ref);
    } else {
        const char* err = lua_tostring(L, -1);
        if (err) fprintf(stderr, "%s\n", err);
        rc = 1;
    }

    if (ctx.fallback && !ctx.had_side_effect) {
        tl_last_fallback_reason = ctx.fallback_reason;
        rc = LB_RC_FALLBACK;
    } else if (ctx.fallback_blocked || (ctx.fallback && ctx.had_side_effect)) {
        tl_last_fallback_reason = ctx.fallback_reason;
        if (!ctx.fallback_blocked) {
            fprintf(
                stderr,
                "[ERROR] lune-blood: refusing fallback to upstream lune for '%s' after side effects already occurred.\n",
                ctx.fallback_reason.c_str()
            );
        }
        rc = LB_RC_FALLBACK_BLOCKED;
    } else if (ctx.exited) {
        rc = ctx.exit_code;
    }

    ctx.close_all_net();
    fflush(stdout);
    fflush(stderr);
    lua_close(L);
    return rc;
}

void lb_flush_stdio(void) {
    fflush(stdout);
    fflush(stderr);
}

void lb_mark_side_effect(void) {
    if (tl_active_ctx) {
        tl_active_ctx->had_side_effect = true;
    }
}

int32_t lb_had_side_effect(void) {
    return (tl_active_ctx && tl_active_ctx->had_side_effect) ? 1 : 0;
}

size_t lb_last_fallback_reason(uint8_t* dst, size_t cap) {
    if (!dst || cap == 0) return tl_last_fallback_reason.size();
    size_t n = tl_last_fallback_reason.size() < cap ? tl_last_fallback_reason.size() : cap;
    if (n > 0) memcpy(dst, tl_last_fallback_reason.data(), n);
    return n;
}

int32_t lb_execv(
    const uint8_t* bin_path,
    size_t bin_path_len,
    const uint8_t* argv_packed,
    size_t argv_packed_len
) {
    std::string bin(reinterpret_cast<const char*>(bin_path), bin_path_len);
    std::string ap(reinterpret_cast<const char*>(argv_packed), argv_packed_len);
    std::vector<std::string> args;
    args.push_back(bin);
    size_t off = 0;
    while (off + 4 <= ap.size()) {
        uint32_t alen = read_u32_le(ap, off);
        off += 4;
        if (off + alen > ap.size()) break;
        args.emplace_back(ap.data() + off, alen);
        off += alen;
    }
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32)
    std::string cmdline;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) cmdline.push_back(' ');
        cmdline += lb_win_quote_arg(args[i]);
    }
    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(bin.c_str(), &cmdline[0], nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
        return 127;
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 127;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hProcess);
    std::exit(static_cast<int>(exit_code));
#else
    std::vector<char*> cargv;
    cargv.reserve(args.size() + 1);
    for (auto& a : args) {
        cargv.push_back(const_cast<char*>(a.c_str()));
    }
    cargv.push_back(nullptr);
    execv(bin.c_str(), cargv.data());
    return 127;
#endif
}

} // extern "C"

// ---------------------------------------------------------------------------
// @lune/roblox binary .rbxl/.rbxm hydrator (calls Blood host op 120)
// ---------------------------------------------------------------------------
namespace {

inline uint16_t rbxb_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline int16_t rbxb_i16(const uint8_t* p) {
    return static_cast<int16_t>(rbxb_u16(p));
}

inline uint32_t rbxb_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}

inline int32_t rbxb_i32(const uint8_t* p) {
    return static_cast<int32_t>(rbxb_u32(p));
}

inline int64_t rbxb_i64(const uint8_t* p) {
    uint64_t lo = rbxb_u32(p);
    uint64_t hi = rbxb_u32(p + 4);
    return static_cast<int64_t>(lo | (hi << 32));
}

inline float rbxb_f32(const uint8_t* p) {
    float f = 0.0f;
    memcpy(&f, p, 4);
    return f;
}

inline double rbxb_f64(const uint8_t* p) {
    double d = 0.0;
    memcpy(&d, p, 8);
    return d;
}

enum RbxbTag : uint8_t {
    RBXB_NIL = 0,
    RBXB_BOOL = 1,
    RBXB_I32 = 2,
    RBXB_I64 = 3,
    RBXB_F32 = 4,
    RBXB_F64 = 5,
    RBXB_STR_RAW = 6,
    RBXB_VEC2 = 7,
    RBXB_VEC3 = 8,
    RBXB_CFRAME = 9,
    RBXB_COLOR3 = 10,
    RBXB_UDIM = 11,
    RBXB_UDIM2 = 12,
    RBXB_BRICKCOLOR = 13,
    RBXB_ENUM = 14,
    RBXB_REF = 15,
    RBXB_VEC3I16 = 16,
    RBXB_RECT = 17,
    RBXB_NUMBER_RANGE = 18,
    RBXB_RAY = 19,
    RBXB_NUMBER_SEQ = 20,
    RBXB_COLOR_SEQ = 21,
    RBXB_PHYS_PROPS = 22,
    RBXB_FONT = 23,
    RBXB_FACES = 24,
    RBXB_AXES = 25,
    RBXB_COLOR3_U8 = 26,
    RBXB_STR_ID = 27,
    RBXB_ENUM_ITEM = 28,
    RBXB_CONTENT_NONE = 29,
    RBXB_CONTENT_URI = 30,
    RBXB_CONTENT_REF = 31,
};

bool rbxb_push_value(
    lua_State* L,
    uint8_t tag,
    const uint8_t* data,
    size_t len,
    size_t& off,
    int ctors_idx,
    int inst_tbl_idx,
    const std::vector<std::string>& strs
) {
    switch (tag) {
        case RBXB_NIL:
            lua_pushnil(L);
            return true;
        case RBXB_BOOL:
            if (off + 1 > len) return false;
            lua_pushboolean(L, data[off++] != 0);
            return true;
        case RBXB_I32:
            if (off + 4 > len) return false;
            lua_pushnumber(L, static_cast<double>(rbxb_i32(data + off)));
            off += 4;
            return true;
        case RBXB_I64:
            if (off + 8 > len) return false;
            lua_pushnumber(L, static_cast<double>(rbxb_i64(data + off)));
            off += 8;
            return true;
        case RBXB_F32:
            if (off + 4 > len) return false;
            lua_pushnumber(L, static_cast<double>(rbxb_f32(data + off)));
            off += 4;
            return true;
        case RBXB_F64:
            if (off + 8 > len) return false;
            lua_pushnumber(L, rbxb_f64(data + off));
            off += 8;
            return true;
        case RBXB_CONTENT_NONE:
            lua_pushliteral(L, "");
            return true;
        case RBXB_CONTENT_URI:
        case RBXB_STR_RAW: {
            if (off + 4 > len) return false;
            uint32_t sl = rbxb_u32(data + off);
            off += 4;
            if (off + sl > len) return false;
            lua_pushlstring(L, reinterpret_cast<const char*>(data + off), sl);
            off += sl;
            return true;
        }
        case RBXB_STR_ID: {
            if (off + 4 > len) return false;
            uint32_t sid = rbxb_u32(data + off);
            off += 4;
            if (sid < strs.size()) {
                lua_pushlstring(L, strs[sid].data(), strs[sid].size());
            } else {
                lua_pushliteral(L, "");
            }
            return true;
        }
        case RBXB_VEC2: {
            if (off + 8 > len) return false;
            lua_getfield(L, ctors_idx, "newVector2");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, rbxb_f32(data + off + 4));
            off += 8;
            lua_call(L, 2, 1);
            return true;
        }
        case RBXB_VEC3: {
            if (off + 12 > len) return false;
            lua_getfield(L, ctors_idx, "newVector3");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, rbxb_f32(data + off + 4));
            lua_pushnumber(L, rbxb_f32(data + off + 8));
            off += 12;
            lua_call(L, 3, 1);
            return true;
        }
        case RBXB_CFRAME: {
            if (off + 48 > len) return false;
            lua_getfield(L, ctors_idx, "mkCFrame");
            for (int i = 0; i < 12; ++i) {
                lua_pushnumber(L, rbxb_f32(data + off + static_cast<size_t>(i) * 4));
            }
            off += 48;
            lua_call(L, 12, 1);
            return true;
        }
        case RBXB_COLOR3: {
            if (off + 12 > len) return false;
            lua_getfield(L, ctors_idx, "newColor3");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, rbxb_f32(data + off + 4));
            lua_pushnumber(L, rbxb_f32(data + off + 8));
            off += 12;
            lua_call(L, 3, 1);
            return true;
        }
        case RBXB_COLOR3_U8: {
            if (off + 3 > len) return false;
            lua_getfield(L, ctors_idx, "newColor3");
            lua_pushnumber(L, static_cast<double>(data[off]) / 255.0);
            lua_pushnumber(L, static_cast<double>(data[off + 1]) / 255.0);
            lua_pushnumber(L, static_cast<double>(data[off + 2]) / 255.0);
            off += 3;
            lua_call(L, 3, 1);
            return true;
        }
        case RBXB_UDIM: {
            if (off + 8 > len) return false;
            lua_getfield(L, ctors_idx, "newUDim");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, static_cast<double>(rbxb_i32(data + off + 4)));
            off += 8;
            lua_call(L, 2, 1);
            return true;
        }
        case RBXB_UDIM2: {
            if (off + 16 > len) return false;
            lua_getfield(L, ctors_idx, "newUDim2");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, static_cast<double>(rbxb_i32(data + off + 4)));
            lua_pushnumber(L, rbxb_f32(data + off + 8));
            lua_pushnumber(L, static_cast<double>(rbxb_i32(data + off + 12)));
            off += 16;
            lua_call(L, 4, 1);
            return true;
        }
        case RBXB_BRICKCOLOR: {
            if (off + 4 > len) return false;
            lua_getfield(L, ctors_idx, "newBrickColor");
            lua_pushnumber(L, static_cast<double>(rbxb_u32(data + off)));
            off += 4;
            lua_call(L, 1, 1);
            return true;
        }
        case RBXB_ENUM: {
            if (off + 4 > len) return false;
            lua_pushnumber(L, static_cast<double>(rbxb_u32(data + off)));
            off += 4;
            return true;
        }
        case RBXB_CONTENT_REF:
        case RBXB_REF: {
            if (off + 4 > len) return false;
            int32_t tidx = rbxb_i32(data + off);
            off += 4;
            if (tidx >= 0) {
                lua_rawgeti(L, inst_tbl_idx, tidx + 1);
            } else {
                lua_pushnil(L);
            }
            return true;
        }
        case RBXB_VEC3I16: {
            if (off + 6 > len) return false;
            lua_getfield(L, ctors_idx, "newVector3");
            lua_pushnumber(L, static_cast<double>(rbxb_i16(data + off)));
            lua_pushnumber(L, static_cast<double>(rbxb_i16(data + off + 2)));
            lua_pushnumber(L, static_cast<double>(rbxb_i16(data + off + 4)));
            off += 6;
            lua_call(L, 3, 1);
            return true;
        }
        case RBXB_RECT: {
            if (off + 16 > len) return false;
            lua_getfield(L, ctors_idx, "newRect");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, rbxb_f32(data + off + 4));
            lua_pushnumber(L, rbxb_f32(data + off + 8));
            lua_pushnumber(L, rbxb_f32(data + off + 12));
            off += 16;
            lua_call(L, 4, 1);
            return true;
        }
        case RBXB_NUMBER_RANGE: {
            if (off + 8 > len) return false;
            lua_getfield(L, ctors_idx, "newNumberRange");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, rbxb_f32(data + off + 4));
            off += 8;
            lua_call(L, 2, 1);
            return true;
        }
        case RBXB_RAY: {
            if (off + 24 > len) return false;
            lua_getfield(L, ctors_idx, "newRay");
            lua_getfield(L, ctors_idx, "newVector3");
            lua_pushnumber(L, rbxb_f32(data + off));
            lua_pushnumber(L, rbxb_f32(data + off + 4));
            lua_pushnumber(L, rbxb_f32(data + off + 8));
            lua_call(L, 3, 1);
            lua_getfield(L, ctors_idx, "newVector3");
            lua_pushnumber(L, rbxb_f32(data + off + 12));
            lua_pushnumber(L, rbxb_f32(data + off + 16));
            lua_pushnumber(L, rbxb_f32(data + off + 20));
            lua_call(L, 3, 1);
            off += 24;
            lua_call(L, 2, 1);
            return true;
        }
        case RBXB_NUMBER_SEQ: {
            if (off + 4 > len) return false;
            uint32_t kc = rbxb_u32(data + off);
            off += 4;
            if (off + static_cast<size_t>(kc) * 12 > len) return false;
            lua_getfield(L, ctors_idx, "newNumberSequence");
            lua_createtable(L, static_cast<int>(kc), 0);
            for (uint32_t k = 0; k < kc; ++k) {
                lua_getfield(L, ctors_idx, "newNSK");
                lua_pushnumber(L, rbxb_f32(data + off));
                lua_pushnumber(L, rbxb_f32(data + off + 4));
                lua_pushnumber(L, rbxb_f32(data + off + 8));
                off += 12;
                lua_call(L, 3, 1);
                lua_rawseti(L, -2, static_cast<int>(k + 1));
            }
            lua_call(L, 1, 1);
            return true;
        }
        case RBXB_COLOR_SEQ: {
            if (off + 4 > len) return false;
            uint32_t kc = rbxb_u32(data + off);
            off += 4;
            if (off + static_cast<size_t>(kc) * 16 > len) return false;
            lua_getfield(L, ctors_idx, "newColorSequence");
            lua_createtable(L, static_cast<int>(kc), 0);
            for (uint32_t k = 0; k < kc; ++k) {
                lua_getfield(L, ctors_idx, "newCSK");
                lua_pushnumber(L, rbxb_f32(data + off));
                lua_getfield(L, ctors_idx, "newColor3");
                lua_pushnumber(L, rbxb_f32(data + off + 4));
                lua_pushnumber(L, rbxb_f32(data + off + 8));
                lua_pushnumber(L, rbxb_f32(data + off + 12));
                lua_call(L, 3, 1);
                off += 16;
                lua_call(L, 2, 1);
                lua_rawseti(L, -2, static_cast<int>(k + 1));
            }
            lua_call(L, 1, 1);
            return true;
        }
        case RBXB_PHYS_PROPS: {
            if (off + 1 > len) return false;
            uint8_t custom = data[off++];
            if (custom != 0) {
                if (off + 20 > len) return false;
                lua_getfield(L, ctors_idx, "newPhysProps");
                for (int i = 0; i < 5; ++i) {
                    lua_pushnumber(L, rbxb_f32(data + off + static_cast<size_t>(i) * 4));
                }
                off += 20;
                lua_call(L, 5, 1);
            } else {
                lua_pushnil(L);
            }
            return true;
        }
        case RBXB_FONT: {
            if (off + 4 > len) return false;
            uint32_t fl = rbxb_u32(data + off);
            off += 4;
            if (off + fl + 3 > len) return false;
            lua_getfield(L, ctors_idx, "newFont");
            lua_pushlstring(L, reinterpret_cast<const char*>(data + off), fl);
            off += fl;
            uint16_t weight = rbxb_u16(data + off);
            uint8_t style = data[off + 2];
            off += 3;
            lua_pushnumber(L, static_cast<double>(weight));
            lua_pushnumber(L, static_cast<double>(style));
            lua_call(L, 3, 1);
            return true;
        }
        case RBXB_FACES:
        case RBXB_AXES:
            if (off + 1 > len) return false;
            lua_pushnumber(L, static_cast<double>(data[off++]));
            return true;
        case RBXB_ENUM_ITEM: {
            if (off + 8 > len) return false;
            uint32_t ename_id = rbxb_u32(data + off);
            uint32_t eval = rbxb_u32(data + off + 4);
            off += 8;
            if (ename_id < strs.size() && strs[ename_id] == "Material" && eval <= 0x7fffffffu) {
                lua_getfield(L, ctors_idx, "materialById");
                lua_rawgeti(L, -1, static_cast<int>(eval));
                lua_remove(L, -2);
                if (!lua_isnil(L, -1)) return true;
                lua_pop(L, 1);
            }
            lua_getfield(L, ctors_idx, "Enum");
            if (ename_id < strs.size()) {
                lua_getfield(L, -1, strs[ename_id].c_str());
                lua_remove(L, -2);
                // Return EnumItem table keyed by numeric value fallback
                char buf[32];
                snprintf(buf, sizeof(buf), "Value%u", eval);
                lua_getfield(L, -1, buf);
                lua_remove(L, -2);
            } else {
                lua_pop(L, 1);
                lua_pushnumber(L, static_cast<double>(eval));
            }
            return true;
        }
        default:
            return false;
    }
}

} // namespace

static std::string xml_decode_entities(const char* s, size_t len) {
    if (len >= 12 && memcmp(s, "<![CDATA[", 9) == 0 && len >= 12 && memcmp(s + len - 3, "]]>", 3) == 0) {
        return std::string(s + 9, len - 12);
    }
    std::string out;
    out.reserve(len);
    size_t i = 0;
    while (i < len) {
        if (s[i] == '&') {
            const char* semi = static_cast<const char*>(memchr(s + i + 1, ';', std::min<size_t>(16, len - i - 1)));
            if (semi) {
                size_t elen = static_cast<size_t>(semi - (s + i + 1));
                const char* ent = s + i + 1;
                if (elen == 2 && memcmp(ent, "lt", 2) == 0) { out.push_back('<'); i += 4; continue; }
                if (elen == 2 && memcmp(ent, "gt", 2) == 0) { out.push_back('>'); i += 4; continue; }
                if (elen == 3 && memcmp(ent, "amp", 3) == 0) { out.push_back('&'); i += 5; continue; }
                if (elen == 4 && memcmp(ent, "quot", 4) == 0) { out.push_back('"'); i += 6; continue; }
                if (elen == 4 && memcmp(ent, "apos", 4) == 0) { out.push_back('\''); i += 6; continue; }
                if (elen >= 2 && ent[0] == '#') {
                    unsigned long cp = 0;
                    if (ent[1] == 'x' || ent[1] == 'X') {
                        cp = strtoul(std::string(ent + 2, elen - 2).c_str(), nullptr, 16);
                    } else {
                        cp = strtoul(std::string(ent + 1, elen - 1).c_str(), nullptr, 10);
                    }
                    if (cp < 0x80) {
                        out.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else if (cp < 0x10000) {
                        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else if (cp < 0x110000) {
                        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                    i += elen + 2;
                    continue;
                }
            }
        }
        out.push_back(s[i++]);
    }
    return out;
}

static std::string xml_get_attr(const char* tag, size_t len, const char* attr) {
    size_t alen = strlen(attr);
    size_t i = 0;
    while (i + alen + 2 < len) {
        if ((i == 0 || isspace(static_cast<unsigned char>(tag[i - 1]))) &&
            memcmp(tag + i, attr, alen) == 0 && tag[i + alen] == '=') {
            char q = tag[i + alen + 1];
            if (q == '"' || q == '\'') {
                size_t start = i + alen + 2;
                const char* end = static_cast<const char*>(memchr(tag + start, q, len - start));
                if (end) return xml_decode_entities(tag + start, static_cast<size_t>(end - (tag + start)));
            }
        }
        i++;
    }
    return "";
}

static std::string xml_b64_decode(const char* s, size_t len) {
    static const int8_t kTab[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    };
    std::string out;
    out.reserve((len * 3) / 4);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == '=') break;
        int8_t v = kTab[c];
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 0xFFu));
        }
    }
    return out;
}

static bool xml_child_text(const char* body, size_t len, const char* child_tag, std::string& out) {
    std::string open = std::string("<") + child_tag;
    std::string close = std::string("</") + child_tag + ">";
    size_t pos = 0;
    while (pos < len) {
        const char* lt = static_cast<const char*>(memchr(body + pos, '<', len - pos));
        if (!lt) break;
        size_t off = static_cast<size_t>(lt - body);
        if (off + open.size() < len && memcmp(body + off, open.c_str(), open.size()) == 0) {
            char next = body[off + open.size()];
            if (next == '>') {
                size_t vstart = off + open.size() + 1;
                const char* end = strstr(body + vstart, close.c_str());
                // Bound search within len
                if (end && len >= close.size() && static_cast<size_t>(end - body) <= len - close.size()) {
                    out = xml_decode_entities(body + vstart, static_cast<size_t>(end - (body + vstart)));
                    return true;
                }
                return false;
            } else if (next == '/' && off + open.size() + 1 < len && body[off + open.size() + 1] == '>') {
                out.clear();
                return true;
            }
        }
        pos = off + 1;
    }
    return false;
}

static double xml_child_num(const char* body, size_t len, const char* child_tag, double fallback = 0.0) {
    std::string t;
    if (!xml_child_text(body, len, child_tag, t) || t.empty()) return fallback;
    char* end = nullptr;
    double v = strtod(t.c_str(), &end);
    return (end != t.c_str()) ? v : fallback;
}

static void xml_orient_matrix(uint8_t oid, float m[9]) {
    static const float nx[6] = { 1, 0, 0, -1, 0, 0 };
    static const float ny[6] = { 0, 1, 0, 0, -1, 0 };
    static const float nz[6] = { 0, 0, 1, 0, 0, -1 };
    if (oid >= 1 && oid <= 36) {
        int idx = oid - 1;
        int ri = idx / 6;
        int ui = idx % 6;
        float rx = nx[ri], ry = ny[ri], rz = nz[ri];
        float ux = nx[ui], uy = ny[ui], uz = nz[ui];
        float zx = ry * uz - rz * uy;
        float zy = rz * ux - rx * uz;
        float zz = rx * uy - ry * ux;
        m[0] = rx; m[1] = ux; m[2] = zx;
        m[3] = ry; m[4] = uy; m[5] = zy;
        m[6] = rz; m[7] = uz; m[8] = zz;
    } else {
        m[0] = 1; m[1] = 0; m[2] = 0;
        m[3] = 0; m[4] = 1; m[5] = 0;
        m[6] = 0; m[7] = 0; m[8] = 1;
    }
}

static void xml_set_wire_type(lua_State* L, int inst_idx, const std::string& pname, int tag) {
    lua_pushliteral(L, "_wireTypes");
    lua_rawget(L, inst_idx);
    if (lua_isnil(L, -1)) {
        lua_pop(L, 1);
        lua_createtable(L, 0, 4);
        lua_pushliteral(L, "_wireTypes");
        lua_pushvalue(L, -2);
        lua_rawset(L, inst_idx);
    }
    lua_pushlstring(L, pname.data(), pname.size());
    lua_pushinteger(L, tag);
    lua_rawset(L, -3);
    lua_pop(L, 1);
}

static void xml_parse_attributes_blob(lua_State* L, int inst_idx, int ctors_idx, const std::string& blob) {
    const uint8_t* b = reinterpret_cast<const uint8_t*>(blob.data());
    size_t n = blob.size();
    if (n < 4) return;
    uint32_t count = rbxb_u32(b);
    size_t pos = 4;
    lua_pushliteral(L, "_attrs");
    lua_rawget(L, inst_idx);
    int attrs_idx = lua_gettop(L);
    for (uint32_t a = 0; a < count; ++a) {
        if (pos + 4 > n) break;
        uint32_t klen = rbxb_u32(b + pos);
        pos += 4;
        if (pos + klen + 1 > n) break;
        std::string key(reinterpret_cast<const char*>(b + pos), klen);
        pos += klen;
        uint8_t tid = b[pos++];
        bool pushed = false;
        if (tid == 0x02) {
            if (pos + 4 > n) break;
            uint32_t vlen = rbxb_u32(b + pos); pos += 4;
            if (pos + vlen > n) break;
            lua_pushlstring(L, reinterpret_cast<const char*>(b + pos), vlen);
            pos += vlen;
            pushed = true;
        } else if (tid == 0x03) {
            if (pos + 1 > n) break;
            lua_pushboolean(L, b[pos++] != 0);
            pushed = true;
        } else if (tid == 0x05) {
            if (pos + 4 > n) break;
            lua_pushnumber(L, static_cast<double>(rbxb_f32(b + pos)));
            pos += 4;
            pushed = true;
        } else if (tid == 0x06) {
            if (pos + 8 > n) break;
            lua_pushnumber(L, rbxb_f64(b + pos));
            pos += 8;
            pushed = true;
        } else if (tid == 0x09) {
            if (pos + 8 > n) break;
            lua_getfield(L, ctors_idx, "newUDim");
            lua_pushnumber(L, rbxb_f32(b + pos));
            lua_pushinteger(L, rbxb_i32(b + pos + 4));
            pos += 8;
            lua_call(L, 2, 1);
            pushed = true;
        } else if (tid == 0x0A) {
            if (pos + 16 > n) break;
            lua_getfield(L, ctors_idx, "newUDim2");
            lua_pushnumber(L, rbxb_f32(b + pos));
            lua_pushinteger(L, rbxb_i32(b + pos + 4));
            lua_pushnumber(L, rbxb_f32(b + pos + 8));
            lua_pushinteger(L, rbxb_i32(b + pos + 12));
            pos += 16;
            lua_call(L, 4, 1);
            pushed = true;
        } else if (tid == 0x0E) {
            if (pos + 4 > n) break;
            lua_getfield(L, ctors_idx, "newBrickColor");
            lua_pushinteger(L, rbxb_u32(b + pos));
            pos += 4;
            lua_call(L, 1, 1);
            pushed = true;
        } else if (tid == 0x0F) {
            if (pos + 12 > n) break;
            lua_getfield(L, ctors_idx, "newColor3");
            lua_pushnumber(L, rbxb_f32(b + pos));
            lua_pushnumber(L, rbxb_f32(b + pos + 4));
            lua_pushnumber(L, rbxb_f32(b + pos + 8));
            pos += 12;
            lua_call(L, 3, 1);
            pushed = true;
        } else if (tid == 0x10) {
            if (pos + 8 > n) break;
            lua_getfield(L, ctors_idx, "newVector2");
            lua_pushnumber(L, rbxb_f32(b + pos));
            lua_pushnumber(L, rbxb_f32(b + pos + 4));
            pos += 8;
            lua_call(L, 2, 1);
            pushed = true;
        } else if (tid == 0x11) {
            if (pos + 12 > n) break;
            lua_getfield(L, ctors_idx, "newVector3");
            lua_pushnumber(L, rbxb_f32(b + pos));
            lua_pushnumber(L, rbxb_f32(b + pos + 4));
            lua_pushnumber(L, rbxb_f32(b + pos + 8));
            pos += 12;
            lua_call(L, 3, 1);
            pushed = true;
        } else if (tid == 0x14) {
            if (pos + 13 > n) break;
            float x = rbxb_f32(b + pos), y = rbxb_f32(b + pos + 4), z = rbxb_f32(b + pos + 8);
            uint8_t oid = b[pos + 12];
            pos += 13;
            float m[9];
            if (oid == 0) {
                if (pos + 36 > n) break;
                for (int k = 0; k < 9; ++k) m[k] = rbxb_f32(b + pos + k * 4);
                pos += 36;
            } else {
                xml_orient_matrix(oid, m);
            }
            lua_getfield(L, ctors_idx, "mkCFrame");
            lua_pushnumber(L, x); lua_pushnumber(L, y); lua_pushnumber(L, z);
            for (int k = 0; k < 9; ++k) lua_pushnumber(L, m[k]);
            lua_call(L, 12, 1);
            pushed = true;
        } else if (tid == 0x15) {
            if (pos + 4 > n) break;
            uint32_t elen = rbxb_u32(b + pos); pos += 4;
            if (pos + elen + 4 > n) break;
            std::string ename(reinterpret_cast<const char*>(b + pos), elen);
            pos += elen;
            uint32_t eval = rbxb_u32(b + pos); pos += 4;
            lua_getfield(L, ctors_idx, "Enum");
            lua_getfield(L, -1, ename.c_str());
            lua_getfield(L, -1, "GetEnumItems");
            lua_pushvalue(L, -2);
            lua_call(L, 1, 1);
            bool found = false;
            int nitems = lua_objlen(L, -1);
            for (int ei = 1; ei <= nitems; ++ei) {
                lua_rawgeti(L, -1, ei);
                lua_getfield(L, -1, "Value");
                if (lua_isnumber(L, -1) && static_cast<uint32_t>(lua_tonumber(L, -1)) == eval) {
                    lua_pop(L, 1);
                    lua_replace(L, -4);
                    lua_pop(L, 2);
                    found = true;
                    break;
                }
                lua_pop(L, 2);
            }
            if (!found) {
                lua_pop(L, 3);
                lua_pushinteger(L, eval);
            }
            pushed = true;
        } else if (tid == 0x17) {
            if (pos + 4 > n) break;
            uint32_t kc = rbxb_u32(b + pos); pos += 4;
            if (pos + kc * 12 > n) break;
            lua_getfield(L, ctors_idx, "newNumberSequence");
            lua_createtable(L, static_cast<int>(kc), 0);
            lua_getfield(L, ctors_idx, "newNSK");
            for (uint32_t k = 0; k < kc; ++k) {
                float env = rbxb_f32(b + pos);
                float t = rbxb_f32(b + pos + 4);
                float v = rbxb_f32(b + pos + 8);
                pos += 12;
                lua_pushvalue(L, -1);
                lua_pushnumber(L, t); lua_pushnumber(L, v); lua_pushnumber(L, env);
                lua_call(L, 3, 1);
                lua_rawseti(L, -3, static_cast<int>(k + 1));
            }
            lua_pop(L, 1);
            lua_call(L, 1, 1);
            pushed = true;
        } else if (tid == 0x19) {
            if (pos + 4 > n) break;
            uint32_t kc = rbxb_u32(b + pos); pos += 4;
            if (pos + kc * 20 > n) break;
            lua_getfield(L, ctors_idx, "newColorSequence");
            lua_createtable(L, static_cast<int>(kc), 0);
            lua_getfield(L, ctors_idx, "newCSK");
            lua_getfield(L, ctors_idx, "newColor3");
            for (uint32_t k = 0; k < kc; ++k) {
                float t = rbxb_f32(b + pos + 4);
                float r = rbxb_f32(b + pos + 8);
                float g = rbxb_f32(b + pos + 12);
                float bl = rbxb_f32(b + pos + 16);
                pos += 20;
                lua_pushvalue(L, -2);
                lua_pushnumber(L, t);
                lua_pushvalue(L, -3);
                lua_pushnumber(L, r); lua_pushnumber(L, g); lua_pushnumber(L, bl);
                lua_call(L, 3, 1);
                lua_call(L, 2, 1);
                lua_rawseti(L, -4, static_cast<int>(k + 1));
            }
            lua_pop(L, 2);
            lua_call(L, 1, 1);
            pushed = true;
        } else if (tid == 0x1B) {
            if (pos + 8 > n) break;
            lua_getfield(L, ctors_idx, "newNumberRange");
            lua_pushnumber(L, rbxb_f32(b + pos));
            lua_pushnumber(L, rbxb_f32(b + pos + 4));
            pos += 8;
            lua_call(L, 2, 1);
            pushed = true;
        } else if (tid == 0x1C) {
            if (pos + 16 > n) break;
            lua_getfield(L, ctors_idx, "newRect");
            lua_pushnumber(L, rbxb_f32(b + pos));
            lua_pushnumber(L, rbxb_f32(b + pos + 4));
            lua_pushnumber(L, rbxb_f32(b + pos + 8));
            lua_pushnumber(L, rbxb_f32(b + pos + 12));
            pos += 16;
            lua_call(L, 4, 1);
            pushed = true;
        } else {
            break;
        }
        if (pushed) {
            lua_setfield(L, attrs_idx, key.c_str());
        }
    }
    lua_pop(L, 1);
}

int lb_rbxlx_deserialize_lua(lua_State* L) {
    size_t xml_len = 0;
    const char* xml = luaL_checklstring(L, 1, &xml_len);
    bool as_place = lua_toboolean(L, 2) != 0;
    luaL_checktype(L, 3, LUA_TTABLE);
    int ctors_idx = 3;

    lua_createtable(L, 16, 0);
    int roots_idx = lua_gettop(L);
    int root_n = 0;

    lua_newtable(L);
    int ref_map_idx = lua_gettop(L); // referent string -> Instance

    lua_getfield(L, ctors_idx, "newInstance");
    int new_inst_idx = lua_gettop(L);
    lua_getfield(L, ctors_idx, "setParent");
    int set_parent_idx = lua_gettop(L);

    struct PendingRef { int inst_ref; std::string prop; std::string target; };
    std::vector<PendingRef> pending_refs;
    std::vector<int> stack; // Lua registry refs for active Items

    bool in_props = false;
    size_t pos = 0;
    while (pos < xml_len) {
        const char* lt_ptr = static_cast<const char*>(memchr(xml + pos, '<', xml_len - pos));
        if (!lt_ptr) break;
        size_t lt = static_cast<size_t>(lt_ptr - xml);
        // Handle XML comments and CDATA outside tags
        if (lt + 4 <= xml_len && memcmp(xml + lt, "<!--", 4) == 0) {
            const char* end = strstr(xml + lt + 4, "-->");
            pos = end ? static_cast<size_t>(end - xml) + 3 : xml_len;
            continue;
        }
        if (lt + 2 <= xml_len && memcmp(xml + lt, "<?", 2) == 0) {
            const char* end = strstr(xml + lt + 2, "?>");
            pos = end ? static_cast<size_t>(end - xml) + 2 : xml_len;
            continue;
        }
        if (lt + 9 <= xml_len && memcmp(xml + lt, "<![CDATA[", 9) == 0) {
            const char* end = strstr(xml + lt + 9, "]]>");
            pos = end ? static_cast<size_t>(end - xml) + 3 : xml_len;
            continue;
        }
        const char* gt_ptr = static_cast<const char*>(memchr(xml + lt + 1, '>', xml_len - lt - 1));
        if (!gt_ptr) break;
        size_t gt = static_cast<size_t>(gt_ptr - xml);
        const char* tag_s = xml + lt + 1;
        size_t tag_len = gt - (lt + 1);
        pos = gt + 1;
        if (tag_len == 0) continue;

        bool self_closing = (tag_s[tag_len - 1] == '/');
        if (self_closing) tag_len--;

        size_t name_len = 0;
        while (name_len < tag_len && !isspace(static_cast<unsigned char>(tag_s[name_len]))) name_len++;
        std::string tname(tag_s, name_len);

        if (tname == "Item") {
            std::string cls = xml_get_attr(tag_s, tag_len, "class");
            if (cls.empty()) cls = "Folder";
            std::string ref = xml_get_attr(tag_s, tag_len, "referent");
            lua_pushvalue(L, new_inst_idx);
            lua_pushlstring(L, cls.data(), cls.size());
            lua_call(L, 1, 1);
            int inst_abs = lua_gettop(L);
            if (cls == "Part") {
                // Roblox XML omits Part.shape when it equals the default Block (1).
                lua_pushliteral(L, "_props");
                lua_rawget(L, inst_abs);
                lua_pushinteger(L, 1);
                lua_setfield(L, -2, "shape");
                lua_pop(L, 1);
                xml_set_wire_type(L, inst_abs, "shape", RBXB_ENUM);
            }
            if (!ref.empty()) {
                lua_pushvalue(L, inst_abs);
                lua_setfield(L, ref_map_idx, ref.c_str());
            }
            if (!stack.empty()) {
                lua_pushvalue(L, set_parent_idx);
                lua_pushvalue(L, inst_abs);
                lua_rawgeti(L, LUA_REGISTRYINDEX, stack.back());
                lua_call(L, 2, 0);
            } else {
                lua_pushvalue(L, inst_abs);
                lua_rawseti(L, roots_idx, ++root_n);
            }
            if (!self_closing) {
                int r = lua_ref(L, inst_abs);
                stack.push_back(r);
            }
            lua_pop(L, 1);
            continue;
        }
        if (tname == "/Item") {
            if (!stack.empty()) {
                lua_unref(L, stack.back());
                stack.pop_back();
            }
            in_props = false;
            continue;
        }
        if (tname == "Properties") {
            if (!self_closing) in_props = true;
            continue;
        }
        if (tname == "/Properties") {
            in_props = false;
            continue;
        }
        if (!in_props || stack.empty()) continue;

        std::string pname = xml_get_attr(tag_s, tag_len, "name");
        const char* body_ptr = xml + pos;
        size_t body_len = 0;
        if (!self_closing) {
            std::string close_tag = "</" + tname + ">";
            const char* cptr = body_ptr;
            size_t rem = xml_len - pos;
            while (rem >= close_tag.size()) {
                const char* found = static_cast<const char*>(memchr(cptr, '<', rem));
                if (!found) break;
                size_t foff = static_cast<size_t>(found - xml);
                if (foff + 9 <= xml_len && memcmp(found, "<![CDATA[", 9) == 0) {
                    const char* ce = strstr(found + 9, "]]>");
                    if (!ce) break;
                    cptr = ce + 3;
                    rem = xml_len - static_cast<size_t>(cptr - xml);
                    continue;
                }
                if (static_cast<size_t>(xml_len - foff) >= close_tag.size() &&
                    memcmp(found, close_tag.c_str(), close_tag.size()) == 0) {
                    body_len = static_cast<size_t>(found - body_ptr);
                    pos = foff + close_tag.size();
                    break;
                }
                cptr = found + 1;
                rem = xml_len - static_cast<size_t>(cptr - xml);
            }
        }
        if (pname.empty()) continue;

        lua_rawgeti(L, LUA_REGISTRYINDEX, stack.back());
        int inst_abs = lua_gettop(L);

        if (pname == "Name") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            lua_pushlstring(L, val.data(), val.size());
            lua_setfield(L, inst_abs, "_name");
            lua_pop(L, 1);
            continue;
        }
        if (tname == "BinaryString") {
            std::string raw = xml_b64_decode(body_ptr, body_len);
            if (pname == "AttributesSerialize") {
                if (!raw.empty()) xml_parse_attributes_blob(L, inst_abs, ctors_idx, raw);
            } else if (pname == "Tags") {
                if (!raw.empty()) {
                    lua_pushliteral(L, "_tags");
                    lua_rawget(L, inst_abs);
                    size_t ts = 0;
                    while (ts <= raw.size()) {
                        size_t nul = raw.find('\0', ts);
                        std::string tg = (nul == std::string::npos) ? raw.substr(ts) : raw.substr(ts, nul - ts);
                        if (!tg.empty()) {
                            lua_pushboolean(L, 1);
                            lua_setfield(L, -2, tg.c_str());
                        }
                        if (nul == std::string::npos) break;
                        ts = nul + 1;
                    }
                    lua_pop(L, 1);
                }
            } else {
                lua_pushliteral(L, "_props");
                lua_rawget(L, inst_abs);
                lua_pushlstring(L, raw.data(), raw.size());
                lua_setfield(L, -2, pname.c_str());
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            continue;
        }
        if (tname == "Ref") {
            std::string target = xml_decode_entities(body_ptr, body_len);
            if (!target.empty() && target != "null") {
                lua_pushvalue(L, inst_abs);
                int iref = lua_ref(L, -1);
                pending_refs.push_back(PendingRef{ iref, pname, target });
            }
            lua_pop(L, 1);
            continue;
        }

        // Map wire aliases to match rbxl_binary.blood
        std::string prop_key = pname;
        if (pname == "Color3uint8") prop_key = "Color";
        else if (pname == "size") prop_key = "Size";

        bool has_val = false;
        if (tname == "string" || tname == "ProtectedString" || tname == "SharedString") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            lua_pushlstring(L, val.data(), val.size());
            has_val = true;
        } else if (tname == "bool") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            lua_pushboolean(L, val == "true");
            has_val = true;
        } else if (tname == "int") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            lua_pushnumber(L, static_cast<double>(strtol(val.c_str(), nullptr, 10)));
            xml_set_wire_type(L, inst_abs, prop_key, RBXB_I32);
            has_val = true;
        } else if (tname == "int64") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            lua_pushnumber(L, static_cast<double>(strtoll(val.c_str(), nullptr, 10)));
            xml_set_wire_type(L, inst_abs, prop_key, RBXB_I64);
            has_val = true;
        } else if (tname == "float") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            lua_pushnumber(L, static_cast<double>(strtof(val.c_str(), nullptr)));
            xml_set_wire_type(L, inst_abs, prop_key, RBXB_F32);
            has_val = true;
        } else if (tname == "double") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            lua_pushnumber(L, strtod(val.c_str(), nullptr));
            xml_set_wire_type(L, inst_abs, prop_key, RBXB_F64);
            has_val = true;
        } else if (tname == "token") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            unsigned long tv = strtoul(val.c_str(), nullptr, 10);
            xml_set_wire_type(L, inst_abs, prop_key, RBXB_ENUM);
            if (prop_key == "Material" && tv <= 0x7fffffffUL) {
                lua_getfield(L, ctors_idx, "materialById");
                lua_rawgeti(L, -1, static_cast<int>(tv));
                lua_remove(L, -2);
                if (lua_isnil(L, -1)) {
                    lua_pop(L, 1);
                    lua_pushnumber(L, static_cast<double>(tv));
                }
            } else {
                lua_pushnumber(L, static_cast<double>(tv));
            }
            has_val = true;
        } else if (tname == "Color3uint8") {
            std::string val = xml_decode_entities(body_ptr, body_len);
            unsigned long c = strtoul(val.c_str(), nullptr, 10);
            lua_getfield(L, ctors_idx, "newColor3");
            lua_pushnumber(L, static_cast<double>((c >> 16) & 0xFFu) / 255.0);
            lua_pushnumber(L, static_cast<double>((c >> 8) & 0xFFu) / 255.0);
            lua_pushnumber(L, static_cast<double>(c & 0xFFu) / 255.0);
            lua_call(L, 3, 1);
            has_val = true;
        } else if (tname == "Color3") {
            double r, g, b;
            std::string tmp;
            if (xml_child_text(body_ptr, body_len, "R", tmp)) {
                r = strtod(tmp.c_str(), nullptr);
                g = xml_child_num(body_ptr, body_len, "G");
                b = xml_child_num(body_ptr, body_len, "B");
            } else {
                std::string val = xml_decode_entities(body_ptr, body_len);
                unsigned long c = strtoul(val.c_str(), nullptr, 10);
                r = static_cast<double>((c >> 16) & 0xFFu) / 255.0;
                g = static_cast<double>((c >> 8) & 0xFFu) / 255.0;
                b = static_cast<double>(c & 0xFFu) / 255.0;
            }
            lua_getfield(L, ctors_idx, "newColor3");
            lua_pushnumber(L, r); lua_pushnumber(L, g); lua_pushnumber(L, b);
            lua_call(L, 3, 1);
            has_val = true;
        } else if (tname == "Vector2") {
            lua_getfield(L, ctors_idx, "newVector2");
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "X"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "Y"));
            lua_call(L, 2, 1);
            has_val = true;
        } else if (tname == "Vector3") {
            lua_getfield(L, ctors_idx, "newVector3");
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "X"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "Y"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "Z"));
            lua_call(L, 3, 1);
            has_val = true;
        } else if (tname == "CoordinateFrame") {
            lua_getfield(L, ctors_idx, "mkCFrame");
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "X"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "Y"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "Z"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R00", 1.0));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R01"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R02"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R10"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R11", 1.0));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R12"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R20"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R21"));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "R22", 1.0));
            lua_call(L, 12, 1);
            has_val = true;
        } else if (tname == "ContentId") {
            std::string uri;
            if (xml_child_text(body_ptr, body_len, "url", uri) || xml_child_text(body_ptr, body_len, "uri", uri)) {
                lua_pushlstring(L, uri.data(), uri.size());
            } else if (xml_child_text(body_ptr, body_len, "null", uri)) {
                lua_pushliteral(L, "");
            } else {
                std::string raw = xml_decode_entities(body_ptr, body_len);
                size_t s = 0, e = raw.size();
                while (s < e && isspace(static_cast<unsigned char>(raw[s]))) s++;
                while (e > s && isspace(static_cast<unsigned char>(raw[e - 1]))) e--;
                lua_pushlstring(L, raw.data() + s, e - s);
            }
            has_val = true;
        } else if (tname == "Content") {
            std::string uri;
            if ((xml_child_text(body_ptr, body_len, "url", uri) || xml_child_text(body_ptr, body_len, "uri", uri)) && !uri.empty()) {
                lua_pushlstring(L, uri.data(), uri.size());
                xml_set_wire_type(L, inst_abs, prop_key, RBXB_CONTENT_URI);
            } else {
                lua_pushliteral(L, "");
                xml_set_wire_type(L, inst_abs, prop_key, RBXB_CONTENT_NONE);
            }
            has_val = true;
        } else if (tname == "UDim") {
            lua_getfield(L, ctors_idx, "newUDim");
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "S"));
            lua_pushinteger(L, static_cast<int>(xml_child_num(body_ptr, body_len, "O")));
            lua_call(L, 2, 1);
            has_val = true;
        } else if (tname == "UDim2") {
            lua_getfield(L, ctors_idx, "newUDim2");
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "XS"));
            lua_pushinteger(L, static_cast<int>(xml_child_num(body_ptr, body_len, "XO")));
            lua_pushnumber(L, xml_child_num(body_ptr, body_len, "YS"));
            lua_pushinteger(L, static_cast<int>(xml_child_num(body_ptr, body_len, "YO")));
            lua_call(L, 4, 1);
            has_val = true;
        }

        if (has_val) {
            lua_pushliteral(L, "_props");
            lua_rawget(L, inst_abs);
            lua_pushlstring(L, prop_key.data(), prop_key.size());
            lua_pushvalue(L, -3);
            lua_rawset(L, -3);
            if (prop_key == "CFrame" && tname == "CoordinateFrame") {
                int val_idx = lua_gettop(L) - 1;
                lua_getfield(L, ctors_idx, "newVector3");
                lua_getfield(L, val_idx, "X");
                lua_getfield(L, val_idx, "Y");
                lua_getfield(L, val_idx, "Z");
                lua_call(L, 3, 1);
                lua_setfield(L, -2, "Position");
            }
            lua_pop(L, 2); // _props, val
        }
        lua_pop(L, 1); // inst
    }

    for (int r : stack) lua_unref(L, r);
    for (const auto& pr : pending_refs) {
        lua_getfield(L, ref_map_idx, pr.target.c_str());
        if (!lua_isnil(L, -1)) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, pr.inst_ref);
            lua_pushliteral(L, "_props");
            lua_rawget(L, -1);
            lua_pushvalue(L, -3);
            lua_setfield(L, -2, pr.prop.c_str());
            lua_pop(L, 2);
        }
        lua_pop(L, 1);
        lua_unref(L, pr.inst_ref);
    }

    if (as_place) {
        lua_getfield(L, ctors_idx, "newInstance");
        lua_pushliteral(L, "DataModel");
        lua_call(L, 1, 1);
        int dm_idx = lua_gettop(L);
        lua_pushliteral(L, "DataModel");
        lua_setfield(L, dm_idx, "_name");
        for (int r = 1; r <= root_n; ++r) {
            lua_pushvalue(L, set_parent_idx);
            lua_rawgeti(L, roots_idx, r);
            lua_pushvalue(L, dm_idx);
            lua_call(L, 2, 0);
        }
        return 1;
    }
    lua_pushvalue(L, roots_idx);
    return 1;
}

int lb_rbxl_deserialize_lua(lua_State* L) {
    size_t in_len = 0;
    const uint8_t* in_ptr = nullptr;
    if (lua_isbuffer(L, 1)) {
        in_ptr = static_cast<const uint8_t*>(lua_tobuffer(L, 1, &in_len));
    } else {
        in_ptr = reinterpret_cast<const uint8_t*>(luaL_checklstring(L, 1, &in_len));
    }
    bool as_place = lua_toboolean(L, 2) != 0;
    luaL_checktype(L, 3, LUA_TTABLE);
    int ctors_idx = 3;

    std::string wire;
    if (host_call(LB_OP_RBXL_DESERIALIZE, in_ptr, in_len, wire) != 0) {
        luaL_error(L, "%s", wire.c_str());
        return 0;
    }

    const uint8_t* d = reinterpret_cast<const uint8_t*>(wire.data());
    size_t n = wire.size();
    if (n < 28 || memcmp(d, "RBXB", 4) != 0 || rbxb_u32(d + 4) != 1) {
        luaL_error(L, "Invalid RBXB wire buffer from binary deserializer");
        return 0;
    }

    uint32_t str_count = rbxb_u32(d + 8);
    uint32_t inst_count = rbxb_u32(d + 12);
    uint32_t prop_count = rbxb_u32(d + 16);
    uint32_t attr_count = rbxb_u32(d + 20);
    uint32_t tag_count = rbxb_u32(d + 24);
    size_t off = 28;

    std::vector<std::string> strs;
    strs.reserve(str_count);
    for (uint32_t i = 0; i < str_count; ++i) {
        if (off + 4 > n) {
            luaL_error(L, "Truncated RBXB string table");
            return 0;
        }
        uint32_t sl = rbxb_u32(d + off);
        off += 4;
        if (off + sl > n) {
            luaL_error(L, "Truncated RBXB string entry");
            return 0;
        }
        strs.emplace_back(reinterpret_cast<const char*>(d + off), sl);
        off += sl;
    }

    // Create all Instance objects and store them in a Lua table [1..inst_count].
    lua_createtable(L, static_cast<int>(inst_count), 0);
    int inst_tbl_idx = lua_gettop(L);
    std::vector<int32_t> parent_idxs;
    parent_idxs.reserve(inst_count);

    lua_getfield(L, ctors_idx, "newInstance");
    int new_inst_idx = lua_gettop(L);

    for (uint32_t i = 0; i < inst_count; ++i) {
        if (off + 16 > n) {
            luaL_error(L, "Truncated RBXB instance table");
            return 0;
        }
        // int32_t referent = rbxb_i32(d + off);
        int32_t pidx = rbxb_i32(d + off + 4);
        uint32_t cname_id = rbxb_u32(d + off + 8);
        uint32_t name_id = rbxb_u32(d + off + 12);
        off += 16;
        parent_idxs.push_back(pidx);

        lua_pushvalue(L, new_inst_idx);
        const std::string& cname = cname_id < strs.size() ? strs[cname_id] : strs[0];
        lua_pushlstring(L, cname.data(), cname.size());
        lua_call(L, 1, 1);

        if (name_id < strs.size()) {
            const std::string& nm = strs[name_id];
            lua_pushlstring(L, nm.data(), nm.size());
            lua_setfield(L, -2, "_name");
        }
        lua_rawseti(L, inst_tbl_idx, static_cast<int>(i + 1));
    }
    lua_pop(L, 1); // pop newInstance

    // Parent tree linking + collect roots
    lua_createtable(L, 16, 0);
    int roots_idx = lua_gettop(L);
    int root_n = 0;
    lua_getfield(L, ctors_idx, "setParent");
    int set_parent_idx = lua_gettop(L);

    for (uint32_t i = 0; i < inst_count; ++i) {
        int32_t pidx = parent_idxs[i];
        if (pidx >= 0 && static_cast<uint32_t>(pidx) < inst_count) {
            lua_pushvalue(L, set_parent_idx);
            lua_rawgeti(L, inst_tbl_idx, static_cast<int>(i + 1));
            lua_rawgeti(L, inst_tbl_idx, pidx + 1);
            lua_call(L, 2, 0);
        } else {
            lua_rawgeti(L, inst_tbl_idx, static_cast<int>(i + 1));
            lua_rawseti(L, roots_idx, ++root_n);
        }
    }
    lua_pop(L, 1); // pop setParent

    // Hydrate properties (via direct _props write + BasePart CFrame/Position sync)
    for (uint32_t i = 0; i < prop_count; ++i) {
        if (off + 9 > n) {
            luaL_error(L, "Truncated RBXB property header");
            return 0;
        }
        uint32_t inst_i = rbxb_u32(d + off);
        uint32_t pname_id = rbxb_u32(d + off + 4);
        uint8_t tag = d[off + 8];
        off += 9;

        if (!rbxb_push_value(L, tag, d, n, off, ctors_idx, inst_tbl_idx, strs)) {
            luaL_error(L, "Malformed RBXB property value (tag=%u)", static_cast<unsigned>(tag));
            return 0;
        }
        if (inst_i < inst_count && pname_id < strs.size()) {
            const std::string& pname = strs[pname_id];
            lua_rawgeti(L, inst_tbl_idx, static_cast<int>(inst_i + 1));
            const int inst = lua_gettop(L);
            if (tag == RBXB_ENUM && pname == "Material") {
                const double id = lua_tonumber(L, inst - 1);
                if (id <= 0x7fffffff) {
                    lua_getfield(L, ctors_idx, "materialById");
                    lua_rawgeti(L, -1, static_cast<int>(id));
                    lua_remove(L, -2);
                    if (lua_isnil(L, -1)) lua_pop(L, 1);
                    else lua_replace(L, inst - 1);
                }
            }
            // Luau maps several wire types to one value. Preserve provenance so
            // whole floats, tokens and Content survive a deserialize/save cycle.
            if (tag == RBXB_ENUM || tag == RBXB_F32 || tag == RBXB_F64 ||
                tag == RBXB_CONTENT_NONE || tag == RBXB_CONTENT_URI || tag == RBXB_CONTENT_REF) {
                lua_pushliteral(L, "_wireTypes");
                lua_rawget(L, inst);
                if (lua_isnil(L, -1)) {
                    lua_pop(L, 1);
                    lua_createtable(L, 0, 4);
                    lua_pushliteral(L, "_wireTypes");
                    lua_pushvalue(L, -2);
                    lua_rawset(L, inst);
                }
                lua_pushlstring(L, pname.data(), pname.size());
                lua_pushinteger(L, tag);
                lua_rawset(L, -3);
                lua_pop(L, 1);
            }
            lua_pushliteral(L, "_props");
            lua_rawget(L, inst);
            lua_pushlstring(L, pname.data(), pname.size());
            lua_pushvalue(L, -4); // value
            lua_rawset(L, -3);
            // Keep Position synced when binary CFrame is hydrated directly
            if (pname == "CFrame" && tag == RBXB_CFRAME) {
                int val_idx = lua_gettop(L) - 2; // stack: [..., value, inst, _props]
                lua_getfield(L, ctors_idx, "newVector3");
                lua_getfield(L, val_idx, "X");
                lua_getfield(L, val_idx, "Y");
                lua_getfield(L, val_idx, "Z");
                lua_call(L, 3, 1);
                lua_setfield(L, -2, "Position");
            } else if ((tag == RBXB_CONTENT_NONE || tag == RBXB_CONTENT_URI || tag == RBXB_CONTENT_REF) &&
                       (pname == "MeshContent" || pname == "TextureContent")) {
                // Keep legacy MeshPart MeshId/TextureID synced with hydrated Content
                lua_pushliteral(L, "_className");
                lua_rawget(L, inst);
                const bool is_mp = lua_isstring(L, -1) && strcmp(lua_tostring(L, -1), "MeshPart") == 0;
                lua_pop(L, 1);
                if (is_mp) {
                    const char* legacy = (pname == "MeshContent") ? "MeshId" : "TextureID";
                    if (tag == RBXB_CONTENT_URI) {
                        lua_pushvalue(L, inst - 1);
                    } else {
                        lua_pushliteral(L, "");
                    }
                    lua_setfield(L, -2, legacy);
                }
            }
            lua_pop(L, 3); // _props, inst, value
        } else {
            lua_pop(L, 1);
        }
    }

    // Hydrate attributes
    for (uint32_t i = 0; i < attr_count; ++i) {
        if (off + 9 > n) {
            luaL_error(L, "Truncated RBXB attribute header");
            return 0;
        }
        uint32_t inst_i = rbxb_u32(d + off);
        uint32_t key_id = rbxb_u32(d + off + 4);
        uint8_t tag = d[off + 8];
        off += 9;

        if (!rbxb_push_value(L, tag, d, n, off, ctors_idx, inst_tbl_idx, strs)) {
            luaL_error(L, "Malformed RBXB attribute value (tag=%u)", static_cast<unsigned>(tag));
            return 0;
        }
        if (inst_i < inst_count && key_id < strs.size()) {
            const std::string& key = strs[key_id];
            lua_rawgeti(L, inst_tbl_idx, static_cast<int>(inst_i + 1));
            lua_pushliteral(L, "_attrs");
            lua_rawget(L, -2);
            lua_pushlstring(L, key.data(), key.size());
            lua_pushvalue(L, -4);
            lua_rawset(L, -3);
            lua_pop(L, 3);
        } else {
            lua_pop(L, 1);
        }
    }

    // Hydrate tags
    for (uint32_t i = 0; i < tag_count; ++i) {
        if (off + 8 > n) {
            luaL_error(L, "Truncated RBXB tag entry");
            return 0;
        }
        uint32_t inst_i = rbxb_u32(d + off);
        uint32_t tag_id = rbxb_u32(d + off + 4);
        off += 8;
        if (inst_i < inst_count && tag_id < strs.size()) {
            const std::string& t = strs[tag_id];
            lua_rawgeti(L, inst_tbl_idx, static_cast<int>(inst_i + 1));
            lua_pushliteral(L, "_tags");
            lua_rawget(L, -2);
            lua_pushlstring(L, t.data(), t.size());
            lua_pushboolean(L, 1);
            lua_rawset(L, -3);
            lua_pop(L, 2);
        }
    }

    if (as_place) {
        lua_getfield(L, ctors_idx, "newInstance");
        lua_pushliteral(L, "DataModel");
        lua_call(L, 1, 1);
        int dm_idx = lua_gettop(L);
        lua_pushliteral(L, "DataModel");
        lua_setfield(L, dm_idx, "_name");
        lua_getfield(L, ctors_idx, "setParent");
        int sp_idx = lua_gettop(L);
        for (int r = 1; r <= root_n; ++r) {
            lua_pushvalue(L, sp_idx);
            lua_rawgeti(L, roots_idx, r);
            lua_pushvalue(L, dm_idx);
            lua_call(L, 2, 0);
        }
        lua_pop(L, 1); // pop setParent
        return 1; // DataModel
    }

    return 1; // roots table
}

// ---------------------------------------------------------------------------
// RBXB v1 Serializer (Lua Instance tree -> [is_place:u8, "RBXB" v1] -> Blood)
// ---------------------------------------------------------------------------
namespace {

static inline void rbxb_put_u16(std::string& out, uint16_t v) {
    char b[2] = { static_cast<char>(v & 0xFFu), static_cast<char>((v >> 8) & 0xFFu) };
    out.append(b, 2);
}

static inline void rbxb_put_u32(std::string& out, uint32_t v) {
    append_u32_le(out, v);
}

static inline void rbxb_put_i32(std::string& out, int32_t v) {
    append_u32_le(out, static_cast<uint32_t>(v));
}

static inline void rbxb_put_u64(std::string& out, uint64_t v) {
    rbxb_put_u32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    rbxb_put_u32(out, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
}

static inline void rbxb_put_i64(std::string& out, int64_t v) {
    rbxb_put_u64(out, static_cast<uint64_t>(v));
}

static inline void rbxb_put_f32(std::string& out, float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, 4);
    rbxb_put_u32(out, bits);
}

static inline void rbxb_put_f64(std::string& out, double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, 8);
    rbxb_put_u64(out, bits);
}

struct RbxbInterner {
    std::vector<std::string> strs;
    std::unordered_map<std::string, uint32_t> map;

    uint32_t intern(const std::string& s) {
        auto it = map.find(s);
        if (it != map.end()) return it->second;
        uint32_t id = static_cast<uint32_t>(strs.size());
        strs.push_back(s);
        map.emplace(s, id);
        return id;
    }
};

static std::string lua_get_roblox_type(lua_State* L, int idx) {
    if (!lua_istable(L, idx)) return "";
    int abs = lua_absindex(L, idx);
    if (!lua_getmetatable(L, abs)) return "";
    lua_getfield(L, -1, "__type");
    std::string t;
    if (lua_isstring(L, -1)) {
        size_t len = 0;
        const char* s = lua_tolstring(L, -1, &len);
        t.assign(s, len);
    }
    lua_pop(L, 2);
    return t;
}

static double lua_get_num_field(lua_State* L, int tbl_idx, const char* key, double fallback = 0.0) {
    lua_getfield(L, tbl_idx, key);
    double v = lua_isnumber(L, -1) ? lua_tonumber(L, -1) : fallback;
    lua_pop(L, 1);
    return v;
}

static bool rbxb_is_int32_prop(const std::string& pname) {
    return pname == "RootPriority" || pname == "ZIndex" || pname == "LayoutOrder"
        || pname == "BorderSizePixel" || pname == "MaxVisibleGraphemes"
        || pname == "CursorPosition" || pname == "SelectionStart" || pname == "DisplayOrder";
}

static bool rbxb_is_f32_prop(const std::string& pname) {
    return pname == "Transparency" || pname == "Reflectance"
        || pname == "BackgroundTransparency" || pname == "TextTransparency"
        || pname == "TextStrokeTransparency" || pname == "ImageTransparency"
        || pname == "ScrollBarImageTransparency" || pname == "TextSize";
}

static bool rbxb_encode_value(
    lua_State* L,
    int val_idx,
    const std::string& cls_name,
    const std::string& key_name,
    bool is_attr,
    RbxbInterner& intern,
    const std::unordered_map<const void*, uint32_t>& ptr_to_idx,
    std::string& out,
    uint8_t& out_tag,
    int wire_type = RBXB_NIL
) {
    const bool is_content = !is_attr && (
        wire_type == RBXB_CONTENT_NONE || wire_type == RBXB_CONTENT_URI || wire_type == RBXB_CONTENT_REF ||
        (cls_name == "MeshPart" && (key_name == "MeshContent" || key_name == "TextureContent")));
    int abs = lua_absindex(L, val_idx);
    int lt = lua_type(L, abs);
    if (lt == LUA_TBOOLEAN) {
        out_tag = RBXB_BOOL;
        out.push_back(lua_toboolean(L, abs) ? 1 : 0);
        return true;
    }
    if (lt == LUA_TSTRING) {
        size_t len = 0;
        const char* s = lua_tolstring(L, abs, &len);
        if (is_content && len == 0 && wire_type != RBXB_CONTENT_URI) {
            out_tag = RBXB_CONTENT_NONE;
            return true;
        }
        out_tag = is_content ? RBXB_CONTENT_URI : RBXB_STR_RAW;
        rbxb_put_u32(out, static_cast<uint32_t>(len));
        if (len > 0) out.append(s, len);
        return true;
    }
    if (lt == LUA_TNUMBER) {
        double v = lua_tonumber(L, abs);
        if (is_attr) {
            out_tag = RBXB_F64;
            rbxb_put_f64(out, v);
        } else if (wire_type == RBXB_ENUM && v >= 0 && v <= 4294967295.0 && std::floor(v) == v) {
            out_tag = RBXB_ENUM;
            rbxb_put_u32(out, static_cast<uint32_t>(v));
        } else if (wire_type == RBXB_F32 || (cls_name == "Lighting" && key_name == "ClockTime")) {
            out_tag = RBXB_F32;
            rbxb_put_f32(out, static_cast<float>(v));
        } else if (wire_type == RBXB_F64) {
            out_tag = RBXB_F64;
            rbxb_put_f64(out, v);
        } else if (cls_name == "IntValue" && key_name == "Value") {
            out_tag = RBXB_I64;
            rbxb_put_i64(out, static_cast<int64_t>(v));
        } else if (cls_name == "NumberValue" && key_name == "Value") {
            out_tag = RBXB_F64;
            rbxb_put_f64(out, v);
        } else if (rbxb_is_int32_prop(key_name)) {
            out_tag = RBXB_I32;
            rbxb_put_i32(out, static_cast<int32_t>(v));
        } else if (rbxb_is_f32_prop(key_name)) {
            out_tag = RBXB_F32;
            rbxb_put_f32(out, static_cast<float>(v));
        } else if (std::isfinite(v) && std::floor(v) == v && v >= -2147483648.0 && v <= 2147483647.0) {
            out_tag = RBXB_I32;
            rbxb_put_i32(out, static_cast<int32_t>(v));
        } else if (static_cast<double>(static_cast<float>(v)) == v) {
            out_tag = RBXB_F32;
            rbxb_put_f32(out, static_cast<float>(v));
        } else {
            out_tag = RBXB_F64;
            rbxb_put_f64(out, v);
        }
        return true;
    }
    if (lt != LUA_TTABLE) {
        return false;
    }

    std::string rtype = lua_get_roblox_type(L, abs);
    if (rtype == "Vector2") {
        out_tag = RBXB_VEC2;
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "X")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Y")));
        return true;
    }
    if (rtype == "Vector3") {
        out_tag = RBXB_VEC3;
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "X")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Y")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Z")));
        return true;
    }
    if (rtype == "CFrame") {
        out_tag = RBXB_CFRAME;
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "X")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Y")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Z")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r00", 1.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r01", 0.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r02", 0.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r10", 0.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r11", 1.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r12", 0.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r20", 0.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r21", 0.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "_r22", 1.0)));
        return true;
    }
    if (rtype == "Color3") {
        out_tag = RBXB_COLOR3;
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "R")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "G")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "B")));
        return true;
    }
    if (rtype == "UDim") {
        out_tag = RBXB_UDIM;
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Scale")));
        rbxb_put_i32(out, static_cast<int32_t>(lua_get_num_field(L, abs, "Offset")));
        return true;
    }
    if (rtype == "UDim2") {
        out_tag = RBXB_UDIM2;
        lua_getfield(L, abs, "X");
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Scale")));
        rbxb_put_i32(out, static_cast<int32_t>(lua_get_num_field(L, -1, "Offset")));
        lua_pop(L, 1);
        lua_getfield(L, abs, "Y");
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Scale")));
        rbxb_put_i32(out, static_cast<int32_t>(lua_get_num_field(L, -1, "Offset")));
        lua_pop(L, 1);
        return true;
    }
    if (rtype == "BrickColor") {
        out_tag = RBXB_BRICKCOLOR;
        rbxb_put_u32(out, static_cast<uint32_t>(lua_get_num_field(L, abs, "Number", 194.0)));
        return true;
    }
    if (rtype == "EnumItem") {
        uint32_t eval = static_cast<uint32_t>(lua_get_num_field(L, abs, "Value", 0.0));
        if (is_attr) {
            std::string ename;
            lua_getfield(L, abs, "EnumType");
            if (lua_istable(L, -1)) {
                lua_getfield(L, -1, "Name");
                if (lua_isstring(L, -1)) {
                    size_t el = 0;
                    const char* es = lua_tolstring(L, -1, &el);
                    ename.assign(es, el);
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1);
            out_tag = RBXB_ENUM_ITEM;
            rbxb_put_u32(out, intern.intern(ename));
            rbxb_put_u32(out, eval);
        } else {
            out_tag = RBXB_ENUM;
            rbxb_put_u32(out, eval);
        }
        return true;
    }
    if (rtype == "Instance") {
        if (is_attr) return false;
        out_tag = is_content ? RBXB_CONTENT_REF : RBXB_REF;
        const void* ptr = lua_topointer(L, abs);
        auto it = ptr_to_idx.find(ptr);
        rbxb_put_i32(out, it != ptr_to_idx.end() ? static_cast<int32_t>(it->second) : -1);
        return true;
    }
    if (rtype == "NumberRange") {
        out_tag = RBXB_NUMBER_RANGE;
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Min")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Max")));
        return true;
    }
    if (rtype == "Rect") {
        out_tag = RBXB_RECT;
        lua_getfield(L, abs, "Min");
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "X")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Y")));
        lua_pop(L, 1);
        lua_getfield(L, abs, "Max");
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "X")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Y")));
        lua_pop(L, 1);
        return true;
    }
    if (rtype == "Ray") {
        out_tag = RBXB_RAY;
        lua_getfield(L, abs, "Origin");
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "X")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Y")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Z")));
        lua_pop(L, 1);
        lua_getfield(L, abs, "Direction");
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "X")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Y")));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Z")));
        lua_pop(L, 1);
        return true;
    }
    if (rtype == "NumberSequence") {
        out_tag = RBXB_NUMBER_SEQ;
        lua_getfield(L, abs, "Keypoints");
        int kc = lua_istable(L, -1) ? lua_objlen(L, -1) : 0;
        rbxb_put_u32(out, static_cast<uint32_t>(kc));
        for (int i = 1; i <= kc; ++i) {
            lua_rawgeti(L, -1, i);
            rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Time")));
            rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Value")));
            rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Envelope")));
            lua_pop(L, 1);
        }
        lua_pop(L, 1);
        return true;
    }
    if (rtype == "ColorSequence") {
        out_tag = RBXB_COLOR_SEQ;
        lua_getfield(L, abs, "Keypoints");
        int kc = lua_istable(L, -1) ? lua_objlen(L, -1) : 0;
        rbxb_put_u32(out, static_cast<uint32_t>(kc));
        for (int i = 1; i <= kc; ++i) {
            lua_rawgeti(L, -1, i);
            rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "Time")));
            lua_getfield(L, -1, "Value");
            rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "R")));
            rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "G")));
            rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, -1, "B")));
            lua_pop(L, 2);
        }
        lua_pop(L, 1);
        return true;
    }
    if (rtype == "PhysicalProperties") {
        out_tag = RBXB_PHYS_PROPS;
        out.push_back(1);
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Density", 0.7)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Friction", 0.3)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "Elasticity", 0.5)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "FrictionWeight", 1.0)));
        rbxb_put_f32(out, static_cast<float>(lua_get_num_field(L, abs, "ElasticityWeight", 1.0)));
        return true;
    }
    if (rtype == "Font") {
        out_tag = RBXB_FONT;
        std::string fam;
        lua_getfield(L, abs, "Family");
        if (lua_isstring(L, -1)) {
            size_t fl = 0;
            const char* fs = lua_tolstring(L, -1, &fl);
            fam.assign(fs, fl);
        }
        lua_pop(L, 1);
        uint16_t weight = 400;
        lua_getfield(L, abs, "Weight");
        if (lua_isnumber(L, -1)) weight = static_cast<uint16_t>(lua_tonumber(L, -1));
        else if (lua_istable(L, -1)) weight = static_cast<uint16_t>(lua_get_num_field(L, -1, "Value", 400.0));
        lua_pop(L, 1);
        uint8_t style = 0;
        lua_getfield(L, abs, "Style");
        if (lua_isnumber(L, -1)) style = static_cast<uint8_t>(lua_tonumber(L, -1));
        else if (lua_istable(L, -1)) style = static_cast<uint8_t>(lua_get_num_field(L, -1, "Value", 0.0));
        lua_pop(L, 1);
        rbxb_put_u32(out, static_cast<uint32_t>(fam.size()));
        out.append(fam);
        rbxb_put_u16(out, weight);
        out.push_back(style);
        return true;
    }
    return false;
}

struct SerInstRec {
    int32_t parent_idx;
    uint32_t class_name_id;
    uint32_t name_str_id;
    std::string class_name;
};

static void rbxb_collect_tree(
    lua_State* L,
    int inst_idx,
    int32_t parent_idx,
    int insts_tbl_idx,
    RbxbInterner& intern,
    std::unordered_map<const void*, uint32_t>& ptr_to_idx,
    std::vector<SerInstRec>& recs
) {
    if (!lua_istable(L, inst_idx)) return;
    int abs = lua_absindex(L, inst_idx);
    const void* ptr = lua_topointer(L, abs);
    if (ptr_to_idx.find(ptr) != ptr_to_idx.end()) return;

    uint32_t my_idx = static_cast<uint32_t>(recs.size());
    ptr_to_idx.emplace(ptr, my_idx);

    std::string cls = "Instance";
    lua_pushliteral(L, "_className");
    lua_rawget(L, abs);
    if (lua_isstring(L, -1)) {
        size_t l = 0;
        const char* s = lua_tolstring(L, -1, &l);
        cls.assign(s, l);
    }
    lua_pop(L, 1);

    std::string nm = cls;
    lua_pushliteral(L, "_name");
    lua_rawget(L, abs);
    if (lua_isstring(L, -1)) {
        size_t l = 0;
        const char* s = lua_tolstring(L, -1, &l);
        nm.assign(s, l);
    }
    lua_pop(L, 1);

    recs.push_back(SerInstRec{
        parent_idx,
        intern.intern(cls),
        intern.intern(nm),
        cls,
    });
    lua_pushvalue(L, abs);
    lua_rawseti(L, insts_tbl_idx, static_cast<int>(my_idx + 1));

    lua_pushliteral(L, "_children");
    lua_rawget(L, abs);
    if (lua_istable(L, -1)) {
        int ch_abs = lua_gettop(L);
        int n = lua_objlen(L, ch_abs);
        for (int i = 1; i <= n; ++i) {
            lua_rawgeti(L, ch_abs, i);
            rbxb_collect_tree(L, -1, static_cast<int32_t>(my_idx), insts_tbl_idx, intern, ptr_to_idx, recs);
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);
}

} // namespace

int lb_rbxl_serialize_lua(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    bool is_place = lua_toboolean(L, 2) != 0;

    RbxbInterner intern;
    std::unordered_map<const void*, uint32_t> ptr_to_idx;
    std::vector<SerInstRec> recs;

    lua_newtable(L);
    int insts_tbl_idx = lua_gettop(L);

    int root_n = lua_objlen(L, 1);
    for (int i = 1; i <= root_n; ++i) {
        lua_rawgeti(L, 1, i);
        rbxb_collect_tree(L, -1, -1, insts_tbl_idx, intern, ptr_to_idx, recs);
        lua_pop(L, 1);
    }

    std::string props_buf;
    std::string attrs_buf;
    std::string tags_buf;
    uint32_t prop_count = 0;
    uint32_t attr_count = 0;
    uint32_t tag_count = 0;

    for (uint32_t i = 0; i < static_cast<uint32_t>(recs.size()); ++i) {
        lua_rawgeti(L, insts_tbl_idx, static_cast<int>(i + 1));
        int inst_abs = lua_gettop(L);
        const std::string& cls_name = recs[i].class_name;

        // Properties
        lua_pushliteral(L, "_props");
        lua_rawget(L, inst_abs);
        if (lua_istable(L, -1)) {
            int p_abs = lua_gettop(L);
            std::vector<std::string> keys;
            lua_pushnil(L);
            while (lua_next(L, p_abs) != 0) {
                if (lua_type(L, -2) == LUA_TSTRING) {
                    size_t kl = 0;
                    const char* ks = lua_tolstring(L, -2, &kl);
                    keys.emplace_back(ks, kl);
                }
                lua_pop(L, 1);
            }
            std::sort(keys.begin(), keys.end());
            lua_pushliteral(L, "_wireTypes");
            lua_rawget(L, inst_abs);
            const int wire_types = lua_istable(L, -1) ? lua_gettop(L) : 0;
            for (const auto& k : keys) {
                int wire_type = RBXB_NIL;
                lua_pushlstring(L, k.data(), k.size());
                if (wire_types != 0) {
                    lua_pushvalue(L, -1);
                    lua_rawget(L, wire_types);
                    if (lua_type(L, -1) == LUA_TNUMBER) wire_type = lua_tointeger(L, -1);
                    lua_pop(L, 1);
                }
                lua_rawget(L, p_abs);
                std::string encoded;
                uint8_t tag = RBXB_NIL;
                if (rbxb_encode_value(L, -1, cls_name, k, false, intern, ptr_to_idx, encoded, tag, wire_type)) {
                    uint32_t key_id = intern.intern(k);
                    rbxb_put_u32(props_buf, i);
                    rbxb_put_u32(props_buf, key_id);
                    props_buf.push_back(static_cast<char>(tag));
                    props_buf.append(encoded);
                    prop_count++;
                }
                lua_pop(L, 1);
            }
            lua_pop(L, 1); // _wireTypes
        }
        lua_pop(L, 1);

        // Attributes
        lua_pushliteral(L, "_attrs");
        lua_rawget(L, inst_abs);
        if (lua_istable(L, -1)) {
            int a_abs = lua_gettop(L);
            std::vector<std::string> keys;
            lua_pushnil(L);
            while (lua_next(L, a_abs) != 0) {
                if (lua_type(L, -2) == LUA_TSTRING) {
                    size_t kl = 0;
                    const char* ks = lua_tolstring(L, -2, &kl);
                    keys.emplace_back(ks, kl);
                }
                lua_pop(L, 1);
            }
            std::sort(keys.begin(), keys.end());
            for (const auto& k : keys) {
                lua_pushlstring(L, k.data(), k.size());
                lua_rawget(L, a_abs);
                std::string encoded;
                uint8_t tag = RBXB_NIL;
                if (rbxb_encode_value(L, -1, cls_name, k, true, intern, ptr_to_idx, encoded, tag)) {
                    uint32_t key_id = intern.intern(k);
                    rbxb_put_u32(attrs_buf, i);
                    rbxb_put_u32(attrs_buf, key_id);
                    attrs_buf.push_back(static_cast<char>(tag));
                    attrs_buf.append(encoded);
                    attr_count++;
                }
                lua_pop(L, 1);
            }
        }
        lua_pop(L, 1);

        // Tags
        lua_pushliteral(L, "_tags");
        lua_rawget(L, inst_abs);
        if (lua_istable(L, -1)) {
            int t_abs = lua_gettop(L);
            std::vector<std::string> tnames;
            lua_pushnil(L);
            while (lua_next(L, t_abs) != 0) {
                if (lua_type(L, -2) == LUA_TSTRING && lua_toboolean(L, -1)) {
                    size_t tl = 0;
                    const char* ts = lua_tolstring(L, -2, &tl);
                    tnames.emplace_back(ts, tl);
                }
                lua_pop(L, 1);
            }
            std::sort(tnames.begin(), tnames.end());
            for (const auto& tn : tnames) {
                uint32_t tid = intern.intern(tn);
                rbxb_put_u32(tags_buf, i);
                rbxb_put_u32(tags_buf, tid);
                tag_count++;
            }
        }
        lua_pop(L, 1);

        lua_pop(L, 1); // pop inst
    }

    lua_pop(L, 1); // pop insts_tbl

    std::string packet;
    packet.reserve(64 + intern.strs.size() * 16 + recs.size() * 16
        + props_buf.size() + attrs_buf.size() + tags_buf.size());
    packet.push_back(is_place ? 1 : 0);
    packet.append("RBXB", 4);
    rbxb_put_u32(packet, 1);
    rbxb_put_u32(packet, static_cast<uint32_t>(intern.strs.size()));
    rbxb_put_u32(packet, static_cast<uint32_t>(recs.size()));
    rbxb_put_u32(packet, prop_count);
    rbxb_put_u32(packet, attr_count);
    rbxb_put_u32(packet, tag_count);

    for (const auto& s : intern.strs) {
        rbxb_put_u32(packet, static_cast<uint32_t>(s.size()));
        packet.append(s);
    }
    for (uint32_t i = 0; i < static_cast<uint32_t>(recs.size()); ++i) {
        rbxb_put_i32(packet, static_cast<int32_t>(i));
        rbxb_put_i32(packet, recs[i].parent_idx);
        rbxb_put_u32(packet, recs[i].class_name_id);
        rbxb_put_u32(packet, recs[i].name_str_id);
    }
    packet.append(props_buf);
    packet.append(attrs_buf);
    packet.append(tags_buf);

    std::string bin;
    if (host_call_str(LB_OP_RBXL_SERIALIZE, packet, bin) != 0) {
        luaL_error(L, "%s", bin.c_str());
        return 0;
    }
    lua_pushlstring(L, bin.data(), bin.size());
    return 1;
}
