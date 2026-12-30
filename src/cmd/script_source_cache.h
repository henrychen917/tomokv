// Immutable script source cache and thread-owned accounting. One cache per runtime image.
#pragma once
#include "../base/alloc.h"
#include "../base/slice.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tomo::scriptcost {
// Nodes survive thread exit so INFO remains cumulative. Registration and aggregation
// are cold; the command path writes only its own cache-line-aligned node.
struct alignas(64) Counters {
    // effects, source hits/misses, nested calls, frozen TIME, unlimited admission, chunk hits,
    // function calls
    std::atomic<uint64_t> values[8]{};
    uint64_t owned[8]{}; // touched only by the registering thread
    Counters* next = nullptr;
};
inline std::mutex counters_mutex;
inline Counters* counters_head = nullptr;
inline Counters& counters() {
    static thread_local Counters* node = [] {
        auto* value = new Counters;
        std::lock_guard<std::mutex> lock(counters_mutex);
        value->next = counters_head;
        counters_head = value;
        return value;
    }();
    return *node;
}
inline void script_cost_note(unsigned index) {
    auto& node = counters();
    node.values[index].store(++node.owned[index], std::memory_order_relaxed);
}
inline uint64_t script_cost_total(unsigned index) {
    std::lock_guard<std::mutex> lock(counters_mutex);
    uint64_t total = 0;
    for (auto* node = counters_head; node; node = node->next)
        total += node->values[index].load(std::memory_order_relaxed);
    return total;
}

inline uint32_t rotl32(uint32_t value, uint32_t bits) { return (value << bits) | (value >> (32 - bits)); }

