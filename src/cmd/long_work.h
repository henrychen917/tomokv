// A computation that goes on in slices, written as straight code (docs/design/long-reads.md).
//
//     LongWork count_rows(Rows& rows, uint64_t& sum) {
//         uint64_t left = co_await slices::Probe;                  // the kind of work, and what this slice may do
//         while (rows.more()) left = co_await Units{rows.add_some(left, sum)};
//     }
//
// co_await Units{n} says that n units are done and answers how many more this slice may do. When none
// are left the function stops there and goes on in the next slice. co_await of a slices::Kind says what
// the units are from here on: a slice is sized by the rate of its kind, so a new kind starts a new slice.
// co_await of another LongWork runs that part to its end, in the same slices; its exceptions arrive here.
// co_await SliceEnd{} stops there in any case.
// Loops over many rows belong into ordinary functions that take a limit: a coroutine keeps its variables
// in memory.
//
// It runs on one owner thread, on data that it owns or has pinned. Parameters are copied into the frame,
// but a reference among them must outlive the work: the Op and the scatter state do, a temporary does not.
#pragma once
#include <algorithm>
#include <bit>
#include <coroutine>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>
#include "../base/alloc.h"
#include "../core/slice_target.h"

namespace tomo {

struct Units {
    uint64_t n = 0;
};
// The slice ends here, whatever it may still do: what follows, or what was just done, is long by itself.
struct SliceEnd {};

class LongWork {
    // One per outermost work, shared by its parts.
    struct Meter {
        uint64_t left = 0;                    // units this slice may still do
        uint64_t used = 0;                    // units it has done
        uint64_t units = 0;                   // how many it may do before a look
        slices::Kind kind = slices::Kinds;
        std::coroutine_handle<> at;           // the innermost part, where the next slice goes on
        // The units are used up. True: nobody waits, as many again without a break (slices::Stretch).
        bool again() noexcept {
            if (!units || !slices::stretch.go_on()) return false;
            left = units;
            return true;
        }
    };

public:
    struct promise_type;
    using Handle = std::coroutine_handle<promise_type>;

    struct Spend {
        Meter& meter;
        uint64_t n;
        bool await_ready() noexcept {
            meter.used += n;
            meter.left -= std::min(n, meter.left);
            return meter.left != 0 || meter.again();
        }
        void await_suspend(std::coroutine_handle<> h) noexcept { meter.at = h; }
        uint64_t await_resume() noexcept { return meter.left; }
    };
    struct Enter {
        Meter& meter;
        slices::Kind kind;
        bool await_ready() noexcept { return meter.kind == kind && meter.left; }
        void await_suspend(std::coroutine_handle<> h) noexcept {
            meter.kind = kind;
            meter.at = h;
        }
        uint64_t await_resume() noexcept { return meter.left; }
    };
    struct Nested;

    struct promise_type {
        Meter own;
        Meter* meter = nullptr;
        std::coroutine_handle<> outer;
        std::exception_ptr failure;

        LongWork get_return_object() { return LongWork(Handle::from_promise(*this)); }
        std::suspend_always initial_suspend() noexcept { return {}; }
        struct Final {
            bool await_ready() noexcept { return false; }
            std::coroutine_handle<> await_suspend(Handle h) noexcept {
                auto outer = h.promise().outer;
                return outer ? outer : std::noop_coroutine();
            }
            void await_resume() noexcept {}
        };
        Final final_suspend() noexcept { return {}; }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { failure = std::current_exception(); }

        Spend await_transform(Units units) noexcept { return {*meter, units.n}; }
        Spend await_transform(SliceEnd) noexcept { return meter->left = meter->units = 0, Spend{*meter, 0}; }
        Enter await_transform(slices::Kind kind) noexcept { return {*meter, kind}; }
        Nested await_transform(LongWork part) noexcept;
    };

