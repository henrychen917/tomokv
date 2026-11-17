// A bounded serverless instruction-count experiment, not a server/load generator.
// Baseline below is the revision-2 FlatStore helper, frozen for paired comparison.
#define TOMO_STORE_REGRESSION_TEST
#include "src/store/flatstore.h"
#include <array>
#include <string>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>
namespace tomo {
struct FlatStoreRegressionTest {
static uint32_t baseline(const FlatStore& store, uint64_t h, Slice key, unsigned stage, bool write,
                            uint32_t replacement_length, uint64_t& lines, uint64_t& writes) {
        uint32_t matches = 0;
        for (int t = 0; t < 2; ++t) {
            if (!store.tab_[t]) continue;
            uint32_t i = store.slot_start(t, h);
            for (uint32_t probe = 0; probe < std::min(8u, store.cap_[t]); ++probe) {
                const uint64_t word = store.tab_[t][i];
                if (!word) break;
                KvObj* o = store.ptr_of(word);
                if (o && store.tag_of_word(word) == store.tag_of(h)) {
                    ++matches;
                    if (stage == 1) {
                        __builtin_prefetch(o, 0, 3);
                        __builtin_prefetch(reinterpret_cast<const void*>(
                            reinterpret_cast<uintptr_t>(o) + 64), 0, 3);
                    } else if (o->is_type(Type::String) && o->encoding() != Enc::Int) {
                        // Tag collisions are live objects too. Key verification is needed only
                        // for write intent; ordinary reads remain harmless speculative hints.
                        const bool intent = write && !store.read_local_enabled_ &&
                            o->encoding() == Enc::Extern && (o->flags & KvObjFlags::OwnsExtern) &&
                            !o->has_ttl_slot() && replacement_length > kEmbedThreshold &&
                            good_size(replacement_length) == good_size(o->vlen) &&
                            o->key().key_eq(key);
                        const Slice value = o->str_value();
                        // Eight cache lines bounds bandwidth on large values, covers 256 B
                        // even with an unaligned allocation, and never reads the value itself.
                        const uintptr_t first = reinterpret_cast<uintptr_t>(value.p) & ~uintptr_t(63);
                        const uintptr_t end = reinterpret_cast<uintptr_t>(value.p) + value.n;
                        for (unsigned line = 0; line < 8 && first + line * 64 < end; ++line) {
                            const void* address = reinterpret_cast<const void*>(first + line * 64);
                            if (intent) { __builtin_prefetch(address, 1, 3); ++writes; }
                            else __builtin_prefetch(address, 0, 3);
                            ++lines;
                        }
                    }
                }
                i = (i + 1) & store.mask_[t];
            }
        }
        return matches;
    }

    __attribute__((noinline)) static void sweep(FlatStore& store, const uint64_t* hashes,
                                               const std::string* keys, unsigned mask,
                                               bool before, uint64_t& lines, uint64_t& writes) {
        KvObj* objects[32];
        if (before) {
            for (unsigned stage = 1; stage <= 2; ++stage) {
                if (!(mask & (stage == 1 ? 1 : 6))) continue;
                for (unsigned i = 0; i < 32; ++i)
                    baseline(store, hashes[i], Slice(keys[i].data(), keys[i].size()),
                             stage, mask & 4, 2048, lines, writes);
            }
        } else {
            for (unsigned i = 0; i < 32; ++i)
                objects[i] = store.prefetch_weave_object(hashes[i], mask & 1);
            if (mask & 6) for (unsigned i = 0; i < 32; ++i)
                store.prefetch_weave_value(objects[i], Slice(keys[i].data(), keys[i].size()),
                                          mask & 4, 2048, lines, writes);
        }
    }
    static int run() {
        perf_event_attr attr{};
        attr.type = PERF_TYPE_HARDWARE;
        attr.size = sizeof(attr);
        attr.config = PERF_COUNT_HW_INSTRUCTIONS;
        attr.exclude_kernel = attr.exclude_hv = 1;
        const int fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0);
        if (fd < 0) {
            std::fprintf(stderr, "Instruction count unavailable: %s\n", std::strerror(errno));
            return 2;
        }
        FlatStore store;
        std::string keys[32];
        uint64_t hashes[32];
        const std::string value(2048, 'v');
        for (unsigned i = 0; i < 32; ++i) {
            keys[i] = "cost-key-" + std::to_string(i);
            Slice key(keys[i].data(), keys[i].size());
            hashes[i] = FlatStore::hash_key(key);
            if (store.insert(hashes[i], store.make_set_string(key, Slice(value.data(), value.size()))) !=
                FlatStore::InsertResult::Inserted) return 1;
        }
        for (unsigned mask : {1u, 3u, 7u}) for (bool before : {true, false}) {
            uint64_t lines = 0, writes = 0, first, last;
            // Warm once, then count a fixed, small 4096-key instruction trace.
            sweep(store, hashes, keys, mask, before, lines, writes);
            if (read(fd, &first, sizeof(first)) != sizeof(first)) return 1;
            for (unsigned batch = 0; batch < 128; ++batch)
                sweep(store, hashes, keys, mask, before, lines, writes);
            if (read(fd, &last, sizeof(last)) != sizeof(last)) return 1;
            std::printf("mask=%u %s instructions/key=%.2f lines=%llu writes=%llu\n", mask,
                        before ? "before" : "after", double(last-first)/4096,
                        (unsigned long long)lines, (unsigned long long)writes);
        }
        close(fd);
        return 0;
    }
};
}
int main() { return tomo::FlatStoreRegressionTest::run(); }
