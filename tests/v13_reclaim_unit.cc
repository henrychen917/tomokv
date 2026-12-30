// Owner-side command and range tests. Count actual ListNode frees on each
// action, including the grace callback. No worker, listener or wall clock.
#include "src/core/server.h"
#include <cstdio>
#include <deque>

using namespace tomo;
namespace {
unsigned failures, checks, frees;
void need(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "fixture failed: %s\n", why);
        std::exit(2);
    }
}
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    ++checks;
    failures += !ok;
}
constexpr unsigned nodes = FlatStore::kMinCap;
constexpr uint8_t db = kSingleDatabase ? 0 : 7;
constexpr uint8_t sibling = 11;
const Slice key("resident", 8, db);
const auto hash = FlatStore::hash_key(key);

KvObj* put(FlatStore& s, KvObj* value) {
    need(value && s.insert(FlatStore::hash_key(value->key()), value) ==
                      FlatStore::InsertResult::Inserted, "insert");
    return value;
}
KvObj* list(FlatStore& s, Slice k, int64_t at = -1) {
    auto* value = new ListVal;
    for (unsigned i = 0; i < nodes; ++i) {
        auto* node = new ListNode;
        node->next = value->head;
        if (value->head) value->head->prev = node;
        else value->tail = node;
        value->head = node;
        value->node_allocation_bytes += good_size(sizeof(*node));
    }
    value->promote(CollectionEncoding::Deque, value->node_allocation_bytes);
    return put(s, kvobj_new_list(k, value, at));
}

template<class Store>
bool step(Store& s) {
    if constexpr (requires { s.reclaim_step(); }) return s.reclaim_step();
    return false; // the base has no owner turn after grace
}

struct Fixture {
    struct Item {
        void *owner, *payload;
        size_t aux;
        ReadLocalRetireSink::ReclaimFn call;
    };
    std::deque<Item> held;
    KvBlockCache cache;
    Shard shard;
    FlatStore& s = shard.store();
    Fixture(bool armed = false) {
        shard.set_cached_now_ms(1000);
        shard.set_notify_mask(NOTIFY_SAVE);
        if (armed) {
            need(s.prepare_read_local(), "prepare");
            s.configure_read_local(true, {this, [](void* ctx, void* owner, void* p, size_t n,
                                                   ReadLocalRetireSink::ReclaimFn fn) {
                static_cast<Fixture*>(ctx)->held.push_back({owner,p,n,fn});
            }, &cache});
        }
    }
    void command(const char* verb, const char* arg) {
        Op op;
        need(op.push_arg(Slice(verb, std::strlen(verb))) &&
             op.push_arg(Slice(arg, std::strlen(arg), db)), "argv");
        op.spec = command_lookup(op.cmd_name());
        op.hash = hash;
        op.physical_db = db;
        need(op.spec && op.spec->handler, "handler");
        op.spec->handler(shard, op);
        if (op.cmd_name().eq_icase("unlink"))
            need(std::string_view(op.reply.data(),op.reply.size()) == ":1\r\n", "UNLINK count");
    }
    bool one() {
        if (held.empty()) return step(s);
        auto item = held.front();
        held.pop_front();
        item.call(item.owner, item.payload, item.aux);
        return true;
    }
    void drain(unsigned limit = nodes * nodes) {
        bool bounded = true;
        for (unsigned i = 0; i < limit; ++i) {
            auto before = frees;
            const bool work = one();
            bounded &= frees - before <= 1;
            if (!work) {
                check(bounded, "one node at most per grace callback or owner step");
                return;
            }
        }
        need(false, "retirement did not converge");
    }
    ~Fixture() {
        while (!held.empty()) one();
        s.configure_read_local(false, {});
        cache.release_all();
    }
};

