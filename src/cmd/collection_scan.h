// A page has one public stopping rule. A slice only decides when to give the owner back.
// Keep row numbers (or sorted-set node identities), never text borrowed across a pause.
#pragma once
#include "command.h"
#include "long_reply.h"
#include "../core/strict_order.h"
#include <charconv>
#include <cmath>
#include <deque>

namespace tomo {

inline uint64_t scan_home_limit(uint64_t count) {
    return rounds::multiply<uint64_t>(count, 10);  // Redis's sparse-table bound
}

inline bool scan_yielding(Op& op, slices::Kind rows, uint64_t bytes, uint64_t size,
                          uint64_t count, bool compact) {
    // A strict read, like an EXEC child or a script, must finish in this turn.
    if constexpr (kStrictBuild) return false;
    return collection_yielding(op, slices::sized(rows, bytes, size),
                               compact ? size : std::min(count, size));
}

inline void scan_header(Op& op, uint64_t cursor, uint64_t strings) {
    char text[std::numeric_limits<uint64_t>::digits10 + 1];
    const uint32_t length = u64_to_dec(text, cursor);
    reply_array_header(op.sink(), 2);
    reply_bulk(op.sink(), Slice(text, length));
    reply_array_header(op.sink(), strings);
}

// Both protocols use bulk strings. A compact score keeps its short spelling.
inline void scan_score(Op& op, double score, bool expanded) {
    if (!expanded) return reply_double(op.sink(), score);
    char text[kDoubleTextMax];
    constexpr auto digits = std::numeric_limits<double>::max_digits10;
    static_assert(sizeof(text) >= digits + sizeof("-0.e-324"));
    // General format uses fixed notation below 10^precision for whole numbers.
    // In that range every integer digit survives and there is no fractional part
    // to print. Keep the sign of zero, and leave exponents and fractions to the
    // same formatter as before. Test the range before converting to int64_t.
    constexpr int64_t limit = [] {
        int64_t power = 1;
        for (int i = 0; i < digits; ++i) power *= 10;
        return power;
    }();
    if (score > -limit && score < limit) {
        const auto integer = static_cast<int64_t>(score);
        if (double(integer) == score && (integer || !std::signbit(score))) {
            const auto end = std::to_chars(text, text + sizeof(text), integer);
            return reply_bulk(op.sink(), Slice(text, static_cast<uint32_t>(end.ptr - text)));
        }
    }
    const auto end = std::to_chars(text, text + sizeof(text), score,
                                   std::chars_format::general, digits);
    reply_bulk(op.sink(), Slice(text, static_cast<uint32_t>(end.ptr - text)));
}

struct ScanPage {
    uint64_t cursor, count;
    Slice pattern;  // the ROB retains the arguments
    bool match;
    RowShape shape;
    uint64_t payload, entries;  // at the pin, for sizing a page without MATCH
};

// A compact position would have no meaning after promotion. Always finish the block.
// The three compact pins are PackedRows, including the decoder for an integer set.
struct CompactScan {
    using Id = uintptr_t;
    std::shared_ptr<PackedRows> rows;
    PinnedRow row(uintptr_t i) const { return rows->row(i); }
};

template <class Source>
class PageRows {
    static constexpr bool compact = std::is_same_v<Source, CompactScan>;
    using Id = typename Source::Id;
    ScanPage page_;
    std::deque<Id> ids_;
    uint64_t met_ = 0, homes_ = 0, bytes_ = 0;

    template <bool live>
    static PinnedRow resolve(Source& source, Id id) {
        if constexpr (live) return source.live_row(id);
        else return source.row(id);
    }

    template <bool live>
    void visit(Source& source, Id id) {
        ++met_;
        if constexpr (requires { source.hidden(id); })
            if (source.hidden(id)) return;
        if (page_.match) {
            const auto row = resolve<live>(source, id);
            if (!command_glob_match(page_.pattern, row.name)) return;
            bytes_ += row.name.n;
            if (page_.shape == RowShape::Flat) bytes_ += row.value.n;
            if (page_.shape == RowShape::Score) bytes_ += kDoubleTextMax;
        }
        ids_.push_back(id);
    }

