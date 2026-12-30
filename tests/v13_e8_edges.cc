// Direct store callers have no ExLoop tenure or TLS guard.
#include "src/store/flatstore.h"
#include <cstdio>
#include <string>
#include <vector>

using namespace tomo;
namespace {
struct Retired {
    void *owner, *value;
    size_t size;
    ReadLocalRetireSink::ReclaimFn reclaim;
};
struct Pending {
    KvBlockCache blocks;
    std::vector<Retired> held;
    void arm(FlatStore& s) {
        if (!s.prepare_read_local()) std::abort();
        s.configure_read_local(true, {this, [](void* ctx, void* owner, void* value, size_t size,
                                               ReadLocalRetireSink::ReclaimFn reclaim) {
            static_cast<Pending*>(ctx)->held.push_back({owner, value, size, reclaim});
        }, &blocks});
    }
    void drain() {
        for (auto r : held) r.reclaim(r.owner, r.value, r.size);
        held.clear();
        blocks.release_all();
    }
    ~Pending() { if (!held.empty()) std::abort(); }
};
}
int main() {
    Pending q;
    FlatStore s;
    q.arm(s);
    Slice key("aligned1");
    const auto hash = FlatStore::hash_key(key);
    auto* first = kvobj_new_int(key, 7, INT64_MAX);
    if (!first || !first->int_word_aligned() || word_publish_suppressed ||
        s.insert(hash,first) != FlatStore::InsertResult::Inserted) std::abort();
    const auto capture = s.read_local_prefetch_capture(hash,key);
    if (capture.object != first) std::abort();
    const auto flags = first->read_local_flags();
    const bool integer = s.try_publish_int(hash, first, 9) == FlatStore::OverwriteResult::NotPossible &&
                         first->read_local_int_value(flags) == 7;
    const bool ttl = s.set_expire(hash,key,INT64_MAX-1) == FlatStore::TtlResult::Updated &&
                     first->read_local_expire_at_ms(flags) == INT64_MAX &&
                     s.find_no_touch(hash,key) != first && q.held.size() == 1;
    std::printf("armed direct caller integer=%d deadline=%d retained=%zu\n", integer, ttl, q.held.size());
    q.drain();
    return !(integer && ttl);
}
