// Production receive/FIFO and parser paths with deterministic CQ/SQ and registration.
#define main busyrecv_original_main
#include "busyrecv_unit.cc"
#undef main

static unsigned unregistered;
extern "C" int __wrap_io_uring_unregister_buf_ring(io_uring*, int) noexcept {
    ++unregistered;
    return 0;
}
namespace tomo {
struct Adapt1Test {
    static void run() {
        ScriptBusyTest fixture;
        auto& io = fixture.io;
        auto& c = fixture.killer;
        fixture.server.script_unpublish(fixture.worker);
        for (Client* unused : {&fixture.script, &fixture.closing}) {
            unused->set_recv_armed(false);
            unused->msr_clear(Client::kMsrArmed);
        }
        auto& control = recv_ring_controls[fixture.worker];
        control = std::make_unique<RecvRingControl>();
        control->automatic = true;
        control->size = 64;
        // A terminal is insufficient while any old FIFO slice remains live.
        control->requests[0] = 1;
        const auto ping = frame({"PING"});
        fixture.park(0, ping);
        check(control->slices[0] == 1, "resize tracks parked slices");
        check(control->alternate.setup(io.ring_.raw(), 128, 4096, 1) == 0, "second group");
        control->current = 1;
        control->retiring = 0;
        control->size = 128;
        io.msr_ring_pass(0);
        check(unregistered == 0, "live request prevents unregister");
        io.msr_ended(&c, -ECANCELED);
        io.msr_ring_pass(1);
        check(unregistered == 0, "parked bytes prevent unregister after terminal");
        check(io.msr_deliver(&c) == ping.size(), "old FIFO delivered");
        check(std::string(c.rbuf(), c.rlen()) == ping, "old group bytes intact");
        io.msr_ring_pass(2);
        check(unregistered == 1 && !io.msr_ring_.active(), "old group retires after both fences");
        io.msr_arm(&c);
        check(c.msr_armed() && (c.msr_flags() & Client::kMsrGroup), "new receive uses new group");
        check(fixture.sqes[io.ring_.raw()->sq.sqe_tail - 1].buf_group == 1, "SQE group identity");
        io.msr_ended(&c, -ENOBUFS);
        c.advance_parse(c.rlen());
        c.reset_rbuf_at_quiescence();

        // A detached FIFO returns its buffer before parsing and survives overwrite/reuse.
        auto& budget = pass_request_states[fixture.worker];
        budget = std::make_unique<PassRequests>();
        budget->setting = 3;
        pass_requests_local = budget.get();
        auto& pool = io.msr_buffers(&c);
        std::memcpy(pool.data(0), ping.data(), ping.size());
        pool.take(0);
        io.msr_park(&c, 0, 0, ping.size());
        io.msr_release(&c, 0);
        check(pool.pinned() == 0 && budget->owned_bytes == ping.size(), "budget cannot pin buffers");
        std::memset(pool.data(0), 'x', ping.size());
        check(io.msr_deliver(&c) == ping.size(), "owned input delivered");
        check(std::string(c.rbuf(), c.rlen()) == ping && budget->owned_bytes == 0 && budget->parked.empty(),
              "owned bytes survive buffer reuse and free exactly once");
        // Five valid RESP frames including an error; budget counts published errors too.
        std::string input;
        for (int i = 0; i < 4; ++i) input += frame({i == 0 ? "NO_SUCH_COMMAND" : "PING"});
        size_t available;
        char* dst = c.read_space(input.size(), available, true);
        check(dst && available >= input.size(), "parse input capacity");
        std::memcpy(dst, input.data(), input.size()); c.commit_read(input.size());
        {
            PassRequestWindow window;
            io.parse_and_dispatch<false>(&c);
            check(budget->used == 3 && c.rob().dispatch_id() == 3, "exact cap includes error replies");
            check(c.rpos() < c.rlen(), "unparsed tail retained");
            io.parse_and_dispatch<false>(&c);
            check(c.rob().dispatch_id() == 3, "second visit cannot exceed pass cap");
        }
        {
            PassRequestWindow window;
            io.parse_and_dispatch<false>(&c);
            check(budget->used == 2 && c.rpos() == c.rlen(), "next pass dispatches remaining frames");
            auto* saved = pass_requests_local;
            { PassRequestSuspend nested; check(!pass_requests_local, "busy service bypasses exhausted budget"); }
            check(pass_requests_local == saved && budget->used == 2, "busy service restores outer budget");
        }
        // Close drops owned slices even with outstanding ROB entries.
        for (uint16_t bid : {uint16_t(0), uint16_t(1)}) {
            std::memcpy(pool.data(bid), ping.data(), ping.size());
            pool.take(bid); io.msr_park(&c, bid, 0, ping.size()); io.msr_release(&c, bid);
        }
        check(budget->owned_bytes == 2*ping.size() && control->slices[1] == 2, "close FIFO armed");
        io.msr_close(&c);
        check(!c.msr_held() && budget->owned_bytes == 0 && budget->parked.empty() &&
              control->slices[1] == 0 && pool.pinned() == 0, "close frees every owned slice");
        pass_requests_local = nullptr;
        budget.reset(); control.reset();
        std::puts("PASS adapt1: group lifetime, owned FIFO reuse, parser budget/error/retry, busy scope");
    }
};
}  // namespace tomo
int main() {
    check(command_registry_init(false), "registry");
    Config automatic;
    check(automatic.process_config_id == 0 &&
          std::strcmp(cfg_process_value(automatic, cfg_process_find(Slice("uring-recv-ring"))), "-1") == 0 &&
          std::strcmp(cfg_process_value(automatic, cfg_process_find(Slice("pass-requests"))), "-1") == 0,
          "automatic product defaults use implicit config storage");
    Config disabled;
    cfg_process_store(disabled, cfg_process_find(Slice("uring-recv-ring")), "0");
    cfg_process_store(disabled, cfg_process_find(Slice("pass-requests")), "0");
    check(std::strcmp(cfg_process_value(disabled, cfg_process_find(Slice("uring-recv-ring"))), "0") == 0 &&
          std::strcmp(cfg_process_value(disabled, cfg_process_find(Slice("pass-requests"))), "0") == 0 &&
          !pass_requests_local, "explicit zero overrides automatic defaults");
    for (unsigned tid=0; tid<128; ++tid)
        check(!recv_ring_controls[tid] && !pass_request_states[tid], "disabled policies allocate nothing");
    RecvRingControl ring;
    ring.automatic = true; ring.size = 64;
    check(ring.target(0, 64, 1000, 100) == 0, "population is required for growth");
    check(ring.target(100000000, 512, 2000, 101) == 0, "pressure is required for growth");
    check(ring.target(200000000, 512, 3000, 120) == 128, "pressure grows one power of two");
    ring.size = 128;
    for (unsigned i = 3; i < 6; ++i) check(!ring.target(i*100000000ull, 64, 3000, 120), "shrink hysteresis");
    check(ring.target(600000000, 64, 3000, 120) == 64, "shrink after four low windows");
    PassRequests pass; pass.setting = -1; pass.used = 512; pass.finish();
    check(!pass.engaged, "auto remains off at threshold");
    pass.used = 513; pass.finish(); check(pass.engaged && pass.limit() == 256, "auto engages above threshold");
    pass.used = 255;
    for (unsigned i=0; i<31; ++i) pass.finish();
    check(pass.engaged, "auto low-pass window bounded"); pass.finish();
    check(!pass.engaged && pass.engages == 1 && pass.disengages == 1, "auto disengages");
    for (const char* value : {"-1", "0", "16", "64", "1024"}) {
        std::string normalized, error;
        check(cfg_process_normalize(cfg_process_find(Slice("uring-recv-ring")), Slice(value), normalized, error), "valid ring grammar");
    }
    for (const char* value : {"-2", "1", "63", "65", "2048", "-", "+64"}) {
        std::string normalized, error;
        check(!cfg_process_normalize(cfg_process_find(Slice("uring-recv-ring")), Slice(value), normalized, error), "invalid ring grammar rejected");
    }
    Adapt1Test::run();
}
