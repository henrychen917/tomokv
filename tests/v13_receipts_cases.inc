    // One completed command, as its owner hands it to persistence.
    struct Command {
        Client client{-1};
        Op op;
        std::string verb;
        Command(const char* name, uint64_t id) : verb(name) {
            client.set_id(id);
            op.reset();
            require(op.push_arg(Slice(verb.data(), verb.size())), "argument");
            op.spec = command_lookup(op.arg(0));
            require(op.spec, "command registered");
            reply_ok(op.sink());
        }
        std::string reply() { return {op.reply.data(), op.reply.size()}; }
    };
    static inline std::vector<uint64_t> retired;
    // Every caller publishes Done itself when persistence does not hold the completion.
    template <class... Participants>
    void complete(Command& c, Participants... participants) {
        if (!aof.defer_completion(0, c.op, &c.client, participants...) &&
            c.op.state.exchange(OpState::Done) != OpState::Done)
            retired.push_back(c.client.id());
    }
    void owner_pass(bool all_posted = true) {
        aof.finish_completions(0, all_posted, nullptr,
                               [](void*, Client* client) { retired.push_back(client->id()); });
    }
    // The default engine holds receipts under always only, where a failure ends the process.
    void receipts() {
        aof.configured_ = true;  // Server::init has turned the fixture's log off
        retired.clear();
        retired.reserve(8);
#if !TOMO_STRICT_BUILD
        aof.set_fsync_policy(AppendFsyncPolicy::Always);
#endif
    }
    std::atomic<uint64_t>& frontier() {
#if TOMO_STRICT_BUILD
        return aof.written_sequence_;
#else
        return aof.durable_sequence_;
#endif
    }
    // A post, as the reply gate sees it: the place it took, and whose it was.
    void posts(uint32_t owner, uint64_t sequence) {
        aof.posted_sequence_ = sequence;
        aof.chunk_in_[owner].cover = sequence;
    }
    void insertion(bool blocked) {
        receipts();
#if !TOMO_STRICT_BUILD
        aof.runtime_enabling_ = true;  // the setup phase of a live enable: a failure returns
#endif
        Command first(blocked ? "BLPOP" : "SET", 1), next("SET", 2);
        if (blocked) first.op.attach_blocking_state(reinterpret_cast<BlockingState*>(&first));
        fail_new = 1;
        complete(first);
        require(!fail_new && aof.failed(), "receipt allocation failed");
        if (blocked) complete(first);  // the registry's wake, after the last task's completion
        owner_pass();
        const auto reply = first.reply();
        std::printf("  retired=%zu reply=%.40s\n", retired.size(), reply.substr(0, reply.find('\r')).c_str());
        check(retired == std::vector<uint64_t>{1} && first.op.state == OpState::Done &&
                  reply.starts_with("-UNCERTAIN "),
              blocked ? "E.A02 blocked: one completion, one explicit error"
                      : "E.A02 ordinary: one completion, one explicit error");
        complete(next);
        owner_pass();
        check(std::count(retired.begin(), retired.end(), 2) == 1 && next.op.state == OpState::Done,
              "E.A02 the next slot retires once");
        first.op.detach_blocking_state();
    }
    // Four writes: one covered, one still being written, one whose peers have not posted, one not
    // batched yet. Then the log closes.
    void failure() {
        receipts();
#ifdef V13_RECEIPTS_BASE
        Command covered("SET", 1), held("SET", 2), remote("SET", 3), open("SET", 4);
#else
        Command covered("SET", 1), held("SET", 2), remote("BLPOP", 3), open("SET", 4);
        remote.op.attach_blocking_state(reinterpret_cast<BlockingState*>(&remote));  // participants unknown
#endif
        posts(0, 1);
        complete(covered);
        owner_pass();
        posts(0, 2);
        complete(held);
        owner_pass();
        complete(remote);
#ifdef V13_RECEIPTS_BASE
        aof.chunk_in_[0].pending_remote = true;
#endif
        aof.chunk_in_[1].buffered = 1;  // the other owner has not posted what it staged
        owner_pass();
        complete(open);
        require(retired.empty(), "all four are held");
        frontier() = 1;
        aof.set_fsync_policy(AppendFsyncPolicy::Everysec);  // default engine: relaxed meanwhile
        aof.fail("fixture failure", ENOSPC);
        owner_pass(false);
        std::string outcome;
        for (Command* c : {&covered, &held, &remote, &open})
            outcome += c->reply().starts_with("+OK") ? "ok " : "uncertain ";
        std::printf("  retired=%zu %s\n", retired.size(), outcome.c_str());
        check(retired == std::vector<uint64_t>{1, 2, 3, 4} && outcome == "ok uncertain uncertain uncertain ",
              "E.A03 a closed log acknowledges exactly what it covers, in order");
        remote.op.detach_blocking_state();
    }
