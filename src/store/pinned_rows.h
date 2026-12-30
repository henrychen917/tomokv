// Dense indices are stable across rehash and append. Before replacement or
// swap-delete, preserve the original row at each affected index once per
// live version. Readers also hold the backing storage across key deletion.
#pragma once
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace tomo {
template<class Row, class Key = uint32_t>
class PinnedRows {
public:
    struct Version {
        uint32_t count;
        bool failed = false;
        std::unordered_map<Key,Row> saved;
        explicit Version(uint32_t size) : count(size) {}
        bool has_saved() const { return failed || !saved.empty(); }  // else no lookup finds anything
        const Row* lookup(Key index) const {
            if (failed) throw std::bad_alloc();
            if (saved.empty()) return nullptr;  // the usual case, asked for every row
            const auto it = saved.find(index);
            return it == saved.end() ? nullptr : &it->second;
        }
    };
    std::shared_ptr<Version> pin(uint32_t count) {
        if (!versions_.empty() && clean_) {
            if (auto version = versions_.back().lock(); version && version->count == count)
                return version;
        }
        // Append-only growth also changes the count. Prune stale versions
        // here as well as on mutation.
        prune();
        auto version = std::make_shared<Version>(count);
        versions_.push_back(version);
        clean_ = true;
        return version;
    }
    // The owner of the backing storage has proved it is no longer shared.
    bool release_one() {
        if (versions_.empty()) return false;
        versions_.pop_back();
        return true;
    }
    bool has_readers() const {
        for (const auto& v : versions_) if (!v.expired()) return true;
        return false;
    }
    bool armed() const { return !versions_.empty(); }
    template<class Read>
    void preserve(Key index, Read read) noexcept {
        if (versions_.empty()) return;
        clean_ = false;
        prune();
        for (auto& weak : versions_) {
            auto version = weak.lock();
            if (!version || version->failed ||
                version->saved.contains(index)) continue;
            if constexpr (std::is_same_v<Key,uint32_t>)
                if (index >= version->count) continue;
            try {
                version->saved.emplace(index,read());
            } catch (...) {
                // No partial reply escapes. A failed version cannot fall
                // through to reading the subsequently modified live row.
                version->failed = true;
            }
        }
    }
private:
    void prune() {
        std::erase_if(versions_,[](auto& v) { return v.expired(); });
    }
    std::vector<std::weak_ptr<Version>> versions_;
    bool clean_ = false;
};
// A large string has rows, too: pieces of a gather (32) of cache lines. A writer that changes bytes in place
// keeps the piece for the paused readers, not the whole value.
inline constexpr uint64_t kTextPiece = 32 * 64;
using TextVersions = PinnedRows<std::string>;
// From byte `at` on: as many of the next `n` bytes as lie together, as they were for this version. Without
// a version, or as long as nothing has changed, all of them.
struct TextRun {
    const char* p;
    uint64_t n;
};
inline TextRun text_run(const TextVersions::Version* version, const char* data, uint64_t at, uint64_t n) {
    if (!version || (!version->failed && version->saved.empty())) return {data + at, n};
    const uint64_t inside = at % kTextPiece;
    const std::string* old = version->lookup(static_cast<uint32_t>(at / kTextPiece));
    return {(old ? old->data() : data + at - inside) + inside, std::min(n, kTextPiece - inside)};
}
} // namespace tomo
