// The generated armed Phase2 with real Client/ROB retirement and a socket-free
// encoder sink. No Ring, kernel entry, clock or running worker is required.
namespace tomo {
struct HeldWbFixture {
    struct ServerFlags { static constexpr unsigned kClimonReply = 1, kClimonTracking = 2; };
    ServerFlags* srv_ = nullptr;
    wb_rule::Settings wb_config_{};
    wb_rule::PassClock wb_clock_{};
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
    unsigned visit(bool ordinary = false) {
        if (ordinary) return wb_rule::Phase2::serve<false, false, HeldWbFixture>(*this);
        return wb_rule::HeldPhase2::serve<false, false, HeldWbFixture>(*this);
    }
};
inline void held_wb_checks() {
    using T = CoreConcurrencyTest;
    for (unsigned scenario = 0; scenario < 6; ++scenario) {
        HeldWbFixture f;
        Client c(-1);
        for (unsigned i = 0; i < 8; ++i) {
            auto* op = c.rob().acquire<false>();
            T::require(op, "held WB capacity");
            op->reply_ival_ = i; op->reply_code_ = static_cast<uint8_t>(ReplyCode::Int);
            c.rob().publish();
            op->state.store(i < 3 ? OpState::Done : OpState::Issued);
        }
        if (scenario == 0 || scenario == 5) c.reorder_mark_long(3);
        if (scenario == 2) c.reorder_mark_long(1); // Done marks have no effect.
        if (scenario == 3) c.reorder_mark_long(4); // A later hole has no effect.
        if (scenario == 4) c.reorder_mark_long(0); // No Done prefix: no effect.
        if (scenario == 4) c.rob().at(0).state.store(OpState::Issued);
        f.enqueue(c); const unsigned work = f.visit(scenario == 5);
        if (scenario == 0) {
            T::require(f.last == wb_rule::Reason::Held && c.rob().flush_id() == 3 &&
                       !c.wb_wait_active() && f.wb_.sends == 1 &&
                       f.wb_clock_.park_timeout_ms(50) == 50,
                       "held WB serves first prefix with Held reason");
            T::require(c.reorder_long_slots() == (uint64_t{1} << 3), "unretired mark remains");
            for (unsigned i = 3; i < 8; ++i) c.rob().at(i).state.store(OpState::Done);
            f.enqueue(c); f.visit();
            T::require(c.reorder_long_slots() == 0 && f.wb_.retired == 8,
                       "held WB retire clears mark");
            // Reuse every ROB slot and then put a new hole in the old marked slot.
            while (c.rob().dispatch_id() < 64) {
                auto* op = c.rob().acquire<false>();
                op->reply_ival_ = c.rob().dispatch_id(); op->reply_code_ = static_cast<uint8_t>(ReplyCode::Int); c.rob().publish();
                op->state.store(OpState::Done);
            }
            f.enqueue(c); f.visit();
            for (unsigned i = 0; i < 8; ++i) {
                auto* op = c.rob().acquire<false>(); op->reply_ival_ = 64 + i; op->reply_code_ = static_cast<uint8_t>(ReplyCode::Int);
                c.rob().publish(); op->state.store(i < 3 ? OpState::Done : OpState::Issued);
            }
            f.enqueue(c); f.visit();
            T::require(f.last == wb_rule::Reason::Deferred && c.rob().flush_id() == 64,
                       "held WB reused slot has no stale mark");
        } else {
            T::require(f.last == wb_rule::Reason::Deferred && !f.wb_.sends &&
                       c.wb_wait_active(), "held WB no first-hole hint defers");
            T::require(!work && f.wb_clock_.park_timeout_ms(50) == 4,
                       "held WB finite deferral parks with a deadline");
            f.wb_clock_.now_us = 4001;
            T::require(f.visit(scenario == 5) == 0 &&
                       f.wb_clock_.park_timeout_ms(50) == 50,
                       "held WB expired insufficient prefix parks without deadline");
        }
    }
    // Clearing wraps through slot 63 and handles a full 64-slot retirement.
    Client c(-1);
    for (unsigned i = 0; i < 128; ++i) {
        auto* op = c.rob().acquire<false>(); c.rob().publish();
        c.reorder_mark_long(i); op->state.store(OpState::Done);
        if (i == 61 || i == 65 || i == 127) {
            wb_rule::HeldRetireMarks cleanup(c);
            c.rob().drain([](Op&) {});
        }
        if (i == 61 || i == 65 || i == 127)
            T::require(c.reorder_long_slots() == 0, "held WB wrapped retire clears marks");
    }
    for (unsigned i = 0; i < 64; ++i) {
        auto* op = c.rob().acquire<false>(); c.rob().publish();
        c.reorder_mark_long(c.rob().dispatch_id() - 1); op->state.store(OpState::Done);
    }
    { wb_rule::HeldRetireMarks cleanup(c); c.rob().drain([](Op&) {}); }
    T::require(c.reorder_long_slots() == 0, "held WB full-window retire clears marks");
    std::puts("PASS armed WB: Held first visit, unstamped/Done/later/empty controls, ordered retire, slot reuse and wrap");
}
}
