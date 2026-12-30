// No sockets listening. Two actual fused IO owners, stepped at their control tails.
#define TOMO_CORE_CONCURRENCY_TEST
#define TOMO_CORE_CONCURRENCY_EMBED
#include "v13-c4-fixture.inc"
#undef TOMO_CORE_CONCURRENCY_EMBED

// While one of these lives, the clock shows its variable. A load made of counts has moments made of counts, and
// a clock that runs on beside it while the machine does something else would let a move's deadline pass.
struct Stands {
    static inline const uint64_t* at = nullptr;
    explicit Stands(const uint64_t& now) { at = &now; }
    ~Stands() { at = nullptr; }
};
extern "C" int __real_clock_gettime(clockid_t, timespec*);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* time) {
    if (!Stands::at || id != CLOCK_MONOTONIC) return __real_clock_gettime(id, time);
    *time = {time_t(*Stands::at / 1000000000), long(*Stands::at % 1000000000)};
    return 0;
}

namespace tomo {
struct LbPlannerTest {
    using Core = CoreConcurrencyTest;
    Core::Fixture<true> f{true, 2, 16};
    Server& s = f.server;
    IoLoop& a = f.io;
    IoLoop b;
    Client c{-1}, caller{-1};
    PassRequests first, second;
    int32_t hot[2]{};
    std::string error;

