// Use the existing in-memory TLS peer and eight-owner, sixteen-shard fixture.
// No listener, worker loop, kernel submission or timer sleeps.
#include "v13_b6_fixture.inc"
#include "captured_stderr.h"

namespace tomo {
struct LbPlannerTest {
    using T = CoreConcurrencyTest;
    T::Fixture<true> f{true, 8, 16, kSingleDatabase ? 1u : 16u};
    IoLoop& io = f.io;
    WbEngine& wb = io.wb_;
    Client c{-1};
    int releases = 0;
    std::string loan = "value";
    static void check(bool ok, const char* why) { T::require(ok, why); }
    LbPlannerTest() {
        f.client(c);
        c.set_recv_armed(true);  // retain the stack client through policy closes
        io.cached_now_s_ = 100;
        io.cached_now_ms_ = 100000;
        wb.bind(&io.ring_, this, [](void* raw, int32_t shard, const char* p) {
            auto& t = *static_cast<LbPlannerTest*>(raw);
            check(shard == 3 && p == t.loan.data(), "release the original loan");
            ++t.releases;
        }, this, [](void*, Client&, Op&) {}, f.server.client_obuf_armed_ptr(), this,
        [](void* raw, Client& c) {
            return static_cast<LbPlannerTest*>(raw)->io.client_obuf_check(&c, true);
        }, &io.cached_now_s_, &io.self_->sig());
        wb.bind_plain_hold([](void*, Client&) {});
    }
    ~LbPlannerTest() {
        c.set_send_inflight(false);
        wb.teardown(c);
    }
    void limits(uint64_t hard, uint64_t soft = 0, unsigned seconds = 0) {
        ClientOutputBufferLimits l;
        l.normal = l.pubsub = {hard, soft, seconds};
        f.server.set_client_output_buffer_limits(l);
    }
    // Limits exclude the first reply chunk. It still counts in omem and must be sent exactly once.
    static constexpr auto chunk = output_limit::kUncounted;
    void fill_chunk() {
        const std::string bytes(chunk, 'x');
        c.append_fill(bytes.data(), bytes.size());
        check(c.pending_output_bytes() == chunk && !c.output_failed(), "first reply chunk fits");
    }
    Op& issue() {
        auto* op = c.rob().acquire<true>();
        check(op, "ROB acquired");
        c.rob().publish();
        return *op;
    }
    void omem(size_t expected) {
        const auto line = command_client_info_line(c, io.cached_now_ms_);
        if (line.find(" omem=" + std::to_string(expected) + " ") == std::string::npos)
            std::fprintf(stderr, "expected omem=%zu, observed %s", expected, line.c_str());
        check(line.find(" omem=" + std::to_string(expected) + " ") != std::string::npos,
              "CLIENT INFO pending logical bytes");
    }
    bool prepare() {
        bool submit = false;
        wb.prepare<false, true>(c, submit);
        return submit;
    }
    void send(unsigned n, bool segmented) {
        c.set_segmented_send(segmented);
        c.set_send_requested(c.buffered_output_bytes());
        c.set_send_inflight(true);
        check(wb.on_send_complete<false>(c, n), "partial CQE");
    }
    void age() {
        Client idle(-1);
        idle.set_id(2);
        idle.set_ifid_thread(f.io_id);
        idle.set_recv_armed(true);
        idle.set_wb_slot(io.self_->assign_wb_slot(&idle));
        io.self_->add_client(&idle);
        io.self_->add_client(&c);
        f.server.set_timeout(2);
        limits(0, 8, 2);
        idle.set_last_interaction_s(100);
        c.set_subscriber_mode(true);
        fill_chunk();
        c.append_fill("12345678", 8);
        for (unsigned t = 100; t <= 103; ++t) {
            io.cached_now_ms_ = t * 1000;
            io.cached_now_s_ = t;
            if (t > 100) {
                check(f.server.databases().swap(0, kSingleDatabase ? 0 : 1), "SWAPDB commit");
                io.client_migrations_.push_back({&idle, f.destination});
                io.cancel_client_transfer<false>(&idle);
                check(io.client_transfers_idle(), "cancelled owner transfer");
            }
            io.climon_armed_cached_ = Server::kClimonPause;
            io.climon_pause_deadline_ms_ = io.cached_now_ms_ + 1000;
            io.client_cron_started_ = true;
            io.client_cron_pass(1);
            if (t < 103)
                check(c.obuf_soft_since_s() == 100 && idle.last_interaction_s() == 100 &&
                      !c.closing() && !idle.closing(), "both clocks keep original age");
        }
        check(c.closing() && idle.closing() && io.client_transfer_failures() == 3 &&
              f.server.client_output_buffer_limit_disconnections() == 1, "original deadlines");
    }
    void recovery(bool zero) {
        limits(0, 8, 2);
        if (zero) io.cached_now_s_ = 0;
        fill_chunk();
        c.append_fill("123456789", 9);
        check(!io.client_obuf_check(&c, false), "start soft interval");
        if (!zero) {
            c.swap_buffers();
            send(2, false);  // recovers and crosses again before any intervening cron
            c.append_fill("x", 1);
        }
        io.cached_now_s_ += 3;
        const bool closed = io.client_obuf_check(&c, false);
        check(zero ? closed : (!closed && c.obuf_soft_since_s() == io.cached_now_s_),
              zero ? "monotonic second zero is a valid start" : "short recovery resets soft clock");
    }
    void live() {
        limits(0, 7, 1);
        fill_chunk();
        c.append_fill("1234567", 7);
        check(!io.client_obuf_check(&c, false), "start finite");
        limits(0);
        io.cached_now_s_ += 2;
        check(!io.client_obuf_check(&c, false) && !c.obuf_soft_since_s(), "disarm");
        limits(0, 7, 1);
        check(!io.client_obuf_check(&c, false) && c.obuf_soft_since_s() == io.cached_now_s_,
              "rearm with current balance");
        limits(7);
        check(io.client_obuf_check(&c, true) && !io.client_obuf_check(&c, false) &&
              f.server.client_output_buffer_limit_disconnections() == 1, "one live close");
    }
    void held(bool trace) {
        limits(trace ? 0 : 21, 21, 3);
        fill_chunk();
        Op& first = issue();
        Op& ready = issue();
        reply_bulk_header(ready.sink(), loan.size());
        ready.zc_ptr = loan.data();
        ready.zc_len = loan.size();
        ready.zc_shard = 3;
        ready.state.store(OpState::Done, std::memory_order_release);
        Op& skip = issue();
        skip.mark_reply_skip();
        skip.sink().append("skip");
        skip.state.store(OpState::Done, std::memory_order_release);
        Op& coded = issue();
        reply_int(coded.sink(), -12);
        coded.state.store(OpState::Done, std::memory_order_release);
        check(wb.defer_oob(c, "+X\r\n", 4), "park push behind hole");
        if (!trace) {
            check(io.client_obuf_check(&c, true) && c.closing() && !releases,
                  "held loan + code + push hit hard before prefix becomes ready");
            return;
        }
        omem(chunk + 21);
        check(!io.client_obuf_check(&c, false) && c.obuf_soft_since_s() == 100,
              "held replies open soft window");
        first.sink().append("+OK\r\n");
        first.state.store(OpState::Done, std::memory_order_release);
        bool submit = false;
        wb.prepare_suppressing(c, submit, false);
        check(submit && c.rob().quiesced() && !wb.deferred_output_bytes(c), "whole prefix staged");
        omem(chunk + 26);
        bool borrowed;
        uint32_t bytes;
        c.build_segment_iov(borrowed, bytes);
        check(borrowed && bytes == chunk + 26, "one framed loan in flight");
        send(chunk + 13, true);
        omem(13);
        check(!releases, "short send pins loan");
        send(1, true);
        check(releases == 1, "last payload byte returns loan");
        send(12, true);
        omem(0);
        wb.teardown(c);
        check(releases == 1, "teardown never releases twice");
    }
    void pushes(bool pending) {
        c.set_subscriber_mode(true);
        issue();
        limits(0);
        io.notify_backlog_add(99);
        omem(0); // D-W1 root is shared, not an individual subscriber's output
        if (pending) {
            io.pubsub_pending_[c.id()].op_id = c.rob().flush_id();
            io.pubsub_emit(&c, "*0\r\n", 4, true);
            check(io.pubsub_pending_.at(c.id()).deferred.bytes == ">0\r\n", "control holds push");
            omem(4);
        } else {
            fill_chunk();
            io.tracking_emit_invalidation(&c, true, Slice("k"), false, false);
            auto bytes = wb.deferred_output_bytes(c);
            check(bytes > 0, "RESP2 redirect on subscriber queued");
            omem(chunk + bytes);
            limits(bytes);
            check(io.client_obuf_check(&c, true), "redirect charged to recipient");
        }
        io.notify_backlog_release(99);
    }
    void tls() {
        TlsConn engine;
        std::unique_ptr<SSL, decltype(&SSL_free)> peer(NetcmdRegression::connect_tls(engine), SSL_free);
        std::string error;
        check(engine.install_memory_bio(error), "memory BIO");
        engine.state_ = TlsConn::State::MemoryUserspace;
        unsigned head = 0;
        std::array<io_uring_sqe, 2> entries{};
        auto& sq = io.ring_.raw()->sq;
        sq.khead = &head;
        sq.ring_entries = entries.size();
        sq.ring_mask = entries.size() - 1;
        sq.sqes = entries.data();
        c.set_tls_slot(0);
        c.append_fill("plaintext", 9);
        check(wb.pump_tls(c, engine) && c.send_inflight() && c.write_drained() &&
              engine.output_pending() && entries[0].len > 9, "flight encrypted");
        omem(9);
        check(wb.on_tls_send_complete<false>(c, engine, 1), "partial ciphertext");
        omem(9);
        check(wb.on_tls_send_complete<false>(c, engine, entries[0].len - 1), "last ciphertext");
        omem(0);
        sq = {};
        c.set_tls_slot(Client::kNoTlsSlot);
    }
    void idle(bool alternating) {
        IdleBuffers idle;
        if (alternating) {
            std::string huge(kWbufInline * kRobWindow, 'x');
            for (unsigned i = 0; i < kRobWindow; i++) {
                c.append_fill(huge.data(), (i & 1) ? 1 : huge.size());
                c.swap_buffers();
                c.commit_write(c.send_buf().size());
            }
            check(c.retained_reply_heap_bytes() >= huge.size(), "active working capacity");
        } else {
            for (unsigned i = 0; i < kRobWindow; ++i) c.append_static_segment("x", 1);
            c.consume_segments(kRobWindow, [](int, const char*) { std::abort(); });
            check(c.retained_reply_heap_bytes() > 0, "empty segment backing armed");
        }
        idle.visit(c, 100000, false, false);
        check(c.retained_reply_heap_bytes() == 0, "idle audit releases independent surplus");
    }
    void parse(const std::string& wire) {
        check(wire.size() <= c.rcap() - c.rlen(), "input fits");
        std::memcpy(c.rbuf() + c.rlen(), wire.data(), wire.size());
        c.commit_read(wire.size());
        io.parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
    }
    void blocked(bool push) {
        const size_t hard = kRobWindow * kWbufInline;
        limits(hard);
        fill_chunk();
        c.set_send_inflight(true);
        std::string value(kWbufInline, 'b');
        if (push) {
            c.set_subscriber_mode(true);
            issue();
            for (unsigned i = 0; i <= kRobWindow; ++i)
                io.pubsub_emit(&c, value.data(), value.size(), false);
            check(wb.deferred_output_bytes(c) < hard && c.serve_pending(),
                  "defer no crossing frame and schedule owner close");
        } else {
            for (unsigned i = 0; i < kRobWindow / 2; ++i) {
                Op& op = issue();
                op.sink().append(value);
                op.state.store(OpState::Done, std::memory_order_release);
            }
            check(prepare() && c.buffered_output_bytes() == chunk + hard / 2, "below-limit prefix");
            for (unsigned i = 0; i < kRobWindow; ++i) {
                Op& op = issue();
                op.sink().append(value);
                op.zc_ptr = loan.data();
                op.zc_len = loan.size();
                op.zc_shard = 3;
                op.state.store(OpState::Done, std::memory_order_release);
            }
        }
        check(!prepare() && c.closing() && c.buffered_output_bytes() < chunk + hard &&
              f.server.client_output_buffer_limit_disconnections() == 1,
              "limit fences new staging during stalled turnover");
        c.set_send_inflight(false);
        wb.teardown(c);
        check(releases == (push ? 0 : int(kRobWindow)), "every stalled loan released once");
    }
    void turnover() {
        limits(0);
        c.set_send_inflight(true);
        std::string expected, copy(kWbufInline, 'y');
        for (unsigned pass = 0; pass < 3; ++pass) {
            for (unsigned i = 0; i < kRobWindow; ++i) {
                Op& op = issue();
                op.sink().append(copy);
                expected += copy;
                if (i & 1) {
                    op.zc_ptr = loan.data();
                    op.zc_len = loan.size();
                    op.zc_shard = 3;
                    expected += loan + "\r\n";
                }
                op.state.store(OpState::Done, std::memory_order_release);
            }
            check(prepare() && c.rob().quiesced(), "retire a full stalled window");
            check(c.buffered_output_bytes() == expected.size(), "pending agrees with reference");
        }
        std::string input;
        for (unsigned i = 0; i < kRobWindow; ++i) input += "GET k\r\n";
        parse(input);
        check(c.rpos() != 0 && c.rpos() < input.size(), "pressure rotates without stopping input");
        c.set_send_inflight(false);
        size_t pos = 0;
        while (c.has_pending_segments()) {
            bool borrowed;
            uint32_t bytes;
            c.build_segment_iov(borrowed, bytes);
            check(bytes, "resumable vector");
            auto& v = c.send_msg()->msg_iov[0];
            check(!std::memcmp(v.iov_base, expected.data() + pos, v.iov_len), "ordered suffix");
            pos += v.iov_len;
            send(v.iov_len, true);
            check(c.buffered_output_bytes() == expected.size() - pos, "counter after CQE");
        }
        check(pos == expected.size() && releases == int(3 * kRobWindow / 2), "every pin returned");
        check(c.append_borrow_segment(loan.data(), loan.size(), 3), "final loan");
        wb.teardown(c);
        check(releases == int(3 * kRobWindow / 2) + 1, "teardown pin returned");
    }
    void draws(std::string_view test) {
        std::string key = f.key(f.sid());
        const bool set = test == "draws", z = test == "zset";
        const bool fit = test == "fit";
        const char* verb = set ? "SRANDMEMBER" : z ? "ZRANDMEMBER" : "HRANDFIELD";
        const auto k = T::slice(key);
        const std::string made = set ? T::command(f, c, {Slice("SADD"), k, Slice("x")}) :
            z ? T::command(f, c, {Slice("ZADD"), k, Slice("1"), Slice("x")}) :
                T::command(f, c, {Slice("HSET"), k, Slice("x"), Slice("y")});
        check(made == ":1\r\n", "one-element population");
        const std::string expected = "*2\r\n$1\r\nx\r\n$1\r\ny\r\n";
        const size_t hard = fit ? expected.size() + 1 : kInlineReply;
        limits(hard);
        fill_chunk();
        parse(std::string(verb) + " " + key + (fit ? " -1" : " -4096") +
              (set || z ? "" : " WITHVALUES") + "\r\n");
        check(c.rob().in_flight() == 1 && f.drain_owner(), "real owner executed");
        auto& op = c.rob().at(c.rob().flush_id());
        for (unsigned n = 0; n < 4096 && op.state.load(std::memory_order_acquire) != OpState::Done; ++n) {
            auto& owner = f.loops[f.source];
            owner.long_yield_begin_rotation();
            owner.long_yield_rotation();
        }
        check(op.state.load(std::memory_order_acquire) == OpState::Done, "owner published");
        std::printf("owner size=%zu cap=%zu direct=%u hard=%zu failed=%d\n",
                    op.reply.size(), op.reply.cap(), op.direct_len, hard, op.reply.failed());
        if (fit) {
            check(prepare() && std::string(c.fill_buf().data(), c.fill_buf().size()) ==
                      std::string(chunk, 'x') + expected,
                  "near-limit HRANDFIELD preserves wire bytes");
        } else {
            check(op.reply.failed() && op.reply.cap() <= hard &&
                  op.direct_len + op.reply.size() < hard, "stop owner before over-budget growth");
            check(!prepare() && c.closing() && f.server.client_output_buffer_limit_disconnections() == 1,
                  "refused construction closes once after drain");
        }
    }
    void pipeline(bool incomplete) {
        limits(kWbufInline * kRobWindow);
        const std::string get = "GET " + f.key(f.sid()) + "\r\n";
        std::string input;
        const size_t count = incomplete ? 1 : kRobWindow + 1;
        for (size_t i = 0; i < count; ++i) input += get;
        if (incomplete) input += "*1\r\n";
        // F1 captures free ROB space. Force a real B6 rotation with notification debt.
        f.server.set_notify_events(NOTIFY_SAVE);
        const auto hard = f.server.pubsub_hard_limit();
        io.notify_backlog_add(hard);
        check(io.notify_backlog_full(), "notification pressure armed");
        parse(input);
        check(c.rpos() == get.size() && c.rob().in_flight() == 1,
              "notification pressure rotates after the first GET");
        check(f.drain_owner() && prepare() && c.rob().quiesced(), "prefix collected");
        check(!wb.pump<true>(c) && !wb.take_send_failure() && c.has_pending_fill(),
              "no first syscall before buffered suffix gets a turn");
        if (incomplete) {
            parse("");
            check(c.rob().quiesced() && c.serve_pending() && !c.defer_output_send(),
                  "partial request cannot hold prefix");
        } else {
            for (unsigned n = 1; n < kRobWindow; ++n) {
                parse("");
                check(f.drain_owner() && prepare() && c.rob().quiesced() &&
                      c.rpos() == (n + 1) * get.size(), "one reply per pressured turn");
                check(c.defer_output_send() == (n+1 < kRobWindow),
                      "continuous input cannot extend the first window");
            }
            omem(kRobWindow * 5);
        }
        io.notify_backlog_release(hard);
    }
    void allocation() {
        const auto base = output_limit::outstanding();
        auto& op = issue();
        std::string frame(kWbufInline, 'p');
        check(wb.defer_oob(c, frame.data(), frame.size()), "allocate held frame");
        check(c.allocated_output_bytes() >= frame.size() &&
              c.allocated_output_bytes() == output_limit::outstanding() - base,
              "deferred capacity belongs to the recipient");
        op.sink().append("+OK\r\n");
        op.state.store(OpState::AofWait, std::memory_order_release);
        omem(frame.size() + 5);
        op.state.store(OpState::Done, std::memory_order_release);
        check(prepare() && c.allocated_output_bytes() == output_limit::outstanding() - base,
              "capacity moves once at deferred flush");
        omem(frame.size() + 5);
    }
    void write_first() {
        limits(0);
        c.set_send_inflight(true);
        std::string expected(kWbufInline * kRobWindow, 'w');
        c.append_buf_segment(expected.data(), expected.size());
        const std::string get = "GET " + f.key(f.sid()) + "\r\n";
        const size_t requests = c.rcap() / get.size();
        check(requests > kRobWindow, "multiple write-before-read windows");
        std::string wire;
        for (size_t i = 0; i < requests; ++i) wire += get;
        parse(wire);
        for (size_t done = 0; done < requests; ++done) {
            check(c.rpos() == (done + 1) * get.size() && c.rob().in_flight() == 1,
                  "one pressure admission each turn");
            check(f.drain_owner() && prepare() && c.rob().quiesced(), "oldest reply retires");
            expected += "$-1\r\n";
            check(c.pending_output_bytes() == expected.size(), "every reply preserved");
            if (done + 1 != requests) parse("");
        }
        c.set_send_inflight(false);
        size_t offset = 0;
        while (c.has_pending_segments()) {
            bool borrowed;
            uint32_t n;
            c.build_segment_iov(borrowed, n);
            check(!borrowed && n, "writable vector");
            for (size_t i = 0; i < c.send_msg()->msg_iovlen; ++i) {
                auto& v = c.send_msg()->msg_iov[i];
                check(!std::memcmp(expected.data() + offset, v.iov_base, v.iov_len), "wire order");
                offset += v.iov_len;
            }
            send(n, true);
        }
        check(offset == expected.size(), "reader drains every window");
    }
    void policy_hold() {
        limits(0, 5, 2);
        issue();
        auto& ready = issue();
        // All the bytes must be behind the hole. A staged prefix is already sendable.
        ready.sink().append(std::string(chunk, 'x'));
        reply_ok(ready.sink());
        ready.state.store(OpState::Done, std::memory_order_release);
        io.enqueue_serve(&c);
        wb_rule::Phase2::serve<false, false>(io);
        check(c.serve_pending() && !c.output_failed() && c.obuf_soft_since_s() == 100,
              "policy hold starts clock before cron");
        io.cached_now_s_ += 3;
        wb_rule::Phase2::serve<false, false>(io);
        check(c.closing() && f.server.client_output_buffer_limit_disconnections() == 1,
              "policy hold checks original deadline");
    }
    void late_segment() {
        limits(7);
        check(!io.client_obuf_check(&c, false), "arm newly staged segment");
        fill_chunk();
        c.append_buf_segment("abc", 3);
        const auto kept = c.allocated_output_bytes();
        check(!c.append_borrow_segment("defg", 4, 0) && c.output_failed() &&
              c.allocated_output_bytes() == kept && c.pending_output_bytes() == chunk + 3,
              "late scatter assembly refuses crossing loan");
    }
    void coded_transfer() {
        std::string value(kRbufInitial, 'v');
        Op& op = issue();
        reply_ok(op.sink());
        check(op.reply_code_, "coded prefix");
        op.sink().append(value);
        op.state.store(OpState::Done, std::memory_order_release);
        check(prepare(), "retired");
        bool borrowed;
        uint32_t total;
        c.build_segment_iov(borrowed, total);
        auto* msg = c.send_msg();
        check(!borrowed && total == value.size() + 5 && msg->msg_iovlen &&
              !std::memcmp(msg->msg_iov[0].iov_base, "+OK\r\n", 5),
              "coded prefix before transferred spill");
    }
    // A count of one connection was wrong. That connection closes, by the reply path or by the cron
    // (`cron`), whether it has an output limit or not; its neighbour and the worker go on.
    void wrong_count(bool cron) {
        tomokv_accounting::fatal = false;
        Client other(-1);
        other.set_id(2);
        other.set_ifid_thread(f.io_id);
        other.set_recv_armed(true);
        other.set_wb_slot(io.self_->assign_wb_slot(&other));
        io.self_->add_client(&other);
        io.self_->add_client(&c);
        c.append_fill("+OK\r\n", 5);
        const std::string first = captured_stderr([&] { c.output_account().give(3); });
        check(first == "Accounting error: unsent reply bytes of a client: 0 held, 3 given back. "
                       "This is a bug, please report it.\n", "the count is named");
        check(!c.closing(), "not in the middle of what it is doing");
        const std::string second = captured_stderr([&] {
            if (cron) return void(io.client_cron_pass(1));
            Op& op = issue();
            reply_ok(op.sink());
            op.state.store(OpState::Done, std::memory_order_release);
            wb.preflight_output(c);
            prepare();
        });
        check(second == "Client id=1 closed: accounting error on this connection.\n",
              "one line, and neither of the limits is blamed");
        check(c.closing() && !other.closing() && !io.client_obuf_check(&other, false), "that connection alone");
        check(!f.server.client_output_buffer_limit_disconnections() && !output_limit::storage.closes &&
              tomokv_accounting::errors == 1, "counted as what it is");
        check(captured_stderr([&] { io.client_cron_pass(1); }).empty(), "said once");
    }
    void transfer() {
        std::string value(kRbufInitial, 'v');
        Op& op = issue();
        reply_bulk(op.sink(), T::slice(value));
        const char* original = op.reply.data();
        const size_t bytes = op.reply.size();
        check(op.reply.cap() > Op::kShrinkKeep, "heap reply");
        op.state.store(OpState::Done, std::memory_order_release);
        check(prepare(), "retired");
        bool borrowed;
        uint32_t total;
        c.build_segment_iov(borrowed, total);
        check(!borrowed && total == bytes && c.send_msg()->msg_iov[0].iov_base == original,
              "owned payload transferred without a second copy");
        send(total, true);
        omem(0);
    }
};
} // namespace tomo

