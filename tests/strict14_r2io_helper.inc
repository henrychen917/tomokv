// STRICT14 R2IO: in the strict engine the owner that completes a lean wave's last fragment hands
// round 2 to the reader's coordinator IO (a StrictLeanRound2 node on the IO's retry lane) instead of
// running it inline. Forced schedules written for round 2 on the last owner call this right after
// that last completion: it runs the IO's retry-lane pass (production multi_owner_pass_entry) when,
// and only when, the lane holds nothing but such hand-offs, so the schedule continues from the same
// state as before (a retry wave posted, an owner validation wave posted, a claim fallback queued,
// or the reader accepted). Outside the strict engine it does nothing.
static void strict14_round2_here(Strict3& s) {
#if TOMO_STRICT_BUILD
    auto* head = s.f.server.multi_retry_lane(s.f.io_id).head.load();
    if (!head) return;
    for (auto* node = head; node; node = node->next)
        if (node->kind != MultiRetryNode::Kind::StrictLeanRound2) return;  // not ours to run here
    multi_retry_lane_note_pending();
    multi_owner_pass_entry(s.f.io);
#else
    (void)s;
#endif
}
// The same where the lane already holds other IO work (a claim fallback waiting for an older op of
// its connection): runs the IO's whole retry-lane pass when a round-2 hand-off is queued, as the
// production IO would on its next pass (the other nodes get that pass too).
static void strict14_round2_lane(Strict3& s) {
#if TOMO_STRICT_BUILD
    bool round2 = false;
    for (auto* node = s.f.server.multi_retry_lane(s.f.io_id).head.load(); node; node = node->next)
        round2 |= node->kind == MultiRetryNode::Kind::StrictLeanRound2;
    if (!round2) return;
    multi_retry_lane_note_pending();
    multi_owner_pass_entry(s.f.io);
#else
    (void)s;
#endif
}
