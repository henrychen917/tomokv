    void begin(PersistIoEngine engine, AppendFsyncPolicy policy) {
        open_log();
        // The normal fixture opens with O_APPEND. Production ring writes are positional.
        if (engine == PersistIoEngine::Uring)
            require(!::fcntl(aof.fd_, F_SETFL, 0), "use positional ring writes");
#if TOMO_STRICT_BUILD
        require(aof.write_order_origin(owner, ring, aof.fd_, aof.posted_sequence() + 1,
                                       aof.file_offset_), "strict order origin");
        aof.last_good_offset_ = aof.file_offset_;
#endif
        aof.engine_ = engine;
        aof.set_fsync_policy(policy);
    }
    bool post(unsigned sid, unsigned seq, bool full = false) {
        auto c = std::make_unique<AofChunk>();
        c->sid = sid;
        c->sequence = seq;
        c->records = 1;
        constexpr uint32_t header = 40;
        c->bytes.resize(full ? kAofChunkBytes : header + 1);
        auto* rec = c->bytes.data();
        snapshot_put_u32(rec, 0x43524f41);
        rec[4] = static_cast<uint8_t>(AofRecordKind::Del);
        rec[7] = 1;
        snapshot_put_u32(rec + 8, c->bytes.size() - header);
        snapshot_put_u32(rec + 12, header);
        snapshot_put_u64(rec + 24, UINT64_MAX);
        rec[header] = 'a' + sid;
#if TOMO_STRICT_BUILD
        c->slots.push_back(aof.reserve_order_slot());
        snapshot_put_u64(rec + 32, c->slots.front());
#endif
        const bool ok = aof.post_chunk(sid, c, ring, owner.sig());
        require(bool(c) != ok, "one owner of the DEL");
        return ok;
    }
    uint64_t held_back(unsigned tid) { return aof.chunk_in_[aof.writer_tid_].taken[tid].before; }
    unsigned queued(unsigned tid) { return aof.chunk_in_[tid].depth(); }
    uint64_t written() { return aof.written_sequence_.load(); }
    uint64_t durable() { return aof.durable_sequence_.load(); }
    unsigned requests() { return aof.io_inflight_; }
    void pump(ThreadCtx& writer, Ring& ring) { aof.pump_io_completions(writer, ring); }
    void rewriting(bool value) { aof.rewrite_in_progress_ = value; }
    unsigned slots() { return aof.chunk_in_[0].producer_free_slots(); }
    bool room_waiting(unsigned tid) { return aof.chunk_in_[tid].waiting(); }
    bool gate(unsigned tid) { return aof.gate_waiters_.peek(tid / 64) >> (tid % 64) & 1; }
    // The budget is this and stays so, or it is read from the machine whenever somebody asks.
    static void pin(storage::Account& ledger, uint64_t budget) {
        ledger.limit.store(budget);
        ledger.read_cost.store(UINT64_MAX);
    }
    bool train() { return bool(aof.chunk_in_[aof.writer_tid_].train); }
    auto& credit() { return aof.chunk_in_[aof.writer_tid_].window; }
    auto retained() { return aof.writes_.size(); }
    auto account() {
        if (!aof.chunk_in_[aof.writer_tid_].account) require(aof.provision_storage(), "fund log");
        return aof.chunk_in_[aof.writer_tid_].account;
    }
#if TOMO_STRICT_BUILD
    // As an abort of some other group asks for: the next pass looks at all markers again, by their slots, and at this
    // one first.
    std::shared_ptr<AofGroupDecision> all_markers_again(size_t count) {
        aof.revisit_markers();
        require(aof.pending_commits_.size() == count, "a pass will look at all of them");
        aof.pending_commits_.sort([](const auto& a, const auto& b) { return a->group->slot < b->group->slot; });
        return aof.pending_commits_.front()->group;
    }
#endif
    // The frames of the file, as (shard, sequence). A marker is shard -1.
    std::vector<std::pair<int, unsigned>> frames() {
        std::vector<std::pair<int, unsigned>> found;
        const off_t size = ::lseek(aof.fd_, 0, SEEK_END);
        std::vector<uint8_t> all(size);
        require(::pread(aof.fd_, all.data(), size, 0) == size, "read the log");
        for (size_t at = 80; at + 40 <= all.size(); at += 40 + snapshot_get_u32(&all[at + 16]))
            if (snapshot_get_u32(&all[at + 4]) != UINT32_MAX ||
                all[at + 40 + 4] == static_cast<uint8_t>(AofRecordKind::GroupCommit))
                found.emplace_back(int(snapshot_get_u32(&all[at + 4])), snapshot_get_u32(&all[at + 8]));
        return found;
    }
    void bind_device() { aof.writer_ring_.store(&ring); }
    void park_controls(unsigned count) {
        for (unsigned i = 0; i < count; ++i) {
            auto decision = aof_create_group(aof, {0});
            require(bool(decision), "reserve control");
            auto marker = std::move(decision->commit);
            marker->group = decision;
            decision->ticket.store(i + 1);
            aof.pending_commits_.push_back(std::move(marker));
            ++aof.pending_chunks_;
        }
    }