    LongWork() = default;
    LongWork(LongWork&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
    LongWork& operator=(LongWork&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }
    ~LongWork() { reset(); }

    explicit operator bool() const { return static_cast<bool>(handle_); }

    // The kind of the next slice.
    slices::Kind kind() const { return handle_.promise().own.kind; }
    void begin(slices::Kind first) {
        auto& p = handle_.promise();
        p.own.kind = first;
        p.own.at = handle_;
        p.meter = &p.own;
    }
    // One slice of `units`, or of several times as many while nobody waits. True: the work is complete.
    // `used`: how many units it did, all of the kind that it began with, because a new kind ends the slice.
    // Fewer than it was given tell no rate (slice_target.h); a work that ends early says so by itself.
    bool run(uint64_t units, uint64_t& used) {
        auto& p = handle_.promise();
        p.own.left = p.own.units = std::max<uint64_t>(units, 1);
        p.own.used = 0;
        p.own.at.resume();
        used = p.own.used;
        if (!handle_.done()) return false;
        if (p.failure) std::rethrow_exception(p.failure);
        return true;
    }

private:
    explicit LongWork(Handle handle) : handle_(handle) {}
    void reset() {
        if (handle_) handle_.destroy();
        handle_ = nullptr;
    }
    Handle handle_;
};

struct LongWork::Nested {
    Meter& meter;
    LongWork part;
    bool await_ready() noexcept { return false; }
    std::coroutine_handle<> await_suspend(std::coroutine_handle<> h) noexcept {
        part.handle_.promise().meter = &meter;
        part.handle_.promise().outer = h;
        return part.handle_;
    }
    void await_resume() {
        if (part.handle_.promise().failure) std::rethrow_exception(part.handle_.promise().failure);
    }
};
inline LongWork::Nested LongWork::promise_type::await_transform(LongWork part) noexcept {
    return Nested{*meter, std::move(part)};
}

// The whole work at once: for the small case, for a unit that must not pause, for a writer.
inline void run_to_end(slices::Kind first, LongWork work) {
    work.begin(first);
    for (uint64_t used = 0; !work.run(UINT64_MAX, used);) {}
}

// The end of large memory. Left to its scope it is one step: rows that own memory are freed one by one, and
// a large block goes back to the system by the page (freed_to_system). So first the rows go in slices, then
// the pages, and what is left to free is an address.
inline LongWork give_pages_back(void* block, uint64_t bytes) {
    if (bytes < freed_to_system()) co_return;
    const uint64_t page = static_cast<uint64_t>(::sysconf(_SC_PAGESIZE));
    const auto from = reinterpret_cast<uintptr_t>(block);
    uint64_t left = co_await slices::Pages;
    for (uintptr_t at = (from + page - 1) / page * page; at + page <= from + bytes;) {
        const uint64_t n = std::min<uint64_t>(left, (from + bytes - at) / page);
        ::madvise(reinterpret_cast<void*>(at), n * page, MADV_DONTNEED);
        at += n * page;
        left = co_await Units{n};
    }
}
template <class T>
LongWork give_back(std::vector<T>& rows) {
    if constexpr (!std::is_trivially_destructible_v<T>) {
        uint64_t left = co_await slices::Merge;
        while (!rows.empty()) {
            const uint64_t n = std::min<uint64_t>(left, rows.size());
            rows.erase(rows.end() - static_cast<ptrdiff_t>(n), rows.end());
            left = co_await Units{n};
        }
    }
    const bool large = rows.capacity() * sizeof(T) >= freed_to_system();
    if (large) co_await give_pages_back(rows.data(), rows.capacity() * sizeof(T));
    std::vector<T>().swap(rows);
    if (large) co_await SliceEnd{};
}

// A stable sort in slices. A run is as many rows as the slice has units left for (n rows cost n times
// their number of levels). Neighbouring runs are merged as soon as they are about equally long, so the
// merges of one part are over, in the caches, before the next part begins; going over all rows once per
// level would fetch them, and the texts they point at, from memory every time. The rows are small and
// trivially copyable: sort keys and pointers, not strings.
namespace long_sort {
inline uint64_t run_length(uint64_t left, uint64_t rows) {
    uint64_t n = 2;
    while (n < rows && 2 * n * std::bit_width(2 * n) <= left) n *= 2;
    return std::min(n, rows);
}
// Two neighbouring runs, each in one of two arrays, on their way into one. A run that is in the array of
// the result is behind everything that is written, so nothing is overwritten before it was read.
template <class T>
struct Merge {
    const T *a, *a_end, *b, *b_end;
    T* to;
    bool done() const { return a == a_end && (b == b_end || b == to); }
    template <class Less>
    uint64_t some(uint64_t limit, const Less& less) {
        const T *x = a, *y = b;
        T* out = to;
        for (; limit && x < a_end && y < b_end; --limit) {
            // The left run wins a tie: that is what makes the sort stable.
            const T* const from = less(*y, *x) ? y++ : x++;
            std::memcpy(static_cast<void*>(out++), from, sizeof(T));
        }
        if (y == b_end || x == a_end) {
            const T*& rest = y == b_end ? x : y;
            const uint64_t n = rest == out ? 0 : std::min<uint64_t>(limit, (y == b_end ? a_end : b_end) - rest);
            std::memcpy(static_cast<void*>(out), rest, n * sizeof(T));
            rest += n;
            out += n;
        }
        const uint64_t moved = out - to;
        a = x, b = y, to = out;
        return moved;
    }
};
}  // namespace long_sort

template <class T, class Less>
LongWork stable_sort_in_slices(std::vector<T>& rows, Less less, slices::Kind kind = slices::Merge) {
    static_assert(std::is_trivially_copyable_v<T>);
    struct Run {
        uint64_t begin, end;
        int in;  // which of the two arrays holds it
        uint64_t size() const { return end - begin; }
    };
    const uint64_t n = rows.size();
    if (n < 2) co_return;
    uint64_t left = co_await kind;
    std::unique_ptr<std::byte[]> spare;  // for the first merge; not value-initialized, a long step by itself
    T* array[2] = {rows.data(), nullptr};
    std::vector<Run> runs;
    for (uint64_t at = 0; at < n || runs.size() > 1;) {
        const size_t k = runs.size();
        if (k < 2 || (at < n && runs[k - 2].size() > runs[k - 1].size())) {
            const uint64_t some = long_sort::run_length(left, n - at);
            std::stable_sort(array[0] + at, array[0] + at + some, less);
            runs.push_back({at, at + some, 0});
            at += some;
            left = co_await Units{some * std::bit_width(some)};
            continue;
        }
        const Run a = runs[k - 2], b = runs[k - 1];
        runs.pop_back();
        if (a.in == b.in && !less(array[b.in][b.begin], array[a.in][a.end - 1])) {
            runs.back() = {a.begin, b.end, a.in};  // in order as they are
            left = co_await Units{1};
            continue;
        }
        if (!spare) {
            spare.reset(new std::byte[n * sizeof(T)]);
            array[1] = reinterpret_cast<T*>(spare.get());
        }
        const int to = a.in == b.in ? 1 - a.in : b.in;
        long_sort::Merge<T> merge{array[a.in] + a.begin, array[a.in] + a.end, array[b.in] + b.begin,
                                  array[b.in] + b.end, array[to] + a.begin};
        while (!merge.done()) left = co_await Units{merge.some(left, less)};
        runs.back() = {a.begin, b.end, to};
    }
    if (runs.front().in) {
        left = co_await slices::Merge;
        for (uint64_t at = 0; at < n;) {
            const uint64_t some = std::min(left, n - at);
            std::memcpy(static_cast<void*>(rows.data() + at), array[1] + at, some * sizeof(T));
            at += some;
            left = co_await Units{some};
        }
    }
    if (spare && n * sizeof(T) >= freed_to_system()) co_await give_pages_back(spare.get(), n * sizeof(T));
}

}  // namespace tomo