void individual(bool armed, std::string_view route) {
    Fixture f(armed);
    auto& s = f.s;
    auto* old = list(s, key, route == "expiry" ? 999 : -1);
    const size_t bytes = kvobj_size(old);
    const auto before = frees;
    if (route == "unlink") f.command("UNLINK", "resident");
    if (route == "overwrite") put(s, kvobj_new_int(key, 9));
    if (route == "expiry") need(!s.find(hash, key) && !s.size(), "expired");
    if (route == "eviction") {
        need(s.configure_maxmemory(true, 0, MaxmemoryPolicy::AllKeysRandom, 1), "eviction");
        // A sparse sample advances the fallback cursor. Demand an actual
        // eviction within one complete traversal, including the DB0 hash.
        unsigned removed = 0;
        for (auto left = s.capacity(); left && !removed;) {
            removed += s.evict_over_limit();
            left -= std::min<uint64_t>(left, FlatStore::kSampleProbeAttempts);
        }
        need(removed == 1 && !s.size(), "victim");
    }
    if (route == "collapse") {
        void *opaque = nullptr;
        need(s.atomic_prepare_plain(key, hash, 31, opaque), "prepare deletion");
        KvObj* tomb = nullptr;
        s.atomic_install_plain(hash, key, opaque, tomb, 42);
        s.atomic_finish_plain();
        s.atomic_sweep(UINT64_MAX, UINT64_MAX, 1);
        need(!s.atomic_pending_entries(), "collapse");
    }
    std::printf("individual %.*s armed=%d inline=%u\n", int(route.size()), route.data(),
                armed, frees - before);
    check(frees == before, "B.B29 logical deletion did not walk the list");
    if (armed) {
        need(!f.held.empty(), "grace held");
        check(s.accounted_bytes() >= s.object_bytes() + bytes,
              "B.B29 charge held during grace");
        need(static_cast<ListVal*>(old->external_ptr())->head, "old reader");
        need(!step(s) && frees == before, "no destruction before grace");
        while (!f.held.empty()) f.one();
        check(frees == before, "B.B29 grace only hands off list ownership");
    }
    check(s.accounted_bytes() >= s.object_bytes() + bytes, "B.B29 deferred bytes retained");
    const auto charged = s.accounted_bytes();
    f.drain();
    check(frees == before + nodes && charged >= bytes && s.accounted_bytes() == charged - bytes,
          "B.B29 every node released and debit refunded once");
}

void async(bool all, bool armed) {
    Fixture f(armed);
    auto& s = f.s;
    const auto prior = frees;
    if (!all && !kSingleDatabase)
        put(s, kvobj_new_int(Slice("resident", 8, sibling), 19));
    const auto other = s.size();
    const auto dirty = f.shard.save_changes();
    f.command(all ? "FLUSHALL" : "FLUSHDB", "ASYNC");
    check(f.shard.save_changes() == dirty, "L.D06 empty selected namespace stays clean");
    list(s, key);
    const Slice loan("loan", 4, db);
    std::string text(4096,'p');
    auto* old = put(s, kvobj_new_string(loan, Slice(text)));
    const char* ptr = old->str_data();
    s.borrow(ptr);
    for (unsigned i = 0; i < nodes; ++i) {
        auto k = std::to_string(i);
        put(s, kvobj_new_int(Slice(k.data(), k.size(), db), i, 2000));
    }
    const auto charge = s.accounted_bytes();
    f.command(all ? "FLUSHALL" : "FLUSHDB", "ASYNC");
    std::printf("async all=%d armed=%d inline=%u callbacks=%zu\n", all, armed,
                frees - prior, f.held.size());
    check(frees == prior && f.held.size() <= 1 && s.accounted_bytes() >= charge,
          "L.D02 ASYNC detaches before any per-key callback or refund");
    check(s.size() == other && !s.find_no_touch(hash,key) && s.expire_count() == 0 &&
          f.shard.published_size() == other && f.shard.save_changes() == dirty + 1,
          "M.M12 logical cut publishes exactly the selected change");
    put(s, kvobj_new_int(loan, 33, 3000));
    put(s, kvobj_new_int(key, 71));
    f.drain();
    const auto loan_charge = kvobj_size(old);
    const auto retained = s.accounted_bytes();
    need(!std::memcmp(ptr, text.data(), text.size()), "loan survived");
    s.unborrow(ptr);
    check(retained == s.accounted_bytes() + loan_charge && !s.outstanding_borrows() &&
          frees == prior + nodes, "L.D02 last loan release settles the old value");
    check(s.size() == other + 2 && s.find_no_touch(hash,key)->int_value() == 71 &&
          s.find_no_touch(FlatStore::hash_key(loan),loan)->int_value() == 33 &&
          s.expire_count() == 1, "M.M12 recreated keys and deadline survive");
    if (other) {
        const Slice k("resident", 8, sibling);
        need(s.find_no_touch(FlatStore::hash_key(k), k)->int_value() == 19, "other database");
    }
}

