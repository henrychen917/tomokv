// t_server.cc — Redis client/tool compatibility, introspection, and cross-shard keyspace commands.
//
// Connection-local handlers use a thread-local context bound for the duration of the synchronous
// IO-thread call. Client metadata lives in a cold, locked catalog here rather than enlarging the
// 1984-byte Client. Store handlers still receive only (Shard&, Op&) and never touch a socket.
#include "../base/test_point.h"
#include "command.h"
#include "../core/descriptor_table.h"
#include "../core/scan_spread.h"
#include "long_yield.h"
#include "blocking.h"
#include "acl.h"
#include "auth.h"
#include "cmdmeta.h"
#include "debug.h"
#include "debug_sleep.h"
#include "info_stats.h"
#include "info_compat.h"
#include <sys/utsname.h>
#include <sys/time.h>
#include "network_config.h"
#include "hll.h"
#include "t_sort.h"
#include "t_stream.h"
#include "scripting.h"
#include "server_tail.h"
#include "slowlog.h"
#include "latency_tracking.h"
#include "../base/alloc.h"
#include "../core/genthread.h"
#include "../core/cfgfix.h"
#include "../core/server.h"
#include "../core/connreset.h"
#include "../core/lbsignals.h"
#include "../core/pubsub_event.h"
#include "../core/thread.h"
#include "../core/version.h"
#include "../exec/op.h"
#include "../net/conn.h"
#include "../net/napi.h"
#include "../net/resp.h"
#include "../net/query_limit_stats.h"
#include "../net/recv_multishot.h"
#include "../net/recv_ring_control.h"
#include "../net/uring_boot.h"
#include "../core/pass_requests.h"
#include "../store/kvobj.h"
#include "../store/eviction.h"
#include "../snapshot/snapshot.h"
#include "multi.h"
#include "xshard.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/socket.h>

