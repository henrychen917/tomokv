// Exercise the grouped and secondary paths independently. A send of older
// staging is allowed, but its size must never select the ROB cut.
#include "src/core/wb_rule.h"
#include <cassert>
#include <sys/socket.h>
#include <unistd.h>
using namespace tomo;
void tomo::multi_session_destroy(MultiSession* p) { assert(!p); }

static unsigned failures, escapes[3];
static void check(Client& c, const char* label, unsigned policy, unsigned small = kRobWindow,
                  bool busy = false) {
    wb_rule::Reason why{};
    const bool held = wb_rule::defer(c, &why);
    const bool bytes = why == wb_rule::Reason::Large || why == wb_rule::Reason::Units;
    escapes[policy] += bytes;
    const bool cut = policy == 2 && !held && wblat::send_end == c.rob().dispatch_id() - 1;
    const bool ok = !bytes && (!busy || cut);
    std::printf("%s %s policy=%u byte=%u held=%u prefix=%u\n",
                ok ? "PASS" : "FAIL", label, policy, bytes, held, cut);
    failures += !ok;
}
static void group(Client& c, const std::vector<unsigned>& sizes, unsigned tail = 1) {
    wblat::GroupScope group(c, true);
    for (unsigned i = 0; i < sizes.size() + tail; ++i) {
        auto* op = c.rob().acquire<false>();
        assert(op);
        wblat::prepare(*op);
        op->wb_class = wblat::Read;
        op->wb_owners_lo = 1;
        if (i < sizes.size()) op->sink().append(std::string(sizes[i], 'a'+i).data(), sizes[i]);
        c.rob().publish();
        op->state.store(i < sizes.size() ? OpState::Done : OpState::Issued);
    }
}
static void partial() {
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair));
    int room = 0;
    socklen_t len = sizeof room;
    assert(!getsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &room, &len) && room > 0);
    std::string sent(2 * room, 's'), received(sent.size(), '?');
    Client c(pair[0]);
    group(c, {5});
    c.append_static_segment(sent.data(), sent.size());
    unsigned total = 0;
    while (c.has_pending_segments()) {
        bool loan;
        uint32_t bytes;
        assert(c.build_segment_iov(loan, bytes) && !loan);
        auto n = sendmsg(pair[0], c.send_msg(), MSG_NOSIGNAL);
        assert(n > 0);
        c.consume_segments(n, [](int, const char*) { std::abort(); });
        if (!total) {
            assert(n < bytes && c.buffered_output_bytes() >= 512);
            check(c, "short-write", 2);
        }
        for (auto left = n; left;) {
            auto got = recv(pair[1], received.data() + total, left, 0);
            assert(got > 0);
            total += got;
            left -= got;
        }
    }
    assert(received == sent);
    close(pair[0]);
    close(pair[1]);
}
int main() {
    wblat::Thread row;
    wblat::Binding binding(&row);
    {
        constexpr unsigned policy = 2;
        for (unsigned size : {16383u, 16384u, 16385u}) {
            Client c(-1);
            group(c, {size});
            check(c, std::to_string(size).c_str(), policy);
        }
        for (unsigned staged : {511u, 512u}) {
            Client c(-1);
            group(c, {5});
            c.fill_buf().append(std::string(staged, 's').data(), staged);
            check(c, std::to_string(staged).c_str(), policy);
        }
        Client many(-1), mixed(-1), units(-1);
        group(many, std::vector<unsigned>(16, 1126));
        group(mixed, {5, 8192, 71, 8192});
        group(units, std::vector<unsigned>(8, 71), 12);
        check(many, "16x1.1KiB", policy);
        check(mixed, "mixed", policy);
        check(units, "units", policy, 0);
    }
    partial();
    Client busy(-1);
    group(busy, {5});
    row.busy[0] = 1;
    check(busy, "long-owner", 2, kRobWindow, true);
    std::printf("byte releases W2=%u W1=%u W0=%u failures=%u\n",
                escapes[2], escapes[1], escapes[0], failures);
    return failures != 0;
}
