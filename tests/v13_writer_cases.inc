    // One APPLY owner staged its private image. Its peer never ran. The
    // ordinary DEL behind the undecided group must survive the final flush.
    void shutdown_undecided() {
        Config cfg;
        cfg.shards = 2;
        cfg.appendonly = true;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.appendfsync = AppendFsyncPolicy::No;
        cfg.read_local = 0;
        cfg.save.clear();
        require(server.init(cfg) && aof.writer_tid() == 1, "remote writer");
        open_log();
        auto& producer = server.thread(0);
        g_ring_epoll_mode = true;
        require(ring.init(8), "producer ring");
        producer.set_ring(&ring);
        auto* shard = producer.shards().at(0);
        auto& log = shard->store().aof();
        log.init(&aof, shard->id(), 0);
        AofOwnerContext context{0, &ring, &producer.sig()};
        auto group = aof_create_group(aof, {0, 1});
        const auto free = room(0);
        require(group && log.begin_group(group) &&
                log.record_group_candidate(Slice("private"), nullptr) && log.finish_group() &&
                log.record_delete(Slice("keep")) && log.flush(context) && log.has_pending() &&
                room(0) == free && !group->aborted.load(), "open decision blocks both records");
        aof.writer_ready_ = true;
        aof.chunk_in_[1].execution_stopped = true;
        aof.worker_shutdown(0);
        producer.set_ring(nullptr);
        while (aof.pending_chunks())
            require(aof.writer_pass(server.thread(1), ring, true), "drain final DEL");
        auto plan = replay();
        check(group->aborted.load() && !group->ticket.load() && !log.has_pending() &&
              plan && plan->replayed_records == 1 && !aof.chunk_in_[0].pending_at_stop && !aof.failed(),
              "shutdown cancels abandoned APPLY and posts the plain record behind it");
    }
    uint32_t room(uint32_t tid) { return aof.chunk_in_[tid].producer_free_slots(); }
    void rewriting(bool on) { aof.rewrite_in_progress_ = on; }
    void post(uint32_t sid, uint32_t seq = 0) {
        auto c = std::make_unique<AofChunk>();
        c->sid = sid;
        c->sequence = seq;
        c->records = 1;
        c->bytes.resize(kRecordHeaderBytes + 1);
        auto* rec = c->bytes.data();
        snapshot_put_u32(rec, kRecordTag);
        rec[4] = static_cast<uint8_t>(AofRecordKind::Del);
        rec[7] = 1;
        snapshot_put_u32(rec + 8, 1);
        snapshot_put_u32(rec + 12, kRecordHeaderBytes);
        snapshot_put_u64(rec + 24, UINT64_MAX);
        rec[kRecordHeaderBytes] = 'a' + sid;
#if TOMO_STRICT_BUILD
        c->slots.push_back(aof.reserve_order_slot());
        snapshot_put_u64(rec + 32, c->slots.front());
#endif
        require(aof.post_chunk(sid, c, ring, owner.sig()), "post DEL");
    }
    std::unique_ptr<AofChunk> marker() {
        auto marker = std::make_unique<AofChunk>();
        marker->group_commit = true;
        marker->group = aof_create_group(aof, {0});
        marker->group->ticket.store(1);
        marker->group->dependency_seen[0] = 1;
        marker->group->missing = 0;
#if TOMO_STRICT_BUILD
        marker->slots.push_back(aof.reserve_order_slot());
#endif
        return marker;
    }
    void short_frame(bool repair_fault, bool uring) {
        open_log();
        aof.set_fsync_policy(AppendFsyncPolicy::No);
        post(0);
        aof.writer_pass(owner, ring);
        const uint64_t cut = size();
        require(cut == aof.last_good_offset_ && aof.written_sequence_ == 1, "good frame");
        writes = truncates = 0;
        fault_fd = aof.fd_;
        deny_truncate = repair_fault;
        if (uring) {
            aof.engine_ = PersistIoEngine::Uring;
            post(0, 1);
            Submission sub;
            sub.bind(ring.raw());
            aof.writer_pass(owner, ring);
            require(ring.sq_ready() == 1, "submitted data frame");
            auto* r = ur_ptr<AofIoRequest>(sub.sq[0].user_data);
            require(::write(fault_fd, r->batch_vectors[0].iov_base, 1) == 1, "partial write");
            aof.on_io_complete(owner, ring, r, 1);
            require(ring.sq_ready() == 2, "short write resubmitted");
            aof.on_io_complete(owner, ring, ur_ptr<void>(sub.sq[1].user_data), -ENOSPC);
        } else {
            post(0, 1);
            post(1);
            auto c = marker();
            require(aof.post_chunk(1, c, ring, owner.sig()), "ready marker on second channel");
            aof.writer_pass(owner, ring);
            require(writes >= 2, "short header and ENOSPC");
        }
        fault_fd = -1;
        deny_truncate = false;
        require(truncates && aof.failed() && !aof.recording(), "repair and terminal failure");
        std::printf("  writes=%u cut=%llu size=%llu err=%d unsafe=%llu\n", writes,
            (unsigned long long)cut, (unsigned long long)size(), int(aof.last_write_errno_),
            (unsigned long long)aof.failed_write_offset_);
        if (!repair_fault) {
            auto plan = replay();
            check(writes == 2 && size() == cut && plan && plan->replayed_records == 1 &&
                  aof.written_sequence_ == 1, "E.A04 failed frame ends pass before peer and GCMT");
        } else {
            check(size() == cut + 1 && aof.last_write_errno_ == ENOSPC &&
                  aof.failed_write_offset_ == cut && !aof.writer_pass(owner, ring, true),
                  uring ? "E.A06 uring unsafe offset retained" : "E.A06 syscall unsafe offset retained");
        }
        aof.fail("late cancellation", ECANCELED);
        check(aof.last_write_errno_ == ENOSPC, "E.A11 preserve first error");
#ifndef V13_WRITER_BASE
        check(aof.failed_offset_ == cut && aof.failed_generation_ == aof.active_incr_sequence_ &&
              aof.secondary_failures_ == 1, "E.A11 first position kept, later failures counted");
#endif
    }
    void control_failure() {
        const auto cut = open_log();
        aof.set_fsync_policy(AppendFsyncPolicy::No);
        auto c = marker();
        aof.pending_commits_.push_back(std::move(c));
        ++aof.pending_chunks_;
        post(1);
        fault_fd = aof.fd_;
        writes = 0;
        aof.writer_pass(owner, ring, true);
        fault_fd = -1;
        require(aof.failed() && writes >= 2, "GCMT short write");
        check(writes == 2 && size() == cut, "E.A04 GCMT failure ends pass before peer and retry");
    }
    void marker_alloc(unsigned index) {
        open_log();
        aof.engine_ = PersistIoEngine::Uring;
        aof.pending_commits_.push_back(marker());
        ++aof.pending_chunks_;
        uint32_t budget = 2;
        io_uring_sqe* last = nullptr;
        fail_new = index;
        const auto n = aof.drain_pending_commits(*aof.stream_owner_.open_token(), budget, ring, last);
        require(!fail_new && aof.failed() && !n && budget, "GCMT allocation failed with spare budget");
        check(aof.pending_chunks() == aof.pending_commits_.size() &&
              (aof.pending_commits_.empty() || aof.pending_commits_[0]),
              index == 1 ? "E.A05 payload retains ownership" : "E.A05 batch retains ownership");
    }
    // Frames staged before the failing one are whole and in order. They still reach the file.
    void staged_prefix() {
        const auto start = open_log();
        Submission sub;
        sub.bind(ring.raw());
        active = &sub;
        aof.engine_ = PersistIoEngine::Uring;
        aof.set_fsync_policy(AppendFsyncPolicy::No);
        post(0);
        post(1, 7);  // out of sequence
        aof.writer_pass(owner, ring, true);
        require(aof.failed() && !aof.recording(), "ordering refusal");
        ring.submit_and_reap();
        aof.pump_io_completions(owner, ring);
        active = nullptr;
        auto plan = replay();
        check(size() > start && plan && plan->replayed_records == 1 && aof.written_sequence_ == 1 &&
              !aof.pending_chunks(), "adjacent control, the good prefix of a failed pass is written");
    }
    AofIoRequest* queued(Submission& sub, unsigned at, uint8_t opcode) {
        require(at < ring.raw()->sq.sqe_tail && sub.sq[at].opcode == opcode, "expected entry");
        return ur_ptr<AofIoRequest>(sub.sq[at].user_data);
    }
    int perform(Submission& sub, unsigned at) {
        const auto& s = sub.sq[at];
        return ::pwritev(s.fd, reinterpret_cast<iovec*>(s.addr), s.len, s.off);
    }
    void sync_target() {
        open_log();
        Submission sub;
        sub.bind(ring.raw());
        aof.engine_ = PersistIoEngine::Uring;
        aof.set_fsync_policy(AppendFsyncPolicy::Always);
        aof.written_sequence_ = 1;
        aof.posted_sequence_ = 2;
#ifdef V13_WRITER_BASE
        aof.submitted_sequence_ = 2;
#endif
        aof.short_sync_needed_ = true;
        require(aof.maybe_sync(owner, ring, nullptr) && ring.sq_ready() == 1, "unlinked resync");
        auto* req = queued(sub, 0, IORING_OP_FSYNC);
        aof.written_sequence_ = 2;  // remainder completed after sync issue
        aof.on_io_complete(owner, ring, req, 0);
        check(aof.durable_sequence_ == 1, "O.P08 resync covers only written prefix at issue");
    }
    // A linked sync starts after its own write. An older write that finishes while the sync runs
    // may have missed it: only what was whole when the linked write completed is proven.
    void linked_sync() {
        open_log();
        Submission sub;
        sub.bind(ring.raw());
        aof.engine_ = PersistIoEngine::Uring;
        aof.last_fsync_ms_ = INT64_MAX / 2;
        post(0);
        aof.writer_pass(owner, ring);
        auto* first = queued(sub, 0, IORING_OP_WRITEV);
        post(1);
        aof.last_fsync_ms_ = monotonic_ms();
        // The everysec clock runs out inside this pass, after its in-flight check.
        const auto pass = [&] {
            uint32_t budget = 256, consumed = 0;
            io_uring_sqe* last = nullptr;
            aof.drain_producer(1, budget, consumed, ring, last);
            aof.last_fsync_ms_ = 0;
            return aof.maybe_sync(owner, ring, last);
        };
        require(pass() == 1 && ring.sq_ready() == 3, "second write with its linked sync");
        auto* second = queued(sub, 1, IORING_OP_WRITEV);
        auto* sync = queued(sub, 2, IORING_OP_FSYNC);
        aof.on_io_complete(owner, ring, second, perform(sub, 1));
        aof.on_io_complete(owner, ring, first, perform(sub, 0));
        require(aof.written_sequence_ == 2, "both writes whole");
        aof.on_io_complete(owner, ring, sync, 0);
        check(!aof.failed() && !aof.durable_sequence_,
              "O.P08 linked sync proves nothing of an older write still in flight");
        if (aof.durable_sequence_ < 2) {  // T0 has credited both already and issues nothing more
            aof.last_fsync_ms_ = 0;
            aof.writer_pass(owner, ring);
            aof.on_io_complete(owner, ring, queued(sub, 3, IORING_OP_FSYNC), 0);
        }
        check(aof.durable_sequence_ == 2, "adjacent control, the next sync covers both");
    }
    // The kernel cancels a linked sync after a short write (checked on this kernel: -ECANCELED).
    void severed_sync() {
        open_log();
        Submission sub;
        sub.bind(ring.raw());
        aof.engine_ = PersistIoEngine::Uring;
        aof.last_fsync_ms_ = 0;
        post(0);
        aof.writer_pass(owner, ring);
        auto* write = queued(sub, 0, IORING_OP_WRITEV);
        auto* sync = queued(sub, 1, IORING_OP_FSYNC);
        require(sub.sq[0].flags & IOSQE_IO_LINK, "linked pair");
        require(::write(aof.fd_, write->batch_vectors[0].iov_base, 1) == 1, "one byte");
        aof.on_io_complete(owner, ring, write, 1);
        aof.on_io_complete(owner, ring, sync, -ECANCELED);
        require(ring.sq_ready() == 3, "remainder resubmitted");
        check(!aof.failed() && aof.recording(), "E.A11 a short write does not close the log");
        aof.on_io_complete(owner, ring, write, perform(sub, 2));
        if (!aof.failed()) {
            aof.writer_pass(owner, ring);
            aof.on_io_complete(owner, ring, queued(sub, 3, IORING_OP_FSYNC), 0);
        }
        auto plan = replay();
        check(plan && plan->replayed_records == 1 && aof.durable_sequence_ == 1 &&
              !aof.io_inflight_, "E.A11 the whole write is synced once");
    }
    // Two writes in flight, the later one finished first. Its records follow a hole in the file:
    // no sequence of it may count as written until the earlier write is whole.
    void physical_prefix() {
        open_log();
        require(!::fcntl(aof.fd_, F_SETFL, 0), "use positional ring writes");
        Submission sub;
        sub.bind(ring.raw());
        aof.engine_ = PersistIoEngine::Uring;
        aof.set_fsync_policy(AppendFsyncPolicy::No);
        unsigned prefix = 0;
#ifndef V13_WRITER_BASE
        // A cold StorageIO window has one entry. Complete a real write
        // with another producer waiting, so the next turn can overlap two.
        post(0);
        aof.writer_pass(owner, ring);
        auto* warm = queued(sub, 0, IORING_OP_WRITEV);
        post(1);
        require(!aof.writer_pass(owner, ring) && ring.sq_ready() == 1, "backlog at depth one");
        aof.on_io_complete(owner, ring, warm, perform(sub, 0));
        require(aof.written_sequence_ == 1 && !aof.writer_full(), "warm prefix written");
        prefix = 1;
#else
        post(1);
#endif
        const auto start = size();
        aof.chunk_notify_.take(0);   // the first new sequence is visited second
        post(0, prefix);
        aof.writer_pass(owner, ring);
        auto* earlier = queued(sub, prefix, IORING_OP_WRITEV);
        aof.chunk_notify_.set(1);
        aof.writer_pass(owner, ring);
        auto* later = queued(sub, prefix + 1, IORING_OP_WRITEV);
        require(later->offset > earlier->offset && earlier->offset == start,
                "two distinct writes after the known prefix");
        aof.on_io_complete(owner, ring, later, perform(sub, prefix + 1));
        check(aof.written_sequence_ == prefix, "L.S03 a write behind a hole is not written yet");
        aof.on_io_complete(owner, ring, earlier, -ENOSPC);
        auto plan = replay();
        check(aof.failed() && size() == start && aof.written_sequence_ == prefix && plan &&
              plan->replayed_records == prefix && !aof.pending_chunks(),
              "L.S03 the cut file holds every sequence counted as written");
    }
    void late_sync(bool overdue) {
        open_log();
        Submission sub;
        sub.bind(ring.raw());
        active = &sub;
        aof.engine_ = PersistIoEngine::Uring;
        aof.last_fsync_ms_ = 0;
        aof.written_sequence_ = aof.posted_sequence_ = 1;
        require(aof.maybe_sync(owner, ring, nullptr) && aof.io_inflight_, "pending initial sync");
        if (overdue) aof.last_fsync_ms_ = 0;  // the due everysec gate closes with IO pending
        post(0);
        for (uint32_t i = 0; i < aof.nthreads_; ++i) aof.chunk_in_[i].stopped = true;
        sub.delay = 100000;  // old pass limit
        aof.writer_shutdown(owner, ring);
        active = nullptr;
        auto plan = replay();
        require(sub.calls > sub.delay, "late CQE arrived");
        check(!aof.failed() && !aof.pending_chunks() && aof.durable_sequence_ == 2 &&
              plan && plan->replayed_records == 1,
              overdue ? "L.S02/L.H04 drain resumes after overdue sync" :
                        "adjacent control, late CQE with no overdue gate");
    }
    void shutdown_sync() {
        open_log();
        for (uint32_t i = 0; i < aof.nthreads_; ++i) aof.chunk_in_[i].stopped = true;
        fault_fd = aof.fd_;
        syncs = 0;
        deny_sync = true;
        aof.writer_shutdown(owner, ring);
        deny_sync = false;
        fault_fd = -1;
        require(syncs == 1, "shutdown sync failure");
        check(aof.persistence_report().failed, "L.S02 final sync failure reaches shutdown report");
    }
    // CONFIG SET appendonly no. A failed fsync drops the dirty pages; a later one succeeds.
    void disable_sync() {
        open_log();
        fault_fd = aof.fd_;
        deny_sync = true;
        aof.set_fsync_policy(AppendFsyncPolicy::Everysec);
        std::string error;
        const bool disabled = aof.runtime_disable(owner, ring, error);
        deny_sync = false;
        fault_fd = -1;
        require(!disabled && !error.empty(), "refused disable");
        check(aof.failed(), "L.S02 a lost page closes the log, no later sync can vouch for it");
    }
    std::string rotate_setup() {
        char directory[] = "build/v13-rotate-XXXXXX";
        require(::mkdtemp(directory), "private directory");
        aof.directory_path_ = directory;
        aof.appendfilename_ = "a";
        aof.runtime_enabling_ = true;  // no manifest: the unit replays both increments itself
        aof.increments_ = {{1, "old"}};
        aof.increment_starts_ = {{0, 0}};
        aof.rewrite_target_sequence_ = 2;
        aof.rewrite_in_progress_ = true;
        std::string error;
        require(aof.prepare_next(false, error) == AofManager::RewriteEnd::Done, "the next increment");
        return std::string(directory) + "/" + aof_segment_name("a", 2);
    }
    void rotate_cleanup(const std::string& path) {
        ::unlink(path.c_str());
        ::rmdir(aof.directory_path_.c_str());
    }
    // The device answers after the old limit of 100,000 passes.
    void mark_late_write() {
        open_log();
        Submission sub;
        sub.bind(ring.raw());
        active = &sub;
        aof.engine_ = PersistIoEngine::Uring;
        aof.set_fsync_policy(AppendFsyncPolicy::No);
        const auto next = rotate_setup();
        post(0);
        sub.delay = 100001;
        std::string error;
        const bool marked = aof.rewrite_mark(owner, ring, 1, 0, error);
        require(sub.calls >= 100000, "old pass limit reached");
        bool whole = false;
        if (marked) {
            auto old = replay();
            const auto starts = aof.increment_starts_.back();
            auto fresh = replay(next.c_str(), &starts);
            whole = old && old->replayed_records == 1 && fresh && !fresh->replayed_records &&
                    starts == std::vector<uint32_t>({1, 0});
        }
        check(marked && whole && !aof.failed(), "K.P2 rewrite mark waits for the late write");
        if (!marked) std::printf("  %s\n", error.c_str());
        active = nullptr;
        rotate_cleanup(next);
    }
    // A decided group whose fragment never arrives: the cut has no whole prefix. The rewrite
    // fails, the log it could not leave stays open.
    void mark_missing() {
        open_log();
        const auto next = rotate_setup();
        aof.pending_commits_.push_back(marker());
        aof.pending_commits_.back()->group->dependency_seen[0] = 0;
        aof.pending_commits_.back()->group->missing = 1;
        ++aof.pending_chunks_;
        std::string error;
        server.shutting_down().store(true);  // the owners cannot post any more
        const bool marked = aof.rewrite_mark(owner, ring, 1, 0, error);
        aof.runtime_enabling_ = false;  // or it would ask for the next one
        aof.rewrite_abort();  // as the save does then
        check(!marked && !error.empty() && !aof.failed() && ::access(next.c_str(), F_OK) != 0,
              "adjacent control, an incomplete cut fails the rewrite and not the log");
        server.shutting_down().store(false);
        for (uint32_t i = 0; i < aof.nthreads_; ++i) aof.chunk_in_[i].stopped = true;
        aof.writer_shutdown(owner, ring);
        const auto report = aof.persistence_report();
        check(report.failed && report.drain_gave_up, "L.H04 a missing fragment fails the stop");
        rotate_cleanup(next);
    }
    void create_increment() {
        using End = AofManager::RewriteEnd;
        using Syncer = storage::Syncer;
        open_log();
        char directory[] = "build/v13-create-XXXXXX";
        require(::mkdtemp(directory), "private directory");
        aof.directory_path_ = directory;
        aof.appendfilename_ = "a";
        aof.file_path_ = file;
        aof.rewrite_target_sequence_ = 2;
        const std::string path = std::string(directory) + "/a.2.incr.tomo";
        std::string error;
        // A job behind the filing witnesses the release of its last reference.
        auto drained = [] {
            std::atomic<bool> done{false};
            require(Syncer::call(Syncer::Lane::Create, [](void* arg) {
                static_cast<std::atomic<bool>*>(arg)->store(true);
                return 0;
            }, &done), "create lane");
            while (!done) std::this_thread::yield();
        };
        test_writer = std::this_thread::get_id();
        enum class Stop { Write, Sync, Cancel };
        for (const Stop stop : {Stop::Write, Stop::Sync, Stop::Cancel}) {
            hold_header = true;
            deny_header = stop == Stop::Write;
            held_header = -1;
            release_header = false;
            require(aof.prepare_next(true, error) == End::Waiting, "header under way");
            while (held_header < 0 && aof.filing_under_way()) std::this_thread::yield();
            require(held_header >= 0, "saw the header write");
            check(aof.prepare_next(true, error) == End::Waiting && aof.prepare_next(false, error) == End::Waiting,
                  "neither a retry nor a replacement takes a file with a pending header");
            if (stop == Stop::Cancel) aof.drop_next();
            if (stop == Stop::Sync) {
                fault_fd = held_header;
                syncs = 0;
                deny_sync = true;
            }
            release_header = true;
            drained();
            hold_header = false;
            if (stop == Stop::Sync) {
                fault_fd = -1;
                deny_sync = false;
                require(syncs == 1, "sync of the new header");
                check(aof.prepare_next(true, error) == End::Failed &&
                      error == "could not sync new AOF increment", "the header sync error reaches the writer");
            } else if (stop == Stop::Write) {
                check(aof.prepare_next(true, error) == End::Failed &&
                      error == "could not initialize new AOF increment", "the header write error reaches the writer");
            }
            check(!aof.next_ && ::access(path.c_str(), F_OK) != 0 && errno == ENOENT && aof.recording(),
                  stop == Stop::Cancel ? "a late creation removes its own file" : "the failed header leaves only the old log");
        }
        require(!::link(file, path.c_str()), "pre-existing increment");
        auto result = aof.prepare_next(true, error);
        drained();
        if (result == End::Waiting) result = aof.prepare_next(true, error);
        check(result == End::Failed && !::access(path.c_str(), F_OK) && aof.recording(),
              "failed exclusive creation leaves somebody else's file alone");
        rotate_cleanup(path);
    }
    // PERSIST.3, the cut. With the owners stopped the writer drains its writes, and does not wait for a sync that is
    // under way or make one. The old increment and the manifest are synced behind the stop, and no record goes into
    // the next one before the manifest that names both is on the device.
    void turn(int fail) {
        open_log();
        Submission sub;
        sub.bind(ring.raw());
        active = &sub;
        aof.engine_ = PersistIoEngine::Uring;
        aof.set_fsync_policy(AppendFsyncPolicy::Everysec);
        char directory[] = "build/v13-turn-XXXXXX";
        require(::mkdtemp(directory), "private directory");
        const std::string old = std::string(directory) + "/a.1.incr.tomo", next = std::string(directory) + "/a.2.incr.tomo";
        require(!::link(file, old.c_str()), "the increment under its name");
        aof.directory_path_ = directory;
        aof.appendfilename_ = "a";
        aof.manifest_path_ = std::string(directory) + "/a.manifest";
        aof.increments_ = {{1, "a.1.incr.tomo"}};
        aof.increment_starts_ = {{0, 0}};
        aof.rewrite_target_sequence_ = 2;
        aof.rewrite_in_progress_ = true;
        const auto listed = [&] {
            unsigned increments = 0;
            char line[256];
            FILE* const manifest = std::fopen(aof.manifest_path_.c_str(), "r");
            while (manifest && std::fgets(line, sizeof(line), manifest)) increments += std::strstr(line, " type i ") != nullptr;
            if (manifest) std::fclose(manifest);
            return increments;
        };
        std::string error;
        while (aof.prepare_next(true, error) == AofManager::RewriteEnd::Waiting) std::this_thread::yield();
        require(!::access(next.c_str(), F_OK) && !listed(), "the next increment is made ahead, and no manifest names it");
        // A write and the sync behind it that takes long.
        post(0);
        aof.writer_pass(owner, ring);
        sub.hold_syncs = true;
        ring.submit_and_reap();
        aof.pump_io_completions(owner, ring);
        require(aof.fsync_inflight_ == 1 && aof.written_sequence_ == 1, "a sync under way");
        post(1);
        if (fail == 2) require(!::mkdir((aof.manifest_path_ + ".tmp." + std::to_string(::getpid()) + ".2").c_str(), 0700), "no room for a manifest");
        const unsigned syncs = sub.syncs;
        const bool marked = aof.rewrite_mark(owner, ring, 1, 0, error);
        check(marked && aof.written_sequence_ == 2 && aof.fsync_inflight_ == 1 && sub.syncs == syncs && !aof.failed(),
              "the cut writes what was posted, waits for no sync and makes none");
        post(0, 1);
        for (int i = 0; i < 50; ++i) {
            aof.writer_pass(owner, ring, true);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        check(aof.turning() && aof.chunk_in_[0].depth() == 1 && aof.written_sequence_ == 2 && aof.fd_ >= 0,
              "nothing is written until the sync that was under way has spoken");
        if (fail == 1) sub.fail_sync = EIO;  // it is the one that hears of a lost page
        sub.hold_syncs = false;
        for (int i = 0; i < 2000 && aof.turning(); ++i) {
            ring.submit_and_reap();
            aof.pump_io_completions(owner, ring);
            aof.writer_pass(owner, ring, true);
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        require(!aof.turning(), "the turn ends");
        sub.fail_sync = 0;
        if (fail != 1) {
            for (int i = 0; i < 20 && aof.pending_chunks(); ++i) {
                aof.writer_pass(owner, ring, true);
                ring.submit_and_reap();
                aof.pump_io_completions(owner, ring);
            }
        }
        auto first = replay(old.c_str());
        if (!fail) {
            const auto starts = aof.increment_starts_.back();
            auto second = replay(next.c_str(), &starts);
            check(listed() == 2 && first && first->replayed_records == 2 && second && second->replayed_records == 1 &&
                      aof.active_incr_sequence_ == 2 && starts == first->next_sequence,
                  "then the log goes on in the next increment, behind a manifest that names both");
            check(aof.durable_sequence_ >= 2 && aof.chunk_in_[0].owed.synced >= 1, "and the old one is proven");
        } else if (fail == 1) {
            check(aof.failed() && first && first->replayed_records == 2, "a lost page of the old increment closes the log");
        } else {
            check(!aof.failed() && !listed() && ::access(next.c_str(), F_OK) != 0 && first && first->replayed_records == 3 &&
                      aof.active_incr_sequence_ == 1,
                  "without a manifest the log goes on in the old increment, and only the rewrite is over");
        }
        active = nullptr;
        ::rmdir((aof.manifest_path_ + ".tmp." + std::to_string(::getpid()) + ".2").c_str());
        for (const auto& path : {old, next, aof.manifest_path_}) ::unlink(path.c_str());
        ::rmdir(directory);
    }
    void control_wait(bool sync) {
        open_log();
        Submission sub;
        sub.bind(ring.raw());
        active = &sub;
        aof.engine_ = PersistIoEngine::Uring;
        auto wait = [&] {
            uint64_t offset = size();
            return sync ? aof.wait_control_sync(owner, ring, aof.fd_)
                        : aof.write_header_uring(owner, ring, aof.fd_, offset);
        };
        sub.delay = 2;
        require(wait() && sub.calls == 3 && !aof.io_inflight_, "EINTR and timeout before CQE");
        const auto pid = ::fork();
        require(pid >= 0, "fork terminal enter case");
        if (!pid) {
            const auto before = size();
            sub.calls = 0;
            sub.hard_error = true;
            if (wait() || !sub.calls || !aof.failed()) std::_Exit(76);
            // The ring answers after all, at once: the abandoned entry runs, if it still can.
            sub.hard_error = false;
            sub.delay = 0;
            ring.submit_and_reap();
            aof.pump_io_completions(owner, ring);
            if (sub.head != sub.tail || sub.nops != 1) std::_Exit(74);
            std::_Exit(size() == before && !aof.io_inflight_ ? 0 : 75);
        }
        int status;
        require(::waitpid(pid, &status, 0) == pid && WIFEXITED(status), "enter child status");
        active = nullptr;
        // 77: still retrying. 76: success, or a failure the log does not know. 75: a stale effect.
        // 74: the abandoned entry was not withdrawn, or its completion was not consumed.
        if (WEXITSTATUS(status)) std::printf("  child status=%d\n", WEXITSTATUS(status));
        check(WEXITSTATUS(status) == 0, sync ? "E.A12 permanent sync enter failure"
                                             : "E.A12 permanent header enter failure");
    }
    void reset_race() {
        std::atomic<bool> reading{}, done{};
        std::thread reader([&] {
            do {
                (void)aof.rewrite_in_progress();
                reading.store(true, std::memory_order_release);
            } while (!done.load(std::memory_order_acquire));
        });
        while (!reading.load(std::memory_order_acquire)) std::this_thread::yield();
        aof.runtime_reset();
        done.store(true, std::memory_order_release);
        reader.join();
        check(!aof.configured() && !aof.rewrite_in_progress(), "T0 reset and wait_bound_ms reader (run under TSan)");
    }
