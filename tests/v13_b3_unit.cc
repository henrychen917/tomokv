// Serverless retirement oracle. Count a release only if WB actually staged
// the acquired prefix and the peer read the exact expected bytes.
#include "src/core/pass_requests.h"
#include "src/core/wb_rule.h"
#include "src/net/wb.h"
#include <cassert>
#include <sys/socket.h>
#include <unistd.h>
using namespace tomo;
void tomo::multi_session_destroy(MultiSession* p) { assert(!p); }
static unsigned errors;
static void check(bool ok, const char* what, unsigned n) {
    std::printf("%s %s %u\n", ok ? "PASS" : "FAIL", what, n);
    errors += !ok;
}

static void add(Client& c, const std::string& data, bool ready = true) {
    auto* op = c.rob().acquire<false>();
    assert(op);
    wblat::prepare(*op);
    op->wb_class = wblat::Read;
    op->wb_owners_lo = 1;
    op->sink().append(data.data(), data.size());
    c.rob().publish();
    op->state.store(ready ? OpState::Done : OpState::Issued);
}
static bool ready(Client& c) {
    wb_rule::Reason why{};
    return !wb_rule::defer(c, &why);
}
struct Wire {
    int pair[2];
    Ring ring;
    LoopSignals signals{};
    std::atomic<uint8_t> armed{};
    uint32_t clock = 0;
    WbEngine wb;
    Client c;
    int open_pair() {
        assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair));
        return pair[0];
    }
    Wire() : c(open_pair()) {
        wb.bind(&ring, this, [](void*, int32_t, const char*) { std::abort(); },
                this, [](void*, Client&, Op&) {}, &armed, this, [](void*, Client&) { return false; },
                &clock, &signals);
        wb.bind_plain_hold([](void*, Client&) {});
    }
    ~Wire() { wb.teardown(c); close(pair[0]); close(pair[1]); }
    bool serve(const std::string& expected, uint64_t end) {
        if (ready(c)) {
            wblat::SendScope cut(c, true);
            wb.serve<true>(c);
        }
        std::string actual(expected.size() + 1, '?');
        const auto n = recv(pair[1], actual.data(), actual.size(), MSG_DONTWAIT);
        if (n < 0) assert(errno == EAGAIN);
        actual.resize(n > 0 ? n : 0);
        return !wb.take_send_failure() && c.rob().flush_id() == end && expected == actual;
    }
};

