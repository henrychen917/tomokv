// Prefixes that clients registered, looked up with whole keys by every worker.
//
// A changed key or an event asks here on its path. Prefixes come and go with subscriptions. So a
// lookup takes a lock that is the calling thread's own, and a change takes all of them. A lookup
// that begins after a change has returned sees it. Without any prefix a lookup is one load.
// A lookup costs one hash per length that some prefix has, whatever the number of prefixes.
#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include "../core/config.h"

namespace tomo {

// Lookups by the bytes of a request build no string.
struct BytesHash {
    using is_transparent = void;
    size_t operator()(std::string_view key) const { return std::hash<std::string_view>{}(key); }
};

template <typename Value>
class PrefixTable {
public:
    bool empty() const { return !live_.load(std::memory_order_relaxed); }

    // apply(value) edits the prefix's entry, a fresh one at first. False removes the entry.
    template <typename Apply>
    void change(const std::string& prefix, Apply&& apply) {
        {
            std::unique_lock<std::mutex> held[kMaxThreads];
            for (size_t i = 0; i < std::size(readers_); ++i)
                held[i] = std::unique_lock(readers_[i].mutex);
            auto& length = lengths_[prefix.size()];
            const auto [entry, added] = prefixes_.try_emplace(prefix);
            length += added;
            const auto drop = [&, entry = entry] {
                prefixes_.erase(entry);
                if (!--length) lengths_.erase(prefix.size());
            };
            try {
                if (!apply(entry->second)) drop();
            } catch (...) {
                if (added) drop();
                throw;
            }
            live_.store(prefixes_.size(), std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);  // pairs with the writer's fence
    }

    // take(length, value) for each registered prefix of key, shortest first, until it returns
    // false. It must not change this table.
    template <typename Take>
    void visit(std::string_view key, Take&& take) {
        if (empty()) return;
        std::lock_guard lock(readers_[slot()].mutex);
        for (const auto& [length, count] : lengths_) {
            if (length > key.size()) return;
            const auto found = prefixes_.find(key.substr(0, length));
            if (found != prefixes_.end() && !take(length, found->second)) return;
        }
    }

private:
    struct alignas(64) Reader {
        std::mutex mutex;
    };
    // Threads beyond the array share a lock. That costs time, never correctness.
    static size_t slot() {
        static std::atomic<size_t> threads{0};
        thread_local const size_t mine = threads.fetch_add(1, std::memory_order_relaxed);
        return mine % kMaxThreads;
    }
    Reader readers_[kMaxThreads];
    alignas(64) std::atomic<size_t> live_{0};
    std::unordered_map<std::string, Value, BytesHash, std::equal_to<>> prefixes_;
    std::map<size_t, size_t> lengths_;  // length -> prefixes of that length
};

}  // namespace tomo