void range(bool abort) {
    Fixture f;
    auto& s = f.s;
    for (unsigned i = 0; !kSingleDatabase && i < nodes * nodes; ++i) {
        auto k = std::to_string(i);
        put(s, kvobj_new_int(Slice(k.data(), k.size(), sibling), i));
    }
    const auto other = s.size();
    put(s, kvobj_new_int(key, 5));
    std::atomic<uint64_t> epoch{10}, later{0};
    std::atomic<bool> cancelled{false}, wounded{false};
    std::atomic<uint32_t> refs{0}, later_refs{1};
    auto* r = s.atomic_install_flush(nullptr, db, &epoch, &cancelled, &refs, 42, 0);
    need(r && !s.atomic_flush_ready(r, 10, 10), "older cut registered");
    void* entry = nullptr;
    need(s.atomic_prepare_transaction(key,hash,99,&later,&later_refs,&wounded,nullptr,entry),
         "post-cut write");
    auto* value = kvobj_new_int(key, 8);
    need(s.atomic_admit(key,value), "post-cut admission");
    s.atomic_install_transaction(hash,key,entry,value);
    s.atomic_finish_plain();
    need(s.atomic_resolve(hash,key,9)->int_value()==5 && !s.atomic_resolve(hash,key,10),
         "older version pinned across namespace cut");
    need(s.atomic_flush_ready(r,11,10) && s.atomic_flush_has_post(*r), "armed suffix");
    auto work = atomic_flush_counters.slow_work.load();
    need(s.atomic_flush_erase(*r), "range detachment");
    work = atomic_flush_counters.slow_work.load() - work;
    std::printf("range siblings=%u abort=%d work=%llu\n", other,abort,(unsigned long long)work);
    check(work < nodes, "M.M12 one post occurrence does not visit the physical keyspace");
    s.atomic_flush_release(r);
    if (abort) wounded.store(true); else later.store(11);
    s.atomic_sweep(UINT64_MAX,UINT64_MAX,1);
    f.drain();
    auto* found = s.find_no_touch(hash,key);
    check(!refs && s.size()==other+!abort && (abort ? !found : found && found->int_value()==8),
          "M.M12 post decision restores absence or keeps post value");
    s.atomic_shutdown_release_records();
}
} // namespace

extern "C" void __real__ZdlPvm(void*, size_t);
extern "C" void __wrap__ZdlPvm(void* p, size_t n) {
    if (n == sizeof(ListNode)) ++frees;
    __real__ZdlPvm(p,n);
}

int main() {
    need(command_registry_init(false), "registry");
    for (bool armed : {false,true}) {
        for (auto name : {"unlink","overwrite","expiry","eviction","collapse"})
            individual(armed,name);
        for (bool all : {false,true}) async(all,armed);
    }
    for (bool abort : {false,true}) range(abort);
    std::printf("%u/%u passed\n",checks-failures,checks);
    return failures != 0;
}
