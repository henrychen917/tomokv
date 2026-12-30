// functions.cc — the FUNCTION library (Redis 7 functions, Lua engine) plus FCALL / FCALL_RO.
//
// SPLIT WITH scripting.cc. The interpreter — one persistent lua_State per executor thread, its
// sandbox, the undo log, the eviction guard, the RESP converter — belongs to scripting.cc and is
// reached through the narrow seam in scripting.h. This file owns the *library registry*: process-
// wide control-plane state (like ACL users), a cold-path mutex, and a generation counter. Executor
// threads never touch that map on the hot side of a call: each thread synchronizes its list of
// libraries after a registry change, runs a library's body when one of its functions is first
// called, and answers FCALL out of a Lua registry table. Unchanged libraries keep their closures
// and mutable upvalues. State is still per executor; process-wide state also needs the scatter
// commit/retry protocol.
//
// The Lua amalgamation is compiled exactly once, in scripting.cc. This translation unit includes
// only the vendored public headers and links against those definitions.
#include "command.h"
#include "notify.h"
#include "script_source_cache.h"
#include "scripting.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "../core/server.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../snapshot/format.h"
#include "serialize.h"

extern "C" {
#include "../../third_party/lua/lua.h"
#include "../../third_party/lua/lauxlib.h"
}

namespace tomo {
namespace {

constexpr uint32_t kLibraryMaxBytes = 1024 * 1024;
constexpr const char* kFunctionChunkName = "@user_function";
constexpr const char* kRegistryFunctions = "tomo_functions";
constexpr char kDumpMagic[8] = {'T', 'O', 'M', 'O', 'F', 'U', 'N', '1'};

// Redis 7 function flags. no-writes implies OOM admission; allow-oom permits writes
// over the cap. Replica/cluster-specific flags have no additional effect on this
// single-node server (there is no stale-replica or cluster state).
constexpr uint32_t kFlagNoWrites = 1u << 0;
constexpr uint32_t kFlagAllowOom = 1u << 1;
constexpr uint32_t kFlagAllowStale = 1u << 2;
constexpr uint32_t kFlagNoCluster = 1u << 3;
constexpr uint32_t kFlagAllowCrossSlot = 1u << 4;

struct FlagName {
    const char* name;
    uint32_t bit;
};
constexpr FlagName kFlagNames[] = {
    {"no-writes", kFlagNoWrites},
    {"allow-oom", kFlagAllowOom},
    {"allow-stale", kFlagAllowStale},
    {"no-cluster", kFlagNoCluster},
    {"allow-cross-slot-keys", kFlagAllowCrossSlot},
};

std::atomic<uint64_t> g_thread_rebuilds{0};
std::atomic<uint64_t> g_ro_rejections{0};

struct FunctionDef {
    std::string name;
    std::string description;
    bool has_description = false;
    bool callable = true;  // last registration owns a case-folded callback
    uint32_t flags = 0;
};

struct LibraryDef {
    std::string name;
    std::string code;
    std::vector<FunctionDef> functions;  // sorted by name: FUNCTION LIST must be deterministic
    uint64_t callback_bytes = 0;         // what its callbacks hold in each interpreter
};
// The registry, its readers and the workers that run a library share one definition. Its address
// is its revision: REPLACE enters a new one even for identical source.
using LibraryRef = std::shared_ptr<const LibraryDef>;

// Function identifiers are ASCII case-insensitive; retain the registered spelling
// for introspection and diagnostic tags.
std::string function_key(std::string_view name) {
    std::string result(name);
    for (char& ch : result)
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return result;
}

// The same comparison without a copy.
struct FunctionNameHash {
    static constexpr unsigned char fold(unsigned char ch) {
        return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
    }
    size_t operator()(std::string_view name) const {
        size_t hash = 14695981039346656037ull;
        for (const unsigned char ch : name) hash = (hash ^ fold(ch)) * 1099511628211ull;
        return hash;
    }
};
struct FunctionNameEqual {
    bool operator()(std::string_view a, std::string_view b) const {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char x, char y) {
            return FunctionNameHash::fold(x) == FunctionNameHash::fold(y);
        });
    }
};

bool valid_function_name(std::string_view name) {
    return !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
               ch == '_';
    });
}

constexpr const char* kNameError =
    "Library names can only contain letters, numbers, or "
    "underscores(_) and must be at least one character long";

// ---- reply helpers ---------------------------------------------------------------------------

void reply_text_error(Op& op, std::string_view kind, std::string_view detail, bool trim = true) {
    std::string message(kind);
    if (!detail.empty()) {
        message.push_back(' ');
        message.append(detail);
    }
    reply_err(op.sink(), message.data(), message.size(), trim);
}

void reply_err_string(Op& op, const std::string& message) { reply_text_error(op, "ERR", message); }

void reply_wrong_args(Op& op, const char* sub) {
    char text[96];
    std::snprintf(text, sizeof(text), "wrong number of arguments for 'function|%s' command", sub);
    reply_text_error(op, "ERR", text);
}

void reply_bulk_string(Op& op, const std::string& value) {
    reply_bulk(op.sink(), Slice(value.data(), static_cast<uint32_t>(value.size())));
}

// ---- the process-wide library registry ---------------------------------------------------------

// Held: the final shutdown snapshot already copied the registry (see final_cut). Full: memory
// refuses what the libraries would add. Oom: an allocation failed.
enum class AddResult { Ok, LibraryExists, FunctionExists, Full, Oom, Held };

// An interpreter with no library in it. They all start alike, so the first FUNCTION LOAD measures it.
std::atomic<uint64_t> g_interpreter_bytes{0};

// The calling worker, whose configuration mailbox a memory check may read.
uint32_t current_worker() {
    const ThreadCtx* thread = command_local_thread();
    return thread ? thread->id() : 0;
}

thread_local bool t_function_replay = false;

class FunctionRegistry {
public:
    uint64_t generation() const { return generation_.load(std::memory_order_acquire); }
    // Counts the libraries that were deleted, replaced or flushed.
    uint64_t dropped() const { return dropped_.load(std::memory_order_acquire); }
    // Takes no lock: add() gets here through the server's memory check.
    uint64_t bytes() const {
        return Size{registry_bytes_.load(std::memory_order_relaxed),
                    interpreter_bytes_.load(std::memory_order_relaxed)}
            .total();
    }

    bool remove(Slice name, bool& held) {
        std::lock_guard<std::mutex> lock(mu_);
        held = final_cut_locked();
        if (held) return false;
        const auto it = libraries_.find(std::string(name.p, name.n));
        if (it == libraries_.end()) return false;
        size_ -= size_of(*it->second);
        forget(owners_, *it->second);
        libraries_.erase(it);
        ++dropped_;
        resize();
        publish_registry();
        return true;
    }

    // Commands respect the final shutdown cut; snapshot loads run before any cut exists.
    bool flush(bool respect_cut = false) {
        std::lock_guard<std::mutex> lock(mu_);
        if (respect_cut && final_cut_locked()) return false;
        clear();
        resize();
        ++flush_generation_;
        publish_registry();
        return true;
    }

    // Enters a whole set (FUNCTION LOAD's one library, FUNCTION RESTORE): either every library in
    // `incoming` lands or the registry is untouched. `replace` allows overwriting a library of the
    // same name. Function-name collisions are global across libraries, exactly as Redis defines
    // them. On a collision `detail` receives the offending library / function name. A command also
    // needs memory for what it adds. Boot and replay restore what was once admitted.
    AddResult add(std::vector<LibraryDef>&& incoming, bool flush_first, bool replace,
                  std::string& detail, bool command = false) {
        std::lock_guard<std::mutex> lock(mu_);
        if (command && final_cut_locked()) return AddResult::Held;
        try {
            Libraries libraries;
            Owners owners;
            Size size = flush_first ? Size{} : size_;
            for (LibraryDef& library : incoming) {
                const AddResult result = stage(libraries, owners, size, std::move(library),
                                               flush_first, replace, detail);
                if (result != AddResult::Ok) return result;
            }
            const uint64_t held = bytes();
            const bool any = !libraries.empty() || (!flush_first && !libraries_.empty());
            const uint64_t total = with_interpreter(size, any).total();
            Server* server = command_server();
            if (command && server && total > held &&
                multi_library_oom(*server, current_worker(), total - held))
                return AddResult::Full;
            owners_.reserve(owners_.size() + owners.size());
            // From here on nothing allocates.
            if (flush_first) clear();
            for (const auto& [name, library] : libraries) {
                const auto replaced = libraries_.find(name);
                if (replaced == libraries_.end()) continue;
                forget(owners_, *replaced->second);
                libraries_.erase(replaced);
                ++dropped_;
            }
            libraries_.merge(libraries);
            owners_.merge(owners);
            size_ = size;
            resize();
        } catch (const std::bad_alloc&) {
            return AddResult::Oom;
        }
        publish_registry();
        return AddResult::Ok;
    }

