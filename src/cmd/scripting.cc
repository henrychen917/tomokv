// scripting.cc — EVAL/EVALSHA and the generation-validated SHA1 script cache.
//
// Routing validates the declared KEYS range on IO. Execution is one ordinary task on that shard's
// owner, so Lua and every redis.call handler obey the ownership law without locks around a shard.
// Immutable sources are borrowed from thread-local indexes; misses and mutation lock the store.
#include "command.h"
#include "slowlog.h"
#include "cmdmeta.h"
#include "auth.h"
#include "notify.h"
#include "scripting.h"
#include "script_source_cache.h"
#include "blocking.h"
#include "../base/numeric.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../core/server.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
extern "C" {
#if TOMO_SINGLE_DATABASE || TOMO_STRICT_ENGINE
// The boot-selected variants (and the strict engine) share the Lua implementation, but own their
// C++ contexts, stores and callbacks. Only the primary default TU emits Lua's C symbols.
#include "../../third_party/lua/lua.h"
#include "../../third_party/lua/lauxlib.h"
#include "../../third_party/lua/lualib.h"
#else
#include "../../third_party/lua/lua_amalgamation.c"
// The instruction cap raises past any pending message handler. luaD_pcall restores the
// enclosing handler when its protected call unwinds. Defined once, beside Lua's private state.
void tomo_lua_drop_message_handler(lua_State* state) { state->errfunc = 0; }
// Owner-only change to an existing C closure: cached Lua references retain identity.
void tomo_lua_set_cfunction(lua_State* state, int index, lua_CFunction function) {
    clvalue(index2adr(state, index))->c.f = function;
}
#endif
void tomo_lua_drop_message_handler(lua_State*);
void tomo_lua_set_cfunction(lua_State*, int, lua_CFunction);
int luaopen_cjson(lua_State*);
int luaopen_cmsgpack(lua_State*);
int luaopen_bit(lua_State*);
int luaopen_struct(lua_State*);
#if !TOMO_SINGLE_DATABASE && !TOMO_STRICT_ENGINE
// Keep the small stack rotation at its caller, as in the isolated scripting
// POST. The larger cache must not turn it into an extra VM API round trip.
__attribute__((always_inline)) void lua_insert(lua_State*, int);
#endif
}
#pragma GCC diagnostic pop

// Private Lua source macros must not escape into the surrounding C++ translation unit.
#undef getline
#undef next

