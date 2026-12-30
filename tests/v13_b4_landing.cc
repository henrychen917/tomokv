// Check the exact interval between publication and the first receive.
#include "src/core/accept_place.h"
#include "src/core/hw_facts.h"
#include "src/net/napi.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

struct Owner {
    uint32_t live = 0, pending = 0;
    Owner& thread(unsigned) { return *this; }
    uint32_t client_count() const { return live; }
    uint32_t accept_inflight(unsigned) const { return pending; }
    void accept_handoff_landed(unsigned) { assert(pending); --pending; }
};

// The network card picks a home at random. How many connections does the rule send elsewhere, and how
// uneven does it leave the workers?
void spread(unsigned workers, unsigned connections, double most_moved, double most_uneven) {
    using tomo::accept_place::stays_home;
    std::vector<uint64_t> count(workers);
    uint64_t random = 88172645463325252ull, moved = 0;
    for (unsigned i = 0; i < connections; ++i) {
        random ^= random << 13; random ^= random >> 7; random ^= random << 17;
        const auto home = random % workers;
        const auto least = std::min_element(count.begin(), count.end());
        if (stays_home(double(count[home]), double(*least))) ++count[home];
        else { ++*least; ++moved; }
    }
    const auto [lo, hi] = std::minmax_element(count.begin(), count.end());
    std::printf("%u workers, %u connections: %.1f%% moved, %llu to %llu per worker\n", workers, connections,
                100.0 * moved / connections, (unsigned long long)*lo, (unsigned long long)*hi);
    assert(moved <= most_moved * connections && *hi <= most_uneven * connections / workers);
}

int main() {
    using tomo::accept_place::stays_home;
    static_assert(stays_home(0, 0) && !stays_home(1, 0));  // while a worker has none, it is next
    static_assert(stays_home(2, 1) && !stays_home(3, 1) && stays_home(32, 16) && !stays_home(33, 16) && stays_home(2, 5));
    spread(8, 8, 0.5, 1);
    spread(8, 1024, 0.02, 1.25);
    spread(16, 160, 0.17, 1.5);
    spread(16, 1024, 0.04, 1.4);
    spread(16, 512, 0.07, 1.45);
    spread(64, 2048, 0.06, 1.5);
    using Book = tomo::accept_place::Book<Owner, 1>;
    Owner owner{1, 1};
    {
        Book::Landing in_progress(&owner, 0);
        ++owner.live;
        std::lock_guard lock(Book::mutex);
        assert(owner.live + owner.pending == 3);  // c1 double-count window actually open
        assert(Book::load(owner, 0) == 2);
        ++owner.pending;
        assert(Book::load(owner, 0) == 3);
    }
    assert(owner.pending == 1 && Book::load(owner, 0) == 3);
    {
        Book::Landing rejected(&owner, 0);
    }
    assert(!owner.pending && Book::load(owner, 0) == 2);

    assert(tomokv_hw::detect());
    const int cpu = sched_getcpu();
    assert(cpu >= 0);
    tomo::napi_init_io(0, cpu);
    using L = tomo::NapiLocality;
    assert(tomo::napi_locality(0, cpu) == L::Exact);
    assert(tomo::napi_locality(0, -1) == L::Other);
    const auto facts = tomokv_hw::read_cpu("", cpu);
    assert(facts.l3());
    bool peer = false;
    for (int other : facts.l3()->shared) {
        if (other == cpu) continue;
        assert(tomo::napi_locality(0, other) == L::SharedL3);
        peer = true;
    }
    assert(peer);
    std::printf("PASS B4 live+pending overlap, refusal, CPU %d and L3 peers\n", cpu);
}
