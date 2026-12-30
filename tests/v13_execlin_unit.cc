// Count real owner walks. No worker, listener or timing oracle.
#include <cstdint>
struct Walks {
    uint64_t claim, order, reuse, touch, resolve, pending, cancel, validate, pin;
};
static Walks probes;
#define TOMO_EXECLIN_VISIT(walk) (++::probes.walk)
#define main survivors_unused_main
#include "tests/atomic_survivors_unit.cc"
#undef main
#include "v13_children_owner.h"

namespace {
using Args = std::vector<std::string>;
bool linear = true;
void report(const char* verb, unsigned n) {
    auto [c,o,r,t,v,p,a,s,i] = probes;
    std::printf("%s %u %lu %lu %lu %lu %lu %lu %lu %lu %lu\n",verb,n,c,o,r,t,v,p,a,s,i);
    std::fflush(stdout);
    linear &= std::max({c,o,r,t,v,p,a,s,i}) <= 32*n;
}

void claims(Server& server, const Args& keys, bool script) {
    Request request({"MSETNX"});
    ScatterState state{};
    ShardGroup group{};
    group.shard = 0;
    state.groups = &group;
    state.nsub = 1;
    state.kind = script ? Kind::Script : Kind::Msetnx;
    state.server = &server;
    std::vector<KeyRef> refs;
    for (const auto& k : keys) {
        auto key = slice(k);
        refs.push_back({FlatStore::hash_key(key),request.op.argc(),0});
        require(request.op.push_arg(key), "claim arg");
    }
    state.keys = refs.data();
    state.key_count = refs.size();
    probes = {};
    require(script ? script_group_prepare(state, server, 0, request.op)
                   : (state.atomic_write = true, txn_group_prepare(state,server,0,nullptr)),
            "attempt");
    auto* attempt = state.group_attempt();
    require(attempt && txn_group_arrive(state,server.shard(0),request.op), "build claims");
    const bool capped = !script && keys.size() > kTxnClaimsPerShard;
    auto& list = capped ? attempt->retire_claims[0] : attempt->claims[0];
    require(list.size() == keys.size(), "exact claim count");
    for (unsigned j = 0; j < keys.size(); ++j)
        require(list[j].key.slice().key_eq(slice(keys[j])) && list[j].mode == TxnClaimMode::Write,
                "first position and mode");
    report(script ? "SCRIPT" : "GROUP",keys.size());
    delete attempt;
}

// A one-key grant forces returns at every boundary. Exercise repeated keys
// and both stages of MSETNX before reading and erasing the private versions.
void sliced(Server& server, bool cross) {
    Args set{"MSETNX"}, read{"MGET"}, exists{"EXISTS"}, del{"DEL"};
    std::string expected = "*4\r\n:1\r\n*32\r\n";
    for (unsigned i = 0; i < 32; ++i) {
        const auto key = key_on(server, cross ? i%2 : 0, ("part"+std::to_string(i)+":").c_str());
        set.insert(set.end(),{key,"v"});
        read.push_back(key);
        expected += "$1\r\nv\r\n";
        exists.push_back(key);
        del.push_back(key);
        del.push_back(key);
    }
    PublishedExec exec(server, {set,read,exists,del});
    slices::threshold = 1;
    slices::Grant grant(1);
    bool partial = false, erase = false;
    for (unsigned turn = 0; turn < 1000; ++turn) {
        exec.step();
        if (std::find(exec.done.begin(),exec.done.end(),false) == exec.done.end()) break;
        for (size_t i = 0; i < exec.tasks.size(); ++i) {
            if (exec.done[i]) continue;
            const auto sid = exec.tasks[i].shard;
            const auto& node = exec.state->owner_retries[exec.state->slot(sid)];
            if (!node.key_cursor) continue;
            partial |= node.key_phase == 1 && server.shard(sid).store().atomic_live_records();
            erase |= node.key_phase == 2;
            require(server.shard(sid).store().atomic_read_origin_conn_id() == 0, "overlay leaked");
        }
    }
    require(partial && (cross || erase), "owner returned inside private installation and erase");
    require(exec.finish() == expected+":32\r\n:32\r\n","sliced read and erase");
    slices::threshold = 0;
}

// The sliced local path bypasses the whole-command handler. The last
// deletion must still invalidate another client's WATCH, even on a repeat.
void watched_erase(Server& server) {
    Args del{"UNLINK"};
    for (unsigned i = 0; i < 16; ++i)
        del.push_back(key_on(server, 0, ("watched"+std::to_string(i)+":").c_str()));
    const auto key = del.back();
    del.push_back(key);
    require(local(server,{"SET",key,"v"}) == "+OK\r\n","watched seed");
    Client watcher(-1), writer(-1);
    watcher.set_id(718);
    writer.set_id(719);
    require(multi_io(server,watcher,{"WATCH",key}) == "+OK\r\n","watch tail");
    slices::threshold = 1;
    slices::Grant grant(1);
    require(multi_io(server,writer,{"MULTI"}) == "+OK\r\n" &&
            multi_io(server,writer,del) == "+QUEUED\r\n" &&
            multi_io(server,writer,{"EXEC"}) == "*1\r\n:1\r\n","one watched erase");
    slices::threshold = 0;
    require(multi_io(server,watcher,{"MULTI"}) == "+OK\r\n" &&
            multi_io(server,watcher,{"GET",key}) == "+QUEUED\r\n" &&
            multi_io(server,watcher,{"EXEC"}) == "*-1\r\n","sliced UNLINK invalidates WATCH");
}

// A retained version per argument. Exercise the callbacks used by cancellation,
// group placement, script validation, and MGET/EXISTS with a pending list.
void retained(FlatStore& store, const Args& keys) {
    for (const auto& k : keys) {
        auto key = slice(k);
        const auto hash = FlatStore::hash_key(key);
        void* entry = nullptr;
        KvObj* value = nullptr;
        require(store.atomic_prepare_plain(key, hash, 90, entry), "prepare pending");
        require(!store.atomic_install_plain(hash, key, entry, value, 1), "install pending");
    }
    store.atomic_clear_read_epoch();
    probes = {};
    for (const auto& k : keys) {
        auto key = slice(k);
        auto hash = FlatStore::hash_key(key);
        unsigned seen = 0;
        store.atomic_visit_key_groups(hash,key,[&](auto&) { ++seen; });
        store.atomic_visit_unit_records(hash,key,false,[&](auto&) { ++seen; });
        require(seen == 2 && store.atomic_has_record(hash,key), "one hit per visitor");
        require(!store.atomic_script_changed(hash,key,1), "no newer version");
        require(!store.atomic_resolve(hash,key,1), "visible tombstone");
    }
    report("RETAINED",keys.size());
    require(probes.pending && probes.validate && probes.cancel && probes.resolve && probes.touch,
            "pending walks armed");
    store.atomic_shutdown_release_records();
}

// Two runs of the same connection and identical full hashes. A prefix
// collapse must repair the endpoints before the oldest entry is recycled.
void runs(FlatStore& store) {
    std::atomic<uint64_t> first{0}, second{0};
    std::atomic<bool> aborted{false};
    std::atomic<uint32_t> refs{24};
    const auto hash = FlatStore::hash_key(Slice("collision"));
    for (unsigned i = 0; i < 24; ++i) {
        auto name = "collision"+std::to_string(i);
        Slice key = slice(name);
        void* entry = nullptr;
        KvObj* value = nullptr;
        require(store.atomic_prepare_transaction(key,hash,717,i<12 ? &first : &second,
                                                 &refs,&aborted,nullptr,entry), "run prepare");
        require(!store.atomic_install_transaction(hash,key,entry,value), "run install");
    }
    auto foreign = [&] {
        return store.atomic_has_foreign_unit_undecided(717,[&](const AtomicEntry& e) {
            return e.group_epoch == &second;
        });
    };
    require(foreign(), "older undecided run visible");
    require(store.atomic_reuses_transaction(hash,Slice("collision2"),&first,&aborted) &&
            !store.atomic_reuses_transaction(hash,Slice("collision2"),&second,&aborted) &&
            !store.atomic_has_record(hash,Slice("collision")), "full hash collision");
    first.store(1);
    for (unsigned i = 0; i < 12; ++i) {
        require(store.atomic_sweep(UINT64_MAX,UINT64_MAX,1) && !foreign(), "partial collapse");
        require(refs.load() == 23-i, "one record released");
    }
    second.store(2);
    store.atomic_shutdown_release_records();
    require(!refs.load(),"runs drained");
}

// Build the lazy index from real groups, including a duplicate inside the
// first record. A lower ticket on the same key beyond an undecided record
// prevents the prefix from collapsing. Disjoint inversions need no rollback.
void group_tickets(Server& server, bool overlap) {
    auto& store = server.shard(0).store();
    const auto peer = key_on(server,1,"other");
    const auto a = key_on(server,0,"first");
    std::vector<std::unique_ptr<ScatterRun>> groups;
    for (unsigned i = 0; i <= AtomicKeyIndex::kInline; ++i) {
        const auto stem = "distinct-" + std::to_string(i) + "-";
        const auto key = !i || (overlap && i == AtomicKeyIndex::kInline)
                         ? a : key_on(server,0,stem.c_str());
        Args args{"MSET",key,"first",peer,"other"};
        if (!i) args.insert(args.end(), {key, "winner"});
        groups.emplace_back(std::make_unique<ScatterRun>(server,std::move(args)));
        auto& g = *groups.back();
        g.state->origin_conn_id = i + 101;
        require(xshard_execute(Task{&g.client,0,0,g.state},server.shard(0),g.request.op,
                               server.worker_of_shard(0)) == ScatterTaskResult::Complete,
                "install lazy-index group");
    }
    const auto n = groups.size();
    const auto* pending = FlatStoreRegressionTest::pending(store);
    require(pending && pending->live == n, "each group kept one record");
    const auto* index = reinterpret_cast<const AtomicKeyIndex*>(pending->census_reserved[0]);
    require(index && index->valid && index->nodes == n+1, "backfilled grouped index with duplicate");
    for (size_t i = n; i-- > 0;)
        if (i != 1) server.atomic_commit_group(groups[i]->state->epoch);
    require(store.atomic_sweep(UINT64_MAX,UINT64_MAX,1) == unsigned(!overlap),
            "exact ticket test across undecided boundary");
    require(index->valid && index->nodes == (overlap ? n+1 : n-1), "ordered partial unlink");
    server.atomic_commit_group(groups[1]->state->epoch);
    require(store.atomic_sweep(UINT64_MAX,UINT64_MAX,UINT32_MAX) &&
                !store.atomic_pending_entries() && !index->nodes,
            "drain grouped index");
    require(local(server,{"GET",a}) == "$6\r\nwinner\r\n","ticket winner and duplicate ordering");
}

void run(Server& server, unsigned n) {
    Args keys;
    for (unsigned i = 0; keys.size() < n; ++i) {
        auto k = "wide:" + std::to_string(i);
        if (!sid(server,k)) keys.push_back(k);
    }
    claims(server,keys,false);
    claims(server,keys,true);
    auto& store = server.shard(0).store();
    retained(store,keys);
    probes = {};
    for (const auto& k : keys)
        require(store.atomic_script_pin(FlatStore::hash_key(slice(k)),slice(k)), "pin");
    for (const auto& k : keys)
        store.atomic_script_unpin(FlatStore::hash_key(slice(k)),slice(k));
    require(!store.atomic_has_script_pins() && (n == 1 || probes.pin), "pin walk armed");
    report("PIN",n);
    for (std::string verb : {"MSETNX","MSET","MGET","EXISTS","DEL","UNLINK","SUNIONSTORE"}) {
        Args args{verb};
        if (verb == "SUNIONSTORE") args.push_back(keys.front());
        for (const auto& k : keys) {
            args.push_back(k);
            if (verb == "MSET" || verb == "MSETNX") args.push_back("v");
            if (verb == "UNLINK") require(local(server,{"SET",k,"v"}) == "+OK\r\n","seed");
        }
        Client c(-1);
        c.set_id(717);
        require(multi_io(server,c,{"MULTI"}) == "+OK\r\n","begin");
        require(multi_io(server,c,args) == "+QUEUED\r\n","queue");
        probes = {};
        auto reply = multi_io(server,c,{"EXEC"});
        report(verb.c_str(),n);
        std::string expected = "*1\r\n";
        if (verb == "MGET") {
            expected += "*" + std::to_string(n) + "\r\n";
            for (unsigned i=0; i<n; ++i) expected += "$1\r\nv\r\n";
        } else if (verb == "MSET") expected += "+OK\r\n";
        else expected += ":" + std::to_string(verb == "MSETNX" ? 1 :
                                            verb == "SUNIONSTORE" ? 0 : n) + "\r\n";
        require(reply == expected,"EXEC reply");
        if (verb == "DEL" && n > 1)
            require(probes.order && probes.reuse && probes.touch && probes.resolve,"walks armed");
    }
}
}

int main() {
    require(command_registry_init(false), "registry");
    Config cfg;
    cfg.shards = cfg.databases = 16;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.save.clear();
    Server server;
    require(server.prepare_boot(cfg) && server.init(cfg), "owner state");
    g_hash_seed = 20261222;
    command_bind_server(&server);
    std::string error;
    require(acl_initialize(server,cfg,error),"ACL");
    std::puts("verb n claim order reuse touch resolve pending cancel validate pin");
    for (auto n : {1,2,8,64,5000,20000}) run(server,n);
    runs(server.shard(0).store());
    group_tickets(server, false);
    group_tickets(server, true);
    for (unsigned i = 0; i < server.nthreads(); ++i)
        require(server.thread(i).init_task_inbox_local_fused(), "inbox");
    sliced(server,false);
    sliced(server,true);
    watched_erase(server);
    require(linear,"bounded visits per distinct key");
    std::puts("PASS wide owner walks and sliced EXEC");
}
