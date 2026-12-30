// Exercise the real parser, pass, scatter retry, EOF and receive ring without a listener.
#include <utility>
namespace { bool refuse_growth; }
#define TOMO_TEST_ALLOC(site, ...) \
    (std::exchange(refuse_growth, false) ? nullptr : (__VA_ARGS__))
#include "src/core/io_loop.h"
#include <cassert>
#include <deque>
#include <random>

static unsigned receives;
extern "C" ssize_t __real_recv(int, void*, size_t, int);
extern "C" ssize_t __wrap_recv(int fd, void* buf, size_t size, int flags) {
    ++receives;
    return __real_recv(fd, buf, size, flags);
}

namespace tomo {
namespace {
const uint32_t page = ::getpagesize();
const std::string tail = "*2\r\n$4\r\nECHO\r\n$4\r\nlast\r\n";
std::string frame(std::initializer_list<std::string> args) {
    std::string wire = "*" + std::to_string(args.size()) + "\r\n";
    for (const auto& a : args)
        wire += "$" + std::to_string(a.size()) + "\r\n" + a + "\r\n";
    return wire;
}
int failures;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    std::fflush(stdout);  // a later assertion must not take the line with it
    failures += !ok;
}
bool append(Client& c, std::string_view bytes) {
    size_t space;
    auto* dst = c.read_space(bytes.size(), space, c.rob().quiesced());
    if (!dst || space < bytes.size()) return false;
    std::memcpy(dst, bytes.data(), bytes.size());
    c.commit_read(bytes.size());
    return true;
}
}

