// Exercise the production strict poll in isolation. Every productive flush re-parks
// an entry in an existing chain AND appends a chain, including after the first repoll.
#include <cstdint>
#include <cstddef>
#include <memory>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <type_traits>

namespace {
constexpr uint32_t kStrictNone = UINT32_MAX, kExecBatch = 2;
#define TOMO_STRICT_ALLOC_SCOPE() ((void)0)
struct Task { uint32_t id; };
struct Chain {
    uint32_t head = kStrictNone, size = 0, next = kStrictNone;
    bool live = true, repoll = false;
};
struct Entry {
    uint32_t next, id, generation = 1;
    bool live = true;
};
struct Poll {
    struct State {
        uint32_t first = 0, last = 1;
        std::vector<Chain> chains{{0, 2, 1}, {2, 1, kStrictNone}};
        std::vector<Entry> entries{{1,0}, {kStrictNone,1}, {kStrictNone,2}};
        std::vector<uint32_t> repoll, repoll_next;
    } state, *strict_state_ = &state;
    bool snapshot = false;
    Poll* srv_ = this;
    Poll& strict_iop() { return *this; }
    bool holds_armed() { return false; }
    std::vector<uint32_t> ran;
    void strict_chain_close(uint32_t c) { state.chains[c].live = false; }
    bool strict_take_runnable(uint32_t c, Task* batch, uint32_t& n, uint32_t cap,
                              uint64_t&, uint64_t& polls, bool) {
        auto& chain = state.chains[c];
        if (!chain.size || n == cap) return false;
        ++polls;
        auto& entry = state.entries[chain.head];
        if (entry.id == 1 && ran.empty()) return false;
        chain.head = entry.next;
        --chain.size;
        entry.live = false;
        std::construct_at(&batch[n++], Task{entry.id});
        return true;
    }
    template<bool> void exec_batch(Task* batch, uint32_t n) {
        for (uint32_t i = 0; i < n; ++i) ran.push_back(batch[i].id);
        if (ran.size() > 20) return; // finite red run on the old driver
        auto& st = state;
        uint32_t c = st.chains.size(), e = st.entries.size();
        st.chains[st.last].next = c;
        st.last = c;
        st.chains.push_back({e, 1, kStrictNone});
        st.entries.push_back({kStrictNone, 100+c});
        if (ran.size() == 2 && !snapshot) {
            st.entries[0] = {kStrictNone, 99, 2}; // reused slot
            st.entries[1].next = 0;
            ++st.chains[0].size;
        }
    }
    bool strict_entry_waits(uint32_t e, void*) { return state.entries[e].id == 1 && ran.empty(); }
    Task strict_release(uint32_t e, uint64_t&) {
        auto& entry = state.entries[e];
        for (auto& c : state.chains) if (c.head == e) {
            c.head = entry.next;
            --c.size;
            entry.live = false;
            return Task{entry.id};
        }
        std::abort();
    }
    template<bool> void execute_or_retry(Task task, bool released, bool ran_before) {
        if (!released || ran_before) std::abort();
        exec_batch<false>(&task, 1);
        // Insert a fresh entry using the released slot in the original chain.
        if (ran.size() == 1) {
            state.entries[0] = {kStrictNone, 98, 2};
            state.entries[1].next = 0;
            ++state.chains[0].size;
        }
    }
#include "src/core/strict_capture_poll.inc"
};
}
int main() {
    Poll poll;
    uint64_t now = 1, probes = 0;
    auto n = poll.strict_poll_batched(now, probes);
    bool ok = n == 3 && poll.ran == std::vector<uint32_t>{0,2,1} &&
              poll.state.chains[0].head == 0 && poll.state.chains[2].live;
    std::printf("%s strict entry identities, successor and peer, released=%u probes=%llu\n",
                ok ? "ok" : "FAIL", n, (unsigned long long)probes);
    Poll snap;
    snap.snapshot = true;
    probes = 0;
    n = snap.strict_poll_snapshot(now, probes);
    const bool bounded = n == 3 && snap.ran == std::vector<uint32_t>{0,1,2} &&
                         snap.state.chains[0].head == 0 && snap.state.chains[2].live;
    std::printf("%s snapshot slot reuse and fresh chain per release, released=%u probes=%llu\n",
                bounded ? "ok" : "FAIL", n, (unsigned long long)probes);
    return !(ok && bounded);
}
