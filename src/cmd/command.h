// command.h — the command table.
//
// A command is data, not a class. The dispatch path does one lookup and one indirect call; adding a
// type later means adding rows, not changing the machinery. Handlers write RESP straight into
// op.reply, so nothing here knows what a value is.
//
// KEY POSITION IS METADATA, not a parse-time discovery. The IO thread must know which arguments are
// keys BEFORE it can route, because routing happens before execution. v1 covers only single-key
// commands (first_key == 1); the multi-key forms need the key range so a command can be split
// across shards and reassembled, which is why the fields exist now rather than being added later.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include "../base/geometry.h"
#include "../core/client_budget.h"
#include "../base/slice.h"

namespace tomo {

// Cold compatibility control for the exact-layout PAD-A artifact. Production
// always returns true; the artifact builder patches only this function body.
bool clientcompat_post();

class Shard;
class Op;
class Client;

// Rank encoding for the held queue. No registry row assigns a scheduling cost.
// Active admission uses the owner history, with a separate hazard barrier.
enum class CommandLengthClass : uint8_t {
    Point = 0,
    SmallMulti = 1,
    Long = 2,
    Count = 3,
};

struct CmdFlags {
    static constexpr uint32_t Write = 1u << 0;  // mutates the keyspace
    static constexpr uint32_t Readonly = 1u << 1;
    static constexpr uint32_t Admin = 1u << 2;
    static constexpr uint32_t ConnLocal = 1u << 3;    // answered on the IO thread; never dispatched
    static constexpr uint32_t AllShards = 1u << 4;    // one public op, one owner task per shard
    static constexpr uint32_t RandomShard = 1u << 5;  // keyless op routed by the IO thread's PRNG
    static constexpr uint32_t CursorShard = 1u << 6;  // shard id is encoded in argv[1]'s cursor
    static constexpr uint32_t ConfigRoute = 1u
                                            << 7;  // GET is IO-local; SET fans out as control work
    // Growth commands, gated by the pre-execution maxmemory check (redis DENYOOM): if the shard is
    // over budget and eviction cannot bring it under, the command is refused with the exact OOM
    // reply BEFORE its handler runs. DEL/expiry/read commands stay ungated so an over-budget shard
    // can always be drained.
    static constexpr uint32_t DenyOom = 1u << 8;
    static constexpr uint32_t MultiShard = 1u << 9;  // command-specific scatter/gather lowering
    // Logically read-only command with a physical value update that needs snapshot pre-image
    // capture. PFCOUNT uses this for Redis's cached-cardinality bytes; it remains reported as
    // readonly and is not maxmemory admission gated.
    static constexpr uint32_t SnapshotWrite = 1u << 10;
    // EVAL/EVALSHA discover their declared KEYS range from argv[2]. Validation and routing happen
    // on IO; the resulting ordinary task executes the interpreter on exactly one shard owner.
    static constexpr uint32_t ScriptRoute = 1u << 11;
    static constexpr uint32_t PubSub = 1u << 12;  // IO-owned async command; never touches a shard
    // A blocking collection command is lowered before ordinary scatter routing.  Its issued ROB
    // slot is also a connection parse barrier until an owner supplies data or a timeout reply.
    static constexpr uint32_t Blocking = 1u << 13;
    static constexpr uint32_t Transaction = 1u << 14;  // MULTI/EXEC/WATCH controls, IO-owned
    static constexpr uint32_t AclExempt = 1u
                                          << 15;  // AUTH/HELLO/RESET/QUIT bypass ACL command bits
    // Set only on the registry's armed shadow rows. It consumes no Op storage and lets the
    // inherently-slower scatter/blocking/MULTI engines select their recording path without
    // putting a notification branch in ExLoop::execute. (Bit 15 went to AclExempt in the ACL
    // merge; the shadow-row flag moved to bit 16 — it is registry-internal, nothing serializes it.)
    static constexpr uint32_t NotifySelected = 1u << 16;
    // XREAD discovers its key half after the STREAMS token. The validated range is consumed by
    // ACL/MULTI/scatter without pretending the trailing ID half contains keys.
    static constexpr uint32_t StreamRoute = 1u << 17;
    // A connection-local command that must still observe same-connection PROGRAM order against
    // ops already dispatched to executors. ConnLocal handlers normally answer at parse time, so a
    // pipelined `EVAL x` + `SCRIPT EXISTS sha(x)` would ask the script store before the EVAL that
    // populates it had run. Commands carrying this bit wait for the ROB to drain first — the same
    // barrier the blocking lowering uses, and one predicted-false test inside a branch the
    // GET/SET path never enters. Set on SCRIPT and FUNCTION: both read or mutate state that
    // in-flight EVAL/EVALSHA/FCALL activations on the same connection produce or consume. Also set
    // on the commands that can start a save on this stack: it waits for a FLUSH, and that waits for
    // every older read, so none of this connection may still be open in the parse pass.
    static constexpr uint32_t OrderedLocal = 1u << 18;
    // CLIENT/MONITOR/RESET: connection-control commands whose implementation lives in the cold
    // climon translation unit. Marking them in the registry replaces a name comparison on the
    // ConnLocal path with a flag test on a word the dispatcher already holds. (Landed alongside
    // OrderedLocal, which claimed bit 18 first — merge trains assign flag bits, not lanes.)
    static constexpr uint32_t Climon = 1u << 19;
    // Container commands whose FIRST ARGUMENT decides whether a key is present at all: OBJECT
    // ENCODING <key> and XGROUP CREATE <key> ... route by argv[2], while their HELP arms have no
    // key. The row keeps the truthful first_key so ACL/MULTI still gate the keyed forms (both
    // bound their walk by argc), and rides CursorShard so the existing IO special-route hook
    // resolves the shard before dispatch. No new branch reaches the GET/SET path: the hook is the
    // one SCAN/EVAL/XREAD already pay for.
    // (Third lane to claim bit 18 this wave — reassigned to 20 at the train.)
    static constexpr uint32_t SubcmdRoute = 1u << 20;
    // WAIT on an unsatisfied replica count owns a reply deadline on the connection's IO thread.
    // It remains ConnLocal -- no shard is involved -- but the IO dispatcher publishes its ROB
    // slot unfinished and completes it from a cold deadline list.  Commands without this bit do
    // not enter that machinery; the test lives inside the already-cold ConnLocal branch.
    static constexpr uint32_t DeferredLocal = 1u << 21;
    // named flags (rather than command-name checks) so scripts/MULTI/loading keep one policy gate.
    static constexpr uint32_t NoScript = 1u << 22;
    static constexpr uint32_t NoMulti = 1u << 23;
    static constexpr uint32_t NoAsyncLoading = 1u << 24;
    // A read whose work grows with the object it reads and that can go on in slices once it has
    // found the object large (cmd/long_yield.h). Unlike YieldEligible the row stays plain: the
    // parser and the owner ask nothing more of a small read than of any other point command.
    static constexpr uint32_t Pausable = 1u << 25;
    // Exact hot-decode class for the fused parsing-thread read lane. The flag is deliberately
    // narrower than Readonly: it admits only plain GET and MGET, then applies the remaining
    // connection/store gates to every routed key before either command enters the lane.
    static constexpr uint32_t ReadLocalEligible = 1u << 26;
    // DEBUG SLEEP alone publishes a connection-local unfinished ROB slot and completes it from
    // IoLoop's cold timer list. This bit does not make DEBUG generally deferred: all other DEBUG
    // subcommands retain their synchronous control-plane path.
    static constexpr uint32_t DebugSleep = 1u << 27;
    // Boot-stamped from generated metadata. Only containers need persistent
    // child identity for CLIENT LIST; ordinary verbs use the retained ROB spec.
    static constexpr uint32_t ClientCommandName = 1u << 28;
    // CLIENT and MULTI preserve Redis's one-shot CLIENT CACHING choice.
    // Internal registry metadata; never exposed as a COMMAND flag.
    static constexpr uint32_t PreserveCaching = 1u << 29;
    // Owner continuations are implemented only for BITCOUNT and SCAN.
    static constexpr uint32_t YieldEligible = 1u << 30;
    // Internal, boot-selected hash view readers. Never implies the GET identity (RLE).
    static constexpr uint32_t ReadLocalHash = 1u << 31;
    // Admission metadata, stamped once before publishing the registry. BroadRoute
    // covers only arity-valid frames; missing-key error frames never reach admission.
    static constexpr uint64_t BroadRoute = 1ull << 37;
    static constexpr uint64_t AlwaysBroad = 1ull << 38;
    static constexpr uint64_t Publish = 1ull << 39;
    // A write without Redis's DENYOOM: never refused for memory, wherever it runs. Stamped from
    // the generated command metadata.
    static constexpr uint64_t NeverOom = 1ull << 53;
    // One key, in the first place, and no flag that asks for special treatment. The parser and the
    // owner take runs of such commands without the questions that the others need. Stamped once
    // from the row itself, on clean rows only.
    static constexpr uint64_t Plain = 1ull << 41;
    // Takes a list of keys, but is as plain as that when it is given one: DEL, UNLINK, EXISTS.
    static constexpr uint64_t PlainAlone = 1ull << 42;
    // Bits 43 to 47 hold the CommandVerb.
    static constexpr int VerbShift = 43;
    // Writes a result from other keys into a destination: its sources are read, and their misses
    // announced, before the destination changes.
    static constexpr uint64_t StoreResult = 1ull << 49;
    // Looks up every key before it changes one, so a key it finds expired is gone before its first
    // event.
    static constexpr uint64_t ReapsFirst = 1ull << 50;
    // Takes a whole key, or one element of a list, from one key to another. Keyspace events of the
    // two keys then come in an order of their own (notify_move_order).
    static constexpr uint64_t MovesKey = 1ull << 51;
    static constexpr uint64_t MovesElement = 1ull << 52;
};

// Every field of CommandSpec::flags. Two that share a bit make one command take itself for another, and
// two lanes of work can each take the same free bit without a conflict in the text.
namespace command_flag_fields {
constexpr uint64_t all[] = {
    CmdFlags::Write,
    CmdFlags::Readonly,
    CmdFlags::Admin,
    CmdFlags::ConnLocal,
    CmdFlags::AllShards,
    CmdFlags::RandomShard,
    CmdFlags::CursorShard,
    CmdFlags::ConfigRoute,
    CmdFlags::DenyOom,
    CmdFlags::MultiShard,
    CmdFlags::SnapshotWrite,
    CmdFlags::ScriptRoute,
    CmdFlags::PubSub,
    CmdFlags::Blocking,
    CmdFlags::Transaction,
    CmdFlags::AclExempt,
    CmdFlags::NotifySelected,
    CmdFlags::StreamRoute,
    CmdFlags::OrderedLocal,
    CmdFlags::Climon,
    CmdFlags::SubcmdRoute,
    CmdFlags::DeferredLocal,
    CmdFlags::NoScript,
    CmdFlags::NoMulti,
    CmdFlags::NoAsyncLoading,
    CmdFlags::ReadLocalEligible,
    CmdFlags::DebugSleep,
    CmdFlags::ClientCommandName,
    CmdFlags::PreserveCaching,
    CmdFlags::Pausable,
    CmdFlags::YieldEligible,
    CmdFlags::ReadLocalHash,
    CmdFlags::BroadRoute,
    CmdFlags::AlwaysBroad,
    CmdFlags::Publish,
    CmdFlags::NeverOom,
    CmdFlags::Plain,
    CmdFlags::PlainAlone,
    CmdFlags::StoreResult,
    CmdFlags::ReapsFirst,
    CmdFlags::MovesKey,
    CmdFlags::MovesElement,
    31ull << 32,                   // length class
    1ull << 40,                    // script_allowed
    31ull << CmdFlags::VerbShift,  // CommandVerb
    1ull << 48,                    // script_extended
    255ull << 56,                  // write-back class
};
constexpr bool disjoint() {
    uint64_t seen = 0;
    for (const uint64_t field : all) {
        if (!field || (seen & field)) return false;
        seen |= field;
    }
    return true;
}
static_assert(disjoint(), "two fields of CommandSpec::flags share a bit");
}  // namespace command_flag_fields

// The commands that shared code has to tell apart. Stamped into the row once, when the registry is
// built (command_verb_of), so that no path compares names.
enum class CommandVerb : uint8_t {
    Other,
    Subscribe,
    Unsubscribe,
    Psubscribe,
    Punsubscribe,
    Ssubscribe,
    Sunsubscribe,
    Publish,
    Spublish,
    Pubsub,
    Client,
    Monitor,
    Exec,
    FlushAll,
    FlushDb,
    SwapDb,
    Xgroup,
    Function,
    Sort,
    SortRo,
    Dbsize,
    Multi,
    Discard,
    Watch,
    Reset,
    Quit,
    Ping,
    Pfcount,
    Count
};
static_assert(static_cast<int>(CommandVerb::Count) <= 32, "five bits of CommandSpec::flags");

using CmdHandler = void (*)(Shard&, Op&);

// Registry placeholder pair for commands implemented by scatter/gather lowering.
void cmd_xshard_only(Shard& shard, Op& op);
void cmd_xshard_only_notify(Shard& shard, Op& op);

struct CommandSpec {
    const char* name;
    // Inclusive counts, including the command itself. max_arity == -1 means unbounded. Keeping both
    // bounds in the row avoids type handlers growing their own subtly different arity parsers.
    int32_t min_arity;
    int32_t max_arity;
    // The high word retains the old metadata bytes; its spare scheduler bits
    // carry broad admission. A full word (rather than a C++ bitfield) lets the
    // compiler test one bit without masking the entire field on every access.
    uint64_t flags;
    uint8_t length_class() const { return static_cast<uint8_t>(flags >> 32) & 31; }
    bool script_allowed() const { return flags & (1ull << 40); }
    bool script_extended() const { return flags & (1ull << 48); }
    CommandVerb verb() const { return static_cast<CommandVerb>(flags >> CmdFlags::VerbShift & 31); }
    uint8_t wb_class() const { return static_cast<uint8_t>(flags >> 56); }
    void set_length_class(uint8_t value) {
        flags = (flags & ~(31ull << 32)) | (uint64_t(value) << 32);
    }
    void set_script_allowed(bool value) {
        flags = (flags & ~(1ull << 40)) | (uint64_t(value) << 40);
    }
    void set_script_extended(bool value) {
        flags = (flags & ~(1ull << 48)) | (uint64_t(value) << 48);
    }
    void set_wb_class(uint8_t value) {
        flags = (flags & ~(255ull << 56)) | (uint64_t(value) << 56);
    }
    CmdHandler handler;

