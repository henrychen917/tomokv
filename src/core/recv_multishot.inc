// Included inside IoLoop. Receive for plain TCP connections on the io_uring engine: one
// IORING_RECV_MULTISHOT request per connection, fed by this loop's provided-buffer ring
// (auto: one funded page up to the effective submission group). A direct bridge
// can keep streaming across full-page completions. A kernel or ring
// that refuses it leaves the thread (or the connection) on single-shot recv. The marked
// completion entry on_recv_multishot lives in io_loop.h so the R7 envelope mirrors its parser
// call. Release keeps multishot and rotates groups only on idle retirement;
// the group bit belongs to the request/FIFO until both are empty. TLS (including kTLS) and AF_UNIX connections, epoll, accept and send paths are unchanged.
//
// Why: a single-shot recv re-armed right after a reply usually finds no data yet, so io_uring
// arms an internal poll and re-runs the recv from task work. One multishot request per
// connection stays armed across completions instead.
//
// Invariants (Client::msr_* in net/conn.h):
//  - The kernel never holds a pointer into Client::rbuf. Each completion's bytes are copied into
//    it through read_space/commit_read. A switch preserves the framed prefix in its old
//    block. A request may still be armed while these private blocks change.
//  - recv_armed()/kMsrArmed are the Client lifetime fence and clear only on the completion
//    without IORING_CQE_F_MORE. close (safe_to_release), reap_dead and migration wait for it
//    exactly as for a single-shot recv; shutdown_on_issuer's cancel-all ends every request.
//  - No byte is lost, duplicated or reordered: bytes that do not fit are parked as a slice
//    (buffer, offset, length) at the tail of the connection's FIFO and every later completion
//    queues behind it. A buffer returns to the ring only when the kernel is done with it and no
//    parked slice references it (RecvBufferRing::release_if_idle). During a parser pass,
//    parked bytes own a copy and release their buffer immediately; FIFO and close fences persist.
//  - Backpressure: the first parked slice cancels the request, so the socket buffer and TCP
//    flow control hold the rest, as when the single-shot path leaves its recv unarmed. Parked
//    bytes are delivered in flush_ready before its re-parse; the request is re-armed from
//    arm_recv once the FIFO is empty. ENOBUFS (empty ring) ends a request the same way, and its
//    connection then takes one single-shot recv into its read buffer before multishot again
//    (msr_bridge): re-arming multishot alone can lose the buffer race on every pass.
//  - Parked slices never cross threads: a transfer copies them into the read buffer first
//    (the ROB is quiescent, so the buffer may grow to the query-buffer limit).
//  - The receive window (ReceiveCredit) says how much may be asked for, not what may be taken:
//    what has arrived is placed. A visit that leaves more than the window allows marks the
//    connection, and bytes that arrive for it after that end the request (msr_stop). If its
//    parser is what holds it up, it goes on with plain receives of what the window allows
//    (kRecvStream), until its peer sends batches of less than a page again.
    static_assert(RecvBufferRing::kNoSlice == Client::kMsrNone, "one 'no parked slice' id");

    unsigned msr_group(const Client* c) const { return (c->msr_flags() & Client::kMsrGroup) ? 1 : 0; }
    RecvBufferRing& msr_buffers(const Client* c) {
        return msr_group(c) ? recv_ring_controls[self_->id()]->alternate : msr_ring_;
    }
    RecvBufferRing& msr_group_buffers(unsigned group) {
        return group ? recv_ring_controls[self_->id()]->alternate : msr_ring_;
    }

    // Bound the pool by the actual mapping, including ENOMEM reductions.
    // Registration requires a power of two.
    uint32_t msr_capacity() {
        auto* r = ring_.raw();
        return std::bit_floor(std::min({srv_->maxclients(), task_pass_allowance(srv_->nthreads()),
                                        r->sq.ring_entries, r->cq.ring_entries, RecvBufferRing::kMaxEntries}));
    }

    // No group replacement on a pressure change. Only a real idle audit
    // can recall pages still published to the kernel. An unreturned slice
    // or original request holds the old mapping. Cancellation acks do not
    // count. New input can use a direct receive throughout this interval.
    [[gnu::cold, gnu::noinline]] void msr_trim(RecvRingControl& state) {
        if (state.retry_cancel) {
            state.retry_cancel = false;
            for (Client* c : self_->clients()) {
                if (!c->msr_armed() || msr_group(c) != unsigned(state.retiring)) continue;
                msr_cancel(c);
                if (!(c->msr_flags() & Client::kMsrCancel)) state.retry_cancel = true;
            }
        }
        state.stalled.store(msr_group_buffers(state.retiring).pinned(), std::memory_order_relaxed);
        if (!state.can_retire()) return;
        if (io_uring_unregister_buf_ring(ring_.raw(), state.retiring) < 0) {
            RecvMultishotCounters::bump(state.failures);
            return;
        }
        msr_group_buffers(state.retiring).release();
        RecvMultishotCounters::bump(state.pages_released, state.size.exchange(0));
        RecvMultishotCounters::bump(state.retired);
        state.retiring = -1;
        state.current ^= 1;
        state.stalled.store(0, std::memory_order_relaxed);
        if (msr_group_buffers(state.current).setup(ring_.raw(), msr_capacity(), kRbufInitial,
                                                   state.current, 1) < 0) {
            RecvMultishotCounters::bump(state.failures);
            msr_on_ = false;  // direct fallback, no registered group remains
            msr_stats_->enabled.store(0, std::memory_order_relaxed);
            return;
        }
        state.size.store(1, std::memory_order_relaxed);
        RecvMultishotCounters::bump(state.registrations);
        RecvMultishotCounters::bump(state.pages_added);
    }

    void msr_ring_pass(uint64_t) {
        auto& state = *recv_ring_controls[self_->id()];
        if (!msr_on_) return;
        if (state.retiring >= 0) return msr_trim(state);
        auto& pool = msr_group_buffers(state.current);
        state.pass(pool, std::min(pool.count(), msr_capacity()));
    }

    void msr_idle() {
        auto* state = recv_ring_controls[self_->id()].get();
        if (!msr_on_ || !state || state->retiring >= 0) return;
        state->idle();
        if (state->retiring >= 0) {
            state->retry_cancel = true;
            msr_trim(*state);
        }
    }

    // Boot, on this loop's issuer thread (IoLoop::init) once the ring exists. A kernel that fails
    // the once-per-process probe (net/recv_multishot.h) or a failed registration leaves this IO
    // thread on single-shot recv, with a warning; no connection is refused because of it.
    [[gnu::cold, gnu::noinline]] void msr_init() {
        msr_stats_ = &recv_multishot_counters[self_->id()];
        if (epoll_ || msr_ring_.active()) return;
        if (recv_multishot_supported() < 0) return;
        const uint32_t count = msr_capacity();
        const uint32_t size = kRbufInitial;
        auto state = std::unique_ptr<RecvRingControl>(new (std::nothrow) RecvRingControl);
        // Register capacity, provide just the first page until demand arrives.
        const uint32_t start = 1;
        const int rc = state ? msr_ring_.setup(ring_.raw(), count, size, 0, start) : -ENOMEM;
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
        state->size.store(start, std::memory_order_relaxed);
        state->pages_added.store(start, std::memory_order_relaxed);
        state->registrations.store(1, std::memory_order_relaxed);
        recv_ring_controls[self_->id()] = std::move(state);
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
    [[gnu::always_inline]] void msr_release(Client* c, uint16_t bid) {
        if (bid == RecvBufferRing::kDetached) return;
        auto* state = recv_ring_controls[self_->id()].get();
        if (state) state->release(msr_buffers(c), bid);
        else (void)msr_buffers(c).release_if_idle(bid);
    }
    uint32_t msr_slice_key(const Client* c, uint32_t index) const {
        return (msr_group(c) << 24) | index;
    }

    void msr_park(Client* c, uint16_t bid, uint32_t off, uint32_t len) {
        const uint32_t index = msr_buffers(c).slice_new(bid, off, len);
        if (index == RecvBufferRing::kNoSlice) {
            c->fail_receive();
            return;
        }
        if (auto* pass = pass_request_states[self_->id()].get()) {
            const char* src = msr_buffers(c).data(bid) + off;
            const auto key = msr_slice_key(c, index);
            try {
                pass->parked.emplace(key, std::vector<char>(src, src + len));
                pass->held[c] += len;
            } catch (const std::bad_alloc&) {
                // No published link or byte charge yet. The completion still owns bid.
                pass->parked.erase(key);
                msr_buffers(c).slice_free(index);
                c->fail_receive();
                return;
            }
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
            if (!pass.consume(c, slice.len)) c->output_account().broken();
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
    // (including a block switch). Fully copied slices free their buffer references; the
    // returned buffers are published here. Returns the bytes committed; the caller owns the
    // query-buffer check and the parse.
    [[gnu::noinline]] uint64_t msr_deliver(Client* c, bool transferring = false) {
        if (c->rob().quiesced()) c->reset_rbuf_at_quiescence();  // no kernel pointer into rbuf
        uint64_t total = 0;
        while (c->msr_held()) {
            RecvBufferRing::Slice& s = msr_buffers(c).slice(c->msr_head());
            auto* pass = pass_request_states[self_->id()].get();
            const bool detached = s.bid == RecvBufferRing::kDetached;
            size_t avail = 0;
            // A transfer must materialize already received data on the
            // source. Ordinary visits wait for credit just like a fresh read.
            const auto offer = transferring ? s.len : std::min<size_t>(s.len, c->receive_room());
            if (!offer) break;
            char* dst = c->read_space(offer, avail, true, proto_max_bulk_len_,
                                      query_buffer_limit(*c), queued_query_bytes(*c) - (detached ? s.len : 0));
            if (!dst) break;
            const uint32_t n = static_cast<uint32_t>(std::min(avail, offer));
            const char* src = detached ? pass->parked.at(msr_slice_key(c, c->msr_head())).data()
                                       : msr_buffers(c).data(s.bid);
            std::memcpy(dst, src + s.off, n);
            if (detached && !pass->consume(c, n)) c->output_account().broken();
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
            return !c->receive_failed() && msr_deliver(c) != 0;
        }
        if (c->rob().quiesced()) c->reset_rbuf_at_quiescence();  // no kernel pointer into rbuf
        size_t avail = 0;
        // What has arrived is ours already. The credit decides about asking for more, once the
        // parser has seen what this makes (receive_frontier). A value of 4 KB comes in two pieces,
        // and to refuse the second would end the request and arm another for every such value.
        const size_t offer = len;
        char* dst = nullptr;
        uint32_t n = 0;
        if (offer) [[likely]] {
            const auto limit = query_buffer_limit(*c);
            const auto queued = queued_query_bytes(*c);
            // With no suffix or framed refusal, a complete offer that
            // fits in the existing tail and query budget needs no moves.
            // Leave the crossing byte and all growth to read_space.
            if (!c->has_input() && c->rbuf() && offer <= c->rcap() - c->rlen() &&
                queued <= limit && offer <= limit - queued) [[likely]] {
                dst = c->rbuf() + c->rlen();
                n = static_cast<uint32_t>(offer);
            } else {
                dst = c->read_space(offer, avail, true, proto_max_bulk_len_, limit, queued);
                if (dst) n = static_cast<uint32_t>(std::min(avail, offer));
                // The last visit left more than the window allows, and the peer still sends.
                if (c->receive_credit().over()) msr_stop(c);
            }
        }
        if (__builtin_expect(n != 0, true)) {
            std::memcpy(dst, msr_buffers(c).data(bid) + off, n);
            c->commit_read(n);
            c->rob().warm_next();  // the parser comes once all that arrived is placed
            RecvMultishotCounters::bump(msr_stats_->bytes, n);
        }
        if (__builtin_expect(n != len, false) && !c->receive_failed())
            msr_park(c, bid, off + n, len - n);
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
        auto* state = recv_ring_controls[self_->id()].get();
        if (state) {
            // A cancelled idle socket needs a receive but is not
            // evidence of shortage. Do not count it as a new bridge.
            if (state->retiring >= 0) return true;
            c->msr_clear(Client::kMsrGroup);
            if (state->current) c->msr_set(Client::kMsrGroup);
        }
        // Only a short direct completion returns to multishot.
        if (__builtin_expect(c->msr_single(), false)) {
            if (c->msr_streak() != kRecvBridgeDone) return true;
            c->set_msr_streak(0);
            c->msr_clear(Client::kMsrSingle);
        }
        // The parser of this connection is held: a request that stays armed would take in more
        // than its window and be ended at the next visit. A plain receive takes what is allowed.
        if (__builtin_expect(c->receive_credit().held(), false)) return true;
        // Every buffer is pinned by parked bytes: an armed request could end in ENOBUFS. Bridge
        // instead of waiting for other connections to release them.
        const auto supply = state ? state->size.load(std::memory_order_relaxed) : msr_buffers(c).count();
        if (__builtin_expect(msr_buffers(c).pinned() >= supply, false)) {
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
        if (state) ++state->requests[msr_group(c)];
        s->user_data = ur_tag(UrKind::RecvMulti, c);
        c->set_recv_armed(true);
        RecvMultishotCounters& st = *msr_stats_;
        RecvMultishotCounters::bump(st.arms);
        if (c->msr_flags() & Client::kMsrEnded) RecvMultishotCounters::bump(st.rearms);
        c->msr_clear(Client::kMsrEnded | Client::kMsrCancel);
        c->msr_set(Client::kMsrArmed);
        return false;
    }

    // A plain receive of a connection in its single-shot state has been placed. One that brought
    // less than was offered says that the peer has sent all it had. If that was all of a batch and
    // less than a page, a request with provided buffers serves this peer again, and the next arm
    // is multishot, as before. But the last piece of a batch that took several receives says
    // nothing of the kind: the window was too small for the batch, and so would the buffers of a
    // request be, or its room. (By size alone a stream went back to a request that ended at once
    // for want of a buffer, 16,000 times in 160 MB, and every batch of 200 commands began with
    // such a request.)
    [[gnu::noinline]] void msr_single_recv(Client* c, int res) {
        if (!c->msr_single() || c->msr_streak() == kRecvBridgeDone) return;
        const uint8_t state = c->msr_streak();
        const bool bridge = recv_bridge(state);
        if (static_cast<uint32_t>(res) >= c->receive_offer())
            c->set_msr_streak(bridge ? kRecvBridgeMore : kRecvStreamMore);
        else if (state == kRecvBridgeMore || state == kRecvStreamMore)
            c->set_msr_streak(bridge ? kRecvBridgeArmed : kRecvStream);
        else if (static_cast<size_t>(res) < kRbufInitial)
            c->set_msr_streak(kRecvBridgeDone);
    }
    // msr_place: a visit left more than the window has room for, and more has arrived since. The
    // request ends and the socket keeps the rest. A connection that waited for its turn arms a
    // new request when it has room again. One whose parser is held (it took its fill and input is
    // still left) has a stream to receive, not a batch: every new request would bring more than
    // the window in one go and be ended again. It goes on with plain receives of what the window
    // allows, which need no cancellation and no provided buffer, until the peer sends batches
    // of less than a page again (msr_single_recv).
    [[gnu::cold, gnu::noinline]] void msr_stop(Client* c) {
        c->receive_over(false);  // acted on; the next visit that leaves too much says so anew
        msr_cancel(c);
        if (!c->receive_credit().held() || c->msr_single()) return;
        c->msr_set(Client::kMsrSingle);
        c->set_msr_streak(kRecvStream);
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
        if (res < 0 && res != -ECANCELED && res != -ENOBUFS && !retryable_socket_completion(res)) {
            close_client(c);  // receive error: the single-shot path closes too
            return false;
        }
        // Final data (CQ overflow), backpressure/rollback cancellation or an empty ring: re-armed
        // from flush_ready's arm_recv once nothing is parked; an empty ring through the bridge.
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
        if (c->msr_held() && !c->receive_failed()) (void)msr_deliver(c, true);
        // At ROB quiescence the read buffer grows to the query-buffer limit, so bytes stay parked
        // only beyond it (or after a failed realloc): close, as on_recv does for its racing bytes.
        if (c->receive_failed() || query_buffer_exceeded(*c) || c->msr_held()) {
            cancel_client_transfer<false>(c);
            close_client(c);
            return;
        }
        if (more) return;  // the migration's cancellation ends the request
        if (res > 0 || res == -ECANCELED || res == -ENOBUFS || retryable_socket_completion(res)) {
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
        (void)msr_deliver(c, true);
        if (!query_buffer_exceeded(*c) && !c->msr_held()) return true;
        cancel_client_transfer<false>(c);
        close_client(c);
        return false;
    }

    // Ordinary and script-busy visits deliver the oldest credited bytes
    // before re-parsing, independent of the lifetime of earlier slots.
    [[gnu::cold, gnu::noinline]] void msr_deliver_visit(Client* c) {
        const auto bytes = msr_deliver(c);
        if (c->receive_failed()) {
            force_close_client(c);
            return;
        }
        if (!bytes) return;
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
            auto& pool = msr_buffers(c);
            if (__builtin_expect(bid >= pool.count(), false)) std::abort();  // not ours
            RecvMultishotCounters::bump(msr_stats_->completions);
            off = pool.take(bid);
            if (res > 0 && unsigned(res) < pool.size())
                if (auto* state = recv_ring_controls[self_->id()].get())
                    state->short_arrival();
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
                committed =
                    msr_place(c, static_cast<uint16_t>(buffer), off, static_cast<uint32_t>(res));
            }
            msr_release(c, static_cast<uint16_t>(buffer));
        }
        if (c->receive_failed()) [[unlikely]] {
            force_close_client(c);
            return false;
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