namespace tomo {
namespace {

constexpr uint32_t kScriptMaxBytes = 1024 * 1024;
constexpr int kHookInterval = 1000;
constexpr uint32_t kReplyMaxDepth = 32;
// Lua 5.1 raw integer indices and table hints are signed int.
constexpr uint32_t kReplyMaxElements = INT_MAX - 1;

Server* g_script_server = nullptr;
char g_hook_context_key;
char g_eval_chunks_key;

std::atomic<uint64_t> g_compile_hits{0};
std::atomic<uint64_t> g_compile_misses{0};
std::atomic<uint64_t> g_state_rebuilds{0};
std::atomic<uint64_t> g_ro_rejections{0};
// The two counters that make the no-undo contract testable rather than assumed. `effect_writes`
// counts nested Write-flagged commands that answered without an error, i.e. keyspace effects a
// script has already applied. `g_failed_after_effects` counts activations that then FAILED with at
// least one such effect standing — precisely the interleave the deleted undo log used to reverse.
// A regression that never advances the second counter has not exercised the fix at all.

std::atomic<uint64_t> g_failed_after_effects{0};

using namespace scriptcost;

ScriptCache g_scripts;

bool parse_nonnegative(Slice value, uint32_t& result, bool& negative) {
    negative = false;
    if (!value.n) return false;
    uint32_t pos = 0;
    if (value.p[0] == '-') {
        negative = true;
        pos = 1;
    }
    if (pos == value.n) return false;
    uint64_t parsed = 0;
    for (; pos < value.n; pos++) {
        const uint8_t c = static_cast<uint8_t>(value.p[pos]);
        if (c < '0' || c > '9') return false;
        parsed = parsed * 10 + (c - '0');
        if (parsed > UINT32_MAX) return false;
    }
    result = static_cast<uint32_t>(parsed);
    return true;
}

void reply_text_error(Op& op, std::string_view kind, std::string_view detail, bool trim = true) {
    std::string message(kind);
    if (!detail.empty()) {
        message.push_back(' ');
        message.append(detail);
    }
    reply_err(op.sink(), message.data(), message.size(), trim);
}

// A script error already carries its own code word ("ERR ...", "WRONGTYPE ...", "My Error").
void reply_raw_error(Op& op, std::string_view message, bool accounted) {
    // Runtime errors use Redis's safe-SDS path (map without trimming).
    if (accounted)
        reply_err_unaccounted(op.sink(), message.data(), message.size(), false);
    else
        reply_err(op.sink(), message.data(), message.size(), false);
}

std::string clean_error(const char* text, size_t length) {
    const size_t take = std::min<size_t>(length, 2048);
    std::string result;
    result.reserve(take);
    for (size_t i = 0; i < take; i++) {
        const char ch = text[i];
        result.push_back(ch == '\r' || ch == '\n' || ch == '\0' ? ' ' : ch);
    }
    return result;
}

// Redis names the EVAL chunk "@user_script": the '@' tells Lua the name is a source path, so its
// position prefix reads `user_script:1:` rather than `[string "user_script"]:1:`. Byte-for-byte
// compatible error text starts here.
constexpr const char* kEvalChunkName = "@user_script";

enum EvalFlags : uint32_t {
    EvalNoWrites = 1,
    EvalAllowOom = 2,
    EvalAllowStale = 4,
    EvalNoCluster = 8,
    EvalCrossSlot = 16,
    EvalLegacy = 32,
};

// The first line follows the same quoted-token grammar as configuration. Keep
// its newline in the compiled body so Lua's source positions remain exact.
bool eval_header(Slice source, Slice& body, uint32_t& flags, std::string& error) {
    body = source;
    flags = EvalLegacy;
    if (source.n < 2 || source.p[0] != '#' || source.p[1] != '!') return true;
    uint32_t end = 0;
    while (end < source.n && source.p[end] && source.p[end] != '\n') ++end;
    if (end == source.n || source.p[end] != '\n') {
        error = "Invalid script shebang";
        return false;
    }
    std::vector<std::string> tokens;
    const std::string header(source.p, end);
    if (!cfg_split_args(header.c_str(), tokens) || tokens.empty()) {
        error = "Invalid engine in script shebang";
        return false;
    }
    if (tokens[0] != "#!lua") {
        error = "Unexpected engine in script shebang: " +
                clean_error(tokens[0].c_str(), std::strlen(tokens[0].c_str()));
        return false;
    }
    flags = 0;
    static constexpr const char* names[] = {"no-writes", "allow-oom", "allow-stale", "no-cluster",
                                            "allow-cross-slot-keys"};
    for (size_t i = 1; i < tokens.size(); ++i) {
        const std::string& token = tokens[i];
        if (!token.starts_with("flags=")) {
            error = "Unknown lua shebang option: " +
                    clean_error(token.c_str(), std::strlen(token.c_str()));
            return false;
        }
        if (token.size() == 6) continue;
        size_t first = 6;
        do {
            size_t last = token.find(',', first);
            if (last == std::string::npos) last = token.size();
            const std::string flag = token.substr(first, last - first);
            uint32_t bit = 0;
            for (uint32_t j = 0; j < std::size(names); ++j)
                if (flag == names[j]) bit = 1u << j;
            if (!bit) {
                error = "Unexpected flag in script shebang: " +
                        clean_error(flag.c_str(), std::strlen(flag.c_str()));
                return false;
            }
            flags |= bit;
            first = last + 1;
        } while (first <= token.size());
    }
    body = Slice(source.p + end, source.n - end);
    return true;
}

bool validate_source(Slice source, std::string& error, uint32_t& flags, uint32_t& offset) {
    if (source.n > kScriptMaxBytes) {
        error = "script exceeds the 1 MiB limit";
        return false;
    }
    if (source.n && static_cast<uint8_t>(source.p[0]) == 0x1b) {
        error = "Error compiling script (new function): binary chunks are not allowed";
        return false;
    }
    Slice body;
    if (!eval_header(source, body, flags, error)) return false;
    offset = static_cast<uint32_t>(body.p - source.p);
    lua_State* state = luaL_newstate();
    if (!state) {
        error = "out of memory";
        return false;
    }
    const int status = luaL_loadbuffer(state, body.p, body.n, kEvalChunkName);
    if (status != 0) {
        size_t length = 0;
        const char* detail = lua_tolstring(state, -1, &length);
        error = "Error compiling script (new function): " +
                clean_error(detail ? detail : "compile error", detail ? length : 13);
    }
    lua_close(state);
    return status == 0;
}

// THERE IS NO UNDO LOG, IN EITHER ATOMIC MODE — AND THAT IS THE SEMANTICS, NOT A GAP.
//
// v1 kept a deep pre-image of every declared key while `--atomic 1` was on and restored it when the
// activation failed. Redis has never undone a script's partial effects,
// so an activation that wrote and then raised diverged from the oracle the moment atomics were
// enabled, and the divergence was a LOST WRITE: the restore republished a superseded value over a
// committed one, or erased the key outright when the script had just created it. It also could not
// be made correct in place -- `capture()` read through FlatStore::find(), which resolves at the
// current MVCC read cut, while `rollback()` wrote through the raw erase/insert pair, which does not.
// A read-only activation reads at its pinned program-order cut, so the "original" it captured could
// already be a superseded version — restoring it published a stale value over a newer committed one
// and left any live pending record naming an object the restore had freed.
//
// A script is still externally indivisible: it is one task on one owner, and the single-owner law
// keeps every other task out for its whole duration. Isolation never needed the undo log; only
// failure-atomicity did, and Redis does not offer failure-atomicity.
class ScriptEvictionGuard {
public:
    // Unconditional, so the two atomic modes cannot disagree about what a script observes. Redis
    // does not evict inside an activation either: the OOM decision is taken once, when the script
    // starts. Two plain stores on a cold path; the GET/SET path never reaches here.
    explicit ScriptEvictionGuard(Shard& shard) : store_(&shard.store()) {
        previous_ = store_->script_suspend_eviction();
    }
    ~ScriptEvictionGuard() { store_->script_restore_eviction(previous_); }
    ScriptEvictionGuard(const ScriptEvictionGuard&) = delete;
    ScriptEvictionGuard& operator=(const ScriptEvictionGuard&) = delete;

private:
    FlatStore* store_ = nullptr;
    MaxmemoryPolicy previous_ = MaxmemoryPolicy::NoEviction;
};

struct ScriptContext {
    Shard* shard = nullptr;
    Op* parent = nullptr;
    uint32_t key_first = 0;
    uint32_t key_count = 0;
    uint64_t started_ns = 0;
    uint64_t busy_pass_ns = 0;
    uint32_t worker = 128;
    uint32_t call_index = 0;
    bool killed = false;
    uint8_t script_resp = 2;
    // Set per call from the handler variant that entered (clean vs notify registry row). The
    // sandbox closures are built once per persistent state, so notify-variance is a runtime flag
    // here rather than a template parameter — one predictable test per nested call.
    bool notify = false;
    // EVAL_RO / EVALSHA_RO / FCALL_RO, and any function carrying the no-writes flag. Checked at
    // the redis.call dispatch site against the command row's Write bit.
    bool readonly = false;
    bool oom_at_start = false;
    bool write_dirty = false;
    // A writable activation already admitted to execution survives a later disk
    // error. Read-only metadata (including PFCOUNT) must not arm that admission.
    bool persistence_write_started = false;
    // Nested Write-flagged commands that answered without an error: the keyspace effects this
    // activation has already applied and which a failure must NOT reverse.
    uint32_t effect_writes = 0;
    // Filled by the pcall message handler: the first Lua frame's line at the point of the error.
    // Redis reports it in the " ... on @user_script:<line>." tail.
    int error_line = 0;
    uint8_t* cross_access = nullptr;
    uint32_t cross_access_count = 0;
    // Only the armed script context initializes/reads this member. The anonymous
    // union leaves it untouched in an unarmed aggregate initialization.
    union {
        uint32_t monitor_multi_order;
    };
    lua_State* hook_root = nullptr; // bound to the actual protected-call state before hooks
    // Library bodies only (script_pcall_library): monotonic deadline, zero for every other
    // activation, which therefore never reads the clock for it.
    uint64_t load_deadline_ns = 0;
    bool load_timeout = false;
    // H1 candidate: this activation is counted in the process-wide busy word.
    bool global_busy = false;
    bool global_function = false;
    // Long KEYS lists only (mark_declared_indexed): this activation's key in the thread's
    // declared-key index cache; zero until a nested call needs it.
    uint64_t declared_index_id = 0;
};

// Persistent per-thread engine. Building luaL_newstate + the sandbox + recompiling the source on
// EVERY call measured 53.8k EVALSHA/s at p50 18.9 ms against vanilla redis's 550k/s (~18 µs of
// per-call construction). Scripts execute on shard-owner executors, so one state per thread needs
// no locks: sandbox and compiled chunks are built once; a call rebinds only the context slot and
// the KEYS/ARGV tables. The sandbox closures capture a pointer to `current` (stable for the life
// of the state), never a per-call context address.
struct LuaEngine {
    lua_State* state = nullptr;
    ScriptContext* current = nullptr;  // per-call slot; closures and the hook read through this
    uint64_t flush_generation = 0;     // mirrors g_script_flushes when the state was (re)built
    // Compiled EVAL chunks use immutable metadata addresses as their Lua keys.
    // Retain private/concurrently flushed entries until this chunk table clears,
    // so allocator address reuse can never select a different script's closure.
    std::vector<ScriptSourceRef> compiled_sources;
    ~LuaEngine() {
        if (state) lua_close(state);
    }
};
// EVAL and FUNCTION have different immutable APIs and mutable helper state.
// Allocate either VM lazily; selecting a call never rebuilds or rebinds globals.
thread_local LuaEngine t_lua_engine;
thread_local LuaEngine t_function_engine;
// POD TLS needs no initialization guard on a readonly activation. The EVAL
// interpreter binds this stable slot once, before any cached closure can run.
thread_local ScriptContext** t_eval_context_slot = nullptr;
struct ScriptCrossBinding {
    Op* op = nullptr;
    uint8_t* access = nullptr;
    uint32_t count = 0;
};
thread_local ScriptCrossBinding t_script_cross;
thread_local Op* t_busy_carrier = nullptr;
thread_local void* t_busy_context = nullptr;
thread_local ScriptBusyPass t_busy_pass = nullptr;
thread_local uint32_t t_script_worker = 128; // bound once at physical worker entry
thread_local uint64_t t_script_publication = 0; // owner-only ABA prevention, even with a coarse clock
thread_local const bool* t_script_memory_admission = nullptr;
std::atomic<uint64_t> g_script_flushes{0};

ScriptContext* lua_context(lua_State* state) {
    lua_pushlightuserdata(state, &g_hook_context_key);
    lua_gettable(state, LUA_REGISTRYINDEX);
    auto* slot = static_cast<ScriptContext**>(lua_touserdata(state, -1));
    lua_pop(state, 1);
    return slot ? *slot : nullptr;
}

int redis_call(lua_State* state);
int redis_pcall(lua_State* state);
int redis_call_guarded(lua_State* state);
int redis_pcall_guarded(lua_State* state);

// Only hooked activations change dispatch. Mutating the closure itself also reaches
// locals/coroutines that cached redis.call before the first count hook.
void script_kill_dispatch(lua_State* state, bool guarded) {
    lua_getfield(state, LUA_REGISTRYINDEX, "tomo_eval_redis");
    lua_getfield(state, -1, "call");
    tomo_lua_set_cfunction(state, -1, guarded ? redis_call_guarded : redis_call);
    lua_pop(state, 1);
    lua_getfield(state, -1, "pcall");
    tomo_lua_set_cfunction(state, -1, guarded ? redis_pcall_guarded : redis_pcall);
    lua_pop(state, 2);
}

// H1 candidate: the activation leaves the process-wide busy word where it unpublishes (root
// return hook, error/kill path).
inline void script_busy_global_end(ScriptContext& context) {
    if (__builtin_expect(context.global_busy, false)) {
        context.global_busy = false;
        g_script_server->script_busy_leave(context.global_function);
    }
}

// Cold: runs once per long FCALL/FCALL_RO, at its first count hook, so FUNCTION STATS on any
// thread can name the busy function and its command as Redis does.
__attribute__((noinline, cold)) void script_publish_running_command(uint32_t worker, uint64_t start,
                                                                   const Op& op) {
    std::vector<std::string> argv;
    try {
        argv.reserve(op.argc());
        for (uint32_t i = 0; i < op.argc(); ++i) argv.emplace_back(op.arg(i).p, op.arg(i).n);
    } catch (const std::bad_alloc&) {
        argv.clear();  // FUNCTION STATS then reports no running function
    }
    g_script_server->script_publish_running(worker, start, std::move(argv));
}

void instruction_hook(lua_State* state, lua_Debug* debug) {
    ScriptContext* context = lua_context(state);
    if (!context) return;
    if (debug->event == LUA_HOOKCOUNT) {
        if (!context->started_ns) {
            const uint64_t now = std::max(now_ns() & ~uint64_t(15), t_script_publication + 16);
            t_script_publication = now;
            context->started_ns = now;
            lua_sethook(state, instruction_hook, LUA_MASKCOUNT | LUA_MASKRET, kHookInterval);
            if (state != context->hook_root)
                lua_sethook(context->hook_root, instruction_hook, LUA_MASKCOUNT | LUA_MASKRET, kHookInterval);
            auto* thread = command_local_thread();
            context->worker = t_script_worker < 128 ? t_script_worker : thread ? thread->id()
                : context->shard && g_script_server
                    ? g_script_server->worker_of_shard(context->shard->id()) : 128;
            if (g_script_server) {
                script_kill_dispatch(state, true);
                // Library bodies belong to FUNCTION as well: FUNCTION KILL, not SCRIPT KILL.
                const bool function = !context->parent || function_is_fcall(*context->parent);
                if (function && context->parent)
                    script_publish_running_command(context->worker, now, *context->parent);
                g_script_server->script_publish(context->worker, now, context->write_dirty, function);
            }
        }
        if (g_script_server && context->parent && (t_busy_pass || !context->global_busy)) {
            const uint64_t now = now_ns();
            const int64_t limit = g_script_server->script_time_limit(context->worker);
            const bool past = limit > 0 && now >= context->started_ns &&
                              (now - context->started_ns) / 1000000 >= uint64_t(limit);
            // H1 candidate: Redis answers BUSY to every client from the threshold on
            // (processCommand). Count the busy period once, process-wide; every IO thread then
            // answers like this thread's busy pass. Executor-run bodies read the clock here only
            // until they cross (one read per count hook, every 1,000 VM instructions).
            if (past && !context->global_busy) {
                context->global_busy = true;
                context->global_function = function_is_fcall(*context->parent);
                g_script_server->script_busy_enter(context->global_function);
            }
            if (past && t_busy_pass && now - context->busy_pass_ns >= 1000000) {
                context->busy_pass_ns = now;
                t_busy_pass(t_busy_context, t_busy_carrier ? t_busy_carrier : context->parent,
                            function_is_fcall(*context->parent), context->started_ns);
            }
        }
        if (g_script_server) {
            const bool requested = g_script_server->script_requested(context->worker);
            const bool stopping = context->worker < g_script_server->nthreads() &&
                g_script_server->thread(context->worker).stop_flag().load(std::memory_order_relaxed);
            if (stopping && !requested && !context->killed)
                g_script_server->script_shutdown_unwind(context->worker);
            context->killed |= requested || stopping;
        }
        // Redis checks its library-load deadline from a count hook too (function_lua.c
        // luaEngineLoadHook). Only library bodies set it; others skip this clock read.
        if (__builtin_expect(context->load_deadline_ns != 0, false) &&
            now_ns() >= context->load_deadline_ns)
            context->load_timeout = true;
    } else if ((debug->event == LUA_HOOKRET || debug->event == LUA_HOOKTAILRET) &&
               context->started_ns &&
               state == context->hook_root) {
        lua_Debug caller;
        if (lua_getstack(state, 1, &caller)) return;
        if (g_script_server) {
            script_kill_dispatch(state, false);
            const bool requested = g_script_server->script_unpublish(context->worker);
            context->killed |= requested;
            if (requested) g_script_server->script_killed(context->worker);
            script_busy_global_end(*context);
        }
        context->started_ns = 0;
        if (!context->killed && !context->load_timeout) return;
    } else if (!context->killed && !context->load_timeout) {
        if ((debug->event == LUA_HOOKRET || debug->event == LUA_HOOKTAILRET) &&
            context->started_ns) return;
        // Each Lua thread owns its hook. A coroutine kept by a function library can still carry
        // the line hook of an earlier activation that was killed; count this one normally.
        lua_sethook(state, instruction_hook, LUA_MASKCOUNT, kHookInterval);
        return;
    }
    if (context->killed || context->load_timeout) {
        // pcall, xpcall and coroutine.resume catch an error raised from a COUNT hook, and a loop
        // around them would retry forever. Once a kill is accepted, every later line, loop iteration
        // and call raises again until the activation unwinds, as Redis's luaMaskCountHook does
        // after SCRIPT KILL. No message handler runs: an xpcall handler would otherwise execute
        // with hooks disabled (the raise happens inside this hook) and could loop unbounded.
        // A library-load timeout uses the same terminal line hook, as luaEngineLoadHook does.
        lua_sethook(state, instruction_hook, LUA_MASKLINE, 0);
        tomo_lua_drop_message_handler(state);
        lua_Debug frame;
        if (lua_getstack(state, 0, &frame) && lua_getinfo(state, "l", &frame))
            context->error_line = frame.currentline;
        if (context->killed) luaL_error(state, "Script killed by user with SCRIPT KILL...");
        // Redis raises luaPushError's table: {err = "ERR FUNCTION LOAD timeout"}.
        lua_createtable(state, 0, 1);
        lua_pushliteral(state, "err");
        lua_pushliteral(state, "ERR FUNCTION LOAD timeout");
        lua_rawset(state, -3);
        lua_error(state);
    }
}

// pcall message handler. It must not change the error VALUE (Redis distinguishes a raised table
// with an `err` field from a raised string), so it only records where the throw happened: the
// first frame with a real source line, skipping the C frames of redis.call.
int script_error_handler(lua_State* state) {
    ScriptContext* context = lua_context(state);
    if (context) {
        lua_Debug frame;
        for (int level = 1; level <= 24; level++) {
            if (!lua_getstack(state, level, &frame)) break;
            if (!lua_getinfo(state, "Sl", &frame)) break;
            if (frame.currentline > 0) {
                context->error_line = frame.currentline;
                break;
            }
        }
    }
    return 1;
}

bool command_name_is(const CommandSpec& spec, const char* expected) {
    return std::strcmp(spec.name, expected) == 0;
}


bool script_command_allowed(const CommandSpec& spec, const Op& nested) {
    const uint32_t argc = nested.argc();
    // A workbench retains value encoding but not owner eviction clocks/policy.
    if (spec.script_extended() && command_name_is(spec, "OBJECT") && argc > 1 &&
        (nested.arg(1).eq_icase("idletime") || nested.arg(1).eq_icase("freq"))) return false;
    if (!spec.script_allowed()) return false;
    // These direct handlers accept a variadic key range. Until nested multi-key
    // accounting is implemented, only their one-key form may run.
    if (spec.flags & CmdFlags::MultiShard) return argc == 2;
    return true;
}

bool mark_declared_scan(ScriptContext& context, Slice key, uint8_t bits) {
    bool declared = false;
    for (uint32_t i = 0; i < context.key_count; i++) {
        if (context.parent->arg(context.key_first + i) != key) continue;
        declared = true;
        if (context.cross_access && i < context.cross_access_count) context.cross_access[i] |= bits;
    }
    return declared;
}

// A long KEYS list: every nested call scanned all declared keys (twice for a write), so N
// calls over N declared keys cost O(N^2) byte compares (10,000 keys: 62.6 us per call). Build
// a sorted (byte hash, index) table once per activation instead; duplicates stay marked.
// The table lives in a thread-local cache keyed by a per-activation id, so ScriptContext stays
// trivial and activations with few keys never touch it.
struct DeclaredIndexCache {
    uint64_t id = 0;
    uint64_t next_id = 0;
    std::vector<std::pair<uint64_t, uint32_t>> entries;
};
thread_local DeclaredIndexCache t_declared_index;

__attribute__((noinline)) bool mark_declared_indexed(ScriptContext& context, Slice key, uint8_t bits) {
    auto byte_hash = [](Slice s) { return std::hash<std::string_view>{}(std::string_view(s.p, s.n)); };
    auto& cache = t_declared_index;
    auto& index = cache.entries;
    if (!context.declared_index_id || context.declared_index_id != cache.id) {
        try {
            index.clear();
            index.reserve(context.key_count);
            for (uint32_t i = 0; i < context.key_count; i++)
                index.emplace_back(byte_hash(context.parent->arg(context.key_first + i)), i);
            std::sort(index.begin(), index.end());
        } catch (const std::bad_alloc&) {
            index.clear();
            cache.id = 0;
            return mark_declared_scan(context, key, bits);
        }
        context.declared_index_id = cache.id = ++cache.next_id;
    }
    const uint64_t hash = byte_hash(key);
    bool declared = false;
    for (auto it = std::lower_bound(index.begin(), index.end(), std::pair<uint64_t, uint32_t>{hash, 0});
         it != index.end() && it->first == hash; ++it) {
        const uint32_t i = it->second;
        if (context.parent->arg(context.key_first + i) != key) continue;
        declared = true;
        if (context.cross_access && i < context.cross_access_count) context.cross_access[i] |= bits;
    }
    return declared;
}

bool mark_declared(ScriptContext& context, Slice key, uint8_t bits) {
    // Scripts declare few keys; below this the scan is cheapest and unchanged.
    if (__builtin_expect(context.key_count > 16, false))
        return mark_declared_indexed(context, key, bits);
    return mark_declared_scan(context, key, bits);
}

bool parse_decimal_line(const char* data, size_t size, size_t& pos, int64_t& value) {
    const size_t begin = pos;
    while (pos + 1 < size && !(data[pos] == '\r' && data[pos + 1] == '\n')) pos++;
    if (pos + 1 >= size || pos == begin) return false;
    const auto converted = std::from_chars(data + begin, data + pos, value);
    if (converted.ec != std::errc{} || converted.ptr != data + pos) return false;
    pos += 2;
    return true;
}

bool push_resp_value(lua_State* state, const char* data, size_t size, size_t& pos, uint32_t depth,
                     bool top, bool& server_error, std::string& error) {
    if (pos >= size || depth > kReplyMaxDepth) {
        error = "invalid nested command reply";
        return false;
    }
    const char marker = data[pos++];
    if (marker == '+' || marker == '-') {
        const size_t begin = pos;
        while (pos + 1 < size && !(data[pos] == '\r' && data[pos + 1] == '\n')) pos++;
        if (pos + 1 >= size) {
            error = "invalid nested command reply";
            return false;
        }
        const size_t length = pos - begin;
        pos += 2;
        if (marker == '-' && top) {
            server_error = true;
            error.assign(data + begin, length);
            return true;
        }
        lua_createtable(state, 0, 1);
        lua_pushlstring(state, data + begin, length);
        lua_setfield(state, -2, marker == '+' ? "ok" : "err");
        if (marker == '-') {
            lua_pushboolean(state, 1);
            lua_setfield(state, -2, "ignore_error_stats_update");
        }
        return true;
    }
    if (marker == ':') {
        int64_t value = 0;
        if (!parse_decimal_line(data, size, pos, value)) {
            error = "invalid integer command reply";
            return false;
        }
        lua_pushnumber(state, static_cast<lua_Number>(value));
        return true;
    }
    if (marker == '_') {
        if (pos + 1 >= size || data[pos] != '\r' || data[pos + 1] != '\n') {
            error = "invalid null command reply";
            return false;
        }
        pos += 2;
        lua_pushboolean(state, 0);
        return true;
    }
    if (marker == '#') {
        if (pos + 2 >= size || (data[pos] != 't' && data[pos] != 'f') || data[pos + 1] != '\r' ||
            data[pos + 2] != '\n') {
            error = "invalid boolean command reply";
            return false;
        }
        lua_pushboolean(state, data[pos] == 't');
        pos += 3;
        return true;
    }
    if (marker == ',' || marker == '(') {
        const size_t begin = pos;
        while (pos + 1 < size && !(data[pos] == '\r' && data[pos + 1] == '\n')) pos++;
        if (pos + 1 >= size) {
            error = "invalid scalar command reply";
            return false;
        }
        const size_t length = pos - begin;
        pos += 2;
        lua_createtable(state, 0, 1);
        if (marker == ',') {
            std::string text(data + begin, length);
            char* end = nullptr;
            const double value = std::strtod(text.c_str(), &end);
            if (end != text.c_str() + text.size()) {
                lua_pop(state, 1);
                error = "invalid double command reply";
                return false;
            }
            lua_pushnumber(state, static_cast<lua_Number>(value));
            lua_setfield(state, -2, "double");
        } else {
            lua_pushlstring(state, data + begin, length);
            lua_setfield(state, -2, "big_number");
        }
        return true;
    }
    if (marker == '$') {
        int64_t length = 0;
        if (!parse_decimal_line(data, size, pos, length) || length < -1) {
            error = "invalid bulk command reply";
            return false;
        }
        if (length == -1) {
            lua_pushboolean(state, 0);
            return true;
        }
        if (static_cast<uint64_t>(length) > size - pos ||
            static_cast<uint64_t>(length) + 2 > size - pos || data[pos + length] != '\r' ||
            data[pos + length + 1] != '\n') {
            error = "truncated bulk command reply";
            return false;
        }
        lua_pushlstring(state, data + pos, static_cast<size_t>(length));
        pos += static_cast<size_t>(length) + 2;
        return true;
    }
    if (marker == '=') {
        int64_t length = 0;
        if (!parse_decimal_line(data, size, pos, length) || length < 4 ||
            static_cast<uint64_t>(length) + 2 > size - pos || data[pos + 3] != ':' ||
            data[pos + length] != '\r' || data[pos + length + 1] != '\n') {
            error = "invalid verbatim command reply";
            return false;
        }
        lua_createtable(state, 0, 1);
        lua_createtable(state, 0, 2);
        lua_pushlstring(state, data + pos, 3);
        lua_setfield(state, -2, "format");
        lua_pushlstring(state, data + pos + 4, static_cast<size_t>(length - 4));
        lua_setfield(state, -2, "string");
        lua_setfield(state, -2, "verbatim_string");
        pos += static_cast<size_t>(length) + 2;
        return true;
    }
    if (marker == '*') {
        int64_t count = 0;
        if (!parse_decimal_line(data, size, pos, count) || count < -1 ||
            count > static_cast<int64_t>(kReplyMaxElements)) {
            error = "invalid array command reply";
            return false;
        }
        if (count == -1) {
            lua_pushboolean(state, 0);
            return true;
        }
        lua_createtable(state, static_cast<int>(count), 0);
        for (int64_t i = 0; i < count; i++) {
            bool child_error = false;
            if (!push_resp_value(state, data, size, pos, depth + 1, false, child_error, error))
                return false;
            lua_rawseti(state, -2, static_cast<int>(i + 1));
        }
        return true;
    }
    if (marker == '%' || marker == '~') {
        int64_t count = 0;
        if (!parse_decimal_line(data, size, pos, count) || count < 0 ||
            count > static_cast<int64_t>(kReplyMaxElements)) {
            error = "invalid aggregate command reply";
            return false;
        }
        lua_createtable(state, 0, 1);
        lua_createtable(state, 0, static_cast<int>(count));
        for (int64_t i = 0; i < count; i++) {
            bool child_error = false;
            if (!push_resp_value(state, data, size, pos, depth + 1, false, child_error, error))
                return false;
            if (marker == '%') {
                if (!push_resp_value(state, data, size, pos, depth + 1, false, child_error, error))
                    return false;
            } else {
                lua_pushboolean(state, 1);
            }
            lua_rawset(state, -3);
        }
        lua_setfield(state, -2, marker == '%' ? "map" : "set");
        return true;
    }
    error = "unsupported nested command reply";
    return false;
}

__attribute__((noinline)) void script_monitor_context(ScriptContext& context) {
    const auto* carrier = context.shard->notify_carrier();
    context.monitor_multi_order = carrier && carrier->cmd_name().eq_icase("exec")
                                      ? context.shard->notify_order_base() / 0x10000u
                                      : UINT32_MAX;
}

__attribute__((always_inline)) inline void script_nested_handler(ScriptContext& context, Op& nested,
                                                                 const CommandSpec& spec) {
    if (spec.script_extended() && command_name_is(spec, "TIME")) {
        // All owner handlers use this activation's pinned millisecond cut. Do
        // not sample CLOCK_REALTIME again on either the owner or workbench.
        const uint64_t ms = static_cast<uint64_t>(context.shard->now_ms());
        char seconds[24], micros[24];
        auto sink = nested.sink();
        reply_array_header(sink, 2);
        reply_bulk(sink, Slice(seconds, u64_to_dec(seconds, ms / 1000)));
        reply_bulk(sink, Slice(micros, u64_to_dec(micros, (ms % 1000) * 1000)));
        script_cost_note(4);
        return;
    }
    if (spec.script_extended()) script_cost_note(3);
    spec.handler(*context.shard, nested);
}

// Return whether the command reached its handler; admission errors must not
// produce a MONITOR line. The clean caller discards the result at compile time.
template <bool Guarded = false>
__attribute__((always_inline)) inline bool script_nested_execute(ScriptContext& context, Op& nested,
                                                                 const CommandSpec& spec) {
    const bool logical_write = (spec.flags & CmdFlags::Write) && command_metadata_write(nested);
    Server* server = context.shard->server();
    if (logical_write && !context.persistence_write_started && server &&
        __builtin_expect(server->aof().failed(), false)) {
        server->aof().reply_write_error(nested);
        return false;
    }
    if ((spec.flags & CmdFlags::DenyOom) && context.oom_at_start && !context.write_dirty) {
        reply_maxmemory_oom(nested);
        return false;
    }
    if constexpr (Guarded) {
        if (spec.flags & CmdFlags::Write) {
            if (!g_script_server->script_mark_written(context.worker)) {
                context.killed = true;
                reply_err(nested.sink(), "ERR Script killed by user with SCRIPT KILL...");
                return false;
            }
            // Redis marks dirty after admission and before invoking the write handler.
            // Written is irreversible; later native calls use the original entry points.
            script_kill_dispatch(context.hook_root, false);
        }
    }
    if (spec.flags & CmdFlags::Write) context.write_dirty = true;
    if (logical_write) context.persistence_write_started = true;
    if (__builtin_expect(server && server->latency_tracking(), false)) {
        const uint32_t executor = server->worker_of_shard(context.shard->id());
        LatencyTrackingScriptCall latency(executor, *context.parent, nested);
        script_nested_handler(context, nested, spec);
    } else
        script_nested_handler(context, nested, spec);
    return true;
}

template <bool Guarded = false>
__attribute__((noinline)) void script_nested_notified(ScriptContext& context, Op& nested,
                                                      const CommandSpec& spec, Slice key, bool has_key) {
    notify_execute_source(*context.shard, nested, context.call_index++ * 0x10000u);
    if (script_nested_execute<Guarded>(context, nested, spec)) {
        notify_monitor_script(*context.shard, *context.parent, nested, context.monitor_multi_order);
        // CLIENT TRACKING enrolls the key of each read-only command the script runs. A tracked
        // activation always takes this armed path (the IO selected the notify variant).
        if (has_key && (spec.flags & CmdFlags::Readonly) && !(spec.flags & CmdFlags::Write))
            tracking_note_script_read(*context.parent, key);
    }
    notify_execute_source(*context.shard, *context.parent, 0);
}

template <bool Guarded = false>
int redis_dispatch(lua_State* state, bool protected_call) {
    auto* slot = static_cast<ScriptContext**>(lua_touserdata(state, lua_upvalueindex(1)));
    ScriptContext* context = slot ? *slot : nullptr;
    // Every failure below writes a complete snprintf result before this buffer
    // is consumed. Successful calls need neither its bytes nor a 2 KiB clear.
    char deferred_error[2100];
    bool failed = false;
    bool accounted = false;
    bool admission = false;
    {
        const int argc = lua_gettop(state);
        Op nested;
        if (!context || argc < 1) {
            std::snprintf(deferred_error, sizeof(deferred_error),
                          "ERR Please specify at least one argument for this redis lib call");
            failed = true;
        } else {
            for (int i = 1; i <= argc && !failed; i++) {
                const int type = lua_type(state, i);
                if (type != LUA_TSTRING && type != LUA_TNUMBER) {
                    std::snprintf(
                        deferred_error, sizeof(deferred_error),
                        "ERR Lua redis lib command arguments must be strings or integers");
                    failed = true;
                    break;
                }
                size_t length = 0;
                char number[kDoubleTextMax];
                const char* value;
                if (type == LUA_TNUMBER) {
                    const double n = lua_tonumber(state, i);
                    // Command arguments use the entire signed-64-bit integral
                    // range (including -0 -> 0), unlike RESP double rendering.
                    if (n >= -0x1p63 && n < 0x1p63 && std::trunc(n) == n) {
                        const auto converted =
                            std::to_chars(number, number + sizeof(number), static_cast<int64_t>(n));
                        length = converted.ptr - number;
                    } else if (std::isnan(n) && std::signbit(n)) {
                        std::memcpy(number, "-nan", 4);
                        length = 4;
                    } else
                        length = redis_double_text(number, sizeof(number), n);
                    // Op arguments are borrowed slices. Give each conversion
                    // its own Lua-owned string before reusing the scratch buffer
                    // for the next argument; the VM stack roots it through dispatch.
                    lua_pushlstring(state, number, length);
                    lua_replace(state, i);
                    value = lua_tolstring(state, i, &length);
                } else
                    value = lua_tolstring(state, i, &length);
                if (length > UINT32_MAX ||
                    !nested.push_arg(Slice(value, static_cast<uint32_t>(length)))) {
                    std::snprintf(deferred_error, sizeof(deferred_error), "ERR out of memory");
                    failed = true;
                }
            }
        }

        admission = !failed;
        const CommandSpec* spec = failed ? nullptr : command_lookup(nested.cmd_name());
        if (!failed && (!spec || !command_arity_ok(*spec, nested.argc()))) {
            std::snprintf(deferred_error, sizeof(deferred_error),
                          spec ? "ERR Wrong number of args calling Redis command from script"
                               : "ERR Unknown Redis command called from script");
            failed = true;
        }
        if (!failed && !script_command_allowed(*spec, nested)) {
            std::snprintf(deferred_error, sizeof(deferred_error),
                          "ERR command '%s' is not allowed from scripts", spec->name);
            failed = true;
        }
        // The read-only gate. CommandSpec::flags carries Write on every keyspace mutation
        // (verified against the registry rows, e.g. PERSIST/DEL/SETBIT are Write, TOUCH/EXISTS
        // are Readonly), so this needs no second whitelist.
        if (!failed && context->readonly && (spec->flags & CmdFlags::Write)) {
            std::snprintf(deferred_error, sizeof(deferred_error),
                          "ERR Write commands are not allowed from read-only scripts.");
            g_ro_rejections.fetch_add(1, std::memory_order_relaxed);
            failed = true;
        }
        if (!failed) {
            const uint32_t key_arg = static_cast<uint32_t>(spec->first_key);
            const bool has_key = key_arg > 0 && key_arg < nested.argc();
            nested.db = context->parent->db;
            nested.physical_db = context->parent->physical_db;
            if (has_key) nested.set_arg_namespace(key_arg, nested.physical_db);
            const Slice key = has_key ? nested.arg(key_arg) : Slice{};
            if (has_key && !mark_declared(*context, key, 1)) {
                std::snprintf(deferred_error, sizeof(deferred_error),
                              "ERR Script attempted to access an undeclared key");
                failed = true;
            } else {
                if (context->notify || context->shard->has_watches() ||
                    (spec->flags & CmdFlags::Write))
                    spec = command_notify_variant(spec);
                nested.spec = spec;
                nested.hash = FlatStore::hash_key(key);
                nested.shard = context->shard->id();
                if (context->script_resp == 3) nested.mark_resp3();
                bool modified = false;
                WatchEffectScope effects(*context->shard, modified);
                // PRE already branches on this source-routing flag. Put the
                // complete armed execution behind it, including MONITOR work.
                if (context->notify)
                    script_nested_notified<Guarded>(*context, nested, *spec, key, has_key);
                else
                    script_nested_execute<Guarded>(*context, nested, *spec);
                // A Write row that answered without an error has already changed the keyspace.
                // Nothing later in this activation may reverse it, so record it here: this is the
                // quantity a regression asserts on, not "no exception was thrown".
                if (has_key && (spec->flags & CmdFlags::Write)) {
                    const bool errored =
                        !nested.zc_ptr && nested.reply.size() && nested.reply.data()[0] == '-';
                    // A command can report an error after a partial effect (for
                    // example a later hash-field TTL allocation failure). Keep
                    // that image and its WATCH signal, as for an earlier Lua call.
                    if (!errored || modified) {
                        mark_declared(
                            *context, key,
                            2 | (modified ? kScriptModified : 0) |
                                kScriptFunctionAdmitted);
                        context->effect_writes++;
                        script_cost_note(0);
                    }
                }
                // PFCOUNT is logically readonly but can replace cached-cardinality
                // bytes. Preserve that physical image on the workbench as well.
                if (has_key && (spec->flags & CmdFlags::SnapshotWrite) && modified)
                    mark_declared(*context, key, 2 | kScriptModified | kScriptFunctionAdmitted);
                if (nested.zc_ptr) {
                    try {
                        std::string borrowed(nested.zc_ptr, nested.zc_len);
                        context->shard->store().unborrow(nested.zc_ptr);
                        nested.zc_ptr = nullptr;
                        lua_pushlstring(state, borrowed.data(), borrowed.size());
                    } catch (const std::bad_alloc&) {
                        context->shard->store().unborrow(nested.zc_ptr);
                        nested.zc_ptr = nullptr;
                        std::snprintf(deferred_error, sizeof(deferred_error), "ERR out of memory");
                        failed = true;
                    }
                } else {
                    size_t pos = 0;
                    bool server_error = false;
                    std::string parse_error;
                    if (!push_resp_value(state, nested.reply.data(), nested.reply.size(), pos, 0,
                                         true, server_error, parse_error) ||
                        (!server_error && pos != nested.reply.size())) {
                        std::snprintf(deferred_error, sizeof(deferred_error), "ERR %s",
                                      parse_error.empty() ? "invalid nested command reply"
                                                          : parse_error.c_str());
                        failed = true;
                    } else if (server_error) {
                        accounted = true;
                        const std::string safe =
                            clean_error(parse_error.data(), parse_error.size());
                        std::snprintf(deferred_error, sizeof(deferred_error), "%s", safe.c_str());
                        failed = true;
                    }
                }
            }
        }
    }

    if (!failed) return 1;
    if (admission && !accounted) {
        error_stats_record(deferred_error, std::strlen(deferred_error));
        accounted = true;
    }
    lua_createtable(state, 0, 1);
    lua_pushstring(state, deferred_error);
    lua_setfield(state, -2, "err");
    if (accounted) {
        lua_pushboolean(state, 1);
        lua_setfield(state, -2, "ignore_error_stats_update");
    }
    if (protected_call) return 1;
    // RAISE A TABLE, not a string. Lua prepends `user_script:N: ` to a raised string; Redis's
    // wire error for a failed redis.call has no position prefix (the position appears only in the
    // trailing " ... on @user_script:N." clause), and a table carries none.
    return lua_error(state);
}

int redis_call(lua_State* state) { return redis_dispatch<false>(state, false); }
int redis_call_guarded(lua_State* state) { return redis_dispatch<true>(state, false); }
int redis_pcall(lua_State* state) { return redis_dispatch<false>(state, true); }
int redis_pcall_guarded(lua_State* state) { return redis_dispatch<true>(state, true); }

int redis_setresp(lua_State* state) {
    auto* slot = static_cast<ScriptContext**>(lua_touserdata(state, lua_upvalueindex(1)));
    ScriptContext* context = slot ? *slot : nullptr;
    if (!context) return luaL_error(state, "redis.setresp() called outside a script");
    if (lua_gettop(state) != 1) return luaL_error(state, "redis.setresp() requires one argument.");
    const int version = static_cast<int>(lua_tonumber(state, 1));
    if (!lua_isnumber(state, 1) || (version != 2 && version != 3))
        return luaL_error(state, "RESP version must be 2 or 3.");
    context->script_resp = static_cast<uint8_t>(version);
    return 0;
}

void remove_global(lua_State* state, const char* name) {
    lua_pushnil(state);
    lua_setglobal(state, name);
}

// Unknown reads retain Redis's diagnostic. Writes, including rawset and writes to existing
// fields, are rejected by Lua's readonly-table flag rather than a bypassable __newindex hook.
int protected_global_index(lua_State* state) {
    return luaL_error(state, "Script attempted to access nonexistent global variable '%s'",
                      lua_tostring(state, 2));
}

// Installs `name` into the globals table bypassing the protection metatable; the value to
// install must be on top of the stack.
void set_global_raw(lua_State* state, const char* name) {
    lua_pushvalue(state, LUA_GLOBALSINDEX);
    lua_insert(state, -2);
    lua_pushstring(state, name);
    lua_insert(state, -2);
    const int readonly = lua_isreadonlytable(state, -3);
    lua_enablereadonlytable(state, -3, 0);
    lua_rawset(state, -3);
    lua_enablereadonlytable(state, -1, readonly);
    lua_pop(state, 1);
}

// Freeze every table reachable from the static environment, including metatables. Mark before
// descending so _G's self-reference terminates. Per-call KEYS/ARGV and user-created tables are
// installed later and remain mutable. The vendored VM also checks raw writes and C mutators.
void freeze_table(lua_State* state, int index) {
    if (!lua_istable(state, index) || lua_isreadonlytable(state, index)) return;
    if (index < 0 && index > LUA_REGISTRYINDEX) index = lua_gettop(state) + index + 1;
    lua_enablereadonlytable(state, index, 1);
    lua_pushnil(state);
    while (lua_next(state, index)) {
        freeze_table(state, -2);
        freeze_table(state, -1);
        lua_pop(state, 1);
    }
    if (lua_getmetatable(state, index)) {
        freeze_table(state, -1);
        lua_pop(state, 1);
    }
}

void open_library(lua_State* state, lua_CFunction open, const char* name) {
    lua_pushcfunction(state, open);
    lua_pushstring(state, name);
    lua_call(state, 1, 0);
}

int redis_sha1hex(lua_State* state) {
    if (lua_gettop(state) != 1) {
        lua_createtable(state, 0, 1);
        lua_pushliteral(state, "ERR wrong number of arguments");
        lua_setfield(state, -2, "err");
        return lua_error(state);
    }
    size_t length = 0;
    const char* input = lua_tolstring(state, 1, &length);
    // Redis coerces numbers to strings; other types hash the empty string.
    const std::string digest = sha1_hex(input, length);
    lua_pushlstring(state, digest.data(), digest.size());
    return 1;
}

// Helpers raise tables, preserving Redis's bare C-API message and source tail.
int redis_api_error(lua_State* state, const char* message, bool raise) {
    lua_newtable(state);
    lua_pushstring(state, message);
    lua_setfield(state, -2, "err");
    return raise ? lua_error(state) : 1;
}

int redis_error_reply(lua_State* state) {
    if (lua_gettop(state) != 1 || lua_type(state, 1) != LUA_TSTRING)
        return redis_api_error(state, "ERR wrong number or type of arguments", false);
    // This API uses a C string in Redis (embedded NUL terminates the message).
    const char* begin = lua_tostring(state, 1);
    if (*begin == '-') ++begin;
    const char* space = std::strchr(begin, ' ');
    const char* message = space ? space + 1 : begin;
    const char* end = message + std::strlen(message);
    while (message < end && (*message == '\r' || *message == '\n')) ++message;
    while (end > message && (end[-1] == '\r' || end[-1] == '\n')) --end;
    lua_newtable(state);
    if (space)
        lua_pushlstring(state, begin, space - begin);
    else
        lua_pushliteral(state, "ERR");
    lua_pushliteral(state, " ");
    lua_pushlstring(state, message, end - message);
    lua_concat(state, 3);
    lua_setfield(state, -2, "err");
    return 1;
}

int redis_status_reply(lua_State* state) {
    if (lua_gettop(state) != 1 || lua_type(state, 1) != LUA_TSTRING)
        return redis_api_error(state, "ERR wrong number or type of arguments", false);
    lua_newtable(state);
    lua_pushvalue(state, 1);
    lua_setfield(state, -2, "ok");
    return 1;
}

int redis_log(lua_State* state) {
    const int count = lua_gettop(state);
    if (count < 2)
        return redis_api_error(state, "ERR redis.log() requires two arguments or more.", true);
    if (!lua_isnumber(state, 1))
        return redis_api_error(state, "ERR First argument must be a number (log level).", true);
    const double value = lua_tonumber(state, 1);
    if (!std::isfinite(value) || value <= -1 || value >= 4)
        return redis_api_error(state, "ERR Invalid log level.", true);
    const int level = static_cast<int>(value);
    if (level < 2) return 0;  // The server's default logging threshold is notice.
    flockfile(stderr);
    std::fputs("Lua: ", stderr);
    for (int i = 2; i <= count; ++i) {
        size_t length = 0;
        const char* text = lua_tolstring(state, i, &length);
        if (!text) continue;
        if (i != 2) std::fputc(' ', stderr);
        std::fwrite(text, 1, length, stderr);
    }
    std::fputc('\n', stderr);
    funlockfile(stderr);
    return 0;
}

int redis_replicate_commands(lua_State* state) {
    lua_pushboolean(state, 1);
    return 1;
}

int script_clock(lua_State* state) {
    lua_pushnumber(state, static_cast<double>(std::clock()) / CLOCKS_PER_SEC);
    return 1;
}

// A process-wide POSIX 48-bit LCG matches the oracle's seeded sequence. Only
// explicit Lua draws/seed changes take this mutex; shard ownership is untouched.
std::mutex g_random_mutex;
uint64_t g_random_state = 0x1234abcd330eULL;
int script_random(lua_State* state) {
    double fraction;
    {
        std::lock_guard<std::mutex> lock(g_random_mutex);
        g_random_state = (g_random_state * 0x5deece66dULL + 11) & ((1ULL << 48) - 1);
        fraction = double((g_random_state >> 17) % 0x7fffffff) / 0x7fffffff;
    }
    const int count = lua_gettop(state);
    if (count == 0)
        lua_pushnumber(state, fraction);
    else if (count == 1) {
        const int upper = luaL_checkint(state, 1);
        luaL_argcheck(state, upper >= 1, 1, "interval is empty");
        lua_pushnumber(state, std::floor(fraction * upper) + 1);
    } else if (count == 2) {
        const int lower = luaL_checkint(state, 1), upper = luaL_checkint(state, 2);
        luaL_argcheck(state, lower <= upper, 2, "interval is empty");
        // The reference's interval arithmetic is a 32-bit int on this target.
        // Spell the wrap explicitly instead of invoking signed-overflow UB.
        const int32_t width = static_cast<int32_t>(uint32_t(upper) - uint32_t(lower) + 1);
        lua_pushnumber(state, std::floor(fraction * width) + lower);
    } else
        return luaL_error(state, "wrong number of arguments");
    return 1;
}

int script_randomseed(lua_State* state) {
    const uint32_t seed = static_cast<uint32_t>(luaL_checkint(state, 1));
    std::lock_guard<std::mutex> lock(g_random_mutex);
    g_random_state = (uint64_t(seed) << 16) | 0x330e;
    return 0;
}

// One cold registration seam for both EVAL and FUNCTION. The redis table is on
// top. Its tables and helper tables
// are frozen by the existing sandbox traversal after registration. Keeping this
// seam out of line also permits an exact-layout PRE-behaviour PAD-A control.
__attribute__((noinline, noclone)) void open_helper_libraries(lua_State* state) {
    open_library(state, luaopen_cjson, "cjson");
    // Redis has separate EVAL and FUNCTION interpreters. CJSON is the helper
    // with mutable C-backed configuration; preserve that separation even though
    // this executor shares a VM. User-created cjson.new() instances stay private.
    lua_getglobal(state, "cjson");
    lua_pushvalue(state, -1);
    lua_setfield(state, LUA_REGISTRYINDEX, "tomo_eval_cjson");
    lua_getfield(state, -1, "new");
    lua_call(state, 0, 1);
    freeze_table(state, -1);
    lua_setfield(state, LUA_REGISTRYINDEX, "tomo_function_cjson");
    lua_pop(state, 1);
    open_library(state, luaopen_struct, "struct");
    open_library(state, luaopen_cmsgpack, "cmsgpack");
    open_library(state, luaopen_bit, "bit");
    lua_pushcfunction(state, redis_sha1hex);
    lua_setfield(state, -2, "sha1hex");
}

void select_cjson_environment(lua_State* state, bool function) {
    lua_getfield(state, LUA_REGISTRYINDEX, function ? "tomo_function_cjson" : "tomo_eval_cjson");
    if (lua_isnil(state, -1))
        lua_pop(state, 1);  // PRE-behaviour PAD-A has no helpers.
    else
        set_global_raw(state, "cjson");
}

void reset_cjson_environment(lua_State* state, const char* registry_name) {
    lua_getfield(state, LUA_REGISTRYINDEX, registry_name);
    if (lua_isnil(state, -1)) {
        lua_pop(state, 1);
        return;
    }
    lua_getfield(state, -1, "new");
    lua_call(state, 0, 1);
    freeze_table(state, -1);
    lua_pushvalue(state, -1);
    lua_setfield(state, LUA_REGISTRYINDEX, registry_name);
    set_global_raw(state, "cjson");
    lua_pop(state, 1);
}

// Built ONCE per thread state: libraries, strips, the redis table (closures over the stable
// per-state context slot), the hook registry entry, and — last — the globals protection.
void create_sandbox_static(lua_State* state, ScriptContext** slot, bool function = false) {
    open_library(state, luaopen_base, "");
    open_library(state, luaopen_table, LUA_TABLIBNAME);
    open_library(state, luaopen_string, LUA_STRLIBNAME);
    open_library(state, luaopen_math, LUA_MATHLIBNAME);
    remove_global(state, "dofile");
    remove_global(state, "loadfile");
    // Replacing a function/thread environment would bypass the readonly globals table.
    remove_global(state, "getfenv");
    remove_global(state, "setfenv");
    remove_global(state, "print");
    remove_global(state, "newproxy");
    lua_getglobal(state, "math");
    lua_pushcfunction(state, script_random);
    lua_setfield(state, -2, "random");
    lua_pushcfunction(state, script_randomseed);
    lua_setfield(state, -2, "randomseed");
    lua_pop(state, 1);

    lua_newtable(state);
    lua_pushcfunction(state, script_clock);
    lua_setfield(state, -2, "clock");
    lua_setglobal(state, "os");

    lua_createtable(state, 0, 16);
    lua_pushcfunction(state, redis_error_reply);
    lua_setfield(state, -2, "error_reply");
    lua_pushcfunction(state, redis_status_reply);
    lua_setfield(state, -2, "status_reply");
    lua_pushcfunction(state, redis_log);
    lua_setfield(state, -2, "log");
    lua_pushcfunction(state, redis_replicate_commands);
    lua_setfield(state, -2, "replicate_commands");
    const char* levels[] = {"LOG_DEBUG", "LOG_VERBOSE", "LOG_NOTICE", "LOG_WARNING"};
    for (int i = 0; i < 4; ++i) {
        lua_pushinteger(state, i);
        lua_setfield(state, -2, levels[i]);
    }
    lua_pushliteral(state, "7.4.10");
    lua_setfield(state, -2, "REDIS_VERSION");
    lua_pushinteger(state, 0x07040a);
    lua_setfield(state, -2, "REDIS_VERSION_NUM");
    lua_pushlightuserdata(state, slot);
    lua_pushcclosure(state, redis_call, 1);
    lua_setfield(state, -2, "call");
    lua_pushlightuserdata(state, slot);
    lua_pushcclosure(state, redis_pcall, 1);
    lua_setfield(state, -2, "pcall");
    lua_pushlightuserdata(state, slot);
    lua_pushcclosure(state, redis_setresp, 1);
    lua_setfield(state, -2, "setresp");
    open_helper_libraries(state);
    lua_pushvalue(state, -1);
    lua_setfield(state, LUA_REGISTRYINDEX, "tomo_eval_redis");
    lua_newtable(state);
    lua_pushnil(state);
    while (lua_next(state, -3)) {
        lua_pushvalue(state, -2);
        lua_pushvalue(state, -2);
        lua_rawset(state, -5);
        lua_pop(state, 1);
    }
    lua_pushnil(state);
    lua_setfield(state, -2, "replicate_commands");
    freeze_table(state, -1);
    lua_setfield(state, LUA_REGISTRYINDEX, "tomo_function_redis");
    lua_setglobal(state, "redis");

    lua_pushlightuserdata(state, &g_hook_context_key);
    lua_pushlightuserdata(state, slot);
    lua_settable(state, LUA_REGISTRYINDEX);

    // Globals protection LAST, so the setup writes above bypass nothing. KEYS/ARGV are installed
    // per call via set_global_raw.
    lua_pushvalue(state, LUA_GLOBALSINDEX);
    lua_createtable(state, 0, 1);
    lua_pushcfunction(state, protected_global_index);
    lua_setfield(state, -2, "__index");
    lua_setmetatable(state, -2);
    freeze_table(state, -1);
    lua_pop(state, 1);
    // Strings expose a separate metatable whose __index points at the string library.
    lua_pushliteral(state, "");
    if (lua_getmetatable(state, -1)) {
        freeze_table(state, -1);
        lua_pop(state, 1);
    }
    lua_pop(state, 1);
    // Both API tables are frozen before this cold selection. Closures (including
    // load/loadstring) inherit this interpreter's globals for their whole life.
    if (function) {
        select_cjson_environment(state, true);
        lua_getfield(state, LUA_REGISTRYINDEX, "tomo_function_redis");
        set_global_raw(state, "redis");
    }
}

// Rebuilt per call: only the tables whose contents depend on the op. Leaves the two tables on the
// stack (keys first, then args) for the FCALL parameter style; the EVAL style pops them into the
// KEYS/ARGV globals.
void push_call_tables(lua_State* state, ScriptContext& context) {
    lua_createtable(state, static_cast<int>(context.key_count), 0);
    for (uint32_t i = 0; i < context.key_count; i++) {
        const Slice key = context.parent->arg(context.key_first + i);
        lua_pushlstring(state, key.p, key.n);
        lua_rawseti(state, -2, static_cast<int>(i + 1));
    }

    const uint32_t argv_first = context.key_first + context.key_count;
    const uint32_t argv_count = context.parent->argc() - argv_first;
    lua_createtable(state, static_cast<int>(argv_count), 0);
    for (uint32_t i = 0; i < argv_count; i++) {
        const Slice value = context.parent->arg(argv_first + i);
        lua_pushlstring(state, value.p, value.n);
        lua_rawseti(state, -2, static_cast<int>(i + 1));
    }
}

void bind_call_globals(lua_State* state, ScriptContext& context) {
    push_call_tables(state, context);
    set_global_raw(state, "ARGV");
    set_global_raw(state, "KEYS");
}

// Result conversion inspects data; __index must never execute outside the protected activation.
void result_raw_field(lua_State* state, int index, const char* field) {
    if (index < 0 && index > LUA_REGISTRYINDEX) index = lua_gettop(state) + index + 1;
    lua_pushstring(state, field);
    lua_rawget(state, index);
}

bool append_lua_result(lua_State* state, int index, SmallBuf<kInlineReply>& output, uint32_t depth,
                       uint32_t& elements, std::string& error, bool outer_resp3,
                       uint8_t script_resp) {
    if (!lua_checkstack(state, 4)) {
        reply_err(output, "ERR reached lua stack limit");
        return true;
    }
    index = index < 0 ? lua_gettop(state) + index + 1 : index;
    const int type = lua_type(state, index);
    if (type == LUA_TNIL) {
        reply_null(output, outer_resp3);
        return true;
    }
    if (type == LUA_TBOOLEAN) {
        const bool value = lua_toboolean(state, index);
        if (script_resp == 3)
            reply_bool(output, value, outer_resp3);
        else if (value)
            reply_int(output, 1);
        else
            reply_null(output, outer_resp3);
        return true;
    }
    if (type == LUA_TNUMBER) {
        const lua_Number number = lua_tonumber(state, index);
        if (!std::isfinite(number) || number < static_cast<lua_Number>(LLONG_MIN) ||
            number > static_cast<lua_Number>(LLONG_MAX)) {
            error = "script returned a non-integer number";
            return false;
        }
        reply_int(output, static_cast<long long>(number));
        return true;
    }
    if (type == LUA_TSTRING) {
        size_t length = 0;
        const char* value = lua_tolstring(state, index, &length);
        if (length > UINT32_MAX) {
            error = "script reply is too large";
            return false;
        }
        reply_bulk(output, Slice(value, static_cast<uint32_t>(length)));
        return true;
    }
    if (type != LUA_TTABLE) {
        reply_null(output, outer_resp3);
        return true;
    }

    result_raw_field(state, index, "err");
    if (!lua_isnil(state, -1)) {
        size_t length = 0;
        const char* value = lua_tolstring(state, -1, &length);
        if (!value) {
            lua_pop(state, 1);
            error = "invalid redis error table";
            return false;
        }
        result_raw_field(state, index, "ignore_error_stats_update");
        const bool accounted = lua_toboolean(state, -1);
        lua_pop(state, 1);
        if (accounted)
            reply_err_unaccounted(output, value, length);
        else
            reply_err(output, value, length);
        lua_pop(state, 1);
        return true;
    }
    lua_pop(state, 1);
    result_raw_field(state, index, "ok");
    if (!lua_isnil(state, -1)) {
        size_t length = 0;
        const char* value = lua_tolstring(state, -1, &length);
        if (!value) {
            lua_pop(state, 1);
            error = "invalid redis status table";
            return false;
        }
        reply_simple(output, value, length);
        lua_pop(state, 1);
        return true;
    }
    lua_pop(state, 1);

    result_raw_field(state, index, "double");
    if (lua_isnumber(state, -1)) {
        const double value = static_cast<double>(lua_tonumber(state, -1));
        lua_pop(state, 1);
        reply_double(output, value, outer_resp3);
        return true;
    }
    lua_pop(state, 1);

    result_raw_field(state, index, "big_number");
    if (lua_isstring(state, -1)) {
        size_t length = 0;
        const char* value = lua_tolstring(state, -1, &length);
        std::string safe(value, length);
        for (char& ch : safe)
            if (ch == '\r' || ch == '\n') ch = ' ';
        lua_pop(state, 1);
        reply_bignum(output, Slice(safe.data(), static_cast<uint32_t>(safe.size())), outer_resp3);
        return true;
    }
    lua_pop(state, 1);

    result_raw_field(state, index, "verbatim_string");
    if (lua_istable(state, -1)) {
        const int verbatim = lua_gettop(state);
        result_raw_field(state, verbatim, "format");
        size_t format_length = 0;
        const char* format = lua_tolstring(state, -1, &format_length);
        result_raw_field(state, verbatim, "string");
        size_t value_length = 0;
        const char* value = lua_tolstring(state, -1, &value_length);
        if (format && format_length >= 3 && value && value_length <= UINT32_MAX) {
            char ext[3] = {format[0], format[1], format[2]};
            reply_verbatim(output, Slice(value, static_cast<uint32_t>(value_length)), ext,
                           outer_resp3);
            lua_pop(state, 3);
            return true;
        }
        lua_pop(state, 2);
    }
    lua_pop(state, 1);

    result_raw_field(state, index, "map");
    if (lua_istable(state, -1)) {
        const int map = lua_gettop(state);
        uint32_t count = 0;
        lua_pushnil(state);
        for (;;) {
            // Like arrays, charge the shared budget for each child and the terminating
            // scan. A map entry has two children; its key may itself be an aggregate.
            if (++elements > kReplyMaxElements) {
                error = "script reply has too many elements";
                return false;
            }
            if (!lua_next(state, map)) break;
            lua_pop(state, 1);
            count++;
            if (++elements > kReplyMaxElements) {
                error = "script reply has too many elements";
                return false;
            }
        }
        reply_map_header(output, count, outer_resp3);
        lua_pushnil(state);
        while (lua_next(state, map)) {
            lua_pushvalue(state, -2);
            if (!append_lua_result(state, -1, output, depth + 1, elements, error, outer_resp3,
                                   script_resp))
                return false;
            lua_pop(state, 1);
            lua_pushvalue(state, -1);
            if (!append_lua_result(state, -1, output, depth + 1, elements, error, outer_resp3,
                                   script_resp))
                return false;
            lua_pop(state, 2);  // value copy, then original value; retain the iteration key
        }
        lua_pop(state, 1);
        return true;
    }
    lua_pop(state, 1);

    result_raw_field(state, index, "set");
    if (lua_istable(state, -1)) {
        const int set = lua_gettop(state);
        uint32_t count = 0;
        lua_pushnil(state);
        for (;;) {
            if (++elements > kReplyMaxElements) {
                error = "script reply has too many elements";
                return false;
            }
            if (!lua_next(state, set)) break;
            lua_pop(state, 1);
            count++;
        }
        reply_set_header(output, count, outer_resp3);
        lua_pushnil(state);
        while (lua_next(state, set)) {
            lua_pushvalue(state, -2);
            if (!append_lua_result(state, -1, output, depth + 1, elements, error, outer_resp3,
                                   script_resp))
                return false;
            lua_pop(state, 2);  // key copy, then original value; retain the iteration key
        }
        lua_pop(state, 1);
        return true;
    }
    lua_pop(state, 1);

    uint32_t count = 0;
    for (;;) {
        if (++elements > kReplyMaxElements) {
            error = "script reply has too many elements";
            return false;
        }
        lua_rawgeti(state, index, static_cast<int>(count + 1));
        const bool stop = lua_isnil(state, -1);
        lua_pop(state, 1);
        if (stop) break;
        count++;
    }
    reply_array_header(output, count);
    for (uint32_t i = 0; i < count; i++) {
        lua_rawgeti(state, index, static_cast<int>(i + 1));
        const bool ok = append_lua_result(state, -1, output, depth + 1, elements, error,
                                          outer_resp3, script_resp);
        lua_pop(state, 1);
        if (!ok) return false;
    }
    return true;
}

void script_note_failure(uint32_t effect_writes) {
    if (effect_writes) g_failed_after_effects.fetch_add(1, std::memory_order_relaxed);
}

// Builds the wire error for a failed activation, matching Redis 7 byte for byte:
//   <message> script: <tag>, on @<chunk>:<line>.
// A raised table with an `err` field contributes its string unchanged (that is how redis.call and
// error({err=...}) travel); any other raised value is a Lua string that already carries its own
// `user_script:N: ` position prefix and is presented as an ERR.
std::string script_runtime_error(lua_State* state, const ScriptContext& context,
                                 const ScriptInvocation& call) {
    std::string message;
    bool from_table = false;
    if (lua_istable(state, -1)) {
        result_raw_field(state, -1, "err");
        if (lua_isstring(state, -1)) {
            size_t length = 0;
            const char* text = lua_tolstring(state, -1, &length);
            message = clean_error(text, length);
            from_table = true;
        }
        lua_pop(state, 1);
    }
    if (!from_table) {
        size_t length = 0;
        const char* text = lua_tolstring(state, -1, &length);
        const char* fallback = lua_isnil(state, -1) ? "nil"
                               : lua_isboolean(state, -1)
                                   ? (lua_toboolean(state, -1) ? "true" : "false")
                                   : "unknown error";
        message =
            "ERR " + clean_error(text ? text : fallback, text ? length : std::strlen(fallback));
    }
    char tail[1024];
    std::snprintf(tail, sizeof(tail), " script: %.*s, on @%s:%d.",
                  static_cast<int>(std::min<uint32_t>(call.tag.n, 512)), call.tag.p, call.chunk,
                  context.error_line > 0 ? context.error_line : 1);
    message += tail;
    return message;
}

// Keep chunk-owner destruction on the flush path; warm state selection needs
// only the existing state/generation tests, even for many cached sources.
__attribute__((noinline)) void reset_eval_chunks(LuaEngine& engine) {
    lua_pushlightuserdata(engine.state, &g_eval_chunks_key);
    lua_newtable(engine.state);
    lua_rawset(engine.state, LUA_REGISTRYINDEX);
    engine.compiled_sources.clear();
    reset_cjson_environment(engine.state, "tomo_eval_cjson");
    engine.flush_generation = g_script_flushes.load(std::memory_order_acquire);
}

}  // namespace

lua_State* script_thread_state(ScriptArgStyle style) {
    const bool function = style == ScriptArgStyle::Params;
    LuaEngine& engine = function ? t_function_engine : t_lua_engine;
    if (!function && engine.state &&
        engine.flush_generation != g_script_flushes.load(std::memory_order_acquire)) {
        // EVAL's compiled chunks belong to SCRIPT FLUSH; FUNCTION closures and their mutable
        // upvalues do not. Keep the readonly environment and the function registry roots alive.
        reset_eval_chunks(engine);
    }
    if (!engine.state) {
        engine.state = luaL_newstate();
        if (!engine.state) return nullptr;
        engine.flush_generation = g_script_flushes.load(std::memory_order_acquire);
        create_sandbox_static(engine.state, &engine.current, function);
        if (!function) t_eval_context_slot = &engine.current;
        lua_pushlightuserdata(engine.state, &g_eval_chunks_key);
        lua_newtable(engine.state);
        lua_rawset(engine.state, LUA_REGISTRYINDEX);
        g_state_rebuilds.fetch_add(1, std::memory_order_relaxed);
    }
    return engine.state;
}

lua_State* script_new_sandbox_state() {
    static ScriptContext* null_slot = nullptr;
    lua_State* state = luaL_newstate();
    if (!state) return nullptr;
    create_sandbox_static(state, &null_slot);
    return state;
}

void script_sync_function_helpers(lua_State* state, uint64_t flush_generation) {
    lua_getfield(state, LUA_REGISTRYINDEX, "tomo_function_cjson");
    const bool present = lua_istable(state, -1);
    lua_pop(state, 1);
    if (!present) return;
    lua_getfield(state, LUA_REGISTRYINDEX, "tomo_function_cjson_flush");
    size_t length = 0;
    const char* old = lua_tolstring(state, -1, &length);
    // An unseen engine has its initial defaults already. Compare exact integer
    // bytes, as the function registry does, without losing precision above 2^53.
    const bool reset = old && (length != sizeof(flush_generation) ||
                               std::memcmp(old, &flush_generation, sizeof(flush_generation)));
    lua_pop(state, 1);
    if (reset) reset_cjson_environment(state, "tomo_function_cjson");
    lua_pushlstring(state, reinterpret_cast<const char*>(&flush_generation),
                    sizeof(flush_generation));
    lua_setfield(state, LUA_REGISTRYINDEX, "tomo_function_cjson_flush");
}

std::string script_clean_error(const char* text, size_t length) {
    return clean_error(text, length);
}

int script_pcall_library(lua_State* state, uint32_t timeout_ms) {
    ScriptContext context;
    context.hook_root = state;
    ScriptContext* current = &context;
    // Redis exposes helpers to FUNCTION callbacks, but not to the registration
    // body executed by FUNCTION LOAD. Keep each table rooted below the callable
    // and restore it even when registration throws or exceeds its budget.
    static constexpr const char* helpers[] = {"cjson", "struct", "cmsgpack", "bit"};
    const int helper_base = lua_gettop(state);
    for (const char* name : helpers) {
        lua_pushstring(state, name);
        lua_rawget(state, LUA_GLOBALSINDEX);
        lua_insert(state, -2);
        lua_pushnil(state);
        set_global_raw(state, name);
    }
    // Keep the previous context slot rooted below the callable while the library runs. This
    // works for both the temporary LOAD interpreter and an executor's persistent interpreter.
    lua_pushlightuserdata(state, &g_hook_context_key);
    lua_rawget(state, LUA_REGISTRYINDEX);
    lua_insert(state, -2);
    const int saved = lua_gettop(state) - 1;
    lua_pushlightuserdata(state, &g_hook_context_key);
    lua_pushlightuserdata(state, &current);
    lua_rawset(state, LUA_REGISTRYINDEX);
    lua_sethook(state, instruction_hook, LUA_MASKCOUNT, kHookInterval);
    // Redis starts the load clock immediately before the body runs (luaEngineCreate).
    if (timeout_ms) context.load_deadline_ns = now_ns() + uint64_t{timeout_ms} * 1000000ull;
    int status = lua_pcall(state, 0, 0, 0);
    lua_sethook(state, nullptr, 0, 0);
    lua_pushlightuserdata(state, &g_hook_context_key);
    lua_pushvalue(state, saved);
    lua_rawset(state, LUA_REGISTRYINDEX);
    lua_remove(state, saved);
    for (int i = 3; i >= 0; --i) {
        lua_pushvalue(state, helper_base + i);
        set_global_raw(state, helpers[i]);
        lua_remove(state, helper_base + i);
    }
    if (status != 0 && context.started_ns && g_script_server) {
        script_kill_dispatch(state, false);
        const bool requested = g_script_server->script_unpublish(context.worker);
        context.killed |= requested;
        if (requested) g_script_server->script_killed(context.worker);
    }
    if (context.killed) {
        if (status != 0) lua_pop(state, 1);
        // run_library_body prefixes a string error with "ERR " exactly once; pushing the code
        // here as well produced "ERR Error registering functions: ERR ERR Script killed...".
        lua_pushliteral(state, "Script killed by user with SCRIPT KILL...");
        status = LUA_ERRRUN;
    }
    return status;
}

void script_memory_admission(const bool* admitted) { t_script_memory_admission = admitted; }

void script_latency_begin(Shard& shard, Op& op) {
    // Nested calls record into the store of the activation shard's owner (script_nested_call).
    if (__builtin_expect(shard.server() && shard.server()->latency_tracking(), false))
        latency_tracking_script_begin(shard.server()->worker_of_shard(shard.id()), op);
}

// Keep EVAL's unlimited arm at its call site even under the reference inliner
// budget. The FUNCTION entry shares exactly the same owner/workbench decision.
__attribute__((always_inline)) inline bool script_memory_admit(Shard& shard, Slice protected_key) {
    // A run that is not on the owner (claim-first, front run) carries the owner's decision.
    if (t_script_memory_admission) return *t_script_memory_admission;
    // A scatter callback runs on a private workbench with the coordinator's shard
    // id. Inspect the real owner shard rather than the uncapped private copy.
    FlatStore& admission =
        shard.server() ? shard.server()->shard(shard.id()).store() : shard.store();
    if (!admission.maxmemory_enabled()) {
        script_cost_note(5);
        return true;
    }
    return admission.budget_admit(protected_key);
}

bool FunctionMemoryScope::admit(Shard& shard, Slice protected_key) {
    return script_memory_admit(shard, protected_key);
}

FunctionMemoryScope::FunctionMemoryScope(FlatStore& store, bool admitted)
    : store_(admitted ? &store : nullptr) {
    if (store_) previous_ = store_->script_exchange_memory_limit(UINT64_MAX);
}

FunctionMemoryScope::~FunctionMemoryScope() {
    if (store_) store_->script_exchange_memory_limit(previous_);
}

Op* script_busy_carrier(Op* carrier) {
    auto* previous = t_busy_carrier;
    t_busy_carrier = carrier;
    return previous;
}

void script_bind_busy_pass(void* context, ScriptBusyPass pass) {
    t_busy_context = context;
    t_busy_pass = pass;
}

void script_bind_worker(uint32_t tid) { t_script_worker = tid; }

void script_kill_reply(Op& op, bool function_kill) {
    const int result = g_script_server
        ? g_script_server->script_kill(function_kill ? ScriptKillKind::Function : ScriptKillKind::Eval)
        : 0;
    if (result == 1) reply_ok(op.sink());
    else if (result < 0)
        reply_text_error(op, "UNKILLABLE", "Sorry the script already executed write commands against the dataset. You can either wait the script termination or kill the server in a hard way using the SHUTDOWN NOSAVE command.");
    // Redis scriptKill: SCRIPT KILL on a function names FUNCTION KILL, and the converse.
    else if (result == 2) reply_err(op.sink(), function_kill ? kScriptBusyEval : kScriptBusyFunction);
    else reply_text_error(op, "NOTBUSY", "No scripts in execution right now.");
}

void script_execute(Shard& shard, Op& op, const ScriptInvocation& call) {
    struct PublicationScope {
        bool previous = blocking_defer_plain_publication(true);
        ~PublicationScope() { blocking_script_publication_finished(previous); }
    } publication_scope;
    LuaEngine& engine = call.style == ScriptArgStyle::Params ? t_function_engine : t_lua_engine;
    lua_State* state = engine.state;
    ScriptContext context;
    context.hook_root = state;
    context.shard = &shard;
    context.parent = &op;
    context.key_first = call.key_first;
    context.key_count = call.key_count;
    if (t_script_cross.op == &op) {
        context.cross_access = t_script_cross.access;
        context.cross_access_count = t_script_cross.count;
    }
    context.notify = call.notify;
    if (context.notify) script_monitor_context(context);
    context.readonly = call.readonly;
    context.oom_at_start = call.style == ScriptArgStyle::Globals && !call.memory_admitted;
    engine.current = &context;

    ScriptEvictionGuard eviction_guard(shard);
    FunctionMemoryScope memory_scope(shard.store(), true);

    // The message handler must sit BELOW the callable for lua_pcall; the callable arrived on top.
    lua_pushcfunction(state, script_error_handler);
    lua_insert(state, -2);
    const int handler_index = lua_gettop(state) - 1;
    int arguments = 0;
    if (call.style == ScriptArgStyle::Params) {
        push_call_tables(state, context);
        arguments = 2;
    } else {
        bind_call_globals(state, context);
    }

    lua_sethook(state, instruction_hook, LUA_MASKCOUNT, kHookInterval);
    const int status = lua_pcall(state, arguments, 1, handler_index);
    lua_sethook(state, nullptr, 0, 0);
    if (status != 0 || context.killed) {
        if (context.started_ns && g_script_server) {
            script_kill_dispatch(state, false);
            const bool requested = g_script_server->script_unpublish(context.worker);
            context.killed |= requested;
            if (requested) g_script_server->script_killed(context.worker);
        }
        if (g_script_server) script_busy_global_end(context);
        const std::string error =
            context.killed ? std::string{} : script_runtime_error(state, context, call);
        bool accounted = false;
        if (!context.killed && lua_istable(state, -1)) {
            result_raw_field(state, -1, "ignore_error_stats_update");
            accounted = lua_toboolean(state, -1);
            lua_pop(state, 1);
        }
        lua_settop(state, 0);
        engine.current = nullptr;
        // Effects already applied STAND, and the notifications they fired stand with them. Both
        // atomic modes take this same arm, which is what makes the two modes byte-identical to the
        // oracle for a failing activation.
        script_note_failure(context.effect_writes);
        if (context.killed) {
            char tail[1024];
            std::snprintf(tail, sizeof(tail), "Script killed by user with SCRIPT KILL... script: %.*s, on @%s:%d.",
                          static_cast<int>(std::min<uint32_t>(call.tag.n, 512)), call.tag.p,
                          call.chunk, context.error_line > 0 ? context.error_line : 1);
            reply_text_error(op, "ERR", tail);
        } else
            reply_raw_error(op, error, accounted);
        return;
    }

    SmallBuf<kInlineReply> result;
    std::string conversion_error;
    uint32_t elements = 0;
    const bool converted = append_lua_result(state, -1, result, 0, elements, conversion_error,
                                             op.resp3(), context.script_resp);
    lua_settop(state, 0);
    engine.current = nullptr;
    if (!converted) {
        script_note_failure(context.effect_writes);
        reply_text_error(op, "ERR", std::string("Error running script: ") + conversion_error);
        return;
    }
    op.sink().append(result.data(), result.size());
}

void script_cross_access_begin(Op& op, uint8_t* access, uint32_t count) {
    if (t_script_cross.op) std::abort();
    t_script_cross = ScriptCrossBinding{&op, access, count};
}

void script_cross_access_end() { t_script_cross = ScriptCrossBinding{}; }

namespace {

// Only no-writes chunks need this activation wrapper. Metadata, compilation and
// PAUSE classification share the immutable ScriptSource flags.
int readonly_eval(lua_State* state) {
    // The body upvalue and interpreter activation slot are stable. No registry
    // lookup, userdata conversion, TLS initialization or per-call header work.
    (*t_eval_context_slot)->readonly = true;
    lua_pushvalue(state, lua_upvalueindex(1));
    lua_call(state, 0, 1);
    return 1;
}

// Cold compiled-chunk miss: metadata already validated the original source.
__attribute__((noinline)) bool compile_eval(lua_State* state, Op& op,
                                            const ScriptSourceRef& owner) {
    const ScriptSource& source = *owner;
    lua_pop(state, 1);
    g_compile_misses.fetch_add(1, std::memory_order_relaxed);
    const int compiled = luaL_loadbuffer(state, source.source.data() + source.body_offset,
                                         source.source.size() - source.body_offset, kEvalChunkName);
    if (compiled != 0) {
        size_t length = 0;
        const char* text = lua_tolstring(state, -1, &length);
        const std::string error = clean_error(text ? text : "compile error", text ? length : 13);
        lua_settop(state, 0);
        reply_text_error(op, "ERR", std::string("Error compiling script (new function): ") + error);
        return false;
    }
    if (source.flags & EvalNoWrites) {
        lua_pushcclosure(state, readonly_eval, 1);
    }
    try {
        t_lua_engine.compiled_sources.push_back(owner);
    } catch (const std::bad_alloc&) {
        lua_settop(state, 0);
        reply_text_error(op, "ERR", "out of memory caching script");
        return false;
    }
    lua_pushlightuserdata(state, const_cast<ScriptSource*>(&source));
    lua_pushvalue(state, -2);
    lua_rawset(state, -4);
    return true;
}

template <typename Prepare>
bool run_eval(Shard& shard, Op& op, const ScriptSourceRef& owner, bool notify, bool readonly,
              Prepare&& prepare) {
    const ScriptSource& source = *owner;
    uint32_t key_first = 0, key_count = 0;
    if (!command_script_key_range(op, key_first, key_count)) {
        reply_text_error(op, "ERR", "invalid script key declaration");
        return true;
    }
    const uint32_t flags = source.flags;
    if (!(flags & (EvalLegacy | EvalNoWrites)) && readonly) {
        reply_text_error(op, "ERR", "Can not execute a script with write flag using *_ro command.");
        return true;
    }
    const bool memory_admitted =
        (flags & (EvalNoWrites | EvalAllowOom)) ||
        script_memory_admit(shard, key_count ? op.arg(key_first) : Slice{});
    if (!(flags & EvalLegacy) && !memory_admitted) {
        reply_text_error(op, "OOM",
                         "allow-oom flag is not set on the script, "
                         "can not run it when used memory > 'maxmemory'");
        return true;
    }
    lua_State* state = script_thread_state();
    if (!state) {
        reply_text_error(op, "ERR", "out of memory");
        return true;
    }

    // The source cache computed the digest/flags once, before ordered routing.
    const Slice sha(source.sha);
    lua_pushlightuserdata(state, &g_eval_chunks_key);
    lua_rawget(state, LUA_REGISTRYINDEX);
    lua_pushlightuserdata(state, const_cast<ScriptSource*>(&source));
    lua_rawget(state, -2);
    if (lua_isnil(state, -1)) {
        if (!compile_eval(state, op, owner)) return true;
    } else {
        g_compile_hits.fetch_add(1, std::memory_order_relaxed);
    }
    lua_remove(state, -2);  // drop the chunk table, leaving the function on top

    ScriptInvocation call;
    call.key_first = key_first;
    call.key_count = key_count;
    call.style = ScriptArgStyle::Globals;
    call.readonly = readonly;
    call.memory_admitted = memory_admitted;
    call.notify = notify;
    call.chunk = "user_script";
    call.tag = sha;
    if constexpr (!std::is_same_v<Prepare, std::nullptr_t>) {
        // Keep the selected source alive across admission, EXEC preparation and
        // execution. A concurrent SCRIPT FLUSH cannot change this decision.
        FunctionMemoryScope memory_scope(shard.store(), true);
        if (!prepare()) {
            lua_settop(state, 0);
            return false;
        }
        script_execute(shard, op, call);
    } else {
        script_execute(shard, op, call);
    }
    return true;
}

template <bool kNotify, bool kSha, bool kReadonly, typename Prepare>
bool invoke_eval(Shard& shard, Op& op, Prepare&& prepare) {
    script_latency_begin(shard, op);
    auto cached_source = kSha ? g_scripts.find(op.arg(1)) : g_scripts.source(op.arg(1));
    ScriptSourceRef private_source;
    if (!cached_source) {
        if constexpr (kSha) {
            reply_text_error(op, "NOSCRIPT", "No matching script. Please use EVAL.");
            return true;
        } else {
            // Direct handler callers and a concurrent SCRIPT FLUSH may have no
            // store entry. Compile privately: only ordered IO routing may publish
            // EVAL's source, or a later owner could arm an earlier EVALSHA.
            std::string error;
            uint32_t flags = 0, offset = 0;
            if (!validate_source(op.arg(1), error, flags, offset)) {
                reply_text_error(op, "ERR", error);
                return true;
            }
            try {
                private_source = std::make_shared<ScriptSource>(ScriptSource{
                    std::string(op.arg(1).p, op.arg(1).n), sha1_hex(op.arg(1)), flags, offset});
            } catch (const std::bad_alloc&) {
                reply_text_error(op, "ERR", "out of memory");
                return true;
            }
        }
    }
    // WATCH observes writes independently of notification/monitor routing.
    const bool notify = kNotify && (op.spec->flags & CmdFlags::NotifySelected);
    return run_eval(shard, op, cached_source ? cached_source.owner() : private_source, notify,
                    kReadonly, std::forward<Prepare>(prepare));
}

template <bool kNotify, bool kSha, bool kReadonly>
void cmd_eval(Shard& shard, Op& op) {
    (void)invoke_eval<kNotify, kSha, kReadonly>(shard, op, nullptr);
}

void reply_script_wrong_args(Op& op, const char* sub) {
    char text[96];
    std::snprintf(text, sizeof(text), "wrong number of arguments for 'script|%s' command", sub);
    reply_text_error(op, "ERR", text);
}

// Deliberately our own wording rather than Redis's help block: the subcommand set differs (no
// interactive debugger) and the Redis text is source we do not copy.
void reply_script_help(Op& op) {
    static constexpr const char* lines[] = {
        "SCRIPT <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
        "DEBUG (YES|SYNC|NO)",
        "    Only NO is supported; this server has no interactive script debugger.",
        "EXISTS <sha1> [<sha1> ...]",
        "    Return 1/0 per sha1 for scripts present in the process-wide script store.",
        "FLUSH [ASYNC|SYNC]",
        "    Drop every cached script. Both modes are synchronous here.",
        "KILL",
        "    Terminate eligible running scripts that have not executed a write;",
        "    eligible after busy-reply-threshold; writes make a script UNKILLABLE.",
        "LOAD <script>",
        "    Compile a script and add it to the script store, returning its sha1.",
        "HELP",
        "    Print this help.",
    };
    reply_array_header(op.sink(), sizeof(lines) / sizeof(lines[0]));
    for (const char* line : lines) reply_simple(op.sink(), line);
}

void cmd_script(Shard&, Op& op) {
    if (auth_arity_reply(op, *op.spec, false)) return;
    const Slice subcommand = op.arg(1);
    if (subcommand.eq_icase("load")) {
        if (op.argc() != 3) {
            reply_script_wrong_args(op, "load");
            return;
        }
        std::string compile_error;
        uint32_t flags = 0, offset = 0;
        if (!validate_source(op.arg(2), compile_error, flags, offset)) {
            reply_text_error(op, "ERR", compile_error);
            return;
        }
        std::string sha;
        if (!g_scripts.store(op.arg(2), flags, offset, sha)) {
            reply_text_error(op, "ERR", "out of memory caching script");
            return;
        }
        reply_bulk(op.sink(), Slice(sha.data(), static_cast<uint32_t>(sha.size())));
        return;
    }
    if (subcommand.eq_icase("exists")) {
        if (op.argc() < 3) {
            reply_script_wrong_args(op, "exists");
            return;
        }
        reply_array_header(op.sink(), op.argc() - 2);
        for (uint32_t i = 2; i < op.argc(); i++) reply_int(op.sink(), g_scripts.exists(op.arg(i)));
        return;
    }
    if (subcommand.eq_icase("flush")) {
        if (op.argc() > 3 ||
            (op.argc() == 3 && !(op.arg(2).eq_icase("sync") || op.arg(2).eq_icase("async")))) {
            reply_text_error(op, "ERR", "SCRIPT FLUSH only support SYNC|ASYNC option");
            return;
        }
        g_scripts.flush();
        g_script_flushes.fetch_add(1, std::memory_order_release);
        reply_ok(op.sink());
        return;
    }
    if (subcommand.eq_icase("kill")) {
        if (op.argc() != 2) {
            reply_script_wrong_args(op, "kill");
            return;
        }
        script_kill_reply(op, false);
        return;
    }
    if (subcommand.eq_icase("debug")) {
        if (op.argc() != 3) {
            reply_script_wrong_args(op, "debug");
            return;
        }
        if (op.arg(2).eq_icase("no")) {
            reply_ok(op.sink());
            return;
        }
        if (op.arg(2).eq_icase("yes") || op.arg(2).eq_icase("sync")) {
            reply_text_error(op, "ERR",
                             "SCRIPT DEBUG YES|SYNC is not supported: this server has no "
                             "interactive script debugger");
            return;
        }
        reply_text_error(op, "ERR", "Use SCRIPT DEBUG YES/SYNC/NO");
        return;
    }
    if (subcommand.eq_icase("help")) {
        reply_script_help(op);
        return;
    }
    command_reply_subcommand_error(op, "SCRIPT");
}

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    // name       min max flags                                      handler     first last step
    {"EVAL", 3, -1,
     CmdFlags::Write | CmdFlags::CursorShard | CmdFlags::ScriptRoute | CmdFlags::MultiShard,
     cmd_eval<false, false, false>, 3, -1, 1, notify_handler<cmd_eval<true, false, false>>},
    {"EVALSHA", 3, -1,
     CmdFlags::Write | CmdFlags::CursorShard | CmdFlags::ScriptRoute | CmdFlags::MultiShard,
     cmd_eval<false, true, false>, 3, -1, 1, notify_handler<cmd_eval<true, true, false>>},
    // The _RO forms are Readonly, exactly as Redis flags them: no AOF post-image pass and no
    // WATCH invalidation for an activation that cannot mutate. The atomic MVCC promotion still
    // runs — it is keyed on the declared range, not on write-ness, which is what RYOW needs.
    {"EVAL_RO", 3, -1,
     CmdFlags::Readonly | CmdFlags::CursorShard | CmdFlags::ScriptRoute | CmdFlags::MultiShard,
     cmd_eval<false, false, true>, 3, -1, 1, notify_handler<cmd_eval<true, false, true>>},
    {"EVALSHA_RO", 3, -1,
     CmdFlags::Readonly | CmdFlags::CursorShard | CmdFlags::ScriptRoute | CmdFlags::MultiShard,
     cmd_eval<false, true, true>, 3, -1, 1, notify_handler<cmd_eval<true, true, true>>},
    {"SCRIPT", 2, -1, CmdFlags::ConnLocal | CmdFlags::OrderedLocal | CmdFlags::Admin, cmd_script, 0,
     0, 0},
};

}  // namespace

