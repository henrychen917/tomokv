// Boot-selected wrappers only. The original hash tables and handlers stay unchanged.
#pragma once
#include "command.h"

namespace tomo {
struct HashReadView;
void read_local_hash_read(Shard& shard, Op& op);
void read_local_hash_write(Shard& shard, Op& op);
// Reader-only: view is protected by the caller's QSBR rotation; null means key miss.
void read_local_hash_reply(Op& op, const HashReadView* view);
// Cold registry invariant, also used by the registry unit's rejected-row checks.
bool command_hash_view_row_valid(const CommandSpec& row, uint64_t categories, bool armed);

template <CmdHandler Inner>
void rl_hash_read_row(Shard& shard, Op& op) {
    Inner(shard, op);
    read_local_hash_read(shard, op);
}
template <CmdHandler Inner>
void rl_hash_write_row(Shard& shard, Op& op) {
    Inner(shard, op);
    read_local_hash_write(shard, op);
}
}  // namespace tomo