inline std::string sha1_hex(const char* input, size_t length) {
    uint32_t h0 = 0x67452301u, h1 = 0xefcdab89u, h2 = 0x98badcfeu, h3 = 0x10325476u,
             h4 = 0xc3d2e1f0u;
    const uint64_t bit_length = static_cast<uint64_t>(length) * 8;
    const size_t padded = (length + 9 + 63) & ~size_t{63};
    std::vector<uint8_t> bytes(padded, 0);
    if (length) std::memcpy(bytes.data(), input, length);
    bytes[length] = 0x80;
    for (uint32_t i = 0; i < 8; i++)
        bytes[padded - 1 - i] = static_cast<uint8_t>(bit_length >> (i * 8));

    for (size_t block = 0; block < padded; block += 64) {
        uint32_t words[80];
        for (uint32_t i = 0; i < 16; i++) {
            const uint8_t* p = bytes.data() + block + i * 4;
            words[i] = (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                       (static_cast<uint32_t>(p[2]) << 8) | p[3];
        }
        for (uint32_t i = 16; i < 80; i++)
            words[i] = rotl32(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (uint32_t i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5a827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ed9eba1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8f1bbcdcu;
            } else {
                f = b ^ c ^ d;
                k = 0xca62c1d6u;
            }
            const uint32_t next = rotl32(a, 5) + f + e + k + words[i];
            e = d;
            d = c;
            c = rotl32(b, 30);
            b = a;
            a = next;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    }
    const uint32_t digest[5] = {h0, h1, h2, h3, h4};
    static constexpr char hex[] = "0123456789abcdef";
    std::string result(40, '0');
    for (uint32_t i = 0; i < 20; i++) {
        const uint8_t byte = static_cast<uint8_t>(digest[i / 4] >> (24 - (i % 4) * 8));
        result[i * 2] = hex[byte >> 4];
        result[i * 2 + 1] = hex[byte & 15];
    }
    return result;
}

inline std::string sha1_hex(Slice input) { return sha1_hex(input.p, input.n); }

struct ScriptSource;
using ScriptSourceRef = std::shared_ptr<const ScriptSource>;
using ScriptAges = std::multimap<uint64_t, ScriptSourceRef>;

// Metadata is immutable after insertion. The original bytes own both the source
// index and the diagnostic digest; shebang stripping never changes its hash.
struct ScriptSource {
    std::string source;
    std::string sha;
    uint32_t flags;
    uint32_t body_offset;
    // The cache's own marks. A worker may finish with a script that is no longer resident,
    // but must not keep it.
    mutable std::atomic<bool> resident{false};
    mutable std::atomic<uint64_t> used{0};  // ScriptCache::entered_ at the last call
    mutable bool evictable = false;         // entered by EVAL; guarded by the cache's lock,
    mutable ScriptAges::iterator age;       // as is its place in the eviction order

    ScriptSource(Slice body, uint32_t script_flags, uint32_t offset)
        : source(body.p, body.n), sha(sha1_hex(body)), flags(script_flags), body_offset(offset) {}
};

struct SourceHash {
    using is_transparent = void;
    size_t operator()(std::string_view source) const noexcept {
        return std::hash<std::string_view>{}(source);
    }
};

class ScriptCache {
public:
    // Redis 7.4 keeps the last 500 scripts that EVAL entered (eval.c LRU_LIST_LENGTH). A script
    // that SCRIPT LOAD entered, or named afterwards, stays until SCRIPT FLUSH.
    static constexpr size_t kEvalScripts = 500;

    // EVAL enters an evictable script. Every other caller, SCRIPT LOAD first, enters one that
    // stays, or makes the script EVAL entered stay.
    bool store(Slice body, uint32_t flags, uint32_t offset, std::string& sha,
               bool evictable = false) {
        try {
            const ScriptSourceRef entry = std::make_shared<ScriptSource>(body, flags, offset);
            sha = entry->sha;
            std::lock_guard<std::mutex> lock(mu_);
            // An already cached digest keeps the same compiled identity.
            if (const auto cached = scripts_.find(std::string_view(sha)); cached != scripts_.end()) {
                const ScriptSource& script = *cached->second;
                if (evictable) use(script);
                else if (std::exchange(script.evictable, false)) order_.erase(script.age);
                return true;
            }
            const uint64_t age = entered_.load(std::memory_order_relaxed) + 1;
            ScriptAges place;
            if (evictable) place.emplace(age, entry);
            const auto inserted = sources_.emplace(std::string_view(entry->source), entry);
            try {
                scripts_.emplace(std::string_view(entry->sha), entry);
            } catch (...) {
                if (inserted.second) sources_.erase(inserted.first);
                throw;
            }
            // Nothing below can fail: a script enters with its place in the eviction order, and
            // no older one leaves for a script that did not enter.
            entry->used.store(age, std::memory_order_relaxed);
            entry->resident.store(true, std::memory_order_release);
            bytes_.fetch_add(weight(*entry), std::memory_order_relaxed);
            if (evictable) {
                entry->age = order_.insert(place.extract(place.begin()));
                entry->evictable = true;
                entered_.store(age, std::memory_order_relaxed);
                if (order_.size() > kEvalScripts) evict_oldest();
            }
            // Other threads' positive entries remain valid, and absence is never cached.
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }

    // Keys view the immutable value, which stays owned until both indexes and all
    // active invocations release it. No source copy on a warm activation.
    using Sources = std::unordered_map<std::string_view, ScriptSourceRef, SourceHash, std::equal_to<>>;
    struct Local {
        uint64_t generation = 0;
        uint64_t removals = 0;  // ScriptCache::removals() when removed scripts were last dropped
        size_t kept = 0;        // the entries left then
        size_t leases = 0;
        Sources digests;
        Sources sources;
        std::vector<Sources> retired;
    };
    // A lease borrows a thread-owned shared_ptr without touching its reference count.
    // Nested lookups may invalidate indexes during EXEC preparation. Retired indexes
    // remain alive until the outermost lease ends, including across concurrent FLUSH.
    class Lease {
    public:
        Lease() = default;
        Lease(Local& local, const ScriptSourceRef* ref) : local_(&local), ref_(ref) {
            ++local_->leases;
        }
        explicit Lease(ScriptSourceRef ref) : fallback_(std::move(ref)) {}
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept : local_(other.local_), ref_(other.ref_),
                                       fallback_(std::move(other.fallback_)) {
            other.local_ = nullptr;
        }
        ~Lease() {
            if (local_ && !--local_->leases) local_->retired.clear();
        }
        explicit operator bool() const { return ref_ ? bool(*ref_) : bool(fallback_); }
        const ScriptSource* operator->() const { return owner().get(); }
        const ScriptSourceRef& owner() const { return ref_ ? *ref_ : fallback_; }
    private:
        Local* local_ = nullptr;
        const ScriptSourceRef* ref_ = nullptr;
        ScriptSourceRef fallback_;
    };

    // Redis accepts a digest in any letter case. Only the canonical spelling is indexed, so no
    // number of spellings grows an index.
    Lease find(Slice sha) const {
        if (sha.n != 40) return {};
        char canonical[40];
        for (unsigned i = 0; i < sizeof(canonical); i += sizeof(uint64_t)) {
            constexpr uint64_t each = 0x0101010101010101ull;
            uint64_t word;
            std::memcpy(&word, sha.p + i, sizeof(word));
            // Bit 7 of each byte: ASCII, at least 'A', and not past 'Z'.
            const uint64_t low = word & (each * 0x7f);
            const uint64_t upper = ~word & (low + each * (0x80 - 'A')) &
                                   ~(low + each * (0x7f - 'Z')) & (each * 0x80);
            word |= upper >> 2;
            std::memcpy(canonical + i, &word, sizeof(word));
        }
        return cached(Slice(canonical, sizeof(canonical)), true);
    }
    Lease source(Slice body) const { return cached(body, false); }
    bool exists(Slice sha) const { return bool(find(sha)); }

    // An EVAL or EVALSHA in its connection's order. A script's age is the number of scripts EVAL
    // has entered since its last call, which is all that eviction compares, so calls between two
    // entries write nothing and a warm script stays read-only shared data.
    void use(const ScriptSource& entry) const {
        const uint64_t now = entered_.load(std::memory_order_relaxed);
        if (entry.used.load(std::memory_order_relaxed) != now)
            entry.used.store(now, std::memory_order_relaxed);
    }

    void flush(void (*publish)() = nullptr) {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& [body, script] : sources_)
            script->resident.store(false, std::memory_order_release);
        removals_.fetch_add(sources_.size(), std::memory_order_release);
        order_.clear();
        sources_.clear();
        scripts_.clear();
        bytes_.store(0, std::memory_order_relaxed);
        generation_.store(next_generation(), std::memory_order_release);
        if (publish) publish();
    }

    // What the resident scripts take: the text, the entry, and its places in the two indexes.
    static uint64_t weight(const ScriptSource& entry) {
        return good_size(entry.source.capacity() + 1) + good_size(entry.sha.capacity() + 1) +
               good_size(sizeof(ScriptSource)) + 2 * good_size(sizeof(Sources::value_type));
    }
    uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }

    uint64_t size() const {
        std::lock_guard<std::mutex> lock(mu_);
        return sources_.size();
    }
    uint64_t evicted() const { return evicted_.load(std::memory_order_relaxed); }
    // Scripts that have left the cache. Once it moves, a worker may hold some of them.
    uint64_t removals() const { return removals_.load(std::memory_order_acquire); }
    // Drops what this thread's indexes hold of removed scripts, unless an activation reads them.
    void trim_local() const {
        Local& local = local_index();
        const uint64_t generation = generation_.load(std::memory_order_acquire);
        if (!local.leases && local.generation != generation) {
            local.digests.clear();
            local.sources.clear();
            local.generation = generation;
        }
        trim(local);
    }

private:
    // No two caches or flushes share a value: it names one state of one cache.
    static uint64_t next_generation() {
        static std::atomic<uint64_t> last{0};
        return last.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    std::atomic<uint64_t> generation_{next_generation()};
    std::atomic<uint64_t> entered_{0};
    std::atomic<uint64_t> bytes_{0};
    std::atomic<uint64_t> removals_{0};
    std::atomic<uint64_t> evicted_{0};
    mutable std::mutex mu_;

    // One process cache per image. TLS is owned by the calling IO/EX thread.
    static Local& local_index() {
        static thread_local Local local;
        return local;
    }
    // A pass costs what the last one left, and waits for as many removals: the indexes stay within
    // twice the cache, for a constant amount of work per removal.
    void trim(Local& local) const {
        const uint64_t now = removals();
        if (local.leases || now - local.removals <= local.kept) return;
        local.removals = now;
        const auto removed = [](const Sources::value_type& entry) {
            return !entry.second->resident.load(std::memory_order_acquire);
        };
        std::erase_if(local.digests, removed);
        std::erase_if(local.sources, removed);
        local.kept = local.digests.size() + local.sources.size();
    }
    Lease cached(Slice input, bool digest) const {
        Local& local = local_index();
        const uint64_t generation = generation_.load(std::memory_order_acquire);
        bool cacheable = true;
        if (local.generation != generation) {
            try {
                if (local.leases) {
                    // Reserve before moving either index: allocation failure must
                    // leave every live lease intact and take the locked fallback.
                    local.retired.reserve(local.retired.size() + 2);
                    local.retired.push_back(std::move(local.digests));
                    local.retired.push_back(std::move(local.sources));
                }
                local.digests.clear();
                local.sources.clear();
                local.generation = generation;
            } catch (const std::bad_alloc&) {
                cacheable = false;
            }
        }
        Sources& index = digest ? local.digests : local.sources;
        const std::string_view key(input.p, input.n);
        if (cacheable) {
            if (const auto found = index.find(key); found != index.end()) {
                if (found->second->resident.load(std::memory_order_acquire)) {
                    script_cost_note(1);
                    return Lease(local, &found->second);
                }
                // Evicted, and perhaps entered again since. A live lease may be reading it.
                if (local.leases) cacheable = false;
                else index.erase(found);
            }
        }
        script_cost_note(2);
        trim(local);
        std::lock_guard<std::mutex> lock(mu_);
        const Sources& stored = digest ? scripts_ : sources_;
        const auto found = stored.find(key);
        // Do not cache absence: a later LOAD/EVAL can make this digest present.
        if (found == stored.end()) return {};
        const ScriptSourceRef& ref = found->second;
        if (cacheable) {
            try {
                const std::string_view view = digest ? std::string_view(ref->sha)
                                                     : std::string_view(ref->source);
                return Lease(local, &index.emplace(view, ref).first->second);
            } catch (const std::bad_alloc&) {
                // Caching is optional; preserve the already resolved source on OOM.
            }
        }
        return Lease(ref);
    }

    Sources scripts_;   // by canonical digest
    Sources sources_;   // by source
    ScriptAges order_;  // evictable scripts, each under its age when last placed

    // The lock's holder makes room for the script EVAL has just entered. Calls only make a script
    // younger, so the first one found at its recorded age is the oldest of all.
    void evict_oldest() {
        for (;;) {
            auto oldest = order_.extract(order_.begin());
            const ScriptSource& entry = *oldest.mapped();
            const uint64_t used = entry.used.load(std::memory_order_relaxed);
            if (used == oldest.key()) {
                entry.evictable = false;
                bytes_.fetch_sub(weight(entry), std::memory_order_relaxed);
                entry.resident.store(false, std::memory_order_release);
                sources_.erase(std::string_view(entry.source));
                scripts_.erase(std::string_view(entry.sha));
                evicted_.fetch_add(1, std::memory_order_relaxed);
                removals_.fetch_add(1, std::memory_order_release);
                return;
            }
            oldest.key() = used;
            const auto placed = order_.insert(std::move(oldest));
            placed->second->age = placed;
        }
    }
};

} // namespace tomo::scriptcost