void scripting_bind_server(Server* server) { g_script_server = server; }

ScriptStats script_stats() {
    ScriptStats stats;
    stats.cached_scripts = g_scripts.size();
    stats.compile_hits = g_compile_hits.load(std::memory_order_relaxed);
    stats.compile_misses = g_compile_misses.load(std::memory_order_relaxed);
    stats.flush_generation = g_script_flushes.load(std::memory_order_relaxed);
    stats.state_rebuilds = g_state_rebuilds.load(std::memory_order_relaxed);
    stats.ro_rejections = g_ro_rejections.load(std::memory_order_relaxed);
    stats.source_cache_hits = script_cost_total(1);
    stats.source_cache_misses = script_cost_total(2);
    stats.effect_writes = script_cost_total(0);
    stats.nested_calls = script_cost_total(3);
    stats.frozen_time_calls = script_cost_total(4);
    stats.unlimited_admissions = script_cost_total(5);
    stats.failed_after_effects = g_failed_after_effects.load(std::memory_order_relaxed);
    return stats;
}

uint64_t script_hint_identity(Slice digest) {
    uint64_t identity = 0;
    if (digest.n < 16) return identity;
    for (unsigned i = 0; i < 16; ++i) {
        const unsigned ch = static_cast<unsigned char>(digest.p[i]);
        const unsigned lower = ch | 32;
        const unsigned digit = ch >= '0' && ch <= '9' ? ch - '0' : lower - 'a' + 10;
        if (digit > 15) return 0;
        identity = (identity << 4) | digit;
    }
    return identity;
}

