// Drive real ROB retirement, the segment queue and the IO completion and
// close callbacks. Values own precisely n bytes. No spare tail is readable.
#include "src/net/wb.h"
#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

namespace tomo {
void multi_session_destroy(MultiSession*) {}
}
using namespace tomo;
static unsigned errors;
static void check(bool ok, const char* what, size_t n) {
    printf("%s %s %zu\n", ok ? "PASS" : "FAIL", what, n);
    errors += !ok;
}

struct Batch {
    Ring ring;
    Client c{-1};
    WbEngine wb;
    LoopSignals signals{};
    std::atomic<uint8_t> armed{0};
    uint32_t now = 17;
    std::string expected;
    std::vector<std::unique_ptr<char[]>> values;
    size_t released = 0;
    Batch() {
        wb.bind(&ring, this, [](void* p, int32_t id, const char* data) {
            auto& b = *static_cast<Batch*>(p);
            assert(id >= 0 && unsigned(id) == b.released && data == b.values.at(id).get());
            ++b.released;
        }, this, [](void*, Client&, Op&) {}, &armed, this, [](void*,Client&){return false;},
        &now, &signals);
        wb.bind_plain_hold([](void*,Client&){});
    }
    void add(unsigned n, bool loan = true) {
        auto* op = c.rob().acquire<true>();
        assert(op);
        c.rob().publish();
        std::string value(n, char(values.size()));
        if (n) value.back() = char(0xff);
        const std::string header = "$" + std::to_string(n) + "\r\n";
        expected += header + value + "\r\n";
        if (loan && n) {
            reply_bulk_header(op->sink(), n);
            op->zc_shard = values.size();
            auto data = std::make_unique<char[]>(n);
            std::memcpy(data.get(), value.data(), n);
            op->zc_ptr = data.get();
            op->zc_len = n;
            values.push_back(std::move(data));
        } else {
            reply_bulk(op->sink(), Slice(value.data(), n));
        }
        op->state.store(OpState::Done, std::memory_order_release);
    }
    void stage() {
        bool ready = false;
        wb.prepare<false, true>(c, ready);
        assert(ready && !c.output_failed());
    }
    uint32_t submit() {
        bool borrowed;
        uint32_t bytes;
        assert(c.build_segment_iov(borrowed, bytes) && bytes);
        c.set_segmented_send(true);
        c.set_send_requested(bytes);
        c.set_send_inflight(true);
        return bytes;
    }
    std::string prefix(size_t bytes) {
        std::string out;
        for (unsigned i = 0; i < c.send_msg()->msg_iovlen && bytes; ++i) {
            const auto& v = c.send_msg()->msg_iov[i];
            auto take = std::min(v.iov_len, bytes);
            out.append(static_cast<const char*>(v.iov_base), take);
            bytes -= take;
        }
        assert(!bytes);
        return out;
    }
    void complete(int n) { assert(wb.on_send_complete<false>(c,n)); }
    void done() {
        assert(released == values.size() && !c.buffered_output_bytes());
        assert(!c.segments_.owned_);  // blocks and loans
    }
};

static void plain_prefix() {
    Batch b;
    auto& rob = b.c.rob();
    auto& fill = b.c.fill_buf();
    auto* head = rob.acquire<true>();
    head->arm_direct(fill.data(), 4);
    head->sink().append("$1\r\n");
    head->sink().append("x\r\n");
    assert(head->direct_len == 4 && head->reply.size() == 3);
    head->state.store(OpState::Done, std::memory_order_release);
    rob.publish();
    auto* code = rob.acquire<true>();
    reply_ok(code->sink());
    assert(code->reply_code_);
    code->state.store(OpState::Done, std::memory_order_release);
    rob.publish();
    b.expected = "$1\r\nx\r\n+OK\r\n";
    b.add(50, false);
    auto first = b.expected;
    auto* hole = rob.acquire<true>();
    rob.publish();
    b.expected += ":-2147483648\r\n";
    b.add(600, false);  // the fill cursor must stop before growth
    b.add(1280);
    b.add(49, false);
    b.stage();
    assert(rob.flush_id() == 3 && b.wb.stats().direct == 1);
    assert(std::string_view(fill.data(), fill.size()) == first);
    reply_int(hole->sink(), INT32_MIN);
    assert(hole->reply_code_);
    hole->state.store(OpState::Done, std::memory_order_release);
    b.stage();
    auto bytes = b.submit();
    assert(b.prefix(bytes) == b.expected && b.wb.stats().retired == 7);
    b.complete(bytes);
    b.done();
    puts("PASS direct spill, coded and byte prefix, hole, growth and loan");
}

