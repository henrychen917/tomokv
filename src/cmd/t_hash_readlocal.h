// Boot-selected wrappers only. The original hash tables and handlers stay unchanged.
#pragma once
#include "command.h"
#include "long_yield.h"
#include "../exec/op.h"

namespace tomo {
struct HashReadView;
// Fetches what the next one looks at, while the command runs.
void read_local_hash_prefetch(Shard& shard, const Op& op);
// The owner has answered a read: `written` bytes in this step, and about `whole` when its slices are over.
void read_local_hash_read(Shard& shard, Op& op, uint64_t written, uint64_t whole);
void read_local_hash_write(Shard& shard, Op& op);
// A long read of a whole hash is at its rows: a view of it that is under way gets as many. False: there is none.
bool read_local_hash_beside(Shard& shard, uint64_t hash, uint32_t rows);
// While a handler of these rows runs: its shard, for PinnedRead::views.
inline constinit thread_local Shard* hash_view_shard = nullptr;
struct HashViewScope {
    explicit HashViewScope(Shard& shard) { hash_view_shard = &shard; }
    ~HashViewScope() { hash_view_shard = nullptr; }
};
// Reader-only: view is protected by the caller's QSBR rotation; null means key miss.
void read_local_hash_reply(Op& op, const HashReadView* view);
// Whether a reader may answer this from the view at once. If not, the owner does, and in slices.
bool read_local_hash_fits(const Op& op, const HashReadView& view);
// Cold registry invariant, also used by the registry unit's rejected-row checks.
bool command_hash_view_row_valid(const CommandSpec& row, uint64_t categories, bool armed);

template <CmdHandler Inner>
void rl_hash_read_row(Shard& shard, Op& op) {
    read_local_hash_prefetch(shard, op);
    const uint64_t before = op.direct_len + op.reply.size();
    long_yield_hook.later = 0;
    HashViewScope scope(shard);
    // The whole reply counts, also what the slices of a long read write later. In a plain run of the owner such
    // a read leaves its handler by an exception.
    const auto book = [&] {
        read_local_hash_read(shard, op, op.direct_len + op.reply.size() - before, long_yield_hook.later);
    };
    try {
        Inner(shard, op);
    } catch (const LongRead&) {
        book();
        throw;
    }
    book();
}
template <CmdHandler Inner>
void rl_hash_write_row(Shard& shard, Op& op) {
    Inner(shard, op);
    read_local_hash_write(shard, op);
}
}  // namespace tomo