bool command_script_key_range(const Op& op, uint32_t& first, uint32_t& count) {
    first = 3;
    count = 0;
    if (op.argc() < 3) return false;
    bool negative = false;
    if (!parse_nonnegative(op.arg(2), count, negative) || negative) return false;
    return count <= op.argc() - first;
}

bool script_metadata_write(const Op& op) {
    if (!op.spec || !(op.spec->flags & CmdFlags::Write)) return false;
    if (op.argc() < 2) return true;
    const Slice input = op.arg(1);
    const bool sha = op.cmd_name().eq_icase("evalsha");
    const auto cached = sha ? g_scripts.find(input) : g_scripts.source(input);
    if (cached) return !(cached->flags & EvalNoWrites);
    if (sha) return true;
    // PAUSE runs before ordered source admission. A new EVAL needs only its
    // header classified here; warm calls borrow flags without copying source.
    Slice body;
    uint32_t flags;
    std::string error;
    return !eval_header(input, body, flags, error) || !(flags & EvalNoWrites);
}

bool script_metadata_deny_oom(const Op& op) {
    if (op.argc() < 2) return false;
    const Slice input = op.arg(1);
    uint32_t flags = EvalLegacy;
    if (op.cmd_name().eq_icase("evalsha") || op.cmd_name().eq_icase("evalsha_ro")) {
        const auto cached = g_scripts.find(input);
        if (!cached) return false;
        flags = cached->flags;
    } else {
        // Only the header is classified; the source is neither digested nor cached here.
        Slice body;
        std::string error;
        if (!eval_header(input, body, flags, error)) return false;
    }
    return !(flags & (EvalLegacy | EvalNoWrites | EvalAllowOom));
}