    static void check(bool ok, const char* why) {
        if (!ok) {
            std::printf("FAIL %s\n", why);
            std::exit(1);
        }
    }
    LbPlannerTest() {
        check(s.client_lb_signals_enabled(), "explicit client-lb 1");
        b.srv_ = &s;
        b.self_ = &s.thread(0);
        b.lb_controller_armed_ = true;
        for (auto* io : {&a, &b}) {
            const auto id = io->self_->id();
            io->fused_executor_ = &f.loops[id];
            io->self_->bind_io_context(io);
            io->self_->bind_client_capacity_hook([](void* p, uint32_t n) {
                return static_cast<IoLoop*>(p)->prepare_client_transfer_capacity(n);
            });
            Client* client = id ? &c : &caller;
            client->set_id(id ? 31 : 43);
            client->set_ifid_thread(id);
            client->set_wb_slot(io->self_->assign_wb_slot(client));
            command_client_connected(client, "unit", "unit", false, 1);
            io->climon_track_client(client);
            io->self_->add_client(client);
            s.client_accepted();
        }
        check(b.prepare_client_transfer_capacity(1), "reserve destination");
    }
    void arm() {
        s.lb_client_move_ = {c.id(), 1, 0, 1};
        s.lb_coordinator_ = 1;
        s.lb_epoch_.fetch_add(1);
        s.lb_deadline_ns_.store(now_ns() + LbAutotune::kMoveTimeoutNs);
        s.lb_stage_.store(LbStage::ClientDrain);
        s.lb_ack(0);
        a.lb_pass_begin();
    }
    bool move() { return a.request_client_transfer(&c, 0, error); }
    void install(Client& incoming) {
        // Model a ring whose next SQE is unavailable. The connection is already
        // present and can be parsed before its next receive is posted.
        incoming.set_recv_armed(true);
        check(b.drain_client_transfers<false>(true) == 1, "install once");
        incoming.set_recv_armed(false);
    }
    void install() { install(c); }
    void census(std::string_view what) {
        const bool posted = what == "posted";
        if (posted) {
            check(move() && !b.self_->client_transfers_quiesced(), "moving through inbox");
            what = "kill";
        }
        // B counts first. A is still the owner but has not run its half of
        // this fan-out yet. Moving A -> B now would escape both walks.
        if (what == "acl") {
            c.set_acl_user_idx(17);
            b.acl_broadcast_user_change(17, nullptr, true);
        } else {
            PubSubEvent filter;
            filter.caller_id = caller.id();
            filter.client_filter_mask = ClientFilterId;
            filter.client_id = c.id();
            check(caller.rob().acquire() != nullptr, "caller ROB");
            b.climon_begin_client_scatter(&caller, filter, what == "list" ?
                IoLoop::ClimonPendingKind::ClientList : IoLoop::ClimonPendingKind::ClientKill);
        }
        const bool moved = posted || move();
        if (moved) install();
        a.pubsub_drain_events();
        b.pubsub_drain_events();
        std::printf("mid-scan moved=%d closed=%d ", moved, c.closing() || c.dead());
        if (what == "acl") {
            check(c.closing() || c.dead(), "ACL deletion missed moving client");
            return;
        }
        const auto response = retire(caller);
        if (what == "list") {
            const auto at = response.find("id=31 ");
            check(at != response.npos && response.find("id=31 ", at+1) == response.npos,
                  "CLIENT LIST must see one live connection");
            check(!moved && move(), "scan releases on the last response");
        } else {
            check(response == ":1\r\n" && (c.closing() || c.dead()),
                  "CLIENT KILL must close and count the moving connection");
        }
    }
    static std::string retire(Client& client) {
        std::string wire;
        check(client.rob().drain([&](Op& op) {
            if (op.direct_len) wire.append(op.direct, op.direct_len);
            op_materialise_code(op);
            wire.append(op.reply.data(), op.reply.size());
        }) == 1, "one completed response");
        client.barrier_release_quiesced();
        client.set_serve_pending(false);
        return wire;
    }
    void append(std::string_view bytes) {
        check(c.rlen() + bytes.size() <= c.rcap(), "receive room");
        std::memcpy(c.rbuf() + c.rlen(), bytes.data(), bytes.size());
        c.commit_read(bytes.size());
    }
    void parse(IoLoop& io) {
        io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    }
    void postmulti() {
        append("MULTI\r\n");
        parse(a);
        check(retire(c) == "+OK\r\n" && multi_session_active(c), "MULTI entered");
        check(!a.client_transfer_ready(&c, 0, error), "MULTI refused");
        arm();
        a.lb_control_pass();
        check(s.lb_stage() == LbStage::Idle && s.lb_client_refused() == 1 &&
              c.ifid_thread() == 1 && multi_session_active(c), "pinned MULTI refused by controller");
        append("DISCARD\r\n");
        parse(a);
        check(retire(c) == "+OK\r\n" && !multi_session_active(c) && c.multi_session(),
              "idle but allocated session");
        check(move(), "idle post-MULTI session stranded");
        install();
        check(!multi_session_active(c) && c.ifid_thread() == 0, "idle after install");
    }
    void prefix(bool rollback) {
        // Use production group selection and WB against a nonblocking
        // socket pair. An empty ROB alone is not evidence of a reply.
        int pair[2];
        check(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair), "wire");
        c.replace_fd(pair[0]);
        std::atomic<uint8_t> armed{};
        uint32_t clock = 0;
        for (auto* io : {&a,&b}) {
            io->wb_.bind(&io->ring_, this, [](void*, int32_t, const char*) { std::abort(); },
                         this, [](void*, Client&, Op&) {}, &armed, this,
                         [](void*, Client&) { return false; }, &clock, &io->self_->sig());
            io->wb_.bind_plain_hold([](void*, Client&) {});
        }
        auto wire = [&](IoLoop& io, std::string_view want) {
            wb_rule::Reason why{};
            check(!wb_rule::defer(c, &why), "prefix released");
            wblat::SendScope cut(c, true);
            io.wb_.serve<true>(c);
            std::string received(want.size()+1, '?');
            check(!io.wb_.take_send_failure() &&
                  recv(pair[1],received.data(),received.size(),MSG_DONTWAIT) == ssize_t(want.size()) &&
                  received.compare(0,want.size(),want) == 0, "exact prefix on peer");
            c.set_serve_pending(false);
            io.pending_serve_.clear();
        };
        pass_requests_local = &first;
        c.set_last_interaction_s(23);
        append("PING a\r\nPING b\r\n");
        // Interrupt a real arrival group just after the first publication.
        {
            wblat::GroupScope group(c, true);
            PassVisit visit(c, kRobWindow);
            Op* op = c.rob().acquire();
            check(op != nullptr, "first slot");
            wblat::prepare(*op);
            reply_bulk(op->sink(), Slice("a"));
            op->state.store(OpState::Done);
            c.rob().publish();
            c.advance_parse(8);
        }
        check(first.paused.at(&c).bytes == 8, "frozen suffix");
        arm();
        if (rollback) s.lb_ack_[0].store(0);
        a.lb_control_pass();
        check(s.lb_stage() == LbStage::ClientDrain, "seal must drain admitted a");
        wire(a, "$1\r\na\r\n");
        append("PING c\r\n");
        c.set_last_interaction_s(47);
        if (rollback) {
            s.lb_deadline_ns_.store(1);
            s.lb_stage_timed_out();
            a.lb_pass_begin();
            check(s.lb_stage() == LbStage::Idle && c.ifid_thread() == 1, "lifted");
        } else {
            a.lb_control_pass();
            check(c.ifid_thread() == 0 && first.paused.empty(), "suffix moved");
            pass_requests_local = &second;
            install();
        }
        check(pass_requests_local->paused.contains(&c), "next owner has interrupted gate");
        auto& gate = pass_requests_local->paused.at(&c);
        check(gate.bytes == 8 && gate.end == kRobWindow && gate.dispatch == 1 &&
              gate.arrival_s == 23 && c.last_interaction_s() == 47, "arrival age, bytes and slots");
        auto& home = rollback ? a : b;
        parse(home);
        wire(home, "$1\r\nb\r\n");
        check(pass_requests_local->paused.empty() && c.has_input(), "exact b before later arrival");
        parse(home);
        wire(home, "$1\r\nc\r\n");
        close(pair[0]);
        close(pair[1]);
        pass_requests_local = nullptr;
    }
    void timeout() {
        // Real async cancel with no matching receive must fail. Keep the
        // receive pin explicitly until the withheld original completion.
        check(a.ring_.init(kRobWindow), "io_uring initialization");
        int fd[2];
        check(!socketpair(AF_UNIX, SOCK_STREAM, 0, fd), "socket pair");
        c.replace_fd(fd[0]);
        auto* sqe = a.ring_.sqe();
        check(sqe && write(fd[1],"PING\r\n",6) == 6, "receive bytes");
        io_uring_prep_recv(sqe, c.fd(), c.rbuf(), c.rcap(), 0);
        sqe->user_data = ur_tag(UrKind::Recv, &c);
        c.set_recv_armed(true);
        check(a.ring_.submit_and_wait(1) >= 0, "receive submission");
        int held = 0;
        a.ring_.for_each_cqe([&](io_uring_cqe* q) {
            check(q->user_data == ur_tag(UrKind::Recv, &c), "old-ring CQE");
            held = q->res;
        });
        check(held == 6, "original completion withheld");
        arm();
        a.lb_control_pass();
        check(s.lb_stage() == LbStage::ClientMoving && !a.client_transfers_idle(), "cancel pending");
        check(a.ring_.submit_and_wait(1) >= 0, "cancel submission");
        bool failed = false;
        uint64_t first_cancel = 0;
        a.ring_.for_each_cqe([&](io_uring_cqe* q) {
            first_cancel = q->user_data;
            failed |= ur_kind(q->user_data) == UrKind::MigrateCancel && q->res == -ENOENT;
            a.on_cqe<false,false,true>(q);
        });
        check(failed, "actual failed cancel");
        s.lb_deadline_ns_.store(1);
        s.lb_stage_timed_out();
        a.service_client_migrations<false>();
        check(c.recv_armed() && !c.safe_to_release() && c.ifid_thread() == 1, "pin retained");
        check(s.lb_stage() == LbStage::Idle && !s.lb_deadline_ns() &&
              !s.placement_transition_active(), "expired ClientMoving still blocks BGSAVE");
        auto* move = a.find_client_migration(&c);
        check(move && move->rolling_back && move->cancel_token &&
              move->cancel_token != first_cancel, "checked cancel retry");
        a.migration_cancel_result(first_cancel,-ENOENT);
        check(move->cancel_token && a.idle_deadline_ns(now_ns()) <= move->retry_ns,
              "stale ACK inert and private deadline armed");
        move->retry_ns = 1;
        a.service_client_migrations<false>();
        check(move->shutdown_sent && c.recv_armed() && !c.safe_to_release(), "shutdown retains pin");
        a.on_recv<false,false,true>(&c, held);
        check(c.rlen() == 6 && !std::memcmp(c.rbuf(),"PING\r\n",6), "late bytes retained");
        check(a.client_transfers_idle() && !s.lb_client_moves() && s.lb_client_refused() == 1,
              "late completion cannot commit");
        close(fd[1]);
    }
    void late() {
        // Leave one free slot to exclude the full-ROB cut. Establish that B3 actually holds the ordinary
        // trailing hole before sealing, then require its ready prefix.
        {
            wblat::GroupScope group(c, true);
            for (unsigned i=0; i<kRobWindow-1; ++i) {
                Op* op=c.rob().acquire();
                check(op != nullptr, "full group acquisition");
                wblat::prepare(*op);
                op->wb_class=wblat::Read;
                op->wb_owners_lo=1;
                reply_bulk(op->sink(), Slice("a"));
                c.rob().publish();
                op->state.store(i+2==kRobWindow ? OpState::Issued : OpState::Done);
            }
        }
        check(!c.rob().full() && wb_rule::defer(c), "ordinary hole really held");
        arm();
        check(a.lb_parse_paused([&]{ return c.id(); }) &&
              !a.lb_parse_paused([&]{ return c.id()+1; }), "only selected gate closed");
        a.lb_control_pass();
        check(s.lb_stage()==LbStage::ClientDrain && !wb_rule::defer(c) &&
              wblat::send_end==kRobWindow-2, "seal releases admitted prefix");
        {
            wblat::SendScope cut(c,true);
            check(c.rob().drain([](Op&) {})==kRobWindow-2, "exact prefix retired");
        }
        a.lb_control_pass();
        check(c.ifid_thread()==1 && s.lb_stage()==LbStage::ClientDrain, "tail stays local");
        c.rob().at(kRobWindow-2).state.store(OpState::Done);
        check(c.rob().drain([](Op&) {})==1, "final old completion");
        a.lb_control_pass();
        install();
        check(s.lb_client_moves()==1 && c.ifid_thread()==0, "post after late tail");
    }
    void simultaneous() {
        // A pin on the first record must not block, commit or retire a
        // different record. Only the first record has a cancel token.
        Client d(-1);
        d.set_id(c.id()+1);
        d.set_ifid_thread(1);
        d.set_wb_slot(a.self_->assign_wb_slot(&d));
        command_client_connected(&d, "unit", "unit", false, 1);
        a.climon_track_client(&d);
        a.self_->add_client(&d);
        s.client_accepted();
        check(a.ring_.init(kRobWindow) && b.prepare_client_transfer_capacity(2), "two slots");
        c.set_recv_armed(true);
        arm();
        a.lb_control_pass();
        auto* held=a.find_client_migration(&c);
        check(held && held->cancel_token && !move(), "duplicate refused");
        check(a.request_client_transfer(&d,0,error), "independent second request");
        install(d);
        check(c.ifid_thread()==1 && d.ifid_thread()==0 && a.find_client_migration(&c) &&
              !a.find_client_migration(&d) && s.lb_stage()==LbStage::ClientMoving,
              "unrelated ACK does not end the first move");
        a.on_recv<false,false,true>(&c,-ECANCELED);
        install();
        check(a.client_transfers_idle() && s.lb_client_moves()==1 && c.ifid_thread()==0,
              "independent terminal CQE");
    }
    void unvisited() {
        pass_requests_local = &first;
        append("PING a\r\n");
        c.set_last_interaction_s(17);
        arm();
        s.lb_ack_[0].store(0);
        a.lb_control_pass();
        check(first.paused.contains(&c), "freeze input even before first visit");
        append("PING b\r\n");
        c.set_last_interaction_s(22);
        s.lb_ack(0);
        a.lb_control_pass();
        pass_requests_local = &second;
        install();
        const auto& gate=second.paused.at(&c);
        check(gate.bytes==8 && gate.arrival_s==17, "new bytes outside cut");
        parse(b);
        check(retire(c)=="$1\r\na\r\n" && c.has_input(), "old input first");
        parse(b);
        check(retire(c)=="$1\r\nb\r\n" && !c.has_input(), "racing receive next");
        pass_requests_local = nullptr;
    }
    void peer_reset() {
        int fd[2];
        check(a.ring_.init(kRobWindow) && !socketpair(AF_UNIX, SOCK_STREAM, 0, fd), "reset ring");
        c.replace_fd(fd[0]);
        check(write(fd[0],"x",1) == 1, "peer owes a read");
        auto* sqe = a.ring_.sqe();
        check(sqe, "reset receive");
        io_uring_prep_recv(sqe, c.fd(), c.rbuf(), c.rcap(), 0);
        sqe->user_data = ur_tag(UrKind::Recv, &c);
        c.set_recv_armed(true);
        check(a.ring_.submit() >= 0, "arm receive");
        close(fd[1]); // abandoning the unread byte resets this socket
        check(a.ring_.submit_and_wait(1) >= 0, "reset reached the old ring");
        arm();
        a.lb_control_pass();
        check(!a.client_transfers_idle() && !c.safe_to_release(), "reset CQE pending at cut");
        bool reset=false;
        a.ring_.for_each_cqe([&](io_uring_cqe* q) {
            if (q->user_data == ur_tag(UrKind::Recv,&c) && q->res == -ECONNRESET) reset=true;
            a.on_cqe<false,false,true>(q);
        });
        check(reset && a.client_transfers_idle() && s.lb_stage()==LbStage::Idle &&
              !s.lb_client_moves() && (c.closing() || c.dead()), "reset terminates on source");
    }
    void close_race() {
        check(a.ring_.init(kRobWindow), "close ring");
        c.set_recv_armed(true);
        arm();
        a.lb_control_pass();
        check(!a.client_transfers_idle(), "old ring owns receive");
        a.close_client(&c);
        check(!c.safe_to_release() && c.closing(), "close retains pin");
        a.on_recv<false,false,true>(&c, -ECANCELED);
        check(a.client_transfers_idle() && s.lb_stage() == LbStage::Idle &&
              !s.lb_client_moves() && !c.recv_armed() && c.ifid_thread() == 1, "close wins");
    }
    void guards() {
        auto refuse = [&](const char* why) { check(!a.client_transfer_ready(&c, 0, error), why); };
        c.set_serve_pending(true); refuse("listed"); c.set_serve_pending(false);
        c.watch_ref(); refuse("WATCH ref"); c.watch_unref();
        pass_requests_local = &first;
        first.held[&c] = 1;
        refuse("reserved input bytes");
        first.held.clear();
        pass_requests_local = nullptr;
        c.set_tls_slot(0); refuse("TLS"); c.set_tls_slot(Client::kNoTlsSlot);
        c.retire_queued().store(true); refuse("pinned completion"); c.retire_queued().store(false);
        c.rob().plain_hold().a_slot = 0;
        refuse("registered plain read");
        c.rob().plain_hold() = {};
        c.set_atomic_backpressure(true); refuse("pending admission"); c.set_atomic_backpressure(false);
        c.set_send_inflight(true); refuse("send"); c.set_send_inflight(false);
        c.set_capacity_wait(true); refuse("registered capacity wait"); c.set_capacity_wait(false);
        c.set_blocked(true); refuse("blocked"); c.set_blocked(false);
        a.script_busy_ends_.emplace_back(&c, false); refuse("script busy"); a.script_busy_ends_.clear();
        check(a.client_transfer_ready(&c, 0, error), "eligible once clear");
    }
    // So many commands of a connection, read and answered: its window is empty again.
    static void command(Client& client, unsigned n) {
        for (unsigned i = 0; i < n; ++i) {
            Op* op = client.rob().acquire();
            check(op != nullptr, "a slot");
            wblat::prepare(*op);
            client.rob().publish();
            op->state.store(OpState::Done);
        }
        check(client.rob().drain([](Op&) {}) == n, "answered");
    }
    enum class Taker { Idle, Busy, Alike };
    void paid(Taker taker, bool bundle) {
        Client d(-1);
        if (bundle) {
            d.set_id(c.id()+1);
            d.set_ifid_thread(1);
            d.set_wb_slot(a.self_->assign_wb_slot(&d));
            command_client_connected(&d, "unit", "unit", false, 1);
            a.climon_track_client(&d);
            a.self_->add_client(&d);
            s.client_accepted();
        }
        // Only counts and the account speak: worker 1 has owner work in one shard for half of its time (a shard that is
        // all a worker has does not leave) and reads its connections for the other half. Worker 0 has nothing to do, or an
        // eighth of that in passes of its own (then it begins the move at the end of one), or the same (then nothing
        // may move).
        auto* giver = s.fused_drain_budget(1).load_account();
        auto* idle = s.fused_drain_budget(0).load_account();
        const auto tick = shard_seal::Board::kTickNs;
        for (unsigned id : {0u, 1u}) {
            pass_request_states[id] = std::make_unique<PassRequests>();
            for (int32_t x = 0; x < int32_t(s.nshards()); ++x)
                if (s.worker_of_shard(x) == id) hot[id] = x;
        }
        uint64_t t = now_ns();
        const Stands stands(t);
        giver->start(t, giver->route());
        idle->start(t, idle->route());
        // Without work a worker sleeps. One that is awake and ends no pass would be inside a long one, and is waited for.
        if (taker == Taker::Idle) s.thread(0).arm_blocked();
        auto busy = [&](unsigned id, std::initializer_list<Client*> clients, unsigned part = 1) {
            auto* account = s.fused_drain_budget(id).load_account();
            account->owner(tick/2/part);
            account->slice(hot[id], tick/2/part);
            for (unsigned i = 0; i < rounds::width/part; ++i) account->direct_start(false);
            s.shard(hot[id]).stats().ops += rounds::width/part;
            for (Client* client : clients) {
                command(*client, 16/part);
                PassRequests::bump(pass_request_states[id]->requests, 16/part);
            }
            // Its pass ends when its work does; the rest of the time it has nothing to do.
            account->pass(t - tick + tick/part, pull::Pass::Demand, account->route());
            if (part > 1) account->pass(t, pull::Pass::Empty, account->route());
        };
        const bool full = taker == Taker::Alike;
        if (!full) idle->pass(t, pull::Pass::Empty, idle->route());
        for (unsigned i = 0; i < 64 * 1024 && s.lb_stage() == LbStage::Idle; ++i) {
            t += tick;
            if (bundle) busy(1, {&c, &d}); else busy(1, {&c});
            if (full) busy(0, {&caller});
            else if (taker == Taker::Busy) busy(0, {&caller}, 8);
            else s.pull_idle(0, idle->data());
            if (i == 48 || (full && i == 4096)) {
                // The listener places new connections by the same accounts (accept_place.h). What a move rests on is not enough
                // for it, because it has not lasted (tests/connect_place.py has a load that does), and two alike are alike.
                Server::PullHost host{s, 0};
                std::array<double, shard_seal::Word::kWorkers> more{};
                s.shard_pulls()->burdens(host, 1, t, more);
                check(more[0] == 0 && more[1] == 0, "the listener has no reason yet to prefer a worker");
            }
            if (full && i == 4096) break;
        }
        if (full) {
            check(s.lb_stage() == LbStage::Idle && !s.lb_client_moves(), "two workers alike: nothing moves");
            return;
        }
        s.thread(0).clear_blocked();
        check(s.lb_stage() == LbStage::ClientDrain, "the giver decided and the taker began it");
        a.lb_control_pass();
        check(c.ifid_thread() == 0 && !s.lb_client_moves() &&
              s.lb_stage() == LbStage::ClientMoving, "post is not adoption");
        install();
        if (bundle) {
            check(s.lb_stage() == LbStage::ClientDrain && s.lb_client_moves() == 1 &&
                  d.ifid_thread() == 1 && s.lb_client_move().id == d.id(), "second claim after first ACK");
            a.lb_pass_begin();
            a.lb_control_pass();
            check(d.ifid_thread() == 0, "second post");
            install(d);
        }
        const auto& ledger = s.shard_pulls()->counts(0);
        check(s.lb_client_moves() == 1 + unsigned(bundle) && s.lb_stage() == LbStage::Idle &&
              ledger.moves == 1 && ledger.cost_ns != 0, "charged once");
        std::printf("members=%u cost_ns=%lu ", 1+unsigned(bundle), ledger.cost_ns.load());
    }
};
}
int main(int argc, char** argv) {
    if (argc != 2 || !tomo::command_registry_init(false)) return 2;
    std::string_view what(argv[1]);
    std::printf("%s ", argv[1]);
    std::fflush(stdout);
    using T = tomo::LbPlannerTest;
    auto& t = *new T;
    if (what == "list" || what == "kill" || what == "acl") t.census(what);
    else if (what == "posted") t.census(what);
    else if (what == "late") t.late();
    else if (what == "simultaneous") t.simultaneous();
    else if (what == "unvisited") t.unvisited();
    else if (what == "reset") t.peer_reset();
    else if (what == "close") t.close_race();
    else if (what == "postmulti") t.postmulti();
    else if (what == "prefix" || what == "rollback") t.prefix(what == "rollback");
    else if (what == "timeout") t.timeout();
    else if (what == "guards") t.guards();
    else if (what == "paid" || what == "bundle") t.paid(T::Taker::Idle, what == "bundle");
    else if (what == "busy") t.paid(T::Taker::Busy, false);
    else if (what == "full") t.paid(T::Taker::Alike, false);
    else return 2;
    std::puts("PASS");
}
