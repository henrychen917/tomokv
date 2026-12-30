// Included in server.h, inside namespace tomo. One physical producer owns
// all writes except each destination's acknowledgement. Other consumers
// inspect only the atomic tag, never the payload of a reused slot.
struct LocalAccessLog {
    struct Record {
        std::atomic<uint64_t> tag{0};
        uint64_t hash;
        int64_t instant;
        uintptr_t identity;   // comparison only, never converted to a pointer
        uint32_t length, ns, shard, destination;
        uint8_t policy;
        char small[sizeof(Task)];
        std::unique_ptr<char[]> large;
        Slice key() const { return Slice(large ? large.get() : small, length, ns); }
    };
    struct alignas(64) Cursor { std::atomic<uint64_t> next{0}; };
    Cursor committed;
    Cursor consumed[kMaxThreads];
    Record ring[kInboxSlots];
    size_t allocated = sizeof(LocalAccessLog);
    static constexpr uint64_t tag(uint64_t index, uint32_t owner) {
        return (index+1)*kMaxThreads + owner;
    }
    // No reader waits for credit. A slot can only be reused once the
    // previous recipient has acknowledged the exact ordinal. Tag zero
    // identifies an unpublished slot (including a prior aborted attempt).
    bool reserve(uint64_t index, Slice key, size_t limit) {
        if (index >= UINT64_MAX/kMaxThreads-1) return false;
        auto& r = ring[index % kInboxSlots];
        const uint64_t old = r.tag.load(std::memory_order_relaxed);
        if (old && consumed[old % kMaxThreads].next.load(std::memory_order_acquire) <
                   old/kMaxThreads) return false;
        if (r.large) {
            allocated -= good_size(r.length);
            r.large.reset();
        }
        if (allocated > limit) return false;
        if (key.n > sizeof(r.small)) {
            const size_t bytes = good_size(key.n);
            if (bytes > limit - allocated) return false;
            r.large.reset(new (std::nothrow) char[key.n]);
            if (!r.large) return false;
            allocated += bytes;
        }
        if (key.n) std::memcpy(r.large ? r.large.get() : r.small, key.p, key.n);
        r.length = key.n;
        r.ns = key.ns;
        r.identity = 0;
        return true;
    }
    // Cold transfer predicate, including the last access before sleep.
    // Inspect only tags. Payloads still belong to the current consumer.
    bool pending(uint32_t owner) const {
        const auto stop = committed.next.load(std::memory_order_seq_cst);
        auto pos = consumed[owner].next.load(std::memory_order_acquire);
        if (pos >= stop) return false;
        if (stop - pos > kInboxSlots) pos = stop - kInboxSlots;
        for (; pos < stop; ++pos)
            if (ring[pos % kInboxSlots].tag.load(std::memory_order_acquire) == tag(pos, owner))
                return true;
        return false;
    }
    // Only an SC prefix commit exposes any of its records. Delivery is
    // ordered by argument, including duplicate keys at different ordinals.
    template<class Apply>
    uint32_t consume(uint32_t owner, Apply apply) {
        const auto stop = committed.next.load(std::memory_order_seq_cst);
        auto& ack = consumed[owner].next;
        auto pos = ack.load(std::memory_order_relaxed);
        if (pos == stop) return 0;
        // Anything older was reused, so it cannot still be owed to us.
        if (stop - pos > kInboxSlots) pos = stop - kInboxSlots;
        uint32_t done = 0;
        for (; pos < stop; ++pos) {
            const auto& r = ring[pos % kInboxSlots];
            if (r.tag.load(std::memory_order_acquire) != tag(pos, owner)) continue;
            if (r.identity) { apply(r); ++done; }
        }
        ack.store(stop, std::memory_order_release);
        return done;
    }
};