// THE SCRIPT STORE IS MAINTAINED ON THE IO THREAD, in connection parse order.
//
// It has to be. The store is a process-wide side effect that one command produces (EVAL) and
// another consumes (EVALSHA, SCRIPT EXISTS). Executors are per-shard and run concurrently, so two
// ops of one pipelined batch whose declared keys land on different owners execute in an order the
// ROB only restores for their REPLIES. Producing the store entry on the executor therefore let a
// LATER EVAL arm an EARLIER EVALSHA — a real reordering, caught by the differ at 4236 ops.
// Routing is the one stage that sees a connection's commands in order, so both halves live here:
// EVAL validates and stores, EVALSHA resolves. (SCRIPT/FUNCTION close the same loop from the
// other side with CmdFlags::OrderedLocal.)
//
// Compilation on the IO thread costs one throwaway lua_State per DISTINCT script, process-wide:
// the second EVAL of the same source finds its sha already stored and skips it, exactly as
// SCRIPT LOAD has always done.
static bool script_route_store(Op& op, ScriptRouteMetadata* metadata) {
    const char* name = op.spec ? op.spec->name : "";
    if (std::strncmp(name, "EVAL", 4)) {
        if (metadata) metadata->can_write = function_metadata_write(op);
        return true;  // FCALL / FCALL_RO own no source
    }
    if (!std::strncmp(name, "EVALSHA", 7)) {
        // Borrow the TLS lookup lease for validation and optional dispatch metadata.
        if (const auto cached = g_scripts.find(op.arg(1))) {
            if (metadata) metadata->can_write = !(cached->flags & EvalNoWrites);
            return true;
        }
        reply_text_error(op, "NOSCRIPT", "No matching script. Please use EVAL.");
        return false;
    }
    const Slice source = op.arg(1);
    if (source.n > kScriptMaxBytes) {
        reply_text_error(op, "ERR", "script exceeds the 1 MiB limit");
        return false;
    }
    if (const auto cached = g_scripts.source(source)) {
        if (metadata) {
            metadata->can_write = !(cached->flags & EvalNoWrites);
            std::memcpy(metadata->eval_digest, cached->sha.data(), 16);
        }
        return true;
    }
    std::string compile_error;
    uint32_t flags = 0, offset = 0;
    if (!validate_source(source, compile_error, flags, offset)) {
        reply_text_error(op, "ERR", compile_error);
        return false;
    }
    std::string ignored;
    if (!g_scripts.store(source, flags, offset, ignored)) {
        reply_text_error(op, "ERR", "out of memory caching script");
        return false;
    }
    if (metadata) {
        metadata->can_write = !(flags & EvalNoWrites);
        std::memcpy(metadata->eval_digest, ignored.data(), 16);
    }
    return true;
}