static void window() {
    Batch b;
    for (unsigned i = 0; i < kRobWindow; ++i) b.add(1280);
    b.stage();
    // Uncapped adapter isolates staging from the production vector window.
    iovec v[3*kRobWindow];
    bool loan;
    uint32_t total;
    unsigned count = b.c.segments_.build_iov(v, std::size(v), UINT32_MAX, loan, total);
    assert(loan && total == b.expected.size());
    std::string wire;
    for (unsigned i=0; i<count; ++i) wire.append(static_cast<char*>(v[i].iov_base), v[i].iov_len);
    assert(wire == b.expected);
    check(count == 2*kRobWindow + 1, "header and loan pairs plus terminal CRLF", count);
    bool packed = true;
    for (unsigned i=0; i<kRobWindow; ++i) {
        auto& h = v[i*2];
        auto& value = v[i*2+1];
        packed &= value.iov_base == b.values[i].get() && value.iov_len == 1280;
        if (i) packed &= h.iov_base == static_cast<char*>(v[i*2-2].iov_base)+v[i*2-2].iov_len;
    }
    check(packed, "headers contiguous in one block", kRobWindow);
    int fd[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM|SOCK_NONBLOCK, 0, fd));
    std::string received;
    unsigned sends = 0;
    while (b.c.has_pending_segments()) {
        auto bytes = b.submit();
        auto n = sendmsg(fd[0], b.c.send_msg(), MSG_NOSIGNAL);
        assert(n > 0 && n <= bytes);
        ++sends;
        b.complete(n);
        size_t old = received.size();
        received.resize(old+n);
        assert(recv(fd[1], received.data()+old, n, MSG_WAITALL) == n);
    }
    check(sends == 1, "one eligible send for 64 raw loans", sends);
    assert(received == b.expected);
    close(fd[0]); close(fd[1]);
    b.done();
}

static void mixed() {
    Batch b;
    b.add(1);
    b.stage();
    const uint32_t first = b.submit();
    auto old = b.expected;
    for (unsigned size : {0u, 1u, 63u, 1024u, 1280u, 1536u, 1792u, 2048u, 65536u, 1u<<20}) {
        b.add(size, false);
        b.add(size);
    }
    b.stage();
    assert(b.prefix(first) == old);
    b.complete(-EAGAIN);
    std::string out;
    unsigned turn = 0;
    while (b.c.has_pending_segments()) {
        const auto n = b.submit();
        uint32_t take = std::min(n, (turn++ < 24 ? 1u : 8191u));
        out += b.prefix(take);
        b.complete(take);
        assert(b.c.buffered_output_bytes() == b.expected.size()-out.size());
    }
    check(out == b.expected, "mixed bytes 0 through 1 MiB", out.size());
    b.done();
}

static void mid_close(int at) {
    Batch b;
    for (unsigned i = 0; i < kRobWindow; ++i) b.add(1536);
    b.stage();
    auto bytes = b.submit();
    auto old = b.prefix(bytes);
    b.add(1u<<20);
    b.stage();
    b.wb.teardown(b.c);
    assert(b.released == 0 && b.prefix(bytes) == old);
    b.wb.on_dead_send_complete(b.c, at);
    b.wb.teardown(b.c);
    b.done();
}

