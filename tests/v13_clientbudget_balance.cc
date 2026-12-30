#include "src/core/client_budget.h"
#include <cassert>
#include <limits>
#include <cstdio>
#include <mutex>
#include <thread>

int main() {
    using namespace tomo;
    using Policy = ClientBudget<2>;
    Policy p;
    Policy::Balance a, b;
    const auto all = std::numeric_limits<uint64_t>::max();
    p.configure(all, client_budget_setting("99%"));
    assert(p.limit() == all - all / 100 - 1);
    p.configure(all, client_budget_setting("100%"));
    assert(p.limit() == all);
    p.configure(0, {});
    assert(!p.limit());
    p.configure(1, client_budget_setting("1%"));
    assert(p.limit() && p.limit() <= 1);
    p.configure(0, client_budget_setting("1024"));
    p.publish(a, 1024, 0, false);
    assert(!p.over());
    p.publish(b, 1, 1, false);
    assert(p.over() && p.bytes() == 1025);
    p.publish(a, 1024, 1, false);
    assert(!p.owner_bytes(0) && p.owner_bytes(1) == p.bytes());
    p.claim(a);
    assert(!p.over() && p.evicted() == 1 && p.bytes() == 1025);
    p.publish(a, 2048, 1, true);
    assert(!p.over() && p.bytes() == 2049);
    p.publish(a, 0, 1, true);
    p.publish(b, 0, 1, true);
    assert(!p.bytes() && !p.owner_bytes(1));

    // As in the catalog, balance changes are serialized. INFO and the cheap
    // pressure test can run concurrently with changes and CONFIG publication.
    std::mutex lock;
    std::atomic<bool> done{false};
    std::thread observer([&] {
        do {
            assert(p.bytes() <= 2 * 1024);
            (void)p.over();
        } while (!done.load());
    });
    auto worker = [&](Policy::Balance& entry, unsigned owner) {
        for (unsigned i = 0; i <= 1024; ++i) {
            std::lock_guard guard(lock);
            p.publish(entry, i, owner ^ (i & 1), false);
            if (!owner) p.configure(i, client_budget_setting("50%"));
        }
    };
    std::thread peer(worker, std::ref(a), 0);
    worker(b, 1);
    peer.join();
    done = true;
    observer.join();
    assert(p.over() && p.bytes() == 2048 && p.owner_bytes(0) == p.owner_bytes(1));
    std::puts("PASS percent arithmetic, ownership, projection and concurrent observation");
}