namespace tomo {
void debug_xread_registration_command(Op& op);
namespace {

Server* g_server = nullptr;
thread_local Client* g_client = nullptr;
thread_local ThreadCtx* g_thread = nullptr;
thread_local const DatabaseStatsTable* g_database_stats = nullptr;
uint64_t g_started_monotonic_ns = 0;

bool eq_icase(Slice s, const char* lit) {
    const size_t n = std::strlen(lit);
    if (s.n != n) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char a = static_cast<unsigned char>(s.p[i]);
        unsigned char b = static_cast<unsigned char>(lit[i]);
        if (a >= 'a' && a <= 'z') a -= 'a' - 'A';
        if (b >= 'a' && b <= 'z') b -= 'a' - 'A';
        if (a != b) return false;
    }
    return true;
}

bool parse_u64(Slice s, uint64_t& out) {
    if (!s.n) return false;
    uint64_t value = 0;
    for (uint32_t i = 0; i < s.n; i++) {
        const char ch = s.p[i];
        if (ch < '0' || ch > '9') return false;
        const uint32_t digit = static_cast<uint32_t>(ch - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

bool parse_i64_slice(Slice s, int64_t& out) {
    if (!s.n || s.n > 20) return false;
    uint32_t i = 0;
    bool negative = false;
    if (s.p[0] == '-' || s.p[0] == '+') {
        negative = s.p[0] == '-';
        i = 1;
    }
    if (i >= s.n) return false;
    uint64_t value = 0;
    for (; i < s.n; i++) {
        const char ch = s.p[i];
        if (ch < '0' || ch > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        value = value * 10 + digit;
    }
    const uint64_t limit = negative ? (uint64_t{1} << 63) : (uint64_t{1} << 63) - 1;
    if (value > limit) return false;
    // INT64_MIN has no positive counterpart, so negating the cast of 2^63 is undefined (UBSAN
    // catches it on "WAIT -9223372036854775808 0"). Name the value instead of computing it.
    out = negative ? (value == (uint64_t{1} << 63) ? std::numeric_limits<int64_t>::min()
                                                   : -static_cast<int64_t>(value))
                   : static_cast<int64_t>(value);
    return true;
}

// Canonical decimal, as redis's string2ll: no leading '+', no leading zeroes, no negative zero.
// This is the COMMAND-argument spelling; the lax parse_i64_slice above stays for config values,
// where a conf file writing "+10" or "010" has always been accepted.
bool parse_i64_canonical(Slice s, int64_t& out) {
    if (!s.n || s.n > 20) return false;
    uint32_t i = 0;
    bool negative = false;
    if (s.p[0] == '-') {
        negative = true;
        i = 1;
    }
    if (i >= s.n) return false;
    if (s.p[i] == '0') {
        if (negative || i + 1 != s.n) return false;
        out = 0;
        return true;
    }
    if (s.p[i] < '1' || s.p[i] > '9') return false;
    uint64_t value = 0;
    for (; i < s.n; i++) {
        const char ch = s.p[i];
        if (ch < '0' || ch > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        value = value * 10 + digit;
    }
    const uint64_t limit = negative ? (uint64_t{1} << 63) : (uint64_t{1} << 63) - 1;
    if (value > limit) return false;
    out = negative ? (value == (uint64_t{1} << 63) ? std::numeric_limits<int64_t>::min()
                                                   : -static_cast<int64_t>(value))
                   : static_cast<int64_t>(value);
    return true;
}

std::string lower_name(const char* name) {
    std::string out(name);
    for (char& ch : out)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
    return out;
}

void appendf(std::string& out, const char* fmt, ...) {
    char stack[512];
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int n = std::vsnprintf(stack, sizeof(stack), fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(copy);
        return;
    }
    if (static_cast<size_t>(n) < sizeof(stack))
        out.append(stack, static_cast<size_t>(n));
    else {
        std::vector<char> buf(static_cast<size_t>(n) + 1);
        std::vsnprintf(buf.data(), buf.size(), fmt, copy);
        out.append(buf.data(), static_cast<size_t>(n));
    }
    va_end(copy);
}

struct ClientMeta {
    std::string addr;
    std::string laddr;
    std::string name;
    std::string lib_name;
    std::string lib_ver;
    uint64_t created_ms = 0;
    uint32_t subscriptions = 0;
    uint32_t pattern_subscriptions = 0;
    uint32_t shard_subscriptions = 0;
    bool unix_socket = false;
    bool no_touch = false;
    bool pause_blocked = false;
    bool disconnected = false;
    const CommandMetadata* last_command = nullptr;
    uint64_t last_command_id = UINT64_MAX;
    // Only changed by the IO owner. A redirect of -1 means tracking is off.
    bool monitor = false;
    bool tracking_bcast = false;
    bool tracking_broken = false;
    uint32_t last_command_bytes = 0;  // survives a receive-block switch
    int64_t tracking_redirect = -1;
    // IO-owned components travel with the existing catalog node.
    Client* client = nullptr;
    ClientBudget<kMaxThreads>* budget = nullptr;
    ClientBudget<kMaxThreads>::Balance balance;
    bool eligible = true;
    uint64_t io_storage = 0;
};

// Registration is per IO. Cold metadata, allocation deltas and slowlog
// snapshots share this lock. An unchanged balance takes no lock.
using ClientCatalog = std::unordered_map<uint64_t, ClientMeta>;
std::mutex g_client_meta_mu;
// INFO counts connections at disconnect, independently of the ownership count
// retained until all executor/kernel references have drained.
std::atomic<uint64_t> g_connected_clients{0};
std::array<ClientCatalog*, kMaxThreads> g_client_catalogs{};
struct RegisteredClientCatalog final : ClientCatalog {
    RegisteredClientCatalog() {
        std::lock_guard<std::mutex> lock(g_client_meta_mu);
        for (auto& slot : g_client_catalogs)
            if (!slot) {
                slot = this;
                return;
            }
        std::abort();
    }
    ~RegisteredClientCatalog() {
        std::lock_guard<std::mutex> lock(g_client_meta_mu);
        // Issuer exit precedes post-join Client destruction. The catalog
        // is relinquishing its nodes here, including kernel-fenced closes.
        if (g_server) {
            for (auto& [id, m] : *this)
                if (m.budget == &g_server->client_budget)
                    m.budget->publish(m.balance, 0, m.balance.owner, true);
        }
        for (auto& slot : g_client_catalogs)
            if (slot == this) {
                slot = nullptr;
                return;
            }
    }
};
static_assert(sizeof(RegisteredClientCatalog) == sizeof(ClientCatalog));
// Reuse the existing catalog's TLS destructor registration. A separate TLS
// registration object would allocate an extra libc destructor node while off.
thread_local RegisteredClientCatalog g_client_meta;

void register_client_catalog() {
    // Initialize before taking the catalog lock: the constructor registers it.
    (void)g_client_meta.size();
}

// `unordered_map::node_type` retains its allocation when it moves between the source and target
// after the connection-owner edge has no ordinary allocation/failure point.
struct ClientMigrationCatalog {
    decltype(g_client_meta)::node_type node;
};

bool valid_client_text(Slice value) {
    // Redis validates the printable prefix. SETNAME and GETNAME still retain all bytes.
    for (uint32_t i = 0; i < value.n && value.p[i]; i++) {
        const unsigned char ch = static_cast<unsigned char>(value.p[i]);
        if (ch < '!' || ch > '~') return false;
    }
    return true;
}

ClientMeta* client_meta(Client* client) {
    if (!client) return nullptr;
    auto found = g_client_meta.find(client->id());
    return found == g_client_meta.end() ? nullptr : &found->second;
}

const ClientMeta* client_meta(const Client* client) {
    return client_meta(const_cast<Client*>(client));
}

// Included by t_server.cc. Only the IO owner reads private allocations.
// g_client_meta_mu protects the published balances, exemption, global
// selection and ownership edge. No foreign Client or container is inspected.
uint64_t client_allocation(const Client& c, const ClientMeta& meta) {
    using namespace client_storage;
    const uint64_t catalog = meta.client
                                 ? node(g_client_meta) + heap(meta.addr) + heap(meta.laddr) +
                                       heap(meta.name) + heap(meta.lib_name) + heap(meta.lib_ver)
                                 : 0;
    return c.allocated_bytes() + catalog + c.arena_bytes() + meta.io_storage +
           multi_session_allocation(c);
}

void client_balance_forget(ClientMeta& m) {
    if (m.budget) m.budget->publish(m.balance, 0, m.balance.owner, true);
    m.budget = nullptr;
}

std::string client_info_line_impl(const Client& client, const ClientMeta& meta, uint64_t now_ms) {
    char flags[16];
    char* flag = flags;
    if (meta.monitor) *flag++ = 'O';
    if (client.subscriber_mode()) *flag++ = 'P';
    if (multi_session_active(client)) *flag++ = 'x';
    if (client.blocked() || meta.pause_blocked) *flag++ = 'b';
    if (meta.tracking_redirect >= 0) *flag++ = 't';
    if (meta.tracking_broken) *flag++ = 'R';
    if (meta.tracking_bcast) *flag++ = 'B';
    if (client.watch_dirty()) *flag++ = 'd';
    if (client.closing()) *flag++ = 'c';
    if (meta.unix_socket) *flag++ = 'U';
    if (meta.balance.exempt) *flag++ = 'e';
    if (meta.no_touch) *flag++ = 'T';
    if (flag == flags) *flag++ = 'N';
    *flag = '\0';

    char events[3];
    char* event = events;
    if (!client.closing()) *event++ = 'r';
    if (client.send_inflight() || client.buffered_output_bytes()) *event++ = 'w';
    *event = '\0';

    const uint64_t age = now_ms >= meta.created_ms ? (now_ms - meta.created_ms) / 1000 : 0;
    const uint64_t now_s = now_ms / 1000;
    const uint64_t idle =
        now_s >= client.last_interaction_s() ? now_s - client.last_interaction_s() : 0;
    uint64_t qbuf = uint64_t(client.rlen() - client.rpos()) + client.frame_size();
    const uint64_t qbuf_free = client.rcap() >= client.rlen() ? client.rcap() - client.rlen() : 0;
    // The arguments of every command that has begun and not ended, up to 64 (Redis has one at a
    // time). Their bytes lie in the receive blocks and are a part of tot-mem already.
    const uint64_t argv_mem = client.argument_bytes(
        meta.last_command && !client.has_frame() ? meta.last_command_id : UINT64_MAX);
    const uint64_t omem = client.pending_output_bytes();
    const uint64_t total_mem = client_allocation(client, meta);
    const int64_t multi =
        multi_session_active(client) ? static_cast<int64_t>(multi_session_queue_size(client)) : -1;
    const char* username = acl_username(client.acl_user_idx());
    std::string last_cmd = "NULL";
    const uint64_t dispatched = client.last_command_end();
    if (meta.last_command && (meta.last_command_id == client.rob().dispatch_id() ||
                              meta.last_command_id + 1 == dispatched)) {
        const Slice name = command_metadata_name(*meta.last_command);
        last_cmd.assign(name.p, name.n);
        // INFO runs after advance_parse and before publish. LIST may
        // already have published its slot. Count a consumed frame once
        // until retirement, leaving a paused, still pinned head above.
        if (meta.last_command_id >= client.rob().flush_id() &&
            (meta.last_command_id < dispatched || !client.has_frame()))
            qbuf += meta.last_command_bytes;
    } else if (dispatched) {
        const Op& last = client.rob().at(dispatched - 1);
        if (last.spec) {
            last_cmd.assign(last.spec->name);
            for (char& ch : last_cmd)
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
        }
    }

    std::string out;
    appendf(out,
            "id=%llu addr=%s laddr=%s fd=%d name=%s age=%llu idle=%llu flags=%s db=%u "
            "sub=%u psub=%u ssub=%u multi=%lld watch=%u qbuf=%llu qbuf-free=%llu "
            "argv-mem=%llu multi-mem=%llu rbs=%llu rbp=%llu obl=0 oll=%u omem=%llu "
            "tot-mem=%llu events=%s cmd=%s user=%s redir=%lld resp=%u lib-name=%s lib-ver=%s\n",
            static_cast<unsigned long long>(client.id()), meta.addr.c_str(), meta.laddr.c_str(),
            client.fd(), meta.name.c_str(), static_cast<unsigned long long>(age),
            static_cast<unsigned long long>(idle), flags, client.session().db_index,
            meta.subscriptions, meta.pattern_subscriptions, meta.shard_subscriptions,
            static_cast<long long>(multi), multi_session_watch_size(client),
            static_cast<unsigned long long>(qbuf), static_cast<unsigned long long>(qbuf_free),
            static_cast<unsigned long long>(argv_mem),
            static_cast<unsigned long long>(multi_session_memory(client)),
            static_cast<unsigned long long>(client.rcap()),
            static_cast<unsigned long long>(client.rcap()), client.output_list_length(),
            static_cast<unsigned long long>(omem), static_cast<unsigned long long>(total_mem),
            events, last_cmd.c_str(), username, static_cast<long long>(meta.tracking_redirect),
            client.resp3() ? 3u : 2u, meta.lib_name.c_str(), meta.lib_ver.c_str());
    return out;
}

enum class ConfigKind : uint8_t {
    String,
    Bool,
    Unsigned,
    Bytes,
    Enum,
    Policy,
    ClientOutputBufferLimit,
    NotifyFlags,
    Save,
    // slowlog-log-slower-than is the tree's first genuinely signed knob: redis's grammar accepts
    // and reports -1, so an unsigned representation would not round-trip.
    Signed,
    Encoding,
    Uint32,
    Uint32Bytes,
    Hz,
    Shutdown,
    LatencyPercentiles,
    Process
};
struct ConfigValue {
    const char* name;
    ConfigKind kind;
    std::string value;
    bool immutable = false;
    bool hidden = false;
};

// The table of settings and the verdicts of the SETs under way. Held for moments: whoever has this lock
// waits for no other worker, so nobody who wants it is kept from the top of its loop.
std::mutex g_config_mu;
struct ConfigLock : std::unique_lock<std::mutex> {
    ConfigLock() : unique_lock(g_config_mu) {}
};
thread_local uint32_t g_config_worker = UINT32_MAX;
// One SET at a time changes the server. A change of the listeners or of the log brings all workers to a
// rendezvous, so whoever waits here for its turn arrives there. Only a fragment on its owner waits here:
// what a worker holds in other places (a reply that it is sending) would not outlive the change.
std::mutex g_config_change_mu;
struct ConfigChange {
    ConfigChange() {
        while (!g_config_change_mu.try_lock()) {
            if (g_server) g_server->debug_sleep_poll();
            std::this_thread::yield();
        }
    }
    ~ConfigChange() { g_config_change_mu.unlock(); }
};
std::vector<ConfigValue> g_config;
// Single command registry per engine. All fields are protected by ConfigLock.
// A draining SET keeps its original scatter alive until every physical owner
// has stopped granting loans and returned its final reference.
struct LoanControl {
    zc::Receipt active;
    uint64_t generation = 1;
    // The CONFIG SET that turns loans off, while its owners report: how many have not yet, and
    // how many still had a loan out when they did.
    const Op* drain = nullptr;
    uint32_t remaining = 0, lent = 0;
    // Loans are off, and what serves the return of those that are still out is still there.
    bool kept = false;
} loan_control;
// An implicit default needs no vector allocation. Preserve unrounded doubles
// separately from CONFIG GET/REWRITE's six-decimal serialization.
std::vector<double> g_latency_percentiles;
bool g_latency_percentiles_explicit = false;
ClientOutputBufferLimits g_client_obuf_limits;
std::atomic<uint64_t> g_proto_max_bulk_len{512ull * 1024 * 1024};

void add_config(const char* name, ConfigKind kind, uint64_t value) {
    g_config.push_back(ConfigValue{name, kind, std::to_string(value)});
}

uint64_t g_redis_ignored_options = 0;  // Cold, protected by ConfigLock.

void /* TOMO_TOOL_BIND init_config */ init_config(const Config& cfg) {
    ConfigLock lock;
    g_config.clear();
    loan_control = {zc::boot_generation && zc::boot.request == cfg.zc_min
                        ? zc::boot
                        : zc::requested(cfg.zc_min)};
    g_redis_ignored_options =
        cfg.process_config_id ? process_config_values.at(cfg.process_config_id - 1).ignored_options
                              : 0;
    for (size_t i = 0; i < kProcessConfigCount; ++i) {
        const auto& spec = process_configs[i];
        g_config.push_back({spec.name, ConfigKind::Process, cfg_process_value(cfg, i),
                            spec.immutable, spec.hidden});
    }
    if (!sort_locale_set(cfg.locale_collate)) std::abort();
    g_config.push_back({"locale-collate", ConfigKind::String, cfg.locale_collate});
    hll::configure_sparse_max_bytes(cfg.hll_sparse_max_bytes);
    g_config.push_back({"hll-sparse-max-bytes", ConfigKind::Bytes,
                        std::to_string(cfg.hll_sparse_max_bytes), true});
    g_config.push_back({"port", ConfigKind::Unsigned, std::to_string(cfg.port)});
    g_config.push_back({"bind", ConfigKind::String, cfg.bind_addr});
    g_config.push_back(
        {"unixsocket", ConfigKind::String, cfg.unixsocket ? cfg.unixsocket : "", true});
    char unix_mode[8];
    std::snprintf(unix_mode, sizeof(unix_mode), "%o", static_cast<unsigned>(cfg.unixsocketperm));
    g_config.push_back({"unixsocketperm", ConfigKind::String, unix_mode, true});
    g_proto_max_bulk_len.store(cfg.proto_max_bulk_len, std::memory_order_relaxed);
    g_config.push_back({"save", ConfigKind::Save, cfg_save_schedule_string(cfg.save)});
    g_config.push_back(
        {"shutdown-on-sigint", ConfigKind::Shutdown, cfg_shutdown_string(cfg.shutdown_on_sigint)});
    g_config.push_back({"shutdown-on-sigterm", ConfigKind::Shutdown,
                        cfg_shutdown_string(cfg.shutdown_on_sigterm)});
    g_config.push_back({"dir", ConfigKind::String, (cfg.dir && *cfg.dir) ? cfg.dir : "."});
    g_config.push_back({"dbfilename", ConfigKind::String,
                        (cfg.dbfilename && *cfg.dbfilename) ? cfg.dbfilename : "dump.tomo"});
    g_config.push_back({"appendonly", ConfigKind::Bool, cfg.appendonly ? "yes" : "no", false});
    const char* appendfsync = cfg.appendfsync == AppendFsyncPolicy::Always ? "always"
                              : cfg.appendfsync == AppendFsyncPolicy::No   ? "no"
                                                                           : "everysec";
    g_config.push_back({"appendfsync", ConfigKind::Enum, appendfsync});
    // Boot-only configured choice. INFO reports the effective engine and fallback;
    // rewriting a transient boot fallback must preserve the next boot's choice.
    g_config.push_back({"net-io", ConfigKind::Enum,
#ifdef TOMO_FIXPACK_ENGINE_CONTROL
                        cfg.net_io == NetIoEngine::Epoll ? "epoll" : "uring",
#else
                        (cfg.net_io == NetIoEngine::Epoll &&
                         !(cfg.process_config_id &&
                           process_config_values.at(cfg.process_config_id - 1)
                               .configured_uring_fallback))
                            ? "epoll"
                            : "uring",
#endif
                        true});
    g_config.push_back({"thread-mode", ConfigKind::Enum, "1s", true});
    g_config.push_back({"read-local", ConfigKind::Unsigned, std::to_string(cfg.read_local), true});
    g_config.push_back(
        {"strict-order", ConfigKind::Unsigned, std::to_string(cfg.strict_order), true});
    g_config.push_back(
        {"reorder", ConfigKind::Signed, std::to_string(static_cast<int32_t>(cfg.reorder)), true});
    g_config.push_back({"key-lb", ConfigKind::Unsigned, std::to_string(cfg.key_lb), true});
    g_config.push_back({"client-lb", ConfigKind::Unsigned, std::to_string(cfg.client_lb), true});
    g_config.push_back({"appendfilename", ConfigKind::String, cfg.appendfilename, true});
    g_config.push_back({"appenddirname", ConfigKind::String, cfg.appenddirname, true});
    add_config("auto-aof-rewrite-percentage", ConfigKind::Unsigned,
               cfg.auto_aof_rewrite_percentage);
    add_config("auto-aof-rewrite-min-size", ConfigKind::Bytes, cfg.auto_aof_rewrite_min_size);
    g_config.push_back({"aof-use-rdb-preamble", ConfigKind::String, "yes"});
    g_config.push_back(
        {"aof-timestamp-enabled", ConfigKind::Bool, cfg.aof_timestamp_enabled ? "yes" : "no"});
    g_config.push_back(
        {"aof-load-truncated", ConfigKind::Bool, cfg.aof_load_truncated ? "yes" : "no"});
    add_config("maxmemory", ConfigKind::Bytes, cfg.maxmemory);
    g_config.push_back(
        {"maxmemory-policy", ConfigKind::Policy, maxmemory_policy_name(cfg.maxmemory_policy)});
    add_config("maxmemory-samples", ConfigKind::Unsigned, cfg.maxmemory_samples);
    add_config("maxclients", ConfigKind::Unsigned, cfg.maxclients);
    add_config("timeout", ConfigKind::Unsigned, cfg.timeout);
    add_config("hz", ConfigKind::Hz, cfg.hz);
    g_config.push_back({"dynamic-hz", ConfigKind::Bool, cfg.dynamic_hz ? "yes" : "no"});
    add_config("tcp-keepalive", ConfigKind::Unsigned, cfg.tcp_keepalive);
    add_config("tcp-backlog", ConfigKind::Unsigned, cfg.tcp_backlog);
    g_config.push_back({"tls-port", ConfigKind::Unsigned, std::to_string(cfg.tls_port), true});
    g_config.push_back(
        {"tls-cert-file", ConfigKind::String, cfg.tls_cert_file ? cfg.tls_cert_file : "", true});
    g_config.push_back(
        {"tls-key-file", ConfigKind::String, cfg.tls_key_file ? cfg.tls_key_file : "", true});
    g_config.push_back({"tls-ca-cert-file", ConfigKind::String,
                        cfg.tls_ca_cert_file ? cfg.tls_ca_cert_file : "", true});
    g_config.push_back({"tls-ca-cert-dir", ConfigKind::String,
                        cfg.tls_ca_cert_dir ? cfg.tls_ca_cert_dir : "", true});
    const char* tls_auth = cfg.tls_auth_clients == TlsAuthClients::No         ? "no"
                           : cfg.tls_auth_clients == TlsAuthClients::Optional ? "optional"
                                                                              : "yes";
    g_config.push_back({"tls-auth-clients", ConfigKind::Enum, tls_auth});
    g_config.push_back(
        {"tls-protocols", ConfigKind::String, cfg.tls_protocols ? cfg.tls_protocols : "", true});
    g_config.push_back(
        {"tls-ciphers", ConfigKind::String, cfg.tls_ciphers ? cfg.tls_ciphers : "", true});
    g_config.push_back({"tls-ciphersuites", ConfigKind::String,
                        cfg.tls_ciphersuites ? cfg.tls_ciphersuites : "", true});
    g_config.push_back({"tls-prefer-server-ciphers", ConfigKind::Bool,
                        cfg.tls_prefer_server_ciphers ? "yes" : "no", true});
    g_client_obuf_limits = cfg.client_output_buffer_limits;
    g_config.push_back({"client-output-buffer-limit", ConfigKind::ClientOutputBufferLimit,
                        cfg_client_output_buffer_limit_string(g_client_obuf_limits)});
    g_config.push_back({"notify-keyspace-events", ConfigKind::NotifyFlags,
                        serialize_notify_flags(cfg.notify_events)});
    // Boot-latched: the io owners read the bound directly out of Config, so it is reported but
    // not live-settable (redis allows CONFIG SET).
    g_config.push_back({"tracking-table-max-keys", ConfigKind::Unsigned,
                        std::to_string(cfg.tracking_table_max_keys), true});
    g_config.push_back({"databases", ConfigKind::Unsigned, std::to_string(cfg.databases), true});
    add_config("proto-max-bulk-len", ConfigKind::Bytes, cfg.proto_max_bulk_len);
    add_config("client-query-buffer-limit", ConfigKind::Bytes, cfg.client_query_buffer_limit);
    g_config.push_back({"zc-min", ConfigKind::Signed, std::to_string(cfg.zc_min)});
    // Capability, not a second tuning knob: a lane capture is protected only
    // through its QSBR rotation, not through a potentially delayed socket send.
    // Owner fallbacks still obey zc-min, so reporting that value as zero would
    // misdescribe those GETs. Expose the lane's effective threshold separately.
    g_config.push_back({"zc-min-read-local", ConfigKind::Unsigned, "0", true});
    add_config("embed-max", ConfigKind::Uint32Bytes, cfg.embed_max);
    add_config("atomic", ConfigKind::Unsigned, cfg.atomic);
    for (uint32_t i = 0; i < EncodingConfig::Count; i++)
        g_config.push_back({EncodingConfig::settings[i].name, ConfigKind::Encoding,
                            std::to_string(cfg.encodings.values[i])});
    add_config("stream-node-max-bytes", ConfigKind::Uint32Bytes, cfg.stream_limits.node_max_bytes);
    add_config("stream-node-max-entries", ConfigKind::Uint32, cfg.stream_limits.node_max_entries);
    const Slice boot_password = cfg_requirepass(cfg);
    g_config.push_back(
        {"requirepass", ConfigKind::String, std::string(boot_password.p, boot_password.n)});
    g_config.push_back(
        {"protected-mode", ConfigKind::Bool, cfg.protected_mode != 0 ? "yes" : "no"});
    g_config.push_back({"aclfile", ConfigKind::String, cfg.aclfile ? cfg.aclfile : "", true});
    g_config.push_back({"acl-pubsub-default", ConfigKind::Enum,
                        cfg.acl_pubsub_allchannels ? "allchannels" : "resetchannels"});
    add_config("acllog-max-len", ConfigKind::Unsigned, cfg.acllog_max_len);
    g_config.push_back({"slowlog-log-slower-than", ConfigKind::Signed,
                        std::to_string(cfg.slowlog_log_slower_than)});
    add_config("slowlog-max-len", ConfigKind::Unsigned, cfg.slowlog_max_len);
    g_latency_percentiles = cfg.latency_tracking_info_percentiles;
    g_latency_percentiles_explicit = cfg.latency_percentiles_explicit;
    g_config.push_back({"latency-tracking", ConfigKind::Bool, cfg.latency_tracking ? "yes" : "no"});
    g_config.push_back({"latency-tracking-info-percentiles", ConfigKind::LatencyPercentiles,
                        cfg.latency_percentiles_explicit
                            ? cfg_latency_percentiles_string(cfg.latency_tracking_info_percentiles)
                            : "50 99 99.9"});
    add_config("latency-monitor-threshold", ConfigKind::Uint32, cfg.latency_monitor_threshold);
    const char* debug_mode = cfg.enable_debug_command == DebugCommandMode::Yes     ? "yes"
                             : cfg.enable_debug_command == DebugCommandMode::Local ? "local"
                                                                                   : "no";
    g_config.push_back({"enable-debug-command", ConfigKind::String, debug_mode, true});
    if (g_server) {
        auth_publish_requirepass(*g_server, boot_password);
    }
}

ConfigValue* /* TOMO_TOOL_BIND find_config */ find_config(Slice name) {
    const int encoding = EncodingConfig::find(name);
    if (encoding >= 0) {
        const char* canonical = EncodingConfig::settings[encoding].name;
        name = Slice(canonical, std::strlen(canonical));
    }
    for (ConfigValue& item : g_config)
        if (eq_icase(name, item.name)) return &item;
    return nullptr;
}

bool authenticate_acl_user(Slice username, Slice password) {
    uint32_t index = kAclDefaultUser;
    if (!acl_authenticate(username, password, index)) return false;
    if (g_client) g_client->set_acl_user_idx(index);
    return true;
}

void note_acl_auth_denial(Op& op, Slice username) {
    if (!g_thread || !g_client) return;
    g_thread->sig().acl_access_denied_auth++;
    acl_log_denial(*g_thread, *g_client, AclDeniedReason::Auth, op.cmd_name(), username);
}

bool parse_bytes(Slice input, uint64_t& value) { return cfg_parse_memory(input.p, input.n, value); }

bool parse_client_output_buffer_limit_slice(Slice input, const ClientOutputBufferLimits& base,
                                            ClientOutputBufferLimits& out, const char*& error) {
    std::vector<std::string> words;
    size_t pos = 0;
    while (pos < input.n) {
        while (pos < input.n && (input.p[pos] == ' ' || input.p[pos] == '\t' ||
                                 input.p[pos] == '\r' || input.p[pos] == '\n'))
            pos++;
        const size_t begin = pos;
        while (pos < input.n && input.p[pos] != ' ' && input.p[pos] != '\t' &&
               input.p[pos] != '\r' && input.p[pos] != '\n')
            pos++;
        if (pos > begin) words.emplace_back(input.p + begin, pos - begin);
    }
    std::vector<const char*> argv;
    argv.reserve(words.size());
    for (const std::string& word : words) argv.push_back(word.c_str());
    out = base;
    return cfg_parse_client_output_buffer_limit(argv.data(), argv.size(), out, error);
}

std::string config_range_error(int64_t low, int64_t high) {
    return "argument must be between " + std::to_string(low) + " and " + std::to_string(high) +
           " inclusive";
}

bool normalize_config(const ConfigValue& entry, Slice input, std::string& out, const char*& error,
                      bool legacy_compact = false) {
    // Redis yesnotoi/configEnumGetValue consume C strings, while numeric
    // string2ll consumes the entire decoded argument (including embedded NUL).
    if (entry.kind == ConfigKind::Bool || entry.kind == ConfigKind::Enum ||
        entry.kind == ConfigKind::Policy || entry.kind == ConfigKind::NotifyFlags) {
        if (const void* end = std::memchr(input.p, 0, input.n))
            input.n = static_cast<const char*>(end) - input.p;
    }
    switch (entry.kind) {
        case ConfigKind::LatencyPercentiles: {
            std::vector<double> values;
            if (!cfg_latency_percentiles(input, values, error)) return false;
            out = cfg_latency_percentiles_string(values);
            return true;
        }
        case ConfigKind::Shutdown: {
            uint8_t flags = 0;
            if (!cfg_shutdown_flags(input, flags, error)) return false;
            out = cfg_shutdown_string(flags);
            return true;
        }
        case ConfigKind::Hz: {
            uint32_t value = 0;
            if (!ClientHz::parse(input, value, error)) return false;
            out = std::to_string(value);
            return true;
        }
        case ConfigKind::Uint32:
        case ConfigKind::Uint32Bytes: {
            uint32_t value = 0;
            if (!cfg_parse_u32_limit(input, entry.kind == ConfigKind::Uint32Bytes, value, error)) {
                // Redis's own range for it, wherever that range excludes the value too.
                int64_t integer = 0;
                if (!std::strcmp(entry.name, "latency-monitor-threshold") &&
                    cfg_parse_i64(std::string(input.p, input.n).c_str(), integer) && integer < 0)
                    error = "argument must be between 0 and 9223372036854775807 inclusive";
                return false;
            }
            out = std::to_string(value);
            return true;
        }
        case ConfigKind::Encoding: {
            int64_t value = 0;
            const int key = EncodingConfig::find(Slice(entry.name, std::strlen(entry.name)));
            if (key < 0) return false;
            if (!EncodingConfig::parse(key, input, value, legacy_compact)) {
                int64_t integer = 0;
                uint64_t memory = 0;
                const bool bytes = EncodingConfig::settings[key].memory;
                const bool parsed = bytes ? cfg_parse_memory(input.p, input.n, memory)
                                          : cfg_parse_integer(input, integer);
                if (!parsed)
                    error = bytes ? "argument must be a memory value"
                                  : "argument couldn't be parsed into an integer";
                else {
                    out = config_range_error(key == EncodingConfig::ListSize ? INT_MIN : 0,
                                             key == EncodingConfig::ListSize ? INT_MAX : LONG_MAX);
                    error = out.c_str();
                }
                return false;
            }
            out = std::to_string(value);
            return true;
        }
        case ConfigKind::String:
            if (!std::strcmp(entry.name, "locale-collate")) {
                out.assign(input.p, strnlen(input.p, input.n));
                if (!sort_locale_valid(out.c_str())) {
                    error = "Invalid locale name";
                    return false;
                }
                return true;
            }
            out.assign(input.p, input.n);
            return true;
        case ConfigKind::Bool:
            if (eq_icase(input, "yes")) {
                out = "yes";
                return true;
            }
            if (eq_icase(input, "no")) {
                out = "no";
                return true;
            }
            error = "argument must be 'yes' or 'no'";
            return false;
        case ConfigKind::Unsigned: {
            int64_t value = 0;
            if (!cfg_parse_integer(input, value)) {
                error = "argument couldn't be parsed into an integer";
                return false;
            }
            int64_t low = 0, high = LONG_MAX;
            if (!std::strcmp(entry.name, "port")) high = 65535;
            if (!std::strcmp(entry.name, "maxmemory-samples")) {
                low = 1;
                high = 64;
            }
            if (!std::strcmp(entry.name, "atomic")) high = 1;
            if (!std::strcmp(entry.name, "databases")) {
                low = 1;
                high = 256;
            }
            if (!std::strcmp(entry.name, "auto-aof-rewrite-percentage")) high = INT_MAX;
            if (!std::strcmp(entry.name, "maxclients")) {
                low = 1;
                high = UINT32_MAX;
            }
            if (!std::strcmp(entry.name, "timeout") || !std::strcmp(entry.name, "tcp-keepalive") ||
                !std::strcmp(entry.name, "tcp-backlog"))
                high = INT_MAX;
            if (value < low || value > high) {
                out = config_range_error(low, high);
                error = out.c_str();
                return false;
            }
            out = std::to_string(value);
            return true;
        }
        case ConfigKind::Bytes: {
            uint64_t value = 0;
            if (!std::strcmp(entry.name, "client-query-buffer-limit")) {
                if (!cfg_parse_query_buffer_limit(input.p, input.n, value, error)) return false;
                out = std::to_string(value);
                return true;
            }
            if (!parse_bytes(input, value)) {
                error = "argument must be a memory value";
                return false;
            }
            if (!std::strcmp(entry.name, "auto-aof-rewrite-min-size") && value > INT64_MAX) {
                out = config_range_error(0, INT64_MAX);
                error = out.c_str();
                return false;
            }
            if (!std::strcmp(entry.name, "proto-max-bulk-len") &&
                (value < kProtoMinBulkLen || value > kProtoMaxBulkLenSupported))
                return false;
            out = std::to_string(value);
            return true;
        }
        case ConfigKind::Process: {
            std::string reason;
            const int index = cfg_process_find(Slice(entry.name, std::strlen(entry.name)));
            if (cfg_process_normalize(index, input, out, reason)) return true;
            out = std::move(reason);
            error = out.c_str();
            return false;
        }
        case ConfigKind::Enum:
            if (!std::strcmp(entry.name, "tls-auth-clients")) {
                for (const char* value : {"no", "yes", "optional"})
                    if (input.eq_icase(value)) {
                        out = value;
                        return true;
                    }
                error = "argument(s) must be one of the following: no, yes, optional";
                return false;
            }
            if (!std::strcmp(entry.name, "acl-pubsub-default")) {
                if (eq_icase(input, "allchannels")) {
                    out = "allchannels";
                    return true;
                }
                if (eq_icase(input, "resetchannels")) {
                    out = "resetchannels";
                    return true;
                }
                error = "argument(s) must be one of the following: allchannels, resetchannels";
                return false;
            }
            if (eq_icase(input, "always")) {
                out = "always";
                return true;
            }
            if (eq_icase(input, "everysec")) {
                out = "everysec";
                return true;
            }
            if (eq_icase(input, "no")) {
                out = "no";
                return true;
            }
            error = "argument(s) must be one of the following: everysec, always, no";
            return false;
        case ConfigKind::Policy: {
            static const char* policies[] = {"noeviction",      "allkeys-lru",  "allkeys-lfu",
                                             "allkeys-random",  "volatile-lru", "volatile-lfu",
                                             "volatile-random", "volatile-ttl"};
            for (const char* policy : policies)
                if (eq_icase(input, policy)) {
                    out = policy;
                    return true;
                }
            error =
                "argument(s) must be one of the following: volatile-lru, volatile-lfu, volatile-random, volatile-ttl, allkeys-lru, allkeys-lfu, allkeys-random, noeviction";
            return false;
        }
        case ConfigKind::ClientOutputBufferLimit: {
            ClientOutputBufferLimits parsed;
            const char* error = nullptr;
            if (!parse_client_output_buffer_limit_slice(input, g_client_obuf_limits, parsed, error))
                return false;
            out = cfg_client_output_buffer_limit_string(parsed);
            return true;
        }
        case ConfigKind::NotifyFlags: {
            uint32_t flags = 0;
            if (!parse_notify_flags(input, flags)) {
                error = "Invalid event class character. Use 'Ag$lshzxeKEtmdn'.";
                return false;
            }
            // Redis's display string deliberately abbreviates A+n to A. Keep
            // the validated input until application; reparsing GET's lossy
            // representation would silently disarm new-key notifications.
            out.assign(input.p, input.n);
            return true;
        }
        case ConfigKind::Signed: {
            int64_t value = 0;
            if (!cfg_parse_integer(input, value)) {
                error = "argument couldn't be parsed into an integer";
                return false;
            }
            if (!std::strcmp(entry.name, "zc-min") && value == -1) {
                error =
                    "the crossover is measured at boot only (--zc-min -1); "
                    "a running server takes 0 or a number of bytes";
                return false;
            }
            if (!std::strcmp(entry.name, "zc-min") && (value < 0 || value > UINT32_MAX)) {
                out = config_range_error(0, UINT32_MAX);
                error = out.c_str();
                return false;
            }
            if (!std::strcmp(entry.name, "slowlog-log-slower-than") && value < -1) {
                out = config_range_error(-1, INT64_MAX);
                error = out.c_str();
                return false;
            }
            out = std::to_string(value);
            return true;
        }
        case ConfigKind::Save: {
            std::vector<SaveClause> clauses;
            if (!cfg_parse_save_schedule(input.p, input.n, clauses)) {
                error = "Invalid save parameters";
                return false;
            }
            out = cfg_save_schedule_string(clauses);
            return true;
        }
    }
    return false;
}

bool collect_config_updates(Op& op, std::vector<std::pair<ConfigValue*, std::string>>& updates,
                            bool environment = true) {
    if (op.argc() < 4) {
        command_reply_subcommand_wrong_args(op, "CONFIG", "set");
        return false;
    }
    if ((op.argc() & 1u) != 0) {
        reply_syntax(op.sink());
        return false;
    }
    // Redis checks the whole parameter list before parsing values: a later
    // immutable/unknown/duplicate argument wins over an earlier invalid value.
    for (uint32_t i = 2; i < op.argc(); i += 2) {
        ConfigValue* item = find_config(op.arg(i));
        const char* error = nullptr;
        if (!item) {
            std::string message = "ERR Unknown option or number of arguments for CONFIG SET - '";
            message.append(op.arg(i).p, op.arg(i).n);
            message += "'";
            reply_err(op.sink(), message.c_str());
            return false;
        }
        // Tomo-only boot controls have no Redis counterpart. Preserve their
        // established rejection; the standard config surface uses Redis text.
        if (item->immutable) {
            static constexpr const char* native[] = {"net-io",   "thread-mode",  "read-local",
                                                     "reorder",  "strict-order", "key-lb",
                                                     "client-lb"};
            for (const char* name : native)
                if (!std::strcmp(item->name, name)) {
                    reply_err(op.sink(), "ERR parameter is immutable at runtime");
                    return false;
                }
        }
        if (item->immutable || !std::strcmp(item->name, "tcp-backlog"))
            error = "can't set immutable config";
        else if (!std::strcmp(item->name, "dir") || !std::strcmp(item->name, "dbfilename"))
            error = "can't set protected config";
        if (!error && environment && !std::strcmp(item->name, "appendonly") && g_server &&
            g_server->loading()) {
            reply_err(op.sink(), "LOADING Redis is loading the dataset in memory");
            return false;
        }
        if (!error) {
            const std::string requested(op.arg(i).p, op.arg(i).n);
            for (uint32_t previous = 2; previous < i; previous += 2)
                if (eq_icase(op.arg(previous), requested.c_str())) {
                    error = "duplicate parameter";
                    break;
                }
        }
        if (error) {
            std::string message = "ERR CONFIG SET failed (possibly related to argument '";
            message.append(op.arg(i).p, op.arg(i).n);
            message += "') - ";
            message += error;
            reply_err(op.sink(), message.c_str());
            return false;
        }
    }
    ClientOutputBufferLimits obuf_scratch = g_client_obuf_limits;
    for (uint32_t i = 2; i < op.argc(); i += 2) {
        ConfigValue* item = find_config(op.arg(i));
        if (!item) {
            std::string msg = "ERR Unknown option or number of arguments for CONFIG SET - '";
            msg.append(op.arg(i).p, op.arg(i).n);
            msg.push_back('\'');
            reply_err(op.sink(), msg.c_str());
            return false;
        }
        const int encoding = EncodingConfig::find(op.arg(i));
        const bool legacy_compact = encoding >= 0 && EncodingConfig::legacy(encoding, op.arg(i));
        if (!std::strcmp(item->name, "aof-use-rdb-preamble")) {
            if (!eq_icase(op.arg(i + 1), "yes")) {
                reply_err(
                    op.sink(),
                    "ERR aof-use-rdb-preamble no is unsupported: the AOF base file is a TomoKV snapshot");
                return false;
            }
        }
        std::string value;
        bool normalized = false;
        const char* config_error = nullptr;
        if (item->kind == ConfigKind::ClientOutputBufferLimit) {
            ClientOutputBufferLimits parsed;
            const char* error = nullptr;
            normalized =
                parse_client_output_buffer_limit_slice(op.arg(i + 1), obuf_scratch, parsed, error);
            config_error = error;
            if (normalized) {
                obuf_scratch = parsed;
                value = cfg_client_output_buffer_limit_string(parsed);
            }
        } else {
            // The old TomoKV spelling accepted leading zeroes and bare bytes only.
            const int network =
                (item->kind == ConfigKind::Bool || item->kind == ConfigKind::Process)
                    ? -1
                    : normalize_network_config(item->name, op.arg(i + 1), value, config_error);
            normalized = network >= 0 ? network == 1
                                      : normalize_config(*item, op.arg(i + 1), value, config_error,
                                                         legacy_compact);
        }
        if (!normalized) {
            if (config_error) {
                std::string msg = "ERR CONFIG SET failed (possibly related to argument '";
                // Redis metadata preserves alias names but folds their case.
                // Parameter-list errors above retain the submitted spelling.
                for (char ch : op.arg(i))
                    msg.push_back(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
                msg += "') - ";
                msg += config_error;
                reply_err(op.sink(), msg.c_str());
                return false;
            }
            std::string msg = "ERR Invalid argument '";
            msg.append(op.arg(i + 1).p, op.arg(i + 1).n);
            msg += "' for CONFIG SET '";
            msg += item->name;
            msg.push_back('\'');
            reply_err(op.sink(), msg.c_str());
            return false;
        }
#if TOMO_STRICT_BUILD
        // Reject the entire update before any fragment applies any parameter.
        // This compiled image always runs strict order, including EXEC/scripts.
        if (!std::strcmp(item->name, "atomic") && value == "0") {
            reply_err(op.sink(), "ERR strict order requires atomic 1; cannot CONFIG SET atomic 0");
            return false;
        }
#endif
        updates.emplace_back(item, std::move(value));
    }
    if (environment && g_server) {
        // Price the complete candidate. The old admission cap remains in force
        // during socket staging, so that peak is checked separately at rebind.
        uint16_t port = g_server->cfg().port;
        uint32_t requested = 0;
        for (auto& [item, value] : updates) {
            if (!std::strcmp(item->name, "port")) port = std::stoul(value);
            if (!std::strcmp(item->name, "maxclients")) requested = std::stoul(value);
            if (!std::strcmp(item->name, "tls-auth-clients") &&
                !cfg_tls_auth_valid(g_server->cfg(), value == "no"    ? TlsAuthClients::No
                                                     : value == "yes" ? TlsAuthClients::Yes
                                                                      : TlsAuthClients::Optional)) {
                reply_err(op.sink(),
                          "ERR CONFIG SET failed (possibly related to argument "
                          "'tls-auth-clients') - tls-auth-clients yes or optional requires "
                          "tls-ca-cert-file or tls-ca-cert-dir");
                return false;
            }
        }
        std::string error;
        if (requested && !g_server->validate_maxclients(requested, error, port)) {
            const std::string message =
                "ERR CONFIG SET failed (possibly related to argument 'maxclients') - " + error;
            reply_err(op.sink(), message.c_str());
            return false;
        }
    }
    return true;
}

void snapshot_command(Op& op, bool blocking) {
    if (!g_server) {
        reply_err(op.sink(), "ERR snapshot subsystem is unavailable");
        return;
    }
    const SnapshotIoContext context = snapshot_io_context();
    if (!context.thread || !context.ring) {
        reply_err(op.sink(), "ERR snapshot command has no IO owner");
        return;
    }
    std::string error;
    const SnapshotManager::StartResult result =
        g_server->snapshot().start(*g_server, *context.thread, *context.ring, blocking, error);
    if (result == SnapshotManager::StartResult::Busy && !blocking &&
        !g_server->snapshot().in_progress()) {
        // No save is running: a client move or another control change is finishing. Keep the
        // request, as Redis does inside EXEC. The elected IO starts it.
        g_server->schedule_bgsave();
        reply_simple(op.sink(), "Background saving scheduled");
    } else if (result == SnapshotManager::StartResult::Busy) {
        reply_err(op.sink(), "ERR Background save already in progress");
    } else if (result == SnapshotManager::StartResult::Failed) {
        std::fprintf(stderr, "Snapshot error: %s\n", error.c_str());
        reply_err(op.sink(), "ERR");
    } else if (blocking) {
        reply_ok(op.sink());
    } else {
        reply_simple(op.sink(), "Background saving started");
    }
}

void cmd_save(Shard&, Op& op) { snapshot_command(op, true); }
void cmd_bgsave(Shard&, Op& op) {
    if (op.argc() > 1 && (op.argc() != 2 || !eq_icase(op.arg(1), "SCHEDULE"))) {
        reply_syntax(op.sink());
        return;
    }
    // An EXEC child runs on the IO retry walk. Snapshot capture drains
    // IO work itself, so leave it to the elected persistence worker.
    if (g_server && g_client && g_client->barrier_held_by(BarrierOwner::Exec)) {
        g_server->schedule_bgsave();
        reply_simple(op.sink(), "Background saving scheduled");
        return;
    }
    if (g_server && g_server->aof().rewrite_in_progress()) {
        if (op.argc() == 2) {
            g_server->schedule_bgsave();
            reply_simple(op.sink(), "Background saving scheduled");
        } else
            reply_err(op.sink(),
                      "ERR Another child process is active (AOF?): can't BGSAVE right now. "
                      "Use BGSAVE SCHEDULE in order to schedule a BGSAVE whenever possible.");
        return;
    }
    snapshot_command(op, false);
}
void cmd_bgrewriteaof(Shard&, Op& op) {
    if (g_server && g_server->aof().rewrite_in_progress()) {
        reply_err(op.sink(), "ERR Background append only file rewriting already in progress");
        return;
    }
    static constexpr const char* failed =
        "ERR Can't execute an AOF background rewriting. "
        "Please check the server logs for more information.";
    if (!g_server) {
        reply_err(op.sink(), failed);
        return;
    }
    const bool scheduled = g_server->snapshot().in_progress();
    if (!g_server->aof().request_rewrite()) {
        reply_err(op.sink(), failed);
        return;
    }
    if (!g_server->aof().configured()) {
        if (scheduled)
            g_server->schedule_offline_rewrite();
        else {
            const auto context = snapshot_io_context();
            std::string error;
            if (!context.thread || !context.ring ||
                !g_server->aof().start_offline_rewrite(*context.thread, *context.ring, error)) {
                std::fprintf(stderr, "AOF rewrite error: %s\n", error.c_str());
                reply_err(op.sink(), failed);
                return;
            }
        }
    }
    reply_simple(op.sink(), scheduled ? "Background append only file rewriting scheduled"
                                      : "Background append only file rewriting started");
}
void cmd_lastsave(Shard&, Op& op) {
    reply_int(op.sink(),
              g_server ? static_cast<long long>(g_server->snapshot().last_save_time()) : 0);
}

void cmd_ping(Shard&, Op& op) {
    if (op.argc() == 2)
        reply_bulk(op.sink(), op.arg(1));
    else
        reply_pong(op.sink());
}

void cmd_echo(Shard&, Op& op) { reply_bulk(op.sink(), op.arg(1)); }

void cmd_auth(Shard&, Op& op) {
    const Slice password = op.argc() == 2 ? op.arg(1) : op.arg(2);
    if (op.argc() == 2 && acl_default_nopass()) {
        reply_err(
            op.sink(),
            "ERR AUTH <password> called without any password configured for the default user. Are you sure your configuration is correct?");
        return;
    }
    const Slice username = op.argc() == 2 ? Slice("default", 7) : op.arg(1);
    if (!authenticate_acl_user(username, password)) {
        if (g_server) g_server->note_auth_failure();
        note_acl_auth_denial(op, username);
        reply_err(op.sink(), "WRONGPASS invalid username-password pair or user is disabled.");
        return;
    }
    if (g_client) g_client->set_authenticated(true);
    reply_ok(op.sink());
}

void cmd_hello(Shard&, Op& op) {
    HelloCall call;
    std::string error;
    if (!auth_parse_hello(op, call, error)) {
        reply_err(op.sink(), error.c_str());
        return;
    }
    const int64_t version = call.has_version ? call.version : g_client && g_client->resp3() ? 3 : 2;
    if (call.has_auth) {
        if (!authenticate_acl_user(call.username, call.password)) {
            if (g_server) g_server->note_auth_failure();
            note_acl_auth_denial(op, call.username);
            reply_err(op.sink(), "WRONGPASS invalid username-password pair or user is disabled.");
            return;
        }
        if (g_client) g_client->set_authenticated(true);
    }
    if (g_server && g_server->requirepass_enabled() && (!g_client || !g_client->authenticated())) {
        reply_err(
            op.sink(),
            "NOAUTH HELLO must be called with the client already authenticated, otherwise the HELLO <proto> AUTH <user> <pass> option can be used to authenticate the client and select the RESP protocol version at the same time");
        return;
    }
    if (call.has_name) command_client_set_name(g_client, call.client_name);
    if (call.has_version && g_client) g_client->set_resp3(version == 3);
    const bool resp3 = version == 3;
    auto sink = op.sink();
    reply_map_header(sink, 7, resp3);
    reply_bulk(sink, Slice("server", 6));
    reply_bulk(sink, Slice("redis", 5));
    reply_bulk(sink, Slice("version", 7));
    reply_bulk(sink, Slice(kRedisCompatVersion, std::strlen(kRedisCompatVersion)));
    reply_bulk(sink, Slice("proto", 5));
    reply_int(sink, static_cast<long long>(version));
    reply_bulk(sink, Slice("id", 2));
    reply_int(sink, g_client ? static_cast<long long>(g_client->id()) : 0);
    reply_bulk(sink, Slice("mode", 4));
    reply_bulk(sink, Slice("standalone", 10));
    reply_bulk(sink, Slice("role", 4));
    reply_bulk(sink, Slice("master", 6));
    reply_bulk(sink, Slice("modules", 7));
    reply_array_header(sink, 0);
}

void cmd_select(Shard&, Op& op) { multidb_select(g_server, g_client, op); }

void cmd_reset(Shard&, Op& op) {
    if (g_client) g_client->session().db_index = 0;
    if (g_client) {
        g_client->set_resp3(false);
        g_client->set_acl_user_idx(kAclDefaultUser);
        g_client->set_authenticated(!g_server || !g_server->requirepass_enabled());
    }
    command_client_reset_meta(g_client);
    reply_simple(op.sink(), "RESET");
}

void /* TOMO_TOOL_BIND cmd_debug_impl */ cmd_debug_impl(Shard& shard, Op& op) {
    const Slice subcommand = op.arg(1);
#ifdef TOMO_CONNRESET_TRACE
    if (eq_icase(subcommand, "close-stats") && op.argc() == 2) {
        const std::string out = connreset::dump();
        reply_verbatim(op.sink(), Slice(out.data(), out.size()), "txt", op.resp3());
        return;
    }
#endif
    // REHASH-STATE is explicitly queued to shard 0 by IoLoop, unlike ordinary ConfigRoute
    // commands (which are IO-local). Reject an unrouted call before touching owner-only state.
    if (eq_icase(subcommand, "rehash-state") && op.argc() == 2) {
        if (op.shard != 0 || shard.id() != 0) {
            reply_err(op.sink(), "ERR REHASH-STATE requires shard-owner dispatch");
            return;
        }
        const auto progress = shard.store().rehash_progress();
        auto sink = op.sink();
        reply_array_header(sink, 7);
        reply_int(sink, shard.id());
        reply_int(sink, owner_load(shard.stats().rehashes));
        reply_int(sink, progress.current_capacity);
        reply_int(sink, progress.old_capacity);
        reply_int(sink, progress.cursor);
        reply_int(sink, progress.old_live);
        reply_int(sink, shard.store().size());
        return;
    }
    // Directed transport tests use this cold hook to prove that their retained sockets cover every
    // live IO producer. Returning the connection owner is observational and
    // does not alter placement and is available only behind the existing DEBUG permission gate.
    if (eq_icase(subcommand, "io-thread") && op.argc() == 2) {
        if (!g_client) {
            reply_err(op.sink(), "ERR no client context");
            return;
        }
        reply_int(op.sink(), static_cast<long long>(g_client->ifid_thread()));
        return;
    }
    // DEBUG HANDOFF <shard> <worker>   start one forced transfer (core/handoff.h)
    // DEBUG HANDOFF                    where the last one stands
    // +OK means that it has started. It can still be lifted; the second form tells. The
    // balancer starts the same transfers.
    if (eq_icase(subcommand, "handoff")) {
        if (!g_server || !g_server->nthreads()) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        if (op.argc() == 2) {
            const auto word = g_server->handoff_word();
            const auto& stats = g_server->handoff_board().stats;
            char text[256];
            const int used = std::snprintf(
                text, sizeof(text),
                "stage=%s epoch=%llu shard=%u from=%u to=%u owner=%u moved=%llu lifted=%llu",
                shard_seal::name(word.stage()), static_cast<unsigned long long>(word.epoch()),
                word.shard(), word.from(), word.to(),
                g_server->worker_of_shard(static_cast<int32_t>(
                    std::min<uint32_t>(word.shard(), g_server->nshards() - 1))),
                static_cast<unsigned long long>(stats.moved.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(stats.lifts()));
            reply_bulk(op.sink(), Slice(text, static_cast<uint32_t>(used)));
            return;
        }
        uint64_t shard_id = 0, worker = 0;
        if (op.argc() != 4 || !parse_u64(op.arg(2), shard_id) || !parse_u64(op.arg(3), worker)) {
            reply_err(op.sink(), "ERR DEBUG HANDOFF wants a shard and a worker");
            return;
        }
        std::string error;
        if (g_server->handoff_install(shard_id, worker, error))
            reply_ok(op.sink());
        else
            reply_err(op.sink(), error.c_str());
        return;
    }
    // The requesting connection's IO is the destination. Its own callback reserves
    // capacity; the source's ordinary LB tail retains every readiness/lifetime fence.
#ifdef TOMO_TEST_CLIENT_MOVE
    if (eq_icase(subcommand, "client-lb") && op.argc() == 3) {
        uint64_t id = 0;
        if (!parse_u64(op.arg(2), id) || !id) {
            reply_err(op.sink(), "ERR DEBUG CLIENT-LB wants a positive client ID");
            return;
        }
        if (!g_server || !g_thread || !g_client) {
            reply_err(op.sink(), "ERR no IO client context");
            return;
        }
        std::string error;
        if (!g_server->lb_debug_move_client(id, g_thread->id(), error)) {
            reply_err(op.sink(), error.c_str());
            return;
        }
        reply_ok(op.sink());
        return;
    }
#endif
    if (eq_icase(subcommand, "lbsignals") && op.argc() == 2) {
        // Raw monotonic dump; windowing is the reader's job (two calls, subtract). See lbsignals.h.
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        std::string out;
        lbsignals_format(lbsignals_capture(*g_server), out);
        reply_verbatim(op.sink(), Slice(out.data(), out.size()), "txt", op.resp3());
        return;
    }
    if (eq_icase(subcommand, "tripwire") && op.argc() == 2) {
        // Empty is a meaningful result: no resolver trip has latched since boot (or the probes
        // were never armed). The ring is a one-shot diagnostic while INFO's two counters continue
        // advancing after capture.
        const std::string out = atomic_tripwire_dump();
        reply_verbatim(op.sink(), Slice(out.data(), out.size()), "txt", op.resp3());
        return;
    }
    if (eq_icase(subcommand, "tripwire") && op.argc() == 3 &&
        (eq_icase(op.arg(2), "arm") || eq_icase(op.arg(2), "disarm"))) {
        // Observation is a per-op tax (mutex + pending-list walk on atomic reads), so it never
        // rides along with --enable-debug-command; a diagnosis session arms it explicitly.
        if (!atomic_tripwire_arm(eq_icase(op.arg(2), "arm"))) {
            reply_err(op.sink(), "ERR tripwire state unavailable");
            return;
        }
        reply_ok(op.sink());
        return;
    }
    // Direct DEBUG SLEEP is intercepted by IoLoop; EXEC uses multi.inc's owner join.
    // Both routes request the same process-wide pass-boundary pause.
#ifndef NDEBUG
    // Fail the next N FlatStore/ExpireIndex table calloc calls. This is deliberately reachable only
    // through the already-gated DEBUG command and is compiled out of assertion-disabled builds.
    if (eq_icase(subcommand, "table-alloc-fail") && op.argc() == 3) {
        uint64_t count = 0;
        if (!parse_u64(op.arg(2), count) || count > UINT32_MAX) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        flatstore_debug_fail_table_allocations(static_cast<uint32_t>(count));
        reply_ok(op.sink());
        return;
    }
#endif
    // Window widener for the cross-shard scan-ordering regression test. Holds a direct RENAME's
    // destination task for N extra owner passes AFTER its source hop is ready, which is exactly
    // the park a younger whole-owner walker used to run past. Production default is 0.
    if (eq_icase(subcommand, "atomic-direct-defer") && op.argc() == 3) {
        uint64_t passes = 0;
        if (!parse_u64(op.arg(2), passes) || passes > 1000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_atomic_direct_defer(static_cast<uint32_t>(passes));
        reply_ok(op.sink());
        return;
    }
    // LANE CAP for the armed local-read lane-admission battery. Lowers only the ADMISSION
    // threshold of the fused local-read lane (the ring keeps its physical size), so a single
    // connection pipelining more than the cap in one parse pass oversubscribes the lane inside
    // that pass. That is what makes the battery's anti-vacuity checks deterministic at gate scale
    // instead of a rate race against the drain that only a saturated rig can win. 0 restores the
    // derived value, which is what production always runs.
    if (eq_icase(subcommand, "read-local-lane-cap") && op.argc() == 3) {
        uint64_t cap = 0;
        if (!parse_u64(op.arg(2), cap) ||
            (g_server && cap > g_server->thread(0).task_capacity(0))) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_read_local_lane_cap(static_cast<uint32_t>(cap));
        reply_ok(op.sink());
        return;
    }
    // GEOMETRY INJECTOR for the parse-barrier ownership regression. While armed, every blocking
    // dispatch pins a SECOND owner on its connection's parse barrier, so the blocking command's
    // retirement releases a barrier it does not solely own. Production blocking dispatch requires
    // an empty ROB and then bars younger parsing, so the blocking op is alone and cannot meet a
    // second owner. That is why the overlap must be injected rather than provoked, and why a
    // battery that only replays real command sequences proves nothing about this code.
    // Production default is 0.
    //
    // Observable while armed: a frame pipelined BEHIND a blocking command stays unparsed after the
    // blocking reply retires, instead of being answered in the same flush pass. Clearing the latch
    // resumes it. Assert on barrier_releases_held in INFO STATS too -- if that did not move, the
    // hold never overlapped a retirement and the timing arm measured nothing.
    //
    // A LATCH, NOT A DURATION: a barred connection's io thread parks unbounded under io_uring, so
    // nothing would ever notice a clock expiring. Clear it from ANOTHER connection (the barred one
    // cannot be parsed, by construction) and then wake the io threads -- CLIENT LIST fans out to
    // every one of them and is the cheapest existing way to do it.
    if (eq_icase(subcommand, "txn-barrier-witness") && op.argc() == 3) {
        uint64_t armed = 0;
        if (!parse_u64(op.arg(2), armed) || armed > 1) {
            reply_err(op.sink(), "ERR expected 0 or 1");
            return;
        }
        txn_barrier_witness(armed != 0);
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "barrier-hold") && op.argc() == 3) {
        uint64_t armed = 0;
        if (!parse_u64(op.arg(2), armed) || armed > 1) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_barrier_hold(static_cast<uint32_t>(armed));
        reply_ok(op.sink());
        return;
    }
    // One-shot scheduler for the blocking idle-timeout regression. With no argument it reports
    // how many blocked -> unblocked transitions consumed the arm, so the test cannot pass without
    // reaching the retirement/cron ordering it claims to cover.
    if (eq_icase(subcommand, "blocking-timeout-reap")) {
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        if (op.argc() == 2) {
            reply_int(op.sink(), g_server->debug_blocking_timeout_reaps());
            return;
        }
        uint64_t armed = 0;
        if (op.argc() != 3 || !parse_u64(op.arg(2), armed) || armed > 1) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        g_server->set_debug_blocking_timeout_reap(armed != 0);
        reply_ok(op.sink());
        return;
    }
    // Which owner a key routes to. The hash seed is drawn from the kernel at every boot, so a test
    // cannot know from the key name alone whether a two-key command is one owner's work or a real
    // cross-shard group -- and a cross-shard battery that silently ran same-owner proves nothing.
    // This is the geometry oracle those batteries gate on.
    if (eq_icase(subcommand, "shard") && op.argc() == 3) {
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        // DEBUG has no key metadata, so multidb_stamp leaves its argv unnamespaced.
        // Use the operation's captured physical DB, including SELECT/SWAPDB mapping,
        // exactly as the real key commands whose geometry this oracle reports.
        Slice key = op.arg(2);
        key.set_namespace(op.physical_db);
        reply_int(op.sink(), g_server->router().shard_of(FlatStore::hash_key(key)));
        return;
    }
    // Batched geometry oracle. Each pair is truthful at the point it is read and preserves the
    // caller's key order. Deliberately do not take the placement transition lock: DEBUG remains a
    // and new placements rather than pretending to be one coherent placement snapshot.
    if (eq_icase(subcommand, "shards") && op.argc() >= 3) {
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        auto sink = op.sink();
        reply_array_header(sink, op.argc() - 2);
        for (uint32_t i = 2; i < op.argc(); i++) {
            Slice key = op.arg(i);
            key.set_namespace(op.physical_db);
            const int32_t sid = g_server->router().shard_of(FlatStore::hash_key(key));
            reply_array_header(sink, 2);
            reply_int(sink, sid);
            reply_int(sink, g_server->worker_of_shard(sid));
        }
        return;
    }
    // Geometry oracle for the B+ directed test. The server hash is boot-randomized, so the test
    // cannot manufacture an unrelated same-shard key whose filter cell is provably negative from
    // its name alone. Expose only the deterministic cell mapping, never the live cell contents;
    // the actual GET/MGET result and read-local counters remain the mechanism oracle.
    if (eq_icase(subcommand, "atomic-filter-cell") && op.argc() == 3) {
        Slice key = op.arg(2);
        key.set_namespace(op.physical_db);
        const uint64_t hash = FlatStore::hash_key(key);
        reply_int(op.sink(), FlatStore::foreign_read_filter_index(hash));
        return;
    }
    // Cold sum of independent owner counters; no process-wide hot RMW.
    if (eq_icase(subcommand, "unit-history-keys") && op.argc() == 2) {
        reply_int(op.sink(), g_server ? g_server->unit_history_keys() : 0);
        return;
    }
    if (eq_icase(subcommand, "atomic-plain-stale-cuts") && op.argc() == 2) {
        reply_int(op.sink(), xshard_plain_stale_cuts());
        return;
    }
    if (eq_icase(subcommand, "script-stage-watch") && op.argc() == 3) {
        uint64_t client = 0;
        if (!parse_u64(op.arg(2), client)) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_script_stage_watch(client);
        reply_ok(op.sink());
        return;
    }
    // Nonblocking admission witness: unlike COMMIT-DELAY, this latch leaves both executors
    // available for CONFIG. It retains the existing commit queue until explicitly released.
    if (eq_icase(subcommand, "atomic-commit-hold") && op.argc() == 3) {
        uint64_t held = 0;
        if (!parse_u64(op.arg(2), held) || held > 1) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_atomic_commit_hold(held != 0);
        reply_ok(op.sink());
        return;
    }
    // One-shot RENAME hop latch, in either atomic mode. The status witnesses source completion
    // while the destination is still parked; expiration is a failed harness, never a window hit.
    if (eq_icase(subcommand, "atomic-off-hop-hold") && op.argc() == 3) {
        uint64_t ceiling_ms = 0;
        if (!parse_u64(op.arg(2), ceiling_ms)) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        debug_atomic_off_hop_hold(ceiling_ms);
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "atomic-off-hop-status") && op.argc() == 2) {
        reply_int(op.sink(), debug_atomic_off_hop_status());
        return;
    }
    // One shared DEBUG delay word, with names for its two mode-specific boundaries. Atomic ON
    // holds a group between ticket draw and publication; atomic OFF parks non-lead mutation
    // owners at the scatter hop. Last writer wins, and zero through either alias disarms both.
    if ((eq_icase(subcommand, "atomic-commit-delay") ||
         eq_icase(subcommand, "atomic-off-hop-delay")) &&
        op.argc() == 3) {
        uint64_t microseconds = 0;
        if (!parse_u64(op.arg(2), microseconds) || microseconds > 1000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_hop_delay(static_cast<uint32_t>(microseconds));
        reply_ok(op.sink());
        return;
    }
    // Window widener for the session-monotonicity regression. Holds a plain read on its owner
    // before it resolves, so foreign commits have time to land between the IO-side dispatch of a
    // pipelined read and its execution. Production 0.
    if (eq_icase(subcommand, "atomic-read-delay") && op.argc() == 3) {
        uint64_t microseconds = 0;
        if (!parse_u64(op.arg(2), microseconds) || microseconds > 1000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_atomic_read_delay(static_cast<uint32_t>(microseconds));
        reply_ok(op.sink());
        return;
    }
    // Window widener for the EXEC fan-out regression. Parks every fragment of a cross-shard READ
    // except the one on its lead shard for N microseconds, so a transaction can commit strictly
    // between the lead fragment's answer and the rest. That straddle is the shape of the defect:
    // a reader with no pinned cut reports one key from after the transaction and the others from
    // before it. Production 0.
    if (eq_icase(subcommand, "txn-place-defer") && op.argc() == 3) {
        uint64_t delay = 0;
        if (!parse_u64(op.arg(2), delay) || delay > 10000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_txn_place_defer(static_cast<uint32_t>(delay));
        reply_ok(op.sink());
        return;
    }
    // Positive control: a one-shot microsecond stall between the next blocking registration's
    // empty probe and its registry add. A cross-owner push issued during that window is the race
    // the probe-then-add hole lost a wake into.
    if (eq_icase(subcommand, "blocking-register-defer") && op.argc() == 3) {
        uint64_t delay = 0;
        if (!parse_u64(op.arg(2), delay) || delay > 10000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_blocking_register_defer(static_cast<uint32_t>(delay));
        reply_ok(op.sink());
        return;
    }
#ifdef TOMO_TXNORDER_DEBUG
    if (eq_icase(subcommand, "txn-registry-visits") && op.argc() == 2) {
        reply_int(op.sink(), registry_visits.load(std::memory_order_relaxed));
        return;
    }
#endif
    if (eq_icase(subcommand, "txn-last-attempts") && op.argc() == 2) {
        reply_int(op.sink(), g_client ? multi_last_attempts(*g_client) : 0);
        return;
    }
    // What the kernel has left for this server (ExLoop::version_room), or: from here on as in a container
    // whose limit leaves so many bytes. -1 ends that. ASKED: how often the server has asked so far.
    if (eq_icase(subcommand, "version-room") && op.argc() == 2 && g_server) {
        reply_int(op.sink(),
                  static_cast<int64_t>(std::min<uint64_t>(g_server->memory_left()(), INT64_MAX)));
        return;
    }
    if (eq_icase(subcommand, "version-room") && op.argc() == 3 && g_server && op.arg(2).eq_icase("asked")) {
        reply_int(op.sink(), static_cast<int64_t>(g_server->memory_left().asked()));
        return;
    }
    if (eq_icase(subcommand, "version-room") && op.argc() == 3) {
        uint64_t bytes = UINT64_MAX;
        if (!g_server || (!op.arg(2).eq_icase("-1") && !parse_u64(op.arg(2), bytes))) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        g_server->memory_left().pretend(bytes);
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "atomic-fanout-defer") && op.argc() == 3) {
        uint64_t microseconds = 0;
        if (!parse_u64(op.arg(2), microseconds) || microseconds > 10000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_atomic_fanout_defer(static_cast<uint32_t>(microseconds));
        reply_ok(op.sink());
        return;
    }
    // Deterministic positive control for the atomic-OFF conditional-mover race. The hook parks a
    // RENAMENX/COPY destination validation without blocking its executor, so a second contender can
    // validate the same empty destination before either publishes phase two. Atomic-ON groups do
    // not arm it; their reservation/revalidation semantics are unchanged.
    if (eq_icase(subcommand, "atomic-conditional-defer") && op.argc() == 3) {
        uint64_t microseconds = 0;
        if (!parse_u64(op.arg(2), microseconds) || microseconds > 10000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_atomic_conditional_defer(static_cast<uint32_t>(microseconds));
        reply_ok(op.sink());
        return;
    }
    // Window widener for the cross-owner script reservation regression. Parks every declared key's
    // GATHER task except the coordinator's own for N microseconds AFTER the reservation sub-wave
    // has armed every key and the cut has been chosen. A plain write landing in that park must be
    // forced through MVCC by the reservation; if it is not, the activation reads one key from
    // before the write and another from after it and never notices. Production 0.
    if (eq_icase(subcommand, "script-stage-defer") && op.argc() == 3) {
        uint64_t microseconds = 0;
        if (!parse_u64(op.arg(2), microseconds) || microseconds > 10000000) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        g_server->set_debug_script_stage_defer(static_cast<uint32_t>(microseconds));
        reply_ok(op.sink());
        return;
    }
#if TOMO_STRICT_BUILD
    if (eq_icase(subcommand, "order") && op.argc() == 2 && g_server) {
        std::string out;
        append_strict_iop_info(out, *g_server);
        reply_bulk(op.sink(), Slice(out.data(), out.size()));
        return;
    }
    if (eq_icase(subcommand, "strict-hold") && op.argc() == 5 && g_server) {
        uint64_t client = 0, shard = 0;
        const bool on = eq_icase(op.arg(4), "on");
        if (!parse_u64(op.arg(2), client) || !client || !parse_u64(op.arg(3), shard) ||
            shard >= g_server->nshards() || (!on && !eq_icase(op.arg(4), "off"))) {
            reply_err(op.sink(), "ERR expected client id, shard and on|off");
            return;
        }
        g_server->strict_iop().hold(client, static_cast<uint32_t>(shard), on, order::current_owner);
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "strict-m-hold") && op.argc() == 3 && g_server) {
        const bool on = eq_icase(op.arg(2), "on");
        if (!on && !eq_icase(op.arg(2), "off")) {
            reply_err(op.sink(), "ERR expected on|off");
            return;
        }
        g_server->strict_m_hold(on);
        reply_ok(op.sink());
        return;
    }
#endif
    if (eq_icase(subcommand, "strict-order") && op.argc() == 2 && g_server) {
        const std::string out = strict_order_debug(*g_server);
        reply_bulk(op.sink(), Slice(out.data(), out.size()));
        return;
    }
    if (eq_icase(subcommand, "reorder-state") && op.argc() == 2 && g_server) {
        std::string body;
        if (const auto* owners = g_server->held_owners()) {
            for (uint32_t worker = 0; worker < g_server->nthreads(); ++worker) {
                body += "owner=" + std::to_string(worker);
                for (unsigned i = 0; i < r7::HeldCounters; ++i)
                    body +=
                        std::string(" ") + r7::held_fields[i] + "=" +
                        std::to_string(owners[worker].snapshot[i].load(std::memory_order_relaxed));
                body += "\r\n";
            }
        }
        reply_bulk(op.sink(), Slice(body.data(), body.size()));
        return;
    }
    if (eq_icase(subcommand, "long-yield-diagnostics") && (op.argc() == 2 || op.argc() == 3)) {
        uint64_t diagnostic_shard = 0;
        if (!g_server ||
            (op.argc() == 3 && (!command_parse_scan_cursor(op.arg(2), diagnostic_shard) ||
                                diagnostic_shard >= g_server->nshards()))) {
            reply_err(op.sink(), "ERR invalid diagnostic shard");
            return;
        }
        const auto& d = long_yield_diagnostics;
        std::string out;
        auto field = [&](const char* name, uint64_t value) {
            out += name;
            out += ':';
            out += std::to_string(value);
            out += "\r\n";
        };
        field("owner", g_server->worker_of_shard(shard.id()));
        field("rotations_pending", d.rotations);
        field("rotations_serviced", d.serviced);
        field("rotations_missed", d.missed);
        field("yielding_entries", d.yielding_entries);
        field("early_submit_rotations", d.early_submit_rotations);
        field("early_submit_entries", d.early_submit_entries);
        field("early_submit_ns", d.early_submit_ns);
        field("service_calls", d.calls);
        field("service_ran", d.ran);
        field("service_empty", d.empty);
        field("service_frozen", d.frozen);
        field("service_stopped", d.stopped);
        field("rotations_retry", d.retry);
        field("rotations_deferred", d.deferred);
        field("admissions", d.admissions);
        field("pending", d.pending);
        field("pending_max", d.pending_max);
        field("batch_refused", d.refused);
        field("park_pending", d.park_pending);
        field("gave_way", d.gave_way);
        field("gather_ns", d.gather_ns);
        field("piece_ns", d.piece_ns);
        field("look_ns", d.look_ns);
        field("slice_max_ns", d.slice_max_ns);
        field("slice_max_kind", d.slice_max_kind);
        field("gap_max_ns", d.gap_max_ns);
        field("gap_max_rotations", d.gap_max_rotations);
        for (unsigned i = 0; i < 6; ++i) {
            const auto name = "gap_bucket_" + std::to_string(i);
            field(name.c_str(), d.gap_hist[i]);
        }
        reply_bulk(op.sink(), Slice(out.data(), out.size()));
        return;
    }
    if (eq_icase(subcommand, "scan-spread-starts") && op.argc() == 2 && g_server) {
        reply_array_header(op.sink(), g_server->nshards());
        for (uint32_t sh = 0; sh < g_server->nshards(); ++sh) {
            uint64_t total = 0;
            for (uint32_t t = 0; t < g_server->nthreads(); ++t)
                total += g_server->scan_spread_stats(t).starts[sh].load(std::memory_order_relaxed);
            reply_int(op.sink(), total);
        }
        return;
    }
    // One diagnostic subcommand: DEBUG EXEC-POLL 0|1 arms observations;
    // DEBUG EXEC-POLL returns per-owner cumulative counters (take deltas).
    if (eq_icase(subcommand, "exec-poll") && g_server) {
        if (op.argc() == 3) {
            uint64_t value = 0;
            if (!parse_u64(op.arg(2), value) || value > 1) {
                reply_err(op.sink(), "ERR expected 0 or 1");
                return;
            }
            g_server->set_debug_exec_poll(value != 0);
            reply_ok(op.sink());
            return;
        }
        if (op.argc() == 2) {
            std::string out;
            for (uint32_t owner = 0; owner < g_server->nthreads(); ++owner)
                for (unsigned resumed = 0; resumed < 2; ++resumed)
                    for (unsigned advanced = 0; advanced < 2; ++advanced)
                        for (unsigned wait = 0; wait < static_cast<unsigned>(ExecPollWait::Count);
                             ++wait) {
                            out += std::to_string(owner) + " " +
                                   (resumed ? "resume " : "initial ") +
                                   (advanced ? "advanced " : "wait ") + exec_poll_wait_names[wait] +
                                   " " +
                                   std::to_string(g_server->exec_poll_counters(owner)
                                                      .values[resumed][advanced][wait]
                                                      .load(std::memory_order_relaxed)) +
                                   "\n";
                        }
            for (uint32_t owner = 0; owner < g_server->nthreads(); ++owner) {
                const auto& c = g_server->exec_poll_counters(owner);
                out += std::to_string(owner) + " skips " + std::to_string(c.wait_skips.load()) +
                       " releases " + std::to_string(c.wait_releases.load()) + " backstops " +
                       std::to_string(c.wait_backstops.load()) + "\n";
            }
            reply_bulk(op.sink(), Slice(out.data(), out.size()));
            return;
        }
    }
    if (eq_icase(subcommand, "rl-drain") && g_server) {
        if (op.argc() != 2) {
            reply_err(op.sink(), "ERR RL-DRAIN takes no arguments");
            return;
        }
        if (op.argc() == 2) {
            std::string out;
            for (uint32_t tid = 0; tid < g_server->nthreads(); ++tid) {
                const auto& c = g_server->rl_drain_counters(tid);
                out += std::to_string(tid);
                out += " turns " + std::to_string(c.turns.load(std::memory_order_relaxed));
                out += " carry " + std::to_string(c.carry.load(std::memory_order_relaxed));
                out += " carry_max " + std::to_string(c.carry_max.load(std::memory_order_relaxed));
                out += " pressure_episodes " +
                       std::to_string(c.pressure_episodes.load(std::memory_order_relaxed));
                out +=
                    " boundaries " + std::to_string(c.boundaries.load(std::memory_order_relaxed));
                out += " boundary_entries " +
                       std::to_string(c.boundary_entries.load(std::memory_order_relaxed));
                out += " boundary_max " +
                       std::to_string(c.boundary_max.load(std::memory_order_relaxed));
                out += " parser_drains " +
                       std::to_string(c.parser_drains.load(std::memory_order_relaxed));
                out += " parser_entries " +
                       std::to_string(c.parser_entries.load(std::memory_order_relaxed));
                if (g_server->read_local_enabled()) {
                    out += " key_admits " +
                           std::to_string(c.key_admits.load(std::memory_order_relaxed));
                    out +=
                        " key_kept " + std::to_string(c.key_kept.load(std::memory_order_relaxed));
                    out += " key_drain_admits " +
                           std::to_string(c.key_drain_admits.load(std::memory_order_relaxed));
                }
                out += "\n";
            }
            reply_bulk(op.sink(), Slice(out.data(), out.size()));
            return;
        }
    }
    if (eq_icase(subcommand, "reorder-learn") && g_server && op.argc() == 3) {
        if (eq_icase(op.arg(2), "table") || eq_icase(op.arg(2), "stats")) {
            const auto out = g_server->reorder_learning_debug(eq_icase(op.arg(2), "table"));
            reply_bulk(op.sink(), Slice(out.data(), out.size()));
        } else {
            reply_err(op.sink(), "ERR REORDER-LEARN expects TABLE|STATS");
        }
        return;
    }
    if (eq_icase(subcommand, "embed-fit") && op.argc() == 3 && g_server) {
        if (eq_icase(op.arg(2), "state")) {
            std::string out;
            for (uint32_t sid = 0; sid < g_server->nshards(); ++sid) {
                const auto& state = g_server->shard(sid).store().embed_fit_stats();
                out += "shard " + std::to_string(sid);
                out += " external " +
                       std::to_string(state.extern_built.load(std::memory_order_relaxed));
                out += " embedded_free " +
                       std::to_string(state.embed_free.load(std::memory_order_relaxed));
                out += "\n";
            }
            reply_bulk(op.sink(), Slice(out.data(), out.size()));
        } else {
            reply_err(op.sink(), "ERR EMBED-FIT expects STATE");
        }
        return;
    }
    if ((eq_icase(subcommand, "script-apply-defer") ||
         eq_icase(subcommand, "script-escalate-force")) &&
        op.argc() == 3) {
        uint64_t value = 0;
        const bool force = eq_icase(subcommand, "script-escalate-force");
        if (!parse_u64(op.arg(2), value) || value > (force ? 1u : 10000000u)) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server) {
            reply_err(op.sink(), "ERR no server context");
            return;
        }
        if (force)
            g_server->set_debug_script_escalate_force(value);
        else
            g_server->set_debug_script_apply_defer(value);
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "set-active-expire") && op.argc() == 3) {
        if (!(op.arg(2) == Slice("0", 1) || op.arg(2) == Slice("1", 1))) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (g_server) g_server->set_active_expire_enabled(op.arg(2).p[0] == '1');
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "aof-stop-after-group-fragments") && op.argc() == 3) {
        uint64_t count = 0;
        if (!parse_u64(op.arg(2), count) || count == 0) {
            reply_err(op.sink(), "ERR value is not an integer or out of range");
            return;
        }
        if (!g_server || !g_server->aof().recording()) {
            reply_err(op.sink(), "ERR appendonly is disabled");
            return;
        }
        g_server->aof().debug_stop_after_group_fragments(count);
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "aof-rewrite-pause") && op.argc() == 3) {
        AofRewriteDebugStage stage = AofRewriteDebugStage::None;
        if (eq_icase(op.arg(2), "before-mark"))
            stage = AofRewriteDebugStage::BeforeMark;
        else if (eq_icase(op.arg(2), "before-manifest"))
            stage = AofRewriteDebugStage::BeforeManifest;
        else if (eq_icase(op.arg(2), "after-manifest"))
            stage = AofRewriteDebugStage::AfterManifest;
        else if (!eq_icase(op.arg(2), "off")) {
            reply_syntax(op.sink());
            return;
        }
        if (!g_server || !g_server->aof().recording()) {
            reply_err(op.sink(), "ERR appendonly is disabled");
            return;
        }
        g_server->aof().debug_rewrite_pause(stage);
        reply_ok(op.sink());
        return;
    }
    if (eq_icase(subcommand, "loadaof") && op.argc() == 2) {
        reply_err(op.sink(), "ERR internal DEBUG LOADAOF routing error");
        return;
    }
    if (eq_icase(subcommand, "borrowcount") && op.argc() == 2) {
        reply_err(op.sink(), "ERR internal DEBUG BORROWCOUNT routing error");
        return;
    }
    if (eq_icase(subcommand, "reload") && op.argc() == 2) {
        reply_err(op.sink(), "ERR internal DEBUG RELOAD routing error");
        return;
    }
    // Keep the two existing TU inlining profiles stable. The isolated parser
    // also preserves this fallback's exact unknown-subcommand error text.
    if constexpr (kSingleDatabase) {
        debug_xread_registration_command(op);
        return;
    }
    debug_xread_registration_command(op);  // answers an unknown subcommand too
}

void cmd_quit(Shard&, Op& op) {
    reply_ok(op.sink());
    if (g_client) g_client->mark_closing();
}

void cmd_pubsub_only(Shard&, Op& op) { reply_err(op.sink(), "ERR internal pubsub routing error"); }

// MONITOR never reaches a shard: the io dispatcher routes it into climon_start_client_command.
// This row exists so registry validation, ACL categories and COMMAND DOCS see a real handler.
void cmd_monitor(Shard&, Op& op) {
    reply_err(op.sink(), "ERR MONITOR is unavailable in this execution context");
}

void cmd_client(Shard&, Op& op) {
    const Slice sub = op.arg(1);
    // Redis answers a wrong-arity subcommand with a per-subcommand message, and an unrecognised
    // one with the CLIENT HELP pointer -- never with a bare syntax error.
    static constexpr struct {
        const char* name;
        const char* lower;
        int32_t min;
        int32_t max;
    } kArity[] = {
        {"ID", "id", 2, 2},           {"GETNAME", "getname", 2, 2}, {"SETNAME", "setname", 3, 3},
        {"SETINFO", "setinfo", 4, 4}, {"INFO", "info", 2, 2},       {"NO-EVICT", "no-evict", 3, 3},
    };
    for (const auto& entry : kArity) {
        if (!eq_icase(sub, entry.name)) continue;
        if (static_cast<int32_t>(op.argc()) < entry.min ||
            static_cast<int32_t>(op.argc()) > entry.max) {
            climon_wrong_args(op, entry.lower);
            return;
        }
        break;
    }
    if (eq_icase(sub, "ID") && op.argc() == 2) {
        reply_int(op.sink(), g_client ? static_cast<long long>(g_client->id()) : 0);
    } else if (eq_icase(sub, "SETNAME") && op.argc() == 3) {
        if (!valid_client_text(op.arg(2))) {
            reply_err(op.sink(),
                      "ERR Client names cannot contain spaces, newlines or special characters.");
            return;
        }
        command_client_set_name(g_client, op.arg(2));
        reply_ok(op.sink());
    } else if (eq_icase(sub, "GETNAME") && op.argc() == 2) {
        const std::string name = command_client_name(g_client);
        if (name.empty())
            reply_null(op.sink(), op.resp3());
        else
            reply_bulk(op.sink(), Slice(name.data(), name.size()));
    } else if (eq_icase(sub, "SETINFO") && op.argc() == 4) {
        if (!eq_icase(op.arg(2), "LIB-NAME") && !eq_icase(op.arg(2), "LIB-VER")) {
            std::string error = "ERR Unrecognized option '";
            error.append(op.arg(2).p, op.arg(2).n);
            error.push_back('\'');
            reply_err(op.sink(), error.c_str());
            return;
        }
        if (!valid_client_text(op.arg(3)) && op.arg(3).n != 0) {
            std::string error = "ERR ";
            error.append(op.arg(2).p, op.arg(2).n);
            error += " cannot contain spaces, newlines or special characters.";
            reply_err(op.sink(), error.c_str());
            return;
        }
        if (!command_client_set_info(g_client, op.arg(2), op.arg(3))) {
            reply_err(op.sink(), "ERR client metadata unavailable");
            return;
        }
        reply_ok(op.sink());
    } else if (eq_icase(sub, "REPLY")) {
        // Only EXEC gets here. The switch belongs to the connection's worker and counts whole
        // replies; the replies of one EXEC are one.
        if (op.argc() != 3)
            climon_wrong_args(op, "reply");
        else if (eq_icase(op.arg(2), "ON"))
            reply_ok(op.sink());
        else if (eq_icase(op.arg(2), "OFF") || eq_icase(op.arg(2), "SKIP"))
            reply_err(op.sink(),
                      "ERR CLIENT REPLY OFF and SKIP are not supported in a transaction");
        else
            reply_syntax(op.sink());
    } else if (eq_icase(sub, "INFO") && op.argc() == 2) {
        const std::string body = command_client_info_line(*g_client, now_ns() / 1000000ull);
        reply_verbatim(op.sink(), Slice(body.data(), body.size()), "txt", op.resp3());
    } else if (eq_icase(sub, "LIST") || eq_icase(sub, "KILL")) {
        reply_err(op.sink(), "ERR CLIENT scatter is unavailable in this execution context");
    } else if (eq_icase(sub, "NO-EVICT") && op.argc() == 3 &&
               (eq_icase(op.arg(2), "ON") || eq_icase(op.arg(2), "OFF"))) {
        // Exempts this connection only from aggregate memory eviction.
        command_client_set_no_evict(g_client, eq_icase(op.arg(2), "ON"));
        reply_ok(op.sink());
    } else if (eq_icase(sub, "NO-EVICT")) {
        reply_syntax(op.sink());
    } else {
        command_reply_subcommand_error(op, "CLIENT");
    }
}

void cmd_command(Shard&, Op& op) {
    if (auth_arity_reply(op, *op.spec, false)) return;
    auto sink = op.sink();
    if (op.argc() == 1) {
        const uint32_t count = command_registry_size();
        reply_array_header(sink, count);
        for (uint32_t i = 0; i < count; i++)
            command_metadata_reply_info(op, command_metadata_for(*command_registry_at(i)));
        return;
    }
    if (eq_icase(op.arg(1), "COUNT") && op.argc() == 2) {
        reply_int(sink, command_registry_size());
        return;
    }
    if (eq_icase(op.arg(1), "INFO")) {
        if (op.argc() == 2) {
            const uint32_t count = command_registry_size();
            reply_array_header(sink, count);
            for (uint32_t i = 0; i < count; i++)
                command_metadata_reply_info(op, command_metadata_for(*command_registry_at(i)));
            return;
        }
        reply_array_header(sink, op.argc() - 2);
        for (uint32_t i = 2; i < op.argc(); i++)
            command_metadata_reply_info(op, command_metadata_lookup(op.arg(i)));
        return;
    }
    if (eq_icase(op.arg(1), "DOCS")) {
        std::vector<const CommandMetadata*> specs;
        if (op.argc() == 2) {
            for (uint32_t i = 0; i < command_registry_size(); i++)
                specs.push_back(command_metadata_for(*command_registry_at(i)));
        } else {
            for (uint32_t i = 2; i < op.argc(); i++)
                if (const CommandMetadata* spec = command_metadata_lookup(op.arg(i)))
                    specs.push_back(spec);
        }
        reply_map_header(sink, specs.size(), op.resp3());
        for (const CommandMetadata* spec : specs) {
            reply_bulk(sink, command_metadata_name(*spec));
            command_metadata_reply_docs(op, *spec);
        }
        return;
    }
    // LIST / GETKEYS / GETKEYSANDFLAGS / HELP live in the server-tail feature file.
    if (server_tail_command_subcommand(op)) return;
    reply_err(
        sink,
        "ERR unknown subcommand or wrong number of arguments for 'command'. Try COMMAND HELP.");
}

static constexpr SubcommandArity kConfigSubcommands[] = {
    {"get", 3, -1}, {"set", 4, -1}, {"rewrite", 2, 2}, {"resetstat", 2, 2}, {"help", 2, 2},
};

using ConfigUpdates = std::vector<std::pair<ConfigValue*, std::string>>;

struct ConfigApplyResult {
    const Op* op;
    std::string error;
};
std::list<ConfigApplyResult> g_config_apply_results;  // g_config_mu; retired at reply assembly

// The one reservation site for both owner-side verdicts of a scattered SET.
[[gnu::noinline]] ConfigApplyResult& config_reserve_result(const Op& op) {
    g_config_apply_results.push_back({&op, {}});
    return g_config_apply_results.back();
}

[[gnu::noinline]] bool config_collect_owner(Op& op, ConfigUpdates& updates) {
    ConfigApplyResult* verdict = nullptr;
    for (auto& result : g_config_apply_results)
        if (result.op == &op) {
            if (!result.error.empty()) return false;
            verdict = &result;
            break;
        }
    // A reserved verdict means an earlier fragment already applied this SET.
    if (!op.has_scatter_state()) return collect_config_updates(op, updates, !verdict);
    // A scatter fragment must not write the shared reply. Collect into a private Op;
    // reply assembly emits its error once.
    Op scratch;
    bool copied = true;
    for (uint32_t i = 0; copied && i < op.argc(); i++) copied = scratch.push_arg(op.arg(i));
    {
        ErrorStatsProbe disposable;
        if (copied && collect_config_updates(scratch, updates, !verdict)) return true;
    }
    ConfigApplyResult& result = verdict ? *verdict : config_reserve_result(op);
    if (copied && scratch.reply.size() > 3 && scratch.reply.data()[0] == '-')
        result.error.assign(scratch.reply.data() + 1, scratch.reply.size() - 3);
    else
        result.error.assign("ERR out of memory");
    return false;
}

AppendFsyncPolicy config_fsync_policy(const std::string& value) {
    return value == "always" ? AppendFsyncPolicy::Always
           : value == "no"   ? AppendFsyncPolicy::No
                             : AppendFsyncPolicy::Everysec;
}

bool config_aof_transition(const ConfigValue& item) {
    return !std::strcmp(item.name, "appendonly") || !std::strcmp(item.name, "appendfsync");
}

bool config_listener_parameter(const ConfigValue& item) {
    return !std::strcmp(item.name, "port") || !std::strcmp(item.name, "bind") ||
           !std::strcmp(item.name, "maxclients") || !std::strcmp(item.name, "tls-auth-clients");
}

// One CONFIG owns control across the cut. All fragments see the same Op under
// ConfigChange. A fragment can yield to the very group its worker still has to
// finish. The first one back after the drain either applies or refuses the SET.
// The barrier is that of a save, with the same duties for him who raises it. Every
// worker hears of it, because one that sleeps can hold what an open group waits
// for (multi_release_idle_reads). And the wait has an end: if no group has finished
// for as long as a save would wait, the rendezvous refuses this SET, and everybody
// behind the barrier goes on.
struct ConfigCut {
    static inline const Op* draining = nullptr;
    static inline std::atomic<uint64_t> waited{0};
    static inline uint64_t open = 0,
                           since = 0;  // the groups that are left, and when the last one went
    const Op& op;
    bool parked = false;
    bool refused = false;  // a save, a move or another change has control: that is the answer

    bool held() const { return draining == &op; }
    bool ready(const ConfigUpdates& updates) {
        const bool resume = held();
        if (!resume) {
            for (const auto& result : g_config_apply_results)
                if (result.op == &op) return true;  // an earlier fragment already applied it
            for (const auto& [item, value] : updates) {
                if (std::strcmp(item->name, "appendonly") ||
                    (value == "yes") == g_server->aof().configured())
                    continue;
                if (draining) return false;
                if (!cfgfix_control_begin(*g_server)) return refused = true;
                draining = &op;
                g_server->set_snapshot_atomic_barrier(true);
                g_server->wake_peers_from(g_config_worker, true);
                break;
            }
        }
        if (!held()) return true;
        const uint64_t left = g_server->atomic_apply_inflight(), now = now_ns();
        if (!resume || left != open) {
            open = left;
            since = now;
        }
        parked = left && now - since < Server::kShutdownSaveWaitNs;
        if (parked && !resume) waited.fetch_add(1, std::memory_order_relaxed);
        return !parked;
    }
    ~ConfigCut() {
        if (parked || !held()) return;
        draining = nullptr;
        g_server->set_snapshot_atomic_barrier(false);
        g_server->atomic_ring_credit_waiters(g_config_worker);
        cfgfix_control_end(*g_server);
        // The elected writer may have left the rendezvous before the request
        // was published. Only now can its snapshot take control.
        if (g_server->aof().initial_rewrite_pending())
            g_server->thread(g_server->aof().writer_tid())
                .raise<Door::Owner>(g_server->thread(g_config_worker));
    }
};

bool config_apply_listeners(Shard& sh, Op& op, ConfigUpdates& updates, const ConfigCut& cut,
                            ConfigLock& lock) {
    std::pair<ConfigValue*, std::string>* loan = nullptr;
    for (auto& update : updates)
        if (!std::strcmp(update.first->name, "zc-min")) loan = &update;
    bool listeners = false, locale = false, aof = false;
    std::optional<AppendFsyncPolicy> fsync;
    for (const auto& update : updates) {
        listeners |= config_listener_parameter(*update.first);
        locale |= !std::strcmp(update.first->name, "locale-collate");
        aof |= !std::strcmp(update.first->name, "appendonly");
        if (g_server && !std::strcmp(update.first->name, "appendfsync"))
            fsync = config_fsync_policy(update.second);
    }
    if ((!(listeners || aof) || !g_server) && !locale && !fsync && !loan) return true;
    for (const auto& result : g_config_apply_results)
        if (result.op == &op) return result.error.empty();
    // Reserve the shared verdict before any apply action. All fragments see
    // this verdict before publishing scalar settings from the same SET.
    ConfigApplyResult standalone{&op, {}};
    auto& result = op.has_scatter_state() ? config_reserve_result(op) : standalone;
    zc::Receipt next;
    std::vector<LazyArray<ReleaseChan>> channels;
    if (loan) {
        auto refuse = [&](const char* reason) {
            result.error = std::string("ERR CONFIG SET failed (zc-min) - ") + reason;
            if (!op.has_scatter_state()) reply_err(op.sink(), result.error.c_str());
            return false;
        };
        if (loan_control.drain) return refuse("another change is being applied");
        if (loan_control.generation == UINT64_MAX) return refuse("generation exhausted");
        next = zc::requested(std::stoll(loan->second));
        if (g_server && !loan_control.active.effective && next.effective && !loan_control.kept) {
            try {
                const auto count = g_server->nthreads();
                channels.reserve(count);
                for (unsigned t = 0; t < count; ++t)
                    channels.push_back(make_lazy_array<ReleaseChan>(count));
            } catch (const std::bad_alloc&) {
                return refuse("return channel allocation");
            }
        }
    }
    if (const char* fsync_conflict =
            fsync ? g_server->aof().fsync_policy_conflict(*fsync) : nullptr) {
        result.error =
            std::string("ERR CONFIG SET failed (possibly related to argument 'appendfsync') - ") +
            fsync_conflict;
        if (!op.has_scatter_state()) reply_err(op.sink(), result.error.c_str());
        return false;
    }
    uint16_t port = g_server ? g_server->cfg().port : 0;
    std::string bind = g_server ? g_server->cfg().bind_addr : "";
    const char* parameter = "port";
    int appendonly = -1;
    struct PreparedLocale {
        locale_t value = nullptr;
        ~PreparedLocale() {
            if (value) freelocale(value);
        }
    } prepared;
    for (const auto& update : updates) {
        if (!std::strcmp(update.first->name, "port")) port = std::stoul(update.second);
        if (!std::strcmp(update.first->name, "bind")) {
            bind = update.second;
            parameter = "bind";
        }
        if (!std::strcmp(update.first->name, "appendonly")) appendonly = update.second == "yes";
        if (!std::strcmp(update.first->name, "locale-collate")) {
            prepared.value = newlocale(LC_COLLATE_MASK, update.second.c_str(), nullptr);
            if (!prepared.value) {
                result.error =
                    "ERR CONFIG SET failed (possibly related to argument 'locale-collate') - Invalid locale name";
                if (!op.has_scatter_state()) reply_err(op.sink(), result.error.c_str());
                return false;
            }
        }
    }
    std::string reason;
    const bool enabling = g_server && appendonly == 1 && !g_server->aof().configured();
    const auto rebind = [&] {
        if (cut.refused) {
            reason = kCfgfixBusy;
            return false;
        }
        lock.unlock();  // the others want it on their way to the rendezvous; ConfigChange stays with us
        const bool done = cfgfix_rebind(*g_server, g_server->worker_of_shard(sh.id()), port, bind,
                                        reason, appendonly, fsync, cut.held());
        lock.lock();
        return done;
    };
    if (!(listeners || aof) || !g_server || rebind()) {
        // Publish once under the same lock as validation. A live enable already did this in
        // its rendezvous. A delayed shard-zero fragment must never create a new hold.
        if (fsync && !enabling) g_server->aof().set_fsync_policy(*fsync);
        // Keep CONFIG GET in the same order even if two SETs reach shard zero in reverse.
        if (g_server && (fsync || aof))
            for (const auto& update : updates)
                if (config_aof_transition(*update.first)) update.first->value = update.second;
        // Commit these scalars with the first fragment's listener verdict.
        // A later shard-zero fragment must not replay an old cap over a new binding.
        if (listeners && g_server) {
            for (auto& [item, value] : updates) {
                if (!config_listener_parameter(*item)) continue;
                if (!std::strcmp(item->name, "maxclients")) {
                    const uint32_t clients = std::stoul(value);
                    if (clients > g_server->maxclients())
                        descriptor_table_grow(g_server->descriptors_for(clients));
                    g_server->set_maxclients(clients);
                }
                if (!std::strcmp(item->name, "tls-auth-clients")) {
                    auto& auth = const_cast<Config&>(g_server->cfg()).tls_auth_clients;
                    std::atomic_ref<TlsAuthClients>(auth).store(value == "no" ? TlsAuthClients::No
                                                                : value == "yes"
                                                                    ? TlsAuthClients::Yes
                                                                    : TlsAuthClients::Optional,
                                                                std::memory_order_relaxed);
                }
                item->value.swap(value);
            }
        }
        if (prepared.value) sort_locale_install(std::exchange(prepared.value, nullptr));
        if (loan) {
            for (unsigned t = 0; t < channels.size(); ++t)
                g_server->thread(t).install_release_mapping(std::move(channels[t]));
            // Off, or off again while storage of earlier loans is still there: every owner
            // says what it still has out (command_config_loans_settle).
            if (g_server && op.has_scatter_state() && !next.effective &&
                (loan_control.active.effective || loan_control.kept)) {
                loan_control.drain = &op;
                loan_control.remaining = g_server->nshards();
                loan_control.lent = 0;
            }
            if (next.effective) loan_control.kept = false;  // in use again, as it is
            loan->first->value.swap(loan->second);
            loan_control.active = next;
            ++loan_control.generation;
            if (g_server) g_server->publish_zc_min(next.effective);
        }
        return true;
    }
    if (aof && (!listeners || reason.starts_with("appendonly:"))) parameter = "appendonly";
    std::fprintf(stderr, "CONFIG %s: %s\n", parameter, reason.c_str());
    result.error =
        std::string("ERR CONFIG SET failed (possibly related to argument '") + parameter + "') - " +
        (reason == kCfgfixBusy ? "A save, a rewrite or another change of the server is under way. Try again."
         : !std::strcmp(parameter, "appendonly")
             ? appendonly == 1 ? "Unable to turn on AOF. Check server logs." : "Unable to turn off AOF. Check server logs."
         : !std::strcmp(parameter, "port") ? "Unable to listen on this port. Check server logs."
                                           : "Failed to bind to specified addresses.");
    if (!op.has_scatter_state()) reply_err(op.sink(), result.error.c_str());
    return false;
}

// The client percentage and its maxmemory base must be published together.
// Maxmemory policy and samples also decide admission and eviction on every shard
// owner. CONFIG SET publishes them exactly once and then has every owner apply them inside its own
// fragment, so the barrier's +OK follows each owner's switch (ExLoop::apply_memory_config).
bool config_memory_parameter(const ConfigValue& item) {
    return !std::strcmp(item.name, "maxmemory") || !std::strcmp(item.name, "maxmemory-clients") ||
           !std::strcmp(item.name, "maxmemory-policy") ||
           !std::strcmp(item.name, "maxmemory-samples");
}

// Every fragment of one CONFIG SET carries that command's public Op. Under g_config_mu the first
// fragment to arrive, on whichever owner, claims the single publication; any later fragment then
// finds it committed. The last fragment forgets the Op before the reply can retire and reuse it.
// A handler invoked without a scatter is its own only fragment.
struct MemoryPublicationClaim {
    const Op* op;
    uint32_t fragments;
};
std::vector<MemoryPublicationClaim> g_memory_publication_claims;  // guarded by g_config_mu

bool config_claim_memory_publication(const Op& op) {
    const uint32_t fragments = g_server && op.has_scatter_state() ? g_server->nshards() : 1;
    for (auto it = g_memory_publication_claims.begin(); it != g_memory_publication_claims.end();
         ++it) {
        if (it->op != &op) continue;
        if (++it->fragments >= fragments) g_memory_publication_claims.erase(it);
        return false;
    }
    if (fragments > 1) {
        // Unrecorded on allocation failure: later fragments republish this Op's same values.
        try {
            g_memory_publication_claims.push_back({&op, 1});
        } catch (const std::bad_alloc&) {
        }
    }
    return true;
}

// The claiming fragment, still under g_config_mu: table entries and live values together, in the
// order claims are made, so CONFIG GET and the owners always agree on the last CONFIG SET.
void config_publish_memory(Shard& sh, ConfigUpdates& updates) {
    // Shard 0 refuses an unusable locale before its table writes; never publish ahead of that.
    for (const auto& update : updates)
        if (!std::strcmp(update.first->name, "locale-collate") &&
            !sort_locale_valid(update.second.c_str()))
            return;
    for (auto& update : updates)
        if (config_memory_parameter(*update.first)) update.first->value = update.second;
    if (!g_server) return;
    // This thread owns sh, so this is its own mailbox. Only the claim publishes these three
    // values, under the lock held here, so the committed copy is the right base for the rest.
    LiveConfigSnapshot desired = g_server->live_config_snapshot(g_server->worker_of_shard(sh.id()));
    bool set_memory = false, set_policy = false, set_samples = false;
    std::optional<int64_t> clients;
    for (const auto& update : updates) {
        const Slice text(update.second.data(), static_cast<uint32_t>(update.second.size()));
        if (!std::strcmp(update.first->name, "maxmemory")) {
            parse_u64(text, desired.maxmemory);
            set_memory = true;
        } else if (!std::strcmp(update.first->name, "maxmemory-clients")) {
            clients = client_budget_setting(text.sv());
        } else if (!std::strcmp(update.first->name, "maxmemory-policy")) {
            parse_maxmemory_policy(text.sv(), desired.policy);
            set_policy = true;
        } else if (!std::strcmp(update.first->name, "maxmemory-samples")) {
            uint64_t samples = 0;
            parse_u64(text, samples);
            desired.samples = static_cast<uint32_t>(samples);
            set_samples = true;
        }
    }
    g_server->set_maxmemory_config(desired.maxmemory, desired.policy, desired.samples, set_memory,
                                   set_policy, set_samples, clients);
}

// `users`: also what belongs to the users (command_config_set_users).
bool config_step(Shard& sh, Op& op, bool can_park, bool users = true) {
    if (!command_validate_subcommand(op, "CONFIG", kConfigSubcommands,
                                     sizeof(kConfigSubcommands) / sizeof(kConfigSubcommands[0])))
        return true;
    if (eq_icase(op.arg(1), "GET") && op.argc() >= 3) {
        std::vector<std::pair<std::string, std::string>> matches;
        {
            ConfigLock lock;
            auto add = [&](Slice spelling, const ConfigValue& item) {
                for (const auto& present : matches)
                    if (eq_icase(spelling, present.first.c_str())) return;
                matches.emplace_back(std::string(spelling.p, spelling.n), item.value);
            };
            // Exact lookup preserves the caller's spelling. Pattern lookup
            // uses registered spellings; earlier matches win case-insensitive
            // deduplication, including an exact hidden-name lookup.
            for (uint32_t i = 2; i < op.argc(); ++i) {
                const Slice pattern = op.arg(i);
                bool glob = false;
                for (char ch : pattern) glob |= ch == '[' || ch == '*' || ch == '?';
                if (!glob) {
                    if (const ConfigValue* item = find_config(pattern)) add(pattern, *item);
                    continue;
                }
                for (const ConfigValue& item : g_config) {
                    if (item.hidden) continue;
                    auto match = [&](const char* spelling) {
                        const Slice name(spelling, std::strlen(spelling));
                        if (command_glob_match(pattern, name, true)) add(name, item);
                    };
                    match(item.name);
                    if (item.kind == ConfigKind::Encoding) {
                        const int key =
                            EncodingConfig::find(Slice(item.name, std::strlen(item.name)));
                        if (key >= 0 && EncodingConfig::settings[key].alias)
                            match(EncodingConfig::settings[key].alias);
                        if (key >= 0 && EncodingConfig::settings[key].tomo_alias)
                            match(EncodingConfig::settings[key].tomo_alias);
                    }
                }
            }
        }
        auto sink = op.sink();
        reply_map_header(sink, matches.size(), op.resp3());
        for (const auto& item : matches) {
            reply_bulk(sink, Slice(item.first.data(), item.first.size()));
            reply_bulk(sink, Slice(item.second.data(), item.second.size()));
        }
        return true;
    }
    if (eq_icase(op.arg(1), "SET")) {
        struct ConfigWorker {
            uint32_t before = g_config_worker;
            ConfigWorker(uint32_t tid) { g_config_worker = tid; }
            ~ConfigWorker() { g_config_worker = before; }
        } worker(g_server ? g_server->worker_of_shard(sh.id()) : UINT32_MAX);
        uint64_t latency_enable_start = 0;
        ConfigUpdates updates;
        bool memory_update = false, notify_update = false;
        {
            ConfigChange change;
            ConfigLock lock;
            // Loading and OS limits may change after IO validation; assembly owns the reply.
            ConfigCut cut{op};
            if (!config_collect_owner(op, updates)) return true;
            if (can_park && g_server && !cut.ready(updates)) return false;
            if (!config_apply_listeners(sh, op, updates, cut, lock)) return true;
            for (const auto& update : updates) {
                // A later claimant may already have published another value.
                // Never replay a delayed fragment's original argument.
                if (!std::strcmp(update.first->name, "zc-min"))
                    sh.set_zc_min(loan_control.active.effective);
                memory_update |= config_memory_parameter(*update.first);
                notify_update |= update.first->kind == ConfigKind::NotifyFlags;
            }
            // One claim per public Op, including a SET changing both families.
            // The first arriving fragment publishes before any owner switches.
            if ((memory_update || notify_update) && config_claim_memory_publication(op)) {
                if (memory_update) config_publish_memory(sh, updates);
                if (notify_update)
                    for (auto& update : updates) {
                        if (update.first->kind != ConfigKind::NotifyFlags) continue;
                        uint32_t flags = 0;
                        if (!parse_notify_flags(Slice(update.second.data(), update.second.size()),
                                                flags))
                            std::abort();
                        update.first->value = serialize_notify_flags(flags);
                        if (g_server) g_server->set_notify_events(flags);
                    }
            }
            if (sh.id() == 0) {
                // Redis samples an enabling CONFIG SET itself. Record this
                // transition on shard 0; other fragments exclude this command
                // because they may straddle the old/new per-pass selectors.
                if (g_server)
                    for (const auto& update : updates)
                        if (!std::strcmp(update.first->name, "latency-tracking") &&
                            update.second == "yes")
                            latency_enable_start = now_ns();
                for (auto& update : updates) {
                    if (update.first->kind == ConfigKind::LatencyPercentiles) {
                        // INFO copies this side vector under the same lock as
                        // the table. Preserve the input doubles, and publish
                        // the complete list together with its serialized value.
                        for (uint32_t i = 2; i < op.argc(); i += 2)
                            if (op.arg(i).eq_icase("latency-tracking-info-percentiles")) {
                                std::vector<double> next;
                                const char* error = nullptr;
                                if (!cfg_latency_percentiles(op.arg(i + 1), next, error))
                                    std::abort();
                                g_latency_percentiles.swap(next);
                                g_latency_percentiles_explicit = true;
                                break;
                            }
                    }
                    if ((!g_server || !config_listener_parameter(*update.first)) &&
                        std::strcmp(update.first->name, "zc-min") &&
                        !config_memory_parameter(*update.first) &&
                        !(g_server && config_aof_transition(*update.first)) &&
                        update.first->kind != ConfigKind::NotifyFlags)
                        update.first->value = update.second;
                    if (!std::strcmp(update.first->name, "busy-reply-threshold") ||
                        !std::strcmp(update.first->name, "lua-time-limit")) {
                        if (g_server) g_server->set_script_time_limit(std::stoll(update.second));
                        for (auto& alias : g_config)
                            if (!std::strcmp(alias.name, "busy-reply-threshold") ||
                                !std::strcmp(alias.name, "lua-time-limit"))
                                alias.value = update.second;
                    }
                    if (!std::strcmp(update.first->name, "shutdown-timeout") && g_server)
                        g_server->set_shutdown_timeout(
                            static_cast<uint32_t>(std::stoul(update.second)));
                    if (update.first->kind == ConfigKind::Process) {
                        const int index = cfg_process_find(
                            Slice(update.first->name, std::strlen(update.first->name)));
                        const auto& spec = process_configs[index];
                        if (cfg_process_ignored(spec) && update.second != spec.value) {
                            ++g_redis_ignored_options;
                            std::fprintf(
                                stderr,
                                "WARNING: ignored Redis option %s has a non-default value\n",
                                spec.name);
                        }
                    }
                    if (!std::strcmp(update.first->name, "client-output-buffer-limit")) {
                        ClientOutputBufferLimits parsed;
                        const ClientOutputBufferLimits defaults;
                        const char* error = nullptr;
                        const Slice text(update.second.data(), update.second.size());
                        if (parse_client_output_buffer_limit_slice(text, defaults, parsed, error))
                            g_client_obuf_limits = parsed;
                    }
                }
            }
        }

        // This owner switches every store it holds, and its admission/eviction caches, to the
        // committed maxmemory family now. This CONFIG SET's claim was published under g_config_mu
        // by this fragment or by one that took the lock earlier, so the committed values are at
        // least its own. The +OK waits for all fragments, so it cannot precede any owner's switch.
        if (memory_update) {
            const OwnerMemoryConfigHook hook = owner_memory_config_hook;
            if (hook.apply) hook.apply(hook.owner);
        }

        // A delayed fragment observes any intervening publication as well.
        if (notify_update && g_server) {
            const auto flags = g_server->configured_notify_events();
            sh.set_notify_mask(flags |
                               (g_server->climon_tracking_clients() ? NOTIFY_TRACKING : 0u) |
                               (g_server->save_schedule_armed() ? NOTIFY_SAVE : 0u));
        }

        // The remaining process-global knobs (committed mailbox copies read each pass) are
        // published once from shard 0's task rather than per shard. The maxmemory family is not:
        // its single publication and per-owner switch are above.
        if (sh.id() == 0 && g_server) {
            for (const auto& update : updates) {
                if (!std::strcmp(update.first->name, "loglevel")) {
                    cfgfix_loglevel(update.second.c_str());
                } else if (!std::strcmp(update.first->name, "key-load-delay")) {
                    cfgfix_key_load_delay(std::strtol(update.second.c_str(), nullptr, 10));
                } else if (!std::strcmp(update.first->name, "save")) {
                    std::vector<SaveClause> clauses;
                    if (!cfg_parse_save_schedule(update.second.data(), update.second.size(),
                                                 clauses))
                        std::abort();
                    g_server->set_save_schedule(clauses);
                } else if (update.first->kind == ConfigKind::Shutdown) {
                    uint8_t flags = 0;
                    const char* error = nullptr;
                    if (!cfg_shutdown_flags(Slice(update.second.data(), update.second.size()),
                                            flags, error))
                        std::abort();
                    g_server->set_shutdown_policy(
                        !std::strcmp(update.first->name, "shutdown-on-sigint"), flags);
                } else if (!std::strcmp(update.first->name, "proto-max-bulk-len")) {
                    uint64_t value = 0;
                    if (!parse_u64(Slice(update.second.data(), update.second.size()), value))
                        std::abort();
                    g_server->set_proto_max_bulk_len(value);
                    g_proto_max_bulk_len.store(value, std::memory_order_relaxed);
                } else if (!std::strcmp(update.first->name, "client-query-buffer-limit")) {
                    uint64_t value = 0;
                    if (!parse_u64(Slice(update.second.data(), update.second.size()), value))
                        std::abort();
                    g_server->set_client_query_buffer_limit(value);
                }
            }
            uint32_t auto_percentage = g_server->aof().auto_rewrite_percentage();
            uint64_t auto_min_size = g_server->aof().auto_rewrite_min_size();
            bool set_auto_rewrite = false;
            for (const auto& update : updates) {
                uint64_t value = 0;
                if (!std::strcmp(update.first->name, "requirepass")) {
                    if (users)
                        auth_publish_requirepass(*g_server,
                                                 Slice(update.second.data(), update.second.size()));
                    continue;
                }
                if (!std::strcmp(update.first->name, "latency-tracking")) {
                    g_server->set_latency_tracking(update.second == "yes");
                    if (update.second != "yes") latency_tracking_discard_pending();
                    continue;
                }
                if (!std::strcmp(update.first->name, "protected-mode")) {
                    g_server->set_protected_mode(update.second == "yes");
                    continue;
                }
                if (!std::strcmp(update.first->name, "acl-pubsub-default")) {
                    if (users) acl_set_pubsub_default(update.second == "allchannels");
                }
                if (!std::strcmp(update.first->name, "aof-timestamp-enabled")) {
                    g_server->aof().set_timestamp_enabled(update.second == "yes");
                    continue;
                }
                if (!std::strcmp(update.first->name, "dynamic-hz")) {
                    g_server->set_dynamic_hz(update.second == "yes");
                    continue;
                }
                if (!parse_u64(Slice(update.second.data(), update.second.size()), value)) continue;
                if (!std::strcmp(update.first->name, "auto-aof-rewrite-percentage")) {
                    auto_percentage = static_cast<uint32_t>(value);
                    set_auto_rewrite = true;
                } else if (!std::strcmp(update.first->name, "auto-aof-rewrite-min-size")) {
                    auto_min_size = value;
                    set_auto_rewrite = true;
                } else if (!std::strcmp(update.first->name, "atomic"))
                    g_server->set_atomic_enabled(value != 0);
                else if (!std::strcmp(update.first->name, "embed-max"))  // for the values to come
                    g_embed_max.bytes.store(static_cast<uint32_t>(value),
                                            std::memory_order_relaxed);
                else if (!std::strcmp(update.first->name, "timeout"))
                    g_server->set_timeout(static_cast<uint32_t>(value));
                else if (!std::strcmp(update.first->name, "hz"))
                    g_server->set_hz(static_cast<uint32_t>(value));
                else if (!std::strcmp(update.first->name, "tcp-keepalive"))
                    g_server->set_tcp_keepalive(static_cast<uint32_t>(value));
                else if (!std::strcmp(update.first->name, "acllog-max-len"))
                    acl_set_log_max_len(value);
                else if (!std::strcmp(update.first->name, "slowlog-max-len"))
                    slowlog_set_max_len(value);
            }
            // Slow-log arming is published through the live seqlock so executors pick it up on
            // their next pass without any per-op load. Both knobs travel together because the
            // recorder is armed by either one.
            {
                int64_t slowlog_us = g_server->slowlog_log_slower_than();
                uint32_t latency_ms = g_server->latency_monitor_threshold();
                bool changed = false;
                for (const auto& update : updates) {
                    if (!std::strcmp(update.first->name, "slowlog-log-slower-than")) {
                        parse_i64_slice(Slice(update.second.data(), update.second.size()),
                                        slowlog_us);
                        changed = true;
                    } else if (!std::strcmp(update.first->name, "latency-monitor-threshold")) {
                        uint64_t parsed = 0;
                        if (parse_u64(Slice(update.second.data(), update.second.size()), parsed))
                            latency_ms = static_cast<uint32_t>(parsed);
                        changed = true;
                    }
                }
                if (changed) {
                    slowlog_set_threshold(slowlog_us);
                    g_server->set_slowlog_config(slowlog_us, latency_ms);
                }
            }
            if (set_auto_rewrite)
                g_server->aof().set_auto_rewrite_config(auto_percentage, auto_min_size);
            for (const auto& update : updates) {
                if (std::strcmp(update.first->name, "client-output-buffer-limit")) continue;
                ClientOutputBufferLimits parsed;
                const char* error = nullptr;
                const Slice text(update.second.data(), update.second.size());
                const ClientOutputBufferLimits defaults;
                if (parse_client_output_buffer_limit_slice(text, defaults, parsed, error)) {
                    g_server->set_client_output_buffer_limits(parsed);
                }
            }
        }

        TypeLimits limits = sh.type_limits();
        StreamLimits stream_limits = sh.stream_limits();
        for (const auto& update : updates) {
            if (update.first->kind == ConfigKind::Encoding) {
                const char* name = update.first->name;
                const int key = EncodingConfig::find(Slice(name, std::strlen(name)));
                int64_t value = 0;
                if (key < 0 || !cfg_parse_i64(update.second.c_str(), value)) std::abort();
                EncodingConfig::apply(limits, key, value);
                continue;
            }
            uint64_t value = 0;
            if (!parse_u64(Slice(update.second.data(), update.second.size()), value)) continue;
            const uint32_t v = static_cast<uint32_t>(value);
            if (!std::strcmp(update.first->name, "stream-node-max-bytes"))
                stream_limits.node_max_bytes = v;
            else if (!std::strcmp(update.first->name, "stream-node-max-entries"))
                stream_limits.node_max_entries = v;
        }
        sh.set_type_limits(limits);
        sh.set_stream_limits(stream_limits);
        // Encoding and stream limits are owner-local. A parked plan must
        // also miss if the last applying owner was not shard zero.
        if (g_server) g_server->invalidate_dispatch();
        if (latency_enable_start)
            latency_tracking_record(g_server->worker_of_shard(sh.id()), op,
                                    now_ns() - latency_enable_start);
        return true;
    }
    // REWRITE / RESETSTAT / HELP live in the server-tail feature file. They are IO-local, like GET.
    server_tail_config_subcommand(op);
    return true;
}

void cmd_config(Shard& sh, Op& op) { (void)config_step(sh, op, false); }

// Only armed boots expose these fields. New monitoring values are atomic snapshots.
struct HashViewInfo {
    uint64_t hits = 0;
    uint64_t fallback[ReadLocalHashStats::Count]{};
    uint64_t owner[static_cast<unsigned>(HashViewCounter::Count)]{};
    uint64_t live = 0, bytes = 0;
};
HashViewInfo hash_view_info(const Server& server) {
    HashViewInfo out;
    for (uint32_t t = 0; t < server.nthreads(); ++t) {
        const auto& stats = server.thread(t).read_local_hash_stats();
        out.hits += stats.hits.load(std::memory_order_relaxed);
        for (unsigned i = 0; i < ReadLocalHashStats::Count; ++i)
            out.fallback[i] += stats.fallback[i].load(std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < server.nshards(); ++i) {
        const auto* cache = server.shard(i).store().hash_view_cache_stats();
        if (!cache) continue;
        out.live += cache->live.load(std::memory_order_relaxed);
        out.bytes += cache->bytes.load(std::memory_order_relaxed);
        for (unsigned c = 0; c < static_cast<unsigned>(HashViewCounter::Count); ++c)
            out.owner[c] += cache->count(static_cast<HashViewCounter>(c));
    }
    return out;
}

// CONFIG RESETSTAT baseline. Every counter INFO reports here is a single-writer value owned by a
// shard owner or an IO loop; zeroing them from the calling thread would be a write race on the hot
// path. Instead RESETSTAT snapshots the aggregate and INFO subtracts it -- the reads are exactly
// the cross-thread reads INFO already performs, so nothing new is shared.
struct StatBaseline {
    uint64_t total_ops = 0;
    uint64_t sampled_ops = 0;
    uint64_t connections = 0;
    uint64_t hits = 0, misses = 0, expired = 0, evicted = 0, evicted_clients = 0;
    uint64_t expired_subkeys = 0;
    uint64_t rejected = 0, auth_failures = 0;
    uint64_t evicted_scripts = 0;
    uint64_t net_input_bytes = 0, net_output_bytes = 0;
    uint64_t keys = 0;
    uint64_t object_bytes = 0;
    uint64_t acl_denied_cmd = 0, acl_denied_key = 0, acl_denied_channel = 0, acl_denied_auth = 0;
    ReadLocalStats read_local;
    std::vector<uint64_t> command_calls;
    std::vector<uint64_t> rejected_calls, failed_calls;
};

std::mutex g_stat_baseline_mu;
StatBaseline g_stat_baseline;
// Separate cold baseline: disabled INFO keeps the public StatBaseline footprint.
HashViewInfo g_hash_view_baseline;

void add_read_local_stats(ReadLocalStats& total, const ReadLocalStats& local) {
    total.hits += local.hits;
    total.keyspace_hits += local.keyspace_hits;
    total.keyspace_misses += local.keyspace_misses;
    total.fallback_multi += local.fallback_multi;
    total.fallback_watch += local.fallback_watch;
    total.fallback_context += local.fallback_context;
    total.fallback_context_owner_key += local.fallback_context_owner_key;
    total.fallback_context_connection_state += local.fallback_context_connection_state;
    total.fallback_context_route += local.fallback_context_route;
    total.fallback_context_keymiss_notify += local.fallback_context_keymiss_notify;
    total.fallback_inflight_write += local.fallback_inflight_write;
    total.fallback_arm_transient += local.fallback_arm_transient;
    total.arm.arms += local.arm.arms;
    total.arm.sidecars += local.arm.sidecars;
    total.arm.write_ring_records += local.arm.write_ring_records;
    total.fallback_atomic_pending += local.fallback_atomic_pending;
    total.fallback_missing += local.fallback_missing;
    total.fallback_typed += local.fallback_typed;
    total.fallback_expired += local.fallback_expired;
    total.fallback_seq_churn += local.fallback_seq_churn;
    total.fallback_generation += local.fallback_generation;
    total.defer_lane_full += local.defer_lane_full;
    total.mget_local_hits += local.mget_local_hits;
    total.mget_fallback_multi += local.mget_fallback_multi;
    total.mget_fallback_watch += local.mget_fallback_watch;
    total.mget_fallback_context += local.mget_fallback_context;
    total.mget_fallback_context_owner_key += local.mget_fallback_context_owner_key;
    total.mget_fallback_context_connection_state += local.mget_fallback_context_connection_state;
    total.mget_fallback_context_route += local.mget_fallback_context_route;
    total.mget_fallback_context_keymiss_notify += local.mget_fallback_context_keymiss_notify;
    total.mget_fallback_inflight_write += local.mget_fallback_inflight_write;
    total.mget_fallback_arm_transient += local.mget_fallback_arm_transient;
    total.mget_fallback_atomic_pending += local.mget_fallback_atomic_pending;
    total.mget_fallback_typed += local.mget_fallback_typed;
    total.mget_fallback_expired += local.mget_fallback_expired;
    total.mget_fallback_seq_churn += local.mget_fallback_seq_churn;
    total.mget_fallback_generation += local.mget_fallback_generation;
}

void collect_stat_totals(StatBaseline& out) {
    out = StatBaseline{};
    if (!g_server) return;
    out.evicted_clients = g_server->client_budget.evicted();
    for (uint32_t i = 0; i < g_server->nshards(); i++) {
        const Shard& sh = g_server->shard(static_cast<int32_t>(i));
        out.hits += sh.stats().hits;
        out.misses += sh.stats().misses;
        out.expired += owner_load(sh.stats().expired);
        out.expired_subkeys += sh.store().field_expired();
        out.evicted += sh.published_evicted();
        out.keys += sh.published_size();
        out.object_bytes += sh.published_dataset_bytes();
    }
    out.command_calls.assign(command_ordinal_extent(), 0);
    out.rejected_calls.assign(command_ordinal_extent(), 0);
    out.failed_calls.assign(command_ordinal_extent(), 0);
    for (uint32_t t = 0; t < g_server->nthreads(); t++) {
        ThreadCtx& thread = g_server->thread(t);
        for (uint32_t index = 0; index < command_registry_size(); index++) {
            const uint32_t id = command_registry_at(index)->id;
            const uint64_t calls = thread.command_calls(id);
            out.command_calls[id] += calls;
            out.rejected_calls[id] += thread.command_rejected_calls(id);
            out.failed_calls[id] += thread.command_failed_calls(id);
            out.total_ops += calls;
            if (std::strcmp(command_registry_at(index)->name, "INFO")) out.sampled_ops += calls;
        }
        const LoopSignals& sig = thread.sig();
        out.connections += sig.accepts;
        out.acl_denied_cmd += sig.acl_access_denied_cmd;
        out.acl_denied_key += sig.acl_access_denied_key;
        out.acl_denied_channel += sig.acl_access_denied_channel;
        out.acl_denied_auth += sig.acl_access_denied_auth;
        out.net_input_bytes += sig.net_input_bytes.load(std::memory_order_relaxed);
        out.net_output_bytes += sig.net_output_bytes.load(std::memory_order_relaxed);
    }
    if (g_server->read_local_enabled()) {
        for (uint32_t t = 0; t < g_server->nthreads(); t++)
            add_read_local_stats(out.read_local, g_server->thread(t).read_local_stats());
        out.hits += out.read_local.keyspace_hits;
        out.misses += out.read_local.keyspace_misses;
    }
    out.rejected = g_server->rejected_conns() + g_server->rejected_connections();
    out.auth_failures = g_server->auth_failures();
    out.evicted_scripts = script_stats().evicted_scripts;
}

// Saturating: a baseline can only ever be <= the live counter, but a counter that wrapped or a
// shard that was added after the reset must not underflow into a nonsense INFO value.
inline uint64_t minus_baseline(uint64_t live, uint64_t base) {
    return live >= base ? live - base : 0;
}

// Hash and key-order telemetry does no work unless the local lane is armed.
[[gnu::cold, gnu::noinline]] void append_read_local_extra_info(std::string& body,
                                                               const Server& server) {
    uint64_t admits = 0, kept = 0, drain_admits = 0;
    for (uint32_t tid = 0; tid < server.nthreads(); ++tid) {
        const auto& c = server.rl_drain_counters(tid);
        admits += c.key_admits.load(std::memory_order_relaxed);
        kept += c.key_kept.load(std::memory_order_relaxed);
        drain_admits += c.key_drain_admits.load(std::memory_order_relaxed);
    }
    appendf(body,
            "read_local_order_key_admits:%llu\r\n"
            "read_local_order_key_kept:%llu\r\n"
            "read_local_order_key_drain_admits:%llu\r\n",
            static_cast<unsigned long long>(admits), static_cast<unsigned long long>(kept),
            static_cast<unsigned long long>(drain_admits));
    const auto view = hash_view_info(server);
    HashViewInfo base;
    {
        std::lock_guard<std::mutex> lock(g_stat_baseline_mu);
        base = g_hash_view_baseline;
    }
    appendf(body, "read_local_hash_hits:%llu\r\n",
            static_cast<unsigned long long>(minus_baseline(view.hits, base.hits)));
    static constexpr const char* reasons[] = {"view",           "typed",     "expired",
                                              "atomic_pending", "seq_churn", "order_fence",
                                              "inflight_write", "other"};
    uint64_t fallbacks = 0;
    for (unsigned i = 0; i < ReadLocalHashStats::Count; ++i) {
        if (i == ReadLocalHashStats::OrderFence) continue;
        const uint64_t value = minus_baseline(view.fallback[i], base.fallback[i]);
        fallbacks += value;
        appendf(body, "read_local_hash_fallback_%s:%llu\r\n", reasons[i],
                static_cast<unsigned long long>(value));
    }
    appendf(body, "read_local_hash_fallbacks:%llu\r\n", static_cast<unsigned long long>(fallbacks));
    static constexpr const char* counters[] = {
        "views_built", "dropped_write",  "dropped_retire", "dropped_atomic", "evicted_clock",
        "refused_cap", "refused_budget", "refused_unsafe", "refused_ttl",    "refused_oom"};
    static_assert(std::size(counters) == static_cast<unsigned>(HashViewCounter::Count));
    for (unsigned i = 0; i < std::size(counters); ++i)
        appendf(body, "read_local_hash_%s:%llu\r\n", counters[i],
                static_cast<unsigned long long>(minus_baseline(view.owner[i], base.owner[i])));
    appendf(body, "read_local_hash_view_count:%llu\r\nread_local_hash_view_bytes:%llu\r\n",
            static_cast<unsigned long long>(view.live),
            static_cast<unsigned long long>(view.bytes));
}

uint64_t accounted_memory_bytes(uint64_t object_bytes, uint64_t keys, uint64_t extra) {
    constexpr uint64_t overhead = FlatStore::kSlotOverheadPerKey;
    if (keys > (std::numeric_limits<uint64_t>::max() - object_bytes) / overhead)
        return std::numeric_limits<uint64_t>::max();
    const auto base = object_bytes + keys * overhead;
    return base + std::min(UINT64_MAX - base, extra);
}

bool info_section(Op& op, const char* wanted, bool included_by_default = true) {
    // EVERYTHING is the reference's alias for ALL plus module-generated sections. We load no
    // modules, so the two are identical here -- but omitting it made `INFO everything` match no
    // section at all and return an EMPTY reply, where the reference returns every section.
    if (op.argc() == 1) return included_by_default;
    for (uint32_t i = 1; i < op.argc(); i++) {
        if (eq_icase(op.arg(i), "ALL") || eq_icase(op.arg(i), "EVERYTHING") ||
            eq_icase(op.arg(i), wanted) || (included_by_default && eq_icase(op.arg(i), "DEFAULT")))
            return true;
    }
    return false;
}

void cmd_info(Shard&, Op& op) {
    // Match Redis's union of requested sections, including DEFAULT/ALL/EVERYTHING.
    // Use one sample for SERVER pressure fields and MEMORY's used_memory.
    const bool want_server = info_section(op, "SERVER");
    const bool want_stats = info_section(op, "STATS");
    const bool want_memory = info_section(op, "MEMORY");
    const bool want_keyspace = info_section(op, "KEYSPACE");
    const bool want_commands = info_section(op, "COMMANDSTATS", false);
    std::string body;
    const auto pressure = g_server && (want_server || want_memory) ? g_server->pressure_totals()
                                                                   : Server::PressureTotals{};
    uint64_t hits = 0, misses = 0, expired = 0, evicted = 0, keyspace_rehashes = 0,
             active_expire_reap_lag_ms_max = 0;
    uint64_t total_ops = 0, sampled_ops = 0, connections = 0, rejected = 0;
    uint64_t net_input_bytes = 0, net_output_bytes = 0, auth_failures = 0;
    uint64_t sends_submitted = 0, short_writes = 0, bytes_sent = 0, peer_aborts = 0,
             send_errors = 0, zc_sends = 0, zc_releases = 0;
    uint64_t acl_denied_cmd = 0, acl_denied_key = 0, acl_denied_channel = 0, acl_denied_auth = 0;
    uint64_t atomic_predecessor_reads = 0, atomic_chain_max = 0, atomic_promotions = 0,
             atomic_records_freed = 0, atomic_entries = 0, atomic_pending_entries = 0,
             atomic_cleanup_fast = 0, atomic_cleanup_slow = 0, atomic_localfast = 0,
             atomic_scan_holds = 0, blocking_waiters = 0, atomic_gauge_underflows = 0,
             atomic_exec_order_holds = 0, watch_reservation_waits = 0,
             watch_reservation_coexist = 0, watch_reservation_precommit_aborts = 0;
    uint64_t atomic_cancel_walks_skipped = 0, atomic_cancel_walks_taken = 0,
             atomic_deferred_examined = 0, atomic_deferred_examined_max = 0,
             atomic_deferred_waiting_hwm = 0;
    uint64_t hash_field_expires = 0, expired_hash_fields = 0, external_inplace = 0;
    uint64_t foreign_read_unsafe_refs = 0, foreign_read_occupied_cells = 0,
             foreign_read_wildcard_cells = 0, foreign_read_saturated_cells = 0,
             foreign_read_poisoned_shards = 0;
    uint64_t plain_accepts = 0, tls_accepts = 0, tls_handshakes_started = 0,
             tls_handshakes_completed = 0, tls_handshakes_failed = 0, tls_connections_freed = 0,
             tls_want_read = 0, tls_want_write = 0, tls_ciphertext_input = 0,
             tls_plaintext_input = 0, tls_input_drains = 0, tls_ciphertext_output = 0,
             tls_plaintext_output = 0, tls_zc_suppressed = 0, tls_ktls_active = 0,
             tls_ktls_fallback = 0;
    // --net-io epoll only. Both stay zero on the io_uring engine, which is what makes them usable
    // as a live FIRED-MECHANISM proof: a test that claims to be running on epoll and sees
    // net_io_epoll_events at 0 is not running on epoll, and its other assertions prove nothing.
    uint64_t epoll_events = 0, epoll_recvs = 0;
    ReadLocalStats read_local;
    if (g_server) {
        if (want_stats)
            for (uint32_t i = 0; i < g_server->nshards(); i++) {
                const Shard& sh = g_server->shard(static_cast<int32_t>(i));
                hash_field_expires += sh.store().field_expire_count();
                expired_hash_fields += sh.store().field_expired();
                external_inplace += sh.store().external_inplace_overwrites();
                hits += sh.stats().hits;
                misses += sh.stats().misses;
                expired += owner_load(sh.stats().expired);
                evicted += sh.published_evicted();
                keyspace_rehashes += owner_load(sh.stats().rehashes);
                active_expire_reap_lag_ms_max =
                    std::max(active_expire_reap_lag_ms_max,
                             static_cast<uint64_t>(sh.published_active_expire_reap_lag_ms_max()));
                atomic_predecessor_reads += owner_load(sh.stats().atomic_predecessor_reads);
                atomic_chain_max =
                    std::max(atomic_chain_max, owner_load(sh.stats().atomic_chain_max));
                atomic_promotions += owner_load(sh.stats().atomic_promotions);
                atomic_records_freed += owner_load(sh.stats().atomic_records_freed);
                atomic_entries += owner_load(sh.stats().atomic_entries);
                atomic_gauge_underflows += owner_load(sh.stats().atomic_gauge_underflows);
                atomic_exec_order_holds += sh.stats().atomic_exec_order_holds;
                watch_reservation_waits += sh.stats().watch_reservation_waits;
                watch_reservation_coexist += sh.stats().watch_reservation_coexist;
                watch_reservation_precommit_aborts += sh.stats().watch_reservation_precommit_aborts;
                atomic_pending_entries += sh.store().atomic_pending_entries();
                atomic_cancel_walks_skipped += sh.store().atomic_cancel_walks_skipped();
                atomic_cancel_walks_taken += sh.store().atomic_cancel_walks_taken();
                atomic_cleanup_fast += sh.store().atomic_cleanup_fast();
                atomic_cleanup_slow += sh.store().atomic_cleanup_slow();
                foreign_read_unsafe_refs += sh.store().foreign_read_unsafe_refs();
                foreign_read_occupied_cells += sh.store().foreign_read_occupied_cells();
                foreign_read_wildcard_cells += sh.store().foreign_read_wildcard_cells();
                foreign_read_saturated_cells += sh.store().foreign_read_saturated_cells();
                foreign_read_poisoned_shards += sh.store().foreign_read_poisoned();
                blocking_waiters += sh.blocking_waiters();
            }
        if (want_stats) {
            for (uint32_t t = 0; t < g_server->nthreads(); t++) {
                for (uint32_t index = 0; index < command_registry_size(); index++) {
                    const uint32_t id = command_registry_at(index)->id;
                    const uint64_t calls = g_server->thread(t).command_calls(id);
                    total_ops += calls;
                    if (!op.spec || id != op.spec->id) sampled_ops += calls;
                }
                connections += g_server->thread(t).sig().accepts;
                atomic_localfast += g_server->thread(t).atomic_localfast();
                atomic_scan_holds += g_server->thread(t).atomic_scan_holds();
                acl_denied_cmd += g_server->thread(t).sig().acl_access_denied_cmd;
                acl_denied_key += g_server->thread(t).sig().acl_access_denied_key;
                acl_denied_channel += g_server->thread(t).sig().acl_access_denied_channel;
                acl_denied_auth += g_server->thread(t).sig().acl_access_denied_auth;
                const LoopSignals& sig = g_server->thread(t).sig();
                plain_accepts += sig.plain_accepts;
                tls_accepts += sig.tls_accepts;
                tls_handshakes_started += sig.tls_handshakes_started;
                tls_handshakes_completed += sig.tls_handshakes_completed;
                tls_handshakes_failed += sig.tls_handshakes_failed;
                tls_connections_freed += sig.tls_connections_freed;
                tls_want_read += sig.tls_want_read;
                tls_want_write += sig.tls_want_write;
                tls_ciphertext_input += sig.tls_ciphertext_input_bytes;
                tls_plaintext_input += sig.tls_plaintext_input_bytes;
                tls_input_drains += sig.tls_input_drains;
                tls_ciphertext_output += sig.tls_ciphertext_output_bytes;
                tls_plaintext_output += sig.tls_plaintext_output_bytes;
                tls_zc_suppressed += sig.tls_zc_suppressed;
                tls_ktls_active += sig.tls_ktls_active;
                tls_ktls_fallback += sig.tls_ktls_fallback;
                epoll_events += sig.epoll_events;
                epoll_recvs += sig.epoll_recvs;
                const auto& deferred = g_server->thread(t).atomic_admission_state();
                atomic_deferred_examined += deferred.deferred_examined;
                atomic_deferred_examined_max =
                    std::max(atomic_deferred_examined_max, deferred.deferred_examined_max.load());
                atomic_deferred_waiting_hwm =
                    std::max(atomic_deferred_waiting_hwm, deferred.deferred_waiting_hwm.load());
                net_input_bytes += sig.net_input_bytes.load(std::memory_order_relaxed);
                net_output_bytes += sig.net_output_bytes.load(std::memory_order_relaxed);
                if (const WbEngine* wb = g_server->thread(t).wb_engine()) {
                    const WbEngine::Stats& stats = wb->stats();
                    sends_submitted += stats.sends_submitted;
                    short_writes += stats.short_writes;
                    bytes_sent += stats.bytes_sent;
                    peer_aborts += stats.peer_aborts;
                    send_errors += stats.send_errors;
                    zc_sends += stats.zc_sends;
                    zc_releases += stats.zc_releases;
                }
            }
            if (g_server->read_local_enabled()) {
                for (uint32_t t = 0; t < g_server->nthreads(); t++)
                    add_read_local_stats(read_local, g_server->thread(t).read_local_stats());
            }
            // Redis counts BOTH accept-time reject classes in rejected_connections: maxclients
            // (networking.c:1355) and protected-mode denials (networking.c:1306).
            rejected = g_server->rejected_conns() + g_server->rejected_connections();
            auth_failures = g_server->auth_failures();
        }
    }
    StatBaseline baseline;
    const bool want_errors = info_section(op, "ERRORSTATS");
    if (want_stats || want_commands || want_errors) {
        std::lock_guard<std::mutex> lock(g_stat_baseline_mu);
        baseline = g_stat_baseline;
    }
    const uint64_t expired_subkeys =
        want_stats ? minus_baseline(expired_hash_fields, baseline.expired_subkeys) : 0;
    if (want_stats) {
        if (g_server && g_server->read_local_enabled()) {
            hits += read_local.keyspace_hits;
            misses += read_local.keyspace_misses;
        }
        // Apply the CONFIG RESETSTAT baseline to exactly the counters redis's RESETSTAT zeroes. The
        // active-expiry lag value is an absolute lifetime high-water gauge, so it is deliberately not
        // rebased: subtracting two maxima would no longer be a duration in milliseconds.
        total_ops = minus_baseline(total_ops, baseline.total_ops);
        connections = minus_baseline(connections, baseline.connections);
        hits = minus_baseline(hits, baseline.hits);
        misses = minus_baseline(misses, baseline.misses);
        expired = minus_baseline(expired, baseline.expired);
        evicted = minus_baseline(evicted, baseline.evicted);
        rejected = minus_baseline(rejected, baseline.rejected);
        net_input_bytes = minus_baseline(net_input_bytes, baseline.net_input_bytes);
        net_output_bytes = minus_baseline(net_output_bytes, baseline.net_output_bytes);
        auth_failures = minus_baseline(auth_failures, baseline.auth_failures);
        acl_denied_cmd = minus_baseline(acl_denied_cmd, baseline.acl_denied_cmd);
        acl_denied_key = minus_baseline(acl_denied_key, baseline.acl_denied_key);
        acl_denied_channel = minus_baseline(acl_denied_channel, baseline.acl_denied_channel);
        acl_denied_auth = minus_baseline(acl_denied_auth, baseline.acl_denied_auth);
        if (g_server && g_server->read_local_enabled()) {
            read_local.hits = minus_baseline(read_local.hits, baseline.read_local.hits);
            read_local.keyspace_hits =
                minus_baseline(read_local.keyspace_hits, baseline.read_local.keyspace_hits);
            read_local.keyspace_misses =
                minus_baseline(read_local.keyspace_misses, baseline.read_local.keyspace_misses);
            read_local.fallback_multi =
                minus_baseline(read_local.fallback_multi, baseline.read_local.fallback_multi);
            read_local.fallback_watch =
                minus_baseline(read_local.fallback_watch, baseline.read_local.fallback_watch);
            read_local.fallback_context =
                minus_baseline(read_local.fallback_context, baseline.read_local.fallback_context);
            read_local.fallback_context_owner_key =
                minus_baseline(read_local.fallback_context_owner_key,
                               baseline.read_local.fallback_context_owner_key);
            read_local.fallback_context_connection_state =
                minus_baseline(read_local.fallback_context_connection_state,
                               baseline.read_local.fallback_context_connection_state);
            read_local.fallback_context_route = minus_baseline(
                read_local.fallback_context_route, baseline.read_local.fallback_context_route);
            read_local.fallback_context_keymiss_notify =
                minus_baseline(read_local.fallback_context_keymiss_notify,
                               baseline.read_local.fallback_context_keymiss_notify);
            read_local.fallback_inflight_write = minus_baseline(
                read_local.fallback_inflight_write, baseline.read_local.fallback_inflight_write);
            read_local.fallback_arm_transient = minus_baseline(
                read_local.fallback_arm_transient, baseline.read_local.fallback_arm_transient);
            read_local.arm.arms = minus_baseline(read_local.arm.arms, baseline.read_local.arm.arms);
            read_local.arm.sidecars =
                minus_baseline(read_local.arm.sidecars, baseline.read_local.arm.sidecars);
            read_local.arm.write_ring_records = minus_baseline(
                read_local.arm.write_ring_records, baseline.read_local.arm.write_ring_records);
            read_local.fallback_atomic_pending = minus_baseline(
                read_local.fallback_atomic_pending, baseline.read_local.fallback_atomic_pending);
            read_local.fallback_missing =
                minus_baseline(read_local.fallback_missing, baseline.read_local.fallback_missing);
            read_local.fallback_typed =
                minus_baseline(read_local.fallback_typed, baseline.read_local.fallback_typed);
            read_local.fallback_expired =
                minus_baseline(read_local.fallback_expired, baseline.read_local.fallback_expired);
            read_local.fallback_seq_churn = minus_baseline(read_local.fallback_seq_churn,
                                                           baseline.read_local.fallback_seq_churn);
            read_local.fallback_generation = minus_baseline(
                read_local.fallback_generation, baseline.read_local.fallback_generation);
            read_local.defer_lane_full =
                minus_baseline(read_local.defer_lane_full, baseline.read_local.defer_lane_full);
            read_local.mget_local_hits =
                minus_baseline(read_local.mget_local_hits, baseline.read_local.mget_local_hits);
            read_local.mget_fallback_multi = minus_baseline(
                read_local.mget_fallback_multi, baseline.read_local.mget_fallback_multi);
            read_local.mget_fallback_watch = minus_baseline(
                read_local.mget_fallback_watch, baseline.read_local.mget_fallback_watch);
            read_local.mget_fallback_context = minus_baseline(
                read_local.mget_fallback_context, baseline.read_local.mget_fallback_context);
            read_local.mget_fallback_context_owner_key =
                minus_baseline(read_local.mget_fallback_context_owner_key,
                               baseline.read_local.mget_fallback_context_owner_key);
            read_local.mget_fallback_context_connection_state =
                minus_baseline(read_local.mget_fallback_context_connection_state,
                               baseline.read_local.mget_fallback_context_connection_state);
            read_local.mget_fallback_context_route =
                minus_baseline(read_local.mget_fallback_context_route,
                               baseline.read_local.mget_fallback_context_route);
            read_local.mget_fallback_context_keymiss_notify =
                minus_baseline(read_local.mget_fallback_context_keymiss_notify,
                               baseline.read_local.mget_fallback_context_keymiss_notify);
            read_local.mget_fallback_inflight_write =
                minus_baseline(read_local.mget_fallback_inflight_write,
                               baseline.read_local.mget_fallback_inflight_write);
            read_local.mget_fallback_arm_transient =
                minus_baseline(read_local.mget_fallback_arm_transient,
                               baseline.read_local.mget_fallback_arm_transient);
            read_local.mget_fallback_atomic_pending =
                minus_baseline(read_local.mget_fallback_atomic_pending,
                               baseline.read_local.mget_fallback_atomic_pending);
            read_local.mget_fallback_typed = minus_baseline(
                read_local.mget_fallback_typed, baseline.read_local.mget_fallback_typed);
            read_local.mget_fallback_expired = minus_baseline(
                read_local.mget_fallback_expired, baseline.read_local.mget_fallback_expired);
            read_local.mget_fallback_seq_churn = minus_baseline(
                read_local.mget_fallback_seq_churn, baseline.read_local.mget_fallback_seq_churn);
            read_local.mget_fallback_generation = minus_baseline(
                read_local.mget_fallback_generation, baseline.read_local.mget_fallback_generation);
        }
    }

    if (want_server) {
        const uint64_t uptime =
            g_started_monotonic_ns ? (now_ns() - g_started_monotonic_ns) / 1000000000ull : 0;
        // zc-min is live: cfg() is only the boot request. Read the same synchronized value as
        // CONFIG GET, after which a benchmark can verify a completed CONFIG SET of either arm.
        std::string zc_min;
        LoanControl loans;
        {
            ConfigLock lock;
            loans = loan_control;
            for (const ConfigValue& item : g_config)
                if (!std::strcmp(item.name, "zc-min")) {
                    zc_min = item.value;
                    break;
                }
        }
        // process_id and tcp_port are plain facts about this process, not telemetry that could be
        // stale -- and tooling depends on them. The NIC bench harness identifies the server it just
        // booted by reading process_id out of INFO, so its absence made every NIC cell fail with an
        // opaque "boot/cell FAIL" long before any measurement was taken.
        // read_local is the effective boot state. Actual loop entry and successful completions
        // are separate observations: a configured but unreachable lane must be visible in INFO.
        appendf(body,
                "# Server\r\nredis_version:%s\r\ntomokv_version:%s\r\nredis_mode:standalone\r\n"
                "thread_mode:%s\r\nshards:%u\r\nreorder:%d\r\nread_local:%u\r\natomic:%u\r\n"
                "arch_bits:%zu\r\nmultiplexing_api:%s\r\nprocess_id:%lld\r\n"
                "run_id:%s\r\ntcp_port:%u\r\nuptime_in_seconds:%llu\r\nuptime_in_days:%llu\r\n"
                "executable:%s\r\nconfig_file:%s\r\n",
                kRedisCompatVersion, kTomoVersion, g_server ? g_server->thread_mode_name() : "1s",
                g_server ? g_server->nshards() : 0u,
                g_server ? static_cast<int32_t>(g_server->cfg().reorder) : 0,
                g_server && g_server->read_local_enabled() ? 1u : 0u,
                g_server && g_server->atomic_enabled() ? 1u : 0u, sizeof(void*) * 8,
                g_ring_epoll_mode ? "epoll" : "io_uring", static_cast<long long>(::getpid()),
                info_run_id(), static_cast<unsigned>(g_server ? g_server->cfg().port : 0),
                static_cast<unsigned long long>(uptime),
                static_cast<unsigned long long>(uptime / 86400), info_executable(),
                info_config_file());
#if TOMO_STRICT_BUILD
        body += "tomokv_engine:strict\r\n";
        if (g_server) append_strict_iop_info(body, *g_server);
#endif
        if (g_server && g_server->cfg().strict_order) append_strict_order_info(body, *g_server);
        appendf(body,
                "uring_boot_fallback:%u\r\nuring_boot_errno:%d\r\n"
                "uring_boot_reduced_rings:%u\r\n",
                g_ring_boot_fallback ? 1u : 0u, g_ring_boot_errno, g_ring_boot_reduced_rings);
        appendf(body, "config_rewrite_normalized_values:%llu\r\n",
                static_cast<unsigned long long>(config_rewrite_normalized_values()));
        appendf(body, "lazy_mapping_advice_refused:%u\r\n",
                lazy_mapping_advice_refused.load(std::memory_order_relaxed));
        utsname system{};
        if (::uname(&system) == 0)
            appendf(body, "os:%s %s %s\r\n", system.sysname, system.release, system.machine);
        timeval wall{};
        if (::gettimeofday(&wall, nullptr) == 0)
            appendf(body, "server_time_usec:%llu\r\n",
                    static_cast<unsigned long long>(wall.tv_sec) * 1000000ull + wall.tv_usec);
        {
            ConfigLock lock;
            appendf(body, "redis_ignored_config_options:%llu\r\n",
                    static_cast<unsigned long long>(g_redis_ignored_options));
        }
        const uint32_t config_id = g_server ? g_server->cfg().process_config_id : 0;
        appendf(body, "bind_ipv6_addresses_skipped:%llu\r\n",
                static_cast<unsigned long long>(
                    config_id ? process_config_values.at(config_id - 1).skipped_ipv6_binds : 0));
        info_stats_build_fields(body);
#include "info_counters.inc"
        appendf(body, "hz:%u\r\nconfigured_hz:%u\r\n",
                g_server ? g_server->client_hz() : ClientHz::kDefault,
                g_server ? g_server->configured_hz() : ClientHz::kDefault);
        appendf(body,
                "key_lb:%u\r\nclient_lb:%u\r\n"
                "net_io:%s\r\nhash:%s\r\nzc_min:%s\r\n"
                "pin_threads:%u\r\n",
                g_server && g_server->key_lb_signals_enabled() ? 1u : 0u,
                g_server && g_server->client_lb_signals_enabled() ? 1u : 0u,
                g_ring_epoll_mode ? "epoll" : "uring",
                g_hash_kind == HashKind::SipHash12 ? "siphash" : "mix64", zc_min.c_str(),
                g_server && g_server->cfg().pin_threads ? 1u : 0u);
        if (g_server) {
            // Boot homes stay immutable through LB. Current owners come from dispatch's
            // authoritative acquire loads, so INFO never echoes a requested but unused map.
            // Append each entry separately: a full 256-shard map exceeds appendf's scratch buffer.
            body += "shard_home:";
            for (uint32_t sid = 0; sid < g_server->nshards(); sid++)
                appendf(body, "%s%u:%u", sid ? "," : "", sid,
                        g_server->placement().shard_home(sid));
            body += "\r\nshard_owners:";
            for (uint32_t sid = 0; sid < g_server->nshards(); sid++)
                appendf(body, "%s%u:%u", sid ? "," : "", sid,
                        g_server->worker_of_shard(static_cast<int32_t>(sid)));
            body += "\r\nthread_cpus:";
            for (uint32_t tid = 0; tid < g_server->nthreads(); tid++)
                appendf(body, "%s%u:%d", tid ? "," : "", tid,
                        g_server->placement().thread(tid).cpu);
            body += "\r\n";
        }
        // Guard the CALL, including all argument evaluation. The cold non-inlined helper owns
        // its scratch buffers so the disabled INFO path keeps its old output without those arrays.
        if (g_server && g_server->read_local_enabled())
            append_read_local_thread_info(body, *g_server);
        if (g_server && g_server->cfg().reorder)
            append_mode_schedule_info(body, g_server->mode_schedule_stats(), g_server->nthreads());
        if (g_server && g_server->cfg().reorder)
            append_reorder_info(body, g_server->mode_schedule_stats(), g_server->nthreads(),
                                g_server->held_owners(), g_server->time_share());
        if (g_server)
            appendf(body, "fused_threads:%u\r\nclient_threads:%u\r\nowner_threads:%u\r\n",
                    g_server->nthreads(), g_server->client_serving_thread_count(),
                    g_server->shard_owner_count());
    }
    if (info_section(op, "CLIENTS")) {
        uint64_t blocking_keys = 0, blocking_on_nokey = 0;
        if (g_server) blocking_key_counts(*g_server, blocking_keys, blocking_on_nokey);
        appendf(body,
                "# Clients\r\nconnected_clients:%llu\r\nblocked_clients:%llu\r\n"
                "tracking_clients:%llu\r\nmonitor_clients:%llu\r\n"
                "total_blocking_keys:%llu\r\ntotal_blocking_keys_on_nokey:%llu\r\n",
                static_cast<unsigned long long>(
                    clientcompat_post() ? g_connected_clients.load(std::memory_order_relaxed)
                                        : (g_server ? g_server->live_clients() : 0)),
                static_cast<unsigned long long>(g_server ? g_server->blocked_clients() : 0),
                static_cast<unsigned long long>(g_server ? g_server->climon_tracking_clients() : 0),
                static_cast<unsigned long long>(g_server ? g_server->climon_monitors() : 0),
                static_cast<unsigned long long>(blocking_keys),
                static_cast<unsigned long long>(blocking_on_nokey));
        appendf(body, "maxclients:%u\r\n", g_server ? g_server->maxclients() : 0u);
    }
    if (want_memory) {
        // The dataset excludes slot overhead, retained metadata and view storage.
        const auto obj_bytes = pressure.objects;
        const uint64_t used_memory =
            accounted_memory_bytes(obj_bytes, pressure.keys, pressure.extra());
        const uint64_t used_memory_peak = info_stats_observe_memory(used_memory);
        size_t allocated = 0, resident = 0;
#if defined(TOMO_JEMALLOC)
        uint64_t epoch = 1;
        size_t epoch_size = sizeof(epoch);
        mallctl("epoch", &epoch, &epoch_size, &epoch, sizeof(epoch));
        size_t sz = sizeof(allocated);
        mallctl("stats.allocated", &allocated, &sz, nullptr, 0);
        sz = sizeof(resident);
        mallctl("stats.resident", &resident, &sz, nullptr, 0);
#endif
        // Armed writes recycle their retired blocks through a per-owner cache. Those bytes are
        // allocated but hold no key, so they are reported here and deliberately left out of
        // used_memory / used_memory_dataset / the maxmemory budget: every figure above keeps the
        // same basis it had before the cache existed.
        uint64_t block_cache = 0;
        if (g_server)
            for (uint32_t t = 0; t < g_server->nthreads(); t++)
                block_cache += g_server->thread(t).read_local_block_cache_bytes();
        appendf(
            body,
            "# Memory\r\nused_memory:%llu\r\nused_memory_dataset:%llu\r\n"
            "used_memory_rss:%llu\r\nused_memory_peak:%llu\r\n"
            "mem_allocator:%s\r\nallocator_allocated:%llu\r\nallocator_resident:%llu\r\n"
            "mem_block_cache:%llu\r\nmem_client_replies:%llu\r\nmem_client_replies_limit:%llu\r\n",
            static_cast<unsigned long long>(used_memory),
            static_cast<unsigned long long>(obj_bytes), static_cast<unsigned long long>(resident),
            static_cast<unsigned long long>(used_memory_peak), alloc_backend(),
            static_cast<unsigned long long>(allocated), static_cast<unsigned long long>(resident),
            static_cast<unsigned long long>(block_cache),
            static_cast<unsigned long long>(
                output_limit::storage.used.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                output_limit::storage.capacity.load(std::memory_order_relaxed)));
        appendf(body, "mem_clients_normal:%llu\r\n",
                static_cast<unsigned long long>(g_server ? g_server->client_budget.bytes() : 0));
        uint64_t mesh_reserved = 0, mesh_touched = 0;
        if (g_server)
            for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                mesh_reserved += g_server->thread(t).mesh_reserved_bytes();
                mesh_touched += g_server->thread(t).mesh_touched_bytes();
            }
        appendf(body, "mesh_reserved_bytes:%llu\r\nmesh_touched_bytes:%llu\r\n",
                static_cast<unsigned long long>(mesh_reserved),
                static_cast<unsigned long long>(mesh_touched));
        appendf(
            body,
            "used_memory_human:%s\r\nused_memory_peak_human:%s\r\nused_memory_overhead:%llu\r\n",
            info_memory_human(used_memory).c_str(), info_memory_human(used_memory_peak).c_str(),
            static_cast<unsigned long long>(used_memory - obj_bytes));
        info_stats_script_memory(body);
        appendf(body, "used_memory_pubsub:%llu\r\n",
                static_cast<unsigned long long>(g_server ? g_server->pubsub_name_bytes() : 0));
        const auto percent = [](uint64_t part, uint64_t whole) {
            return whole ? 100.0 * double(part) / double(whole) : 0.0;
        };
        appendf(body,
                "used_memory_rss_human:%s\r\nused_memory_peak_perc:%.2f%%\r\n"
                "used_memory_dataset_perc:%.2f%%\r\nmem_fragmentation_bytes:%lld\r\n",
                info_memory_human(resident).c_str(), percent(used_memory, used_memory_peak),
                percent(obj_bytes, used_memory),
                static_cast<long long>(resident) - static_cast<long long>(allocated));
#if TOMO_SINGLE_DATABASE
        // Keep each compiler variant's ordinary inlining decisions: the db0
        // renderer remains here; the multi-DB renderer is in info_stats.cc.
        const ScriptStats scripting = script_stats();
        const FunctionStats functions = function_stats();
        appendf(body,
                "number_of_cached_scripts:%llu\r\nnumber_of_functions:%llu\r\n"
                "number_of_libraries:%llu\r\n",
                static_cast<unsigned long long>(scripting.cached_scripts),
                static_cast<unsigned long long>(functions.functions),
                static_cast<unsigned long long>(functions.libraries));
#endif
        info_stats_memory_fields(body, allocated, resident,
                                 g_server ? g_server->physical_memory() : 0);
        if (g_server) info_stats_budget_fields(body, *g_server);
    }
    if (info_section(op, "PERSISTENCE")) {
        body += "# Persistence\r\n";
        appendf(
            body, "rdb_last_bgsave_time_sec:%lld\r\n",
            static_cast<long long>(g_server ? g_server->snapshot().last_bgsave_duration_sec.load(
                                                  std::memory_order_relaxed)
                                            : -1));
        appendf(
            body, "shutdown_unlimited_saves:%llu\r\n",
            static_cast<unsigned long long>(
                g_server ? g_server->shutdown_unlimited_saves.load(std::memory_order_relaxed) : 0));
        uint64_t preimages = 0;
        if (g_server)
            for (uint32_t i = 0; i < g_server->nshards(); i++)
                preimages += g_server->shard(static_cast<int32_t>(i)).store().snapshot_preimages();
        appendf(
            body,
            "loading:%u\r\nrdb_changes_since_last_save:%llu\r\n"
            "rdb_bgsave_in_progress:%u\r\nrdb_last_save_time:%lld\r\n"
            "rdb_last_bgsave_status:%s\r\nrdb_saves:%llu\r\n"
            "rdb_scheduled_saves:%llu\r\n"
            "rdb_save_cron_checks:%llu\r\n"
            "snapshot_preimages:%llu\r\n"
            "snapshot_cuts_armed:%llu\r\nsnapshot_cuts_waited:%llu\r\n"
            "snapshot_groups_drained:%llu\r\n"
            "snapshot_cut_ticket:%llu\r\n"
            "aof_switch_waits:%llu\r\n"
            "aof_enabled:%u\r\naof_rewrite_in_progress:%u\r\n"
            "aof_rewrite_scheduled:%u\r\naof_last_bgrewrite_status:%s\r\n"
            "aof_rewrites:%llu\r\naof_rewrites_consecutive_failures:%u\r\n"
            "aof_last_write_status:%s\r\naof_current_size:%llu\r\n"
            "aof_base_size:%llu\r\naof_pending_rewrite:%u\r\n"
            "aof_records_written:%llu\r\n"
            "aof_replayed_records:%llu\r\naof_groups_committed:%llu\r\n"
            "aof_groups_skipped_on_replay:%llu\r\naof_fsyncs:%llu\r\n"
            "aof_send_gate_waits:%llu\r\naof_control_frames_deferred:%llu\r\n"
            "aof_rewrite_base_size:%llu\r\n"
            "aof_rewrite_requests:%llu\r\n"
            "aof_auto_rewrite_triggers:%llu\r\naof_history_unlinks:%llu\r\n"
            "aof_rewrite_failures:%llu\r\n"
            "aof_auto_rewrite_backoff_skips:%llu\r\n"
            "aof_holds_memory:%llu\r\naof_holds_late:%llu\r\n",
            g_server && g_server->loading() ? 1u : 0u,
            static_cast<unsigned long long>(g_server ? g_server->save_changes_since_last_save()
                                                     : 0),
            g_server && g_server->snapshot().in_progress() && !g_server->aof().rewrite_in_progress()
                ? 1u
                : 0u,
            static_cast<long long>(g_server ? g_server->snapshot().last_save_time() : 0),
            snapshot_last_bgsave_ok() ? "ok" : "err",
            static_cast<unsigned long long>(snapshot_completed_saves()),
            static_cast<unsigned long long>(g_server ? g_server->scheduled_save_triggers() : 0),
            static_cast<unsigned long long>(g_server ? g_server->save_cron_checks() : 0),
            static_cast<unsigned long long>(preimages),
            static_cast<unsigned long long>(g_server ? g_server->snapshot().cuts_armed() : 0),
            static_cast<unsigned long long>(g_server ? g_server->snapshot().cuts_waited() : 0),
            static_cast<unsigned long long>(g_server ? g_server->snapshot().drained_groups() : 0),
            static_cast<unsigned long long>(g_server ? g_server->snapshot().cut_ticket() : 0),
            static_cast<unsigned long long>(ConfigCut::waited.load(std::memory_order_relaxed)),
            g_server && g_server->aof().configured() ? 1u : 0u,
            g_server && g_server->aof().rewrite_in_progress() ? 1u : 0u,
            g_server && g_server->aof().rewrite_scheduled() ? 1u : 0u,
            g_server && g_server->aof().last_rewrite_ok() ? "ok" : "err",
            static_cast<unsigned long long>(g_server ? g_server->aof().rewrite_completions() : 0),
            g_server ? g_server->aof().consecutive_rewrite_failures() : 0,
            g_server && g_server->aof().failed() ? "err" : "ok",
            static_cast<unsigned long long>(g_server ? g_server->aof().current_size() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().base_size() : 0),
            g_server && g_server->aof().rewrite_scheduled() ? 1u : 0u,
            static_cast<unsigned long long>(g_server ? g_server->aof().records_written() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().replayed_records() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().groups_committed() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().groups_skipped() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().fsyncs() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().send_gate_waits() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().control_defers() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().rewrite_base_size() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().rewrite_requests() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().auto_rewrite_triggers() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().history_unlinks() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().rewrite_failures() : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().auto_rewrite_backoff_skips()
                                                     : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().holds(false) : 0),
            static_cast<unsigned long long>(g_server ? g_server->aof().holds(true) : 0));
    }
    if (want_stats) {
        const ScriptStats scripting = script_stats();
        const FunctionStats functions = function_stats();
        const AtomicTripwireCounts tripwire = atomic_tripwire_counts();
        const auto sampled_rates = info_stats_rates();
        uint64_t word_incr = 0, word_ttl = 0, word_unaligned = 0;
        if (g_server) {
            for (uint32_t i = 0; i < g_server->nshards(); ++i) {
                const auto& store = g_server->shard(static_cast<int32_t>(i)).store();
                word_incr += store.word_publish_incr();
                word_ttl += store.word_publish_ttl();
                word_unaligned += store.word_publish_unaligned();
            }
        }
        appendf(body,
                "# Stats\r\nword_publish_incr:%llu\r\nword_publish_ttl:%llu\r\n"
                "word_publish_unaligned:%llu\r\n",
                static_cast<unsigned long long>(word_incr),
                static_cast<unsigned long long>(word_ttl),
                static_cast<unsigned long long>(word_unaligned));
        appendf(body, "evicted_clients:%llu\r\n",
                static_cast<unsigned long long>(
                    g_server ? minus_baseline(g_server->client_budget.evicted(),
                                              baseline.evicted_clients)
                             : 0));
        if (g_server) {
            uint64_t drain_hits = 0, drain_max = 0, drain_batches = 0, drain_capped = 0;
            {
                for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                    const auto& stats = g_server->fused_drain_budget(t);
                    drain_hits += stats.hits.load(std::memory_order_relaxed);
                    drain_max = std::max(drain_max, stats.max_us.load(std::memory_order_relaxed));
                    drain_batches += stats.batches.load(std::memory_order_relaxed);
                    drain_capped += stats.capped_batches.load(std::memory_order_relaxed);
                }
            }
            appendf(body,
                    "fused_drain_budget_hits:%llu\r\nfused_drain_max_us:%llu\r\n"
                    "fused_drain_batches:%llu\r\nfused_drain_capped_batches:%llu\r\n",
                    static_cast<unsigned long long>(drain_hits),
                    static_cast<unsigned long long>(drain_max),
                    static_cast<unsigned long long>(drain_batches),
                    static_cast<unsigned long long>(drain_capped));
            uint64_t walks = 0, spread = 0;
            for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                auto& stats = g_server->scan_spread_stats(t);
                walks += stats.walks.load(std::memory_order_relaxed);
                spread += stats.spread.load(std::memory_order_relaxed);
            }
            appendf(body, "scan_walks_started:%llu\r\nscan_spread_walks_started:%llu\r\n",
                    (unsigned long long)walks, (unsigned long long)spread);
        }
        if (g_server) {
            uint64_t slices = 0, timed = 0, drained = 0, max_ns = 0;
            uint64_t rule_slices = 0;
            for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                auto& stats = g_server->long_yield_service_stats(t);
                rule_slices += stats.rule_slices[kLongYieldRule].load(std::memory_order_relaxed);
                slices += stats.slices.load(std::memory_order_relaxed);
                timed += stats.timed.load(std::memory_order_relaxed);
                drained += stats.drained.load(std::memory_order_relaxed);
                max_ns = std::max(max_ns, stats.max_ns.load(std::memory_order_relaxed));
            }
            appendf(body, "long_yield_rule_%u_slices:%llu\r\n", kLongYieldRule,
                    static_cast<unsigned long long>(rule_slices));
            appendf(body,
                    "long_yield_quantum_slices:%llu\r\nlong_yield_quanta_timed:%llu\r\n"
                    "long_yield_quanta_drained:%llu\r\nlong_yield_quantum_max_ns:%llu\r\n",
                    (unsigned long long)slices, (unsigned long long)timed,
                    (unsigned long long)drained, (unsigned long long)max_ns);
        }
        if (g_server) {
            uint64_t commands = 0, slices = 0, resumptions = 0, bounded = 0;
            for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                auto& stats = g_server->long_yield_scan_stats(t);
                bounded += stats.bounded.load(std::memory_order_relaxed);
                commands += stats.commands.load(std::memory_order_relaxed);
                slices += stats.slices.load(std::memory_order_relaxed);
                resumptions += stats.resumptions.load(std::memory_order_relaxed);
            }
            appendf(body,
                    "long_yield_scan_commands:%llu\r\nlong_yield_scan_slices:%llu\r\n"
                    "long_yield_scan_resumptions:%llu\r\nlong_yield_scan_bounded:%llu\r\n",
                    (unsigned long long)commands, (unsigned long long)slices,
                    (unsigned long long)resumptions, (unsigned long long)bounded);
        }
        if (g_server) {
            uint64_t commands = 0, slices = 0, resumptions = 0, pins = 0;
            for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                auto& stats = g_server->long_yield_stats(t);
                commands += stats.commands.load(std::memory_order_relaxed);
                slices += stats.slices.load(std::memory_order_relaxed);
                resumptions += stats.resumptions.load(std::memory_order_relaxed);
                pins += stats.pins.load(std::memory_order_relaxed);
            }
            appendf(body,
                    "long_yield_commands:%llu\r\nlong_yield_slices:%llu\r\n"
                    "long_yield_resumptions:%llu\r\nlong_yield_pins:%llu\r\n",
                    (unsigned long long)commands, (unsigned long long)slices,
                    (unsigned long long)resumptions, (unsigned long long)pins);
        }
        static constexpr const char* cache_names[] = {
            "rlalloc_alloc_object", "rlalloc_alloc_external",    "rlalloc_cache_takes",
            "rlalloc_cache_puts",   "rlalloc_put_bound_rejects", "rlalloc_allocator_frees",
            "rlwrite_block_hints",  "rlwrite_string_reclaims",   "rlwrite_key_hints"};
        for (unsigned c = 0; c < KvBlockCache::Count; ++c) {
            uint64_t total = 0;
            if (g_server)
                for (uint32_t t = 0; t < g_server->nthreads(); ++t)
                    total += g_server->thread(t).read_local_block_cache_counter(
                        static_cast<KvBlockCache::Counter>(c));
            appendf(body, "%s:%llu\r\n", cache_names[c], static_cast<unsigned long long>(total));
        }
#ifdef TOMO_TORNREG_OFF
        appendf(body, "tornreg_control:off\r\n");
#endif
        appendf(
            body,
            "total_connections_received:%llu\r\nrejected_connections:%llu\r\n"
            "total_commands_processed:%llu\r\nkeyspace_hits:%llu\r\nkeyspace_misses:%llu\r\n"
            "expired_keys:%llu\r\nactive_expire_reap_lag_ms_max:%llu\r\n"
            "evicted_keys:%llu\r\ninstantaneous_ops_per_sec:%llu\r\n"
            "instantaneous_input_kbps:%.2f\r\ninstantaneous_output_kbps:%.2f\r\n"
            "expired_subkeys:%llu\r\nexpired_hash_fields:%llu\r\nhash_field_expires:%llu\r\n"
            "external_inplace_overwrites:%llu\r\nkeyspace_rehashes:%llu\r\n"
            "total_net_input_bytes:%llu\r\ntotal_net_output_bytes:%llu\r\n"
            "sends_submitted:%llu\r\nshort_writes:%llu\r\nbytes_sent:%llu\r\n"
            "peer_aborts:%llu\r\nsend_errors:%llu\r\n"
            "zc_sends:%llu\r\nzc_releases:%llu\r\n"
            "auth_failures:%llu\r\n"
            "acl_access_denied_auth:%llu\r\nacl_access_denied_cmd:%llu\r\n"
            "acl_access_denied_key:%llu\r\nacl_access_denied_channel:%llu\r\n"
            "acl_pubsub_clients_killed:%llu\r\nacl_perm_retired:%llu\r\n"
            "atomic_groups:%llu\r\natomic_inflight:%llu\r\n"
            "atomic_predecessor_reads:%llu\r\natomic_chain_max:%llu\r\n"
            "atomic_cancel_walks_skipped:%llu\r\natomic_cancel_walks_taken:%llu\r\n"
            "atomic_deferred_examined:%llu\r\natomic_deferred_examined_max:%llu\r\n"
            "atomic_deferred_waiting_hwm:%llu\r\n"
            "atomic_cleanup_fast:%llu\r\natomic_cleanup_slow:%llu\r\n"
            "atomic_promotions:%llu\r\natomic_window_stalls:%llu\r\n"
            "io_capacity_waits:%llu\r\n"
            "atomic_cut_window_refusals:%llu\r\n"
            "atomic_records_freed:%llu\r\natomic_entries:%llu\r\n"
            "atomic_gauge_underflows:%llu\r\n"
            "atomic_pending_entries:%llu\r\natomic_localfast:%llu\r\n"
            "atomic_scan_order_holds:%llu\r\natomic_exec_order_holds:%llu\r\n"
            "atomic_exec_order_late:%llu\r\n"
            "watch_reservation_waits:%llu\r\n"
            "watch_reservation_coexist:%llu\r\n"
            "watch_reservation_precommit_aborts:%llu\r\n"
            "atomic_commit_windows:%llu\r\natomic_commit_holds:%llu\r\n"
            "atomic_read_cuts_held:%llu\r\natomic_fanout_cuts:%llu\r\n"
            "atomic_exec_read_cuts:%llu\r\n"
            "atomic_tripwire_plain_path_changes:%llu\r\n"
            "atomic_tripwire_chain_smaller_tickets:%llu\r\n"
            "atomic_tripwire_samekey_masked_out:%llu\r\n"
            "atomic_tripwire_samekey_visible_lost:%llu\r\n"
            "atomic_tripwire_samekey_undecided:%llu\r\n"
            "atomic_tripwire_samekey_undecided_le_cut:%llu\r\n"
            "atomic_tripwire_samekey_undecided_gt_cut:%llu\r\n"
            "atomic_tripwire_excluded_reader_zero:%llu\r\n"
            "atomic_tripwire_excluded_conn_mismatch:%llu\r\n"
            "atomic_tripwire_collapse_undelete:%llu\r\n"
            "atomic_tripwire_collapse_write_other:%llu\r\n"
            "exec_onewave_invocations:%llu\r\n"
            "exec_onewave_blind_restarts:%llu\r\nexec_onewave_wounds:%llu\r\n"
            "script_onewave_place_invocations:%llu\r\n"
            "script_onewave_wait_polls:%llu\r\nscript_onewave_blind_restarts:%llu\r\n"
            "script_onewave_wounds:%llu\r\n"
            "script_stage_owner_tasks:%llu\r\nscript_run_attempts:%llu\r\n"
            "script_validate_owner_tasks:%llu\r\nscript_apply_owner_tasks:%llu\r\n"
            "script_crossshard_activations:%llu\r\nscript_group_commits:%llu\r\n"
            "script_group_occ_retries:%llu\r\nscript_group_occ_giveups:%llu\r\n"
            "script_staged_bytes_total:%llu\r\nscript_crossshard_window_refusals:%llu\r\n"
            "script_crossshard_window_waits:%llu\r\n"
            "script_claim_first_starts:%llu\r\nscript_claim_first_commits:%llu\r\n"
            "script_readonly_hint_uses:%llu\r\n"
            "script_wave_claim_arenas:%llu\r\n"
            "script_escalations:%llu\r\nscript_escalated_commits:%llu\r\n"
            "script_group_aborts_oom:%llu\r\n"
            "script_keys_armed:%llu\r\nscript_keys_released:%llu\r\n"
            "script_intents_live:%llu\r\nscript_write_tickets_forced:%llu\r\n"
            "sort_deref_lookups:%llu\r\n"
            "sort_scatter_general:%llu\r\n"
            "pubsub_channels:%llu\r\npubsub_subscriptions:%llu\r\n"
            "pubsubshard_channels:%llu\r\npubsubshard_subscriptions:%llu\r\n"
            "pubsub_patterns:%llu\r\npubsub_home_entries:%llu\r\n"
            "pubsub_inflight:%llu\r\npubsub_pending_commands:%llu\r\n"
            "pubsub_blobs:%llu\r\npubsub_deliveries:%llu\r\n"
            "pubsub_delivery_batches:%llu\r\npubsub_forwarded_stale:%llu\r\n"
            "client_query_buffer_limit_disconnections:%llu\r\n"
            "client_output_buffer_limit_disconnections:%llu\r\n"
            "client_reply_memory_disconnections:%llu\r\naccounting_errors:%llu\r\n"
            "client_close_fence_waits:%llu\r\nclient_close_fence_wait_max_us:%llu\r\n"
            "notify_events_fired:%llu\r\nnotify_events_dropped:%llu\r\n"
            "client_scatter_requests:%llu\r\nclient_scatter_io_responses:%llu\r\n"
            "plain_connections_received:%llu\r\ntls_connections_received:%llu\r\n"
            "tls_current_connections:%llu\r\ntls_handshakes_started:%llu\r\n"
            "tls_handshakes_completed:%llu\r\ntls_handshakes_failed:%llu\r\n"
            "tls_want_read:%llu\r\ntls_want_write:%llu\r\n"
            "tls_ciphertext_input_bytes:%llu\r\ntls_plaintext_input_bytes:%llu\r\n"
            "tls_input_drains:%llu\r\n"
            "tls_ciphertext_output_bytes:%llu\r\ntls_plaintext_output_bytes:%llu\r\n"
            "tls_zc_suppressed:%llu\r\n"
            "tls_ktls_active:%llu\r\ntls_ktls_fallback:%llu\r\n"
            "tls_ktls_rx_declined_13:%llu\r\ntls_ktls_tx_rekeys:%llu\r\n"
            "blocking_waiters:%llu\r\n"
            "script_flush_generation:%llu\r\nscript_interpreter_builds:%llu\r\n"
            "script_chunk_cache_hits:%llu\r\nscript_chunk_cache_misses:%llu\r\n"
            "script_source_cache_hits:%llu\r\nscript_source_cache_misses:%llu\r\n"
            "script_extended_calls:%llu\r\nscript_frozen_time_calls:%llu\r\n"
            "script_unlimited_admissions:%llu\r\nscript_readonly_rejections:%llu\r\n"
            "script_effect_writes:%llu\r\nscript_failed_after_effects:%llu\r\nscript_busy_passes:%llu\r\nscript_busy_replies:%llu\r\nscript_kills:%llu\r\nscript_kill_refused_written:%llu\r\nscript_shutdown_unwinds:%llu\r\n"
            "function_generation:%llu\r\nfunction_calls:%llu\r\n"
            "function_thread_rebuilds:%llu\r\nfunction_readonly_rejections:%llu\r\n"
            "monitor_feed_lines:%llu\r\nmonitor_forwarded_stale:%llu\r\n"
            "client_pause_holds:%llu\r\n"
            "client_no_touch_ops:%llu\r\n"
            "tracking_total_keys:%llu\r\ntracking_total_items:%llu\r\n"
            "tracking_total_prefixes:%llu\r\ntracking_invalidations:%llu\r\n"
            "tracking_forwarded_stale:%llu\r\n"
            "slowlog_batches_timed:%llu\r\nslowlog_escalations:%llu\r\n"
            "slowlog_entries_recorded:%llu\r\nlatency_events_recorded:%llu\r\n"
            "net_io_epoll_events:%llu\r\nnet_io_epoll_recvs:%llu\r\n"
            "oob_frames_segmented:%llu\r\noob_frames_deferred:%llu\r\n"
            "barrier_owner_overlaps:%llu\r\nbarrier_releases_held:%llu\r\n",
            static_cast<unsigned long long>(connections), static_cast<unsigned long long>(rejected),
            static_cast<unsigned long long>(total_ops), static_cast<unsigned long long>(hits),
            static_cast<unsigned long long>(misses), static_cast<unsigned long long>(expired),
            static_cast<unsigned long long>(active_expire_reap_lag_ms_max),
            static_cast<unsigned long long>(evicted),
            static_cast<unsigned long long>(sampled_rates[0]),
            double(float(sampled_rates[1]) / 1024), double(float(sampled_rates[2]) / 1024),
            static_cast<unsigned long long>(expired_subkeys),
            static_cast<unsigned long long>(expired_hash_fields),
            static_cast<unsigned long long>(hash_field_expires),
            static_cast<unsigned long long>(external_inplace),
            static_cast<unsigned long long>(keyspace_rehashes),
            static_cast<unsigned long long>(net_input_bytes),
            static_cast<unsigned long long>(net_output_bytes),
            static_cast<unsigned long long>(sends_submitted),
            static_cast<unsigned long long>(short_writes),
            static_cast<unsigned long long>(bytes_sent),
            static_cast<unsigned long long>(peer_aborts),
            static_cast<unsigned long long>(send_errors), static_cast<unsigned long long>(zc_sends),
            static_cast<unsigned long long>(zc_releases),
            static_cast<unsigned long long>(auth_failures),
            static_cast<unsigned long long>(acl_denied_auth),
            static_cast<unsigned long long>(acl_denied_cmd),
            static_cast<unsigned long long>(acl_denied_key),
            static_cast<unsigned long long>(acl_denied_channel),
            static_cast<unsigned long long>(g_server ? g_server->acl_pubsub_clients_killed() : 0),
            static_cast<unsigned long long>(g_server ? g_server->acl_perm_retired_count() : 0),
            static_cast<unsigned long long>(g_server ? g_server->atomic_groups() : 0),
            static_cast<unsigned long long>(g_server ? g_server->atomic_inflight() : 0),
            static_cast<unsigned long long>(atomic_predecessor_reads),
            static_cast<unsigned long long>(atomic_chain_max),
            static_cast<unsigned long long>(atomic_cancel_walks_skipped),
            static_cast<unsigned long long>(atomic_cancel_walks_taken),
            static_cast<unsigned long long>(atomic_deferred_examined),
            static_cast<unsigned long long>(atomic_deferred_examined_max),
            static_cast<unsigned long long>(atomic_deferred_waiting_hwm),
            static_cast<unsigned long long>(atomic_cleanup_fast),
            static_cast<unsigned long long>(atomic_cleanup_slow),
            static_cast<unsigned long long>(atomic_promotions),
            static_cast<unsigned long long>(g_server ? g_server->atomic_window_stalls() : 0),
            static_cast<unsigned long long>(g_server ? g_server->io_capacity_waits() : 0),
            static_cast<unsigned long long>(g_server ? g_server->atomic_cut_window_refusals() : 0),
            static_cast<unsigned long long>(atomic_records_freed),
            static_cast<unsigned long long>(atomic_entries),
            static_cast<unsigned long long>(atomic_gauge_underflows),
            static_cast<unsigned long long>(atomic_pending_entries),
            static_cast<unsigned long long>(atomic_localfast),
            static_cast<unsigned long long>(atomic_scan_holds),
            static_cast<unsigned long long>(atomic_exec_order_holds),
            static_cast<unsigned long long>(multi_exec_order_late()),
            static_cast<unsigned long long>(watch_reservation_waits),
            static_cast<unsigned long long>(watch_reservation_coexist),
            static_cast<unsigned long long>(watch_reservation_precommit_aborts),
            static_cast<unsigned long long>(g_server ? g_server->atomic_commit_windows() : 0),
            static_cast<unsigned long long>(g_server ? g_server->atomic_commit_holds() : 0),
            static_cast<unsigned long long>(g_server ? g_server->atomic_read_cuts_held() : 0),
            static_cast<unsigned long long>(g_server ? g_server->atomic_fanout_cuts() : 0),
            static_cast<unsigned long long>(g_server ? g_server->atomic_exec_read_cuts() : 0),
            static_cast<unsigned long long>(tripwire.plain_path_changes),
            static_cast<unsigned long long>(tripwire.chain_smaller_tickets),
            static_cast<unsigned long long>(tripwire.samekey_masked_out),
            static_cast<unsigned long long>(tripwire.samekey_visible_lost),
            static_cast<unsigned long long>(tripwire.samekey_undecided),
            static_cast<unsigned long long>(tripwire.samekey_undecided_le_cut),
            static_cast<unsigned long long>(tripwire.samekey_undecided_gt_cut),
            static_cast<unsigned long long>(tripwire.excluded_reader_zero),
            static_cast<unsigned long long>(tripwire.excluded_conn_mismatch),
            static_cast<unsigned long long>(tripwire.collapse_undelete),
            static_cast<unsigned long long>(tripwire.collapse_write_other),
            static_cast<unsigned long long>(
                g_server ? g_server->exec_onewave_stat(Server::ExecOnewaveCounter::Invocations)
                         : 0),
            static_cast<unsigned long long>(
                g_server ? g_server->exec_onewave_stat(Server::ExecOnewaveCounter::BlindRestarts)
                         : 0),
            static_cast<unsigned long long>(
                g_server ? g_server->exec_onewave_stat(Server::ExecOnewaveCounter::Wounds) : 0),
            static_cast<unsigned long long>(
                g_server ? g_server->script_onewave_stat(Server::ScriptOnewaveCounter::Place) : 0),
            static_cast<unsigned long long>(
                g_server ? g_server->script_onewave_stat(Server::ScriptOnewaveCounter::WaitPolls)
                         : 0),
            static_cast<unsigned long long>(
                g_server
                    ? g_server->script_onewave_stat(Server::ScriptOnewaveCounter::BlindRestarts)
                    : 0),
            static_cast<unsigned long long>(
                g_server ? g_server->script_onewave_stat(Server::ScriptOnewaveCounter::Wounds) : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_stage_owner_tasks() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_run_attempts() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_validate_owner_tasks() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_apply_owner_tasks() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_crossshard_activations()
                                                     : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_group_commits() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_group_occ_retries() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_group_occ_giveups() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_staged_bytes_total() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_crossshard_window_refusals()
                                                     : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_crossshard_window_waits()
                                                     : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_claim_first_stat(0) : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_claim_first_stat(1) : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_claim_first_stat(2) : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_wave_stat(true) : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_escalations() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_escalated_commits() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_group_aborts_oom() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_keys_armed() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_keys_released() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_intents_live() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_write_tickets_forced() : 0),
            static_cast<unsigned long long>(g_server ? g_server->sort_deref_lookups() : 0),
            static_cast<unsigned long long>(g_server ? g_server->sort_scatter_general() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_active_channels() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_subscriptions() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_shard_channels() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_shard_subscriptions() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_pattern_subscriptions()
                                                     : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_home_entries() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_inflight() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_pending() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_blobs() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_deliveries() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_delivery_batches() : 0),
            static_cast<unsigned long long>(g_server ? g_server->pubsub_forwarded_stale() : 0),
            static_cast<unsigned long long>(
                query_limit_disconnections.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                g_server ? g_server->client_output_buffer_limit_disconnections() : 0),
            static_cast<unsigned long long>(
                output_limit::storage.closes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(
                tomokv_accounting::errors.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(g_server ? g_server->close_fence_waits() : 0),
            static_cast<unsigned long long>(g_server ? g_server->close_fence_wait_max_us() : 0),
            static_cast<unsigned long long>(g_server ? g_server->notify_events_fired() : 0),
            static_cast<unsigned long long>(g_server ? g_server->notify_events_dropped() : 0),
            static_cast<unsigned long long>(g_server ? g_server->client_scatter_requests() : 0),
            static_cast<unsigned long long>(g_server ? g_server->client_scatter_io_responses() : 0),
            static_cast<unsigned long long>(plain_accepts),
            static_cast<unsigned long long>(tls_accepts),
            static_cast<unsigned long long>(tls_accepts - tls_connections_freed),
            static_cast<unsigned long long>(tls_handshakes_started),
            static_cast<unsigned long long>(tls_handshakes_completed),
            static_cast<unsigned long long>(tls_handshakes_failed),
            static_cast<unsigned long long>(tls_want_read),
            static_cast<unsigned long long>(tls_want_write),
            static_cast<unsigned long long>(tls_ciphertext_input),
            static_cast<unsigned long long>(tls_plaintext_input),
            static_cast<unsigned long long>(tls_input_drains),
            static_cast<unsigned long long>(tls_ciphertext_output),
            static_cast<unsigned long long>(tls_plaintext_output),
            static_cast<unsigned long long>(tls_zc_suppressed),
            static_cast<unsigned long long>(tls_ktls_active),
            static_cast<unsigned long long>(tls_ktls_fallback),
            static_cast<unsigned long long>(tls_ktls_rx_declined_13()),
            static_cast<unsigned long long>(tls_ktls_tx_rekeys()),
            static_cast<unsigned long long>(blocking_waiters),
            static_cast<unsigned long long>(scripting.flush_generation),
            static_cast<unsigned long long>(scripting.state_rebuilds),
            static_cast<unsigned long long>(scripting.compile_hits),
            static_cast<unsigned long long>(scripting.compile_misses),
            static_cast<unsigned long long>(scripting.source_cache_hits),
            static_cast<unsigned long long>(scripting.source_cache_misses),
            static_cast<unsigned long long>(scripting.nested_calls),
            static_cast<unsigned long long>(scripting.frozen_time_calls),
            static_cast<unsigned long long>(scripting.unlimited_admissions),
            static_cast<unsigned long long>(scripting.ro_rejections),
            static_cast<unsigned long long>(scripting.effect_writes),
            static_cast<unsigned long long>(scripting.failed_after_effects),
            static_cast<unsigned long long>(g_server ? g_server->script_busy_passes() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_busy_replies() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_kills() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_kill_refused_written() : 0),
            static_cast<unsigned long long>(g_server ? g_server->script_shutdown_unwinds() : 0),
            static_cast<unsigned long long>(functions.generation),
            static_cast<unsigned long long>(functions.calls),
            static_cast<unsigned long long>(functions.thread_rebuilds),
            static_cast<unsigned long long>(functions.ro_rejections),
            static_cast<unsigned long long>(g_server ? g_server->climon_monitor_lines() : 0),
            static_cast<unsigned long long>(g_server ? g_server->monitor_forwarded_stale() : 0),
            static_cast<unsigned long long>(g_server ? g_server->climon_pause_holds() : 0),
            static_cast<unsigned long long>(g_server ? g_server->climon_no_touch_ops() : 0),
            static_cast<unsigned long long>(g_server ? g_server->climon_tracking_keys() : 0),
            static_cast<unsigned long long>(g_server ? g_server->climon_tracking_items() : 0),
            static_cast<unsigned long long>(g_server ? g_server->climon_tracking_prefixes() : 0),
            static_cast<unsigned long long>(g_server ? g_server->climon_invalidations() : 0),
            static_cast<unsigned long long>(g_server ? g_server->tracking_forwarded_stale() : 0),
            // Mechanism counters: a slowlog test that cannot see these move proves nothing.
            static_cast<unsigned long long>(slowlog_batches_timed()),
            static_cast<unsigned long long>(slowlog_escalations()),
            static_cast<unsigned long long>(slowlog_entries_recorded()),
            static_cast<unsigned long long>(latency_events_recorded()),
            static_cast<unsigned long long>(epoll_events),
            static_cast<unsigned long long>(epoll_recvs),
            // Out-of-band frame channel: a push battery that cannot see these move never
            // reached the non-quiesced / mid-drain geometry it is there to cover.
            static_cast<unsigned long long>(g_server ? g_server->oob_frames_segmented() : 0),
            static_cast<unsigned long long>(g_server ? g_server->oob_frames_deferred() : 0),
            // barrier_owner_overlaps must read 0 on any production run: blocking dispatch
            // requires an empty ROB and bars younger parsing, excluding a second owner.
            // barrier_releases_held is the fired-mechanism proof for DEBUG BARRIER-HOLD --
            // a barrier-ownership test that leaves it at 0 never reached its geometry and
            // must fail, not pass.
            static_cast<unsigned long long>(g_server ? g_server->barrier_owner_overlaps() : 0),
            static_cast<unsigned long long>(g_server ? g_server->barrier_releases_held() : 0));
        {
            // Multishot receive counters (net/recv_multishot.h). Every field reads zero unless an
            // IO thread registered its provided-buffer ring (io_uring engine, boot probe passed);
            // a run claiming the multishot path with net_io_recv_multishot_completions at 0
            // never used it.
            RecvMultishotSnapshot total;
            uint32_t threads = 0;
            const uint32_t n = g_server ? g_server->nthreads() : 0;
            for (uint32_t t = 0; t < n; ++t) {
                const RecvMultishotSnapshot s = recv_multishot_snapshot(t);
                threads += s.enabled ? 1u : 0u;
                total.arms += s.arms;
                total.rearms += s.rearms;
                total.completions += s.completions;
                total.bytes += s.bytes;
                total.ends += s.ends;
                total.enobufs += s.enobufs;
                total.holds += s.holds;
                total.held += s.held;
                total.held_hwm = std::max(total.held_hwm, s.held_hwm);
                total.cancels += s.cancels;
            }
            appendf(
                body,
                "net_io_recv_multishot_threads:%u\r\nnet_io_recv_multishot_arms:%llu\r\n"
                "net_io_recv_multishot_rearms:%llu\r\nnet_io_recv_multishot_completions:%llu\r\n"
                "net_io_recv_multishot_bytes:%llu\r\nnet_io_recv_multishot_ends:%llu\r\n"
                "net_io_recv_multishot_enobufs:%llu\r\nnet_io_recv_multishot_holds:%llu\r\n"
                "net_io_recv_multishot_held:%llu\r\nnet_io_recv_multishot_held_hwm:%llu\r\n"
                "net_io_recv_multishot_cancels:%llu\r\n",
                threads, static_cast<unsigned long long>(total.arms),
                static_cast<unsigned long long>(total.rearms),
                static_cast<unsigned long long>(total.completions),
                static_cast<unsigned long long>(total.bytes),
                static_cast<unsigned long long>(total.ends),
                static_cast<unsigned long long>(total.enobufs),
                static_cast<unsigned long long>(total.holds),
                static_cast<unsigned long long>(total.held),
                static_cast<unsigned long long>(total.held_hwm),
                static_cast<unsigned long long>(total.cancels));
            for (uint32_t t = 0; t < n; ++t) {
                const RecvMultishotSnapshot s = recv_multishot_snapshot(t);
                if (!s.enabled) continue;
                appendf(body,
                        "recv_multishot_thread_%u:arms=%llu,rearms=%llu,completions=%llu,"
                        "bytes=%llu,ends=%llu,enobufs=%llu,holds=%llu,held=%llu,held_hwm=%llu,"
                        "cancels=%llu\r\n",
                        t, static_cast<unsigned long long>(s.arms),
                        static_cast<unsigned long long>(s.rearms),
                        static_cast<unsigned long long>(s.completions),
                        static_cast<unsigned long long>(s.bytes),
                        static_cast<unsigned long long>(s.ends),
                        static_cast<unsigned long long>(s.enobufs),
                        static_cast<unsigned long long>(s.holds),
                        static_cast<unsigned long long>(s.held),
                        static_cast<unsigned long long>(s.held_hwm),
                        static_cast<unsigned long long>(s.cancels));
            }
        }
        if (g_server)
            for (uint32_t t = 0; t < g_server->nthreads(); ++t) {
                appendf(body, "%s%s", recv_ring_report(t).c_str(), pass_requests_report(t).c_str());
                const auto& idle = g_server->idle_stats(t);
                const auto& sig = g_server->thread(t).sig();
                appendf(body,
                        "idle_thread_%u:parks=%llu,wakes_sent=%llu,wakes_recv=%llu,"
                        "empty_passes=%llu,awake_passes=%llu,wake_ns=%llu\r\n",
                        t,
                        static_cast<unsigned long long>(idle.parks.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(sig.wakes_sent),
                        static_cast<unsigned long long>(sig.wakes_recv),
                        static_cast<unsigned long long>(
                            idle.empty_passes.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(
                            idle.spin_passes.load(std::memory_order_relaxed)),
                        static_cast<unsigned long long>(
                            idle.wake_ns.load(std::memory_order_relaxed)));
                // How much multi-key work this worker has open, and what it may (atomic_admission.h).
                const auto& io = g_server->thread(t);
                const auto& window = io.atomic_admission_state();
                const auto& patience = io.window_patience();
                appendf(
                    body,
                    "multikey_window_thread_%u:limit_keys=%u,open_groups=%u,open_reads=%u,stalls=%llu,hung=%llu,"
                    "took_us=%llu\r\n",
                    t, g_server->window_climb().limit.load(std::memory_order_relaxed),
                    window.active.load(std::memory_order_relaxed),
                    window.reads.load(std::memory_order_relaxed),
                    static_cast<unsigned long long>(
                        window.window_stalls.load(std::memory_order_relaxed)),
                    static_cast<unsigned long long>(io.window_hung()),
                    static_cast<unsigned long long>(
                        patience.took_ns.load(std::memory_order_relaxed) / 1000));
            }
        if (g_server) {
            const auto& climb = g_server->window_climb();
            appendf(
                body,
                "multikey_window:batches=%.2f,limit_keys=%u,raised=%llu,lowered=%llu,trying=%u,search_us=%llu\r\n",
                climb.batches_now.load(std::memory_order_relaxed),
                climb.limit.load(std::memory_order_relaxed),
                static_cast<unsigned long long>(climb.raised.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(climb.lowered.load(std::memory_order_relaxed)),
                climb.due_ns.load(std::memory_order_relaxed) != climb.never,
                static_cast<unsigned long long>(climb.search_ns.load(std::memory_order_relaxed) / 1000));
        }
        for (unsigned i = 0; i < 1; ++i) {
            static constexpr const char* names[] = {"s1a_xread_cuts"};
            body += std::string(names[i]) + ":" +
                    std::to_string(g_server ? g_server->s1a_count(i) : 0) + "\r\n";
        }
        body +=
            "evicted_scripts:" +
            std::to_string(minus_baseline(scripting.evicted_scripts, baseline.evicted_scripts)) +
            "\r\n";
        const auto& f = atomic_flush_counters;
        body += "atomic_flush_units:" + std::to_string(f.units.load()) + "\r\n";
        body += "atomic_flush_range_reads:" + std::to_string(f.range_reads.load()) + "\r\n";
        body += "atomic_flush_post_versions:" + std::to_string(f.post_versions.load()) + "\r\n";
        body +=
            "atomic_flush_script_conflicts:" + std::to_string(f.script_conflicts.load()) + "\r\n";
        body += "atomic_flush_collapses:" + std::to_string(f.collapses.load()) + "\r\n";
        body += "atomic_flush_slow_collapses:" + std::to_string(f.slow_collapses.load()) + "\r\n";
        body += "atomic_flush_slow_work:" + std::to_string(f.slow_work.load()) + "\r\n";
        for (unsigned i = 0; i < 11; ++i) {
            const char* names[] = {
                "ex_weave_object_prefetches", "ex_weave_value_prefetches", "ex_weave_batches",
                "ex_weave_tag_misses",        "ex_weave_write_prefetches", "ex_weave_fragments",
                "ex_weave_fragment_keys",     "ex_weave_batch_tasks",      "ex_weave_keys",
                "ex_weave_unit_tasks",        "ex_weave_unit_keys"};
            appendf(body, "%s:%llu\r\n", names[i],
                    static_cast<unsigned long long>(g_server ? g_server->ex_weave_total(i) : 0));
        }
        appendf(body, "script_waiters_peak:%llu\r\n",
                static_cast<unsigned long long>(g_server ? g_server->script_waiters_peak() : 0));
        appendf(body, "script_stage_watch_tasks:%llu\r\n",
                static_cast<unsigned long long>(
                    g_server ? g_server->debug_script_stage_watch_tasks() : 0));
        static constexpr const char* txn_fields[] = {"atomic_txn_attempts",
                                                     "atomic_txn_retries",
                                                     "atomic_txn_dooms",
                                                     "atomic_txn_wounds",
                                                     "atomic_txn_waits",
                                                     "atomic_txn_intents",
                                                     "atomic_txn_intents_live",
                                                     "atomic_group_dooms",
                                                     "atomic_group_retries",
                                                     "atomic_group_barriers",
                                                     "atomic_txn_executed",
                                                     "atomic_txn_place_waits",
                                                     "atomic_txn_writer_waits",
                                                     "atomic_txn_writer_marks",
                                                     "atomic_txn_blind_restarts",
                                                     "atomic_txn_readonly",
                                                     "atomic_txn_order_violations",
                                                     "atomic_group_wounds",
                                                     "atomic_txn_fast_polls",
                                                     "atomic_txn_poll_skips",
                                                     "atomic_txn_fifo_waits",
                                                     "atomic_txn_fifo_passes",
                                                     "atomic_txn_writer_promotions",
                                                     "atomic_txn_setup_arena_reuses",
                                                     "atomic_txn_setup_state_reuses",
                                                     "atomic_txn_setup_key_probes",
                                                     "atomic_deferred_tasks",
                                                     "atomic_deferred_polls",
                                                     "exec_wave_bells",
                                                     "exec_wave_bell_skips",
                                                     "exec_wave_blind_sets",
                                                     "exec_wave_slots",
                                                     "retained_exec_bytes",
                                                     "retained_reply_bytes",
                                                     "exec_retention_releases",
                                                     "reply_retention_releases",
                                                     "tls_shutdown_drains",
                                                     "tls_forced_closes",
                                                     "tls_empty_drain_guards",
                                                     "atomic_group_claimed_writes",
                                                     "exec_in_place",
                                                     "exec_in_place_refused"};
        static_assert(std::size(txn_fields) == static_cast<unsigned>(TxnCounter::Count));
        for (unsigned i = 0; i < std::size(txn_fields); ++i)
            appendf(body, "%s:%llu\r\n", txn_fields[i],
                    static_cast<unsigned long long>(
                        g_server ? g_server->txn_counter(static_cast<TxnCounter>(i)) : 0));
        appendf(body, "boundary_stale_stage_refusals:%llu\r\n",
                static_cast<unsigned long long>(g_server ? g_server->boundary_stale_stage_refusals()
                                                         : 0));
        appendf(body,
                "foreign_read_unsafe_refs:%llu\r\n"
                "foreign_read_occupied_cells:%llu\r\n"
                "foreign_read_wildcard_cells:%llu\r\n"
                "foreign_read_saturated_cells:%llu\r\n"
                "foreign_read_poisoned_shards:%llu\r\n",
                static_cast<unsigned long long>(foreign_read_unsafe_refs),
                static_cast<unsigned long long>(foreign_read_occupied_cells),
                static_cast<unsigned long long>(foreign_read_wildcard_cells),
                static_cast<unsigned long long>(foreign_read_saturated_cells),
                static_cast<unsigned long long>(foreign_read_poisoned_shards));
        if (g_server && g_server->read_local_enabled())
            append_read_local_extra_info(body, *g_server);
        appendf(body,
                "read_local_hits:%llu\r\n"
                "read_local_keyspace_hits:%llu\r\n"
                "read_local_keyspace_misses:%llu\r\n"
                "read_local_fallbacks:%llu\r\n"
                "read_local_fallback_multi:%llu\r\n"
                "read_local_fallback_watch:%llu\r\n"
                "read_local_fallback_context:%llu\r\n"
                "read_local_fallback_context_owner_key:%llu\r\n"
                "read_local_fallback_context_connection_state:%llu\r\n"
                "read_local_fallback_context_route:%llu\r\n"
                "read_local_fallback_context_keymiss_notify:%llu\r\n"
                "read_local_fallback_inflight_write:%llu\r\n"
                "read_local_fallback_arm_transient:%llu\r\n"
                "read_local_arms:%llu\r\n"
                "read_local_write_ring_sidecars:%llu\r\n"
                "read_local_write_ring_records:%llu\r\n"
                "read_local_fallback_atomic_pending:%llu\r\n"
                "read_local_fallback_missing:%llu\r\n"
                "read_local_fallback_typed:%llu\r\n"
                "read_local_fallback_expired:%llu\r\n"
                "read_local_fallback_seq_churn:%llu\r\n"
                "read_local_fallback_generation:%llu\r\n"
                "read_local_defer_lane_full:%llu\r\n",
                static_cast<unsigned long long>(read_local.hits),
                static_cast<unsigned long long>(read_local.keyspace_hits),
                static_cast<unsigned long long>(read_local.keyspace_misses),
                static_cast<unsigned long long>(read_local.fallbacks()),
                static_cast<unsigned long long>(read_local.fallback_multi),
                static_cast<unsigned long long>(read_local.fallback_watch),
                static_cast<unsigned long long>(read_local.fallback_context),
                static_cast<unsigned long long>(read_local.fallback_context_owner_key),
                static_cast<unsigned long long>(read_local.fallback_context_connection_state),
                static_cast<unsigned long long>(read_local.fallback_context_route),
                static_cast<unsigned long long>(read_local.fallback_context_keymiss_notify),
                static_cast<unsigned long long>(read_local.fallback_inflight_write),
                static_cast<unsigned long long>(read_local.fallback_arm_transient),
                static_cast<unsigned long long>(read_local.arm.arms),
                static_cast<unsigned long long>(read_local.arm.sidecars),
                static_cast<unsigned long long>(read_local.arm.write_ring_records),
                static_cast<unsigned long long>(read_local.fallback_atomic_pending),
                static_cast<unsigned long long>(read_local.fallback_missing),
                static_cast<unsigned long long>(read_local.fallback_typed),
                static_cast<unsigned long long>(read_local.fallback_expired),
                static_cast<unsigned long long>(read_local.fallback_seq_churn),
                static_cast<unsigned long long>(read_local.fallback_generation),
                static_cast<unsigned long long>(read_local.defer_lane_full));
        appendf(body,
                "read_local_mget_local_hits:%llu\r\n"
                "read_local_mget_fallbacks:%llu\r\n"
                "read_local_mget_fallback_multi:%llu\r\n"
                "read_local_mget_fallback_watch:%llu\r\n"
                "read_local_mget_fallback_context:%llu\r\n"
                "read_local_mget_fallback_context_owner_key:%llu\r\n"
                "read_local_mget_fallback_context_connection_state:%llu\r\n"
                "read_local_mget_fallback_context_route:%llu\r\n"
                "read_local_mget_fallback_context_keymiss_notify:%llu\r\n"
                "read_local_mget_fallback_inflight_write:%llu\r\n"
                "read_local_mget_fallback_arm_transient:%llu\r\n"
                "read_local_mget_fallback_atomic_pending:%llu\r\n"
                "read_local_mget_fallback_typed:%llu\r\n"
                "read_local_mget_fallback_expired:%llu\r\n"
                "read_local_mget_fallback_seq_churn:%llu\r\n"
                "read_local_mget_fallback_generation:%llu\r\n",
                static_cast<unsigned long long>(read_local.mget_local_hits),
                static_cast<unsigned long long>(read_local.mget_fallbacks()),
                static_cast<unsigned long long>(read_local.mget_fallback_multi),
                static_cast<unsigned long long>(read_local.mget_fallback_watch),
                static_cast<unsigned long long>(read_local.mget_fallback_context),
                static_cast<unsigned long long>(read_local.mget_fallback_context_owner_key),
                static_cast<unsigned long long>(read_local.mget_fallback_context_connection_state),
                static_cast<unsigned long long>(read_local.mget_fallback_context_route),
                static_cast<unsigned long long>(read_local.mget_fallback_context_keymiss_notify),
                static_cast<unsigned long long>(read_local.mget_fallback_inflight_write),
                static_cast<unsigned long long>(read_local.mget_fallback_arm_transient),
                static_cast<unsigned long long>(read_local.mget_fallback_atomic_pending),
                static_cast<unsigned long long>(read_local.mget_fallback_typed),
                static_cast<unsigned long long>(read_local.mget_fallback_expired),
                static_cast<unsigned long long>(read_local.mget_fallback_seq_churn),
                static_cast<unsigned long long>(read_local.mget_fallback_generation));
    }
    if (g_server && want_stats) g_server->wb_byte_stats(body);
    error_stats_info(body, want_stats, want_errors);
    if (info_section(op, "CPU")) info_stats_cpu_fields(body);
    if (info_section(op, "REPLICATION"))
        appendf(body, "# Replication\r\nrole:master\r\nmaster_replid:%s\r\n", info_run_id());
    if (want_commands) {
        body += "# Commandstats\r\n";
        for (uint32_t index = 0; index < command_registry_size(); index++) {
            const uint32_t id = command_registry_at(index)->id;
            uint64_t calls = 0, rejected_calls = 0, failed_calls = 0;
            for (uint32_t t = 0; g_server && t < g_server->nthreads(); t++) {
                calls += g_server->thread(t).command_calls(id);
                rejected_calls += g_server->thread(t).command_rejected_calls(id);
                failed_calls += g_server->thread(t).command_failed_calls(id);
            }
            if (id < baseline.command_calls.size())
                calls = minus_baseline(calls, baseline.command_calls[id]);
            if (id < baseline.rejected_calls.size())
                rejected_calls = minus_baseline(rejected_calls, baseline.rejected_calls[id]);
            if (id < baseline.failed_calls.size())
                failed_calls = minus_baseline(failed_calls, baseline.failed_calls[id]);
            if (!calls && !rejected_calls && !failed_calls) continue;
            const std::string name = lower_name(command_registry_at(index)->name);
            // Omit unmeasured timing and unimplemented failed_calls; never invent counters.
            appendf(body, "cmdstat_%s:calls=%llu,rejected_calls=%llu\r\n", name.c_str(),
                    static_cast<unsigned long long>(calls),
                    static_cast<unsigned long long>(rejected_calls));
        }
    }
    if (info_section(op, "LATENCYSTATS", false)) {
        const bool enabled = g_server && g_server->latency_tracking();
        std::vector<double> percentiles;
        if (enabled) {
            ConfigLock lock;
            percentiles = g_latency_percentiles_explicit ? g_latency_percentiles
                                                         : std::vector<double>{50, 99, 99.9};
        }
        latency_tracking_info(body, percentiles, enabled);
    }
    if (info_section(op, "CLUSTER")) body += "# Cluster\r\ncluster_enabled:0\r\n";
    if (want_keyspace) {
        body += "# Keyspace\r\n";
        if (g_server) {
            const auto now = g_database_stats ? 0 : CommandClock::now();
            DatabaseMap::Read map(g_server->databases());
            for (uint32_t db = 0; db < g_server->cfg().databases; ++db) {
                const auto physical = map[db];
                DatabaseStats row{};
                if (g_database_stats) {
                    // Owner censuses already used the operation's pinned clock.
                    row = (*g_database_stats)[physical];
                } else {
                    for (uint32_t i = 0; i < g_server->nshards(); ++i) {
                        const auto part = g_server->shard(i).store().published_keyspace(physical);
                        row.keys += part.keys;
                        row.expires += part.expires;
                        row.ttl += part.deadlines;
                    }
                    row.ttl -= static_cast<__int128>(now) * row.expires;
                }
                if (!row.keys) continue;
                appendf(body, "db%u:keys=%llu,expires=%llu,avg_ttl=%llu,subexpiry=%llu\r\n", db,
                        static_cast<unsigned long long>(row.keys),
                        static_cast<unsigned long long>(row.expires),
                        static_cast<unsigned long long>(row.average_ttl()),
                        static_cast<unsigned long long>(row.subexpiry));
            }
        }
    }
    if (g_server && info_section(op, "NAPI")) {
        body += "# NAPI\r\n";
        napi_selector_info(body);
        for (uint32_t tid = 0; tid < g_server->nthreads(); ++tid)
            napi_info(body, tid, g_server->serves_clients(tid));
    }
#if TOMO_HELD_INFO
    if (g_server && info_section(op, "HELD"))
        r7::append_held_info(body, g_server->held_owners(), g_server->nthreads(), r7::held_fields,
                             g_server->reorder_learning());
#endif
    if (g_server && info_section(op, "WRITEBACK")) g_server->wb_policy_info(body);
    if (g_server && info_section(op, "LB", false)) lbsignals_info_section(*g_server, body);
    reply_verbatim(op.sink(), Slice(body.data(), body.size()), "txt", op.resp3());
}

void cmd_dbsize(Shard&, Op& op) {
    if (auth_arity_reply(op, *op.spec, false)) return;
    if (op.argc() == 2 && !eq_icase(op.arg(1), "NOW")) {
        reply_err(op.sink(), "ERR unknown DBSIZE option");
        return;
    }
    uint64_t keys = 0;
    if (g_server)
        for (uint32_t i = 0; i < g_server->nshards(); i++) {
            const auto& shard = g_server->shard(static_cast<int32_t>(i));
            if constexpr (kSingleDatabase)
                keys += shard.published_size();
            else
                keys +=
                    static_cast<uint32_t>(shard.store().published_database_counts(op.physical_db));
        }
    reply_int(op.sink(), static_cast<long long>(keys));
}

// publish_size after clear: publications otherwise happen only at executor batch boundaries, so an
// idle shard would advertise its pre-flush count forever (DBSIZE stuck at stale totals).
void cmd_flush(Shard& sh, Op& op) {
    const bool flushdb = op.cmd_name().eq_icase("flushdb");
    const bool changed = sh.store().flush_removes(flushdb ? op.physical_db : -1);
    if (op.argc() == 2 && op.arg(1).eq_icase("async") && !sh.store().flush_busy()) {
        sh.store().detach_flush(flushdb ? op.physical_db : -1, false);
    } else if (!kSingleDatabase && flushdb) {
        multidb_flush(sh, op.physical_db);
    } else if (sh.store().snapshot_active()) {
        // The scatter snapshot gate has serialized every frozen pre-image before this handler is
        // reached.  Keep the frozen table allocation/cursor alive for the capture walker: clear()
        // frees both tables, which was the pre-existing FLUSH-under-capture bug.  Logical erases
        // retain the table geometry and leave ordinary tombstones for traversal to cross safely.
        sh.store().clear_during_snapshot();
    } else {
        sh.store().clear();
    }
    if (changed && (sh.notify_mask() & NOTIFY_SAVE)) sh.note_save_change();
    sh.publish_size();
}

const char* object_type(const KvObj* obj) {
    switch (static_cast<Type>(obj->type)) {
        case Type::String:
            return "string";
        case Type::Hash:
            return "hash";
        case Type::List:
            return "list";
        case Type::Set:
            return "set";
        case Type::Zset:
            return "zset";
        case Type::Stream:
            return "stream";
    }
    return "none";
}

// SCAN hides elapsed keys and deletes them when retirement credit is available.
// COUNT is what it is in Redis: about that many keys EXAMINED per call, before MATCH and TYPE pick
// among them. The visitor counts the keys of its database and ends the walk at the first home
// boundary past COUNT (`full`, see FlatStore::scan), however many homes that takes: the tables of
// the shards start with room for a thousand keys and keep their capacity through a flush, so
// counting homes instead made a client ask thousands of times for a handful of keys.
// STRICTFIX8: while the store has MVCC records (`versions`), a slot's key is reported only as the
// command's read context resolves it, and TYPE tests that version (FlatStore::atomic_scan_visible);
// scan_side_keys adds the visible keys that have no slot. Without records the walk is unchanged.
struct ScanCommandVisitor {
    static constexpr bool kExpiresVisited = true;
    const Op& op;
    uint32_t type_arg;
    const Slice& match;
    std::vector<Slice>& keys;
    FlatStore* versions = nullptr;
    uint64_t& examined;
    uint64_t wanted;
    // No MATCH and MATCH * list every name, the empty one too: the matcher is not asked.
    const bool all = command_glob_all(match);
    bool full() const { return examined >= wanted; }
    void operator()(KvObj* obj) const {
        if (obj->key_namespace() != op.physical_db) return;
        ++examined;
        const KvObj* visible = obj;
        if (__builtin_expect(versions != nullptr, false) &&
            !(visible = versions->atomic_scan_visible(obj)))
            return;
        if (type_arg && !eq_icase(op.arg(type_arg), object_type(visible))) return;
        if (all || command_glob_match(match, obj->key())) keys.push_back(obj->key());
    }
};

// STRICTFIX8: the record-only keys of the step that walked [from, to): see
// FlatStore::atomic_scan_side_keys. Cold: only while the store has records.
[[gnu::noinline]] void scan_side_keys(FlatStore& store, const Op& op, uint64_t from, uint64_t to,
                                      uint32_t type_arg, const Slice& match,
                                      std::vector<Slice>& keys) {
    const bool all = command_glob_all(match);
    store.atomic_scan_side_keys(from, to, [&](Slice key) {
        if (key.ns != op.physical_db) return;
        if (type_arg) {
            const KvObj* visible =
                store.atomic_resolve(FlatStore::hash_key(key), key, store.atomic_read_epoch());
            if (!visible || !eq_icase(op.arg(type_arg), object_type(visible))) return;
        }
        if (all || command_glob_match(match, key)) keys.push_back(key);
    });
}

}  // namespace

bool long_yield_scan_step(Shard& sh, Op& op, ScanYieldState& state) {
    const uint32_t count = state.remaining;
    auto walk = ScanCursor::decode(state.cursor);
    std::vector<Slice> keys;
    keys.reserve(std::min<uint32_t>(std::min(count, state.limit), 1024));
    const Slice match(state.match.data(), state.match.size());
    FlatStore* versions = sh.store().atomic_has_records() ? &sh.store() : nullptr;
    // One slice: `limit` homes and ten times as many slots, the pair of bounds that the learned
    // size of a slice is measured under. Nothing bounds the homes of the whole call: the slices
    // do, in time, and the end of the shard's table does.
    uint64_t slice[2]{};
    const uint64_t inner = sh.store().scan_database(
        op.physical_db, walk.position, state.limit,
        ScanCommandVisitor{op, state.type_arg, match, keys, versions, state.examined, count}, true,
        slice);
    state.progress[0] += slice[0];
    state.progress[1] += slice[1];
    if (__builtin_expect(versions != nullptr, false))
        scan_side_keys(sh.store(), op, walk.position, inner, state.type_arg, match, keys);
    // Copy before another owner task can replace, expire or delete these objects.
    for (Slice key : keys) state.keys.emplace_back(key.p, key.n);
    state.cursor = walk.next(inner, g_server->nshards());
    // Bound retained output by the initial shard population plus one ordinary
    // sub-step. Churn may otherwise repeatedly introduce/duplicate names over a
    // huge COUNT. End only at a complete, client-valid sub-step cursor. Without
    // mutations this limit cannot fire: a shard traversal emits each live key once.
    const bool bounded = state.keys.size() > state.key_limit;
    if (bounded)
        g_server->long_yield_scan_stats(g_server->worker_of_shard(sh.id()))
            .bounded.fetch_add(1, std::memory_order_relaxed);
    return !inner || state.examined >= count || bounded;
}
void long_yield_scan_reply(Op& op, const ScanYieldState& state) {
    char cursor[24];
    const uint32_t length = u64_to_dec(cursor, state.cursor);
    auto sink = op.sink();
    reply_array_header(sink, 2);
    reply_bulk(sink, Slice(cursor, length));
    reply_array_header(sink, state.keys.size());
    for (const auto& key : state.keys) reply_bulk(sink, Slice(key.data(), key.size()));
}

namespace {

void cmd_scan(Shard& sh, Op& op) {
    uint64_t outer = 0;
    if (!command_parse_scan_cursor(op.arg(1), outer)) {
        reply_err(op.sink(), "ERR invalid cursor");
        return;
    }
    // Routing records the chosen start in the existing Op hash word.
    if (!outer) outer = op.hash;
    auto walk = ScanCursor::decode(outer);
    const uint32_t shard_id = walk.shard;
    uint64_t inner = walk.position;
    if (!g_server || shard_id >= g_server->nshards() ||
        shard_id != static_cast<uint32_t>(sh.id()) || !walk.valid(g_server->nshards())) {
        reply_err(op.sink(), "ERR invalid cursor");
        return;
    }
    Slice match("*", 1);
    uint32_t type_arg = 0;
    uint32_t count = 10;
    for (uint32_t i = 2; i < op.argc();) {
        if (eq_icase(op.arg(i), "MATCH") && i + 1 < op.argc()) {
            match = op.arg(i + 1);
            i += 2;
        } else if (eq_icase(op.arg(i), "COUNT") && i + 1 < op.argc()) {
            // Two different errors, as Redis and as HSCAN/SSCAN/ZSCAN here already spell them:
            // an unparseable COUNT is an integer error, a parseable one below 1 is a syntax
            // error. SCAN was the one member of the family answering "syntax error" to both.
            // Verified against the 7.4 oracle: COUNT -1 and COUNT 0 are BOTH syntax errors (so the
            // parse must be signed), and COUNT 4294967296 is ACCEPTED, so a large value clamps
            // rather than being rejected. The sibling lane's unsigned parse got both of those
            // backwards; this side is the one that matches.
            int64_t parsed = 0;
            if (!parse_i64_canonical(op.arg(i + 1), parsed)) {
                reply_err(op.sink(), "ERR value is not an integer or out of range");
                return;
            }
            if (parsed < 1) {
                reply_syntax(op.sink());
                return;
            }
            // A COUNT past the slot-work hint's range is clamped, not rejected: it is a hint, and
            // one call is bounded by the table anyway.
            count = parsed > static_cast<int64_t>(UINT32_MAX) ? UINT32_MAX
                                                              : static_cast<uint32_t>(parsed);
            i += 2;
        } else if (eq_icase(op.arg(i), "TYPE") && i + 1 < op.argc()) {
            type_arg = i + 1;
            i += 2;
        } else if (eq_icase(op.arg(i), "NOVALUES")) {
            reply_err(op.sink(), "ERR NOVALUES option can only be used in HSCAN");
            return;
        } else {
            reply_syntax(op.sink());
            return;
        }
    }

    // Nothing of this database is in this shard, neither in its table nor as a record of a write
    // in flight: its part of the walk is over, whatever capacity the table has.
    if (!sh.store().owner_database_keys(op.physical_db) && !sh.store().atomic_has_records()) {
        char cursor[24];
        const uint32_t cursor_len = u64_to_dec(cursor, walk.next(0, g_server->nshards()));
        auto sink = op.sink();
        reply_array_header(sink, 2);
        reply_bulk(sink, Slice(cursor, cursor_len));
        reply_array_header(sink, 0);
        return;
    }

    if (__builtin_expect(long_yield_hook.scan_op == &op && (long_yield_hook.scan_limit == 1 ||
                                                            count > long_yield_hook.scan_limit),
                         false)) {
        ScanYieldState state;
        state.cursor = outer;
        state.remaining = count;
        state.limit = long_yield_hook.scan_limit;
        state.key_limit = sh.store().size();
        state.match.assign(match.p, match.n);
        state.type_arg = type_arg;
        long_yield_hook.scan_start(long_yield_hook.context, sh, op, std::move(state));
        return;
    }

    std::vector<Slice> keys;
    keys.reserve(std::min<uint32_t>(count, 1024));
    FlatStore* versions = sh.store().atomic_has_records() ? &sh.store() : nullptr;
    const uint64_t from = inner;
    // This call is one uninterrupted step (a child of EXEC, or the strict engine, whose scans do
    // not pause). Its work needs a bound of its own, and it is Redis's: ten homes for every key
    // asked for, then the page goes out as it is.
    uint64_t examined = 0;
    const uint32_t homes = count > UINT32_MAX / 10 ? UINT32_MAX : count * 10;
#if TOMO_STRICT_BUILD
    // The strict engine runs SCAN as a unit of a strict read, and an owner never holds such a unit: it cannot go
    // on in slices as in the default engine, where the branch above takes it. With a COUNT of the whole
    // keyspace it walked its shard in one step (CMDDATA2.8). Keep the strict keyspace bound
    // (slice_target.h, Pace) in addition to the limit on homes.
    slices::Pace pace(slices::Scan);
    for (uint64_t left = homes;;) {
        const uint64_t n = pace.slice(left);
        inner = sh.store().scan_database(
            op.physical_db, inner, static_cast<uint32_t>(n),
            ScanCommandVisitor{op, type_arg, match, keys, versions, examined, count});
        left -= n;
        if (!inner || !left || examined >= count || !pace.more(n)) break;
    }
#else
    inner = sh.store().scan_database(
        op.physical_db, inner, homes,
        ScanCommandVisitor{op, type_arg, match, keys, versions, examined, count});
#endif
    if (__builtin_expect(versions != nullptr, false))
        scan_side_keys(sh.store(), op, from, inner, type_arg, match, keys);
    const uint64_t next = walk.next(inner, g_server->nshards());

    char cursor[24];
    const uint32_t cursor_len = u64_to_dec(cursor, next);
    auto sink = op.sink();
    reply_array_header(sink, 2);
    reply_bulk(sink, Slice(cursor, cursor_len));
    reply_array_header(sink, keys.size());
    for (Slice key : keys) reply_bulk(sink, key);
}

void cmd_transaction_control(Shard&, Op& op) {
    reply_err(op.sink(), "ERR internal transaction routing error");
}

static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    // name       min max flags                                                    handler        first last step
    {"PING", 1, 2, CmdFlags::ConnLocal, cmd_ping, 0, 0, 0},
    {"ACL", 2, -1, CmdFlags::ConnLocal, cmd_acl, 0, 0, 0},
    // A save can start on the stack of its parse pass and wait there for every unit in flight.
    {"SAVE", 1, 1, CmdFlags::ConnLocal | CmdFlags::OrderedLocal | CmdFlags::Admin, cmd_save, 0, 0,
     0},
    {"BGSAVE", 1, -1, CmdFlags::ConnLocal | CmdFlags::OrderedLocal | CmdFlags::Admin, cmd_bgsave, 0,
     0, 0},
    {"BGREWRITEAOF", 1, 1, CmdFlags::ConnLocal | CmdFlags::OrderedLocal | CmdFlags::Admin,
     cmd_bgrewriteaof, 0, 0, 0},
    {"LASTSAVE", 1, 1, CmdFlags::ConnLocal | CmdFlags::Admin, cmd_lastsave, 0, 0, 0},
    {"ECHO", 2, 2, CmdFlags::ConnLocal, cmd_echo, 0, 0, 0},
    {"AUTH", 2, 3, CmdFlags::ConnLocal | CmdFlags::AclExempt, cmd_auth, 0, 0, 0},
    {"HELLO", 1, -1, CmdFlags::ConnLocal | CmdFlags::AclExempt, cmd_hello, 0, 0, 0},
    {"RESET", 1, 1, CmdFlags::ConnLocal | CmdFlags::AclExempt | CmdFlags::Climon, cmd_reset, 0, 0,
     0},
    {"QUIT", 1, -1, CmdFlags::ConnLocal | CmdFlags::AclExempt, cmd_quit, 0, 0, 0},
    {"SUBSCRIBE", 2, -1, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"UNSUBSCRIBE", 1, -1, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"PSUBSCRIBE", 2, -1, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"PUNSUBSCRIBE", 1, -1, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"SSUBSCRIBE", 2, -1, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"SUNSUBSCRIBE", 1, -1, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"PUBLISH", 3, 3, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"SPUBLISH", 3, 3, CmdFlags::ConnLocal | CmdFlags::PubSub, cmd_pubsub_only, 0, 0, 0},
    {"PUBSUB", 2, -1, CmdFlags::ConnLocal | CmdFlags::PubSub | CmdFlags::Admin, cmd_pubsub_only, 0,
     0, 0},
    {"CLIENT", 2, -1, CmdFlags::ConnLocal | CmdFlags::PubSub | CmdFlags::Admin | CmdFlags::Climon,
     cmd_client, 0, 0, 0},
    // MONITOR is answered entirely on the io side by the climon object; the PubSub flag is the
    // established "io-owned async command" routing, not a pub/sub semantic.
    {"MONITOR", 1, 1, CmdFlags::ConnLocal | CmdFlags::PubSub | CmdFlags::Admin | CmdFlags::Climon,
     cmd_monitor, 0, 0, 0},
    {"COMMAND", 1, -1, CmdFlags::ConnLocal | CmdFlags::Admin, cmd_command, 0, 0, 0},
    {"CONFIG", 2, -1, CmdFlags::Admin | CmdFlags::ConfigRoute, cmd_config, 0, 0, 0},
    {"DEBUG", 2, -1, CmdFlags::Admin | CmdFlags::ConfigRoute | CmdFlags::DebugSleep, cmd_debug, 0,
     0, 0},
    {"INFO", 1, -1, CmdFlags::ConfigRoute | CmdFlags::Admin, cmd_info, 0, 0, 0},
    {"SELECT", 2, 2, CmdFlags::ConnLocal, cmd_select, 0, 0, 0},
    {"MOVE", 3, 3, CmdFlags::Write | CmdFlags::MultiShard, cmd_xshard_only, 1, 1, 1},
    {"SWAPDB", 3, 3, CmdFlags::Write | CmdFlags::Admin | CmdFlags::AllShards,
     cmd_transaction_control, 0, 0, 0},
    {"DBSIZE", 1, 2, CmdFlags::Admin | CmdFlags::ConfigRoute, cmd_dbsize, 0, 0, 0},
    {"FLUSHALL", 1, -1, CmdFlags::Write | CmdFlags::Admin | CmdFlags::AllShards, cmd_flush, 0, 0,
     0},
    {"FLUSHDB", 1, -1, CmdFlags::Write | CmdFlags::Admin | CmdFlags::AllShards, cmd_flush, 0, 0, 0},
    {"RANDOMKEY", 1, 1, CmdFlags::Readonly | CmdFlags::AllShards, cmd_xshard_only, 0, 0, 0},
    {"SCAN", 2, -1, CmdFlags::Readonly | CmdFlags::YieldEligible | CmdFlags::CursorShard, cmd_scan,
     0, 0, 0},
    {"KEYS", 2, 2, CmdFlags::Readonly | CmdFlags::Admin | CmdFlags::MultiShard, cmd_xshard_only, 0,
     0, 0},
    {"SORT", 2, -1, CmdFlags::Write | CmdFlags::Pausable | CmdFlags::DenyOom | CmdFlags::MultiShard,
     cmd_xshard_only, 1, 1, 1},
    {"MULTI", 1, 1, CmdFlags::ConnLocal | CmdFlags::Transaction, cmd_transaction_control, 0, 0, 0},
    {"EXEC", 1, 1, CmdFlags::ConnLocal | CmdFlags::Transaction, cmd_transaction_control, 0, 0, 0},
    {"DISCARD", 1, 1, CmdFlags::ConnLocal | CmdFlags::Transaction, cmd_transaction_control, 0, 0,
     0},
    {"WATCH", 2, -1, CmdFlags::ConnLocal | CmdFlags::Transaction, cmd_transaction_control, 1, -1,
     1},
    {"UNWATCH", 1, 1, CmdFlags::ConnLocal | CmdFlags::Transaction, cmd_transaction_control, 0, 0,
     0},
};

}  // namespace

bool debug_sleep_exec(Server& server, Shard& shard, std::atomic<long long>& state,
                      uint32_t owner_thread_id) {
    const int64_t value = state.load(std::memory_order_acquire);
    if (value >= 0) {
        if (shard.id() != 0) return false;
        const uint64_t ticket =
            server.debug_sleep_start(static_cast<uint64_t>(value), owner_thread_id);
        if (ticket) state.store(-static_cast<int64_t>(ticket), std::memory_order_release);
        return false;
    }
    return server.debug_sleep_complete(static_cast<uint64_t>(-value));
}

DebugSleepResult debug_sleep_prepare(Server& server, Client& client, Op& op, uint64_t& delay_us) {
    if (op.argc() != 3 || !eq_icase(op.arg(1), "sleep")) return DebugSleepResult::NotSleep;
    if (!debug_command_allowed(server, &client)) {
        reply_debug_command_denied(op);
        return DebugSleepResult::Handled;
    }

    // Redis uses bare strtod (including a numeric prefix), truncates to microseconds,
    // then calls nanosleep once. Nonfinite/out-of-range casts produce an invalid negative
    // timespec on the oracle's platform; return its OK without invoking C++ cast UB.
    const Terminated text(op.arg(2));
    const double micros = std::strtod(text.get(), nullptr) * 1000000.0;
    if (!std::isfinite(micros) || micros < 1.0 || micros >= 0x1p63) {
        const timespec zero{};
        ::nanosleep(&zero, nullptr);  // DEBUG SLEEP 0 is a yield, not an indefinite timer
        reply_ok(op.sink());
        return DebugSleepResult::Handled;
    }
    delay_us = static_cast<uint64_t>(micros);
    return DebugSleepResult::Deferred;
}

bool debug_command_allowed(const Server& server, const Client* client) {
    const DebugCommandMode mode = server.cfg().enable_debug_command;
    if (mode == DebugCommandMode::Yes) return true;
    if (mode != DebugCommandMode::Local || !client) return false;

    sockaddr_storage peer{};
    socklen_t length = sizeof(peer);
    if (::getpeername(client->fd(), reinterpret_cast<sockaddr*>(&peer), &length) != 0) return false;
    if (peer.ss_family == AF_UNIX) return true;
    if (peer.ss_family == AF_INET) {
        const auto* address = reinterpret_cast<const sockaddr_in*>(&peer);
        return (ntohl(address->sin_addr.s_addr) & 0xff000000u) == 0x7f000000u;
    }
    if (peer.ss_family == AF_INET6) {
        const auto* address = reinterpret_cast<const sockaddr_in6*>(&peer);
        return IN6_IS_ADDR_LOOPBACK(&address->sin6_addr);
    }
    return false;
}

void reply_debug_command_denied(Op& op) {
    reply_err(
        op.sink(),
        "ERR DEBUG command not allowed. If the enable-debug-command option is set to \"local\", you can run it from a local connection, otherwise you need to set this option in the configuration file, and then restart the server.");
}

void cmd_debug(Shard& shard, Op& op) {
    if (!g_server || !debug_command_allowed(*g_server, g_client)) {
        reply_debug_command_denied(op);
        return;
    }
    cmd_debug_impl(shard, op);
}

bool command_parse_scan_cursor(Slice text, uint64_t& cursor) {
    // Redis's string2ull first tries canonical string2ll, then falls back to strtoull. Its input
    // is a C string, so an embedded NUL terminates the cursor text as well.
    uint32_t length = 0;
    while (length < text.n && text.p[length] != '\0') length++;
    const Slice input(text.p, length);

    int64_t signed_value = 0;
    if (parse_i64_canonical(input, signed_value)) {
        if (signed_value < 0) return false;
        cursor = static_cast<uint64_t>(signed_value);
        return true;
    }

    uint32_t position = 0;
    while (position < input.n &&
           (input.p[position] == ' ' || (input.p[position] >= '\t' && input.p[position] <= '\r')))
        position++;
    bool negative = false;
    if (position < input.n && (input.p[position] == '+' || input.p[position] == '-')) {
        negative = input.p[position] == '-';
        position++;
    }
    if (position == input.n) return false;

    uint64_t magnitude = 0;
    for (; position < input.n; position++) {
        const char byte = input.p[position];
        if (byte < '0' || byte > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(byte - '0');
        if (magnitude > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
        magnitude = magnitude * 10 + digit;
    }
    cursor = negative ? uint64_t{0} - magnitude : magnitude;
    return true;
}

Server* command_server() { return g_server; }
uint64_t command_proto_max_bulk_len_configured() {
    return g_proto_max_bulk_len.load(std::memory_order_relaxed);
}
uint64_t command_proto_max_bulk_len() {
    // CONFIG accepts Redis's signed-long range; string growth keeps the 32-bit bound.
    return std::min(g_proto_max_bulk_len.load(std::memory_order_relaxed),
                    kProtoMaxBulkLenRepresentable);
}
ThreadCtx* command_local_thread() { return g_thread; }
Client* command_local_client() { return g_client; }

void command_config_snapshot(std::vector<std::pair<std::string, std::string>>& out) {
    ConfigLock lock;
    out.clear();
    out.reserve(g_config.size());
    for (const ConfigValue& item : g_config) {
        // CONFIG REWRITE consumes this boot-config snapshot. The GET-only lane
        // capability has no boot directive and must never enter that file.
        if (!std::strcmp(item.name, "zc-min-read-local")) continue;
        out.emplace_back(item.name, item.value);
        // Redis's GET spelling collapses all ordinary classes to A, losing
        // the independent new-key bit. Snapshot both under this same lock.
        if (item.kind == ConfigKind::NotifyFlags && g_server &&
            (g_server->configured_notify_events() & NOTIFY_NEW) && item.value.starts_with('A'))
            out.back().second.push_back('n');
    }
}

bool command_aof_load_truncated(bool boot_value) {
    ConfigLock lock;
    const ConfigValue* item = find_config(Slice("aof-load-truncated", 18));
    return item ? item->value == "yes" : boot_value;
}

void command_config_resetstat() {
    error_stats_reset();
    latency_tracking_reset();
    query_limit_disconnections.store(0, std::memory_order_relaxed);
    output_limit::storage.closes.store(0, std::memory_order_relaxed);
    // Capture the CURRENT aggregate rather than writing zeros into per-shard/per-thread counters
    // that only their owner may write. INFO subtracts this baseline. The reads here are the same
    // cross-thread reads INFO already performs on every call, so no new sharing is introduced.
    StatBaseline baseline;
    collect_stat_totals(baseline);
    info_stats_reset(baseline.total_ops,
                     accounted_memory_bytes(baseline.object_bytes, baseline.keys,
                                            g_server ? g_server->pressure_totals().extra() : 0),
                     baseline.net_input_bytes, baseline.net_output_bytes);
    std::lock_guard<std::mutex> lock(g_stat_baseline_mu);
    g_stat_baseline = baseline;
    if (g_server && g_server->read_local_enabled())
        g_hash_view_baseline = hash_view_info(*g_server);
}

void command_bind_server(Server* server) {
    g_server = server;
    client_pause_expiry_clock.store(server ? server->climon_pause_clock() : nullptr,
                                    std::memory_order_release);
    scripting_bind_server(server);
    g_started_monotonic_ns = now_ns();
    info_stats_init(server);
    if (server) {
        init_config(server->cfg());
        slowlog_configure(server->cfg());
    }
}

void command_set_local_context(Client* client, ThreadCtx* thread) {
    g_client = client;
    g_thread = thread;
}

bool command_client_slowlog_identity(uint64_t id, std::string& addr, std::string& name) {
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    for (auto* catalog : g_client_catalogs) {
        if (!catalog) continue;
        const auto found = catalog->find(id);
        if (found == catalog->end()) continue;
        addr = found->second.addr;
        name = found->second.name;
        return true;
    }
    return false;
}

// Included by t_server.cc. Only the IO owner reads private allocations.
// g_client_meta_mu protects the published balances, exemption, global
// selection and ownership edge. No foreign Client or container is inspected.
void command_client_storage(Client& c, uint64_t storage, bool eligible) {
    ClientMeta* m = client_meta(&c);
    if (!m || !m->budget) return;
    m->io_storage = storage;
    const auto bytes = client_allocation(c, *m);
    const bool closing = m->disconnected || c.closing();
    const uint64_t lent = output_limit::shortage.watched() ? c.lent_bytes() : m->balance.lent;
    if (m->balance.bytes == bytes && m->balance.lent == lent && m->balance.closing == closing &&
        m->eligible == eligible)
        return;
    std::lock_guard lock(g_client_meta_mu);
    m->eligible = eligible;
    m->budget->publish(m->balance, bytes, c.ifid_thread(), closing, lent);
}

// The arena belongs to the issuing IO from checkout until abandonment or
// retirement. Deferred MVCC pins and pooled storage are then server-owned.
bool command_client_arena(uint64_t id, Client* client, uint64_t bytes, bool acquire) {
    if (!id) return false;
    if (!client) {
        const auto it = g_client_meta.find(id);
        if (it == g_client_meta.end() || !it->second.client) return false;
        client = it->second.client;
    }
    if (acquire)
        client->charge_arena(bytes);
    else
        client->release_arena(bytes);
    return true;
}

// First select by published size. The winning IO refreshes its candidate
// outside the lock, then only claims it if it is still the global maximum.
// IDs break ties without comparing pointers. A second owner sees the
// projected release immediately, even while kernel references delay close.
ClientVictim command_client_victim(Server& server, uint32_t io, Client* confirm) {
    std::lock_guard lock(g_client_meta_mu);
    if (server.signal_shutdown_pending() ||
        server.shutting_down().load(std::memory_order_acquire)) {
        output_limit::shortage.chosen.store(output_limit::Shortage::kNobody,
                                            std::memory_order_relaxed);
        return {};
    }
    auto& budget = server.client_budget;
    return budget.choose<Client>(
        [&](auto&& one) {
            for (auto* catalog : g_client_catalogs) {
                if (!catalog) continue;
                for (auto& [id, m] : *catalog)
                    if (m.budget == &budget) one(id, m.balance, m.eligible, m.client);
            }
        },
        io, confirm);
}

ClientBudget<kMaxThreads>::Report command_client_report(Server& server, uint32_t io,
                                                        uint64_t round) {
    std::lock_guard lock(g_client_meta_mu);
    return server.client_budget.report(io, round);
}

void command_client_settle(Server& server, uint64_t round, uint64_t can_give) {
    std::lock_guard lock(g_client_meta_mu);
    server.client_budget.settle(round, can_give);
}
// Two figures change together, so nobody may choose a client between the two.
void command_client_returned(uint64_t promised) {
    std::lock_guard lock(g_client_meta_mu);
    output_limit::shortage.returned(promised);
}

// The catalog node is detached and no further source failure is possible.
// Publish both subtotals and the release store in the same critical section.
void command_client_budget_move(void* opaque, Client& c, uint32_t destination) {
    auto& m = static_cast<ClientMigrationCatalog*>(opaque)->node.mapped();
    std::lock_guard lock(g_client_meta_mu);
    if (m.budget)
        m.budget->publish(m.balance, m.balance.bytes, destination, m.balance.closing,
                          m.balance.lent);
    c.set_ifid_thread(destination);
}

void command_client_connected(Client* client, const char* addr, const char* laddr, bool unix_socket,
                              uint64_t now_ms) {
    if (!client) return;
    register_client_catalog();
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    ClientMeta meta;
    meta.addr = addr ? addr : "unknown:0";
    meta.laddr = laddr ? laddr : "unknown:0";
    meta.unix_socket = unix_socket;
    meta.created_ms = now_ms;
    // SLOWLOG entries are built by a shard owner, which cannot read this thread_local catalog, and
    // are read back by whichever IO thread runs SLOWLOG GET. The recorder keeps its own sharded
    // id -> (addr, name) directory; connection lifecycle is the only writer.
    slowlog_note_client(client->id(), meta.addr.c_str());
    auto& record = g_client_meta[client->id()];
    client_balance_forget(record);
    record = std::move(meta);
    record.client = client;
    if (g_server) {
        record.budget = &g_server->client_budget;
        record.budget->publish(record.balance, client_allocation(*client, record),
                               client->ifid_thread(), false);
    }
    g_connected_clients.fetch_add(1, std::memory_order_relaxed);
}

void command_client_closing(Client* client) {
    if (!client) return;
    ClientMeta* meta = client_meta(client);
    if (!meta || meta->disconnected) return;
    meta->disconnected = true;
    if (meta->budget) {
        std::lock_guard lock(g_client_meta_mu);
        meta->budget->publish(meta->balance, meta->balance.bytes, meta->balance.owner, true);
    }
    (void)tomokv_accounting::take_off(g_connected_clients, 1, "connected clients");
}

void command_client_disconnected(Client* client) {
    if (!client) return;
    command_client_closing(client);
    register_client_catalog();
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    slowlog_forget_client(client->id());
    if (auto* m = client_meta(client)) client_balance_forget(*m);
    g_client_meta.erase(client->id());
}

void* command_client_migration_extract(Client* client) {
    if (!client) return nullptr;
    // A connection leaving its IO leaves that IO's script FIFO (a no-op for a connection
    // that never queued). finish_client_transfer calls this on the source IO, before the commit
    // hands the connection to its destination, so no other thread can close it while queued.
    // Out of line here, the IO templates keep their PRE bodies.
    if (g_server) script_window_forget(*g_server, client->ifid_thread(), *client);
    auto* catalog = new (std::nothrow) ClientMigrationCatalog;
    if (!catalog) return nullptr;
    register_client_catalog();
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    catalog->node = g_client_meta.extract(client->id());
    if (catalog->node.empty()) {
        delete catalog;
        return nullptr;
    }
    return catalog;
}

bool command_client_migration_install(void* opaque) {
    std::unique_ptr<ClientMigrationCatalog> catalog(static_cast<ClientMigrationCatalog*>(opaque));
    if (!catalog || catalog->node.empty()) return false;
    register_client_catalog();
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    return g_client_meta.insert(std::move(catalog->node)).inserted;
}

void command_client_migration_discard(void* opaque) {
    std::unique_ptr<ClientMigrationCatalog> catalog(static_cast<ClientMigrationCatalog*>(opaque));
    if (!catalog || catalog->node.empty()) return;
    std::lock_guard lock(g_client_meta_mu);
    client_balance_forget(catalog->node.mapped());
}

bool command_client_migration_reserve(uint32_t extra) {
    register_client_catalog();
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    try {
        g_client_meta.reserve(g_client_meta.size() + extra);
        return true;
    } catch (const std::bad_alloc&) {
        return false;
    }
}

// Cold process-wide directory. CLIENT UNBLOCK and CLIENT TRACKING REDIRECT need to name a
// connection owned by ANOTHER io thread; the per-owner catalog above deliberately cannot. The
// mutex is taken at accept/close, by those two cold commands, and by a delivery to a redirect
// target -- never on an ordinary command or reply path. It names the IO that has the connection
// installed: the new owner of a moved one enters itself, after everything that belongs to it.
std::mutex g_client_dir_mu;
std::unordered_map<uint64_t, uint32_t> g_client_dir;

void command_client_directory_add(Client* client, uint32_t io) {
    if (!client) return;
    std::lock_guard<std::mutex> lock(g_client_dir_mu);
    if (client->ifid_thread() != io) std::abort();
    g_client_dir[client->id()] = io;
}

void command_client_directory_move(uint64_t id, uint32_t io) {
    std::lock_guard<std::mutex> lock(g_client_dir_mu);
    g_client_dir.at(id) = io;
}

void command_client_directory_remove(uint64_t id) {
    std::lock_guard<std::mutex> lock(g_client_dir_mu);
    g_client_dir.erase(id);
}

bool command_client_directory_find(uint64_t id, uint32_t& io) {
    std::lock_guard<std::mutex> lock(g_client_dir_mu);
    auto found = g_client_dir.find(id);
    if (found == g_client_dir.end()) return false;
    io = found->second;
    return true;
}

void command_client_set_subscriptions(Client* client, uint32_t channels, uint32_t patterns,
                                      uint32_t shard_channels) {
    ClientMeta* meta = client_meta(client);
    if (!meta) return;
    meta->subscriptions = channels;
    meta->pattern_subscriptions = patterns;
    meta->shard_subscriptions = shard_channels;
}

std::string command_client_info_line(const Client& client, uint64_t now_ms) {
    const ClientMeta* meta = client_meta(&client);
    if (meta) return client_info_line_impl(client, *meta, now_ms);
    ClientMeta fallback;
    fallback.addr = fallback.laddr = "unknown:0";
    fallback.created_ms = now_ms;
    return client_info_line_impl(client, fallback, now_ms);
}

bool command_client_filter_match(const Client& client, const PubSubEvent& event, uint64_t now_ms) {
    const ClientMeta* meta = client_meta(&client);
    if (!meta || client.dead()) return false;  // the caller decides about closing clients
    if (event.client_skipme && client.id() == event.caller_id) return false;
    if ((event.client_filter_mask & ClientFilterId) && client.id() != event.client_id) return false;
    if (event.client_filter_mask & ClientFilterIdList) {
        bool found = false;
        for (const PubSubEventItem& item : event.items) found |= item.count == client.id();
        if (!found) return false;
    }
    if ((event.client_filter_mask & ClientFilterAddr) && meta->addr != event.client_addr)
        return false;
    if ((event.client_filter_mask & ClientFilterLaddr) && meta->laddr != event.client_laddr)
        return false;
    if ((event.client_filter_mask & ClientFilterUser) &&
        event.client_user != acl_username(client.acl_user_idx()))
        return false;
    if (event.client_filter_mask & ClientFilterMaxAge) {
        // Redis compares two whole-second clocks, not a rounded difference.
        const uint64_t age =
            now_ms >= meta->created_ms ? now_ms / 1000 - meta->created_ms / 1000 : 0;
        if (age < event.client_max_age) return false;
    }
    if (event.client_filter_mask & ClientFilterType) {
        const bool pubsub = client.subscriber_mode();
        switch (event.client_type) {
            case ClientTypeFilter::Normal:
                if (pubsub) return false;
                break;
            case ClientTypeFilter::Pubsub:
                if (!pubsub) return false;
                break;
            case ClientTypeFilter::Master:
            case ClientTypeFilter::Replica:
                return false;
            case ClientTypeFilter::Any:
                break;
        }
    }
    return true;
}

bool command_client_set_name(Client* client, Slice name) {
    ClientMeta* meta = client_meta(client);
    if (!meta) return false;
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    meta->name.assign(name.p, name.n);
    slowlog_note_client_name(client->id(), name.p, name.n);
    return true;
}

std::string command_client_name(const Client* client) {
    const ClientMeta* meta = client_meta(client);
    return meta ? meta->name : std::string();
}

bool command_client_set_info(Client* client, Slice option, Slice value) {
    ClientMeta* meta = client_meta(client);
    if (!meta) return false;
    if (eq_icase(option, "LIB-NAME"))
        meta->lib_name.assign(value.p, value.n);
    else if (eq_icase(option, "LIB-VER"))
        meta->lib_ver.assign(value.p, value.n);
    else
        return false;
    return true;
}

void command_client_set_no_evict(Client* client, bool enabled) {
    if (ClientMeta* meta = client_meta(client)) {
        std::lock_guard lock(g_client_meta_mu);
        if (meta->budget)
            meta->budget->exempt(meta->balance, enabled);
        else
            meta->balance.exempt = enabled;
    }
}

void command_client_set_no_touch(Client* client, bool enabled) {
    if (ClientMeta* meta = client_meta(client)) meta->no_touch = enabled;
}

void command_client_set_pause_blocked(Client* client, bool enabled) {
    if (ClientMeta* meta = client_meta(client)) meta->pause_blocked = enabled;
}

void command_client_note_command(Client* client, Op& op, const CommandSpec* spec) {
    ClientMeta* meta = client_meta(client);
    if (!meta) return;
    if (!spec) spec = op.spec;
    if (!spec) return;
    const auto* child = op.argc() > 1 ? command_metadata_subcommand(*spec, op.arg(1)) : nullptr;
    meta->last_command = child ? child : command_metadata_for(*spec);
    meta->last_command_id = client->rob().dispatch_id();
    // Both the container gate and CLIENT PAUSE run before advance_parse.
    meta->last_command_bytes = client->frame_size();
}

std::string command_client_addr(const Client* client) {
    const ClientMeta* meta = client_meta(client);
    return meta ? meta->addr : std::string("unknown:0");
}

void command_client_set_tracking_view(Client* client, int64_t redirect, bool bcast, bool broken) {
    ClientMeta* meta = client_meta(client);
    if (!meta) return;
    meta->tracking_redirect = redirect;
    meta->tracking_bcast = bcast;
    meta->tracking_broken = broken;
}

void command_client_set_monitor(Client* client, bool enabled) {
    if (ClientMeta* meta = client_meta(client)) meta->monitor = enabled;
}

void command_client_reset_meta(Client* client) {
    ClientMeta* meta = client_meta(client);
    if (!meta) return;
    std::lock_guard<std::mutex> lock(g_client_meta_mu);
    meta->name.clear();
    // Library identity describes the connection across RESET (Redis 7.4).
    if (meta->budget) meta->budget->exempt(meta->balance, false);
    meta->no_touch = false;
    meta->monitor = false;
    meta->tracking_bcast = false;
    meta->tracking_broken = false;
    meta->tracking_redirect = -1;
    slowlog_note_client_name(client->id(), "", 0);
}

bool command_prepare_scan_route(Server& server, Op& op, uint32_t worker, uint64_t connection_id,
                                Client* client) {
    if (op.spec->flags & CmdFlags::SubcmdRoute) return command_prepare_subcmd_route(server, op);
    if (op.spec->flags & CmdFlags::ScriptRoute)
        return command_prepare_script_route(server, op, client, worker);
    if (op.spec->flags & CmdFlags::StreamRoute) {
        if (op.local_xshard()) return true;
        reply_err(op.sink(), "ERR internal XREAD local routing error");
        return false;
    }
    uint64_t cursor = 0;
    if (!command_parse_scan_cursor(op.arg(1), cursor) ||
        !ScanCursor::decode(cursor).valid(server.nshards())) {
        reply_err(op.sink(), "ERR invalid cursor");
        return false;
    }
    if (!cursor) {
        if (worker == UINT32_MAX) worker = g_thread ? g_thread->id() : 0;
        auto& stats = server.scan_spread_stats(worker);
        stats.walks.fetch_add(1, std::memory_order_relaxed);
        {
            // Accepted connections already have unique monotonic IDs. Reuse them;
            // do not introduce a process-wide walk counter. Ownerless unit callers
            // use the per-producer rotating sequence instead.
            const uint32_t start =
                connection_id ? uint32_t((connection_id - 1) % server.nshards())
                              : scan_spread_start(stats.sequence++, worker, server.nshards());
            cursor = ScanCursor{start, start, 0, true}.encode();
            stats.spread.fetch_add(1, std::memory_order_relaxed);
            stats.starts[start].fetch_add(1, std::memory_order_relaxed);
        }
    }
    const uint32_t shard = ScanCursor::decode(cursor).shard;
    op.hash = cursor;
    op.shard = static_cast<int32_t>(shard);
    return true;
}

bool command_flush_options_valid(const Op& op) {
    return op.argc() == 1 ||
           (op.argc() == 2 && (eq_icase(op.arg(1), "ASYNC") || eq_icase(op.arg(1), "SYNC")));
}

bool command_validate_all_shards(Op& op) {
    if (op.cmd_name().eq_icase("swapdb")) return g_server && multidb_validate_swap(*g_server, op);
    if (command_flush_options_valid(op)) return true;
    reply_syntax(op.sink());
    return false;
}

bool command_config_routes_all_shards(Op& op, bool execution_boundary) {
#if TOMO_STRICT_BUILD
    if (op.cmd_name().eq_icase("dbsize") && op.argc() == 1) return true;
#endif
    // The conditional-scatter route: CONFIG SET fans out; DBSIZE NOW
    // is the exact-on-demand variant -- each owner counts its own store at execution time, so the
    // reply reflects everything already dispatched ahead of it on every shard, with none of the
    // batch-boundary publication lag the plain DBSIZE reads.
    if (op.cmd_name().eq_icase("info"))
        return info_section(op, "KEYSPACE", true) &&
               // INFO queued in EXEC must census the transaction-visible images at its
               // command position, even when no published field-TTL attention is set.
               (execution_boundary || !storesize_published_route() ||
                (g_server && storesize_field_census(*g_server)));
    if (op.cmd_name().eq_icase("dbsize"))
        return (op.argc() == 1 && !storesize_published_route()) ||
               (op.argc() == 2 && eq_icase(op.arg(1), "NOW"));
    if (op.cmd_name().eq_icase("debug"))
        return (op.argc() >= 2 && eq_icase(op.arg(1), "reload")) ||
               (op.argc() == 2 &&
                (eq_icase(op.arg(1), "loadaof") || eq_icase(op.arg(1), "borrowcount")));
    return op.argc() >= 2 && eq_icase(op.arg(1), "SET");
}

bool command_validate_config_set(Op& op) {
    if (op.cmd_name().eq_icase("dbsize") || op.cmd_name().eq_icase("info"))
        return true;  // DBSIZE NOW needs no further validation
    ConfigLock lock;
    std::vector<std::pair<ConfigValue*, std::string>> updates;
    return collect_config_updates(op, updates);
}

// `CONFIG SET zc-min 0` on each owner, after it has stopped lending. A loan that is out comes
// back when its reply is sent or its connection closes, and that is up to a client: nothing waits
// for it, least of all the command (it once did not answer while any client left a reply with a
// loan unread). Storage that nothing uses goes now. What still serves a loan stays, and the next
// `CONFIG SET zc-min 0` that finds every owner without loans frees it (INFO zc_draining until then).
static void command_config_loans_settle(Shard& sh, const Op& op) {
    ConfigLock lock;
    if (loan_control.drain != &op) return;
    if (!sh.store().drain_borrow_storage()) ++loan_control.lent;
    if (--loan_control.remaining) return;
    loan_control.drain = nullptr;
    bool unused = !loan_control.lent;
    for (unsigned t = 0; unused && t < g_server->nthreads(); ++t)
        unused = !g_server->thread(t).releases_pending();
    if (unused)
        for (unsigned t = 0; t < g_server->nthreads(); ++t)
            g_server->thread(t).install_release_mapping({});
    loan_control.kept = !unused;
}

bool command_config_set_part(Shard& sh, Op& op, bool child) {
    // EXEC owns an open group itself. Its child must take the ordinary
    // rendezvous verdict and can never wait for that group to finish.
    if (!config_step(sh, op, !child, !child)) return false;
    command_config_loans_settle(sh, op);
    return true;
}

bool auth_parse_hello(const Op& op, HelloCall& call, std::string& error) {
    uint32_t next = 1;
    call.has_version = op.argc() >= 2;
    if (call.has_version) {
        if (!cfg_parse_integer(op.arg(next++), call.version)) {
            error = "ERR Protocol version is not an integer or out of range";
            return false;
        }
        if (call.version < 2 || call.version > 3) {
            error = "NOPROTO unsupported protocol version";
            return false;
        }
    }
    while (next < op.argc()) {
        const Slice option = op.arg(next);
        if (eq_icase(option, "auth") && next + 2 < op.argc()) {
            call.username = op.arg(next + 1);
            call.password = op.arg(next + 2);
            call.has_auth = true;
            next += 3;
        } else if (eq_icase(option, "setname") && next + 1 < op.argc()) {
            call.client_name = op.arg(next + 1);
            if (!valid_client_text(call.client_name)) {
                error = "ERR Client names cannot contain spaces, newlines or special characters.";
                return false;
            }
            call.has_name = true;
            next += 2;
        } else {
            error = "ERR Syntax error in HELLO option '";
            error.append(option.p, option.n);
            error.push_back('\'');
            return false;
        }
    }
    return true;
}

void command_config_set_users(const Op& op) {
    if (op.argc() < 4 || !op.arg(1).eq_icase("set")) return;
    if (op.reply.size() && op.reply.data()[0] == '-') return;
    {
        ConfigLock lock;  // on all shards, the error comes when the reply is put together
        for (const auto& result : g_config_apply_results)
            if (result.op == &op && !result.error.empty()) return;
    }
    for (uint32_t i = 2; i + 1 < op.argc(); i += 2) {
        if (op.arg(i).eq_icase("requirepass")) auth_publish_requirepass(*g_server, op.arg(i + 1));
        if (op.arg(i).eq_icase("acl-pubsub-default"))
            acl_set_pubsub_default(op.arg(i + 1).eq_icase("allchannels"));
    }
}

bool command_config_apply_reply(Op& op) {
    ConfigLock lock;
    for (auto it = g_config_apply_results.begin(); it != g_config_apply_results.end(); ++it) {
        if (it->op != &op) continue;
        const bool failed = !it->error.empty();
        if (failed) reply_err(op.sink(), it->error.c_str());
        g_config_apply_results.erase(it);
        return failed;
    }
    return false;
}

void command_info_with_databases(Server& server, Op& op, const DatabaseStatsTable& stats) {
    g_database_stats = &stats;
    cmd_info(server.shard(0), op);
    g_database_stats = nullptr;
}

CommandTable server_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

}  // namespace tomo

#if !TOMO_STRICT_BUILD
template std::string& std::string::replace(std::string::size_type, std::string::size_type,
                                           const char*, std::string::size_type);
#endif
