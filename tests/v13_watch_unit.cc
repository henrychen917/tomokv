// WATCH registrations and refused MULTI copies, on the production session, owner and EXEC code.
// The file also builds on the base commit: a case judges replies, owner registries, client pins,
// key comparisons, live memory and CPU time, never the layout of a watch list.
#define main watch_survivors_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#include <cstddef>
extern "C" size_t __sanitizer_get_current_allocated_bytes();  // GCC installs no header for it
#else
#include <jemalloc/jemalloc.h>
#endif

namespace {
size_t comparing, comparisons;
}
extern "C" int __real_memcmp(const void*, const void*, size_t);
extern "C" int __wrap_memcmp(const void* left, const void* right, size_t size) {
    if (comparing && size == comparing) ++comparisons;
    return __real_memcmp(left, right, size);
}

namespace {
// Bytes this thread holds. Every phase of a case runs on it.
int64_t live() {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    return static_cast<int64_t>(__sanitizer_get_current_allocated_bytes());
#else
    uint64_t allocated = 0, freed = 0;
    size_t size = sizeof(uint64_t);
    require(!mallctl("thread.allocated", &allocated, &size, nullptr, 0) &&
                !mallctl("thread.deallocated", &freed, &size, nullptr, 0),
            "allocator counters");
    return static_cast<int64_t>(allocated - freed);
#endif
}

double cpu_ms() {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return now.tv_sec * 1e3 + now.tv_nsec / 1e6;
}

std::string name(size_t n, size_t bytes = 128) {
    std::string key(bytes, 'k');
    std::memcpy(key.data(), &n, sizeof(n));  // binary, fixed length
    return key;
}

std::vector<std::string> watch(size_t n, size_t bytes = 128) {
    std::vector<std::string> args{"WATCH"};
    for (size_t i = 0; i < n; ++i) args.push_back(name(i, bytes));
    return args;
}

// Repeat the owner turns of a posted unit until every shard is through.
void turns(Server& s, MultiExecState* state, Client* client, uint64_t op) {
    std::vector<int32_t> left(state->shards.begin(), state->shards.end());
    for (unsigned pass = 0; !left.empty() && pass < 1000; ++pass)
        std::erase_if(left, [&](int32_t sid) {
            return !multi_task_retry(multi_execute_task(s, multi_make_task(client, op, sid, state),
                                                        s.shard(sid), s.worker_of_shard(sid), 0,
                                                        nullptr));
        });
    require(left.empty(), "owner turns finish");
}

// multi_io in two halves, so that a case can act between them. It leaves other units' records alone.
MultiExecState* stage(Server& s, Client& c, Request& r) {
    MultiExecState* state = nullptr;
    const auto action = multi_handle_io(s, c, r.op, 0, state);
    require((action == MultiIoAction::Dispatch) == (state != nullptr), "a unit or a reply");
    return state;
}
std::string finish(Server& s, Client& c, Request& r, MultiExecState* state) {
    if (!state) return r.reply();
    state->now_cut_ms = now_realtime_ms();
    initialize_multi_owner_record_refs(*state);
    multi_dispatch_started(c, state);
    auto* carrier = c.rob().acquire();
    require(carrier, "carrier");
    carrier->spec = r.op.spec;
    turns(s, state, &c, 0);
    set_state_reply(*state, r.op);
    if (state->reset_watch) {
        c.next_watch_generation();
        c.clear_watch_dirty();
    }
    if (state->kind == MultiStateKind::Execute) release_records(s);
    destroy_multi_state(state);
    return r.reply();
}
std::string ask(Server& s, Client& c, std::vector<std::string> args, uint8_t db = 0) {
    Request r(std::move(args));
    r.op.db = db;
    return finish(s, c, r, stage(s, c, r));
}

// What the IO does for a connection that is gone. The last owner turn frees the unit.
void close(Server& s, Client& c) {
    if (auto* state = multi_prepare_close(s, c, 0)) {
        multi_internal_dispatch_started(state);
        turns(s, state, nullptr, UINT64_MAX);
    }
}
bool clean(Server& s, Client& c) {
    bool watched = false;
    for (uint32_t i = 0; i < s.nshards(); ++i) watched |= s.shard(i).has_watches();
    return !watched && c.safe_to_release() && !multi_session_watch_size(c);
}

// A write by another connection, in a logical database.
void put(Server& s, uint8_t db, const std::string& key) {
    Request r({"SET", key, "v"});
    multidb_stamp(s, r.op, db);
    r.op.hash = FlatStore::hash_key(r.op.arg(1));
    r.op.shard = s.router().shard_of(r.op.hash);
    auto& shard = s.shard(r.op.shard);
    shard.set_cached_now_ms(now_realtime_ms());
    if (shard.has_watches())
        watch_execute_handler(shard, r.op);
    else
        r.op.spec->handler(shard, r.op);
    require(r.reply() == "+OK\r\n", "foreign SET");
}

// Install both halves of an atomic MSET and leave its decision open.
struct OpenGroup : ScatterRun {
    OpenGroup(Server& s, const std::string& a, const std::string& b)
        : ScatterRun(s, {"MSET", a, "new", b, "new"}) {
        for (uint32_t i = 0; i < state->nsub; ++i) {
            const int sid = state->groups[i].shard;
            const Task task{&client, 0, sid, state};
            const auto owner = s.worker_of_shard(sid);
            require((s.shard(sid).has_watches()
                         ? watch_execute_scatter(task, s.shard(sid), request.op, owner)
                         : xshard_execute(task, s.shard(sid), request.op, owner)) ==
                        ScatterTaskResult::Complete,
                    "group installs");
        }
    }
    void commit() { state->epoch.store(server.atomic_commit(), std::memory_order_release); }
};

// B.B19, M.M28: n keys, then the same n again, all absent from the store.
void scale(Server& s, size_t n) {
    int64_t retained[2] = {};
    size_t fresh = 0, repeated = 0;
    const size_t lengths[2] = {128, 1024};
    for (int pass : {0, 1}) {
        Client c(-1);
        Request r(watch(n, lengths[pass]));
        const auto issue = [&](size_t& count) {
            comparisons = 0;
            comparing = lengths[pass];
            auto* state = stage(s, c, r);
            comparing = 0;
            count = comparisons;
            return state;
        };
        const auto before = live();
        auto* state = issue(fresh);
        require(state && multi_session_watch_size(c) == n, "n logical keys");
        multi_dispatch_started(c, state);
        for (int sid : state->shards)
            require(execute_watch_phase(*state, s.shard(sid)), "registered");
        destroy_multi_state(state);
        retained[pass] = live() - before;
        require(!c.safe_to_release(), "registrations pin the client");
        require(!issue(repeated) && r.reply() == "+OK\r\n" && multi_session_watch_size(c) == n,
                "a repeated WATCH adds nothing");
        close(s, c);
        require(clean(s, c), "every record released");
    }
    // Only the length differs between the passes.
    const double copies = double(retained[1] - retained[0]) / (n * (lengths[1] - lengths[0]));
    std::printf("db=%u keys=%zu first_comparisons=%zu repeat_comparisons=%zu payload_copies=%.2f "
                "bytes_per_key=%.0f\n",
                unsigned(s.cfg().databases), n, fresh, repeated, copies, double(retained[0]) / n);
    require(repeated >= n, "comparison counter works");
    require(fresh + repeated <= 4 * n, "comparisons grow with the keys, not with their square");
    require(copies < 2, "one copy of the key bytes");
}

// The client is charged for what it reserved, and for nothing once it lets go.
void charge(Server& s, size_t n) {
    Client c(-1);
    Request r(watch(n));
    const auto before = live();
    require(finish(s, c, r, stage(s, c, r)) == "+OK\r\n", "registered");
    const auto held = live() - before;
    const auto charged = static_cast<int64_t>(multi_session_memory(c));
    require(ask(s, c, {"UNWATCH"}) == "+OK\r\n", "UNWATCH");
    std::printf("db=%u held=%ld charged=%ld after=%lu\n", unsigned(s.cfg().databases), long(held),
                long(charged), (unsigned long)multi_session_memory(c));
    require(charged > held * 3 / 4 && charged <= held && !multi_session_memory(c),
            "registrations charged to their connection");
}

// An owner that finds no memory, or a connection that has moved on, while a registration is posted.
void owner(Server& s, bool stale) {
    Client c(-1);
    Request r({"WATCH", name(0), name(1)});
    auto* state = stage(s, c, r);
    require(state && state->shards.size() > 1, "several owners");
    multi_dispatch_started(c, state);
    if (stale) c.next_watch_generation();
    size_t refused = 0;
    for (int sid : state->shards) {
        allocation_failed = false;
        if (!stale) fail_new_after = 0;
        bool done = false;
        try {
            done = execute_watch_phase(*state, s.shard(sid));
        } catch (const std::bad_alloc&) {
        }
        fail_new_after = -1;
        refused += !done;
        if (!done) require(execute_watch_phase(*state, s.shard(sid)), "retry registers");
    }
    destroy_multi_state(state);
    std::printf("stale=%d refused_owner_turns=%zu pinned=%d\n", stale, refused, !c.safe_to_release());
    if (stale) require(clean(s, c), "an abandoned list registers nothing");
    else require(!refused && !c.safe_to_release(), "registration needs no owner memory");
    close(s, c);
    require(clean(s, c), "released");
}

// The connection closes while an owner still waits to register behind an undecided group.
void late(Server& s) {
    Client c(-1);
    const auto key = key_on(s, 0, "late-"), other = key_on(s, 1, "late-");
    {
        OpenGroup group(s, key, other);
        Request r({"WATCH", key});
        auto* add = stage(s, c, r);
        multi_dispatch_started(c, add);
        size_t waiting = 0;
        for (int sid : add->shards) waiting += !execute_watch_phase(*add, s.shard(sid));
        require(waiting == 1, "registration waits for the group");
        close(s, c);
        group.commit();
        for (int sid : add->shards)
            require(execute_watch_phase(*add, s.shard(sid)), "waiting turn ends");
        destroy_multi_state(add);
    }
    std::printf("pinned=%d\n", !c.safe_to_release());
    require(clean(s, c), "a closed connection keeps no registration");
}

// Staging the cleanup of a closing connection may fail. It must not lose the list.
void custody(Server& s) {
    unsigned refused = 0, lost = 0;
    for (int budget = 0;; ++budget) {
        Client c(-1);
        require(ask(s, c, {"WATCH", name(0), name(1)}) == "+OK\r\n", "registered");
        MultiExecState* state = nullptr;
        allocation_failed = false;
        fail_new_after = budget;
        try {
            state = multi_prepare_close(s, c, 0);
        } catch (const std::bad_alloc&) {
        }
        fail_new_after = -1;
        if (state) {
            multi_internal_dispatch_started(state);
            turns(s, state, nullptr, UINT64_MAX);
        }
        if (!allocation_failed) {
            require(state && clean(s, c), "cleanup staged");
            break;
        }
        ++refused;
        close(s, c);  // the next visit of the closing connection
        lost += !clean(s, c);
        if (lost) break;
    }
    std::printf("refused=%u lost=%u\n", refused, lost);
    require(refused && !lost, "a refused cleanup keeps its list");
}

// The last watcher leaves while a group's dirty mark for it is still open.
void orphan(Server& s) {
    Client c(-1);
    const auto key = key_on(s, 0, "orphan-"), other = key_on(s, 1, "orphan-");
    require(ask(s, c, {"WATCH", key}) == "+OK\r\n", "registered");
    OpenGroup group(s, key, other);
    require(group.state->watch_refs.load() == 1, "group defers one dirty mark");
    require(ask(s, c, {"UNWATCH"}) == "+OK\r\n", "UNWATCH");
    group.commit();
    const auto pins = group.state->watch_refs.load();
    std::printf("group_pins=%u\n", pins);
    require(!pins && clean(s, c), "no mark outlives its watchers");
}

// A dirty client aborts whatever else happens to the key: later writes must not visit it again.
void dirty(Server& s) {
    const auto key = key_on(s, 0, "dirty-"), other = key_on(s, 1, "dirty-");
    std::vector<std::unique_ptr<Client>> clients;
    for (int i = 0; i < 8; ++i) {
        clients.push_back(std::make_unique<Client>(-1));
        require(ask(s, *clients.back(), {"WATCH", key}) == "+OK\r\n", "registered");
    }
    put(s, 0, key);
    for (auto& c : clients) require(c->watch_dirty(), "first write marks every watcher");
    {
        OpenGroup group(s, key, other);
        const auto pins = group.state->watch_refs.load();
        group.commit();
        put(s, 0, key);
        std::printf("still_registered=%d group_pins=%u\n", s.shard(0).has_watches(), pins);
        require(!s.shard(0).has_watches() && !pins, "dirty watchers leave the registry");
    }
    for (auto& c : clients) {
        require(ask(s, *c, {"MULTI"}) == "+OK\r\n" && ask(s, *c, {"EXEC"}) == "*-1\r\n",
                "every EXEC aborts");
        require(c->safe_to_release(), "released");
    }
}

// EXEC names watched keys, keys of its commands and keys in both sets.
void exec(Server& s) {
    double cost[2];
    const size_t sizes[2] = {2000, 8000};
    for (int round : {0, 1}) {
        const size_t n = sizes[round];
        Client c(-1);
        require(ask(s, c, watch(n)) == "+OK\r\n" && ask(s, c, {"MULTI"}) == "+OK\r\n", "armed");
        // Every eighth key is read, the next one written, and a third command stays outside.
        for (size_t i = 0; i + 8 <= n; i += 8)
            for (auto args : {std::vector<std::string>{"GET", name(i)}, {"SET", name(i + 1), "v"},
                              {"SET", name(n + i), "v"}})
                require(ask(s, c, args) == "+QUEUED\r\n", "queued");
        Request r({"EXEC"});
        const double start = cpu_ms();
        auto* state = stage(s, c, r);
        cost[round] = cpu_ms() - start;
        size_t claims = 0, writes = 0;
        for (const auto& shard : state->claims)
            for (const auto& claim : shard) {
                ++claims;
                writes += claim.mode == TxnClaimMode::Write;
            }
        require(claims == n + n / 8 && writes == n / 8 * 2, "one claim per key, strongest mode");
        const auto reply = finish(s, c, r, state);
        require(reply.starts_with("*" + std::to_string(n / 8 * 3) + "\r\n") && clean(s, c),
                "EXEC commits and releases");
        release_records(s);
    }
    std::printf("db=%u prepare_ms=%.1f/%.1f ratio=%.1f\n", unsigned(s.cfg().databases), cost[0],
                cost[1], cost[1] / cost[0]);
    require(cost[1] < 8 * cost[0], "four times the keys cost about four times the work");
}

// The database is part of a key's identity. Names are binary and may be empty.
void overlap(Server& s) {
    Client c(-1), peer(-1);
    const auto key = name(1);
    for (uint8_t db : {0, 1})
        require(ask(s, c, {"WATCH", key, key, "", key}, db) == "+OK\r\n", "registered");
    require(ask(s, peer, {"WATCH", key, ""}, 1) == "+OK\r\n", "peer registered");
    require(multi_session_watch_size(c) == 4 && multi_session_watch_size(peer) == 2,
            "database and name identify a key");
    require(ask(s, c, {"UNWATCH"}) == "+OK\r\n" && c.safe_to_release() && !peer.safe_to_release(),
            "one client's release leaves the other's records");
    put(s, 0, key);
    require(!peer.watch_dirty(), "another database's key");
    put(s, 1, key);
    require(peer.watch_dirty() && !c.watch_dirty(), "the watched key");
    close(s, peer);
    require(clean(s, peer), "released");
}

// SWAPDB changes a watched key exactly when one of the two databases holds it.
void swap(Server& s) {
    const uint8_t a = 0, b = 1, c = 2;
    unsigned serial = 0;
    for (bool in_a : {false, true})
        for (bool in_b : {false, true}) {
            const auto key = name(100 + serial++);
            Client in_first(-1), in_second(-1), outside(-1);
            Client* clients[] = {&in_first, &in_second, &outside};
            if (in_a) put(s, a, key);
            if (in_b) put(s, b, key);
            for (uint8_t db : {a, b, c})
                require(ask(s, *clients[db], {"WATCH", key}, db) == "+OK\r\n", "registered");
            require(s.databases().swap(a, b), "swap");
            for (uint32_t i = 0; i < s.nshards(); ++i) s.shard(i).watch_database_swap(a, b);
            const bool changed = in_a || in_b;
            require(in_first.watch_dirty() == changed && in_second.watch_dirty() == changed &&
                        !outside.watch_dirty(),
                    "swap marks exactly the changed keys");
            // An unmarked watch now follows its database to the other namespace.
            if (!changed) {
                put(s, a, key);
                require(in_first.watch_dirty() && !in_second.watch_dirty(), "watch follows its database");
            }
            for (Client* client : clients) close(s, *client);
            require(clean(s, in_first) && in_second.safe_to_release() && outside.safe_to_release(),
                    "released");
        }
}

// Every way out returns all registrations and all memory.
void exits(Server& s) {
    using Script = std::vector<std::vector<std::string>>;
    const auto key = name(7);
    const struct {
        const char* what;
        Script script;
        const char* last;
        bool touched;
    } cases[] = {
        {"unwatch", {{"UNWATCH"}}, "+OK\r\n", false},
        {"discard", {{"MULTI"}, {"SET", key, "x"}, {"DISCARD"}}, "+OK\r\n", false},
        {"commit", {{"MULTI"}, {"SET", key, "x"}, {"EXEC"}}, "*1\r\n+OK\r\n", false},
        {"empty", {{"MULTI"}, {"EXEC"}}, "*0\r\n", false},
        {"null", {{"MULTI"}, {"SET", key, "x"}, {"EXEC"}}, "*-1\r\n", true},
        {"execabort", {{"MULTI"}, {"SET", key, "x"}, {"FLUSHALL"}, {"EXEC"}},
         "-EXECABORT Transaction discarded because of previous errors.\r\n", false},
        {"close", {}, "", false},
        {"close-multi", {{"MULTI"}, {"SET", key, "x"}}, "+QUEUED\r\n", false},
        {"reset", {}, "", true},
    };
    for (const auto& exit : cases)
        for (int round : {0, 1}) {
            const auto before = live();
            {
                Client c(-1);
                require(ask(s, c, {"WATCH", key, name(8), key}) == "+OK\r\n", "registered");
                if (exit.touched) put(s, 0, key);
                std::string reply;
                for (const auto& args : exit.script) reply = ask(s, c, args);
                require(reply == exit.last, exit.what);
                if (std::string_view(exit.what) == "reset") {
                    // RESET starts a new generation before the owners have dropped the old one.
                    auto* cleanup = multi_prepare_close(s, c, 0);
                    multi_internal_dispatch_started(cleanup);
                    c.next_watch_generation();
                    c.clear_watch_dirty();
                    put(s, 0, key);
                    turns(s, cleanup, nullptr, UINT64_MAX);
                    require(!c.watch_dirty() && ask(s, c, {"WATCH", key}) == "+OK\r\n",
                            "a new watch starts clean");
                }
                close(s, c);
                release_records(s);
                require(clean(s, c) && !multi_session_memory(c) && !multi_session_query_bytes(c),
                        exit.what);
            }
            // The first round may grow storage that the server keeps.
            if (round) require(live() <= before, "no memory left behind");
        }
}

auto snapshot(const Client& c) {
    const auto& m = *c.multi_session();
    return std::tuple{m.queue.size(),        m.queue.capacity(),       m.arena->bytes.size(),
                      m.arena->bytes.capacity(), m.arena->ranges.size(), m.arena->ranges.capacity(),
                      multi_session_query_bytes(c)};
}
void start(Server& s, Client& c) {
    require(multi_io(s, c, {"MULTI"}) == "+OK\r\n" &&
                multi_io(s, c, {"ECHO", "x"}) == "+QUEUED\r\n" &&
                multi_session_query_bytes(c) == 5 + 2 * sizeof(void*),
            "one command queued and charged");
}

// M.M16: maxmemory refuses the copy. `after` also sends commands that would be accepted.
void refuse(Server& s, bool after) {
    s.set_maxmemory_config(1, MaxmemoryPolicy::NoEviction, s.cfg().maxmemory_samples);
    unsigned changed = 0;
    for (std::string exit : {"DISCARD", "EXEC", "close"}) {
        Client c(-1);
        require(multi_io(s, c, {"WATCH", name(0)}) == "+OK\r\n", "registered");
        start(s, c);
        const auto before = snapshot(c);
        for (size_t i = 0; i < 64; ++i) {
            Request r({"SET", name(i), name(i)});
            MultiExecState* state = nullptr;
            require(multi_handle_io(s, c, r.op, 0, state) == MultiIoAction::LocalRejected &&
                        r.reply().starts_with("-OOM ") && !state && c.multi_session()->queue_error,
                    "refused for memory");
            if (after)
                require(multi_io(s, c, {"ECHO", name(i)}) == "+QUEUED\r\n", "answered as Redis does");
            changed += snapshot(c) != before;
        }
        const auto& arena = *c.multi_session()->arena;
        std::printf("%s arena=%zu/%zu ranges=%zu/%zu query=%lu changed=%u\n", exit.c_str(),
                    arena.bytes.size(), arena.bytes.capacity(), arena.ranges.size(),
                    arena.ranges.capacity(), multi_session_query_bytes(c), changed);
        if (exit != "close") {
            const auto reply = multi_io(s, c, {exit});
            require(exit == "EXEC" ? reply.starts_with("-EXECABORT ") : reply == "+OK\r\n", "exit");
        }
        close(s, c);
        require(clean(s, c) && !multi_session_query_bytes(c), "released");
    }
    require(!changed, "a refused command leaves arena, queue and charge alone");
}

// M.M16: the copy itself runs out of memory at each of its allocations.
void allocation(Server& s) {
    unsigned faults = 0, changed = 0;
    for (auto args : {std::vector<std::string>{"SELECT", "1"}, {"SET", name(1), name(2)}})
        for (int budget = 0;; ++budget) {
            Client c(-1);
            start(s, c);
            const auto before = snapshot(c);
            Request r(args);
            MultiExecState* state = nullptr;
            allocation_failed = false;
            fail_new_after = budget;
            const auto action = multi_handle_io(s, c, r.op, 0, state);
            fail_new_after = -1;
            require(action == MultiIoAction::LocalDone && !state, "answered by the IO");
            if (!allocation_failed) {
                require(r.reply() == "+QUEUED\r\n" && budget > 0, "faults end in success");
                close(s, c);
                break;
            }
            ++faults;
            require(c.multi_session()->queue_error && r.reply().starts_with("-ERR "), "refused");
            changed += snapshot(c) != before;
            require(c.multi_session()->queue.front().argv[1] == "x", "earlier command intact");
            close(s, c);
        }
    std::printf("faults=%u changed=%u\n", faults, changed);
    require(faults && !changed, "a failed copy leaves arena, queue, charge and database alone");
}
}

