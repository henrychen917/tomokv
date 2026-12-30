// Replies made of the rows of one container, in slices: the only two there are (docs/design/long-reads.md).
//
// A handler answers a small range itself, in its own loop. When collection_yielding() says that the
// rows are more than one slice, it pins them and leaves the rest to one of these.
#pragma once
#include "long_yield.h"
#include "pinned_read.h"
#include "../exec/op.h"
#include "../net/resp.h"

namespace tomo {

// The parts of a reply in memory that is there already. The place goes in and out by value: as a reference
// it would lie in memory, and each byte would wait for the one before it.
[[gnu::always_inline]] inline char* put_header(char* out, char mark, uint64_t n) {
    *out++ = mark;
    if (n < 10) *out++ = static_cast<char>('0' + n);
    else out += u64_to_dec(out, n);
    *out++ = '\r';
    *out++ = '\n';
    return out;
}
[[gnu::always_inline]] inline char* put_bulk(char* out, const char* text, uint32_t n) {
    out = put_header(out, '$', n);
    bytes_copy(out, text, n);
    out += n;
    *out++ = '\r';
    *out++ = '\n';
    return out;
}

// Bulk strings one after the other. Room is taken for a gather of lines at a time: to ask for it and to give the
// rest back with every string costs as much as writing a short one. Not for a sink that debits what is asked for
// (Sink::bounded).
class BulkWriter {
    static constexpr size_t kHeader = 24;  // a mark, a 64-bit number and the line end
    static constexpr size_t kGather = rounds::width * slices::kLine;
    Op::Sink sink_;
    char *start_ = nullptr, *out_ = nullptr, *end_ = nullptr;

    [[gnu::noinline]] void more(size_t n) {
        done();
        n = std::max(n, kGather);
        start_ = out_ = sink_.reserve(n);
        end_ = start_ ? start_ + n : nullptr;
    }

public:
    // A direct reply may fit inline. Take room a gather at a time only
    // when even empty bulk strings will fill at least the first gather.
    static bool fits_gather(Op& op, uint64_t strings) {
        return strings > (kGather - 1) / (sizeof("$0\r\n\r\n") - 1) && !op.sink().bounded();
    }
    explicit BulkWriter(Op& op) : sink_(op) {}
    ~BulkWriter() { done(); }
    BulkWriter(const BulkWriter&) = delete;
    BulkWriter& operator=(const BulkWriter&) = delete;
    void done() {
        if (start_) sink_.advance(static_cast<size_t>(out_ - start_));
        start_ = out_ = end_ = nullptr;
    }
    void array(uint64_t n) {
        if (static_cast<size_t>(end_ - out_) < kHeader) [[unlikely]] more(kHeader);
        if (start_) [[likely]] out_ = put_header(out_, '*', n);
    }
    void bulk(Slice text) {
        if (static_cast<size_t>(end_ - out_) < text.n + kHeader + 2) [[unlikely]] more(text.n + kHeader + 2);
        if (start_) [[likely]] out_ = put_bulk(out_, text.p, text.n);
    }
};

inline void reply_row(Op& op, const PinnedRow& row, RowShape shape) {
    if (shape == RowShape::Nested || (shape == RowShape::Score && op.resp3())) reply_array_header(op.sink(), 2);
    if (shape != RowShape::Value) reply_bulk(op.sink(), row.name);
    if (shape == RowShape::Score) reply_double(op.sink(), row.score, op.resp3());
    else if (shape != RowShape::Name) reply_bulk(op.sink(), row.value);
}

// A cursor is written once, as a loop over its rows: `each(n, fn)`. Whoever wants the rows and the reply get a
// copy of that loop each, with what they do inside: a call per row costs as much as answering a small row.
// Nobody writes while a slice runs, so a cursor may find out before the loop what then holds for all of it.
template <class Rows, class Base = PinnedRead>
struct RowCursor : Base {
    using Base::Base;
    [[gnu::flatten]] void next(uint32_t n, RowSink sink) final {
        static_cast<Rows*>(this)->each(n, [&](const PinnedRow& row) { sink(row); });
    }
    [[gnu::flatten]] void reply(Op& op, uint32_t n, RowShape shape) final {
        auto* const rows = static_cast<Rows*>(this);
        if (shape == RowShape::Score || op.sink().bounded())
            return rows->each(n, [&](const PinnedRow& row) { reply_row(op, row, shape); });
        BulkWriter out(op);
        if (shape == RowShape::Name) return rows->each(n, [&](const PinnedRow& row) { out.bulk(row.name); });
        rows->each(n, [&](const PinnedRow& row) {
            if (shape == RowShape::Nested) out.array(2);
            if (shape != RowShape::Value) out.bulk(row.name);
            out.bulk(row.value);
        });
    }
    // `row(index)` is any row, and `ask(step, index)` the lines on the way to it, one after the other: each is
    // the address of the next.
    [[gnu::flatten]] void reply_picked(Op& op, const uint64_t* index, uint32_t n, RowShape shape) final {
        auto* const rows = static_cast<Rows*>(this);
        if constexpr (requires { rows->ask(0u, *index); })
            for (uint32_t step = 0; step < 3; ++step)
                for (uint32_t i = 0; i < n; ++i) rows->ask(step, index[i]);
        if constexpr (requires { rows->row(*index); })
            for (uint32_t i = 0; i < n; ++i) reply_row(op, rows->row(index[i]), shape);
        else std::abort();
    }
};

// The entry of a Compact whose length begins at `p`: seven bits to a byte, then so many bytes.
inline Slice packed_entry(const char* p) {
    uint32_t n = uint8_t(*p) & 0x7f;
    for (unsigned shift = 7; *p++ & 0x80; shift += 7) n |= uint32_t(uint8_t(*p) & 0x7f) << shift;
    return Slice(p, n);
}

// A pin owns its place and its scratch space. Only the packed bytes and their index
// can be shared. Both have the order of the block, even for a reversed range.
class CompactView;
struct PackedBlock {
    struct Span {
        uint32_t at, n;
    };
    using Decode = PinnedRow (*)(Slice entry, char* text);
    slices::Kind kind;
    Decode decode;
    std::vector<char> data;
    uint32_t rows;
    uint64_t bytes;  // of the entries without their lengths