#ifndef V13_RECEIPTS_BASE
    // Owner 1 keeps something open for long, as under a script that does not end.
    void stranger() {
        receipts();
        Command own("SET", 1), beside("DEL", 2), with("DEL", 3), unknown("BLPOP", 4);
        unknown.op.attach_blocking_state(reinterpret_cast<BlockingState*>(&unknown));
        AofManager::Owners self, both;
        self.add(0);
        both.add(0);
        both.add(1);
        aof.chunk_in_[1].buffered = 1;
        complete(own);
        complete(beside, &self);
        complete(with, &both);
        complete(unknown);
        owner_pass();
        const bool others = retired == std::vector<uint64_t>{1, 2};
        aof.chunk_in_[1].buffered = 2;  // it stages more, and posts nothing
        owner_pass();
        const bool held = retired.size() == 2;
        aof.chunk_in_[1].published = 2;
        owner_pass();
        check(others && held && retired == std::vector<uint64_t>{1, 2, 3, 4},
              "C.C19 an owner that does not post delays only who shows its data");
        unknown.op.detach_blocking_state();
    }
#endif
#ifndef V13_RECEIPTS_BASE
    // PERSIST.2. One command after the other finishes on this IO, each showing one owner's data.
    std::vector<uint64_t> leave() {
        std::vector<uint64_t> ids;
        AofManager::Waiters out;
        while (aof.take_covered_replies(0, out))
            for (const auto& waiter : out) ids.push_back(waiter.client->id());
        return ids;
    }
    void hold(Client& client, std::initializer_list<uint32_t> owners, uint64_t sequence = 0) {
        AofManager::Waiters one(1);
        one[0].client = &client;
        for (uint32_t owner : owners) one[0].owners.add(owner);
        one[0].sequence = sequence;
        aof.hold_replies(0, one);
    }
    // A reply waits for the workers whose data it shows, and for nobody else.
    void own_positions() {
        using Ids = std::vector<uint64_t>;
        receipts();
        Client a{-1}, b{-1}, c{-1}, d{-1}, e{-1}, f{-1};
        uint64_t id = 0;
        for (Client* client : {&a, &b, &c, &d, &e, &f}) client->set_id(++id);
        posts(0, 3);
        frontier() = 3;
        posts(1, 9);  // the log does not have this yet
        hold(a, {0});
        check(leave() == Ids{1}, "PERSIST.2 a read of a worker whose posts the log has leaves at once");
        hold(b, {1});
        hold(c, {0, 1});
        check(leave().empty(), "a read that can show an unlogged write waits");
        aof.chunk_in_[0].cover = 6;  // worker 0 posts, before what worker 1 has posted
        hold(d, {0});
        check(leave().empty(), "worker 0 owes the log now");
        frontier() = 6;
        check(leave() == Ids{4}, "the reply that needs less of the log leaves first, though it came last");
        frontier() = 9;
        check(leave() == Ids{2, 3}, "the others leave with the rest, together");
        // A shard moves from worker 1 to worker 0 while the log lags behind.
        posts(1, 12);
        aof.note_owner_change();
        hold(e, {0});
        check(leave().empty(), "PERSIST.2 the new owner of a shard answers for what the old one logged");
        frontier() = 12;
        check(leave() == Ids{5}, "and only until the log has that");
        // FUNCTION: no owner stands for its record.
        aof.posted_sequence_ = 15;
        hold(f, {}, aof.posted_sequence());
        check(leave().empty(), "a reply without an owner waits for the place it names");
        frontier() = 15;
        check(leave() == Ids{6}, "and leaves when the log has it");
        check(aof.covers(AofManager::Owners::all()), "nothing is outstanding");
        aof.chunk_in_[1].buffered = 1;
        AofManager::Owners first, second;
        first.add(0);
        second.add(1);
        check(aof.covers(first) && !aof.covers(second), "what a worker has open concerns its readers only");
        aof.chunk_in_[1].published = 1;
    }
    // The fragment of a group: whoever shows it waits for the group's marker as well.
    void marker_covers() {
        receipts();
        open_log();
        AofProducer log;
        log.init(&aof, 1, 0);
        AofOwnerContext member{1, &ring, &owner.sig()}, decider{0, &ring, &owner.sig()};
        const auto group = aof_create_group(aof, {1});
        require(group && log.begin_group(group) &&
                    log.record_group_candidate(Slice("k"), nullptr) && log.finish_group(),
                "stage the fragment");
        require(aof_commit_group(aof, group, 1, decider) && log.flush(member) && !log.has_pending(),
                "marker and fragment posted");
#if TOMO_STRICT_BUILD
        const uint64_t marker = aof.posted_sequence();  // the only slot drawn: a fragment has none
#else
        const uint64_t marker = aof.posted_sequence() - 1;  // the fragment came after it
#endif
        check(aof.chunk_in_[1].cover >= marker && aof.chunk_in_[0].cover == 0,
              "PERSIST.2 a fragment's reader waits for the marker, the decider's readers do not");
    }
