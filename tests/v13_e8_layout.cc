// Exercise the deterministic size rule, allocation classes and command handlers.
#include "v13_local_fixture.h"
#include "v13_e8_overwrite.h"
#include "v13_e8_fit_fixture.h"
#include "src/net/zc_calibrate.h"
#include "src/cmd/string_append.h"

using namespace data_test;
namespace {
using Policy = MaxmemoryPolicy;
struct Cache {
    KvBlockCache blocks;
    void arm(FlatStore& s) {
        require(s.prepare_read_local(), "RL sidecar");
        s.configure_read_local(true, {nullptr,
            [](void*, void* owner, void* p, size_t n, ReadLocalRetireSink::ReclaimFn reclaim) {
                reclaim(owner, p, n);
            }, &blocks});
        require(s.read_local_enabled(), "RL armed");
    }
    ~Cache() { blocks.release_all(); }
};

using fit_fixture::usable;

void classes(Results& out) {
    for (bool quota : {false, true}) for (bool ttl : {false, true}) {
        FlatStore s;
        require(s.configure_maxmemory(quota, UINT64_MAX, Policy::AllKeysLru, 1), "quota");
        bool ok = true;
        for (uint32_t k : {0u, 1u, 8u, 9u, 12u, 254u, 255u, 4096u})
            for (uint32_t ns = 0; ns <= !kSingleDatabase; ++ns) {
                std::string bytes(k, 'k');
                const Slice key(bytes.data(), k, ns);
                const size_t h = sizeof(KvObj) + k + (ns || k >= 255 ? 4 : 0) + (ttl ? 8 : 0);
                const auto ext = usable(h + sizeof(void*));
                for (uint32_t n = 1; n <= 4096; ++n) {
                    const bool prefix = fit_fixture::fits(n);
                    ok &= string_embeds(n) == prefix;
                    if (n != 1 && n != 4096 && usable(n) == usable(n-1) &&
                        usable(h+n) == usable(h+n-1) && usable(n) == usable(n+1) &&
                        usable(h+n) == usable(h+n+1)) continue;
                    std::string v(n,'v');
                    for (bool atomic : {false, true}) {
                        auto* o = s.make_set_string(key, Slice(v), -1, ttl, atomic);
                        require(o && o->key().key_eq(key), "positional key");
                        ok &= o->encoding() == (prefix ? Enc::Raw : Enc::Extern) &&
                              o->has_ttl_slot() == ttl && o->vlen == n &&
                              !std::memcmp(o->str_data(),v.data(),n) &&
                              kvobj_size(o) == (prefix ? usable(h+n) : ext + usable(n));
                        kvobj_free(o);
                    }
                }
            }
        out.check(ok, std::string("actual nallocx edges and atomic candidates ") +
                      (ttl ? "TTL " : "persistent ") + (quota ? "quota" : "off"));
    }
}

void headers(Results& out, bool armed) {
    Cache cache;
    Fixture f;
    auto& s = f.store;
    if (armed) cache.arm(s);
    require(s.configure_maxmemory(true, UINT64_MAX, Policy::AllKeysLru, 1), "LRU");
    bool embedded = false, external = false, held = true, edges = true;
    const std::string path = armed ? " armed" : " owner";
    for (unsigned k : {1u, 9u}) {
        const std::string key(k,'k');
        const Slice id(key);
        const size_t h = sizeof(KvObj) + k;
        for (uint32_t n : {1u, 192u, 255u, 256u, 1023u, 1024u, 1025u}) {
            const std::string v(n, 'v');
            const auto hash = FlatStore::hash_key(id);
            require(f.call({"SET",key,v}) == "+OK\r\n", "set");
            const auto* first = f.lookup(id);
            require(first && !first->has_ttl_slot(), "persistent");
            const auto* data = first->str_data();
            s.borrow(data);
            require(s.set_expire(hash,id,10000) == FlatStore::TtlResult::Updated, "deadline");
            const auto* next = f.lookup(id);
            require(next && next != first && next->has_ttl_slot(), "immutable TTL header");
            const bool a = first->encoding() == Enc::Raw, b = next->encoding() == Enc::Raw;
            embedded |= a && b;
            external |= !a && !b;
            held &= !first->has_ttl_slot() && !std::memcmp(data, v.data(), n) &&
                    next->expire_at_ms() == 10000 && !std::memcmp(next->str_data(), v.data(), n);
            edges &= a == fit_fixture::fits(n) && b == a;
            s.unborrow(data);
            require(s.erase(hash,id), "erase");
        }
    }
    out.check(embedded && external && held && edges, "borrowed reheader across the inline boundary"+path);
    require(f.call({"SET","a",std::string(95,'b')}) == "+OK\r\n", "append seed");
    bool ok = f.call({"APPEND","a",std::string(55,'c')}) == ":150\r\n" &&
              f.lookup(Slice("a"))->encoding() == Enc::Extern;  // OBJECT ENCODING says raw, as in Redis
    std::string expected = std::string(95,'b')+std::string(55,'c')+std::string(8193,'d');
    ok &= f.call({"APPEND","a",std::string(8193,'d')}) == ":8343\r\n";
    const auto* o = f.lookup(Slice("a"));
    require(o && o->vlen == expected.size(), "append bytes");
    ok &= o->encoding() == Enc::Extern && !std::memcmp(o->str_data(),expected.data(),o->vlen);
    ok &= store_appended_string(f.sh, Slice("a"), FlatStore::hash_key(Slice("a")), *o,
                                Slice("",UINT32_MAX), Slice("x"), false) == XshardStringStoreResult::Oom;
    out.check(ok, "APPEND final allocation, oversize and overflow"+path);
    out.check(f.call({"SET","i","42"}) == "+OK\r\n" && f.lookup(Slice("i"))->is_int() &&
              f.call({"SET","e",""}) == "+OK\r\n" && f.lookup(Slice("e"))->encoding() == Enc::Raw &&
              f.call({"SETBIT","e","0","1"}) == ":0\r\n" &&
              f.lookup(Slice("e"))->encoding() == Enc::Extern, "integer, empty and special raw"+path);
}

void loans(Results& out) {
    Fixture f;
    const Slice k("k");
    const auto hash = FlatStore::hash_key(k);
    auto& s = f.store;
    for (uint32_t z : {1024u,1280u,1536u,1792u,2048u,8192u}) {
        bool ok = true;
        for (uint32_t n : {z-1,z,z+1}) {
            const std::string bytes(n,'v');
            auto* first = s.make_set_string(k,Slice(bytes));
            require(first && s.insert(hash,first) == FlatStore::InsertResult::Inserted,"Z seed");
            const char* data = first->str_data();
            s.borrow(data);
            zc::Generation gen;
            uint64_t ticks = 0;
            auto receipt = [&](int64_t request) {
                return zc::prepare(request, [&](zc::Receipt& r) { r.effective = z; },
                                   [&] { return ++ticks; });
            };
            ok &= gen.apply(receipt(z), false) && gen.lend(n) == (n >= z) && !ticks;
            require(s.set_expire(hash, k, 2000) == FlatStore::TtlResult::Updated, "loan TTL");
            auto* next = f.lookup(k);
            require(next && next != first && next->vlen == n, "loan replacement");
            ok &= gen.apply(receipt(-1), true) && gen.lend(next->vlen) == (n >= z) &&
                  !gen.lend(n,true) && !gen.lend(n,false,true) && ticks == 2 &&
                  !gen.apply(receipt(0), true) && !gen.lend(n) &&
                  !std::memcmp(data,bytes.data(),n) && !std::memcmp(next->str_data(),data,n);
            s.unborrow(data);
            ok &= gen.apply(receipt(0), false) && !gen.lend(n) && gen.number == 3 && ticks == 2;
            require(s.erase(hash,k), "loan erase");
        }
        out.check(ok,"fixed / injected auto / drain / off across TTL at Z +/- 1 " + std::to_string(z));
    }
}

void routes(Results& out) {
    const prebuild::Cost win{100,60,20,1}, tie{100,60,20,20}, loss{100,60,50,1};
    const Slice key("k");
    const size_t header = usable(sizeof(KvObj)+1+sizeof(void*));
    // Replace the complete table. Neither missing evidence nor an explicit
    // loss above the former boundary may fall back to the startup seed.
    const auto seed = prebuild::routes;
    prebuild::Route receipt{};
    for (uint32_t n : {8191u,8192u,8193u}) {
        Fixture f;
        Args args{"SET","k",std::string(n,'v')};
        Request req(args);
        const auto* spec = req.op.spec;
        auto falls_back = [&](uint32_t producer, uint32_t owner) {
            l4prebuild_prepare_set(req.op, producer, owner);
            bool ok = req.op.spec == spec && !req.op.zc_ptr;
            if (!ok) l4prebuild_discard_set(req.op);
            return ok;
        };
        prebuild::routes = seed;
        bool ok = falls_back(1,1);
        Request initial(args);
        l4prebuild_prepare_set(initial.op,1,2);
        ok &= initial.op.has_prebuilt_set() == (n > 8192);
        l4prebuild_discard_set(initial.op);
        prebuild::routes = {};
        ok &= !l4prebuild_policy(n) && falls_back(1,2);
        receipt = {1,2,header,usable(n),win,win,loss};
        prebuild::routes = {&receipt,1};
        ok &= !l4prebuild_policy(n) && falls_back(1,2);
        receipt.refused = win;
        receipt.overwrite = tie;
        ok &= falls_back(1,2);
        receipt.overwrite = win;
        receipt.header = usable(header+1);
        ok &= falls_back(1,2);
        receipt.header = header;
        ok &= l4prebuild_policy(n);
        ok &= falls_back(2,2) && falls_back(2,1);
        req.run(f.sh);
        require(req.reply() == "+OK\r\n", "owner SET");
        const auto* owner = f.lookup(key);
        require(owner && owner->encoding() == Enc::Extern, "owner external");
        const auto* old_data = owner->str_data();
        f.store.borrow(old_data);
        args[2].assign(n,'w');
        Request remote(args);
        l4prebuild_prepare_set(remote.op,1,2);
        require(remote.op.zc_ptr && remote.op.spec != spec, "producer SET");
        std::thread worker([&] { remote.run(f.sh); });
        worker.join();
        auto* replacement = f.lookup(key);
        ok &= remote.reply() == "+OK\r\n" && !remote.op.zc_ptr && replacement && replacement != owner &&
              replacement->encoding() == Enc::Extern && replacement->vlen == n &&
              !std::memcmp(replacement->str_data(),args[2].data(),n) && old_data[0] == 'v';
        f.store.unborrow(old_data);
        Request discard(args);
        l4prebuild_prepare_set(discard.op,1,2);
        require(discard.op.zc_ptr, "refused post");
        l4prebuild_discard_set(discard.op);
        ok &= !discard.op.zc_ptr;
        Fixture refusal;
        require(refusal.store.configure_maxmemory(true,0,Policy::NoEviction,1), "refusal quota");
        Request denied(args);
        l4prebuild_prepare_set(denied.op,1,2);
        require(denied.op.zc_ptr, "admission candidate");
        std::thread reject([&] { denied.run(refusal.sh); });
        reject.join();
        ok &= denied.reply().starts_with("-OOM") && !denied.op.zc_ptr && !refusal.store.size();
        out.check(ok,"SET owner, priced route, overwrite, remote refusal " + std::to_string(n));
    }
    bool ok = true;
    for (const Args& args : {Args{"SET","k","x"},Args{"SET","k","42"},
                             Args{"SET","k",std::string(8193,'x'),"KEEPTTL"}}) {
        receipt = {1,2,header,usable(args[2].size()),win,win,win};
        Request req(args);
        l4prebuild_prepare_set(req.op,1,2);
        ok &= !req.op.zc_ptr;
        l4prebuild_discard_set(req.op);
    }
    prebuild::routes = seed;
    out.check(ok,"unpriced TTL, embedded and integer use owner");
}
} // namespace