    // One public cursor step includes all the homes that split from the smaller one.
    // Charge probes, so that long chains also spend the worker's grant.
    template <bool live, class Index>
    bool walk(Source& source, const Index& index, uint64_t left, uint64_t& used) {
        const auto limit = scan_home_limit(page_.count);
        const auto found = [&](uintptr_t row, uint32_t slot) {
            if constexpr (std::is_integral_v<Id>) visit<live>(source, row);
            else visit<live>(source, Id{static_cast<uint32_t>(row), slot});
        };
        do {
            page_.cursor = index.scan_rows(page_.cursor, found, homes_, used);
            if (!page_.cursor || met_ >= page_.count || homes_ >= limit) return true;
        } while (used < left);
        return false;
    }

    template <bool live>
    uint64_t write(Op& op, Source& source, uint64_t left) {
        const uint64_t n = std::min<uint64_t>(left, ids_.size());
        for (uint64_t i = 0; i < n; ++i) {
            const auto row = resolve<live>(source, ids_.front());
            ids_.pop_front();
            reply_bulk(op.sink(), row.name);
            if (page_.shape == RowShape::Flat) reply_bulk(op.sink(), row.value);
            if (page_.shape == RowShape::Score) scan_score(op, row.score, !compact);
        }
        return n;
    }

public:
    explicit PageRows(ScanPage page) : page_(page) {}
    bool gather(Source& source, uint64_t left, uint64_t& used) {
        if constexpr (compact) {
            const auto end = std::min(met_ + left, source.rows->count);
            used = end - met_;
            while (met_ < end) visit<false>(source, met_);
            page_.cursor = 0;
            return met_ == source.rows->count;
        } else {
            if (auto table = source.live_table()) return walk<true>(source, *table, left, used);
            return walk<false>(source, source, left, used);
        }
    }
    slices::Kind header(Op& op) const {
        const auto strings = ids_.size() * (page_.shape == RowShape::Name ? 1 : 2);
        scan_header(op, page_.cursor, strings);
        // A hint only. Without MATCH the walk need not fetch any row text.
        uint64_t bytes = bytes_;
        if (!page_.match && page_.entries) {
            bytes = uint64_t(slices::Wide(page_.payload) * ids_.size() / page_.entries);
            if (page_.shape == RowShape::Score) bytes += ids_.size() * (kDoubleTextMax - sizeof(double));
        }
        auto sink = op.sink();
        constexpr auto framing = sizeof("$4294967295\r\n\r\n") - 1;
        sink.expect(bytes + strings * framing + reply_header_room(sink, 0));
        return slices::sized(slices::ReplyRow, bytes, ids_.size());
    }
    bool empty() const { return ids_.empty(); }
    uint64_t emit(Op& op, Source& source, uint64_t left) {
        // A write can intervene between gathering an identity and emitting it.
        if constexpr (!compact)
            if (auto table = source.live_table()) return write<true>(op, source, left);
        return write<false>(op, source, left);
    }
};

template <class Source>
LongWork scan_work(Op& op, slices::Kind kind, ScanPage page, Source source) {
    PageRows<Source> rows(page);
    uint64_t left = co_await kind;
    for (;;) {
        uint64_t used = 0;
        const bool done = rows.gather(source, left, used);
        left = co_await Units{used};
        if (done) break;
    }
    if (op.reply.failed()) co_return;
    left = co_await rows.header(op);
    while (!rows.empty() && !op.reply.failed())
        left = co_await Units{rows.emit(op, source, left)};
}

// The copy is optional. A refusal precedes any reply bytes, so the
// handler can still walk the compact object directly.
inline bool scan_compact_in_slices(Op& op, slices::Kind kind, ScanPage page, PinnedReadPtr pin) {
    if (!pin) return false;
    CompactScan source{std::static_pointer_cast<PackedRows>(std::move(pin))};
    yield_work(op, kind, scan_work(op, kind, page, std::move(source)));
    return true;
}

}  // namespace tomo
