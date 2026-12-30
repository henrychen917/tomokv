// Owner doorbell helpers included textually inside ExLoop by core/ex_loop.h.
// Every translation unit including ex_loop.h directly or through io_loop.h compiles
// them; fused_owner_turn is instantiated only by the Fused IO loops
// in genthread.cc and reorder.cc. A fused IO rotation has two extra owner-service opportunities;
// they use the same admission, batching and execution protocol as its full pass.
// Producers raise the bell with ThreadCtx::raise<Door::Owner>(); the physical owner takes it down
// before service so a concurrent arrival remains visible at the next boundary.
bool fused_owner_ready() const {
    return fused_owner_bells[self_->id()].runnable.load(std::memory_order_relaxed);
}
template <bool Reordered = false>
__attribute__((noinline)) uint32_t fused_owner_turn() {
    // Take before servicing: a concurrent arrival after the take remains
    // set for the next boundary. Using the complete pass preserves LB,
    // snapshots, read-local publication and cross-shard commit flushing.
    if (!fused_owner_bells[self_->id()].runnable.exchange(false, std::memory_order_acquire))
        return 0;
    ++exec1s_counters[self_->id()].extra_passes;
    if constexpr (Reordered)
        return r7_fused_baseline_pass();
    else
        return fused_baseline_pass();
}
void ring_fused_owner() {
    // For the next pass of this worker. A peer's bell that rises in between must not be hidden
    // under a plain store: the take would then not see what the peer had published.
    auto& bell = fused_owner_bells[self_->id()].runnable;
    if (!bell.load(std::memory_order_relaxed)) bell.exchange(true, std::memory_order_acq_rel);
}