    // Key range within argv: [first_key, last_key] stepping by key_step.
    // last_key == -1 means "to the end of argv" (MGET, DEL, ...).
    int16_t first_key;
    int16_t last_key;
    int16_t key_step;

    // Dense boot-assigned id. Family tables leave this zero; commands.cc copies their rows into
    // registry-owned storage and assigns the final value before any server thread starts.
    uint16_t id = 0;

    // Cold registry tail. `handler` is always the clean specialization. The IO thread selects a
    // shadow row whose handler is `handler_notify` when its pass-local armed cache is true.
    CmdHandler handler_notify = nullptr;

    constexpr CommandSpec(const char* name_, int32_t min_arity_, int32_t max_arity_,
                          uint32_t flags_, CmdHandler handler_, int16_t first_key_,
                          int16_t last_key_, int16_t key_step_,
                          CmdHandler handler_notify_ = nullptr)
        : name(name_),
          min_arity(min_arity_),
          max_arity(max_arity_),
          flags(flags_ | (3ull << 56)),
          handler(handler_),
          first_key(first_key_),
          last_key(last_key_),
          key_step(key_step_),
          handler_notify(handler_notify_
                             ? handler_notify_
                             : (handler_ == cmd_xshard_only ? cmd_xshard_only_notify : handler_)) {}
};

// 48 = the ACL audit's measured 40 plus the notify v2 handler_notify tail pointer. Registry rows
// are cold read-only data; the lock exists to catch accidental growth, not to forbid deliberate.
static_assert(sizeof(CommandSpec) == 48);
static_assert(offsetof(CommandSpec, handler) == 24);
static_assert(offsetof(CommandSpec, first_key) == 32);

// Cold argument-dependent half of broad admission (containers and zero-key scripts).
bool command_broad_arguments(const Op& op);

inline CommandLengthClass command_length_class(const CommandSpec& spec) {
    return static_cast<CommandLengthClass>(spec.length_class());
}

inline bool command_is_read_local_mget(const CommandSpec& spec) {
    constexpr uint32_t kMgetClass = CmdFlags::ReadLocalEligible | CmdFlags::MultiShard;
    return (spec.flags & kMgetClass) == kMgetClass;
}

inline bool command_is_read_local_special(const CommandSpec& spec) {
    constexpr uint32_t mask =
        CmdFlags::ReadLocalEligible | CmdFlags::MultiShard | CmdFlags::ReadLocalHash;
    return (spec.flags & mask) != CmdFlags::ReadLocalEligible;
}

struct CommandTable {
    const CommandSpec* specs;
    size_t size;
};

// Redis registers container subcommands as commands in their own right. TomoKV keeps one registry
// row per public container, so cold handlers use these tables to recover the same per-subcommand
// arity names without growing CommandSpec or adding work to ordinary GET/SET dispatch.
enum class SubcommandArityError : uint8_t {
    WrongArgs,
    UnknownOrWrong,
    Syntax,
};

struct SubcommandArity {
    const char* name;
    int16_t min_arity;
    int16_t max_arity;
    SubcommandArityError error = SubcommandArityError::WrongArgs;
};

bool command_validate_subcommand(Op& op, const char* container, const SubcommandArity* table,
                                 size_t count);
// Resolve argv[0]|argv[1] in the generated Redis metadata, validate that child's advertised
// arity, and return its first-key argument (zero for a keyless arm). Returns false after writing
// the complete unknown-subcommand or child-arity reply.
bool command_validate_container_subcommand(Op& op, const CommandSpec& spec, int16_t& first_key);
// This cold gate records connection-local/container command identity and rejects
// SubcmdRoute children with bad generated arity. Unknown children continue
// to the cold AUTH/ACL hook (or the normal container handler), which emits the lookup error
// before checking authentication, matching Redis's processCommand order.
bool command_reply_container_subcommand_arity(Op& op, const CommandSpec& spec,
                                              Client* client = nullptr);
// The error for a name that is no command, with the name and the first arguments cut to Redis's 128
// bytes. For a container, what Redis says before anything else about a child that does not exist or
// has the wrong number of arguments; false when there is nothing to say.
void command_reply_unknown(Op& op);
bool command_reply_child_error(Op& op, const CommandSpec& spec);
// "POST" or "Host:" where a command belongs: a browser was made to talk to this port. Redis closes
// such a connection without a word.
bool command_is_cross_protocol(const Op& op);
// Cold Redis subcommand lookup/syntax errors, including bounded binary names.
void command_reply_subcommand_error(Op& op, const char* container, bool unknown = true);
void command_reply_subcommand_wrong_args(Op& op, const char* container, const char* subcommand);
// The outer registry still owns each container's broad bound so malformed requests fail before
// ACL/MULTI handling. This rare-path hook replaces only that already-taken generic error.
bool command_reply_container_outer_arity(Op& op, const CommandSpec& spec, bool unauthenticated);

// Every family owns its table; the registry calls every type table plus the server/admin table.
CommandTable string_command_table();
CommandTable hash_command_table();
CommandTable hash_ttl_command_table();
CommandTable hash_command_table_read_local();
CommandTable hash_ttl_command_table_read_local();
CommandTable list_command_table();
CommandTable set_command_table();
CommandTable zset_command_table();
CommandTable zset_ops_command_table();
CommandTable geo_command_table();
CommandTable stream_command_table();
CommandTable stream_group_command_table();
CommandTable server_command_table();
CommandTable scripting_command_table();
CommandTable functions_command_table();
CommandTable server_tail_command_table();
CommandTable slowlog_command_table();
CommandTable lcs_command_table();
CommandTable cmdgap_command_table();
CommandTable pfdebug_command_table();

// Built once before threads start. Lookup hashes the uppercase-normalized bytes into an open-
// addressed table; the load factor is capped at 1/2 so ordinary command names land in one probe.
bool command_registry_init(bool tls_enabled, bool fused_mode = false,
                           bool read_local_armed = false);

// Clean registry rows for the verbs command_lookup resolves inline. command_registry_init stamps
// them from the same rows the hash table indexes and re-checks the two against each other; they
// stay null before that, so a pre-init lookup is still "unknown", exactly as the hash probe says.
// Read on every dispatch and written only at boot, so it owns its cache line: no .bss neighbour
// that is written at runtime can false-share the GET pointer load.
struct alignas(64) HotCommandSpecs {
    const CommandSpec* get = nullptr;
    const CommandSpec* set = nullptr;
    const CommandSpec* del = nullptr;
    const CommandSpec* mget = nullptr;
    const CommandSpec* mset = nullptr;
    const CommandSpec* incr = nullptr;
    const CommandSpec* hgetall = nullptr;  // not resolved inline: the owner's prefetch asks for it
};
static_assert(sizeof(HotCommandSpecs) == 64);
extern HotCommandSpecs g_hot_command_specs;

// Clean registry rows only: a handler variant takes the full dispatcher. This is also the
// owner-side plan test.
[[gnu::always_inline]] inline bool plain_point(const CommandSpec* spec, uint32_t argc) {
    return spec &&
           ((spec->flags & CmdFlags::Plain) || ((spec->flags & CmdFlags::PlainAlone) && argc == 2));
}

// The cold entry: open-addressed probe of the uppercase-normalized name. Callers use
// command_lookup below, which reaches this only for a name the inline resolve did not claim.
const CommandSpec* command_lookup_registry(Slice name);

// Little-endian packed verb key with every byte OR 0x20. For an ASCII letter, OR 0x20 has exactly
// its two spellings as preimages ('G' 0x47 and 'g' 0x67 both give 0x67) and nothing else, and the
// length is matched first, so key equality against a canonical verb is byte-exact case-insensitive
// equality — the relation command_lookup_registry's ascii_upper compare implements — and no other
// byte string, binary or otherwise, can alias a hot verb. A 3-byte key carries 0x20 in its top byte.
inline constexpr uint32_t command_verb_key(char a, char b, char c, char d = ' ') {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) |
            (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
            (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
            (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24)) |
           0x20202020u;
}

// Command lookup. GET/SET/DEL and MGET/MSET/INCR resolve here, in registers, from the length the
// parser already established: no call, no frame, no canary, no stack round-trip. Every other verb,
// every other length, and the pre-init state take the out-of-line probe. The 3-byte key is built
// from an in-bounds 16-bit load plus one byte rather than a 3-byte memcpy: GCC lowers that memcpy
// to two narrow stack stores and a wider reload, which forces a frame and a store-forwarding stall
// on every GET.
// Always inlined so the parse loop never depends on the unit-growth heuristics (see the t_string.o
// inliner note in the Makefile).
__attribute__((always_inline)) inline const CommandSpec* command_lookup(Slice name) {
    if (name.n == 3) {
        uint16_t lo;
        std::memcpy(&lo, name.p, 2);  // one 16-bit load plus one byte: both inside the name
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        lo = __builtin_bswap16(lo);
#endif
        const uint32_t key = (static_cast<uint32_t>(lo) |
                              (static_cast<uint32_t>(static_cast<uint8_t>(name.p[2])) << 16)) |
                             0x20202020u;
        if (key == command_verb_key('G', 'E', 'T')) return g_hot_command_specs.get;
        if (key == command_verb_key('S', 'E', 'T')) return g_hot_command_specs.set;
        if (key == command_verb_key('D', 'E', 'L')) return g_hot_command_specs.del;
    } else if (name.n == 4) {
        uint32_t key;
        std::memcpy(&key, name.p, 4);  // one 32-bit load, never widened past the name
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        key = __builtin_bswap32(key);
#endif
        key |= 0x20202020u;
        if (key == command_verb_key('M', 'G', 'E', 'T')) return g_hot_command_specs.mget;
        if (key == command_verb_key('M', 'S', 'E', 'T')) return g_hot_command_specs.mset;
        if (key == command_verb_key('I', 'N', 'C', 'R')) return g_hot_command_specs.incr;
    }
    return command_lookup_registry(name);
}
inline bool command_arity_ok(const CommandSpec& spec, uint32_t argc) {
    return argc >= static_cast<uint32_t>(spec.min_arity) &&
           (spec.max_arity < 0 || argc <= static_cast<uint32_t>(spec.max_arity));
}
// Enumeration is dense. Persistence, ACLs, variants and counters use the stable id.
// Ordinal 199 is permanently unassigned and is never a public registry entry.
inline constexpr uint16_t kReservedCommandId = 199;
uint32_t command_registry_size();
inline uint32_t command_ordinal_extent() { return command_registry_size() + 1; }
const CommandSpec* command_registry_at(uint32_t index);
uint64_t command_acl_category_mask(const CommandSpec& spec);
const CommandSpec* command_notify_variant(const CommandSpec* spec);
const CommandSpec* command_tls_variant(const CommandSpec* spec);
// The row has an armed specialization, one that reports what it changes.
bool command_reports_changes(const CommandSpec& spec);
// Foreign fused SETs select an alternate handler without changing the owner-only handlers.
bool l4prebuild_policy(uint32_t bytes);
void l4prebuild_prepare_set(Op& op, uint32_t producer, uint32_t owner);
void l4prebuild_discard_set(Op& op);
const CommandSpec* l4prebuild_notify_spec();

// GET is the only ordinary executor handler that can create a FlatStore borrow. TLS selects these
// copy-only variants on the IO parse specialization, so the plaintext handler has no transport
// load or branch at all.
void cmd_get_tls(Shard&, Op&);
void cmd_get_tls_notify(Shard&, Op&);

// Larger single-key string/keyspace commands live with the shared owner helpers instead of the
// latency-sensitive string translation unit. Their registry rows remain in the string family.
void cmd_bitfield(Shard&, Op&);
void cmd_bitfield_notify(Shard&, Op&);
void cmd_bitfield_ro(Shard&, Op&);
void cmd_bitfield_ro_notify(Shard&, Op&);
class Server;
class Client;
class ThreadCtx;
struct Op;
struct PubSubEvent;
void reply_maxmemory_oom(Op& op);  // defined in t_string.cc, tomo:: linkage
// CONFIG SET of maxmemory, maxmemory-policy or maxmemory-samples runs one fragment on every
// shard owner. The executor running on this thread binds itself here for its whole tenure; each
// fragment calls it, so the owner's stores and admission/eviction state hold the committed values
// before that fragment completes, and therefore before the barrier's +OK. Cold: CONFIG only.
struct OwnerMemoryConfigHook {
    void* owner = nullptr;
    void (*apply)(void*) = nullptr;
};
inline constinit thread_local OwnerMemoryConfigHook owner_memory_config_hook{};
// Lets the connection-local admin commands read published per-shard counters.
void command_bind_server(Server* s);

// ConnLocal handlers retain the small, uniform CmdHandler ABI. IO binds this thread-local context
// only around the synchronous handler call; executors never see a Client or a socket.
void command_set_local_context(Client* client, ThreadCtx* thread);

// CLIENT metadata is owned by the connection's IO thread and keyed by process-unique id.  Scatter
// messages never carry Client pointers; they ask each IO owner to inspect only its own clients.
void command_client_connected(Client* client, const char* addr, const char* laddr, bool unix_socket,
                              uint64_t now_ms);
void command_client_disconnected(Client* client);
void command_client_closing(Client* client);
// Cold synchronized snapshot for a client that predates slowlog enable.
bool command_client_slowlog_identity(uint64_t id, std::string& addr, std::string& name);
// Runtime IO-owner handoff moves the thread-local CLIENT catalog as an extracted map node. The
// opaque handle owns that node between source and destination; no metadata field is reconstructed.
void* command_client_migration_extract(Client* client);
bool command_client_migration_install(void* catalog);
void command_client_migration_discard(void* catalog);
bool command_client_migration_reserve(uint32_t extra);
void command_client_set_subscriptions(Client* client, uint32_t channels, uint32_t patterns,
                                      uint32_t shard_channels);
std::string command_client_info_line(const Client& client, uint64_t now_ms);
bool command_client_filter_match(const Client& client, const PubSubEvent& event, uint64_t now_ms);
bool command_client_set_name(Client* client, Slice name);
std::string command_client_name(const Client* client);
bool command_client_set_info(Client* client, Slice option, Slice value);
// Eviction by the total of client memory is independent of output limits and data eviction.
void command_client_storage(Client& client, uint64_t storage, bool eligible);
// The connection, if the caller has it at hand. Otherwise it is looked up by its id, and the answer
// is whether there was one to charge.
bool command_client_arena(uint64_t id, Client* client, uint64_t bytes, bool acquire);
// Who goes when clients hold too much, for maxmemory-clients or because the system has no memory
// for replies (ClientBudget::choose). The other two are the steps of a round of that shortage.
using ClientVictim = ClientBudget<kMaxThreads>::Choice<Client>;
ClientVictim command_client_victim(Server& server, uint32_t io, Client* confirm = nullptr);
ClientBudget<kMaxThreads>::Report command_client_report(Server& server, uint32_t io,
                                                        uint64_t round);
void command_client_settle(Server& server, uint64_t round, uint64_t can_give);
void command_client_returned(uint64_t promised);
void command_client_budget_move(void* catalog, Client& client, uint32_t destination);
void command_client_set_no_evict(Client* client, bool enabled);
void command_client_set_no_touch(Client* client, bool enabled);
void command_client_set_pause_blocked(Client* client, bool enabled);
void command_client_note_command(Client* client, Op& op, const CommandSpec* spec = nullptr);
// MONITOR feed lines and CLIENT INFO share the owner-catalog peer address.
std::string command_client_addr(const Client* client);
// Mirror committed IO state in the same catalog that migrates with the connection.
void command_client_set_tracking_view(Client* client, int64_t redirect, bool bcast, bool broken);
void command_client_set_monitor(Client* client, bool enabled);
void command_client_reset_meta(Client* client);
// CLIENT subcommand arity error, shared by climon.cc and tracking.cc.
void climon_wrong_args(Op& op, const char* subcommand);
// Process-wide id -> live Client directory. The pointer is read only under the directory mutex and
// only to acquire-load Client::ifid_thread(), the connection ownership edge. Besides CLIENT
// UNBLOCK/TRACKING REDIRECT, stale notification deliveries use it after a migration has already
// moved the old owner's local catalog node.
void command_client_directory_add(Client* client, uint32_t io);
void command_client_directory_move(uint64_t id, uint32_t io);
void command_client_directory_remove(uint64_t id);
bool command_client_directory_find(uint64_t id, uint32_t& io);

// Redis glob matching is case-sensitive except for the explicitly insensitive command-name
// filters. ACL and pub/sub callers must keep the default: broadening either match is observable.
bool command_glob_match(Slice pattern, Slice text, bool nocase = false);
// A lone "*" names everything. KEYS and the SCAN family of Redis decide that before they ask the
// matcher, and it is more than a shortcut: the matcher answers false for "*" against the empty
// string (ours is a port of Redis's and keeps that), so only this test lets the key, field or
// member with the empty name be listed. Pub/sub and ACL patterns have no such test in Redis.
inline bool command_glob_all(Slice pattern) { return pattern.n == 1 && pattern.p[0] == '*'; }
// SCAN-family cursors use Redis's string2ull grammar, not canonical command integers.
bool command_parse_scan_cursor(Slice text, uint64_t& cursor);

// Special routing helpers. Validation writes a complete error reply into op on failure.
// `client` places a script without keys (script_keyless_shard); without it that is shard 0.
bool command_prepare_scan_route(Server& server, Op& op, uint32_t worker = UINT32_MAX,
                                uint64_t connection_id = 0, Client* client = nullptr);
// SubcmdRoute resolution for containers whose generated child row decides whether a key exists.
// Returns false after writing a complete reply into op — the IO caller then retires it without
// dispatching.
bool command_prepare_subcmd_route(Server& server, Op& op);
// Lets the server-tail translation unit reach the bound Server without duplicating the binding.
Server* command_server();
uint64_t command_proto_max_bulk_len();
// Transient command buffers have size_t indexing, not the string object's 32-bit ABI.
uint64_t command_proto_max_bulk_len_configured();
// Bound handler context. ConnLocal runs on IO; EXEC's ConfigRoute stage temporarily binds its
// parked client on shard 0's owner and restores the previous context afterwards.
ThreadCtx* command_local_thread();
Client* command_local_client();
// Live CONFIG table as (name, value) pairs, for CONFIG REWRITE.
void command_config_snapshot(std::vector<std::pair<std::string, std::string>>& out);
// Recovery-only policy: before CONFIG is initialized, use the parsed boot value.
bool command_aof_load_truncated(bool boot_value);
// CONFIG RESETSTAT. The resettable INFO counters are per-shard and per-thread single-writer
// values, so they are not zeroed in place: INFO subtracts a baseline this call captures. That
// keeps every counter's single-writer property intact and adds no cross-thread write.
void command_config_resetstat();
bool command_flush_options_valid(const Op& op);
bool command_validate_all_shards(Op& op);
bool command_config_routes_all_shards(Op& op, bool execution_boundary = false);
bool command_validate_config_set(Op& op);
bool command_config_apply_reply(Op& op);
bool command_config_set_part(Shard&, Op&, bool child);
// The password of the default user and the channels of new users, unless the CONFIG SET has failed.
// Inside EXEC they are set in their turn among the ACL, AUTH and HELLO commands, which act behind
// the data commands.
void command_config_set_users(const Op& op);
bool command_prepare_script_route(Server& server, Op& op, Client* client = nullptr,
                                  uint32_t worker = 0);
// Where a script without keys runs. It can reach no key, so any shard serves: one of `worker`,
// which parses the connection and is the calling thread, so that keyless scripts cost the worker
// whose clients send them. While older frames of the connection are in flight its last choice
// stands, because two shards would not keep the order of two scripts.
int32_t script_keyless_shard(Server& server, Client& client, uint32_t worker);
// Stack-owned route output; the digest prefix is copied before the cache reference expires.
struct ScriptRouteMetadata {
    bool can_write = false;
    char eval_digest[16] = {};
};
bool command_validate_script_route(Op& op, uint32_t& first, uint32_t& count,
                                   ScriptRouteMetadata* metadata = nullptr);
bool command_script_key_range(const Op& op, uint32_t& first, uint32_t& count);
void scripting_bind_server(Server* server);

// Registry placeholder for commands whose implementation is the multi-shard lowering itself.
// Reaching it as an ordinary single-shard handler is an internal routing error.
#if TOMO_STRICT_BUILD
// STRICT4MK: multi-key reader rows, flagged once at registry init by registry id.
// The parser's per-command cost for every other row is one table load.
// Keyed readers name all their keys in their arguments (key-scoped hold, item 4);
// Whole readers observe the whole keyspace or a cursor (connection hold).
enum class StrictReaderClass : uint8_t { None = 0, Keyed, Whole, Sort, Xread, Routed };
inline StrictReaderClass strict_reader_classes[256] = {};
inline bool strict_reader_name_eq(const char* a, const char* b) {
    for (; *a && *b; ++a, ++b)
        if ((*a | 0x20) != (*b | 0x20)) return false;
    return !*a && !*b;
}
// STRICT4FIX item 3: strict-order row bits, computed once per registry row so publication,
// the retirement check and the read contexts test a flag instead of comparing names. A row
// answers only for a spec carrying the name pointer it recorded (the registry entry and its
// notify/TLS copies); any other spec takes the original comparisons. No semantic change.
enum : uint8_t { kStrictRowNbWrite = 1, kStrictRowPfcount = 2 };
struct StrictOrderRow {
    const char* name = nullptr;
    uint8_t bits = 0;
};
inline StrictOrderRow strict_order_rows[256] = {};
// MKOPT: argument shape of the simple multi-key rows whose keys the key-overlap hold compares
// exactly: 1 = every argument is a key (MGET, EXISTS, TOUCH, DEL, UNLINK), 2 = key/value pairs
// (MSET, MSETNX). 0: any other row (the hold's earlier rules decide). MGET, EXISTS and TOUCH,
// the Keyed readers of shape 1, take the lean optimistic path.
inline uint8_t strict_lean_shapes[256] = {};
inline uint8_t strict_row_bits_slow(const CommandSpec& spec) {
    const bool pfcount = !std::strcmp(spec.name, "PFCOUNT");
    bool nb = false;  // the NB class: a Write, or a ScriptRoute that is not *_RO (N11: not PFCOUNT)
    if (!pfcount) {
        if (spec.flags & CmdFlags::ScriptRoute)
            nb = std::strcmp(spec.name, "EVAL_RO") && std::strcmp(spec.name, "EVALSHA_RO") &&
                 std::strcmp(spec.name, "FCALL_RO");
        else
            nb = spec.flags & CmdFlags::Write;
    }
    return uint8_t((nb ? kStrictRowNbWrite : 0) | (pfcount ? kStrictRowPfcount : 0));
}
inline uint8_t strict_row_bits(const CommandSpec& spec) {
    if (spec.id < 256) {
        const StrictOrderRow& row = strict_order_rows[spec.id];
        if (row.name == spec.name) return row.bits;
    }
    return strict_row_bits_slow(spec);
}
inline void strict_reader_classes_build(const CommandSpec* entries, size_t count) {
    static constexpr const char* keyed[] = {
        "mget",   "exists", "touch", "sunion",     "sinter", "sdiff",  "sintercard",
        "zunion", "zinter", "zdiff", "zintercard", "lcs",    "pfcount"};
    static constexpr const char* whole[] = {"keys", "dbsize", "randomkey", "sort_ro", "scan"};
    for (size_t i = 0; i < count; ++i) {
        const CommandSpec& entry = entries[i];
        if (entry.id >= 256) continue;
        StrictReaderClass cls = StrictReaderClass::None;
        for (const char* name : keyed)
            if (strict_reader_name_eq(entry.name, name)) cls = StrictReaderClass::Keyed;
        for (const char* name : whole)
            if (strict_reader_name_eq(entry.name, name)) cls = StrictReaderClass::Whole;
        if (strict_reader_name_eq(entry.name, "sort")) cls = StrictReaderClass::Sort;
        if (strict_reader_name_eq(entry.name, "xread")) cls = StrictReaderClass::Xread;
        if (strict_reader_name_eq(entry.name, "info")) cls = StrictReaderClass::Routed;
        strict_reader_classes[entry.id] = cls;
        strict_order_rows[entry.id] = {entry.name, strict_row_bits_slow(entry)};
        uint8_t shape = 0;
        for (const char* name : {"mget", "exists", "touch", "del", "unlink"})
            if (strict_reader_name_eq(entry.name, name)) shape = 1;
        for (const char* name : {"mset", "msetnx"})
            if (strict_reader_name_eq(entry.name, name)) shape = 2;
        strict_lean_shapes[entry.id] = shape;
    }
}
#endif
}  // namespace tomo