    // Lists every library for a worker or a dump, together with the generation the list was taken
    // at (read under the same lock, so the stamp cannot race ahead of the contents it describes).
    bool snapshot(std::vector<LibraryRef>& out, uint64_t& stamp,
                  uint64_t* flush_generation = nullptr, uint64_t* dropped = nullptr) const {
        try {
            std::lock_guard<std::mutex> lock(mu_);
            out.clear();
            out.reserve(libraries_.size());
            for (const auto& entry : libraries_) out.push_back(entry.second);
            stamp = generation_.load(std::memory_order_relaxed);
            if (flush_generation) *flush_generation = flush_generation_;
            if (dropped) *dropped = dropped_.load(std::memory_order_relaxed);
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }

    bool list(Slice library_name, bool by_name, std::vector<LibraryRef>& out) const {
        try {
            std::lock_guard<std::mutex> lock(mu_);
            out.clear();
            out.reserve(libraries_.size());
            for (const auto& entry : libraries_) {
                if (!by_name ||
                    command_glob_match(library_name, Slice(entry.first.data(), entry.first.size()),
                                       true))
                    out.push_back(entry.second);
            }
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }

    void counts(uint64_t& libraries, uint64_t& functions) const {
        std::lock_guard<std::mutex> lock(mu_);
        libraries = libraries_.size();
        functions = 0;
        for (const auto& entry : libraries_) functions += entry.second->functions.size();
    }

    // The final shutdown snapshot copies the registry once, at its cut. Registry commands are
    // IO-local, so the frozen shard owners that hold post-cut key writes do not stop them: from
    // this edge a command must wait, as a held key write does, until the server exits or the
    // save fails. The epoch ties the cut to that save; a later save attempt starts unfrozen.
    void final_cut(uint64_t epoch) {
        std::lock_guard<std::mutex> lock(mu_);
        final_cut_epoch_ = epoch;
    }
    bool frozen() const {
        std::lock_guard<std::mutex> lock(mu_);
        return final_cut_locked();
    }

    bool writes(Slice name, bool unknown) const {
        const Declared function = declared(name);
        return function.known ? !(function.flags & kFlagNoWrites) : unknown;
    }

    bool deny_oom(Slice name) const {
        const Declared function = declared(name);
        return function.known && !(function.flags & (kFlagAllowOom | kFlagNoWrites));
    }

private:
    using Libraries = std::map<std::string, LibraryRef>;
    // What libraries hold, here and in one worker's interpreter. Every worker may run every
    // library, and does so without asking for memory again.
    struct Size {
        uint64_t registry = 0, interpreter = 0;
        uint64_t total() const {
            const Server* server = command_server();
            return registry + (server ? server->nthreads() : 1) * interpreter;
        }
        Size& operator+=(const Size& other) {
            registry += other.registry;
            interpreter += other.interpreter;
            return *this;
        }
        Size& operator-=(const Size& other) {
            registry -= other.registry;
            interpreter -= other.interpreter;
            return *this;
        }
    };
    // Every registered name, folded, and the library it belongs to, whose own strings it borrows.
    using Owners = std::unordered_map<std::string_view, const LibraryDef*, FunctionNameHash,
                                      FunctionNameEqual>;
    static Size size_of(const LibraryDef& library) {
        Size size{sizeof(LibraryDef) + 2 * library.name.size() + library.code.size(),
                  library.callback_bytes};
        for (const FunctionDef& function : library.functions)
            size.registry += sizeof(function) + function.name.size() + function.description.size();
        return size;
    }
    static Size with_interpreter(Size size, bool any) {
        if (any) size.interpreter += g_interpreter_bytes.load(std::memory_order_relaxed);
        return size;
    }
    void resize() {
        const Size size = with_interpreter(size_, !libraries_.empty());
        registry_bytes_.store(size.registry, std::memory_order_relaxed);
        interpreter_bytes_.store(size.interpreter, std::memory_order_relaxed);
    }
    static void forget(Owners& owners, const LibraryDef& library) {
        for (const FunctionDef& function : library.functions) owners.erase(function.name);
    }
    void clear() {
        owners_.clear();
        libraries_.clear();
        size_ = {};
        ++dropped_;
    }
    static const LibraryDef* owner(const Owners& owners, std::string_view name) {
        const auto found = owners.find(name);
        return found == owners.end() ? nullptr : found->second;
    }
    const FunctionDef* callable(Slice name) const {
        const std::string_view wanted(name.p, name.n);
        if (const LibraryDef* library = owner(owners_, wanted))
            for (const FunctionDef& function : library->functions)
                if (function.callable && FunctionNameEqual{}(function.name, wanted))
                    return &function;
        return nullptr;
    }
    struct Declared {
        bool known = false;
        uint32_t flags = 0;
    };
    // What a function declares is asked for at the routing of its calls, by every worker. Each
    // remembers its recent answers for as long as the registry has not changed: a change becomes
    // visible by its generation, inside the mutex, and an answer keeps the generation it was
    // read at. Nothing here refers to a library, so a deleted one is not kept.
    Declared declared(Slice name) const {
        struct Answer {
            uint64_t generation = UINT64_MAX;
            uint32_t size = 0;
            Declared function;
            char name[40];
        };
        static constexpr size_t kAnswers = 16;
        static thread_local Answer answers[kAnswers];
        const std::string_view wanted(name.p, name.n);
        Answer* answer = nullptr;
        if (wanted.size() <= sizeof(Answer::name)) {
            answer = &answers[FunctionNameHash{}(wanted) % kAnswers];
            if (answer->generation == generation() &&
                std::string_view(answer->name, answer->size) == wanted)
                return answer->function;
        }
        std::lock_guard<std::mutex> lock(mu_);
        Declared result;
        if (const FunctionDef* function = callable(name)) result = {true, function->flags};
        if (answer) {
            answer->generation = generation_.load(std::memory_order_relaxed);
            answer->size = static_cast<uint32_t>(wanted.size());
            answer->function = result;
            if (!wanted.empty()) std::memcpy(answer->name, wanted.data(), wanted.size());
        }
        return result;
    }
    void bump();
    bool final_cut_locked() const {
        if (!final_cut_epoch_) return false;
        Server* server = command_server();
        return server && server->shutdown_snapshot_active() &&
               server->snapshot().epoch() == final_cut_epoch_;
    }

    // Called under the registry mutex, once for a successful batch.
    void publish_registry() {
        bump();
        if (auto* server = command_server()) server->invalidate_dispatch();
    }
    // Enters one library into `libraries` and `owners`, which add() then merges, after checking it
    // against them and against the registry. `size` follows.
    AddResult stage(Libraries& libraries, Owners& owners, Size& size, LibraryDef&& library,
                    bool flush_first, bool replace, std::string& detail) const {
        const auto staged = libraries.find(library.name);
        const auto standing = flush_first ? libraries_.end() : libraries_.find(library.name);
        if (!replace && (staged != libraries.end() || standing != libraries_.end())) {
            detail = library.name;
            return AddResult::LibraryExists;
        }
        for (const FunctionDef& mine : library.functions) {
            const LibraryDef* theirs = owner(owners, mine.name);
            if (!theirs && !flush_first) {
                theirs = owner(owners_, mine.name);
                if (theirs && libraries.contains(theirs->name)) theirs = nullptr;  // on its way out
            }
            if (theirs && theirs->name != library.name) {
                detail = mine.name;
                return AddResult::FunctionExists;
            }
        }
        LibraryRef entered = std::make_shared<LibraryDef>(std::move(library));
        if (staged != libraries.end()) {
            size -= size_of(*staged->second);
            forget(owners, *staged->second);
            libraries.erase(staged);
        } else if (standing != libraries_.end()) {
            size -= size_of(*standing->second);
        }
        size += size_of(*entered);
        for (const FunctionDef& function : entered->functions)
            owners.emplace(function.name, entered.get());
        libraries.emplace(entered->name, entered);
        return AddResult::Ok;
    }

    mutable std::mutex mu_;
    Libraries libraries_;
    Owners owners_;
    Size size_;  // of all libraries, without the interpreter itself
    std::atomic<uint64_t> registry_bytes_{0}, interpreter_bytes_{0};  // with it
    std::atomic<uint64_t> dropped_{0};
    std::atomic<uint64_t> generation_{0};
    uint64_t flush_generation_ = 0;  // guarded by mu_; published with the library snapshot
    uint64_t final_cut_epoch_ = 0;   // guarded by mu_; the shutdown save that copied us
};

FunctionRegistry g_functions;
// Successful FUNCTION LOAD/DELETE/FLUSH/RESTORE commands, as Redis's server.dirty++. Each is
// counted after its registry change: a snapshot reads its change cut before copying the
// registry, so a counted change is always in that copy. Replay and snapshot loads are not
// changes. Shard counters are atomic and only ever summed; shard 0 carries registry changes,
// which keeps the inlined save-schedule arithmetic unchanged.
void note_function_change() {
    if (Server* server = command_server()) server->shard(0).note_save_change();
}

// A registry command that met the final shutdown cut. Wait without applying it: a successful
// save stops the server, and the connection closes without an acknowledgement, as Redis never
// runs a command during its final save. A failed save clears the cut and the caller retries.
// A fused IO thread keeps its own executor's capture progressing while it waits.
//
// A FUNCTION child of EXEC runs on an owner, inside a task of that owner's executor: it cannot
// drive the executor from there, and the connection is not its to close. It leaves the wait to
// its caller, which returns to the child later (function_exec_child).
constinit thread_local bool t_function_exec_child = false;
constinit thread_local bool t_function_exec_held = false;

bool function_cut_wait() {
    if (t_function_exec_child) {
        t_function_exec_held = true;
        return false;
    }
    Server* server = command_server();
    ThreadCtx* thread = command_local_thread();
    while (g_functions.frozen()) {
        if (!server || server->shutting_down().load(std::memory_order_relaxed)) {
            if (Client* client = command_local_client()) client->mark_closing();
            return false;
        }
        if (thread) thread->progress_fused_executor();
        std::this_thread::yield();
    }
    return true;
}

// ---- the registration sandbox ------------------------------------------------------------------

struct RegisterSink {
    std::vector<FunctionDef>* defs = nullptr;  // metadata harvest (FUNCTION LOAD)
    bool store_callbacks = false;              // materialize into kRegistryFunctions
};

int fn_missing_index(lua_State* state) {
    const char* key = lua_type(state, 2) == LUA_TSTRING ? lua_tostring(state, 2) : "?";
    return luaL_error(state, "Script attempted to access nonexistent global variable '%s'", key);
}

bool field_to_string(lua_State* state, int index, std::string& out) {
    const int type = lua_type(state, index);
    if (type != LUA_TSTRING && type != LUA_TNUMBER) return false;
    size_t length = 0;
    const char* text = lua_tolstring(state, index, &length);
    out.assign(text, length);
    return true;
}

bool parse_flag_table(lua_State* state, int index, uint32_t& flags, const char*& error) {
    flags = 0;
    lua_pushnil(state);
    while (lua_next(state, index)) {
        if (lua_type(state, -1) != LUA_TSTRING) {
            lua_pop(state, 2);
            error = "unknown flag given";
            return false;
        }
        const char* text = lua_tostring(state, -1);
        bool known = false;
        for (const FlagName& flag : kFlagNames)
            if (!std::strcmp(text, flag.name)) {
                flags |= flag.bit;
                known = true;
                break;
            }
        lua_pop(state, 1);
        if (!known) {
            lua_pop(state, 1);
            error = "unknown flag given";
            return false;
        }
    }
    return true;
}

// redis.register_function, in both the positional and the named-argument form. Errors are raised
// as Lua errors; the caller's lua_pcall turns them into "Error registering functions: ..." with
// the exact Redis wording.
//
// They carry NO `user_function:N:` position prefix — Redis raises them from C, where luaL_error's
// luaL_where would add one — so this raises a bare string instead of calling luaL_error.
int register_error(lua_State* state, const char* message) {
    lua_pushstring(state, message);
    return lua_error(state);
}

int fn_register(lua_State* state) {
    auto* sink = static_cast<RegisterSink*>(lua_touserdata(state, lua_upvalueindex(1)));
    if (!sink || (!sink->defs && !sink->store_callbacks))
        return register_error(
            state, "redis.register_function can only be called on FUNCTION LOAD command");

    std::string name;
    std::string description;
    bool has_description = false;
    uint32_t flags = 0;
    int callback_index = 0;
    const int argc = lua_gettop(state);

    if (argc == 1) {
        if (!lua_istable(state, 1))
            return register_error(state,
                                  "calling redis.register_function with a single argument is "
                                  "only applicable to Lua table (representing named "
                                  "arguments).");
        // Named argument labels are case-insensitive. Normalize into a private
        // table, leaving the caller's iteration keys (including numbers) intact.
        lua_newtable(state);
        const int named = lua_gettop(state);
        lua_pushnil(state);
        while (lua_next(state, 1)) {
            if (!lua_isstring(state, -2)) {
                lua_pop(state, 2);
                return register_error(
                    state, "named argument key given to redis.register_function is not a string");
            }
            lua_pushvalue(state, -2);
            const char* text = lua_tostring(state, -1);
            const Slice label(text, std::strlen(text));
            const char* key = nullptr;
            for (const char* candidate : {"function_name", "callback", "flags", "description"})
                if (label.eq_icase(candidate)) {
                    key = candidate;
                    break;
                }
            lua_pop(state, 1);
            if (!key) {
                lua_pop(state, 2);
                return register_error(state, "unknown argument given to redis.register_function");
            }
            lua_pushvalue(state, -1);
            lua_setfield(state, named, key);
            lua_pop(state, 1);
        }

        lua_getfield(state, named, "function_name");
        if (lua_isnil(state, -1))
            return register_error(state,
                                  "redis.register_function must get a function name argument");
        if (!field_to_string(state, -1, name))
            return register_error(state,
                                  "function_name argument given to redis.register_function "
                                  "must be a string");
        lua_pop(state, 1);

        lua_getfield(state, named, "callback");
        if (lua_isnil(state, -1))
            return register_error(state, "redis.register_function must get a callback argument");
        if (!lua_isfunction(state, -1))
            return register_error(state,
                                  "callback argument given to redis.register_function must be "
                                  "a function");
        callback_index = lua_gettop(state);

        lua_getfield(state, named, "flags");
        if (!lua_isnil(state, -1)) {
            if (!lua_istable(state, -1))
                return register_error(state,
                                      "flags argument to redis.register_function must be a "
                                      "table representing function flags");
            const char* flag_error = nullptr;
            if (!parse_flag_table(state, lua_gettop(state), flags, flag_error))
                return register_error(state, flag_error);
        }
        lua_pop(state, 1);

        lua_getfield(state, named, "description");
        if (!lua_isnil(state, -1)) {
            if (!field_to_string(state, -1, description))
                return register_error(state,
                                      "description argument given to redis.register_function "
                                      "must be a string");
            has_description = true;
        }
        lua_pop(state, 1);
    } else if (argc == 2) {
        if (!field_to_string(state, 1, name))
            return register_error(state,
                                  "first argument to redis.register_function must be a string");
        if (!lua_isfunction(state, 2))
            return register_error(state,
                                  "second argument to redis.register_function must be a function");
        callback_index = 2;
    } else {
        return register_error(state, "wrong number of arguments to redis.register_function");
    }

    if (!valid_function_name(name)) return register_error(state, kNameError);
    const std::string lookup = function_key(name);

    if (sink->defs) {
        for (const FunctionDef& existing : *sink->defs)
            if (existing.name == name)
                return register_error(state, "Function already exists in the library");
        // Redis accepts differently cased names inside a library, although its
        // global case-insensitive dictionary exposes only one. Keep our routing
        // metadata tied to the same last registration used by the callback table.
        for (FunctionDef& existing : *sink->defs)
            if (function_key(existing.name) == lookup) existing.callable = false;
        FunctionDef def;
        def.name = name;
        def.description = description;
        def.has_description = has_description;
        def.flags = flags;
        sink->defs->push_back(std::move(def));
    }

    if (sink->store_callbacks) {  // into the table function_worker_load collects them in
        lua_getfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
        lua_pushlstring(state, lookup.data(), lookup.size());
        lua_createtable(state, 0, 3);
        lua_pushlstring(state, name.data(), name.size());
        lua_setfield(state, -2, "name");
        lua_pushvalue(state, callback_index);
        lua_setfield(state, -2, "cb");
        lua_pushnumber(state, static_cast<lua_Number>(flags));
        lua_setfield(state, -2, "flags");
        lua_rawset(state, -3);
        lua_pop(state, 1);
    }
    return 0;
}

void get_global_raw(lua_State* state, const char* name) {
    lua_pushvalue(state, LUA_GLOBALSINDEX);
    lua_pushstring(state, name);
    lua_rawget(state, -2);
    lua_remove(state, -2);
}

// Compiles and runs one library body. `redis` is swapped for a registration-only table for the
// duration, so a body that calls redis.call fails with the same message Redis produces. The
// callbacks it registers resolve `redis` from _G when they later run, and therefore see the real
// table with call/pcall/setresp.
bool run_library_body(lua_State* state, Slice code, RegisterSink& sink, bool& compile_failed,
                      std::string& error, uint32_t timeout_ms) {
    compile_failed = false;
    const int base = lua_gettop(state);
    // Lua 5.1 only skips a leading '#' line in luaL_loadfile, never in luaL_loadbuffer, so the
    // shebang has to go before compilation. Blank it IN PLACE (same byte count) rather than
    // slicing it off: every line number Lua reports then matches the source the operator sent,
    // which is what makes "user_function:2:" agree with Redis.
    std::string body;
    try {
        body.assign(code.p, code.n);
    } catch (const std::bad_alloc&) {
        error = "ERR out of memory";
        return false;
    }
    for (size_t i = 0; i < body.size() && body[i] != '\n'; i++) body[i] = ' ';
    if (luaL_loadbuffer(state, body.data(), body.size(), kFunctionChunkName) != 0) {
        size_t length = 0;
        const char* text = lua_tolstring(state, -1, &length);
        error = script_clean_error(text ? text : "compile error", text ? length : 13);
        lua_settop(state, base);
        compile_failed = true;
        return false;
    }
    const int chunk = lua_gettop(state);

    // Each library gets an environment proxy. During registration it contains
    // only redis; afterwards it resolves through the frozen runtime globals.
    // Already-created callbacks inherit this same proxy, including callbacks
    // that close over the registration table (whose permission is revoked).
    lua_newtable(state);
    const int environment = lua_gettop(state);
    auto* registration = new (lua_newuserdata(state, sizeof(RegisterSink))) RegisterSink(sink);
    const int registration_index = lua_gettop(state);
    lua_newtable(state);
    lua_pushvalue(state, registration_index);
    lua_pushcclosure(state, fn_register, 1);
    lua_setfield(state, -2, "register_function");
    get_global_raw(state, "redis");
    for (const char* field : {"log", "LOG_DEBUG", "LOG_VERBOSE", "LOG_NOTICE", "LOG_WARNING",
                              "REDIS_VERSION", "REDIS_VERSION_NUM"}) {
        lua_getfield(state, -1, field);
        lua_setfield(state, -3, field);
    }
    lua_pop(state, 1);
    lua_createtable(state, 0, 1);
    lua_pushcfunction(state, fn_missing_index);
    lua_setfield(state, -2, "__index");
    lua_enablereadonlytable(state, -1, 1);
    lua_setmetatable(state, -2);
    lua_enablereadonlytable(state, -1, 1);
    lua_setfield(state, environment, "redis");
    lua_newtable(state);
    const int environment_meta = lua_gettop(state);
    lua_pushcfunction(state, fn_missing_index);
    lua_setfield(state, environment_meta, "__index");
    lua_pushvalue(state, environment_meta);
    lua_setmetatable(state, environment);
    lua_enablereadonlytable(state, environment_meta, 1);
    lua_enablereadonlytable(state, environment, 1);
    lua_pushvalue(state, environment);
    lua_setfenv(state, chunk);
    lua_pushvalue(state, chunk);
    const int status = script_pcall_library(state, timeout_ms);
    *registration = RegisterSink{};
    lua_enablereadonlytable(state, environment, 0);
    // Install the immutable runtime globals once after revoking registration.
    // Callbacks inherit this table; direct fields avoid a proxy hop for every
    // redis/math/helper read. _G retains its interpreter-global identity.
    lua_pushnil(state);
    while (lua_next(state, LUA_GLOBALSINDEX)) {
        lua_pushvalue(state, -2);
        lua_pushvalue(state, -2);
        lua_rawset(state, environment);
        lua_pop(state, 1);
    }
    // FUNCTION FLUSH replaces CJSON's mutable configuration after registry sync.
    // Resolve that one changing root through the interpreter's globals.
    lua_pushnil(state);
    lua_setfield(state, environment, "cjson");
    lua_enablereadonlytable(state, environment, 1);
    lua_enablereadonlytable(state, environment_meta, 0);
    lua_pushvalue(state, LUA_GLOBALSINDEX);
    lua_setfield(state, environment_meta, "__index");
    lua_enablereadonlytable(state, environment_meta, 1);

    if (status != 0) {
        size_t length = 0;
        std::string message;
        if (lua_istable(state, -1)) {
            lua_pushliteral(state, "err");
            lua_rawget(state, -2);
            if (lua_isstring(state, -1)) {
                const char* text = lua_tolstring(state, -1, &length);
                message = script_clean_error(text, length);
            }
            lua_pop(state, 1);
        }
        if (message.empty()) {
            const char* text = lua_tolstring(state, -1, &length);
            message =
                "ERR " + script_clean_error(text ? text : "runtime error", text ? length : 13);
        }
        error = message;
        lua_settop(state, base);
        return false;
    }
    lua_settop(state, base);
    return true;
}

// ---- shebang parsing ----------------------------------------------------------------------------

bool parse_library_header(Slice source, std::string& engine, std::string& name,
                          std::string& error) {
    if (source.n < 2 || source.p[0] != '#' || source.p[1] != '!') {
        error = "Missing library metadata";
        return false;
    }
    uint32_t end = 0;
    while (end < source.n && source.p[end] && source.p[end] != '\n') end++;
    if (end == source.n || source.p[end] != '\n') {
        error = "Invalid library metadata";
        return false;
    }
    const std::string header(source.p, end);
    std::vector<std::string> fields;
    if (!cfg_split_args(header.c_str(), fields) || fields.empty()) {
        error = "Invalid library metadata";
        return false;
    }
    engine = fields[0].substr(2);
    bool named = false;
    for (size_t i = 1; i < fields.size(); ++i) {
        const auto& field = fields[i];
        if (field.size() >= 5 && Slice(field.data(), 5).eq_icase("name=")) {
            if (named) {
                error = "Invalid metadata value, name argument was given multiple times";
                return false;
            }
            name = field.substr(5);
            named = true;
        } else {
            error = "Invalid metadata value given: " +
                    script_clean_error(field.c_str(), std::strlen(field.c_str()));
            return false;
        }
    }
    if (!named) {
        error = "Library name was not given";
        return false;
    }
    if (!valid_function_name(name)) {
        error = kNameError;
        return false;
    }
    if (function_key(engine) != "lua") {
        error = "Engine '" + script_clean_error(engine.data(), engine.size()) + "' not found";
        return false;
    }
    return true;
}

// Validates one library source off the executor threads and harvests its registration metadata.
// timeout_ms bounds the body as Redis bounds FUNCTION LOAD; persisted-registry loads pass 0
// (Redis loads RDB/AOF libraries with timeout 0 too).
bool compile_library(Slice source, LibraryDef& library, std::string& error, uint32_t timeout_ms) {
    if (source.n > kLibraryMaxBytes) {
        error = "library payload exceeds the 1 MiB limit";
        return false;
    }
    std::string engine;
    if (!parse_library_header(source, engine, library.name, error)) return false;

    lua_State* state = script_new_sandbox_state();
    if (!state) {
        error = "out of memory";
        return false;
    }
    // Keep the callbacks as a worker does, to measure what each interpreter will hold.
    const auto held = [state] {
        lua_gc(state, LUA_GCCOLLECT, 0);
        return uint64_t(lua_gc(state, LUA_GCCOUNT, 0)) * 1024 + lua_gc(state, LUA_GCCOUNTB, 0);
    };
    lua_newtable(state);
    lua_setfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
    uint64_t empty = g_interpreter_bytes.load(std::memory_order_relaxed);
    if (!empty) g_interpreter_bytes.store(empty = held(), std::memory_order_relaxed);
    RegisterSink sink;
    sink.defs = &library.functions;
    sink.store_callbacks = true;
    bool compile_failed = false;
    std::string body_error;
    const bool ok = run_library_body(state, source, sink, compile_failed, body_error, timeout_ms);
    if (ok) library.callback_bytes = std::max(held(), empty) - empty;
    lua_close(state);
    if (!ok) {
        error = compile_failed ? "Error compiling function: " + body_error
                               : "Error registering functions: " + body_error;
        return false;
    }
    if (library.functions.empty()) {
        error = "No functions registered";
        return false;
    }
    std::sort(library.functions.begin(), library.functions.end(),
              [](const FunctionDef& a, const FunctionDef& b) { return a.name < b.name; });
    try {
        library.code.assign(source.p, source.n);
    } catch (const std::bad_alloc&) {
        error = "out of memory";
        return false;
    }
    return true;
}

// ---- one worker's libraries ----------------------------------------------------------------------

// A library's body runs in a worker's interpreter when one of its functions is first called there.
// If it fails, only that library is without callbacks on that worker.
struct WorkerLibrary {
    LibraryRef library;
    bool ready = false;     // its callbacks are in kRegistryFunctions
    std::string error;      // the last run failed with this
    uint64_t retry_ns = 0;  // and its next one is due from here
    uint64_t pause_ns = 0;
};
struct WorkerFunctions {
    std::map<std::string, WorkerLibrary> libraries;
    std::unordered_map<std::string, WorkerLibrary*> owners;  // by function_key
};
thread_local WorkerFunctions t_functions;
constinit thread_local uint64_t t_functions_generation = UINT64_MAX;
constinit thread_local uint64_t t_functions_dropped = 0;

// Moves the entry of one callable function between two tables on the stack. The registered
// spelling is a key of its own; any other one is folded at each call, so that no number of
// spellings grows the table.
void copy_function(lua_State* state, int from, int to, const FunctionDef& function) {
    const std::string lookup = function_key(function.name);
    lua_pushlstring(state, lookup.data(), lookup.size());
    lua_rawget(state, from);
    for (const std::string& key : {lookup, function.name}) {
        lua_pushlstring(state, key.data(), key.size());
        lua_pushvalue(state, -2);
        lua_rawset(state, to);
    }
    lua_pop(state, 1);
}

// Follows a registry change without running any library: an unchanged library keeps its callbacks
// and their state, the callbacks of a replaced or deleted one become garbage. SCRIPT FLUSH only
// drops EVAL chunks and never invalidates these registry roots.
bool function_worker_sync(lua_State* state, std::string& error) {
    if (t_functions_generation == g_functions.generation()) return true;
    const int base = lua_gettop(state);
    try {
        std::vector<LibraryRef> libraries;
        uint64_t stamp = 0, flush_generation = 0, dropped = 0;
        if (!g_functions.snapshot(libraries, stamp, &flush_generation, &dropped))
            throw std::bad_alloc();
        WorkerFunctions next;
        lua_getfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
        lua_newtable(state);
        for (const LibraryRef& library : libraries) {
            WorkerLibrary& entry = next.libraries[library->name];
            const auto known = t_functions.libraries.find(library->name);
            if (known != t_functions.libraries.end() && known->second.library == library)
                entry = known->second;
            else
                entry.library = library;
            for (const FunctionDef& function : library->functions) {
                if (!function.callable) continue;
                next.owners[function_key(function.name)] = &entry;
                if (entry.ready) copy_function(state, base + 1, base + 2, function);
            }
        }
        lua_setfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
        script_sync_function_helpers(state, flush_generation);
        for (const auto& [name, entry] : t_functions.libraries) {
            const auto kept = next.libraries.find(name);
            if (entry.ready && (kept == next.libraries.end() || !kept->second.ready))
                script_collect_functions();
        }
        t_functions = std::move(next);
        t_functions_generation = stamp;
        t_functions_dropped = dropped;
    } catch (const std::bad_alloc&) {
        lua_settop(state, base);
        error = "out of memory";
        return false;
    }
    lua_settop(state, base);
    g_thread_rebuilds.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// Runs the library that owns `lookup`, unless it has already run here.
bool function_worker_load(lua_State* state, const std::string& lookup, std::string& error) {
    const auto owner = t_functions.owners.find(lookup);
    if (owner == t_functions.owners.end()) {
        error = "Function not found";
        return false;
    }
    WorkerLibrary& entry = *owner->second;
    if (entry.ready) return true;
    if (entry.pause_ns && now_ns() < entry.retry_ns) {
        error = entry.error;
        return false;
    }
    const LibraryDef& library = *entry.library;
    const int base = lua_gettop(state);
    lua_getfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
    lua_newtable(state);
    lua_pushvalue(state, -1);
    lua_setfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
    RegisterSink sink;
    sink.store_callbacks = true;
    bool compile_failed = false;
    std::string body_error;
    // No deadline. Every library of the registry has a body that ran to its end, and a body sees
    // nothing but its own source and the registration table: it ends here as it ended there,
    // after the same instructions. A deadline of its own measured the worker instead, and a
    // library that had loaded in most of LOAD's time answered a timeout wherever the worker was
    // slower than the thread that loaded it: a shared core, a busy machine.
    const uint64_t began = now_ns();
    const bool ran = run_library_body(
        state, Slice(library.code.data(), static_cast<uint32_t>(library.code.size())), sink,
        compile_failed, body_error, 0);
    if (ran) {
        for (const FunctionDef& function : library.functions)
            if (function.callable) copy_function(state, base + 2, base + 1, function);
        entry.ready = true;
        entry.error.clear();
        entry.pause_ns = 0;
    } else {
        // What is left is a run that was killed or found no memory. Every caller gets this answer
        // until the worker has spent as long on other work as the failed run took, and twice as
        // long after each further failure. A replacement is a new library and starts afresh.
        error = entry.error = "Error materializing library " + library.name + ": " + body_error;
        entry.pause_ns =
            entry.pause_ns ? 2 * entry.pause_ns : std::max<uint64_t>(now_ns() - began, 1);
        entry.retry_ns = now_ns() + entry.pause_ns;
        script_collect_functions();
    }
    lua_pushvalue(state, base + 1);
    lua_setfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
    lua_settop(state, base);
    return ran;
}

// ---- FCALL --------------------------------------------------------------------------------------

template <bool kNotify, bool kReadonly, typename Prepare>
bool invoke_fcall(Shard& shard, Op& op, Prepare&& prepare) {
    script_latency_begin(shard, op);
    uint32_t key_first = 0, key_count = 0;
    if (!command_script_key_range(op, key_first, key_count)) {
        reply_text_error(op, "ERR", "invalid function key declaration");
        return true;
    }
    lua_State* state = script_thread_state(ScriptArgStyle::Params);
    if (!state) {
        reply_text_error(op, "ERR", "out of memory");
        return true;
    }
    std::string error;
    if (!function_worker_sync(state, error)) {
        reply_err_string(op, error);
        return true;
    }

    const Slice name = op.arg(1);
    lua_getfield(state, LUA_REGISTRYINDEX, kRegistryFunctions);
    lua_pushlstring(state, name.p, name.n);
    lua_rawget(state, -2);
    if (lua_isnil(state, -1)) {
        lua_pop(state, 1);
        const std::string lookup = function_key(std::string_view(name.p, name.n));
        if (!function_worker_load(state, lookup, error)) {
            lua_settop(state, 0);
            reply_err_string(op, error);
            return true;
        }
        lua_pushlstring(state, lookup.data(), lookup.size());
        lua_rawget(state, -2);
    }
    if (!lua_istable(state, -1)) {
        lua_settop(state, 0);
        reply_text_error(op, "ERR", "Function not found");
        return true;
    }
    lua_getfield(state, -1, "name");
    size_t registered_length = 0;
    const char* registered_name = lua_tolstring(state, -1, &registered_length);
    // The registry roots this immutable name until the next library sync.
    lua_pop(state, 1);
    lua_getfield(state, -1, "flags");
    const uint32_t flags = static_cast<uint32_t>(lua_tonumber(state, -1));
    lua_pop(state, 1);
    lua_getfield(state, -1, "cb");
    lua_replace(state, -3);  // callback takes the function-table slot
    lua_pop(state, 1);       // drop the entry table; the callback is now on top

    // A library can be replaced between IO admission and owner execution. Check
    // the selected callback's flags again before an AOF-error admission takes effect.
    if (__builtin_expect(shard.server() && shard.server()->aof().failed(), false) &&
        !(flags & kFlagNoWrites)) {
        lua_settop(state, 0);
        shard.server()->aof().reply_write_error(op);
        return true;
    }

    if (!(flags & (kFlagAllowOom | kFlagNoWrites)) &&
        !FunctionMemoryScope::admit(shard, key_count ? op.arg(key_first) : Slice{})) {
        lua_settop(state, 0);
        reply_maxmemory_oom(op);
        return true;
    }

    if (kReadonly && !(flags & kFlagNoWrites)) {
        lua_settop(state, 0);
        g_ro_rejections.fetch_add(1, std::memory_order_relaxed);
        reply_text_error(op, "ERR", "Can not execute a script with write flag using *_ro command.");
        return true;
    }

    auto invoke = [&] {
        ScriptInvocation call;
        call.key_first = key_first;
        call.key_count = key_count;
        call.style = ScriptArgStyle::Params;
        // no-writes makes the function read-only for EVERY caller, not only FCALL_RO (Redis 7).
        call.readonly = kReadonly || (flags & kFlagNoWrites) != 0;
        call.notify = kNotify && script_reports(shard, op);
        call.chunk = "user_function";
        call.tag = Slice(registered_name, registered_length);
        scriptcost::script_cost_note(7);
        script_execute(shard, op, call);
    };
    if constexpr (std::is_same_v<Prepare, std::nullptr_t>) {
        invoke();
    } else {
        // EXEC must prepare its private version under the same admission that
        // governs the callback. Keep this lookup/callback pair intact: a second
        // lookup could see different flags after a concurrent library update.
        FunctionMemoryScope memory_scope(shard.store(), true);
        if (!prepare()) {
            lua_settop(state, 0);
            return false;
        }
        invoke();
    }
    return true;
}

template <bool kNotify, bool kReadonly>
void cmd_fcall(Shard& shard, Op& op) {
    if constexpr (!kNotify)
        if (script_reports(shard, op)) return op.spec->handler_notify(shard, op);
    (void)invoke_fcall<kNotify, kReadonly>(shard, op, nullptr);
}

// ---- FUNCTION -------------------------------------------------------------------------------------

void reply_function_entry(Op& op, const LibraryDef& library, bool with_code) {
    const bool resp3 = op.resp3();
    reply_map_header(op.sink(), with_code ? 4 : 3, resp3);
    reply_bulk(op.sink(), Slice("library_name", 12));
    reply_bulk_string(op, library.name);
    reply_bulk(op.sink(), Slice("engine", 6));
    reply_bulk(op.sink(), Slice("LUA", 3));
    reply_bulk(op.sink(), Slice("functions", 9));
    reply_array_header(op.sink(), library.functions.size());
    for (const FunctionDef& fn : library.functions) {
        reply_map_header(op.sink(), 3, resp3);
        reply_bulk(op.sink(), Slice("name", 4));
        reply_bulk_string(op, fn.name);
        reply_bulk(op.sink(), Slice("description", 11));
        if (fn.has_description)
            reply_bulk_string(op, fn.description);
        else
            reply_null(op.sink(), resp3);
        reply_bulk(op.sink(), Slice("flags", 5));
        uint32_t count = 0;
        for (const FlagName& flag : kFlagNames)
            if (fn.flags & flag.bit) count++;
        reply_set_header(op.sink(), count, resp3);
        for (const FlagName& flag : kFlagNames)
            if (fn.flags & flag.bit) reply_simple(op.sink(), flag.name);
    }
    if (with_code) {
        reply_bulk(op.sink(), Slice("library_code", 12));
        reply_bulk_string(op, library.code);
    }
}

void function_list(Op& op) {
    Slice library_name;
    bool by_name = false;
    bool with_code = false;
    for (uint32_t i = 2; i < op.argc(); i++) {
        if (!with_code && op.arg(i).eq_icase("withcode")) {
            with_code = true;
            continue;
        }
        if (!by_name && op.arg(i).eq_icase("libraryname")) {
            if (i + 1 >= op.argc()) {
                reply_text_error(op, "ERR", "library name argument was not given");
                return;
            }
            library_name = op.arg(++i);
            by_name = true;
            continue;
        }
        char text[128];
        std::snprintf(text, sizeof(text), "Unknown argument %.*s",
                      static_cast<int>(std::min<uint32_t>(op.arg(i).n, 64)), op.arg(i).p);
        // Redis functionListCommand uses addReplyErrorSdsSafe: no trim.
        reply_text_error(op, "ERR", text, false);
        return;
    }
    std::vector<LibraryRef> libraries;
    if (!g_functions.list(library_name, by_name, libraries)) {
        reply_text_error(op, "ERR", "out of memory");
        return;
    }
    reply_array_header(op.sink(), libraries.size());
    for (const LibraryRef& library : libraries) reply_function_entry(op, *library, with_code);
}

void reply_function_stats(Op& op) {
    // Redis functionStatsCommand: BUSY while an EVAL script runs, else the running function's
    // name, command and duration. A body counts as running once past busy-reply-threshold, the
    // point from which Redis can process FUNCTION STATS at all.
    std::vector<std::string> running;
    uint64_t duration_ms = 0;
    Server* server = command_server();
    const int busy = server ? server->script_running_command(running, duration_ms) : 0;
    if (busy == 1) {
        reply_err(op.sink(), kScriptBusyEval);
        return;
    }
    uint64_t libraries = 0, functions = 0;
    g_functions.counts(libraries, functions);
    const bool resp3 = op.resp3();
    reply_map_header(op.sink(), 2, resp3);
    reply_bulk(op.sink(), Slice("running_script", 14));
    if (busy == 2) {
        reply_map_header(op.sink(), 3, resp3);
        reply_bulk(op.sink(), Slice("name", 4));
        reply_bulk_string(op, running[1]);
        reply_bulk(op.sink(), Slice("command", 7));
        reply_array_header(op.sink(), running.size());
        for (const auto& arg : running) reply_bulk_string(op, arg);
        reply_bulk(op.sink(), Slice("duration_ms", 11));
        reply_int(op.sink(), static_cast<long long>(duration_ms));
    } else {
        reply_null(op.sink(), resp3);
    }
    reply_bulk(op.sink(), Slice("engines", 7));
    reply_map_header(op.sink(), 1, resp3);
    reply_bulk(op.sink(), Slice("LUA", 3));
    reply_map_header(op.sink(), 2, resp3);
    reply_bulk(op.sink(), Slice("libraries_count", 15));
    reply_int(op.sink(), static_cast<long long>(libraries));
    reply_bulk(op.sink(), Slice("functions_count", 15));
    reply_int(op.sink(), static_cast<long long>(functions));
}

// ---- DUMP / RESTORE -------------------------------------------------------------------------------
// OUR OWN FRAME, not Redis's RDB-function payload: magic, version, one length-prefixed source blob
// per library, FNV-1a-64 trailer. Cross-server interchange with Redis is explicitly out of scope
// (documented); the round trip that matters is ours to ours, and rebuilding from source means a
// restored library is validated by the same path a LOAD takes.

void put_u32(std::string& out, uint32_t value) {
    uint8_t bytes[4];
    snapshot_put_u32(bytes, value);
    out.append(reinterpret_cast<const char*>(bytes), 4);
}

void function_dump(Op& op) {
    std::vector<LibraryRef> libraries;
    uint64_t stamp = 0;
    if (!g_functions.snapshot(libraries, stamp)) {
        reply_text_error(op, "ERR", "out of memory");
        return;
    }
    std::string payload(kDumpMagic, sizeof(kDumpMagic));
    put_u32(payload, static_cast<uint32_t>(libraries.size()));
    for (const LibraryRef& library : libraries) {
        put_u32(payload, static_cast<uint32_t>(library->code.size()));
        payload.append(library->code);
    }
    const uint64_t checksum =
        snapshot_checksum(reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    uint8_t trailer[8];
    snapshot_put_u64(trailer, checksum);
    payload.append(reinterpret_cast<const char*>(trailer), 8);
    reply_bulk_string(op, payload);
}

// Called with the registry mutex held, before the new generation is visible.
// A full post-image makes replay idempotent when a rewrite's base also captured
// the mutation. Increment records retain registry order and share the AOF's
// writer and durability frontier with key records.
void FunctionRegistry::bump() {
    Server* server = command_server();
    if (!t_function_replay && server && server->aof().recording()) {
        try {
            std::string payload(kDumpMagic, sizeof(kDumpMagic));
            put_u32(payload, static_cast<uint32_t>(libraries_.size()));
            for (const auto& [name, library] : libraries_) {
                put_u32(payload, static_cast<uint32_t>(library->code.size()));
                payload.append(library->code);
            }
            uint8_t trailer[8];
            snapshot_put_u64(trailer,
                             snapshot_checksum(reinterpret_cast<const uint8_t*>(payload.data()),
                                               payload.size()));
            payload.append(reinterpret_cast<const char*>(trailer), sizeof(trailer));
            if (payload.size() > UINT32_MAX - 40)
                server->aof().fail("FUNCTION journal record is too large");
            else
                server->aof().append_function_journal(Slice(payload));
        } catch (const std::bad_alloc&) {
            server->aof().fail("out of memory journaling FUNCTION registry");
        }
    }
    generation_.fetch_add(1, std::memory_order_release);
}

bool decode_dump(Slice payload, std::vector<std::string>& sources) {
    if (payload.n < sizeof(kDumpMagic) + 4 + 8) return false;
    if (std::memcmp(payload.p, kDumpMagic, sizeof(kDumpMagic)) != 0) return false;
    const auto* bytes = reinterpret_cast<const uint8_t*>(payload.p);
    const uint64_t stored = snapshot_get_u64(bytes + payload.n - 8);
    if (snapshot_checksum(bytes, payload.n - 8) != stored) return false;
    uint32_t pos = sizeof(kDumpMagic);
    const uint32_t count = snapshot_get_u32(bytes + pos);
    pos += 4;
    // Every source needs at least its four-byte length. Bound reserve by this frame's bytes,
    // not a library-count ceiling absent from LOAD/DUMP, and reject impossible counts before
    // allocating. Every structurally valid dump this server emits remains restorable.
    if (count > (payload.n - 8 - pos) / 4) return false;
    try {
        sources.clear();
        sources.reserve(count);
        for (uint32_t i = 0; i < count; i++) {
            if (payload.n - 8 - pos < 4) return false;
            const uint32_t length = snapshot_get_u32(bytes + pos);
            pos += 4;
            if (length > payload.n - 8 - pos) return false;
            sources.emplace_back(payload.p + pos, length);
            pos += length;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    return pos == payload.n - 8;
}

void function_restore(Op& op) {
    bool flush_first = false;
    bool replace = false;
    if (op.argc() == 4) {
        if (op.arg(3).eq_icase("flush"))
            flush_first = true;
        else if (op.arg(3).eq_icase("replace"))
            replace = true;
        else if (!op.arg(3).eq_icase("append")) {
            reply_text_error(op, "ERR",
                             "Wrong restore policy given, value should be either "
                             "FLUSH, APPEND or REPLACE.");
            return;
        }
    }
    std::vector<std::string> sources;
    if (!decode_dump(op.arg(2), sources)) {
        reply_text_error(op, "ERR", "DUMP payload version or checksum are wrong");
        return;
    }
    std::vector<LibraryDef> incoming;
    for (const std::string& source : sources) {
        LibraryDef library;
        std::string error;
        // Redis 7.4 restores with no deadline (rdbFunctionLoad passes timeout 0, so a looping
        // body never returns); RESTORE takes LOAD's bound here instead.
        if (!compile_library(Slice(source.data(), static_cast<uint32_t>(source.size())), library,
                             error, kFunctionLoadTimeoutMs)) {
            reply_err_string(op, error);
            return;
        }
        incoming.push_back(std::move(library));
    }
    std::string detail;
    for (;;)
        switch (g_functions.add(std::move(incoming), flush_first, replace, detail,
                                /*command=*/true)) {
            case AddResult::Held:
                if (function_cut_wait()) continue;
                return;
            case AddResult::Ok:
                note_function_change();
                reply_ok(op.sink());
                return;
            // Redis quotes the library name for LOAD and leaves it bare for RESTORE. Both shapes are
            // reproduced here rather than unified.
            case AddResult::LibraryExists:
                reply_err_string(op, "Library " + detail + " already exists");
                return;
            case AddResult::FunctionExists:
                reply_err_string(op, "Function " + detail + " already exists");
                return;
            case AddResult::Full:
                reply_maxmemory_oom(op);
                return;
            case AddResult::Oom:
                reply_text_error(op, "ERR", "out of memory");
                return;
        }
}

// LOAD and RESTORE are deny-oom commands: Redis refuses them before their handler runs.
bool function_refuse_full(Op& op) {
    Server* server = command_server();
    if (!server || !multi_library_oom(*server, current_worker())) return false;
    reply_maxmemory_oom(op);
    return true;
}

// Our own wording: the subcommand set is ours and the Redis help block is source we do not copy.
void reply_function_help(Op& op) {
    static constexpr const char* lines[] = {
        "FUNCTION <subcommand> [<arg> [value] [opt] ...]. Subcommands are:",
        "LOAD [REPLACE] <library code>",
        "    Register a library from source whose first line is `#!lua name=<library>`.",
        "DELETE <library name>",
        "    Drop one library and every function it registered.",
        "LIST [LIBRARYNAME <name>] [WITHCODE]",
        "    Report libraries, their functions, descriptions and flags; WITHCODE adds sources.",
        "STATS",
        "    Report the running script (always nil here) and per-engine library/function counts.",
        "KILL",
        "    Terminate eligible functions that have not executed a write;",
        "    eligible after busy-reply-threshold; writes make a function UNKILLABLE.",
        "FLUSH [ASYNC|SYNC]",
        "    Drop every library. Both modes are synchronous here.",
        "DUMP",
        "    Serialize every library into a self-describing payload (TomoKV's own frame).",
        "RESTORE <payload> [FLUSH|APPEND|REPLACE]",
        "    Reload libraries from a payload produced by FUNCTION DUMP on this server.",
        "HELP",
        "    Print this help.",
    };
    reply_array_header(op.sink(), sizeof(lines) / sizeof(lines[0]));
    for (const char* line : lines) reply_simple(op.sink(), line);
}

}  // namespace

// The forms that change the libraries, each of which writes a record.
bool function_logs(const Op& op) {
    if (op.argc() < 2 || !op.cmd_name().eq_icase("function")) return false;
    const Slice subcommand = op.arg(1);
    return subcommand.eq_icase("load") || subcommand.eq_icase("delete") ||
           subcommand.eq_icase("flush") || subcommand.eq_icase("restore");
}

namespace {
void cmd_function(Shard&, Op& op) {
    const Slice subcommand = op.arg(1);
    if (subcommand.eq_icase("load")) {
        if (op.argc() < 3) {
            reply_wrong_args(op, "load");
            return;
        }
        if (function_refuse_full(op)) return;
        bool replace = false;
        uint32_t code_arg = 2;
        for (; code_arg + 1 < op.argc(); ++code_arg) {
            if (!op.arg(code_arg).eq_icase("replace")) {
                const Slice option = op.arg(code_arg);
                // Preserve the raw suffix for the central Redis line builder:
                // pre-mapping CR/LF to spaces would defeat its trailing trim.
                reply_err_string(op, "Unknown option given: " + std::string(option.p, option.n));
                return;
            }
            replace = true;
        }
        std::vector<LibraryDef> library(1);
        std::string error;
        if (!compile_library(op.arg(code_arg), library[0], error, kFunctionLoadTimeoutMs)) {
            reply_err_string(op, error);
            return;
        }
        const std::string name = library[0].name;
        std::string detail;
        for (;;)
            switch (g_functions.add(std::move(library), /*flush_first=*/false, replace, detail,
                                    /*command=*/true)) {
                case AddResult::Held:
                    if (function_cut_wait()) continue;
                    return;
                case AddResult::Ok:
                    note_function_change();
                    reply_bulk_string(op, name);
                    return;
                case AddResult::LibraryExists:
                    reply_err_string(op, "Library '" + detail + "' already exists");
                    return;
                case AddResult::FunctionExists:
                    reply_err_string(op, "Function " + detail + " already exists");
                    return;
                case AddResult::Full:
                    reply_maxmemory_oom(op);
                    return;
                case AddResult::Oom:
                    reply_text_error(op, "ERR", "out of memory");
                    return;
            }
        return;
    }
    if (subcommand.eq_icase("delete")) {
        if (op.argc() != 3) {
            reply_wrong_args(op, "delete");
            return;
        }
        for (bool held = false; !g_functions.remove(op.arg(2), held);) {
            if (!held) {
                reply_text_error(op, "ERR", "Library not found");
                return;
            }
            if (!function_cut_wait()) return;
        }
        note_function_change();
        reply_ok(op.sink());
        return;
    }
    if (subcommand.eq_icase("flush")) {
        if (op.argc() > 3) {
            reply_err_string(op, "unknown subcommand or wrong number of arguments for '" +
                                     script_clean_error(subcommand.p, subcommand.n) +
                                     "'. Try FUNCTION HELP.");
            return;
        }
        if (op.argc() == 3 && !(op.arg(2).eq_icase("sync") || op.arg(2).eq_icase("async"))) {
            reply_text_error(op, "ERR", "FUNCTION FLUSH only supports SYNC|ASYNC option");
            return;
        }
        while (!g_functions.flush(/*respect_cut=*/true))
            if (!function_cut_wait()) return;
        note_function_change();  // even an empty registry, as Redis
        reply_ok(op.sink());
        return;
    }
    if (subcommand.eq_icase("list")) {
        function_list(op);
        return;
    }
    if (subcommand.eq_icase("stats")) {
        if (op.argc() != 2) {
            reply_wrong_args(op, "stats");
            return;
        }
        reply_function_stats(op);
        return;
    }
    if (subcommand.eq_icase("dump")) {
        if (op.argc() != 2) {
            reply_wrong_args(op, "dump");
            return;
        }
        function_dump(op);
        return;
    }
    if (subcommand.eq_icase("restore")) {
        if (op.argc() < 3) {
            reply_wrong_args(op, "restore");
            return;
        }
        if (function_refuse_full(op)) return;
        if (op.argc() > 4) {
            reply_err_string(op, "unknown subcommand or wrong number of arguments for '" +
                                     script_clean_error(subcommand.p, subcommand.n) +
                                     "'. Try FUNCTION HELP.");
            return;
        }
        function_restore(op);
        return;
    }
    if (subcommand.eq_icase("kill")) {
        if (op.argc() != 2) {
            reply_wrong_args(op, "kill");
            return;
        }
        script_kill_reply(op, true);
        return;
    }
    if (subcommand.eq_icase("help")) {
        if (op.argc() != 2) {
            reply_wrong_args(op, "help");
            return;
        }
        reply_function_help(op);
        return;
    }
    command_reply_subcommand_error(op, "FUNCTION");
}

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    // name       min max flags                                       handler      first last step
    {"FCALL", 3, -1,
     CmdFlags::Write | CmdFlags::CursorShard | CmdFlags::ScriptRoute | CmdFlags::MultiShard,
     cmd_fcall<false, false>, 3, -1, 1, notify_handler<cmd_fcall<true, false>>},
    {"FCALL_RO", 3, -1,
     CmdFlags::Readonly | CmdFlags::CursorShard | CmdFlags::ScriptRoute | CmdFlags::MultiShard,
     cmd_fcall<false, true>, 3, -1, 1, notify_handler<cmd_fcall<true, true>>},
    {"FUNCTION", 2, -1, CmdFlags::ConnLocal | CmdFlags::OrderedLocal | CmdFlags::Admin,
     cmd_function, 0, 0, 0},
};

}  // namespace

void function_final_cut(uint64_t epoch) { g_functions.final_cut(epoch); }

bool /* TOMO_TOOL_BIND function_snapshot_save */ function_snapshot_save(std::vector<uint8_t>& image,
                                                                        std::string& error) {
    try {
        std::vector<LibraryRef> libraries;
        uint64_t stamp = 0;
        if (!g_functions.snapshot(libraries, stamp)) throw std::bad_alloc();
        std::vector<std::string> sources;
        sources.reserve(libraries.size());
        for (const auto& library : libraries) sources.push_back(library->code);
        if (encode_function_records(sources, image)) return true;
        error = "function library image too large";
    } catch (const std::bad_alloc&) {
        error = "out of memory saving functions";
    }
    return false;
}

bool function_snapshot_load(Slice image, bool flush, bool replace, std::string& error) {
    try {
        std::vector<std::string> sources;
        if (!decode_function_records(image, sources)) {
            error = "invalid FUNCTION2 records";
            return false;
        }
        std::vector<LibraryDef> incoming;
        incoming.reserve(sources.size());
        for (const auto& code : sources) {
            LibraryDef library;
            // Boot-time registry load: no deadline, as Redis's RDB function load.
            if (!compile_library(Slice(code.data(), code.size()), library, error, 0)) return false;
            incoming.push_back(std::move(library));
        }
        if (sources.empty()) {
            if (flush) g_functions.flush();
            return true;
        }
        return g_functions.add(std::move(incoming), flush, replace, error) == AddResult::Ok;
    } catch (const std::bad_alloc&) {
        error = "out of memory loading functions";
        return false;
    }
}

bool function_restore_journal(Slice payload, std::string& error) {
    std::vector<std::string> sources;
    if (!decode_dump(payload, sources)) {
        error = "invalid AOF FUNCTION payload";
        return false;
    }
    std::vector<LibraryDef> incoming;
    try {
        for (const auto& source : sources) {
            LibraryDef library;
            // AOF replay: no deadline, as Redis replays FUNCTION LOAD from its AOF client.
            if (!compile_library(Slice(source), library, error, 0)) return false;
            incoming.push_back(std::move(library));
        }
    } catch (const std::bad_alloc&) {
        error = "out of memory replaying FUNCTION";
        return false;
    }
    struct ReplayScope {
        bool previous = t_function_replay;
        ReplayScope() { t_function_replay = true; }
        ~ReplayScope() { t_function_replay = previous; }
    } scope;
    if (g_functions.add(std::move(incoming), true, true, error) != AddResult::Ok) {
        if (error.empty()) error = "could not restore AOF FUNCTION registry";
        return false;
    }
    return true;
}

uint64_t function_library_bytes() { return g_functions.bytes(); }

void function_worker_refresh(lua_State* state) {
    // Callbacks of a library that has gone are garbage at once. A new library can wait for the
    // next call.
    if (t_functions_dropped == g_functions.dropped()) return;
    std::string error;
    (void)function_worker_sync(state, error);  // without memory for the list, the next call retries
}

FunctionStats function_stats() {
    FunctionStats stats;
    g_functions.counts(stats.libraries, stats.functions);
    stats.generation = g_functions.generation();
    stats.calls = scriptcost::script_cost_total(7);
    stats.thread_rebuilds = g_thread_rebuilds.load(std::memory_order_relaxed);
    stats.ro_rejections = g_ro_rejections.load(std::memory_order_relaxed);
    return stats;
}

bool function_is_fcall(const Op& op) {
    return op.spec && std::strncmp(op.spec->name, "FCALL", 5) == 0;
}

bool function_metadata_write(const Op& op) {
    const bool fallback = op.spec && (op.spec->flags & CmdFlags::Write);
    return op.argc() > 1 ? g_functions.writes(op.arg(1), fallback) : fallback;
}

bool function_metadata_deny_oom(const Op& op) {
    return op.argc() > 1 && g_functions.deny_oom(op.arg(1));
}

bool function_exec_child(Shard& shard, Op& op) {
    // Before the body of a LOAD is compiled and run for nothing.
    if (g_functions.frozen()) return false;
    t_function_exec_child = true;
    t_function_exec_held = false;
    cmd_function(shard, op);
    t_function_exec_child = false;
    // The cut came between the test above and the change: nothing was changed or answered.
    return !t_function_exec_held;
}

bool function_execute_exec(Shard& shard, Op& op, void* context, bool (*prepare)(void*)) {
    auto before_callback = [&] { return prepare(context); };
    const bool notify = script_reports(shard, op);
    const bool readonly = op.cmd_name().eq_icase("fcall_ro");
    if (readonly)
        return notify ? invoke_fcall<true, true>(shard, op, before_callback)
                      : invoke_fcall<false, true>(shard, op, before_callback);
    return notify ? invoke_fcall<true, false>(shard, op, before_callback)
                  : invoke_fcall<false, false>(shard, op, before_callback);
}

CommandTable functions_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

}  // namespace tomo