    PackedBlock(slices::Kind k, const CompactView& from, Decode read);
    ~PackedBlock();
    bool same(slices::Kind k, const CompactView& from, Decode read) const;
    size_t storage() const;
    // Where each row lies, for a reader that asks for rows by their number: the first one that does writes it
    // down. That takes as long as to read the rows, so whoever reads on from the front does without.
    const Span* spans() const { return spans_.empty() ? index() : spans_.data(); }

private:
    mutable std::vector<Span> spans_;  // has its room from the start: to fill it cannot fail
    [[gnu::cold]] [[gnu::noinline]] const Span* index() const;
};

// The place in a block and its rows one by one. PackedRowsOf writes the whole reply.
class PackedRows : public PinnedRead {
protected:
    std::shared_ptr<const PackedBlock> block_;
    std::vector<uint32_t> hidden_;
    uint64_t first_, next_ = 0;
    const char* at_;  // the next entry of a reader that goes forward and shows every row
    bool reverse_;
    char text_[24];  // a 64-bit integer as text

    Slice entry(uint64_t i) const {
        const auto& s = block_->spans()[i];
        return Slice(block_->data.data() + s.at, s.n);
    }
    uint64_t shown(uint64_t index) const {
        if (!hidden_.empty())
            index += std::upper_bound(hidden_.begin(), hidden_.end(), index) - hidden_.begin();
        return reverse_ ? first_ - index : first_ + index;
    }

public:
    PackedRows(slices::Kind k, const CompactView& from, PackedBlock::Decode decode,
               uint64_t first, uint64_t rows, bool reverse, std::vector<uint32_t> hidden = {});
    PinnedRow row(uint64_t index) { return block_->decode(entry(shown(index)), text_); }
};

// The decoder is a type here, so that it becomes part of the loop over the rows: a call per row costs a
// quarter of a small row, and a read that was set aside should cost no more than a direct one.
template <class Decode>
class PackedRowsOf final : public RowCursor<PackedRowsOf<Decode>, PackedRows> {
    PinnedRow read(Slice entry) { return Decode{}(entry, this->text_); }

public:
    using RowCursor<PackedRowsOf<Decode>, PackedRows>::RowCursor;
    PinnedRow row(uint64_t index) { return read(this->entry(this->shown(index))); }
    template <class Fn>
    void each(uint32_t n, Fn&& fn) {
        uint64_t i = this->next_;
        this->next_ += n;
        if (!this->hidden_.empty()) {
            while (n--) fn(row(i++));
        } else if (this->reverse_) {
            while (n--) fn(read(this->entry(this->first_ - i++)));
        } else {
            const char* at = this->at_;
            while (n--) {
                const Slice entry = packed_entry(at);
                at = entry.p + entry.n;
                fn(read(entry));
            }
            this->at_ = at;
        }
    }
};

template <class Decode>
PinnedReadPtr pin_packed(slices::Kind kind, const CompactView& from, Decode decode, uint64_t first, uint64_t rows,
                         bool reverse, std::vector<uint32_t> hidden = {}) {
    return std::make_shared<PackedRowsOf<Decode>>(kind, from, +decode, first, rows, reverse, std::move(hidden));
}

// All rows of the cursor, behind the header that the handler has written.
// False: `rows` is null, nothing has been written, the handler goes on by itself.
[[gnu::cold]] [[gnu::noinline]] bool reply_rows_in_slices(Op& op, PinnedReadPtr rows, RowShape shape);

// `picks` rows drawn at random, behind the header: each at most once (`unique`), or every time from all
// of them. `seed` is a draw from the generator of the container's type.
[[gnu::cold]] [[gnu::noinline]] bool reply_picks_in_slices(Op& op, PinnedReadPtr rows, RowShape shape,
                                                           uint64_t picks, bool unique, uint64_t seed);

// About the bytes of a reply of `count` rows that have `bytes` bytes together, rather more than fewer:
// for Sink::expect.
uint64_t long_reply_bytes(uint64_t count, uint64_t bytes, RowShape shape);

// Many bytes into the reply, a gather of lines at a time. Above some 2 KB the C library takes "rep movsb",
// and that needs twenty times as long on some processors (Zen 4) when the target lies a few bytes further
// into its page than the source. Two buffers of one size, one with a header in front, always lie like that.
inline void append_lines(Op& op, const char* from, size_t n) {
    constexpr size_t kGather = rounds::width * slices::kLine;
    auto sink = op.sink();
    for (size_t at = 0; at < n; at += kGather) sink.append(from + at, std::min(n - at, kGather));
}

// `n` bytes from `from` on as the body of a bulk string whose header is written, with its line end: a part
// of a large string, or of a text that the work has built.
LongWork reply_long_bytes(Op& op, PinnedBytesPtr bytes, uint64_t from, uint64_t n);
}  // namespace tomo
