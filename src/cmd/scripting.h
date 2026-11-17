// scripting.h — the seam between the Lua interpreter (scripting.cc) and the FUNCTION library
// (functions.cc).
//
// The interpreter is a per-thread singleton owned by scripting.cc: one persistent lua_State per
// executor thread, its sandbox built once, chunks cached by sha in the Lua registry. functions.cc
// owns the process-wide library registry (control-plane state, cold-path mutex) and borrows the
// interpreter through the two calls below. Nothing else crosses: the ScriptContext, the undo log,
// the eviction guard and the reply converter all stay private to scripting.cc.
//
// The Lua amalgamation is compiled exactly once, inside scripting.cc. Other translation units
// include the vendored PUBLIC headers only and link against those definitions.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "../base/slice.h"

struct lua_State;

namespace tomo {

class Shard;
class FlatStore;
class Op;

uint64_t script_hint_identity(Slice digest);

enum class ScriptArgStyle : uint8_t {
    Globals,  // EVAL: KEYS/ARGV are installed as globals; the chunk is called with no arguments.
    Params,   // FCALL: the callback is invoked as callback(keys, args).
};

// One script/function activation. `tag` is the identity Redis prints in its error tail
// ("... script: <tag>, on @<chunk>:<line>."): the sha1 for EVAL, the function name for FCALL.
struct ScriptInvocation {
    uint32_t key_first = 0;
    uint32_t key_count = 0;
    ScriptArgStyle style = ScriptArgStyle::Globals;
    bool readonly = false;         // reject Write commands from redis.call/pcall
    bool memory_admitted = false;  // shebang EVAL uses FUNCTION-style OOM admission
    bool notify = false;           // armed keyspace-notification variant entered
    const char* chunk = "user_script";
    Slice tag;
};

// The calling thread's lazy interpreter for this API. SCRIPT FLUSH invalidates only EVAL
// chunks; the separate FUNCTION interpreter retains its closures and helper state. nullptr on allocation failure. Call before
// pushing the activation's callable so cache invalidation happens first.
lua_State* script_thread_state(ScriptArgStyle style = ScriptArgStyle::Globals);

// A fresh sandboxed state with no context bound — redis.call is present but inert. Used by
// FUNCTION LOAD to validate and to harvest registration metadata off the executor threads. The
// caller owns it and must lua_close() it.
lua_State* script_new_sandbox_state();

// Redis 7.4 aborts a FUNCTION LOAD whose library body runs longer than this (functions.c
// LOAD_TIMEOUT_MS) with "FUNCTION LOAD timeout"; persisted-registry loads use no deadline.
constexpr uint32_t kFunctionLoadTimeoutMs = 500;

// Consumes a library-body callable in either interpreter. A nonzero timeout_ms fails the body
// with Redis's {err="ERR FUNCTION LOAD timeout"} once that much time has elapsed; zero applies
// no deadline. Returns Lua's pcall status with one error value on failure.
int script_pcall_library(lua_State* state, uint32_t timeout_ms = 0);

// Starts a script handler's latency-tracking activation (EVAL/EVALSHA/FCALL forms, before any
// reply): earlier activations' nested calls are dropped and, while this thread records, a token
// marks the activation so that its parent records with its nested calls or not at all.
void script_latency_begin(Shard& shard, Op& op);

// Runs the callable on top of `state` (consumed) under the shard-owner contract: instruction hook,
// atomic undo/rollback, eviction suspension, notification source hooks and RESP conversion. Writes
// the reply — or the Redis-shaped error — into `op`. The stack is left empty either way.
void script_execute(Shard& shard, Op& op, const ScriptInvocation& call);

// FUNCTION admission is decided before its callback. The same decision follows its
// completed writes to the owner-side scatter APPLY. Never bypass allocator failures.
class FunctionMemoryScope {
public:
    static bool admit(Shard& shard, Slice protected_key);
    explicit FunctionMemoryScope(FlatStore& store, bool admitted);
    ~FunctionMemoryScope();
    FunctionMemoryScope(const FunctionMemoryScope&) = delete;
    FunctionMemoryScope& operator=(const FunctionMemoryScope&) = delete;

private:
    FlatStore* store_;
    uint64_t previous_ = 0;
};

// Per-key cross-script access byte: read=1, completed write=2, admitted FUNCTION=4.
constexpr uint8_t kScriptFunctionAdmitted = 4;
constexpr uint8_t kScriptModified = 8;  // Redis signalModifiedKey effect, including equal-value SET

// Flattens a Lua error string into one RESP-safe line (CR/LF/NUL to spaces, 2 KiB cap).
std::string script_clean_error(const char* text, size_t length);

// Synchronize FUNCTION-only helper configuration with the registry's FLUSH
// epoch, captured under the same lock as its library snapshot. LOAD/DELETE and
// SCRIPT FLUSH leave this configuration intact.
void script_sync_function_helpers(lua_State* state, uint64_t flush_generation);

struct ScriptStats {
    uint64_t nested_calls = 0;
    uint64_t frozen_time_calls = 0;
    uint64_t unlimited_admissions = 0;
    uint64_t cached_scripts = 0;
    uint64_t source_cache_hits = 0;
    uint64_t source_cache_misses = 0;
    uint64_t compile_hits = 0;      // per-thread compiled-chunk cache hits
    uint64_t compile_misses = 0;    // sha compiled into a thread state for the first time
    uint64_t flush_generation = 0;  // SCRIPT FLUSH count; compiled chunks invalidate on change
    uint64_t state_rebuilds = 0;    // interpreter states constructed lazily on touched threads
    uint64_t ro_rejections = 0;     // write commands refused inside a read-only activation
    // Keyspace effects applied from inside activations (nested Write rows that answered without an
    // error), and activations that FAILED with at least one such effect standing. The second is the
    // interleave the removed atomic undo log used to reverse; a test that leaves it at zero has not
    // touched the guarded path.
    uint64_t effect_writes = 0;
    uint64_t failed_after_effects = 0;
};
ScriptStats script_stats();

struct FunctionStats {
    uint64_t libraries = 0;
    uint64_t functions = 0;
    uint64_t generation = 0;       // LOAD/DELETE/FLUSH/RESTORE count
    uint64_t calls = 0;            // FCALL/FCALL_RO activations that reached a callback
    uint64_t thread_rebuilds = 0;  // per-thread revision-index synchronizations
    uint64_t ro_rejections = 0;    // FCALL_RO refused for a function without no-writes
};
FunctionStats function_stats();
// Cold snapshot library image. Load compiles the whole image before publishing
// the registry, so corrupt input cannot expose a partially restored library set.
bool function_snapshot_save(std::vector<uint8_t>& image, std::string& error);
// The final shutdown save's registry cut: later FUNCTION mutations wait until the server exits
// or that save (named by its snapshot epoch) fails. Called before the copy above.
void function_final_cut(uint64_t epoch);
bool function_snapshot_load(Slice image, bool flush, bool replace, std::string& error);
bool function_restore_journal(Slice payload, std::string& error);

// Whether argv[0] of this op is one of the FCALL forms. Routing shares EVAL's numkeys grammar but
// Redis reports a different message for a malformed count.
bool function_is_fcall(const Op& op);
// Cold persistence admission: registered no-writes flags override FCALL/FCALL_RO's
// command flags. Unknown functions retain the command's default classification.
bool function_metadata_write(const Op& op);
bool script_metadata_write(const Op& op);
// Redis scriptFlagsToCmdFlags: a declared script (shebang, not eval compatibility mode) or a
// registered function is deny-oom unless it declares no-writes or allow-oom. Unknown functions,
// unknown EVALSHA digests and shebang-less scripts keep their command's flags (not deny-oom).
bool function_metadata_deny_oom(const Op& op);
bool script_metadata_deny_oom(const Op& op);
// Execute one admitted callback after EXEC prepares its owner-private versions.
// False means preparation parked; command errors complete normally with a reply.
bool script_execute_exec(Shard& shard, Op& op, void* context, bool (*prepare)(void*));
bool function_execute_exec(Shard& shard, Op& op, void* context, bool (*prepare)(void*));

// Cold bridge used by the cross-owner scatter coordinator. Each declared-key byte receives bit 0
// when a nested command reads it and bit 1 when a nested write completes without an error;
// bit 2 carries FUNCTION memory admission to APPLY. The
// binding is thread-local and scoped to one outer Op, so ordinary single-owner activations do not
// test or allocate cross-script state.
void script_cross_access_begin(Op& op, uint8_t* access, uint32_t count);
void script_cross_access_end();
// Scoped owner admission snapshot for a front-end workbench run.
void script_memory_admission(const bool* admitted);

// Physical worker lifetime binding; never changed on the command path.
// A physical IO tenure lends its connection pass to the interpreter. Executor-only
// workers leave this thread-local binding empty. No process-wide command-path state.
using ScriptBusyPass = void (*)(void*, Op*, bool, uint64_t);
void script_bind_busy_pass(void* context, ScriptBusyPass pass);
Op* script_busy_carrier(Op* carrier);
void script_bind_worker(uint32_t tid);
// Redis shared.slowevalerr / shared.slowscripterr (server.c createSharedObjects).
constexpr const char* kScriptBusyEval =
    "BUSY Redis is busy running a script. You can only call SCRIPT KILL or SHUTDOWN NOSAVE.";
constexpr const char* kScriptBusyFunction =
    "BUSY Redis is busy running a script. You can only call FUNCTION KILL or SHUTDOWN NOSAVE.";
// SCRIPT KILL (function_kill=false) or FUNCTION KILL: Redis scriptKill's replies.
void script_kill_reply(Op& op, bool function_kill);

}  // namespace tomo
