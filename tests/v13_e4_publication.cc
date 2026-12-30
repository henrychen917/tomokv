// Exercise the actual selector and payload between acquisition and return.
// No hooks or delays in the production reader.
#include "src/cmd/storesize.cc"
#include <barrier>
#include <cassert>
#include <cstdio>
#include <thread>

namespace {
using namespace tomo;
using Pool = KeyspacePublication;

KeyspaceStats row(uint32_t i) {
    const uint32_t ttl = i ? UINT32_MAX - i : 0;
    return {i ? UINT32_MAX : 1, ttl, static_cast<unsigned __int128>(ttl) * (INT64_MAX - i)};
}
void same(KeyspaceStats actual, KeyspaceStats expected) {
    assert(actual.keys == expected.keys && actual.expires == expected.expires &&
           actual.deadlines == expected.deadlines);
}

void pinned() {
    Pool pool;
    std::atomic<uint64_t> heads[Pool::databases]{};
    // Fill every physical DB. Hold the maximum number of readers, each
    // across a different publication. Continue publishing with one spare.
    for (unsigned db = 0; db < Pool::databases; ++db) pool.publish(heads[db], row(db + 1));
    uint64_t held[kMaxThreads];
    for (unsigned i = 0; i < kMaxThreads; ++i) {
        held[i] = pool.acquire(heads[0]);
        pool.publish(heads[0], row(i + 2));
    }
    for (unsigned db = 0; db < Pool::databases; ++db) {
        pool.publish(heads[db], row(Pool::capacity + db));
        pool.publish(heads[db], {});
        same(pool.copy(pool.acquire(heads[db])), {});
    }
    for (unsigned i = 0; i < kMaxThreads; ++i) same(pool.copy(held[i]), row(i + 1));
    assert(pool.available == Pool::capacity);
}

void wrap() {
    Pool pool;
    std::atomic<uint64_t> head{};
    // A read of an inline row must never consume a slot or transfer
    // its outstanding ticket to a newly volatile population.
    pool.publish(head, row(0));
    head.fetch_add(Pool::ticket * Pool::mask);
    const auto plain = pool.acquire(head);
    assert(head == 1 && pool.available == Pool::capacity);
    const auto late = pool.acquire(head);
    pool.publish(head, row(1));
    same(pool.copy(plain), row(0));
    same(pool.copy(late), row(0));
    assert((head >> Pool::shift) == 0);
    // Seed a real slot one copy before modular wrap. One reader remains
    // outstanding across the wrap and the first two replacements.
    const auto id = pool.index(head);
    assert(id);
    head.fetch_add(Pool::ticket * (Pool::mask - 1));
    pool.slots[id - 1].returned.store(Pool::mask - 1);
    const auto held = pool.acquire(head);
    same(pool.copy(pool.acquire(head)), row(1));
    assert((head >> Pool::shift) == 0);
    pool.publish(head, row(2));
    pool.publish(head, row(3));
    same(pool.copy(held), row(1));
    pool.publish(head, {});
    for (const auto& slot : pool.slots) assert((slot.returned & Pool::mask) == slot.issued);
}

void concurrent() {
    Pool pool;
    std::atomic<uint64_t> head{};
    // Hold one volatile row while a second reader follows replacements
    // crossing the inline/volatile boundary in both directions.
    std::barrier phase(3);
    const auto rounds = Pool::capacity * kMaxThreads;
    pool.publish(head, row(1));
    std::thread late([&] {
        const auto held = pool.acquire(head);
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        same(pool.copy(held), row(1));
    });
    std::thread reader([&] {
        phase.arrive_and_wait();
        for (unsigned i = 0; i < rounds; ++i) {
            const auto observed = pool.copy(pool.acquire(head));
            same(observed, row(observed.expires ? UINT32_MAX - observed.expires : 0));
        }
        phase.arrive_and_wait();
    });
    phase.arrive_and_wait();
    for (unsigned i = 0; i < rounds; ++i) pool.publish(head, row(i % Pool::capacity));
    phase.arrive_and_wait();
    reader.join();
    late.join();
    same(pool.copy(pool.acquire(head)), row(Pool::capacity - 1));
}
}  // namespace

int main() {
    pinned();
    wrap();
    concurrent();
    std::printf("PASS pinned, wrap, concurrent. DBs=%u slots=%u storage=%zu\n",
                Pool::databases, Pool::capacity, sizeof(tomo::StoreSizeStorage));
}
