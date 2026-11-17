#pragma once
#include <memory>
#include <string_view>
#include <vector>
#include <utility>

namespace tomo {
// IO writes a generation only while queueing. Published commands retain it through
// record retirement, even after disconnect or a wounded attempt's replacement.
struct MultiArgArena {
    struct Range { size_t offset, length; };
    std::vector<char> bytes;
    std::vector<Range> ranges;
};
struct MultiArgs {
    std::shared_ptr<MultiArgArena> arena;
    size_t first = 0, count = 0;
    MultiArgs() = default;
    MultiArgs(std::shared_ptr<MultiArgArena> storage, size_t offset, size_t length) noexcept
        : arena(std::move(storage)), first(offset), count(length) {}
    MultiArgs(const MultiArgs&) = default;
    MultiArgs& operator=(const MultiArgs&) = default;
    MultiArgs(MultiArgs&& other) noexcept
        : arena(std::move(other.arena)), first(std::exchange(other.first, 0)),
          count(std::exchange(other.count, 0)) {}
    MultiArgs& operator=(MultiArgs&& other) noexcept {
        arena = std::move(other.arena);
        first = std::exchange(other.first, 0);
        count = std::exchange(other.count, 0);
        return *this;
    }
    size_t size() const { return count; }
    bool empty() const { return !count; }
    std::string_view operator[](size_t i) const {
        const auto r = arena->ranges[first + i];
        return {arena->bytes.data() + r.offset, r.length};
    }
    struct Iterator {
        const MultiArgs* args;
        size_t i;
        std::string_view operator*() const { return (*args)[i]; }
        Iterator& operator++() { ++i; return *this; }
        bool operator!=(const Iterator& other) const { return i != other.i; }
    };
    Iterator begin() const { return {this, 0}; }
    Iterator end() const { return {this, count}; }
};
}