static void epoll_and_growth() {
    int fds[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM|SOCK_NONBLOCK, 0, fds));
    Batch b;
    b.c.replace_fd(fds[0]);
    for (unsigned i=0; i<kRobWindow; ++i) b.add(1280);
    b.stage();
    assert(b.wb.pump<true>(b.c));
    assert(b.wb.stats().sends_submitted == 1 && !b.c.has_external_iov());
    std::string wire(b.expected.size(), '?');
    assert(recv(fds[1], wire.data(), wire.size(), MSG_WAITALL) == ssize_t(wire.size()));
    assert(wire == b.expected);
    b.done();
    close(fds[0]);
    close(fds[1]);

    // Staging more frames after a partially sent delimiter may extend the
    // descriptor. An already submitted length must never change with it.
    Batch grow;
    grow.add(10);
    grow.stage();
    auto n = grow.submit();
    auto prefix = grow.prefix(n-1);
    grow.complete(n-1);
    assert(grow.submit() == 1);
    for (unsigned group=0; group<3; ++group) {
        for (unsigned i=0; i<kRobWindow; ++i) grow.add(1024);
        grow.stage();
    }
    assert(grow.c.send_msg()->msg_iov[0].iov_len == 1 && grow.prefix(1) == "\n");
    prefix += grow.prefix(1);
    grow.complete(1);
    while (grow.c.has_pending_segments()) {
        auto bytes = grow.submit();
        prefix += grow.prefix(bytes);
        grow.complete(bytes);
    }
    assert(prefix == grow.expected);
    grow.done();
    puts("PASS epoll, partial delimiter and in-flight block growth");
}

static void failure_and_rollback() {
    SegmentQueue<8> q;
    output_limit::storage.give(std::exchange(output_limit::credit.spare, 0));
    const auto before = output_limit::outstanding();
    const auto capacity = output_limit::storage.capacity.load();
    output_limit::storage.capacity = before;
    // Frames for a long run of loans are more than a page. (The first small block of an empty queue
    // is a buffer that the connection works in: it has room in any case.)
    assert(!q.append_loan_header("$1\r\n",4,nullptr,0,output_limit::kWorkingBuffer,true));
    assert(q.empty() && !q.allocated_bytes());
    output_limit::storage.capacity = capacity;
    auto add = [&](bool join, int shard) {
        assert(q.append_loan_header("$1\r\n",4,nullptr,0,1,join));
        assert(q.append_borrow("x",1,shard));
        assert(q.append_loan_crlf());
    };
    add(true, 0);
    auto keep = q.size();
    auto charge = q.allocated_bytes();
    add(false, 1);
    assert(q.truncate(keep, [](int s, const char*) { assert(s==1); }) == 7);
    assert(q.byte_size() == 7 && q.allocated_bytes() == charge);
    add(true, 2);
    // The frame block is shared. The second lent value counts by itself: one byte.
    assert(q.allocated_bytes() == charge + 1 && q.size()==5);
    q.release_all([](int s, const char*) { assert(!s || s==2); });
    assert(output_limit::outstanding() == before && q.allocated_bytes() <= q.retained_metadata_bytes());
    puts("PASS allocation denial, suppressed suffix and shared block credit");
}