#endif
    // Owner 1 posts until its channel is full. Nobody empties it: the writer is parked in a CONFIG
    // rendezvous, or its device is slow.
    std::shared_ptr<AofGroupDecision> full_channel() {
        aof.configured_ = true;
        for (size_t posted = 0;; ++posted) {
            require(posted < 100000, "the channel has a limit");
            auto chunk = std::make_unique<AofChunk>();
            chunk->sid = 1;
#if TOMO_STRICT_BUILD
            chunk->slots.push_back(aof.reserve_order_slot());
#endif
            if (!aof.post_chunk(1, chunk, ring, owner.sig())) break;
        }
        const auto group = aof_create_group(aof, {1});
        require(group != nullptr, "group");
        return group;
    }
    void commit(const std::shared_ptr<AofGroupDecision>& group, bool& done) {
        AofOwnerContext context{1, &ring, &owner.sig()};
        const bool posted = aof_commit_group(aof, group, 7, context);
        std::atomic_ref(done).store(posted);
    }
    static bool soon(auto condition) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!condition())
            if (std::chrono::steady_clock::now() > deadline) return false;
        return true;
    }
    void decider_alone() {
        const auto group = full_channel();
        const auto pending = aof.pending_chunks();
        bool done = false;
        std::thread decider([&] { commit(group, done); });
        const bool alone = soon([&] { return std::atomic_ref(done).load(); });
        const auto added = aof.pending_chunks() - pending;
        for (AofChunk* chunk = nullptr; !alone && aof.chunk_in_[1].recv(chunk);) {
            delete chunk;  // the old decider needs the writer to go on
            aof.chunk_in_[1].retire();
        }
        decider.join();
        check(alone && added == 1 && group->ticket.load() == 7,
              "a group commits while its owner's channel is full, and its marker is queued");
    }
#ifndef V13_RECEIPTS_BASE
    // The decider stops on its way into the writer's list. Nobody may post a fragment before the
    // marker has its sequence: whoever finds a participant's fragment posted waits for a frontier
    // behind the marker.
    void marker_first() {
        const auto group = full_channel();
        const auto before = aof.posted_sequence();
        std::unique_lock list(aof.chunk_in_[aof.writer_tid_].function_journal_mu);
        bool done = false;
        std::thread decider([&] { commit(group, done); });
        const bool drawn = soon([&] { return aof.posted_sequence() != before; });
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        const bool early = group->ticket.load() != 0;
        list.unlock();
        decider.join();
        check(drawn && !early && group->ticket.load() == 7,
              "C.C19 a group's marker has its sequence before its ticket can be seen");
    }