bool command_validate_script_route(Op& op, uint32_t& first, uint32_t& count,
                                   ScriptRouteMetadata* metadata) {
    first = 0;
    count = 0;
    bool negative = false;
    if (!parse_nonnegative(op.arg(2), count, negative)) {
        // Same grammar, two Redis messages: EVAL reports the generic integer error, FCALL its own.
        reply_text_error(op, "ERR",
                         function_is_fcall(op) ? "Bad number of keys provided"
                                               : "value is not an integer or out of range");
        return false;
    }
    if (negative) {
        reply_text_error(op, "ERR", "Number of keys can't be negative");
        return false;
    }
    first = 3;
    if (count > op.argc() - first) {
        reply_text_error(op, "ERR", "Number of keys can't be greater than number of args");
        return false;
    }
    // After the numkeys grammar, before routing: Redis reports a bad key count ahead of a compile
    // error, and this keeps that precedence.
    // Local calls and explicit read-only forms need no dispatch metadata.
    return script_route_store(op, count > 1 && (op.spec->flags & CmdFlags::Write)
                                      ? metadata : nullptr);
}

bool script_execute_exec(Shard& shard, Op& op, void* context, bool (*prepare)(void*)) {
    if (function_is_fcall(op)) return function_execute_exec(shard, op, context, prepare);
    auto before_callback = [&] { return prepare(context); };
    const bool sha = op.cmd_name().eq_icase("evalsha") || op.cmd_name().eq_icase("evalsha_ro");
    const bool readonly = op.cmd_name().eq_icase("eval_ro") || op.cmd_name().eq_icase("evalsha_ro");
    if (sha)
        return readonly ? invoke_eval<true, true, true>(shard, op, before_callback)
                        : invoke_eval<true, true, false>(shard, op, before_callback);
    return readonly ? invoke_eval<true, false, true>(shard, op, before_callback)
                    : invoke_eval<true, false, false>(shard, op, before_callback);
}

bool command_prepare_script_route(Server& server, Op& op) {
    uint32_t first = 0, count = 0;
    if (!command_validate_script_route(op, first, count)) return false;
    if (!count) {
        op.hash = 0;
        op.shard = 0;
        op.mark_local_xshard();
        return true;
    }
    op.hash = FlatStore::hash_key(op.arg(first));
    op.shard = server.router().shard_of(op.hash);
    for (uint32_t i = 1; i < count; i++) {
        const uint64_t hash = FlatStore::hash_key(op.arg(first + i));
        if (server.router().shard_of(hash) != op.shard) {
            reply_text_error(op, "CROSSSLOT", "Keys in request don't hash to the same slot");
            return false;
        }
    }
    op.mark_local_xshard();
    return true;
}

CommandTable scripting_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

}  // namespace tomo
