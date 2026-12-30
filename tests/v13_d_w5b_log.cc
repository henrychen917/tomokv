// One physical reader, two destination owners and two complete generations.
// No server or wall-clock assumptions. Hold one consumer across commit and
// reuse to exercise the other consumer's tag-only scan.
#include "src/core/server.h"
#include <barrier>
#include <cstdio>
#include <thread>

int main() {
    using namespace tomo;
    auto q = std::make_unique<LocalAccessLog>();
    constexpr unsigned owners = 2;
    static_assert(kInboxSlots % owners == 0);
    std::barrier phase(owners + 1);
    auto check = [](bool ok, const char* reason) {
        if (!ok) { std::fprintf(stderr, "FAIL access log %s\n", reason); std::abort(); }
    };
    auto consume = [&](unsigned id) {
        uint64_t expected = id;
        auto apply = [&](const LocalAccessLog::Record& r) {
            check(r.identity == expected+1 && r.key().ns == id, "ordered identity and namespace");
            std::string name(sizeof(Task) + 1, char('a'+id));
            name += std::to_string(expected);
            check(r.key().sv() == name, "key outlives producer scratch");
            expected += owners;
        };
        phase.arrive_and_wait();
        check(!q->consume(id,apply), "no slice visible before prefix commit");
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        if (!id) check(q->consume(id,apply)==kInboxSlots/owners, "first owner delivery");
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        if (id) check(q->consume(id,apply)==kInboxSlots/owners, "stalled owner delivery");
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        check(q->consume(id,apply)==kInboxSlots/owners && !q->consume(id,apply) &&
              !q->pending(id), "wrap delivery and acknowledgement");
    };
    auto prepare = [&](uint64_t i) {
        const auto id = uint32_t(i%owners);
        std::string name(sizeof(Task)+1,char('a'+id));
        name += std::to_string(i);
        if (!q->reserve(i, Slice(name.data(),name.size(),id), SIZE_MAX)) return false;
        auto& r = q->ring[i%kInboxSlots];
        r.identity = i+1;
        r.tag.store(q->tag(i,id),std::memory_order_release);
        return true;
    };
    check(!q->reserve(0,Slice("x"),sizeof(*q)-1), "byte limit");
    check(!q->reserve(UINT64_MAX,Slice("x"),SIZE_MAX), "ordinal saturation");
    std::thread a(consume,0), b(consume,1);
    for (uint32_t i=0; i<kInboxSlots; ++i) check(prepare(i), "first generation");
    phase.arrive_and_wait();
    phase.arrive_and_wait();
    q->committed.next.store(kInboxSlots, std::memory_order_seq_cst);
    phase.arrive_and_wait();
    phase.arrive_and_wait();
    check(!q->pending(0) && q->pending(1) && prepare(kInboxSlots) &&
          !prepare(kInboxSlots+1), "only the acknowledged slot may be reused");
    phase.arrive_and_wait();
    phase.arrive_and_wait();
    for (uint32_t i=kInboxSlots+1; i<2*kInboxSlots; ++i) check(prepare(i), "wrap");
    q->committed.next.store(2*kInboxSlots, std::memory_order_seq_cst);
    phase.arrive_and_wait();
    a.join();
    b.join();
    std::puts("PASS owner log private prefix, stalled destination, independent ack, key bytes and wrap");
}