#endif
    // DEBUG LOADAOF waits on an IO thread, here owner 1. Another owner has decided a group and posted
    // its marker. The writer keeps that until owner 1 has posted the group's only fragment.
    void own_fragment() {
        aof.configured_ = true;
        open_log();
        Ring mailbox;
        require(mailbox.init(8), "epoll wake");
        ThreadCtx& self = server.thread(1);
        self.set_ring(&mailbox);
        struct Owner {
            AofProducer log;
            AofOwnerContext context;
        } waiting{{}, {1, &mailbox, &self.sig()}};
        waiting.log.init(&aof, 1, 0);
        cfgfix_register_executor(&server, 1, &waiting, [](void* p, int action) {
            auto& own = *static_cast<Owner*>(p);
            return action != 2 || (own.log.flush(own.context) && !own.log.has_pending());
        });
        const auto group = aof_create_group(aof, {1});
        require(group && waiting.log.begin_group(group) &&
                    waiting.log.record_group_candidate(Slice("k"), nullptr) && waiting.log.finish_group(),
                "stage the fragment");
        AofOwnerContext decider{0, &ring, &owner.sig()};
        require(aof_commit_group(aof, group, 1, decider) && aof.pending_chunks() == 1, "marker posted");
        std::atomic<bool> stop{false};
        std::thread writer([&] {
            while (!stop.load()) {
                aof.writer_pass(server.thread(0), ring, true);
                settle_sync(server.thread(0));
                std::this_thread::yield();
            }
        });
        const auto began = std::chrono::steady_clock::now();
        const bool drained = [&](auto& log) {
            if constexpr (requires { log.wait_until_drained(self, 2000); })
                return log.wait_until_drained(self, 2000);
            else
                return log.wait_until_drained(2000);  // T0
        }(aof);
        const std::chrono::duration<double> took = std::chrono::steady_clock::now() - began;
        stop.store(true);
        writer.join();
        std::printf("  drained=%d after %.3f s, %llu left\n", drained, took.count(),
                    static_cast<unsigned long long>(aof.pending_chunks()));
        check(drained && !waiting.log.has_pending(), "the wait for a drained log posts what its own owner has");
        cfgfix_register_executor(&server, 1, nullptr, nullptr);
        self.set_ring(nullptr);
    }
    // This ring is a mailbox: a sync runs on the thread for that (syncer.h) and comes back as mail.
    void settle_sync(ThreadCtx& writer) {
        for (unsigned i = 0; aof.io_inflight_ && i < 5000; ++i) {
            aof.pump_io_completions(writer, ring);
            ::usleep(1000);
        }
        require(!aof.io_inflight_, "the sync came back");
    }
    void downgrade(AppendFsyncPolicy next) {
        aof.configured_ = true;
        retired.clear();
        open_log();
        aof.set_fsync_policy(AppendFsyncPolicy::Always);
        Command write("SET", 1);
        posts(0, 1);
        aof.written_sequence_ = 1;  // in the file, not synced
        complete(write);
        owner_pass();
        require(retired.empty(), "held for its sync");
        aof.last_fsync_ms_ = monotonic_ms();  // everysec alone would wait a second
        aof.set_fsync_policy(next);
        owner_pass();
        const bool early = !retired.empty();
        aof.writer_pass(owner, ring);
        settle_sync(owner);
        const bool synced = aof.durable_sequence_ == 1;
        owner_pass();
        check(!early && synced && retired == std::vector<uint64_t>{1},
              next == AppendFsyncPolicy::No ? "E.A08 always to no: the receipt keeps its sync"
                                            : "E.A08 always to everysec: the receipt keeps its sync");
    }
