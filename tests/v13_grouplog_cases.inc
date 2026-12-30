    // The local cut harness runs the command on the IO writer's shard.
    // A strict unit can fill the channel before its serializer returns.
    void bind_cut_ring() { aof.writer_ring_.store(&ring); }

    // The strict reader applies units and slots only behind an order origin.
    uint64_t open_ordered_log() {
        open_log();
#if TOMO_STRICT_BUILD
        require(aof.write_order_origin(owner, ring, aof.fd_, aof.posted_sequence() + 1,
                                       aof.file_offset_), "order origin");
        aof.last_good_offset_ = aof.file_offset_;
#endif
        return aof.file_offset_;
    }
    // Alternate the owners and writer. A bounded channel can return credit
    // with a suffix still on its owner. A turn without progress ends the
    // schedule, even if a broken writer leaves that suffix stranded.
    bool settle() {
        auto& writer = server.thread(aof.writer_tid());
        for (;;) {
            bool pending = false;
            for (int sid : {0, 1}) {
                auto tid = server.worker_of_shard(sid);
                AofOwnerContext context{tid, &ring, &server.thread(tid).sig()};
                auto& producer = server.shard(sid).store().aof();
                pending |= !producer.flush(context) || producer.has_pending();
            }
            if (!aof.writer_pass(writer, ring, true))
                return !aof.pending_chunks() && (!pending || !aof.recording());
        }
    }
    // The one decision is made. Posting its GCMT may not need memory any more.
    void commit_reserved() {
        open_ordered_log();
        auto group = aof_create_group(aof, {0});
        require(group != nullptr, "group");
        AofOwnerContext context{0, &ring, &owner.sig()};
        fail_new = 1;
        const bool posted = aof_commit_group(aof, group, 1, context);
        const bool untouched = fail_new == 1;
        fail_new = 0;
        check(posted && untouched && !aof.failed() && aof.pending_chunks() == 1,
              "E.X05 a decided group posts its GCMT without allocating");
    }
