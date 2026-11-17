// Immutable script source cache and thread-owned accounting. One cache per runtime image.
#pragma once
#include "../base/slice.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <type_traits>
#include <vector>

namespace tomo::scriptcost {
// Nodes survive thread exit so INFO remains cumulative. Registration and aggregation
// are cold; the command path writes only its own cache-line-aligned node.
struct alignas(64) Counters {
    std::atomic<uint64_t> values[6]{}; // effects, source hits/misses, nested calls, frozen TIME, unlimited admission
    uint64_t owned[6]{}; // touched only by the registering thread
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

// Metadata is immutable after insertion. The original bytes own both the source
// index and the diagnostic digest; shebang stripping never changes its hash.
struct ScriptSource {
    std::string source;
    std::string sha;
    uint32_t flags;
    uint32_t body_offset;
};
using ScriptSourceRef = std::shared_ptr<const ScriptSource>;

struct SourceHash {
    using is_transparent = void;
    size_t operator()(std::string_view source) const noexcept {
        return std::hash<std::string_view>{}(source);
    }
};

class ScriptCache {
public:
    bool store(Slice body, uint32_t flags, uint32_t offset, std::string& sha) {
        try {
            auto entry = std::make_shared<ScriptSource>(
                ScriptSource{std::string(body.p, body.n), sha1_hex(body), flags, offset});
            sha = entry->sha;
            std::lock_guard<std::mutex> lock(mu_);
            // An already cached digest keeps the same compiled identity.
            if (scripts_.find(std::string_view(sha)) != scripts_.end()) return true;
            const auto inserted = sources_.emplace(std::string_view(entry->source), entry);
            try {
                scripts_.emplace(entry->sha, entry);
            } catch (...) {
                if (inserted.second) sources_.erase(inserted.first);
                throw;
            }
            // Positive entries remain valid: stores only add, and absence is never cached.
            return true;
        } catch (const std::bad_alloc&) {
            return false;
        }
    }

    using Index = std::unordered_map<std::string, ScriptSourceRef, SourceHash, std::equal_to<>>;
    using Sources = std::unordered_map<std::string_view, ScriptSourceRef, SourceHash, std::equal_to<>>;
    struct Local {
        uint64_t generation = 0;
        size_t leases = 0;
        Index digests;
        Sources sources;
        std::vector<Index> retired;
        std::vector<Sources> retired_sources;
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
            if (local_ && !--local_->leases) {
                local_->retired.clear();
                local_->retired_sources.clear();
            }
        }
        explicit operator bool() const { return ref_ ? bool(*ref_) : bool(fallback_); }
        const ScriptSource* operator->() const { return owner().get(); }
        const ScriptSourceRef& owner() const { return ref_ ? *ref_ : fallback_; }
    private:
        Local* local_ = nullptr;
        const ScriptSourceRef* ref_ = nullptr;
        ScriptSourceRef fallback_;
    };

    Lease find(Slice sha) const { return cached(sha, true); }
    Lease source(Slice body) const { return cached(body, false); }
    bool exists(Slice sha) const { return bool(find(sha)); }

    void flush() {
        std::lock_guard<std::mutex> lock(mu_);
        sources_.clear();
        scripts_.clear();
        generation_.fetch_add(1, std::memory_order_release);
    }

    uint64_t size() const {
        std::lock_guard<std::mutex> lock(mu_);
        return sources_.size();
    }

private:
    std::atomic<uint64_t> generation_{1};
    mutable std::mutex mu_;
    Lease cached(Slice input, bool digest) const {
        // One process cache per image. TLS is owned by the calling IO/EX thread.
        static thread_local Local local;
        const uint64_t generation = generation_.load(std::memory_order_acquire);
        bool cacheable = true;
        if (local.generation != generation) {
            try {
                if (local.leases) {
                    // Reserve before moving either index: allocation failure must
                    // leave every live lease intact and take the locked fallback.
                    local.retired.reserve(local.retired.size() + 1);
                    local.retired_sources.reserve(local.retired_sources.size() + 1);
                    local.retired.push_back(std::move(local.digests));
                    local.retired_sources.push_back(std::move(local.sources));
                }
                local.digests.clear();
                local.sources.clear();
                local.generation = generation;
            } catch (const std::bad_alloc&) {
                cacheable = false;
            }
        }
        const std::string_view key(input.p, input.n);
        auto resolve = [&](auto& index) -> Lease {
            auto found = index.find(key);
            if (cacheable && found != index.end()) {
                script_cost_note(1);
                return Lease(local, &found->second);
            }
            script_cost_note(2);
            std::lock_guard<std::mutex> lock(mu_);
            ScriptSourceRef ref;
            if (digest) {
                const auto it = lookup(input);
                if (it != scripts_.end()) ref = it->second;
            } else {
                const auto it = sources_.find(key);
                if (it != sources_.end()) ref = it->second;
            }
            // Do not cache absence: a later LOAD/EVAL can make this digest present.
            if (!ref) return {};
            if (!cacheable) return Lease(std::move(ref));
            try {
                // Body keys borrow the immutable source owned by the same entry.
                // Digest keys own their spelling so mixed-case aliases remain distinct.
                const auto entry = [&] {
                    if constexpr (std::is_same_v<typename std::decay_t<decltype(index)>::key_type,
                                                 std::string_view>)
                        return index.emplace(std::string_view(ref->source), ref).first;
                    else
                        return index.emplace(std::string(key), ref).first;
                }();
                return Lease(local, &entry->second);
            } catch (const std::bad_alloc&) {
                // Caching is optional; preserve the already resolved source on OOM.
                return Lease(std::move(ref));
            }
        };
        return digest ? resolve(local.digests) : resolve(local.sources);
    }
    // Views point into the immutable value, which stays owned until both indexes
    // and all active invocations release it. No source copy on a warm activation.
    using Digests = std::unordered_map<std::string, ScriptSourceRef, SourceHash, std::equal_to<>>;
    mutable Digests scripts_;
    Sources sources_;

    Digests::const_iterator lookup(Slice sha) const {
        const std::string_view spelling(sha.p, sha.n);
        const auto found = scripts_.find(spelling);
        if (found != scripts_.end() || sha.n != 40) return found;
        return remember_alias(spelling);
    }

    __attribute__((cold, noinline)) Digests::const_iterator remember_alias(
        std::string_view spelling) const {
        // Only a new spelling takes this cold path. Canonical digests and warm
        // uppercase/mixed-case aliases use the same allocation-free lookup.
        char normalized[40];
        for (unsigned i = 0; i < 40; ++i) {
            const char ch = spelling[i];
            normalized[i] = ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
        }
        const auto canonical = scripts_.find(std::string_view(normalized, sizeof(normalized)));
        if (canonical == scripts_.end()) return canonical;
        try {
            return scripts_.emplace(std::string(spelling), canonical->second).first;
        } catch (const std::bad_alloc&) {
            // Caching an alias is optional; the already-present script remains usable.
            return canonical;
        }
    }
};

} // namespace tomo::scriptcost
