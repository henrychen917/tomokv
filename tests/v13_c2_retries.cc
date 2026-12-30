// A retry scope may re-enter dispatch for a different command. Only the
// retried task is exempt. Recreate the former scope on a pre-repair build.
#include "src/core/fused_drain_budget.h"
#include "src/core/atomic_parked.h"
#include <cassert>
#include <cstdio>

using namespace tomo;
using namespace tomo::pull;

template<class Scope>
static void nested(const Task& outer, const Task& inner) {
    if constexpr (std::is_constructible_v<Scope, const void*>) {
        Scope retry(&outer);
        Member resumed(0, &outer);
        Member fresh(0, &inner);
    } else {
        Scope retry;
        Member resumed(0);
        Member fresh(0);
    }
}

int main() {
    using Sweep = FusedDrainBudget::Sweep;
    constexpr auto tail = offsetof(Sweep, parsed) + sizeof(Sweep::parsed);
    const bool unchanged = sizeof(Sweep) == (tail + alignof(Sweep)-1)/alignof(Sweep)*alignof(Sweep);
    Account a(1, 4);
    Binding binding(&a);
    Task outer{}, inner{};
    a.start(now_ns(), a.route());
    nested<Retry>(outer, inner);
    const bool first = a.data().starts == 1;
    std::printf("%s S1 storage %zu ending at %zu\n", unchanged ? "ok" : "FAIL", sizeof(Sweep), tail);
    std::printf("%s nested first starts %lu expected 1\n", first ? "ok" : "FAIL", a.data().starts);
    if (!unchanged || !first) return 1;
    // A snapshot gate can refuse a fragment many times before its first
    // dispatch. A later handler refusal spends that draw permanently.
    using Queue = RetryQueue<AtomicParkedTasks>;
    static_assert(sizeof(Queue) == sizeof(AtomicParkedTasks));
    Queue retry;
    outer.enqueue_us_low = UINT32_MAX;
    retry.push_back(outer, false);
    for (unsigned i = 0; i < rounds::width; ++i) {
        const Task head = retry.front();
        retry.pop_front();
        assert(!started(head));
        retry.push_back(head, started(head));
    }
    const Task fresh = retry.oldest();
    retry.pop_oldest();
    assert(!started(fresh) && outer.enqueue_us_low == UINT32_MAX);
    {
        Retry attempt(&fresh, started(fresh));
        Member dispatch(0, &fresh);
        dispatch.censor();
        retry.push_back(fresh);
    }
    for (unsigned i = 0; i < rounds::width; ++i) {
        const Task head = retry.oldest();
        retry.pop_oldest();
        assert(started(head));
        Retry attempt(&head, started(head));
        Member resumed(0, &head);
        if (i+1 != rounds::width) retry.push_back(head);
    }
    assert(!a.retry && !a.standalone && retry.empty());
    a.pass(now_ns(), Pass::Demand, a.route());
    assert(a.data().starts == 2 && a.data().valid && a.data().owner_exact <= a.data().owner_ns);
    std::puts("ok repeated prepare and handler refusals, retained first draw and independent enqueue stamp");
}
