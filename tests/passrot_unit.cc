// Deterministic pass-count and swap-with-back witnesses; no listener or clock.
#include "src/core/pass_requests.h"
#include "src/net/conn.h"
#include <algorithm>
#include <numeric>
#include <cstdio>
#include <cstdlib>
using namespace tomo;
static void check(bool ok, const char* why) {
    if (!ok) { std::fprintf(stderr, "FAIL passrot: %s\n", why); std::exit(1); }
}
static void service(bool old, size_t n = 128, size_t charge = 32, size_t cap = 64) {
    PassRequests s;
    s.setting = cap;
    pass_requests_local = &s;
    std::vector<size_t> active(n), first(n), last(n), longest(n), total(n);
    std::iota(active.begin(), active.end(), 0);
    uint64_t old_cursor = 0;
    for (size_t pass = 1; pass <= 4096; ++pass) {
        if (old && s.capped) std::swap(active[0], active[++old_cursor % n]);
        PassRequestWindow window;
        auto visit = [&]<bool Rotate>() {
            PassRequestTraversal<Rotate> walk(&s, active.size());
            for (size_t i = walk.start(); walk.valid(i, active.size()); ++i) {
                auto before = walk.before(active.size());
                size_t got = 0;
                while (got < charge && !s.full()) { ++s.used; ++got; }
                if (got) {
                    auto id = active[i];
                    if (last[id] && pass > 128) longest[id] = std::max(longest[id], pass - last[id]);
                    if (!first[id]) first[id] = pass;
                    last[id] = pass;
                    total[id] += got;
                }
                walk.charged(i, before, true);
            }
        };
        if (!old && s.rotating) visit.template operator()<true>();
        else visit.template operator()<false>();
    }
    auto gap = *std::max_element(longest.begin(), longest.end());
    const auto bound = (n * std::min(charge, cap) + cap - 1) / cap;
    std::printf("%s maximum gap=%zu capped passes; bound=%zu; min=%zu max=%zu\n",
                old ? "old swap" : "rotating traversal", gap, bound,
                *std::min_element(total.begin(), total.end()), *std::max_element(total.begin(), total.end()));
    check(*std::max_element(first.begin(), first.end()) <= bound + 1 && gap <= bound, "pending connection exceeded a complete budget rotation");
    pass_requests_local = nullptr;
}
static void mutations() {
    // Every start and every subset of self-closing clients: the surviving
    // initial clients must be visited exactly once even when the tail has
    // already been visited, or shrinkage eliminates that tail altogether.
    for (size_t n = 1; n <= 9; ++n)
        for (size_t start = 0; start < n; ++start)
            for (unsigned mask = 0; mask < (1u << n); ++mask) {
                PassRequests s;
                s.cursor = start;
                std::vector<size_t> active(n), seen(n);
                std::iota(active.begin(), active.end(), 0);
                PassRequestTraversal<true> walk(&s, active.size());
                size_t visits = 0;
                for (size_t i = walk.start(); walk.valid(i, active.size());) {
                    check(++visits <= n, "duplicate visit or endless close/retry traversal");
                    auto id = active[i];
                    ++seen[id];
                    const auto before = walk.before(active.size());
                    ++s.used;
                    const bool erase = mask & (1u << id);
                    walk.charged(i, before, !erase);
                    if (erase) {
                        active[i] = active.back();
                        active.pop_back();
                        walk.erased(i, active.size());
                    } else ++i;
                }
                check(std::all_of(seen.begin(), seen.end(), [](auto v) { return v == 1; }),
                      "swap-with-back skipped an initial connection");
            }
    PassRequests s;
    s.cursor = UINT64_MAX;
    std::vector<size_t> active{0, 1, 2};
    PassRequestTraversal<true> walk(&s, active.size());
    unsigned visits = 0;
    for (size_t i = walk.start(); walk.valid(i, active.size()); ++i) {
        if (!visits++) for (size_t j = 3; j < 128; ++j) active.push_back(j);
        check(visits <= 128, "growth traversal did not terminate");
    }
    check(visits == 128, "growth/reallocation skipped active clients");
}
static void retry_mutations(bool example_only = false) {
    // Every client independently stays, finishes, closes/re-appends during the
    // callback, or closes/re-appends after the loop's explicit erase_at. This
    // includes [0,1,2], cursor 2: 2 finishes, then 0 retries at unchanged size.
    size_t schedules = 0;
    for (size_t n = 1; n <= 8; ++n)
        for (size_t start = 0; start < n; ++start)
            for (unsigned mask = 0; mask < (1u << (2 * n)); ++mask) {
                const bool audit_example = n == 3 && start == 2 && mask == 18;
                if (example_only && !audit_example) continue;
                PassRequests s;
                s.cursor = start;
                std::vector<size_t> active(n), seen(n), order;
                std::iota(active.begin(), active.end(), 0);
                PassRequestTraversal<true> walk(&s, n);
                for (size_t i = walk.start(); walk.valid(i, active.size());) {
                    const auto before = walk.before(active.size());
                    const auto id = active[i];
                    if (audit_example) order.push_back(id);
                    check(++seen[id] == 1, "close/re-append visited a client twice");
                    ++s.used;
                    const unsigned action = (mask >> (2 * id)) & 3;
                    if (action == 2) {
                        active[i] = active.back();
                        active.pop_back();
                        active.push_back(id);
                    }
                    const bool still = i < active.size() && active[i] == id;
                    walk.charged(i, before, still);
                    if (!still) {
                        walk.erased(i, active.size());
                        continue;
                    }
                    if (action == 1 || action == 3) {
                        active[i] = active.back();
                        active.pop_back();
                        walk.erased(i, active.size());
                        if (action == 3) active.push_back(id);
                    } else ++i;
                }
                check(std::all_of(seen.begin(), seen.end(), [](auto v) { return v == 1; }),
                      "close/re-append skipped an initial connection");
                if (audit_example)
                    check(order == std::vector<size_t>{2,0,1}, "audit close/retry visit order");
                ++schedules;
            }
    std::printf("PASS close/re-append: %zu exhaustive schedules\n", schedules);
}
static void other_client_close() {
    // CLIENT KILL/ACL can erase another client mid-visit. Preserve and document
    // the existing bounded duplicate visits; no per-client seen set is added.
    for (bool suffix : {false, true}) {
        PassRequests s;
        s.cursor = 3;
        std::vector<size_t> active{0, 1, 2, 3, 4, 5}, visits;
        PassRequestTraversal<true> walk(&s, active.size());
        bool killed = false;
        for (size_t i = walk.start(); walk.valid(i, active.size());) {
            check(visits.size() < 7, "other-client close did not terminate");
            const auto before = walk.before(active.size());
            const auto id = active[i];
            visits.push_back(id);
            ++s.used;
            if (!killed && id == (suffix ? 5u : 0u)) {
                const auto victim = std::find(active.begin(), active.end(), suffix ? 0u : 2u);
                *victim = active.back();
                active.pop_back();
                killed = true;
            }
            const bool still = i < active.size() && active[i] == id;
            walk.charged(i, before, still);
            if (!still) walk.erased(i, active.size());
            else ++i;
        }
        check(visits == (suffix ? std::vector<size_t>{3,4,5,5,1,2}
                                : std::vector<size_t>{3,4,5,0,1,5}),
              "other-client close schedule changed");
        for (auto id : active)
            check(std::find(visits.begin(), visits.end(), id) != visits.end(),
                  "other-client close skipped a surviving client");
    }
    std::puts("PASS other-client close: both audit schedules retain bounded duplicate visits");
}
static void latch() {
    PassRequests s;
    s.setting = -1;
    pass_requests_local = &s;
    { PassRequestWindow w; s.used = 513; }
    check(s.limit() == 256 && !s.rotating, "auto engage threshold changed");
    { PassRequestWindow w; s.used = 256; check(s.full(), "forced capped pass"); }
    { PassRequestWindow w; check(s.rotating, "previous capped pass did not rotate"); s.used = 1; }
    { PassRequestWindow w; check(!s.rotating, "uncapped pass retained rotation"); }
    for (unsigned i = 0; i < 30; ++i) { PassRequestWindow w; }
    check(s.limit() == 0, "32 low passes did not disengage");
    pass_requests_local = nullptr;
}
int main(int argc, char** argv) {
    static_assert(sizeof(Client) == 1984);
    static_assert(sizeof(Op) == 384);
    if (argc > 1 && std::string(argv[1]) == "retry-only") {
        retry_mutations();
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "retry-example") {
        retry_mutations(true);
        return 0;
    }
    service(argc > 1);
    for (auto cap : {8u, 16u, 64u, 256u}) service(false, 128, 32, cap);
    service(false, 65, 32, 64);
    service(false, 57, 64, 128);
    service(false, 64, 1, 8);
    mutations();
    retry_mutations();
    other_client_close();
    latch();
    std::puts("PASS passrot: bounded service, exhaustive close mutations, reallocation, auto transitions, layouts");
}