namespace tomo {
struct FlatStoreRegressionTest {
    static void victims(Results& out, bool armed, bool lfu) {
        Cache cache;
        FlatStore s(FlatStore::kMinCap);
        if (armed) cache.arm(s);
        require(s.configure_maxmemory(true,UINT64_MAX,
            lfu ? Policy::AllKeysLfu : Policy::AllKeysLru,2), "sample policy");
        for (const auto key : {Slice("a"), Slice("b")}) {
            auto* value = s.make_set_string(key,Slice("v"));
            require(value && s.insert(FlatStore::hash_key(key),value) == FlatStore::InsertResult::Inserted,
                    "victim seed");
        }
        // Require two different live keys in the actual sample, then replay
        // those precise draws with reversed hot and cold assignments.
        for (size_t seed = 1; seed <= s.capacity(); ++seed) {
            s.random_state_ = seed;
            s.sample_cursor_ = 0;
            auto* a = s.random_allkeys_candidate();
            s.next_random();
            auto* b = s.random_allkeys_candidate();
            if (!a || !b || a == b) continue;
            bool ok = true;
            int64_t now = 1000;
            for (bool flip : {false,true}) {
                if (flip) std::swap(a,b);
                if (lfu) {
                    a->set_eviction_meta(5);
                    b->set_eviction_meta(9);
                } else {
                    s.set_cached_now_ms(now += 1000);
                    s.touch(b);
                }
                const uint8_t before[] = {a->eviction_meta(), b->eviction_meta()};
                s.random_state_ = seed;
                s.sample_cursor_ = 0;
                ok &= s.choose_victim({}) == a && a->eviction_meta() == before[0] - lfu &&
                      b->eviction_meta() == before[1] - lfu;
            }
            out.check(ok, std::string("both victim orders ") + (lfu ? "LFU aging" : "LRU") +
                            (armed ? " armed" : " owner"));
            return;
        }
        require(false, "two real candidates in one sample");
    }
};
}
int main() {
    require(command_registry_init(false,true,true),"registry");
    Results out;
    classes(out);
    for (uint32_t n : {1u,193u})
        out.check(e8_same_class(n), "SET replaces special raw then reuses same class " + std::to_string(n));
    for (bool armed : {false,true}) {
        headers(out,armed);
        for (bool lfu : {false,true}) FlatStoreRegressionTest::victims(out,armed,lfu);
    }
    loans(out);
    routes(out);
    return out.finish();
}
