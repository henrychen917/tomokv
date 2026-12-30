#include "long_reply.h"

#include <cstdlib>
#include <limits>
#include <new>
#include <string>

#include "../core/round.h"
#include "../core/shard.h"
#include "../exec/op.h"
#include "../net/client_storage.h"
#include "../net/resp.h"
#include "../store/kvobj.h"
#include "t_hash_readlocal.h"

namespace tomo {

// The worker keeps just its newest copy. It never borrows an object address or
// registers with a writer. A reader can outlive both this reference and the key.
namespace {
thread_local std::shared_ptr<const PackedBlock> newest;
}

void release_packed_rows() { newest.reset(); }

size_t PackedBlock::storage() const {
    return client_storage::shared_object<PackedBlock>() + client_storage::heap(data) +
           client_storage::heap(spans_);
}

PackedBlock::PackedBlock(slices::Kind k, const CompactView& from, Decode read)
    : kind(k), decode(read), rows(from.size()), bytes(from.payload_bytes()) {
    const char* const packed = reinterpret_cast<const char*>(from.data());
    data.assign(packed, packed + from.encoded_bytes());
    spans_.reserve(rows);
    // Optional storage must never start a shortage round. On refusal the handler
    // answers directly. Nothing that can throw follows the successful charge.
    if (!output_limit::credit.take(storage(), false)) throw std::bad_alloc();
}

PackedBlock::~PackedBlock() { output_limit::credit.give(storage()); }

const PackedBlock::Span* PackedBlock::index() const {
    const char* const base = data.data();
    for (const char* at = base; spans_.size() < rows;) {
        const Slice entry = packed_entry(at);
        spans_.push_back({static_cast<uint32_t>(entry.p - base), entry.n});
        at = entry.p + entry.n;
    }
    return spans_.data();
}

bool PackedBlock::same(slices::Kind k, const CompactView& from, Decode read) const {
    return kind == k && decode == read && data.size() == from.encoded_bytes() &&
           rows == from.size() &&
           (data.empty() || std::memcmp(data.data(), from.data(), data.size()) == 0);
}

PackedRows::PackedRows(slices::Kind k, const CompactView& from, PackedBlock::Decode decode,
                       uint64_t first, uint64_t rows, bool reverse, std::vector<uint32_t> hidden)
    : hidden_(std::move(hidden)), first_(first), reverse_(reverse) {
    if (!newest || !newest->same(k, from, decode))
        newest = std::make_shared<PackedBlock>(k, from, decode);
    block_ = newest;
    kind = k;
    count = rows - hidden_.size();
    // Hidden row i has this many visible predecessors. Equal numbers skip
    // consecutive hidden fields together, including on a random pick.
    for (size_t i = 0; i < hidden_.size(); ++i) hidden_[i] -= i;
    bytes = uint64_t(slices::Wide(block_->bytes) * rows / std::max<uint32_t>(block_->rows, 1));
    at_ = block_->data.data();
    CompactView::Entry entry;
    if (first && !reverse && from.at(static_cast<uint32_t>(first), entry)) at_ += from.logical(entry);
}

PinnedBytes::~PinnedBytes() {
    if (store) store->unpin_text(data);
}
PinnedBytesPtr pin_bytes(Shard& shard, Slice value) try {
    auto bytes = std::make_shared<PinnedBytes>();
    bytes->version = shard.store().pin_text(value.p, value.n);
    bytes->store = &shard.store();
    bytes->data = value.p;
    bytes->size = value.n;
    return bytes;
} catch (const std::bad_alloc&) {
    return nullptr;
}

PinnedReadPtr pin_all(KvObj* object) {
    const uint32_t count = CollectionRef(object).entries();
    switch (static_cast<Type>(object->type)) {
        case Type::List: return pin_list(object, 0, count, false);
        case Type::Set: return pin_set(object);
        case Type::Hash: return pin_hash(object);
        case Type::Zset: return pin_zset(object, 1, count, false);
        default: return nullptr;
    }
}

namespace {

LongWork long_rows(Op& op, PinnedReadPtr rows, RowShape shape) {
    uint64_t left = co_await rows->reply_kind();
    // A hash that the readers of other workers are about to answer from a view: this read carries its build along,
    // as many rows for the view as for the reply, and both count for the slice.
    bool view = rows->views;
    for (uint64_t at = 0; at < rows->count && !op.reply.failed();) {
        const auto n = static_cast<uint32_t>(std::min(view ? std::max<uint64_t>(left / 2, 1) : left, rows->count - at));
        rows->reply(op, n, shape);
        at += n;
        view = view && read_local_hash_beside(*rows->views, op.hash, n);
        left = co_await Units{view ? 2 * n : n};
        // Room for the rest when its turn has come: a command that still waits holds one slice of its reply.
        if (at == n) op.sink().expect(long_reply_bytes(rows->count, rows->bytes, shape));
    }
}

// xorshift64* of its own: the draws of a paused command never depend on what runs in between.
struct Draw {
    uint64_t state;
    uint64_t below(uint64_t bound) {
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        return uint64_t((slices::Wide(state * 0x2545f4914f6cdd1dULL) * bound) >> 64);
    }
};

LongWork long_picks(Op& op, PinnedReadPtr rows, RowShape shape, uint64_t picks, bool unique, uint64_t seed) {
    Draw draw{seed ? seed : 1};
    uint64_t left = 0;
    // A search for every pick takes log2 of the rows. When that is more than a step for each row, their places
    // are noted first.
    if (rows->searches() && picks > rows->count / std::bit_width(rows->count)) {
        left = co_await rows->reply_kind();
        for (uint64_t at = 0; at < rows->count;) {
            const uint64_t n = std::min(left, rows->count - at);
            rows->note(static_cast<uint32_t>(n));
            at += n;
            left = co_await Units{n};
        }
    }
    // The next `n` picks, a gather at a time.
    const auto answer = [&](uint64_t n, auto&& next) {
        uint64_t index[rounds::width];
        while (n && !op.reply.failed()) {
            const auto some = static_cast<uint32_t>(std::min<uint64_t>(n, rounds::width));
            for (uint32_t i = 0; i < some; ++i) index[i] = next();
            rows->reply_picked(op, index, some, shape);
            n -= some;
        }
    };
    left = co_await slices::sized(slices::Pick, rows->bytes, rows->count);
    const uint64_t bytes = long_reply_bytes(picks, uint64_t(slices::Wide(rows->bytes) * picks / rows->count), shape);
    if (!unique) {
        for (uint64_t at = 0; at < picks && !op.reply.failed();) {
            const uint64_t n = std::min(left, picks - at);
            answer(n, [&] { return draw.below(rows->count); });
            at += n;
            left = co_await Units{n};
            // As in long_rows. The count is only the word of the client: believed up to B times the container.
            if (at == n && picks / rounds::width <= rows->count) op.sink().expect(bytes);
        }
        co_return;
    }
    // Floyd's selection: one draw and one bit per pick, every subset equally likely. The bits are
    // zeroed by the page, as they are touched.
    struct Free {
        void operator()(uint64_t* p) const { std::free(p); }
    };
    std::unique_ptr<uint64_t, Free> taken(
        static_cast<uint64_t*>(std::calloc(rows->count / 64 + 1, sizeof(uint64_t))));
    if (!taken) throw std::bad_alloc();
    for (uint64_t j = rows->count - picks; j < rows->count && !op.reply.failed();) {
        const uint64_t n = std::min(left, rows->count - j);
        answer(n, [&] {
            uint64_t pick = draw.below(j + 1);
            if (taken.get()[pick / 64] >> (pick % 64) & 1) pick = j;
            taken.get()[pick / 64] |= uint64_t{1} << (pick % 64);
            ++j;
            return pick;
        });
        left = co_await Units{n};
        if (j == rows->count - picks + n) op.sink().expect(bytes);
    }
}

}  // namespace

uint64_t long_reply_bytes(uint64_t count, uint64_t bytes, RowShape shape) {
    const uint64_t text = 1 + std::to_string(count ? bytes / count : 0).size() + 2 + 2;  // $n CRLF ... CRLF
    const uint64_t parts = shape == RowShape::Name || shape == RowShape::Value ? 1 : 2;
    const uint64_t score = shape == RowShape::Score ? std::numeric_limits<double>::max_digits10 : 0;
    return bytes + count * (parts * text + score + (shape == RowShape::Nested ? 4 : 0));
}

LongWork reply_long_bytes(Op& op, PinnedBytesPtr bytes, uint64_t from, uint64_t n) {
    uint64_t left = co_await slices::sized(slices::ReplyRow, slices::kLine, 1);
    bool room = false;
    for (uint64_t at = 0; at < n && !op.reply.failed();) {
        const uint64_t some = std::min<uint64_t>(n - at, left > n / slices::kLine ? n : left * slices::kLine);
        const auto run = bytes->run(from + at, some);
        append_lines(op, run.p, run.n);
        at += run.n;
        left = co_await Units{slices::lines(run.n)};
        if (!std::exchange(room, true)) op.sink().expect(n - at + 2);  // as in long_rows
    }
    op.sink().append("\r\n", 2);
}

bool reply_rows_in_slices(Op& op, PinnedReadPtr rows, RowShape shape) try {
    if (!rows) return false;
    const auto kind = rows->reply_kind();
    // Of names alone, or values alone, it is not known without a walk how many bytes they have.
    const bool both = shape != RowShape::Name && shape != RowShape::Value;
    long_yield_hook.later = long_reply_bytes(rows->count, both ? rows->bytes : 0, shape);
    rows->views = hash_view_shard;
    yield_work(op, kind, long_rows(op, std::move(rows), shape));
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

bool reply_picks_in_slices(Op& op, PinnedReadPtr rows, RowShape shape, uint64_t picks, bool unique,
                           uint64_t seed) try {
    if (!rows) return false;
    // Each row is at least an empty string. A reply that cannot exist must not hold a version until
    // the memory runs out.
    if (picks > (PTRDIFF_MAX - op.reply.size()) / (sizeof("$0\r\n\r\n") - 1)) {
        op.clear_reply();
        reply_err(op.sink(), "ERR value is out of range");
        return true;
    }
    const auto kind = slices::sized(slices::Pick, rows->bytes, rows->count);
    yield_work(op, kind, long_picks(op, std::move(rows), shape, picks, unique, seed));
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

}  // namespace tomo