int main(int argc, char** argv) {
    require(argc == 3 || argc == 4, "case databases [keys]");
    require(command_registry_init(false), "command registry");
    Config cfg;
    cfg.shards = 16;
    cfg.databases = std::stoi(argv[2]);
    cfg.key_lb = cfg.client_lb = 0;
    cfg.save.clear();
    cfg.thread_mode = ThreadMode::Fused;
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "sixteen shards");
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server, cfg, error), "default ACL");
    const std::string_view test = argv[1];
    const size_t keys = argc == 4 ? std::stoul(argv[3]) : 256;
    if (test == "scale") scale(server, keys);
    else if (test == "charge") charge(server, keys);
    else if (test == "owner" || test == "stale") owner(server, test == "stale");
    else if (test == "late") late(server);
    else if (test == "custody") custody(server);
    else if (test == "orphan") orphan(server);
    else if (test == "dirty") dirty(server);
    else if (test == "exec") exec(server);
    else if (test == "overlap") overlap(server);
    else if (test == "swap") swap(server);
    else if (test == "exits") exits(server);
    else if (test == "refuse" || test == "aborted") refuse(server, test == "aborted");
    else if (test == "allocation") allocation(server);
    else require(false, "unknown case");
    release_records(server);
    std::printf("PASS %s\n", argv[1]);
}