// Every byte frontier in H|xy|T, every next window and every possible
// positive completion. Retry and close from each in-flight prefix too.
static void send_frontiers() {
    for (unsigned off = 0; off < 4; ++off)
        for (unsigned cap = 1; cap <= 4; ++cap)
            for (int n = -1; n <= int(std::min(cap, 4-off)); ++n) {
                Batch b;
                b.values.push_back(std::make_unique<char[]>(2));
                std::memcpy(b.values[0].get(), "xy", 2);
                b.c.append_static_segment("H", 1);
                assert(b.c.append_borrow_segment(b.values[0].get(), 2, 0));
                b.c.append_static_segment("T", 1);
                if (off) {
                    b.submit();
                    b.complete(off);
                }
                bool loan;
                uint32_t bytes;
                assert(b.c.build_segment_iov(loan, bytes, cap));
                assert(bytes == std::min(cap, 4-off) && b.prefix(bytes) == std::string("HxyT").substr(off,bytes));
                b.c.set_segmented_send(true);
                b.c.set_send_requested(bytes);
                b.c.set_send_inflight(true);
                if (!n) {
                    b.wb.teardown(b.c);
                    assert(b.released == (off >= 3));
                    b.wb.on_dead_send_complete(b.c, -ECANCELED);
                } else {
                    b.complete(n < 0 ? -EAGAIN : n);
                    const auto end = off + std::max(n, 0);
                    assert(b.released == (end >= 3));
                    assert(b.c.segment_bytes() == 4-end);
                    if (end < 4) assert(b.prefix(b.submit()) == std::string("HxyT").substr(end));
                    if (end < 4) b.complete(4-end);
                }
                b.done();
            }
    puts("PASS every cut, completion, retry and close frontier through a loan");
}

static void send_turns() {
    Batch b, peer;
    SendTurn t;
    for (auto page : {4096u, 16384u, 65536u, 0u, UINT32_MAX}) {
        t = {};
        t.start(page);
        const unsigned unit = page && page != UINT32_MAX ? page : 1;
        const auto first = rounds::width * unit;
        assert(t.bytes == first && t.begin(b.c, 1) == unit);
        assert(t.begin(peer.c, 2) == first);
        t.finish(peer.c, first, 3);
        t.finish(b.c, unit, 3);
        assert(t.begin(b.c, 4) == first);
        t.finish(b.c, first, 5);
        assert(t.bytes == 2 * first);
        t.begin(b.c, 6);
        t.finish(b.c, 1, 100);
        t.begin(b.c, 100);
        t.finish(b.c, 2 * first, 99);
        assert(t.bytes == 2 * first);
        t.begin(b.c, 101);
        t.finish(b.c, 2 * first, 101 + 4 * rounds::width);
        assert(t.bytes == first);
        assert(t.begin(b.c, 999) == first);
        t.forget(b.c);
        assert(t.begin(peer.c, 1000) == first);
        t.finish(peer.c, first, 1001);
        assert(t.bytes == first * 2);
    }
    // Nonblocking, always writable. There will be no EPOLLOUT edge.
    for (bool loan : {false, true}) {
        int fd[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM|SOCK_NONBLOCK, 0, fd));
        Batch batch;
        batch.c.replace_fd(fd[0]);
        batch.wb.bind_send_turn([](void*, Client& client) {
            assert(!client.serve_pending());
            client.set_serve_pending(true);
        });
        batch.wb.turn_.start(1);
        batch.add(3 * rounds::width, loan);
        batch.stage();
        std::string wire;
        unsigned turns = 0;
        while (batch.c.buffered_output_bytes()) {
            const auto cap = batch.wb.turn_.bytes;
            const auto before = batch.wb.stats().sends_submitted;
            assert(batch.wb.pump<true>(batch.c));
            assert(batch.wb.stats().sends_submitted == before + 1);
            assert(batch.c.send_requested() <= cap);
            std::string part(batch.c.send_requested(), '?');
            assert(recv(fd[1], part.data(), part.size(), MSG_WAITALL) == ssize_t(part.size()));
            wire += part;
            assert(batch.c.serve_pending() == !!batch.c.buffered_output_bytes());
            batch.c.set_serve_pending(false);
            ++turns;
        }
        assert(turns > 1 && wire == batch.expected);
        batch.done();
        close(fd[0]); close(fd[1]);
    }
    puts("PASS measured send turns and epoll requeue with no edge");
}

int main() {
    send_frontiers();
    send_turns();
    plain_prefix();
    window();
    mixed();
    for (int r : {-ECANCELED, -EPIPE, 0, 1, 7, 8, 1542, 1543, 1544, 1545, 1546, 4097})
        mid_close(r);
    puts("PASS 12 close frontiers, one release per loan");
    epoll_and_growth();
    failure_and_rollback();
    return errors != 0;
}
