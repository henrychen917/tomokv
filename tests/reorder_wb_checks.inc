// The write-back rule with real Client/ROB retirement and a socket-free encoder sink, for a command
// that its owner may set aside. No Ring, kernel entry, clock or running worker is required.
namespace tomo {
inline bool held_wb_remove = false;  // control 17: the workers that send such a command hear nothing
struct HeldWbFixture {
    struct ServerFlags { static constexpr unsigned kClimonReply = 1, kClimonTracking = 2; };
    ServerFlags* srv_ = nullptr;
    unsigned climon_armed_cached_ = 0;
    std::deque<Client*> pending_serve_;
    wb_rule::Reason last = wb_rule::Reason::Other;
    unsigned visits = 0;
    struct Encoder {
        unsigned retired = 0, sends = 0;
        template <bool, bool, bool> bool serve(Client& c) {
            ++sends;
            c.rob().drain([&](Op& op) {
                CoreConcurrencyTest::require(op.reply_ival_ == retired++, "held WB reply order and no duplicate");
            });
            return true;
        }
    } wb_;
    void wb_note_reason(wb_rule::Reason r) { last = r; ++visits; }
    bool climon_reply_suppressed(Client*) { return false; }
    unsigned climon_serve_suppressed(Client*) { std::abort(); }
    void enqueue(Client& c) { c.set_serve_pending(true); pending_serve_.push_back(&c); }
    unsigned visit() { return wb_rule::Phase2::serve<false, false, HeldWbFixture>(*this); }
};
inline void held_wb_checks() {
    using T = CoreConcurrencyTest;
    // What the owner tells: a shape that is long but takes less than a send is brief, so replies wait
    // for it. Not where it may be set aside. Then only an ordinary shape is brief.
    r7::ReorderLearn costs(2, !held_wb_remove);
    static const CommandSpec read("LRANGE", 1, -1, CmdFlags::Readonly, [](Shard&, Op&) {}, 1, 1, 1);
    auto late = [&](Op& op) {
        op.spec = &read;
        const auto cell = cost::shape(op);
        while (!costs.workers[1].table.late(cell) || costs.workers[1].table.cold(cell))
            costs.complete(1, {32, costs.generation(), 40, cell, 0, -1}, 1);
        T::require(costs.workers[1].table.brief(cell), "held WB: long, and shorter than a send");
        costs.workers[0].hints.collect(costs.generation());
        wblat::Thread row; row.hints = &costs.workers[0].hints;
        wblat::Binding bind(&row);
        wblat::predict(op, 1);
        op.spec = nullptr;
    };
    for (unsigned scenario = 0; scenario < 5; ++scenario) {
        HeldWbFixture f;
        Client c(-1);
        for (unsigned i = 0; i < 8; ++i) {
            auto* op = c.rob().acquire<false>();
            T::require(op, "held WB capacity");
            wblat::prepare(*op); op->wb_class = wblat::Read; op->wb_owners_lo = 1;
            op->reply_ival_ = i; op->reply_code_ = static_cast<uint8_t>(ReplyCode::Int);
            if ((scenario == 0 && i == 3) || (scenario == 2 && i == 1) ||  // done: no effect
                (scenario == 3 && i == 4) ||                               // a later member releases too
                (scenario == 4 && i == 0)) late(*op);                      // nothing finished before it
            c.rob().publish();
            op->state.store(i < 3 ? OpState::Done : OpState::Issued);
        }
        wblat::form(c, 0);
        if (scenario == 4) c.rob().at(0).state.store(OpState::Issued);
        f.enqueue(c); const unsigned work = f.visit();
        if (scenario == 0 || scenario == 3) {
            T::require(f.last == wb_rule::Reason::Other && c.rob().flush_id() == 3 &&
                       !c.wb_wait_active() && f.wb_.sends == 1,
                       "held WB serves first prefix on late member");
            for (unsigned i = 3; i < 8; ++i) c.rob().at(i).state.store(OpState::Done);
            f.enqueue(c); f.visit();
            T::require(f.wb_.retired == 8, "held WB retires the rest");
            // Reuse every ROB slot and then put a new hole in the old marked slot.
            while (c.rob().dispatch_id() < 64) {
                auto* op = c.rob().acquire<false>();
                op->reply_ival_ = c.rob().dispatch_id(); op->reply_code_ = static_cast<uint8_t>(ReplyCode::Int); c.rob().publish();
                op->state.store(OpState::Done);
            }
            f.enqueue(c); f.visit();
            for (unsigned i = 0; i < 8; ++i) {
                auto* op = c.rob().acquire<false>();
                wblat::prepare(*op); op->wb_class = wblat::Read; op->wb_owners_lo = 1;
                op->reply_ival_ = 64 + i; op->reply_code_ = static_cast<uint8_t>(ReplyCode::Int);
                c.rob().publish(); op->state.store(i < 3 ? OpState::Done : OpState::Issued);
            }
            wblat::form(c, 64);
            f.enqueue(c); f.visit();
            T::require(f.last == wb_rule::Reason::Deferred && c.rob().flush_id() == 64,
                       "held WB reused slot has no stale mark");
        } else {
            T::require(f.last == wb_rule::Reason::Deferred && !f.wb_.sends &&
                       !c.wb_wait_active(), "short group waits without legacy timer");
            T::require(!work, "no synthetic deadline");
            usleep(5000);
            T::require(!f.visit() && !f.wb_.sends, "time alone cannot release");
            for (unsigned i = 0; i < 8; ++i) c.rob().at(i).state.store(OpState::Done);
            f.visit();
            T::require(f.wb_.sends == 1 && f.wb_.retired == 8, "last member releases once");
        }
    }
    std::puts("PASS WB for commands that may be set aside: first visit, done/later/empty controls, ordered retire, slot reuse");
}
}