static void delayed() {
    for (unsigned bytes : {5u, 16383u, 16384u, 16385u}) {
        for (unsigned stage : {0u, 511u, 512u}) {
            Wire w;
            auto& c = w.c;
            std::string before(stage, 'S'), first(bytes, 'A');
            c.fill_buf().append(before.data(), before.size());
            { wblat::GroupScope group(c, true); add(c, first); add(c, "B", false); add(c, "C"); }
            bool ok = w.serve(before, 0);
            for (unsigned i = 0; i != 3; ++i) ok &= w.serve("", 0);
            c.rob().at(1).state.store(OpState::Done);
            ok &= w.serve(first + "BC", 3);
            std::printf("staged=%u ", stage);
            check(ok, "delayed tail", bytes);
        }
    }
    for (unsigned polls : {1u, 2u, 8u}) {
        Client c(-1);
        { wblat::GroupScope group(c, true); add(c,"a"); add(c,"b",false); add(c,"c"); }
        bool held = true;
        for (unsigned i = 0; i < polls; ++i) held &= !ready(c);
        check(held, "repeated polls cannot split group", polls);
    }
}
static void cuts() {
    using D = wblat::Decision;
    for (unsigned kind = 0; kind < 11; ++kind) {
        Wire w;
        auto& c = w.c;
        wblat::Thread row;
        wblat::Binding bind(&row);
        { wblat::GroupScope g(c,true); add(c,"A"); add(c,"B"); }
        { wblat::GroupScope g(c,true); add(c,"C"); }
        {
            wblat::GroupScope g(c,true);
            add(c,"D"); add(c,"E",false); add(c,"F",false);
            if (kind == 3) c.rob().at(4).wb_class = wblat::Heavy;
            if (kind == 4) c.rob().at(5).wb_class = wblat::Heavy;
        }
        D expected = D::Slow;
        switch (kind) {
            case 0: expected = D::Complete; break;
            case 1: c.set_blocked(true); break;
            case 2: c.barrier_acquire(BarrierOwner::Blocking); break;
            case 3: break; // the ordinary hole is heavy itself
            case 4: break; // unfinished heavy after an ordinary hole
            case 5: row.busy[0] = 1; expected = D::OwnerBusy; break;
            case 6: c.set_capacity_wait(true); expected = D::Complete; break;
            case 7: c.set_atomic_backpressure(true); break;
            case 8: c.mark_closing(); expected = D::Prefix; break;
            case 9: c.rob().at(4).state.store(OpState::Waits); break;  // for another unit, at its owner
            // A member behind the first unfinished one waits. That one is short work, so nothing is
            // to be gained yet.
            case 10: c.rob().at(5).state.store(OpState::Waits); expected = D::Complete; break;
        }
        const bool partial = kind && kind != 6 && kind != 10;
        bool ok = wblat::decide(c,0) == expected && wblat::send_end == (partial ? 4 : 3);
        ok &= partial ? w.serve("ABCD",4) : w.serve("ABC",3);
        c.rob().at(5).state.store(OpState::Done);
        ok &= w.serve("",partial ? 4 : 3);
        c.rob().at(4).state.store(OpState::Done);
        ok &= w.serve(partial ? "EF" : "DEF",6);
        check(ok, "complete groups and cut", kind);
    }
}
static void singleton() {
    using namespace wblat;
    Wire wire;
    auto& c = wire.c;
    Thread row;
    Binding bind(&row);
    bool ok = true;
    for (unsigned i = 0; i <= kRobWindow; ++i) {
        {
            GroupScope group(c, true);
            add(c, "R", false);
            auto& op = c.rob().at(i);
            op.wb_owners_hi = 2;
            if (i & 1) op.wb_class = Heavy;
        }
        auto& op = c.rob().at(i);
        const auto& tail = op.wb_group;
        ok &= op.wb_group_valid && group_end(op, i) == i + 1 &&
              tail.owners[0] == 1 && tail.owners[1] == 2 &&
              tail.slow == ((i & 1) ? uint64_t{1} << (i & 63) : 0);
        ok &= decide(c, 0) == Decision::Empty && send_end == i && !partial_reason;
        ok &= decide(c, 1) == Decision::Single && send_end == i;
        op.state.store(OpState::Done, std::memory_order_release);
        ok &= wire.serve("R", i + 1);
    }
    ok &= row.counters[Groups] == kRobWindow + 1 && row.counters[Requests] == kRobWindow + 1 &&
          row.counters[Scanned] == kRobWindow + 1;
    check(ok, "singleton owner masks, staged data and ring reuse", kRobWindow + 1);
}
static void windows() {
    // A short group holds at the hole. At capacity the IO must release
    // the acquired prefix to reopen admission, without crossing the hole.
    for (unsigned count : {kRobWindow - 1, kRobWindow}) {
        Wire w;
        for (unsigned window = 0; window < 2; ++window) {
            auto& c = w.c;
            std::string prefix, rest;
            const auto base = c.rob().dispatch_id();
            {
                wblat::GroupScope group(c, true);
                for (unsigned i = 0; i < count; ++i) {
                    auto reply = ":" + std::to_string(base+i) + "\r\n";
                    (i < 17 ? prefix : rest) += reply;
                    add(c, reply, i != 17);
                }
            }
            const bool full = count == kRobWindow;
            assert(c.rob().full() == full);
            bool ok = full ? w.serve(prefix, base+17) : w.serve("", base);
            ok &= w.serve("", full ? base+17 : base);
            c.rob().at(base+17).state.store(OpState::Done, std::memory_order_release);
            ok &= w.serve(full ? rest : prefix + rest, base+count);
            check(ok, full ? "p128 full window" : "one free slot holds", window);
        }
    }
}
static void exec_wait() {
    for (unsigned prefix : {0u, 1u}) {
        Client c(-1), peer(-1);
        PassRequests pass;
        pass_requests_local = &pass;
        add(peer, "B");
        pass.dispatched(peer, 0, 1);
        if (prefix) add(c, "A");
        add(c, "C", false);
        pass.dispatched(c, 0, prefix + 1);
        auto& op = c.rob().at(prefix);
        op.state.store(OpState::Waits);
        wblat::decide(c, 0);
        bool ok = pass.under_way == prefix + 2;  // another kind of slow command
        c.barrier_acquire(BarrierOwner::Exec);
        op.state.store(OpState::Free);
        wblat::decide(c, 0);
        ok &= pass.under_way == prefix + 2;
        op.state.store(OpState::Waits);
        if (prefix) {
            auto& earlier = c.rob().at(0);
            earlier.state.store(OpState::Waits);
            wblat::decide(c, 0);
            ok &= pass.under_way == prefix + 2;
            earlier.state.store(OpState::Done);
        }
        for (unsigned i = 0; i < 2; ++i) {
            wblat::decide(c, 0);
            ok &= pass.under_way == 1 && !c.under_way() && peer.under_way() == 1;
        }
        pass.answered(c, 1);
        ok &= pass.under_way == 1;
        pass_requests_local = nullptr;
        check(ok, "only a final wait under the EXEC barrier leaves the parser allowance", prefix);
    }
}
static void gate() {
    Client c(-1);
    PassRequests pass;
    pass_requests_local = &pass;
    c.commit_read(3);
    const auto one = [&](uint32_t limit) {
        wblat::GroupScope group(c, true);
        PassVisit visit(c, kRobWindow-c.rob().in_flight());
        assert(visit.limit == limit);
        add(c, "+ok\r\n");
        c.advance_parse(1);
    };
    one(3);
    c.commit_read(1);
    one(3);
    one(3);
    one(4);
    pass_requests_local = nullptr;
    bool ok = true;
    for (unsigned id = 0; id < 4; ++id)
        ok &= wblat::group_end(c.rob().at(id),id) == (id < 3 ? 3 : 4);
    check(ok, "one gate across passes plus later arrival", c.rob().at(0).wb_group_end);
}
static void pushes() {
    Wire w;
    auto& c = w.c;
    { wblat::GroupScope group(c, true); add(c, "+A\r\n"); add(c, "+B\r\n", false); }
    c.rob().at(1).state.store(OpState::AofWait);
    assert(w.wb.defer_oob(c, ">0\r\n", 4));
    bool ok = w.serve("", 0) && w.wb.deferred_output_bytes(c) == 4;
    c.rob().at(1).state.store(OpState::Done);
    ok &= w.serve("+A\r\n+B\r\n>0\r\n", 2);
    check(ok, "durability and push order", c.rob().flush_id());
    for (unsigned variant=0; variant<5; ++variant) {
        Wire p;
        auto& client=p.c;
        add(client, "", false);
        client.set_blocked(true);
        client.barrier_acquire(BarrierOwner::Blocking);
        if (variant==1) add(client, "x");
        if (variant==2) client.rob().at(0).state.store(OpState::Done);
        if (variant==3) client.rob().at(0).state.store(OpState::AofWait);
        if (variant==4) client.fill_buf().append("partial",7);
        const auto deferred=p.wb.defer_oob(client,">0\r\n",4);
        // What is staged already (4) consists of whole replies, and the frame goes behind them.
        check(deferred == (variant!=0 && variant!=4), "a frame passes only a command that waits", variant);
    }
}
static void overflow() {
    wblat::Thread row;
    row.threads=&row; row.nthreads=1;
    wblat::Binding bind(&row);
    constexpr unsigned count=ReadyMask::kSlots+1;
    std::vector<std::unique_ptr<Client>> clients;
    for (unsigned i=0; i<count; ++i) {
        auto& c=*clients.emplace_back(std::make_unique<Client>(-1));
        if (i<ReadyMask::kSlots) c.set_wb_slot(i);
        row.attach(c,ReadyMask::kSlots);
        wblat::GroupScope group(c,true);
        add(c,"A",false); add(c,"B",false);
    }
    assert(row.overflow.size()==1);
    unsigned releases=0;
    for (auto& p : clients) {
        auto& c=*p;
        row.begin_visit(c);
        assert(!ready(c));
        row.end_visit(c);
        row.hold(c);
        c.rob().at(0).state.store(OpState::Done);
        assert(row.news(c,wblat::CompletionNews));
        row.wake(c);
        row.begin_visit(c);
        assert(!ready(c) && wblat::send_end == 0);
        row.end_visit(c);
        row.hold(c);
        c.rob().at(1).state.store(OpState::Done);
        assert(row.news(c,wblat::CompletionNews));
        row.wake(c);
        row.begin_visit(c);
        if (ready(c) && wblat::send_end==2) ++releases;
        row.end_visit(c);
        row.detach(c);
    }
    check(releases==count && !row.dormant && row.overflow.empty(),"releases including overflow",releases);
}
// On a loaded worker finished batches wait for those that were under way behind them, and for
// nothing that arrives later. Otherwise, or if the next batch is long, they go at once.
static void joined() {
    enum Case { Loaded, Idle, LongNext, Staged, Cases };
    for (unsigned kind = 0; kind != Cases; ++kind) {
        Wire w;
        auto& c = w.c;
        wblat::Thread row;
        row.threads = &row;
        row.nthreads = 1;
        row.notify = [](void*, Client*) {};
        wblat::Binding bind(&row);
        c.set_wb_slot(0);
        row.attach(c, ReadyMask::kSlots);
        for (unsigned i = 0; i + (kind == Idle) < rounds::width; ++i) row.pass(i + 1);
        { wblat::GroupScope g(c,true); add(c,"A"); }
        {
            wblat::GroupScope g(c,true);
            add(c,"B",false); add(c,"C",false);
            if (kind == LongNext) c.rob().at(2).wb_class = wblat::Heavy;
        }
        if (kind == Staged) c.fill_buf().append("+", 1);
        bool ok = true;
        if (kind != Loaded) {
            ok &= w.serve(kind == Staged ? "+A" : "A", 1);
            check(ok, "a finished batch goes at once", kind);
            continue;
        }
        ok &= w.serve("", 0);
        c.rob().at(1).state.store(OpState::Done);
        ok &= w.serve("", 0);
        row.begin_visit(c);
        ok &= !ready(c);
        row.end_visit(c);
        row.hold(c);
        ok &= row.waiting[0].hole == 2 && row.waiting[0].target == 2;
        { wblat::GroupScope g(c,true); add(c,"D"); add(c,"E",false); }
        ok &= !row.news(c, wblat::CompletionNews);
        c.rob().at(2).state.store(OpState::Done);
        ok &= row.news(c, wblat::CompletionNews);
        row.wake(c);
        ok &= w.serve("ABC", 3);
        ok &= w.serve("", 3);
        c.rob().at(4).state.store(OpState::Done);
        ok &= w.serve("DE", 5);
        check(ok, "finished batches wait for what was under way", kind);
        row.detach(c);
    }
}
int main() {
    g_ring_epoll_mode = true;
    joined();
    delayed();
    cuts();
    singleton();
    windows();
    exec_wait();
    gate();
    pushes();
    overflow();
    return errors != 0;
}
