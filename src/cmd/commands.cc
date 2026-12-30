// commands.cc — boot-built aggregate command index.
//
// Command ownership stays in t_*.cc. This file knows only how to validate and index rows, so the
// type lanes and server-compat lane can add commands without a central handler switch.
#include "command.h"
#include "script_allow.h"
#include "acl_categories_generated.h"
#include "cmdmeta.h"
#include "server_tail.h"
#include "slowlog.h"
#include "auth.h"
#include "../exec/op.h"
#include "../net/resp.h"
#include "../core/wblat.h"
#include "t_hash_readlocal.h"

#include <cstdio>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

namespace tomo {
namespace {

struct Registry {
    std::vector<CommandSpec> entries;
    std::vector<CommandSpec> notify_entries;
    std::vector<uint8_t> reports_changes;  // by id, see command_reports_changes
    std::vector<CommandSpec> tls_entries;
    std::vector<CommandSpec> tls_notify_entries;
    std::vector<const CommandSpec*> slots;
    uint64_t acl_categories[256] = {};
    uint32_t mask = 0;
    bool built = false;
};

Registry g_registry;

CommandVerb command_verb_of(const char* name) {
    static constexpr std::pair<const char*, CommandVerb> kVerbs[] = {
        {"SUBSCRIBE", CommandVerb::Subscribe},
        {"UNSUBSCRIBE", CommandVerb::Unsubscribe},
        {"PSUBSCRIBE", CommandVerb::Psubscribe},
        {"PUNSUBSCRIBE", CommandVerb::Punsubscribe},
        {"SSUBSCRIBE", CommandVerb::Ssubscribe},
        {"SUNSUBSCRIBE", CommandVerb::Sunsubscribe},
        {"PUBLISH", CommandVerb::Publish},
        {"SPUBLISH", CommandVerb::Spublish},
        {"PUBSUB", CommandVerb::Pubsub},
        {"CLIENT", CommandVerb::Client},
        {"MONITOR", CommandVerb::Monitor},
        {"EXEC", CommandVerb::Exec},
        {"FLUSHALL", CommandVerb::FlushAll},
        {"FLUSHDB", CommandVerb::FlushDb},
        {"SWAPDB", CommandVerb::SwapDb},
        {"XGROUP", CommandVerb::Xgroup},
        {"FUNCTION", CommandVerb::Function},
        {"SORT", CommandVerb::Sort},
        {"SORT_RO", CommandVerb::SortRo},
        {"DBSIZE", CommandVerb::Dbsize},
        {"MULTI", CommandVerb::Multi},
        {"DISCARD", CommandVerb::Discard},
        {"WATCH", CommandVerb::Watch},
        {"RESET", CommandVerb::Reset},
        {"QUIT", CommandVerb::Quit},
        {"PING", CommandVerb::Ping},
        {"PFCOUNT", CommandVerb::Pfcount},
    };
    for (const auto& [known, verb] : kVerbs)
        if (!std::strcmp(known, name)) return verb;
    return CommandVerb::Other;
}

void classify_nature(CommandSpec& spec) {
    spec.flags |= uint64_t(command_verb_of(spec.name)) << CmdFlags::VerbShift;
    // tests/v13_command_nature.cc compares this list with the key specifications of Redis: every
    // command that reads one key and overwrites another is either here or a named exception.
    for (const char* name : {"BITOP", "SINTERSTORE", "SUNIONSTORE", "SDIFFSTORE", "ZUNIONSTORE",
                             "ZINTERSTORE", "ZDIFFSTORE", "ZRANGESTORE", "SORT", "GEOSEARCHSTORE",
                             "GEORADIUS", "GEORADIUSBYMEMBER", "PFMERGE"})
        if (!std::strcmp(spec.name, name)) spec.flags |= CmdFlags::StoreResult;
    for (const char* name :
         {"RENAME", "RENAMENX", "MSETNX", "SMOVE", "LMOVE", "RPOPLPUSH", "BLMOVE", "BRPOPLPUSH"})
        if (!std::strcmp(spec.name, name)) spec.flags |= CmdFlags::ReapsFirst;
    for (const char* name : {"RENAME", "RENAMENX", "MOVE", "COPY"})
        if (!std::strcmp(spec.name, name)) spec.flags |= CmdFlags::MovesKey;
    for (const char* name : {"LMOVE", "RPOPLPUSH", "BLMOVE", "BRPOPLPUSH"})
        if (!std::strcmp(spec.name, name)) spec.flags |= CmdFlags::MovesElement;
}

void classify_broad_route(CommandSpec& spec) {
    if (spec.verb() == CommandVerb::Publish || spec.verb() == CommandVerb::Spublish)
        spec.flags |= CmdFlags::Publish;
    if (spec.flags & CmdFlags::StreamRoute) return;
    if (spec.first_key == 0) {
        for (const char* exempt : {"PING", "ECHO", "TIME", "LOLWUT", "COMMAND"})
            if (!std::strcmp(spec.name, exempt)) return;
        spec.flags |= CmdFlags::BroadRoute | CmdFlags::AlwaysBroad;
    } else if (spec.flags & (CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::ConfigRoute)) {
        spec.flags |= CmdFlags::BroadRoute | CmdFlags::AlwaysBroad;
    } else if (spec.first_key >= spec.min_arity || (spec.flags & CmdFlags::ScriptRoute)) {
        spec.flags |= CmdFlags::BroadRoute;
    }
}

inline uint8_t ascii_upper(uint8_t c) {
    return (c >= 'a' && c <= 'z') ? static_cast<uint8_t>(c - ('a' - 'A')) : c;
}

uint64_t command_hash(const char* p, size_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= ascii_upper(static_cast<uint8_t>(p[i]));
        h *= 1099511628211ULL;
    }
    h ^= n;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

const AclCommandCategoryDefinition* generated_acl_categories(const char* name) {
    size_t lo = 0, hi = kAclCommandCategoryCount;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int order = std::strcmp(kAclCommandCategories[mid].name, name);
        if (order < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < kAclCommandCategoryCount && !std::strcmp(kAclCommandCategories[lo].name, name)
               ? &kAclCommandCategories[lo]
               : nullptr;
}

bool command_equal(Slice input, const char* canonical) {
    const size_t n = std::strlen(canonical);
    if (input.n != n) return false;
    for (size_t i = 0; i < n; i++)
        if (ascii_upper(static_cast<uint8_t>(input.p[i])) !=
            ascii_upper(static_cast<uint8_t>(canonical[i])))
            return false;
    return true;
}

}  // namespace

HotCommandSpecs g_hot_command_specs;

bool command_hash_view_row_valid(const CommandSpec& row, uint64_t categories, bool armed) {
    uint64_t hash = 0, write = 0;
    for (const auto& category : kAclCategories) {
        if (!std::strcmp(category.name, "hash")) hash = category.bit;
        if (!std::strcmp(category.name, "write")) write = category.bit;
    }
    // Generic key replacement/deletion uses the store's hash-view hooks. This
    // registry check covers commands that can mutate the hash value itself,
    // irrespective of which command family registered them.
    if (!(categories & hash) ||
        !((categories & write) || (row.flags & (CmdFlags::Write | CmdFlags::ReadLocalHash))))
        return true;
    const CommandTable originals[] = {hash_command_table(), hash_ttl_command_table()};
    const CommandTable wrapped[] = {hash_command_table_read_local(),
                                    hash_ttl_command_table_read_local()};
    for (unsigned family = 0; family < 2; ++family) {
        if (originals[family].size != wrapped[family].size) return false;
        for (size_t i = 0; i < originals[family].size; ++i) {
            const auto& plain = originals[family].specs[i];
            if (std::strcmp(plain.name, row.name)) continue;
            const auto& selected = wrapped[family].specs[i];
            if (std::strcmp(plain.name, selected.name) || plain.handler == selected.handler ||
                plain.handler_notify == selected.handler_notify)
                return false;
            const auto& expected = armed ? selected : plain;
            return row.handler == expected.handler &&
                   row.handler_notify == expected.handler_notify &&
                   (row.flags & (CmdFlags::Write | CmdFlags::ReadLocalHash)) ==
                       (expected.flags & (CmdFlags::Write | CmdFlags::ReadLocalHash));
        }
    }
    return false;
}

bool command_registry_init(bool tls_enabled, bool fused_mode, bool read_local_armed) {
    (void)fused_mode;  // fused is the only mode of the default build
    if (g_registry.built) return true;
    CommandTable families[] = {
        string_command_table(),       hash_command_table(),        hash_ttl_command_table(),
        list_command_table(),         set_command_table(),         zset_command_table(),
        zset_ops_command_table(),     geo_command_table(),         stream_command_table(),
        stream_group_command_table(), server_command_table(),      scripting_command_table(),
        functions_command_table(),    server_tail_command_table(), slowlog_command_table(),
        lcs_command_table(),          cmdgap_command_table(),      pfdebug_command_table(),
    };
    if (read_local_armed) {
        const CommandTable selected[] = {hash_command_table_read_local(),
                                         hash_ttl_command_table_read_local()};
        for (unsigned f = 0; f < 2; ++f) {
            const auto& original = families[f + 1];
            const auto& armed = selected[f];
            if (original.size != armed.size) std::abort();
            for (size_t i = 0; i < original.size; ++i) {
                const auto& a = original.specs[i];
                const auto& b = armed.specs[i];
                if (std::strcmp(a.name, b.name) || a.min_arity != b.min_arity ||
                    a.max_arity != b.max_arity ||
                    a.flags != (b.flags & ~uint64_t(CmdFlags::ReadLocalHash)) ||
                    a.first_key != b.first_key || a.last_key != b.last_key ||
                    a.key_step != b.key_step || a.id != b.id ||
                    (b.flags & CmdFlags::ReadLocalEligible))
                    std::abort();
            }
            families[f + 1] = armed;
        }
    }
    size_t total = 0;
    for (const CommandTable& family : families) total += family.size;
    if (total <= kReservedCommandId || total + 1 > 255) {
        std::fprintf(stderr, "command registry exceeds the reserved 255 ACL command bits\n");
        return false;
    }
    size_t cap = 8;
    while (cap < total * 2) cap <<= 1;
    try {
        g_registry.slots.assign(cap, nullptr);
    } catch (const std::bad_alloc&) {
        return false;
    }
    g_registry.mask = static_cast<uint32_t>(cap - 1);

    try {
        g_registry.entries.reserve(total);
        for (const CommandTable& family : families)
            for (size_t i = 0; i < family.size; i++) {
                CommandSpec copy = family.specs[i];
                copy.set_script_allowed(script_allowed_at_boot(copy));
                copy.set_script_extended(copy.script_allowed() &&
                                         !script_legacy_name_allowed_at_boot(copy.name));
                if (const auto* metadata = command_metadata_lookup(Slice(copy.name));
                    metadata && command_metadata_is_container(*metadata))
                    copy.flags |= CmdFlags::ClientCommandName;
                else if (metadata &&
                         (command_metadata_never_oom(*metadata) ||
                          (copy.flags & CmdFlags::SnapshotWrite)))  // PFCOUNT keeps its count
                    copy.flags |= CmdFlags::NeverOom;
                // Only routing and mandatory progress survive registry construction.
                // No command name or deployment option predicts service.
                copy.set_wb_class(wblat::classify(copy));
                const AclCommandCategoryDefinition* categories =
                    generated_acl_categories(copy.name);
                if (!categories) {
                    std::fprintf(stderr, "missing generated ACL categories for '%s'\n", copy.name);
                    return false;
                }
                if (!command_hash_view_row_valid(copy, categories->categories, read_local_armed)) {
                    std::fprintf(stderr, "unwrapped hash-mutating registry row '%s'\n", copy.name);
                    return false;
                }
                copy.id = static_cast<uint16_t>(g_registry.entries.size());
                if (copy.id >= kReservedCommandId) ++copy.id;
                classify_nature(copy);
                classify_broad_route(copy);
                g_registry.acl_categories[copy.id] = categories->categories;
                g_registry.entries.push_back(copy);
            }
    } catch (const std::bad_alloc&) {
        g_registry.entries.clear();
        g_registry.notify_entries.clear();
        g_registry.tls_entries.clear();
        g_registry.tls_notify_entries.clear();
        g_registry.slots.clear();
        return false;
    }

#if TOMO_STRICT_BUILD
    strict_reader_classes_build(g_registry.entries.data(), g_registry.entries.size());
#endif
    try {
        for (auto& entry : g_registry.entries)
            if (!std::strcmp(entry.name, "CLIENT") ||
                (!std::strcmp(entry.name, "MULTI") && clientcompat_post()))
                entry.flags |= CmdFlags::PreserveCaching;
        constexpr uint32_t ordinary = CmdFlags::Write | CmdFlags::Readonly | CmdFlags::DenyOom |
                                      CmdFlags::ReadLocalEligible | CmdFlags::ReadLocalHash |
                                      CmdFlags::Pausable;
        for (auto& entry : g_registry.entries) {
            const auto special = static_cast<uint32_t>(entry.flags) & ~ordinary;
            if (entry.first_key != 1 || !(entry.flags & (CmdFlags::Write | CmdFlags::Readonly)))
                continue;
            if (entry.last_key == 1 && !special)
                entry.flags |= CmdFlags::Plain;
            else if (entry.last_key == -1 && entry.key_step == 1 &&
                     special == CmdFlags::MultiShard && entry.handler != cmd_xshard_only)
                entry.flags |= CmdFlags::PlainAlone;
        }
        // Variant arrays are indexed by the original ordinal on the hot path.
        const CommandSpec invalid(nullptr, 0, 0, 0, nullptr, 0, 0, 0);
        g_registry.notify_entries.assign(command_ordinal_extent(), invalid);
        g_registry.reports_changes.assign(command_ordinal_extent(), 0);
        for (const CommandSpec& entry : g_registry.entries) {
            g_registry.reports_changes[entry.id] = entry.handler != entry.handler_notify;
            auto& notify = g_registry.notify_entries[entry.id];
            notify = entry;
            notify.flags = (notify.flags | CmdFlags::NotifySelected) &
                           ~(CmdFlags::Plain | CmdFlags::PlainAlone);
            notify.handler = entry.handler_notify;
        }
    } catch (const std::bad_alloc&) {
        g_registry.entries.clear();
        g_registry.notify_entries.clear();
        g_registry.tls_entries.clear();
        g_registry.tls_notify_entries.clear();
        g_registry.slots.clear();
        return false;
    }
    if (tls_enabled) {
        try {
            g_registry.tls_entries = g_registry.notify_entries;
            g_registry.tls_notify_entries = g_registry.notify_entries;
            for (const CommandSpec& entry : g_registry.entries) {
                const auto i = entry.id;
                g_registry.tls_entries[i] = entry;
                if (std::strcmp(entry.name, "GET")) continue;
                g_registry.tls_entries[i].handler = cmd_get_tls;
                g_registry.tls_entries[i].handler_notify = cmd_get_tls_notify;
                g_registry.tls_notify_entries[i].handler = cmd_get_tls_notify;
                g_registry.tls_notify_entries[i].handler_notify = cmd_get_tls_notify;
            }
        } catch (const std::bad_alloc&) {
            g_registry.entries.clear();
            g_registry.notify_entries.clear();
            g_registry.tls_entries.clear();
            g_registry.tls_notify_entries.clear();
            g_registry.slots.clear();
            return false;
        }
    }
    if (g_registry.entries.size() != kAclCommandCategoryCount) {
        std::fprintf(stderr, "generated ACL category table has %zu rows for %zu commands\n",
                     kAclCommandCategoryCount, g_registry.entries.size());
        return false;
    }
    if (!command_metadata_init(g_registry.entries.data(), g_registry.entries.size())) {
        std::fprintf(stderr, "failed to build cold command metadata index\n");
        return false;
    }

    for (const CommandSpec& entry : g_registry.entries) {
        const CommandSpec* spec = &entry;
        const size_t n = std::strlen(spec->name);
        if (!std::strcmp(spec->name, "GET"))
            g_hot_command_specs.get = spec;
        else if (!std::strcmp(spec->name, "SET"))
            g_hot_command_specs.set = spec;
        else if (!std::strcmp(spec->name, "DEL"))
            g_hot_command_specs.del = spec;
        else if (!std::strcmp(spec->name, "MGET"))
            g_hot_command_specs.mget = spec;
        else if (!std::strcmp(spec->name, "MSET"))
            g_hot_command_specs.mset = spec;
        else if (!std::strcmp(spec->name, "INCR"))
            g_hot_command_specs.incr = spec;
        else if (!std::strcmp(spec->name, "HGETALL"))
            g_hot_command_specs.hgetall = spec;
        if (n == 0 || spec->min_arity < 1 ||
            (spec->max_arity >= 0 && spec->max_arity < spec->min_arity) || spec->first_key < 0 ||
            spec->key_step < 0 ||
            (!(spec->flags & (CmdFlags::ConnLocal | CmdFlags::AllShards | CmdFlags::RandomShard |
                              CmdFlags::CursorShard | CmdFlags::ConfigRoute | CmdFlags::MultiShard |
                              CmdFlags::ScriptRoute)) &&
             spec->first_key >= spec->min_arity)) {
            std::fprintf(stderr, "invalid command registry row '%s'\n", spec->name);
            return false;
        }
        size_t pos = command_hash(spec->name, n) & g_registry.mask;
        while (g_registry.slots[pos]) {
            if (command_equal(Slice(spec->name, static_cast<uint32_t>(n)),
                              g_registry.slots[pos]->name)) {
                std::fprintf(stderr, "duplicate command registry row '%s'\n", spec->name);
                return false;
            }
            pos = (pos + 1) & g_registry.mask;
        }
        g_registry.slots[pos] = spec;
    }
    g_registry.built = true;
    // The inline resolve in command_lookup bypasses the table for these rows, so pin the two to
    // each other here: a renamed or dropped row fails at boot, not as a divergent wire reply.
    static constexpr const char* kHotVerbs[] = {"GET", "SET", "DEL", "MGET", "MSET", "INCR"};
    for (const char* verb : kHotVerbs) {
        const Slice name(verb, static_cast<uint32_t>(std::strlen(verb)));
        if (command_lookup(name) != command_lookup_registry(name)) {
            std::fprintf(stderr, "hot command row '%s' disagrees with the registry\n", verb);
            g_registry.built = false;
            return false;
        }
    }
    return true;
}

const CommandSpec* command_lookup_registry(Slice name) {
    if (!g_registry.built || name.n == 0) return nullptr;
    size_t pos = command_hash(name.p, name.n) & g_registry.mask;
    for (size_t probes = 0; probes < g_registry.slots.size(); probes++) {
        const CommandSpec* spec = g_registry.slots[pos];
        if (!spec) return nullptr;
        if (command_equal(name, spec->name)) return spec;
        pos = (pos + 1) & g_registry.mask;
    }
    return nullptr;
}

namespace {

void append_ascii_lower(std::string& out, const char* text) {
    for (; *text; text++) {
        char ch = *text;
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
        out.push_back(ch);
    }
}

void reply_metadata_subcommand_wrong_args(Op& op, const CommandSpec& spec,
                                          const CommandMetadata& metadata) {
    const char* separator = std::strchr(command_metadata_name(metadata).p, '|');
    command_reply_subcommand_wrong_args(op, spec.name, separator ? separator + 1 : spec.name);
}

}  // namespace

// Client libraries and humans both read this line to tell a typo from an unsupported command. The
// shape is exact: each argument is quoted and followed by one space, the list stops once it reaches
// 128 bytes, and the argument that crosses that line is cut to what is left of it (so the trailing
// space is always there, also with no arguments at all).
void command_reply_unknown(Op& op) {
    std::string message = "ERR unknown command '";
    // As printf's %.*s in Redis: at most so many bytes, and none behind a zero byte.
    const auto append = [&](Slice text, size_t most) {
        most = std::min<size_t>(most, text.n);
        const void* zero = most ? std::memchr(text.p, 0, most) : nullptr;
        message.append(text.p, zero ? static_cast<const char*>(zero) - text.p : most);
    };
    append(op.cmd_name(), 128);
    message += "', with args beginning with: ";
    const size_t begin = message.size();
    for (uint32_t i = 1; i < op.argc() && message.size() - begin < 128; i++) {
        const size_t room = 128 - (message.size() - begin);
        message += '\'';
        append(op.arg(i), room);
        message += "' ";
    }
    reply_err(op.sink(), message.c_str());
}

bool command_reply_child_error(Op& op, const CommandSpec& spec) {
    if (op.argc() < 2 || !command_metadata_for(spec)) return false;
    const CommandMetadata* metadata = command_metadata_resolve(op, 0);
    if (metadata && (!command_metadata_is_subcommand(*metadata) ||
                     command_metadata_arity_ok(*metadata, op.argc())))
        return false;
    if (metadata)
        reply_metadata_subcommand_wrong_args(op, spec, *metadata);
    else
        command_reply_subcommand_error(op, spec.name);
    return true;
}

bool command_is_cross_protocol(const Op& op) {
    const Slice name = op.cmd_name();
    return name.eq_icase("post") || name.eq_icase("host:");
}

void command_reply_subcommand_error(Op& op, const char* container, bool unknown) {
    // Redis formats argv[1] with %.128s, then sanitizes CR/LF in the complete
    // error. Bound the echoed bytes and stop at NUL without truncating HELP.
    const Slice subcommand = op.arg(1);
    size_t length = 0;
    while (length < subcommand.n && length < 128 && subcommand.p[length]) ++length;
    std::string message = unknown ? "ERR unknown subcommand '"
                                  : "ERR unknown subcommand or wrong number of arguments for '";
    message.append(subcommand.p, length);
    message += "'. Try ";
    message += container;
    message += " HELP.";
    reply_err(op.sink(), message.c_str());
}

void command_reply_subcommand_wrong_args(Op& op, const char* container, const char* subcommand) {
    std::string message = "ERR wrong number of arguments for '";
    append_ascii_lower(message, container);
    message.push_back('|');
    append_ascii_lower(message, subcommand);
    message += "' command";
    reply_err(op.sink(), message.c_str());
}

bool command_validate_subcommand(Op& op, const char* container, const SubcommandArity* table,
                                 size_t count) {
    const Slice subcommand = op.arg(1);
    for (size_t i = 0; i < count; i++) {
        const SubcommandArity& entry = table[i];
        if (!command_equal(subcommand, entry.name)) continue;
        const bool valid =
            op.argc() >= static_cast<uint32_t>(entry.min_arity) &&
            (entry.max_arity < 0 || op.argc() <= static_cast<uint32_t>(entry.max_arity));
        if (valid) return true;
        if (entry.error == SubcommandArityError::UnknownOrWrong)
            command_reply_subcommand_error(op, container, false);
        else if (entry.error == SubcommandArityError::Syntax)
            reply_syntax(op.sink());
        else
            command_reply_subcommand_wrong_args(op, container, entry.name);
        return false;
    }
    command_reply_subcommand_error(op, container);
    return false;
}

bool command_validate_container_subcommand(Op& op, const CommandSpec& spec, int16_t& first_key) {
    const CommandMetadata* metadata = command_metadata_resolve(op, 0);
    if (!metadata || !command_metadata_is_subcommand(*metadata)) {
        command_reply_subcommand_error(op, spec.name);
        return false;
    }
    if (!command_metadata_arity_ok(*metadata, op.argc())) {
        reply_metadata_subcommand_wrong_args(op, spec, *metadata);
        return false;
    }
    first_key = command_metadata_first_key(*metadata);
    return true;
}

bool command_reply_container_subcommand_arity(Op& op, const CommandSpec& spec, Client* client) {
    if (client) command_client_note_command(client, op, &spec);
    // The existing cold dispatch branch also captures connection-local command
    // identity. Keep its handlers' established arity/admission order unchanged.
    if (!(spec.flags & CmdFlags::SubcmdRoute)) return false;
    const CommandMetadata* metadata = command_metadata_resolve(op, 0);
    if (!metadata || !command_metadata_is_subcommand(*metadata) ||
        command_metadata_arity_ok(*metadata, op.argc()))
        return false;
    reply_metadata_subcommand_wrong_args(op, spec, *metadata);
    return true;
}

bool command_reply_container_outer_arity(Op& op, const CommandSpec& spec, bool unauthenticated) {
    if (auth_arity_reply(op, spec, unauthenticated, true)) return true;
    if (op.argc() < 2) return false;
    if (spec.flags & CmdFlags::SubcmdRoute) {
        int16_t first_key = 0;
        // Recover the child-specific error on a rejected container frame.
        // Variadic tails (MEMORY USAGE, XINFO STREAM) reach their own handlers.
        if (command_validate_container_subcommand(op, spec, first_key)) reply_syntax(op.sink());
        return true;
    }
    if (!std::strcmp(spec.name, "SLOWLOG")) {
        (void)slowlog_validate_container_subcommand(op, true);
        return true;
    }
    return false;
}

uint32_t command_registry_size() { return static_cast<uint32_t>(g_registry.entries.size()); }

__attribute__((noinline)) bool command_broad_arguments(const Op& op) {
    if (static_cast<uint32_t>(op.spec->first_key) >= op.argc()) return true;
    if (!(op.spec->flags & CmdFlags::ScriptRoute)) return false;
    const Slice count = op.arg(2);
    for (uint32_t i = 0; i < count.n; ++i)
        if (count.p[i] != '0' && !(i == 0 && (count.p[i] == '-' || count.p[i] == '+')))
            return false;
    return true;
}

const CommandSpec* command_registry_at(uint32_t index) {
    return index < g_registry.entries.size() ? &g_registry.entries[index] : nullptr;
}

uint64_t command_acl_category_mask(const CommandSpec& spec) {
    return g_registry.acl_categories[spec.id];
}

const CommandSpec* command_notify_variant(const CommandSpec* spec) {
    return spec && spec->id < g_registry.notify_entries.size()
               ? &g_registry.notify_entries[spec->id]
               : spec;
}

bool command_reports_changes(const CommandSpec& spec) {
    return spec.id < g_registry.notify_entries.size() && g_registry.reports_changes[spec.id];
}

const CommandSpec* command_tls_variant(const CommandSpec* spec) {
    if (!spec || g_registry.tls_entries.empty() || spec->id >= g_registry.tls_entries.size())
        return spec;
    return (spec->flags & CmdFlags::NotifySelected) ? &g_registry.tls_notify_entries[spec->id]
                                                    : &g_registry.tls_entries[spec->id];
}

}  // namespace tomo
