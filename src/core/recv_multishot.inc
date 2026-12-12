// Included inside IoLoop. Receive for plain TCP connections on the io_uring engine: one
// IORING_RECV_MULTISHOT request per connection, fed by this loop's provided-buffer ring
// (default auto: 64..128 x 4 KiB; setting 0: 512 x 4 KiB), switched to plain single-shot recv
// for large receives only with setting 0 (below msr_arm). Always on; a kernel or ring
// that refuses it leaves the thread (or the connection) on single-shot recv. The marked
// completion entry on_recv_multishot lives in io_loop.h so the R7 envelope mirrors its parser
// call. --uring-recv-ring != 0 keeps multishot and optionally resizes between two groups;
// the group bit belongs to the request/FIFO until both are empty. TLS (including kTLS) and AF_UNIX connections, epoll, accept and send paths are unchanged.
//
// Why: a single-shot recv re-armed right after a reply usually finds no data yet, so io_uring
// arms an internal poll and re-runs the recv from task work. One multishot request per
// connection stays armed across completions instead.
//
// Invariants (Client::msr_* in net/conn.h):
//  - The kernel never holds a pointer into Client::rbuf. Each completion's bytes are copied into
//    it through read_space/commit_read, the single-shot commit path, so the parser, ROB and
//    argv Slices see exactly what a single-shot recv would have written; the read buffer still
//    resets/grows only at ROB quiescence, while the request stays armed.
//  - recv_armed()/kMsrArmed are the Client lifetime fence and clear only on the completion
//    without IORING_CQE_F_MORE. close (safe_to_release), reap_dead and migration wait for it
//    exactly as for a single-shot recv; shutdown_on_issuer's cancel-all ends every request.
//  - No byte is lost, duplicated or reordered: bytes that do not fit are parked as a slice
//    (buffer, offset, length) at the tail of the connection's FIFO and every later completion
//    queues behind it. A buffer returns to the ring only when the kernel is done with it and no
//    parked slice references it (RecvBufferRing::release_if_idle). With pass-requests enabled,
//    parked bytes own a copy and release their buffer immediately; FIFO and close fences persist.
//  - Backpressure: the first parked slice cancels the request, so the socket buffer and TCP
//    flow control hold the rest, as when the single-shot path leaves its recv unarmed. Parked
//    bytes are delivered in flush_ready before its re-parse; the request is re-armed from
//    arm_recv once the FIFO is empty. ENOBUFS (empty ring) ends a request the same way, and its
//    connection then takes one single-shot recv into its read buffer before multishot again
//    (msr_bridge): re-arming multishot alone can lose the buffer race on every pass.
//  - Parked slices never cross threads: a transfer copies them into the read buffer first
//    (the ROB is quiescent, so the buffer may grow to the query-buffer limit).
    static_assert(RecvBufferRing::kNoSlice == Client::kMsrNone, "one 'no parked slice' id");

    unsigned msr_group(const Client* c) const { return (c->msr_flags() & Client::kMsrGroup) ? 1 : 0; }
    RecvBufferRing& msr_buffers(const Client* c) {
        return msr_group(c) ? recv_ring_controls[self_->id()]->alternate : msr_ring_;
    }
    RecvBufferRing& msr_group_buffers(unsigned group) {
        return group ? recv_ring_controls[self_->id()]->alternate : msr_ring_;
    }

    // Register before publishing the new arming group. Old requests keep their bit until
    // their terminal CQE AND FIFO drain; cancellation acknowledgements are never a fence.
    [[gnu::cold, gnu::noinline]] void msr_ring_pass(uint64_t now) {
        auto& state = *recv_ring_controls[self_->id()];
        if (!state.automatic) return;
        if (state.retiring >= 0) {
            for (Client* c : self_->clients())
                if (c->msr_armed() && msr_group(c) == unsigned(state.retiring)) msr_cancel(c);
            if (state.can_retire()) {
                const int rc = io_uring_unregister_buf_ring(ring_.raw(), state.retiring);
                if (rc < 0) {
                    RecvMultishotCounters::bump(state.failures);
                    return;  // retain mapped storage and retry; never unmap registered buffers
                }
                msr_group_buffers(state.retiring).release();
                state.retiring = -1;
                RecvMultishotCounters::bump(state.retired);
            }
        }
        const uint32_t count = state.target(now, self_->clients().size(),
            msr_stats_->completions.load(std::memory_order_relaxed),
            msr_stats_->enobufs.load(std::memory_order_relaxed));
        if (!count) return;
        const unsigned next = state.current ^ 1;
        if (msr_group_buffers(next).setup(ring_.raw(), count, 4096, next) < 0) {
            RecvMultishotCounters::bump(state.failures);
            return;
        }
        const auto old = state.size.load(std::memory_order_relaxed);
        state.retiring = state.current;
        state.current = next;
        state.size.store(count, std::memory_order_relaxed);
        RecvMultishotCounters::bump(count > old ? state.grows : state.shrinks);
        for (Client* c : self_->clients())
            if (c->msr_armed() && msr_group(c) == unsigned(state.retiring)) msr_cancel(c);
    }

    // Boot, on this loop's issuer thread (IoLoop::init) once the ring exists. A kernel that fails
    // the once-per-process probe (net/recv_multishot.h) or a failed registration leaves this IO
    // thread on single-shot recv, with a warning; no connection is refused because of it.
    [[gnu::cold, gnu::noinline]] void msr_init() {
        msr_stats_ = &recv_multishot_counters[self_->id()];
        if (epoll_ || msr_ring_.active()) return;
        if (recv_multishot_supported() < 0) return;
        const int setting = std::atoi(cfg_process_value(srv_->cfg(),
            cfg_process_find(Slice("uring-recv-ring"))));
        const uint32_t count = setting ? (setting < 0 ? 64 : setting) : kRecvBufCount;
        const uint32_t size = setting ? 4096 : kRecvBufSize;
        const int rc = msr_ring_.setup(ring_.raw(), count, size);
        if (rc < 0) {
            std::fprintf(stderr,
                         "WARNING: io_uring worker %u: provided-buffer ring (%u x %u bytes) "
                         "failed: %s; this IO thread keeps single-shot recv\n",
                         self_->id(), count, size, std::strerror(-rc));
            return;
        }
        msr_on_ = true;
        RecvMultishotCounters& st = *msr_stats_;
        st.enabled.store(1, std::memory_order_relaxed);
        st.adaptive.store(setting == 0, std::memory_order_relaxed);
        if (setting) {
            auto state = std::make_unique<RecvRingControl>();
            state->automatic = setting < 0;
            state->size.store(count, std::memory_order_relaxed);
            recv_ring_controls[self_->id()] = std::move(state);
        }
    }

    // One store per loop pass makes this pass's returned buffers visible to the kernel. Called
    // after every CQE drain that can reach on_recv_multishot; cold paths publish themselves.
    void msr_publish() {
        if (__builtin_expect(msr_on_, false)) {
            msr_ring_.publish();
            if (auto* state = recv_ring_controls[self_->id()].get()) state->alternate.publish();
        }
    }

    // Offer a buffer back to the ring once nothing (kernel or parked slice) still uses it.
    void msr_release(Client* c, uint16_t bid) {
        if (bid != RecvBufferRing::kDetached) (void)msr_buffers(c).release_if_idle(bid);
    }
    uint32_t msr_slice_key(const Client* c, uint32_t index) const {
        return (msr_group(c) << 24) | index;
    }

    void msr_park(Client* c, uint16_t bid, uint32_t off, uint32_t len) {
        const uint32_t index = msr_buffers(c).slice_new(bid, off, len);
        if (auto* pass = pass_request_states[self_->id()].get()) {
            const char* src = msr_buffers(c).data(bid) + off;
            pass->parked.emplace(msr_slice_key(c, index), std::vector<char>(src, src + len));
            pass->held[c] += len;
            PassRequests::bump(pass->copies);
            PassRequests::bump(pass->copied_bytes, len);
            PassRequests::bump(pass->owned_bytes, len);
            msr_buffers(c).slice_detach(index);
        }
        if (c->msr_held())
            msr_buffers(c).slice(c->msr_tail()).next = index;
        else
            c->set_msr_head(index);
        c->set_msr_tail(index);
        c->msr_set(Client::kMsrParked);
        ++msr_held_;
        if (auto* state = recv_ring_controls[self_->id()].get()) ++state->slices[msr_group(c)];
        RecvMultishotCounters& st = *msr_stats_;
        RecvMultishotCounters::bump(st.holds);
        st.held.store(msr_held_, std::memory_order_relaxed);
        if (msr_held_ > st.held_hwm.load(std::memory_order_relaxed))
            st.held_hwm.store(msr_held_, std::memory_order_relaxed);
    }

    // Free the head slice and offer its buffer back to the ring.
    void msr_unpark_head(Client* c) {
        const uint32_t index = c->msr_head();
        const auto& slice = msr_buffers(c).slice(index);
        const uint32_t next = slice.next;
        if (slice.bid == RecvBufferRing::kDetached) {
            auto& pass = *pass_request_states[self_->id()];
            pass.consume(c, slice.len);
            pass.parked.erase(msr_slice_key(c, index));
        }
        if (next == RecvBufferRing::kNoSlice) {
            c->set_msr_head(Client::kMsrNone);
            c->set_msr_tail(Client::kMsrNone);
            c->msr_clear(Client::kMsrParked);
        } else {
            c->set_msr_head(next);
        }
        --msr_held_;
        if (auto* state = recv_ring_controls[self_->id()].get()) --state->slices[msr_group(c)];
        msr_stats_->held.store(msr_held_, std::memory_order_relaxed);
        msr_release(c, msr_buffers(c).slice_free(index));
    }

    // Copy parked bytes into the read buffer, oldest first, while read_space offers room
    // (growth only at ROB quiescence). Fully copied slices free their buffer references; the
    // returned buffers are published here. Returns the bytes committed; the caller owns the
    // query-buffer check and the parse.
    [[gnu::noinline]] uint64_t msr_deliver(Client* c) {
        if (c->rob().quiesced()) c->reset_rbuf_at_quiescence();  // no kernel pointer into rbuf
        uint64_t total = 0;
        while (c->msr_held()) {
            RecvBufferRing::Slice& s = msr_buffers(c).slice(c->msr_head());
            auto* pass = pass_request_states[self_->id()].get();
            const bool detached = s.bid == RecvBufferRing::kDetached;
            size_t avail = 0;
            char* dst = c->read_space(std::max<size_t>(kRbufInitial, s.len), avail,
                                      c->rob().quiesced(), proto_max_bulk_len_,
                                      query_buffer_limit(*c), queued_query_bytes(*c) - (detached ? s.len : 0));
            if (!dst) break;
            const uint32_t n = static_cast<uint32_t>(std::min<size_t>(avail, s.len));
            const char* src = detached ? pass->parked.at(msr_slice_key(c, c->msr_head())).data()
                                       : msr_buffers(c).data(s.bid);
            std::memcpy(dst, src + s.off, n);
            if (detached) pass->consume(c, n);
            c->commit_read(n);
            total += n;
            s.off += n;
            s.len -= n;
            if (s.len) break;  // the read buffer is full again
            msr_unpark_head(c);
        }
        if (total) RecvMultishotCounters::bump(msr_stats_->bytes, total);
        msr_buffers(c).publish();
        return total;
    }

    // Place one completion's bytes [off, off + len) of buffer bid: behind any parked bytes, else
    // straight into the read buffer (the common case: one memcpy). The caller offers the buffer
    // back afterwards. Returns true when bytes were committed.
    bool msr_place(Client* c, uint16_t bid, uint32_t off, uint32_t len) {
        if (__builtin_expect(c->msr_held(), false)) {
            msr_park(c, bid, off, len);
            return msr_deliver(c) != 0;
        }
        if (c->rob().quiesced()) c->reset_rbuf_at_quiescence();  // no kernel pointer into rbuf
        size_t avail = 0;
        char* dst = c->read_space(std::max<size_t>(kRbufInitial, len), avail, c->rob().quiesced(),
                                  proto_max_bulk_len_, query_buffer_limit(*c),
                                  queued_query_bytes(*c));
        const uint32_t n = dst ? static_cast<uint32_t>(std::min<size_t>(avail, len)) : 0;
        if (__builtin_expect(n != 0, true)) {
            std::memcpy(dst, msr_buffers(c).data(bid) + off, n);
            c->commit_read(n);
            RecvMultishotCounters::bump(msr_stats_->bytes, n);
        }
        if (__builtin_expect(n != len, false)) msr_park(c, bid, off + n, len - n);
        return n != 0;
    }

    // Ask the kernel to end this connection's request. Its final completion (-ECANCELED, or data
    // or EOF that won the race) clears the fence; the acknowledgement itself names no Client.
    // Without an SQE the next parked completion or close attempt retries.
    [[gnu::cold, gnu::noinline]] void msr_cancel(Client* c) {
        if (!c->msr_armed() || (c->msr_flags() & Client::kMsrCancel)) return;
        io_uring_sqe* s = ring_.sqe();
        if (!s) {
            self_->sig().sqe_starved++;
            receive_work_pending_ = true;
            return;
        }
        io_uring_prep_cancel64(s, ur_tag(UrKind::RecvMulti, c), 0);
        s->user_data = ur_tag(UrKind::MigrateCancel, nullptr);
        c->msr_set(Client::kMsrCancel);
        RecvMultishotCounters::bump(msr_stats_->cancels);
    }

    // arm_recv's receive choice for a live, unarmed, non-migrating eligible connection: arms its
    // multishot request, or returns true when the connection (single-shot state, kMsrSingle)
    // takes the plain single-shot recv into its read buffer, which arm_recv then arms as without
    // multishot. Either way nothing is armed while bytes are parked or an EOF is owed, so a
    // single-shot recv never overtakes bytes that a multishot request received before it.
    [[gnu::noinline]] bool msr_arm(Client* c) {
        // Parked bytes first. flush_ready delivers them before its re-parse; staying unarmed keeps
        // the connection active (flush_ready's `stuck`) and the rest of the input in the socket.
        if (c->msr_held()) return false;
        if (__builtin_expect(c->msr_flags() & Client::kMsrEof, false)) {
            // The request ended with EOF while bytes were parked; they are delivered now.
            c->msr_clear(Client::kMsrEof);
            receive_fin(c, true);
            return false;
        }
        if (auto* state = recv_ring_controls[self_->id()].get()) {
            c->msr_clear(Client::kMsrGroup);
            if (state->current) c->msr_set(Client::kMsrGroup);
        }
        // Adaptive single-shot state: back to multishot only after kRecvAdaptiveStreak small
        // single-shot receives in a row, onto an empty read buffer (so the first multishot
        // completion does not find unparsed input and switch straight back), and while the ring
        // has a buffer. The ENOBUFS bridge takes exactly one single-shot receive, then returns.
        if (__builtin_expect(c->msr_single(), false)) {
            const uint8_t streak = c->msr_streak();
            if (streak == kRecvBridgeArmed) return true;
            if (streak == kRecvBridgeDone) {
                c->set_msr_streak(0);
                c->msr_clear(Client::kMsrSingle);  // the bridge ended its turn: a re-arm
            } else {
                if (streak < kRecvAdaptiveStreak || c->rlen() != c->rpos() ||
                    msr_buffers(c).pinned() >= msr_buffers(c).count())
                    return true;
                c->set_msr_streak(0);
                c->msr_clear(Client::kMsrSingle | Client::kMsrEnded);  // a switch, not a re-arm
                RecvMultishotCounters::bump(msr_stats_->to_multishot);
            }
        }
        // Every buffer is pinned by parked bytes: an armed request could end in ENOBUFS. Bridge
        // instead of waiting for other connections to release them.
        if (__builtin_expect(msr_buffers(c).pinned() >= msr_buffers(c).count(), false)) {
            msr_bridge(c);
            return true;
        }
        io_uring_sqe* s = ring_.sqe();
        if (!s) {
            self_->sig().sqe_starved++;
            receive_work_pending_ = true;
            return false;  // retried from flush_ready next pass
        }
        io_uring_prep_recv_multishot(s, c->fd(), nullptr, 0, 0);
        s->flags |= IOSQE_BUFFER_SELECT;
        s->buf_group = msr_group(c);
        if (auto* state = recv_ring_controls[self_->id()].get()) ++state->requests[msr_group(c)];
        s->user_data = ur_tag(UrKind::RecvMulti, c);
        c->set_recv_armed(true);
        RecvMultishotCounters& st = *msr_stats_;
        RecvMultishotCounters::bump(st.arms);
        if (c->msr_flags() & Client::kMsrEnded) RecvMultishotCounters::bump(st.rearms);
        c->msr_clear(Client::kMsrEnded | Client::kMsrCancel);
        c->msr_set(Client::kMsrArmed);
        return false;
    }

    // ---- adaptive switching -------------------------------------------------------------------
    // Multishot saves the re-arm and the empty receive of small request/reply traffic, but every
    // byte is copied once more, from a provided buffer that the ring cycles through; measured
    // loopback SET pipelines lost more to that copy than they saved. Each connection starts in
    // multishot. A completion of at least kRecvAdaptiveBytes, or one that lands on unparsed or
    // parked input, sets kMsrSingle and cancels the request; its final completion ends it as any
    // backpressure cancellation does (bytes that won the race are placed in order first), and
    // arm_recv arms the plain single-shot recv once nothing is parked: the kernel then writes
    // straight into the read buffer, exactly as without multishot. Each of its completions is
    // counted (msr_single_recv); msr_arm switches back at the next arm after kRecvAdaptiveStreak
    // consecutive small ones. recv_armed() stays the one-receive fence throughout: a single-shot
    // recv is armed only after the multishot request's final completion, and a multishot request
    // only after the single-shot recv completed.

    // A live connection's multishot completion of len > 0 bytes, before they are placed.
    void msr_adapt(Client* c, uint32_t len, bool more) {
        if (recv_ring_controls[self_->id()]) return;
        if (__builtin_expect(c->msr_single(), false)) {
            if (more) msr_cancel(c);  // no-op once submitted; retries after an SQE shortage
            return;
        }
        if (__builtin_expect(len < kRecvAdaptiveBytes, true) && c->rlen() == c->rpos() &&
            !c->msr_held())
            return;
        msr_to_single(c, more);
    }

    [[gnu::cold, gnu::noinline]] void msr_to_single(Client* c, bool more) {
        c->msr_set(Client::kMsrSingle);
        c->set_msr_streak(0);
        RecvMultishotCounters::bump(msr_stats_->to_single);
        if (more) msr_cancel(c);  // otherwise the request already ended with this completion
    }

    // on_recv, for a live connection's single-shot completion of res > 0 bytes before its commit.
    // In the single-shot state, a receive that would have moved the connection (large, or onto
    // unparsed input) restarts the count of small receives.
    [[gnu::noinline]] void msr_single_recv(Client* c, int res) {
        if (!c->msr_single()) return;
        if (__builtin_expect(c->msr_streak() == kRecvBridgeArmed, false)) {
            c->set_msr_streak(kRecvBridgeDone);  // the bridge received; the next arm is multishot
            return;
        }
        RecvMultishotCounters::bump(msr_stats_->single_recvs);
        if (static_cast<uint32_t>(res) >= kRecvAdaptiveBytes || c->rlen() != c->rpos())
            c->set_msr_streak(0);
        else if (c->msr_streak() < kRecvAdaptiveStreak)
            c->set_msr_streak(static_cast<uint8_t>(c->msr_streak() + 1));
    }

    // Completion without IORING_CQE_F_MORE: the kernel released the request and its Client*.
    void msr_ended(Client* c, int res) {
        if (auto* state = recv_ring_controls[self_->id()].get()) --state->requests[msr_group(c)];
        c->set_recv_armed(false);
        c->msr_clear(Client::kMsrArmed | Client::kMsrCancel);
        c->msr_set(Client::kMsrEnded);
        RecvMultishotCounters& st = *msr_stats_;
        RecvMultishotCounters::bump(st.ends);
        if (res == -ENOBUFS) RecvMultishotCounters::bump(st.enobufs);
    }

    // Closing connection or corpse: its input is discarded, as Redis discards input after
    // CLIENT KILL/QUIT. Stop the request so it stops consuming buffers.
    [[gnu::cold, gnu::noinline]] void msr_discard(Client* c, bool more) {
        if (c->dead()) return;
        if (more)
            msr_cancel(c);
        else
            mark_active(c);  // the close fence waits for exactly this completion
    }

    // Final completion of a live connection's request, after its bytes (if any) were placed.
    // Returns false when the connection closed or entered end-of-stream handling.
    [[gnu::cold, gnu::noinline]] bool msr_after_end(Client* c, int res) {
        if (res == 0) {
            // EOF. Bytes still parked precede it: receive_fin waits until they are delivered.
            if (c->msr_held()) {
                c->msr_set(Client::kMsrEof);
                mark_active(c);
            } else {
                receive_fin(c, true);
            }
            return false;
        }
        if ((res == -EINVAL || res == -EOPNOTSUPP) && !c->msr_held()) {
            // This socket refused the multishot request itself (the boot probe passed): no byte
            // was received through it, so demote the connection to single-shot recv for good
            // instead of closing it. flush_ready's arm_recv arms the single-shot recv.
            c->msr_clear(Client::kMsrEligible | Client::kMsrSingle);
            mark_active(c);
            return true;
        }
        if (res < 0 && res != -ECANCELED && res != -ENOBUFS) {
            close_client(c);  // receive error: the single-shot path closes too
            return false;
        }
        // Final data (CQ overflow), backpressure/rollback cancellation or an empty ring: re-armed
        // from flush_ready's arm_recv once nothing is parked; an empty ring through the bridge.
        // (A connection already switching to single-shot keeps that adaptive state.)
        if (res == -ENOBUFS && !c->msr_single()) msr_bridge(c);
        mark_active(c);
        return true;
    }

    // The ENOBUFS bridge. After the CQ drain this loop returns every buffer at once, then re-arms
    // the connections whose requests ended; the kernel issues those arms in submission order, and
    // one request keeps taking buffers while its socket stays non-empty (up to 32 per issue), so
    // the first one or two arms with queued input take the whole ring and every later arm of the
    // batch ends in ENOBUFS again. Completion order then decides the next batch's order, so a
    // connection could lose this race on every pass for seconds while its socket holds data (and
    // its client, having sent its whole pipeline, sends nothing that would change the order).
    // One plain recv into the read buffer needs no provided buffer, so it always makes progress;
    // the arm after its completion is multishot again (msr_arm). Parked bytes still go first:
    // msr_arm arms nothing while the FIFO holds bytes.
    [[gnu::cold, gnu::noinline]] void msr_bridge(Client* c) {
        c->msr_set(Client::kMsrSingle);
        c->set_msr_streak(kRecvBridgeArmed);
    }

    // Completion for a connection whose transfer waits on this ring. The final completion, not
    // the cancel acknowledgement, is the old-ring fence (as on_recv). Bytes that won the race
    // with cancellation are copied into the read buffer and move with the connection; nothing
    // parses on this owner.
    [[gnu::cold, gnu::noinline]] void msr_complete_migrating(Client* c, int res, bool more) {
        if (c->msr_held()) (void)msr_deliver(c);
        // At ROB quiescence the read buffer grows to the query-buffer limit, so bytes stay parked
        // only beyond it (or after a failed realloc): close, as on_recv does for its racing bytes.
        if (query_buffer_exceeded(*c) || c->msr_held()) {
            cancel_client_transfer<false>(c);
            close_client(c);
            return;
        }
        if (more) return;  // the migration's cancellation ends the request
        if (res > 0 || res == -ECANCELED || res == -ENOBUFS) {
            (void)finish_client_transfer<false>(c);
            return;
        }
        // Rollback normally re-arms reception. EOF already ended the request; hold admission
        // across that rollback.
        const bool eof = res == 0 && !c->closing();
        if (eof) c->set_recv_armed(true);
        cancel_client_transfer<false>(c);
        if (eof)
            receive_fin(c, true);
        else
            close_client(c);
    }

    // finish_client_transfer: parked slices belong to this ring and cannot move.
    [[gnu::cold, gnu::noinline]] bool msr_settle_transfer(Client* c) {
        (void)msr_deliver(c);
        if (!query_buffer_exceeded(*c) && !c->msr_held()) return true;
        cancel_client_transfer<false>(c);
        close_client(c);
        return false;
    }

    // flush_ready (before its re-parse) and the script-busy pass: deliver what now fits, which
    // is normally at ROB quiescence. The connection stays active until its parser consumed it.
    [[gnu::cold, gnu::noinline]] void msr_deliver_visit(Client* c) {
        if (!msr_deliver(c)) return;
        if (query_buffer_exceeded(*c)) {
            close_client(c);
            return;
        }
        mark_active(c);
    }

    // close_client, on every attempt: stop the request (shutdown(2) normally ends it, but a peer
    // that keeps sending could keep it alive) and drop parked slices.
    [[gnu::cold, gnu::noinline]] void msr_close(Client* c) {
        if (c->msr_armed()) msr_cancel(c);
        c->msr_clear(Client::kMsrEof);
        if (!c->msr_held()) return;
        while (c->msr_held()) msr_unpark_head(c);
        msr_buffers(c).publish();
    }

    // on_recv_multishot's bookkeeping for one completion. True: bytes were committed to a live
    // connection on this owner, which the caller checks and parses exactly as on_recv does.
    // False: nothing to parse (migration, close, corpse or end-of-request handled here).
    bool msr_complete(Client* c, int res, uint32_t flags) {
        const bool more = flags & IORING_CQE_F_MORE;
        if (__builtin_expect(!more, false)) msr_ended(c, res);
        int buffer = -1;  // the completion's provided buffer, once accounted
        uint32_t off = 0;
        if (__builtin_expect(flags & IORING_CQE_F_BUFFER, true)) {
            const uint16_t bid = static_cast<uint16_t>(flags >> IORING_CQE_BUFFER_SHIFT);
            if (__builtin_expect(bid >= msr_buffers(c).count(), false)) std::abort();  // not ours
            RecvMultishotCounters::bump(msr_stats_->completions);
            off = msr_buffers(c).take(bid);
            buffer = bid;
            if (res > 0)
                self_->sig().net_input_bytes.store(
                    self_->sig().net_input_bytes.load(std::memory_order_relaxed) +
                        static_cast<uint64_t>(res),
                    std::memory_order_relaxed);
        } else if (__builtin_expect(res > 0, false)) {
            std::abort();  // bytes without a provided buffer: they could only be dropped
        }
        bool committed = false;
        bool parse = false;
        if (__builtin_expect(find_client_migration(c) != nullptr, false)) {
            if (buffer >= 0 && res > 0)
                (void)msr_place(c, static_cast<uint16_t>(buffer), off, static_cast<uint32_t>(res));
            if (buffer >= 0) msr_release(c, static_cast<uint16_t>(buffer));
            msr_complete_migrating(c, res, more);
            return false;
        }
        if (__builtin_expect(c->closing() || c->dead(), false)) {
            if (buffer >= 0) msr_release(c, static_cast<uint16_t>(buffer));
            msr_discard(c, more);
            return false;
        }
        if (buffer >= 0) {
            if (res > 0) {
                msr_adapt(c, static_cast<uint32_t>(res), more);
                committed =
                    msr_place(c, static_cast<uint16_t>(buffer), off, static_cast<uint32_t>(res));
            }
            msr_release(c, static_cast<uint16_t>(buffer));
        }
        if (pass_request_states[self_->id()] && query_buffer_exceeded(*c)) {
            close_client(c);
            return false;
        }
        parse = committed;
        if (__builtin_expect(!more, false)) {
            if (!msr_after_end(c, res)) return false;
        } else if (__builtin_expect(c->msr_held(), false)) {
            msr_cancel(c);  // backpressure: the socket keeps the rest of the input
        }
        return parse;
    }