int main(int argc, char** argv) {
    using namespace tomo;
    CoreConcurrencyTest::require(argc == 2 && command_registry_init(false), "registry");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::string_view arg(argv[1]);
    auto t = std::make_unique<LbPlannerTest>();
    if (arg == "age") t->age();
    else if (arg == "recovery" || arg == "zero") t->recovery(arg == "zero");
    else if (arg == "live") t->live();
    else if (arg == "held" || arg == "trace") t->held(arg == "trace");
    else if (arg == "redirect" || arg == "pending") t->pushes(arg == "pending");
    else if (arg == "tls") t->tls();
    else if (arg == "idle" || arg == "alternating") t->idle(arg == "alternating");
    else if (arg == "blocked" || arg == "push-hard") t->blocked(arg == "push-hard");
    else if (arg == "turnover") t->turnover();
    else if (arg == "draws" || arg == "hash" || arg == "zset" || arg == "fit") t->draws(arg);
    else if (arg == "pipeline" || arg == "partial-input") t->pipeline(arg == "partial-input");
    else if (arg == "allocation") t->allocation();
    else if (arg == "write-first") t->write_first();
    else if (arg == "policy-hold") t->policy_hold();
    else if (arg == "late-segment") t->late_segment();
    else if (arg == "coded-transfer") t->coded_transfer();
    else if (arg == "transfer") t->transfer();
    else if (arg == "wrong-count" || arg == "wrong-count-cron") t->wrong_count(arg == "wrong-count-cron");
    else return 2;
    std::printf("PASS %s\n", argv[1]);
}
