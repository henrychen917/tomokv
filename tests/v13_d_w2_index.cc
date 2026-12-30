// Direct ROB model. Deliberately collide all nonzero keys at the end of
// the table, so the probe chain and backward shifts cross bucket zero.
#include "src/net/rob.h"
#include <cstdio>
#include <deque>
#include <map>
#include <vector>

static unsigned refuse_at;
extern "C" void* __real__ZnamRKSt9nothrow_t(size_t, const std::nothrow_t&) noexcept;
extern "C" void* __wrap__ZnamRKSt9nothrow_t(size_t n, const std::nothrow_t& tag) noexcept {
    if (refuse_at && !--refuse_at) return nullptr;
    return __real__ZnamRKSt9nothrow_t(n, tag);
}

namespace tomo {
struct CoreConcurrencyTest {
    using Keys = std::vector<uint64_t>;
    Rob<kRobWindow> r;
    std::deque<Keys> live;

    static void check(bool ok, const char* what) {
        if (!ok) {
            std::fprintf(stderr, "FAIL %s\n", what);
            std::abort();
        }
    }
    static uint64_t h(unsigned n) {
        return n ? (uint64_t{n} << 32) | UINT32_MAX : 0;
    }

    void verify() {
        std::map<uint64_t, uint64_t> sets, points;
        uint64_t valid = 0, wide = 0, indexed = 0;
        uint64_t id = r.flush_id();
        for (const auto& keys : live) {
            uint64_t bit = r.read_local_slot_bit(id++);
            valid |= bit;
            if (keys.size() == 1) points[keys.front()] |= bit;
            else {
                wide |= bit;
                if (!keys.empty()) indexed |= bit;
                for (auto k : keys) sets[k] |= bit;
            }
        }
        check(id == r.dispatch_id() && valid == r.read_local_write_valid_ &&
              wide == r.read_local_write_wide_, "published masks");
        const auto& s = *r.read_local_state_;
        check(s.keyset_slots == indexed && s.used == sets.size() && s.used <= s.capacity / 2,
              "table occupancy");
        check((s.table != nullptr) == !!indexed && !!s.capacity == !!indexed, "last table release");
        for (const auto& [key, slots] : sets)
            check(s.table[s.locate(key)].slots == slots, "hash-to-slot mapping");
        for (unsigned i = 0; i <= 2 * kRobWindow; ++i) {
            const bool match = (wide & ~indexed) || sets.count(h(i)) || points.count(h(i));
            check(r.read_local_write_conflicts(h(i)) == match, "live conflict oracle");
        }
    }

    void stage(const Keys& keys, unsigned fail = 0) {
        check(r.acquire_read_local() && r.mark_current_write(), "armed slot");
        if (keys.size() == 1) {
            check(r.refine_current_write_hash(keys.front()), "point");
        } else if (keys.size() > 1) {
            unsigned visits = 0;
            bool miss = false;
            refuse_at = fail;
            bool exact = r.refine_current_write_keyset(keys.size(), [&](uint32_t i) {
                check(i == visits++, "single hash pass");
                return keys[i];
            }, miss);
            check(!refuse_at && exact == !fail, "allocation injection reached");
            if (exact) {
                check(miss && visits == keys.size(), "all keys hashed once");
                for (auto k : keys) check(r.staged_keyset_touches(k), "prepared membership");
                check(!r.staged_keyset_touches(h(2 * kRobWindow + 1)), "prepared miss");
            }
        }
    }

    void append(Keys keys, unsigned fail = 0) {
        stage(keys, fail);
        r.publish();
        live.push_back(fail ? Keys{} : std::move(keys));
        verify();
    }

    void drain(unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            r.at(r.flush_id() + i).state.store(OpState::Done);
            live.pop_front();
        }
        check(r.drain([](Op&) {}) == count, "drain prefix");
        verify();
    }

    void run() {
        r.dispatch_.store(UINT64_MAX - kRobWindow / 2);
        r.flush_.store(r.dispatch_id());
        check(!r.read_local_write_conflicts(0) && !r.read_local_state_, "arm without allocation");
        append({h(0), h(1), h(0)});
        stage({h(1), h(2), h(2)});
        check(!r.read_local_write_conflicts(h(2)), "staging private until publish");
        r.cancel_current_write();
        verify();
        append({h(1), h(2)});
        r.unpublish();
        live.pop_back();
        verify();
        for (unsigned i : {1, 2}) {
            append(Keys(r.read_local_state_->capacity, h(3)), i);
            r.unpublish();
            live.pop_back();
            verify();
        }
        drain(1);
        append({h(0), h(1)}, 1);
        append({h(1), h(2)});
        drain(1);
        check(!r.read_local_write_conflicts(h(3)), "failed allocation ends at retirement");
        std::puts("ok private stage, duplicate, abort, rollback, both allocation failures");
        for (unsigned i = 1; i < kRobWindow; ++i) append({h(i), h(i+1), h(0), h(i)});
        check(r.full() && !r.acquire_read_local() && r.dispatch_id() < kRobWindow, "64-bit wrap");
        for (unsigned i = 0; i < kRobWindow; ++i) {
            drain(1);
            if (i % 2) append({h(i)});
            else append({h(i+1), h(i+kRobWindow), h(i+1)});
        }
        drain(kRobWindow);
        std::puts("ok full window, counter wrap, colliding probes, slot reuse, whole-prefix drain");
    }
};
}  // namespace tomo

int main() {
    tomo::CoreConcurrencyTest{}.run();
}