struct CoreConcurrencyTest {
    Server s;
    IoLoop io;
    std::deque<Client> clients;
    bool r7;
    static constexpr unsigned workers = 8;
    CoreConcurrencyTest(bool reordered) : r7(reordered) {
        cpu_set_t mask;
        assert(!sched_getaffinity(0, sizeof(mask), &mask));
        std::string domain, placement;
        unsigned n = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE && n < workers; ++cpu) {
            if (!CPU_ISSET(cpu, &mask)) continue;
            if (n++) { domain += '+'; placement += ','; }
            domain += std::to_string(cpu);
            placement += "ifid@" + std::to_string(cpu);
        }
        assert(n == workers && s.topo_.declare(domain.c_str()) &&
               s.placement_.build_fused(s.topo_, placement.c_str()));
        Config cfg;
        cfg.shards = 16;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.key_lb = cfg.client_lb = cfg.read_local = cfg.atomic = 0;
        cfg.net_io = NetIoEngine::Epoll;
        cfg.save.clear();
        g_ring_epoll_mode = true;
        assert(s.init(cfg));
        for (unsigned i = 0; i < workers; ++i)
            assert(s.thread(i).init_task_inbox_local_fused(task_lane_slots(workers, cfg.shards)));
        command_bind_server(&s);
        std::string error;
        assert(acl_initialize(s, cfg, error));
        assert(io.init(&s, &s.thread(0), nullptr, 0));
        if (kStrictBuild && !r7) multi_bind_retry_lane(s, 0);
    }
    ~CoreConcurrencyTest() {
        io.active_.v.clear();
        io.pending_serve_.clear();
        for (auto& c : clients) {
            io.capacity_wait_forget(&c);
            io.receive_eof_forget(&c);
            io.self_->release_wb_slot(c.wb_slot());
            io.scatter_pool_.plain_hold_discard(s, c.rob().plain_hold(), 0);
        }
        pass_requests_local = nullptr;
        acl_shutdown();
    }
    Client& add(int fd = -1) {
        auto& c = clients.emplace_back(fd);
        c.set_id(clients.size());
        c.set_wb_slot(io.self_->assign_wb_slot(&c));
        c.set_recv_armed(true);
        c.set_authenticated(true);
        return c;
    }
    void parse(Client& c) {
        PassRequestWindow pass;
        if (r7) io.r7_parse_entry<false, kGenthreadIfidBatchOps>(&c);
        else io.parse_entry<false, kGenthreadIfidBatchOps>(&c);
    }
    void walk(Client& c) {
        PassRequestWindow pass;
        io.mark_active(&c);
        if (r7) io.r7_visit_active_rotating<true, true, true>();
        else io.visit_active_rotating<true, true, true>();
    }

    // Freeze one participant and keep the distinguishable next command in
    // the same captured gate. The switch must move only that suffix.
    void retry(bool invalidate, bool eof) {
        auto& c = add();
        auto& dst = s.thread(s.worker_of_shard(0));
        const auto free = dst.task_free_slots(0);
        for (unsigned i = 0; i < free; ++i)
            assert(dst.post_task_quiet(0, Task{nullptr, i, 0, nullptr}, io.self_->sig()));
        auto key = [&](int32_t sid) {
            for (unsigned i = 0;; ++i) {
                std::string k = "key" + std::to_string(i);
                if (s.router().shard_of(FlatStore::hash_key(Slice(k.data(), k.size()))) == sid)
                    return k;
            }
        };
        const auto a = key(0), b = key(1);
        const auto first = frame({"MGET", a, b});
        assert(append(c, first + tail));
        const auto* old = c.rbuf();
        parse(c);
        // Strict lean MGET calls xshard_prepare directly. It rebuilds
        // from the pin on every retry and never caches an F1 route table.
        assert(!c.rob().dispatch_id() && c.capacity_wait() && c.has_frame());
        assert(c.has_parked_head() == (!kStrictBuild || r7));
        assert(c.frame_data() == old && c.frame_size() == first.size());
        std::printf("head=%zu pos=%u remaining=%u gate=%u\n", first.size(), c.rpos(),
                    c.rlen()-c.rpos(), io.capacity_waiters_.front().bytes);
        check(c.rpos() == first.size() && io.capacity_waiters_.front().bytes == tail.size(),
              "framing consumes the head and debits the wait gate once");
        size_t avail;
        assert(c.read_space(c.rcap(), avail, true));
        check(old != c.rbuf() && c.rpos() == 0 && c.rlen() == tail.size() &&
              std::string_view(c.rbuf(), c.rlen()) == tail, "only suffix moved");
        if (invalidate) c.next_watch_generation();
        if (eof) {
            io.receive_fin(&c, true);
            assert(io.receive_eof_pending(&c) && !io.receive_eof_pass(0, 0));
        }
        assert(dst.drain_tasks_unmasked([](const Task& t){ assert(!t.client); }) == free);
        {
            PassRequestWindow pass;
            io.capacity_wait_retry([&](Client* client) {
                if (r7) io.r7_parse_entry<false, kGenthreadIfidBatchOps>(client);
                else io.parse_entry<false, kGenthreadIfidBatchOps>(client);
            });
        }
        assert(!c.capacity_wait() && c.rob().dispatch_id());
        auto& op = c.rob().at(0);
        assert(op.arg(1) == Slice(a.data(), a.size()) && op.arg(2) == Slice(b.data(), b.size()));
        check(op.arg(1).p == old + first.find(a), "retry uses original pinned bytes");
        unsigned count = 0, done = 0;
        for (unsigned i = 0; i < workers; ++i) {
            auto& owner = s.thread(i);
            count += owner.drain_tasks_unmasked([&](const Task& t) {
                assert(t.client == &c && t.scatter == op.scatter_state());
                assert(xshard_execute(t, s.shard(t.shard), op, i) == ScatterTaskResult::Complete);
                auto finish = xshard_complete(s, owner, io.ring_, t, op);
                if (finish == ScatterFinish::Final) ++done;
                else assert(finish == ScatterFinish::Waiting);
            });
        }
        assert(count == 2);
        if (kStrictBuild && !r7) {
            assert(!done && multi_owner_pass_entry(io) == 1 && op.state.load() == OpState::Done);
        } else {
            assert(done == 1);
            op.state.store(OpState::Done);
        }
        unsigned last = 0;
        auto drain = [&](Op& finished) {
            if (&finished == &op)
                xshard_retire(s, *io.self_, io.ring_, c, finished, io.scatter_pool_, 0,
                              nullptr, nullptr, nullptr);
            else {
                assert(finished.arg(1) == Slice("last"));
                ++last;
            }
        };
        c.rob().drain(drain);
        if (!last) { parse(c); c.rob().drain(drain); }
        check(last == 1 && c.rob().dispatch_id() == 2 && c.rpos() == c.rlen(),
              "exactly one distinguishable successor");
    }

    void stream(bool random) {
        auto& c = add();
        std::string wire;
        std::vector<std::string> values;
        std::mt19937 rng(13);
        for (unsigned i = 0; i < 14; ++i) {
            values.emplace_back((i % 3 == 0) ? 1 : page + rng() % page, char('a'+i));
            wire += frame({"ECHO", values.back()});
        }
        size_t total = 0;
        unsigned switches = 0;
        while (total < wire.size()) {
            const char* before = c.rbuf();
            size_t n = std::min(wire.size()-total, random ? 1 + rng() % (page/2) : c.rcap());
            if (!append(c, std::string_view(wire).substr(total, n))) {
                check(false, "receive progress while earlier arguments remain live");
                return;
            }
            total += n;
            switches += c.rbuf() != before;
            parse(c);
            for (unsigned i = 0; i < c.rob().dispatch_id(); ++i) {
                assert(i < values.size());
                assert(c.rob().at(i).arg(1) == Slice(values[i].data(), values[i].size()));
            }
        }
        unsigned seen = 0;
        c.rob().drain([&](Op& op) {
            const auto& value = values[seen++];
            assert(op.arg(1) == Slice(value.data(), value.size()));
            std::string reply;
            if (op.direct_len) reply.append(op.direct, op.direct_len);
            op_materialise_code(op);
            reply.append(op.reply.data(), op.reply.size());
            assert(reply == "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n");
        });
        std::printf("stream bytes=%zu switches=%u frames=%u\n", total, switches, seen);
        check(seen == values.size() && c.rpos() == c.rlen() && switches >= 2, "ordered pinned stream");
    }

    void credit() {
        int pair[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair));
        auto& c = add(pair[0]);
        std::string wire, data(page, 'v');
        for (unsigned i = 0; i < 12; ++i) wire += frame({"ECHO", data});
        assert(write(pair[1], wire.data(), wire.size()) == ssize_t(wire.size()));
        c.set_recv_armed(false);
        io.epoll_recv(&c);
        std::printf("first offer received=%u page=%u\n", c.rlen(), page);
        check(c.rlen() == page, "one-page startup without filling ROB");
        uint64_t largest = 0;
        for (unsigned i = 0; i < 64 && c.rob().dispatch_id() < 12; ++i) {
            const auto begin = c.rob().dispatch_id();
            walk(c);
            largest = std::max(largest, c.rob().dispatch_id() - begin);
            c.rob().drain([&](Op& op) { assert(op.arg(1) == Slice(data.data(), data.size())); });
        }
        check(c.rob().dispatch_id() == 12 && largest > 1, "queued 4KiB beats one frame per visit");
        close(pair[0]); close(pair[1]);
    }

    void supply(const std::string& test) {
        // Native mapping. Simulate the CQ, never submit the fixture's SQEs.
        io.ring_.shutdown();
        auto* ring = io.ring_.raw();
        const bool reduced = test == "reduced";
        assert(io_uring_queue_init(reduced ? 8 : 256, ring, 0) == 0);
        io.epoll_ = false;
        io.msr_init();
        assert(io.msr_on_);
        auto& state = *recv_ring_controls[0];
        const auto start = state.size.load();
        check(start == 1, "one circulating page");
        const unsigned bound = reduced ? 8 : 64;
        const unsigned completions = test == "shortage255" ? 255 : 256;
        for (unsigned i = 0; i < 64; ++i) {
            Client& c = add();
            c.msr_set(Client::kMsrEligible | Client::kMsrArmed);
            ++state.requests[0];
        }
        unsigned done = 0, passes = 0;
        while (done < completions) {
            auto& pool = io.msr_ring_;
            const unsigned n = std::min<unsigned>(state.size, completions - done);
            for (unsigned i = 0; i < n; ++i) {
                auto& c = clients[i];
                *pool.data(i) = '*';
                assert(io.msr_complete(&c, 1, IORING_CQE_F_MORE | IORING_CQE_F_BUFFER |
                                                  (i << IORING_CQE_BUFFER_SHIFT)));
            }
            if (n < bound) {
                auto& c = clients[n];
                assert(!io.msr_complete(&c, -ENOBUFS, 0));
                io.arm_recv<false>(&c);
                assert(c.recv_armed() && c.msr_single());
                const auto& sqe = ring->sq.sqes[--ring->sq.sqe_tail];
                *reinterpret_cast<char*>(sqe.addr) = '*';
                io.on_recv<false, false, true>(&c, 1);
                c.msr_clear(Client::kMsrSingle);
                c.msr_set(Client::kMsrArmed);
                c.set_recv_armed(true);
                ++state.requests[0];
            }
            io.msr_publish();
            const auto old = state.size.load();
            io.msr_ring_pass(++passes);
            assert(state.size <= 2*old && state.size <= io.msr_capacity());
            done += n;
        }
        std::printf("clients=64 completions=%u passes=%u supply=%lu grows=%lu\n",
                    done, passes, state.size.load(), state.grows.load());
        check(state.size == bound && state.grows == unsigned(std::countr_zero(bound)),
              "shortage grows independently of 255/256 and respects reduced SQ");
        if (test == "cancel") {
            auto& c = clients.front();
            auto& pool = io.msr_buffers(&c);
            auto saved = std::move(pass_request_states[0]);
            *pool.data(0) = '!';
            pool.take(0);
            io.msr_park(&c, 0, 0, 1);
            io.msr_release(&c, 0);
            assert(pool.pinned() == 1);
            io.msr_ended(&c, -ECANCELED);
            assert(pool.pinned() == 1 && *pool.data(0) == '!');
            io.msr_close(&c);
            check(!pool.pinned() && !state.slices[0], "cancel plus FIFO both required");
            pass_request_states[0] = std::move(saved);
        }
        io_uring_queue_exit(ring);
        io.epoll_ = true;
    }

    void steady() {
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
        auto& c = add(fd[0]);
        std::vector<std::string> values;
        for (unsigned i = 0; i < 12; ++i) {
            auto& v = values.emplace_back(i == 11 ? 8 : 3277, 'a'+i);
            const auto bytes = frame({"ECHO", v});
            assert(i == 11 || bytes.size() == 3300);
            assert(write(fd[1],bytes.data(),bytes.size()) == ssize_t(bytes.size()));
            const auto calls = receives;
            c.set_recv_armed(false);
            io.epoll_recv(&c);
            assert(c.recv_armed() && receives == calls+1 && c.rlen()-c.rpos() == bytes.size());
            parse(c);
            assert(!c.has_input() && c.rob().in_flight() == i+1);
            io.receive_frontier<true>(&c,nullptr);
            assert(receives == calls+1 && c.receive_credit().last == bytes.size());
            assert(c.receive_credit().allowance == std::max<size_t>(page,2*bytes.size()));
            if (i > 1) assert(c.receive_pinned() > c.rcap());
        }
        unsigned seen = 0;
        c.rob().drain([&](Op& op) {
            const auto& v = values.at(seen++);
            assert(op.arg(1) == Slice(v.data(),v.size()));
        });
        assert(seen == values.size());
        close(fd[0]); close(fd[1]);
    }
    // Sixteen values that are together a little more than a page: the batch goes over the first
    // window, and what lies behind that point is one command. The window has to find the whole size.
    void batch() {
        auto& c = add();
        const auto& credit = c.receive_credit();
        std::string wire;
        for (unsigned i = 0; i < 16; ++i) wire += frame({"ECHO", std::string(page / 16, 'a' + i)});
        assert(wire.size() > page && wire.size() < page + page / 4);
        auto serve = [&](std::string_view bytes) {
            assert(append(c, bytes));
            const bool room = c.receive_room();  // else a visit without a turn ends the request
            parse(c);
            assert(!c.has_input());
            io.receive_frontier<true>(&c, nullptr);
            c.rob().drain([](Op&) {});
            return room;
        };
        assert(!serve(wire));
        for (unsigned i = 0; i < 4; ++i) {
            check(serve(wire), "a steady batch above a page fits its window");
            assert(credit.last == wire.size() && credit.allowance == 2 * wire.size());
        }
        assert(serve(tail));
        check(credit.last == tail.size() && credit.allowance == page, "a small batch gives the room back");
    }
    // A client that sends its whole pipeline without waiting, or a bulk load: complete commands
    // that come faster than they are parsed. The reply window lets one visit take 64 of them. What
    // is read ahead of the parser has to stay within two such visits, however long the stream is
    // (the window doubled at every crossing: half of the stream was held, and at the query limit
    // the connection was closed). Fed no faster than the parser takes it, the same stream is a row
    // of batches, and the window is twice a batch.
    void outrun(bool keeps_up) {
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
        auto& c = add(fd[0]);
        c.set_recv_armed(false);
        const auto& credit = c.receive_credit();
        const unsigned total = 20000, batch = 32;
        auto value = [](unsigned i) { auto v = std::to_string(i); v.resize(100, '.'); return v; };
        const size_t one = frame({"ECHO", value(0)}).size(), visit = kRobWindow * one;
        std::string wire;
        for (unsigned i = 0; i < total; ++i) wire += frame({"ECHO", value(i)});
        assert(wire.size() == total * one);
        size_t written = 0, ahead = 0, window = 0;
        unsigned served = 0, walks = 0, held = 0;
        while (served < total) {
            // The peer never waits: the socket is as full as it gets. Or it sends one batch.
            const size_t end = keeps_up ? std::min(wire.size(), written + batch * one) : wire.size();
            while (written < end) {
                const auto n = write(fd[1], wire.data() + written, end - written);
                if (n <= 0) break;
                written += n;
                c.set_recv_armed(false);  // the edge that new bytes raise
            }
            walk(c);
            ++walks;
            held += credit.held();
            ahead = std::max<size_t>(ahead, c.rlen() - c.rpos());
            window = std::max<size_t>(window, credit.allowance);
            c.rob().drain([&](Op& op) {
                const auto v = value(served++);
                assert(op.arg(1) == Slice(v.data(), v.size()));
            });
            assert(walks < 4 * total && !c.closing());
        }
        std::printf("stream=%zu visit=%zu walks=%u held=%u read-ahead=%zu window=%zu\n",
                    wire.size(), visit, walks, held, ahead, window);
        if (keeps_up)
            check(!held && credit.last == batch * one && credit.allowance == 2 * batch * one &&
                  ahead <= batch * one, "a parser that keeps up has batches: twice the last");
        else
            check(held && window <= 2 * visit && ahead <= window,
                  "a parser that is outrun reads two visits ahead, not half the stream");
        close(fd[0]); close(fd[1]);
    }
    // A stream that comes in pieces which end inside a command, and a parser that takes each piece as
    // it comes. There is always the head of the next command left, so the visits never end in an
    // empty buffer, and once they were added up: the window grew with the length of the stream (to
    // 16 MB after 24 MB), for the first slow command to fill it.
    void paced() {
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
        auto& c = add(fd[0]);
        c.set_recv_armed(false);
        const auto& credit = c.receive_credit();
        const std::string one = frame({"ECHO", std::string(page, 'p')});
        const size_t piece = 1448, total = 5000 * one.size();
        std::string wire;
        size_t written = 0, window = 0;
        unsigned served = 0;
        while (written < total) {
            // Never at the end of a command.
            const size_t n = (written + piece) % one.size() ? piece : piece - 1;
            while (wire.size() < n + one.size()) wire += one;
            assert(write(fd[1], wire.data() + written % one.size(), n) == ssize_t(n));
            written += n;
            c.set_recv_armed(false);  // the edge that new bytes raise
            walk(c);
            assert(c.has_input() && !credit.held());
            window = std::max<size_t>(window, credit.allowance);
            c.rob().drain([&](Op& op) { ++served; assert(op.arg(1).n == page); });
        }
        std::printf("stream=%zu served=%u window=%zu block=%zu\n", written, served, window, c.rcap());
        check(served == written / one.size() && window <= 2 * one.size() && c.rcap() <= 4 * page,
              "a stream that the parser keeps up with has the window of its visits, however long it is");
        close(fd[0]); close(fd[1]);
    }
    // A batch of as many commands as two visits take. Its window has room for all of it, and the block
    // has to have it too: sized for one visit, it cut every such batch in two.
    void wide() {
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
        auto& c = add(fd[0]);
        const std::string value(256, 'w');
        const unsigned commands = 2 * kRobWindow;
        std::string batch;
        for (unsigned i = 0; i < commands; ++i) batch += frame({"ECHO", value});
        size_t at_once = 0;
        for (unsigned i = 0; i < 6; ++i) {
            assert(write(fd[1], batch.data(), batch.size()) == ssize_t(batch.size()));
            c.set_recv_armed(false);
            io.epoll_recv(&c);
            at_once = c.rlen() - c.rpos();
            unsigned served = 0;
            for (unsigned turn = 0; turn < 1000 && served < commands; ++turn) {
                c.set_recv_armed(false);
                walk(c);
                c.rob().drain([&](Op& op) { ++served; assert(op.arg(1) == Slice(value.data(), value.size())); });
            }
            assert(served == commands && !c.has_input());
        }
        std::printf("batch=%zu at once=%zu window=%lu block=%zu\n", batch.size(), at_once,
                    c.receive_credit().allowance, c.rcap());
        check(at_once == batch.size() && c.rcap() <= 4 * batch.size(), "a batch of two visits arrives in one receive");
        close(fd[0]); close(fd[1]);
    }
    // Two connections with commands that read their blocks. The block that comes free on one serves
    // the other, and goes back when nobody needs it for two beats.
    void turnover() {
        auto& a = add();
        auto& b = add();
        a.set_ifid_thread(0);
        b.set_ifid_thread(0);
        auto& stats = receive_stats[0];
        const auto wire = frame({"ECHO", std::string(page, 't')});  // one to a block
        for (auto* c : {&a, &b}) {
            assert(append(*c, wire));
            parse(*c);
        }
        const auto* first = a.rbuf();
        assert(append(a, wire));
        parse(a);
        assert(a.rbuf() != first && stats.switched == 1 && !stats.spare);
        const auto held = stats.allocated.load();
        a.rob().drain([&](Op& op) { assert(op.arg(1).n == page); });
        a.release_receive_blocks();
        check(stats.spare == 2 * page && stats.allocated == held && !a.receive_pinned(),
              "a block that came free lies at hand");
        assert(append(b, wire));
        parse(b);
        check(b.rbuf() == first && !stats.spare && stats.allocated == held && stats.switched == 2,
              "and serves the next connection of the worker");
        // Both blocks of `b` come free while nothing else is pinned: of no use to anybody.
        b.rob().drain([&](Op& op) { assert(op.arg(1).n == page); });
        b.release_receive_blocks();
        check(!stats.spare && stats.allocated == held - 2 * page, "none stays when nothing is pinned");
        // One at hand that nobody needs.
        for (unsigned i = 0; i < 2; ++i) {
            assert(append(a, wire));
            parse(a);
        }
        assert(append(b, wire));
        parse(b);
        a.rob().drain([](Op&) {});
        a.release_receive_blocks();
        assert(stats.spare == 2 * page);
        stats.beat();
        assert(stats.spare == 2 * page);
        check(!stats.beat() && !stats.spare, "unused for a whole beat it goes back, its pages in the allocator's time");
        // A connection that moves with a pinned block takes it off here, and is counted there.
        auto& there = receive_stats[1];
        assert(stats.pinned == b.receive_pinned() && b.receive_pinned());
        b.set_ifid_thread(1);
        check(!stats.pinned && !there.pinned && there.allocated == b.receive_allocated(),
              "a move takes the pinned bytes off");
        assert(append(b, wire));
        parse(b);
        check(there.pinned == b.receive_pinned(), "the next worker counts them");
        b.rob().drain([](Op&) {});
        b.release_receive_blocks();
        check(!there.pinned && !stats.pinned, "and neither figure ends below zero");
        b.set_ifid_thread(0);
    }
    // The same stream when memory is short: a connection is read ahead by its share of what the
    // system can give, whatever its commands ask for, and by a page if the share is less.
    void share() {
        const auto& per_connection = memory_room::per_connection;
        struct Row { uint64_t share; size_t command, window; };
        const Row rows[] = {
            {UINT64_MAX, 20, page},                 // two visits of 64 small commands fit a page
            {UINT64_MAX, 1000, 2 * kRobWindow * 1000},
            {UINT64_MAX, 1 << 20, 2ull * kRobWindow << 20},
            {7ull << 30, 1 << 20, 2ull * kRobWindow << 20},   // one connection, 8 GB machine
            {7ull << 20, 1 << 20, 7ull << 20},                // a thousand connections on it
            {400ull << 10, 1 << 20, 400ull << 10},            // a thousand in a container of 512 MB
            {40ull << 10, 1 << 20, 40ull << 10},              // ten thousand there
            {40ull << 10, 100, 2 * kRobWindow * 100},         // small commands never notice
            {0, 1 << 20, page}, {1, 100, page},               // nothing to give, or a wrong reading
            {UINT64_MAX, size_t(1) << 28, kRbufHardCap},      // the cursors end here
        };
        for (const auto& row : rows) {
            memory_room::per_connection = row.share;
            ReceiveCredit credit;
            ReceiveCredit::Batch batch;
            // Three visits of 64 commands each that leave more behind, then the window is used up.
            for (int visit = 0; visit < 3 && !(credit.passed & ReceiveCredit::kCrossed); ++visit) {
                credit.allowance = UINT32_MAX;
                for (unsigned i = 0; i < kRobWindow && credit.used + row.command < UINT32_MAX; ++i)
                    credit.admit(uint32_t(row.command), true, batch);
                credit.left(false, batch);
            }
            credit.allowance = credit.used + 1;
            credit.admit(1, true, batch);
            std::printf("  share %20lu command %9zu window %11lu\n", row.share, row.command, credit.allowance);
            const auto expected = std::max<uint64_t>(row.window, page);
            assert(credit.allowance >= expected && credit.allowance <= expected + 2 * 4);
        }
        memory_room::per_connection = UINT64_MAX;
        assert(per_connection == UINT64_MAX);
        std::puts("PASS the window follows the commands and stays within the connection's share");
    }
    // The query limit is for one command. Complete commands that wait for their turn are read up
    // to the limit and no further, and nothing closes them; a command that is larger than the
    // limit still ends its connection. The receive asks for the close, and the walk would carry
    // it out, which this fixture cannot survive: so the steps of a visit are taken one by one.
    void backlog() {
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
        auto& c = add(fd[0]);
        const auto& credit = c.receive_credit();
        const size_t limit = 1024 * 1024;  // the least CONFIG takes
        s.set_client_query_buffer_limit(limit);  // the loop reads it at its next visit
        const auto closes = query_limit_disconnections.load();
        auto value = [](unsigned i) { return std::string(600 * 1024, 'a' + i % 26); };
        unsigned sent = 0, served = 0;
        std::string unsent;
        auto push = [&](unsigned commands) {
            for (unsigned i = 0; i < commands; ++i) unsent += frame({"ECHO", value(sent++)});
        };
        auto pump = [&] {  // what the socket takes, and what the connection may read of it
            const auto n = unsent.empty() ? 0 : write(fd[1], unsent.data(), unsent.size());
            if (n > 0) unsent.erase(0, n);
            c.set_recv_armed(false);
            io.epoll_recv(&c);
        };
        auto visit = [&] {
            parse(c);
            io.receive_frontier<true>(&c, nullptr);
            c.rob().drain([&](Op& op) {
                const auto v = value(served++);
                assert(op.arg(1) == Slice(v.data(), v.size()));
            });
        };
        // Three commands that the parser takes as they come: the window has room for two such,
        // which is more than the limit.
        push(3);
        for (unsigned turn = 0; turn < 10000 && served < sent; ++turn) { pump(); visit(); }
        assert(served == 3 && !c.has_input() && credit.allowance > limit);
        // Four more while the connection waits for its turn. Nothing has looked at them.
        push(4);
        for (unsigned turn = 0; turn < 200 && query_limit_disconnections.load() == closes; ++turn) pump();
        const size_t waiting = c.rlen() - c.rpos();
        std::printf("limit=%zu window=%lu waiting=%zu closes=%lu\n", limit, credit.allowance, waiting,
                    query_limit_disconnections.load() - closes);
        check(query_limit_disconnections.load() == closes && waiting == limit,
              "commands that wait for the parser stop at the query limit and close nothing");
        if (query_limit_disconnections.load() != closes) return;
        for (unsigned turn = 0; turn < 10000 && served < sent; ++turn) { pump(); visit(); }
        check(served == sent && query_limit_disconnections.load() == closes, "and all of them run");
        // One command above the limit, in pieces as a socket brings it.
        const auto big = frame({"ECHO", std::string(limit + 1, 'z')});
        size_t at = 0;
        for (unsigned turn = 0; turn < 100000 && query_limit_disconnections.load() == closes; ++turn) {
            const auto n = at < big.size() ? write(fd[1], big.data() + at, big.size() - at) : 0;
            if (n > 0) at += n;
            c.set_recv_armed(false);
            io.epoll_recv(&c);
            if (query_limit_disconnections.load() != closes) break;
            parse(c);
            assert(c.rob().dispatch_id() == sent);  // it never runs
            io.receive_frontier<true>(&c, nullptr);
        }
        std::printf("command=%zu sent=%zu pending=%u closes=%lu\n", big.size(), at,
                    c.rlen() - c.query_buffer_pos(), query_limit_disconnections.load() - closes);
        check(query_limit_disconnections.load() == closes + 1 &&
              c.rlen() - c.query_buffer_pos() == limit + 1, "one command above the limit closes");
        io.epoll_closes_.clear();
        close(fd[0]); close(fd[1]);
    }
    // Bytes that a multishot request brought and the read buffer did not take wait in line. Behind
    // commands that the parser has not looked at they are read-ahead; behind a command that it
    // found incomplete they are the rest of that command, and count against the limit.
    void parked() {
        io.ring_.shutdown();
        auto* ring = io.ring_.raw();
        assert(!io_uring_queue_init(8, ring, 0));
        io.epoll_ = false;
        io.msr_init();
        assert(io.msr_on_);
        auto& state = *recv_ring_controls[0];
        auto& pool = io.msr_ring_;
        const size_t limit = 1024 * 1024;
        s.set_client_query_buffer_limit(limit);
        const auto closes = query_limit_disconnections.load();
        auto arrive = [&](Client& c, std::string_view bytes) {  // through the request, page by page
            for (size_t at = 0; at < bytes.size(); at += page) {
                const auto n = std::min<size_t>(page, bytes.size() - at);
                std::memcpy(pool.data(0), bytes.data() + at, n);
                (void)io.msr_complete(&c, int(n), IORING_CQE_F_MORE | IORING_CQE_F_BUFFER);
                io.msr_publish();
            }
        };
        auto connection = [&]() -> Client& {
            auto& c = add();
            io.self_->add_client(&c);
            c.msr_set(Client::kMsrEligible | Client::kMsrArmed);
            ++state.requests[0];
            assert(append(c, tail));
            parse(c);  // the limit reaches the loop
            c.rob().drain([](Op&) {});
            return c;
        };
        // 2 MB of commands of 100 bytes that nobody has parsed yet.
        auto& many = connection();
        std::string wire;
        while (wire.size() < 2 * limit) wire += frame({"ECHO", std::string(100, 'm')});
        arrive(many, wire);
        std::printf("unparsed=%u parked=%lu closes=%lu\n", many.rlen() - many.rpos(),
                    io.queued_query_bytes(many), query_limit_disconnections.load() - closes);
        check(many.rlen() - many.rpos() == limit && many.msr_held() && io.queued_query_bytes(many) &&
              (many.msr_flags() & Client::kMsrCancel) && !io.query_buffer_exceeded(many) &&
              query_limit_disconnections.load() == closes,
              "commands parked behind unparsed commands close nothing");
        // The same amount of one command: once the parser has found it incomplete, what is parked
        // is the rest of it.
        auto& one = connection();
        const auto big = frame({"ECHO", std::string(2 * limit, 'o')});
        arrive(one, std::string_view(big).substr(0, limit + page));
        const bool early = !one.msr_held() || io.query_buffer_exceeded(one);
        parse(one);
        assert(one.receive_partial() && one.rob().dispatch_id() == 1);
        check(!early && io.query_buffer_exceeded(one) && query_limit_disconnections.load() == closes + 1,
              "the rest of an incomplete command counts against the limit, once it is known to be one");
        for (auto* c : {&many, &one}) {
            io.msr_ended(c, -ECANCELED);
            io.msr_close(c);
            assert(io.self_->remove_client(c));
        }
        io_uring_queue_exit(ring);
        io.epoll_ = true;
    }
    // The same stream on a multishot request. The visit that leaves input without room ends the
    // request. A connection whose parser is held then takes plain receives of what its window
    // allows, with no request to cancel at every window, and arms a request again when one of
    // them comes back with less than was offered.
    void ahead() {
        io.ring_.shutdown();
        auto* ring = io.ring_.raw();
        assert(!io_uring_queue_init(8, ring, 0));
        io.epoll_ = false;
        io.msr_init();
        assert(io.msr_on_);
        auto& state = *recv_ring_controls[0];
        auto& pool = io.msr_ring_;
        auto& c = add();
        io.self_->add_client(&c);
        c.msr_set(Client::kMsrEligible | Client::kMsrArmed);
        ++state.requests[0];
        const auto& credit = c.receive_credit();
        const std::string one = frame({"ECHO", std::string(43, 's')});
        assert(one.size() * kRobWindow == page);  // a page is what one visit takes
        std::string full;
        for (unsigned i = 0; i < kRobWindow; ++i) full += one;
        auto arrives = [&] {
            std::memcpy(pool.data(0), full.data(), page);
            assert(io.msr_complete(&c, page, IORING_CQE_F_MORE | IORING_CQE_F_BUFFER));
            io.msr_publish();
        };
        auto visit = [&] {
            const auto before = c.rob().dispatch_id();
            parse(c);
            io.receive_frontier<false>(&c, nullptr);
            const auto took = c.rob().dispatch_id() - before;
            c.rob().drain([](Op&) {});
            return took;
        };
        arrives();
        arrives();
        assert(visit() == kRobWindow && c.has_input());
        // Its fill taken and a page left: the parser is held. There is room for that page still.
        assert(credit.held() && credit.allowance == 2 * page && c.receive_room() == page);
        assert(!(c.msr_flags() & (Client::kMsrCancel | Client::kMsrSingle)));
        arrives();
        assert(visit() == kRobWindow && !c.receive_room());
        // Too much is here, and nothing has happened yet: were this a batch, no more would come.
        assert(credit.over() && !(c.msr_flags() & (Client::kMsrCancel | Client::kMsrSingle)));
        arrives();
        check((c.msr_flags() & Client::kMsrCancel) && c.msr_single() && c.msr_streak() == kRecvStream,
              "bytes that arrive for a held parser without room end the request: plain receives follow");
        --ring->sq.sqe_tail;  // the cancellation
        assert(!io.msr_complete(&c, -ECANCELED, 0) && !c.recv_armed() && !c.msr_armed());
        io.arm_recv<false>(&c);
        assert(!c.recv_armed());  // no room: the pages that are left come first
        assert(visit() == kRobWindow && c.has_input());
        assert(visit() == kRobWindow && !c.has_input());
        check(!credit.held() && credit.last == page && credit.allowance == 2 * page,
              "the window of a stream is two visits, also when the parser has caught up");
        // What the window allows, into the read buffer, with no provided buffer and no demand on
        // the ring. A receive that fills its offer says that the peer has more.
        for (unsigned round = 0; round < 3; ++round) {
            const auto bridges = state.bridges.load();
            io.arm_recv<false>(&c);
            const auto& sqe = ring->sq.sqes[--ring->sq.sqe_tail];
            assert(c.recv_armed() && !c.msr_armed() && sqe.opcode == IORING_OP_RECV &&
                   !(sqe.ioprio & IORING_RECV_MULTISHOT) && !(sqe.flags & IOSQE_BUFFER_SELECT) &&
                   sqe.user_data == ur_tag(UrKind::Recv, &c));
            assert(sqe.len == 2 * page && state.bridges == bridges && !state.pending);
            auto* dst = reinterpret_cast<char*>(sqe.addr);
            std::memcpy(dst, full.data(), page);
            std::memcpy(dst + page, full.data(), page);
            io.on_recv<false, false, true>(&c, 2 * page);
            assert(c.msr_single() && c.msr_streak() == kRecvStreamMore && !c.receive_room());
            assert(visit() == kRobWindow && credit.held());
            io.arm_recv<false>(&c);
            assert(!c.recv_armed());
            assert(visit() == kRobWindow && !c.has_input() && credit.allowance == 2 * page);
        }
        // The end of the stream: less than was offered. It is the last piece of what took several
        // receives, so the connection stays as it is. A whole batch of less than a page, the next
        // thing this peer sends, takes it back to a request.
        for (const uint8_t after : {kRecvStream, kRecvBridgeDone}) {
            const auto room = c.receive_room();
            io.arm_recv<false>(&c);
            const auto& last = ring->sq.sqes[--ring->sq.sqe_tail];
            assert(last.opcode == IORING_OP_RECV && last.len == room && room >= page);
            std::memcpy(reinterpret_cast<char*>(last.addr), one.data(), one.size());
            io.on_recv<false, false, true>(&c, one.size());
            assert(c.msr_streak() == after);
            assert(visit() == 1 && !c.has_input());
        }
        const auto arms = recv_multishot_counters[0].arms.load();
        io.arm_recv<false>(&c);
        const auto& request = ring->sq.sqes[--ring->sq.sqe_tail];
        check(c.msr_armed() && !c.msr_single() && (request.ioprio & IORING_RECV_MULTISHOT) &&
              (request.flags & IOSQE_BUFFER_SELECT) && recv_multishot_counters[0].arms == arms + 1,
              "a receive that comes back short returns the connection to its request");
        c.release_receive_blocks();
        assert(io.self_->remove_client(&c));
        io_uring_queue_exit(ring);
        io.epoll_ = true;
    }
    void boundaries() {
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd));
        auto& c = add(fd[0]);
        c.set_ifid_thread(0);
        auto& stats = receive_stats[0];
        const auto& credit = c.receive_credit();
        const auto big = frame({"ECHO", std::string(page * 4, 'b')});
        const auto exact = frame({"ECHO", std::string(page - 23, 'e')});
        assert(exact.size() == page);
        for (unsigned wave = 0; wave < 2; ++wave) {
            // A partial-window drain must be observed while the reply is pinned.
            assert(append(c, tail));
            parse(c);
            assert(credit.used == tail.size() && c.receive_pinned() == page);
            io.receive_frontier<true>(&c, nullptr);
            assert(!credit.used && credit.last == tail.size() && credit.allowance == page);
            io.receive_frontier<true>(&c, nullptr);
            assert(!credit.used && credit.last == tail.size());
            assert(append(c, exact));
            assert(write(fd[1], "x", 1) == 1);
            parse(c);
            assert(credit.exhausted && !credit.used);
            io.receive_frontier<true>(&c, nullptr);
            assert(credit.allowance == 2 * page && !credit.exhausted);
            char byte;
            assert(read(fd[0], &byte, 1) == 1);
            // A quiet socket leaves the same offer until a new batch is parsed.
            io.receive_frontier<true>(&c, nullptr);
            assert(credit.allowance == 2 * page && credit.last == page);
            const auto tiny = frame({"ECHO", "small"});
            assert(append(c, tiny + big.substr(0, page - tiny.size())));
            parse(c);
            assert(c.receive_partial() && credit.used == tiny.size());
            io.receive_frontier<true>(&c, nullptr);
            // Only the head of the next command is left: the parser has caught up, and what comes
            // now has a window of its own.
            assert(!credit.used && credit.last == tiny.size() && credit.allowance == page);
            unsigned used = page - tiny.size();
            while (used < big.size()) {
                size_t n;
                auto* p = io.receive_space(&c, n);
                assert(p && n);
                n = std::min(n, big.size() - used);
                std::memcpy(p, big.data() + used, n);
                used += n;
                c.commit_read(n);
                parse(c);
            }
            assert(credit.exhausted && credit.last == big.size());
            const auto capacity = c.receive_allocated();
            assert(c.receive_pinned() == capacity && stats.pinned == capacity &&
                   stats.allocated == capacity && capacity > c.rcap());
            io.receive_frontier<true>(&c, nullptr);
            assert(credit.allowance == 2 * credit.last && c.receive_pinned() == capacity);
            const std::string expected[] = {"last", std::string(page - 23, 'e'), "small",
                                             std::string(page * 4, 'b')};
            unsigned replies = 0;
            c.rob().drain([&](Op& op) {
                const auto& v = expected[replies++];
                assert(op.arg(1) == Slice(v.data(), v.size()));
                assert(c.receive_pinned() == capacity);
            });
            assert(replies == std::size(expected));
            c.release_receive_blocks();
            assert(!c.receive_pinned() && !stats.pinned && !stats.spare && stats.allocated == c.rcap());
            io.self_->add_client(&c);
            auto& input = io.self_->sig().net_input_bytes;
            input.fetch_add(1);
            const auto beat = 1000 / s.client_hz();
            io.cached_now_ms_ = 10000;
            assert(!io.receive_quiet() && !io.receive_quiet());
            io.cached_now_ms_ += beat - 1;
            assert(!io.receive_quiet());
            input.fetch_add(1);
            assert(!io.receive_quiet());
            io.cached_now_ms_ += beat - 1;
            assert(!io.receive_quiet() && c.rcap() > page);
            ++io.cached_now_ms_;
            assert(io.receive_quiet());
            io.receive_idle<true>();
            assert(io.self_->remove_client(&c));
            assert(c.rcap() == page && !c.rlen() && stats.allocated == page);
        }
        std::printf("PASS drained twice with live pins, allocated=%lu copies=%lu trims=%lu\n",
                    stats.allocated.load(), stats.copied.load(), stats.trims.load());
        close(fd[0]);
        close(fd[1]);
    }

    void race() {
        io.ring_.shutdown();
        auto* ring = io.ring_.raw();
        assert(!io_uring_queue_init(8, ring, 0));
        io.epoll_ = false;
        io.msr_init();
        assert(io.msr_on_);
        auto& state = *recv_ring_controls[0];
        auto& pool = io.msr_ring_;
        auto& c = add();
        io.self_->add_client(&c);
        c.msr_set(Client::kMsrEligible | Client::kMsrArmed);
        ++state.requests[0];
        const std::string exact = frame({"ECHO", std::string(page - 23, 'v')});
        assert(exact.size() == page);
        std::memcpy(pool.data(0), exact.data(), page);
        assert(io.msr_complete(&c, page, IORING_CQE_F_MORE | IORING_CQE_F_BUFFER));
        io.msr_publish();
        // The window is used up, but that decides about nothing that has arrived. A visit that
        // leaves input behind does not stop the request either: a batch that is here brings no
        // more. What arrives after such a visit does.
        assert(!c.receive_room() && !(c.msr_flags() & Client::kMsrCancel));
        io.receive_frontier<false>(&c, nullptr);
        assert(c.receive_credit().over() && !(c.msr_flags() & Client::kMsrCancel));
        std::memcpy(pool.data(0), tail.data(), tail.size());
        assert(io.msr_complete(&c, tail.size(), IORING_CQE_F_MORE | IORING_CQE_F_BUFFER));
        io.msr_publish();
        assert((c.msr_flags() & Client::kMsrCancel) && !c.receive_credit().over() && !c.msr_single());
        // A positive terminal CQE won the cancel race. It goes behind the first pieces.
        std::memcpy(pool.data(0), tail.data(), tail.size());
        assert(io.msr_complete(&c, tail.size(), IORING_CQE_F_BUFFER));
        io.msr_publish();
        assert(!c.msr_held() && c.rlen() == page + 2 * tail.size());
        parse(c);
        assert(c.rob().dispatch_id() == 3 && c.rob().at(1).arg(1) == Slice("last") &&
               c.rob().at(2).arg(1) == Slice("last"));
        // What the read buffer refuses (the query limit) waits in line, with its bytes charged.
        std::memcpy(pool.data(0), tail.data(), tail.size());
        pool.take(0);
        io.msr_park(&c, 0, 0, tail.size());
        io.msr_release(&c, 0);
        assert(c.msr_held() && io.queued_query_bytes(c) == tail.size());
        c.receive_next();
        assert(io.msr_deliver(&c) == tail.size() && !c.msr_held() && !io.queued_query_bytes(c));
        parse(c);
        assert(c.rob().dispatch_id() == 4 && c.rob().at(3).arg(1) == Slice("last"));
        c.rob().drain([](Op&) {});
        c.release_receive_blocks();

        // Retiring the group requires both the original request and a real
        // slice. An idle audit or a cancel acknowledgement cannot replace either.
        state.short_arrival();
        io.msr_ring_pass(0);
        assert(state.size == 2);
        c.msr_clear(Client::kMsrSingle);
        c.msr_set(Client::kMsrArmed);
        c.set_recv_armed(true);
        ++state.requests[0];
        auto saved = std::move(pass_request_states[0]);
        *pool.data(1) = 'q';
        pool.take(1);
        io.msr_park(&c, 1, 0, 1);
        io.msr_release(&c, 1);
        io.msr_idle();
        assert(pool.active() && state.retiring == 0 && (c.msr_flags() & Client::kMsrCancel));
        io.msr_ended(&c, -ECANCELED);
        io.msr_ring_pass(0);
        assert(pool.active() && state.retiring == 0 && *pool.data(1) == 'q');
        io.msr_close(&c);
        io.msr_ring_pass(0);
        assert(!pool.active() && state.current == 1 && state.alternate.active());
        assert(state.retiring < 0 && state.size == 1 && state.registrations == 2 &&
               state.pages_added == state.pages_released + 1);
        pass_request_states[0] = std::move(saved);
        io.msr_idle();
        assert(state.registrations == 2 && state.size == 1);
        state.short_arrival();
        state.short_arrival();
        io.msr_ring_pass(0);
        assert(state.size == 2 && state.grows == 2);
        io.msr_idle();
        assert(state.size == 1 && state.registrations == 3 && state.current == 0);
        std::printf("PASS race and idle reuse, registrations=%lu grows=%lu releases=%lu\n",
                    state.registrations.load(), state.grows.load(), state.pages_released.load());
        assert(io.self_->remove_client(&c));
        io_uring_queue_exit(ring);
        io.epoll_ = true;
    }

    void direct() {
        io.ring_.shutdown();
        auto* ring = io.ring_.raw();
        assert(!io_uring_queue_init(8, ring, 0));
        io.epoll_ = false;
        io.msr_init();
        auto& state = *recv_ring_controls[0];
        auto& c = add();
        io.self_->add_client(&c);
        c.msr_set(Client::kMsrEligible);
        c.set_recv_armed(false);
        auto finish = [&](int n) {
            if (r7) io.r7_on_recv<false, false, true>(&c, n);
            else io.on_recv<false, false, true>(&c, n);
        };
        for (bool wins : {false, true}) {
            size_t n = 0;
            const auto old = c.read_space(4 * page, n, true);
            assert(old && n >= 4 * page);
            io.msr_bridge(&c);
            const auto index = ring->sq.sqe_tail;
            io.arm_recv<false>(&c);
            assert(c.recv_armed() && state.pending == 1 && c.bridge_epoch());
            assert(reinterpret_cast<char*>(ring->sq.sqes[index].addr) == old);
            io.receive_idle<false>();
            assert(c.trim_pending() && c.rbuf() == old && c.rcap() == 4 * page);
            assert(ring->sq.sqes[index+1].opcode == IORING_OP_ASYNC_CANCEL);
            assert(c.recv_armed() && state.pending == 1);
            if (wins) std::memcpy(old, tail.data(), tail.size());
            finish(wins ? int(tail.size()) : -ECANCELED);
            assert(!c.recv_armed() && !state.pending && !c.bridge_epoch());
            if (wins) {
                assert(c.rcap() == 4 * page && c.rlen() == tail.size());
                parse(c);
                assert(c.rob().dispatch_id() == 1 && c.rob().at(0).arg(1) == Slice("last"));
                c.rob().drain([](Op&) {});
                io.receive_idle<false>();
            }
            assert(c.rcap() == page && !c.has_input() && !c.trim_pending());
        }
        assert(state.bridges == 2 && state.shorts == 1 && state.size == 1);
        check(io.self_->remove_client(&c), "direct receive cancellation and racing bytes settled once");
        io_uring_queue_exit(ring);
        io.epoll_ = true;
    }

    void failed_switch() {
        auto& c = add();
        c.set_ifid_thread(0);
        const auto suffix = tail.substr(0, tail.size() - 1);
        assert(append(c, tail + suffix));
        parse(c);
        assert(c.rob().dispatch_id() == 1 && c.multibulk_pending());
        const auto* base = c.rbuf();
        const auto length = c.rlen(), pos = c.rpos();
        const auto next = c.multibulk_frontier().next;
        auto& stats = receive_stats[0];
        assert(pos == tail.size() && stats.allocated == page && stats.pinned == page);
        size_t available;
        refuse_growth = true;
        assert(!c.read_space(page, available, true) && !available);
        assert(!refuse_growth && c.receive_failed() && c.rbuf() == base &&
               c.rlen() == length && c.rpos() == pos && c.multibulk_frontier().next == next);
        assert(stats.allocated == page && stats.pinned == page && !stats.switched && !stats.copied);
        assert(std::string_view(base + pos, length - pos) == suffix);
        assert(c.rob().drain([](Op& op) { assert(op.arg(1) == Slice("last")); }) == 1);
        c.release_receive_blocks();
        assert(stats.allocated == page && !stats.pinned);
        std::puts("PASS failed switch retains published argument, suffix, frontier and accounting");
    }

    void transient() {
        io.ring_.shutdown();
        auto* ring = io.ring_.raw();
        assert(!io_uring_queue_init(8, ring, 0));
        io.epoll_ = false;
        io.msr_init();
        auto& state = *recv_ring_controls[0];
        assert(state.size == 1);
        for (bool multi : {false, true}) for (int error : {-EINTR, -EAGAIN}) {
            auto& c = add();
            c.set_recv_armed(false);
            if (multi) c.msr_set(Client::kMsrEligible);
            auto receive = [&](std::string_view part) {
                const auto start = ring->sq.sqe_tail;
                io.arm_recv<false>(&c);
                assert(c.recv_armed() && ring->sq.sqe_tail == start + 1);
                const auto& sqe = ring->sq.sqes[--ring->sq.sqe_tail];
                assert(sqe.user_data == ur_tag(multi ? UrKind::RecvMulti : UrKind::Recv, &c));
                io_uring_cqe event{};
                event.user_data = sqe.user_data;
                event.res = part.empty() ? error : int(part.size());
                if (!part.empty()) {
                    if (multi) event.flags = IORING_CQE_F_BUFFER;
                    auto* dst = multi ? io.msr_ring_.data(0) : reinterpret_cast<char*>(sqe.addr);
                    assert(multi || sqe.len >= part.size());
                    std::memcpy(dst, part.data(), part.size());
                }
                if (r7) io.r7_on_cqe<true, false, true>(&event);
                else io.on_cqe<true, false, true>(&event);
                io.msr_publish();
                assert(!c.recv_armed() && !c.closing() && c.in_active() && !state.requests[0]);
                // B1 appends at completion, with parsing deferred to the visit.
                assert(!c.rob().dispatch_id());
            };
            receive(std::string_view(tail).substr(0, tail.size() - 1));
            parse(c);
            assert(c.multibulk_pending() && c.multibulk_frontier().completed == 1);
            receive({});
            assert(c.multibulk_pending() && c.rlen() == tail.size() - 1);
            receive("\n");
            parse(c);
            assert(c.rob().drain([](Op& op) { assert(op.arg(1) == Slice("last")); }) == 1);
            assert(!c.has_input() && c.rob().dispatch_id() == 1);
        }
        assert(state.returns == 4 && !state.pending && !io.msr_ring_.pinned());
        std::puts("PASS direct and multishot EINTR/EAGAIN preserve a split frame through its final LF");
        io_uring_queue_exit(ring);
        io.epoll_ = true;
    }

    void run(const std::string& test) {
        if (test == "failed-switch") return failed_switch();
        if (test == "transient") return transient();
        if (test == "direct") return direct();
        if (test == "steady") return steady();
        if (test == "boundaries") return boundaries();
        if (test == "batch") return batch();
        if (test == "outrun" || test == "keeps-up") return outrun(test == "keeps-up");
        if (test == "paced") return paced();
        if (test == "wide") return wide();
        if (test == "turnover") return turnover();
        if (test == "backlog") return backlog();
        if (test == "share") return share();
        if (test == "parked") return parked();
        if (test == "ahead") return ahead();
        if (test == "race") return race();
        if (test == "pinned" || test == "stream") return stream(test == "stream");
        if (test == "retry" || test == "invalidate" || test == "eof")
            return retry(test == "invalidate", test == "eof");
        if (test == "credit") return credit();
        if (test == "cancel" || test == "reduced" || test.starts_with("shortage")) return supply(test);
        auto& c = add();
        if (test == "initial") {
            check(c.rcap() == page, "initial capacity is one page");
        } else if (test == "idle") {
            size_t n;
            assert(c.read_space(page*8, n, true));
            IdleBuffers idle;
            idle.visit(c, 10000, false, false);
            check(c.rcap() == page, "idle returns oversized storage");
        } else if (test == "inline") {
            const std::string line = "ECHO " + std::string(kProtoInlineMaxSize-6, 'i') + "\r\n";
            assert(append(c, line.substr(0, line.size()-1)));
            parse(c);
            assert(!c.rob().dispatch_id() && append(c, "\n"));
            parse(c);
            check(c.rob().dispatch_id() == 1 && c.rpos() == line.size(), "64KiB inline");
        } else if (test == "header") {
            assert(append(c, "*1048576\r\n"));
            parse(c);
            check(c.multibulk_pending() && !c.multibulk_frontier().capacity, "no eager argv");
        } else std::abort();
    }
};
}
int main(int argc, char** argv) {
    assert(argc >= 2 && tomo::command_registry_init(false));
    std::printf("case %s %s\n", argv[1], argc > 2 ? "r7" : "ordinary");
    auto f = std::make_unique<tomo::CoreConcurrencyTest>(argc > 2);
    f->run(argv[1]);
    return tomo::failures != 0;
}
