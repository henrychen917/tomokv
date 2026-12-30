// A wait inside a command (SAVE, the start of a log rewrite) takes the messages that it needs and leaves the
// others in a line. When they are handed out, one can bring a command that waits like that again, and what it
// waits for can stand behind it in the line. It has to be in sight there, and nothing may change its order or
// come twice. The same for the mailbox of epoll.
#include "src/net/uring.h"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace tomo;

namespace {
struct Pair {
    Ring mine, peer;
    explicit Pair(bool epoll) {
        g_ring_epoll_mode = epoll;
        assert(mine.init(32) && peer.init(32));
    }
    void post(std::initializer_list<uint64_t> tags) {
        for (const uint64_t tag : tags) {
            if (g_ring_epoll_mode) {
                assert(peer.msg_to(mine, tag));
                continue;
            }
            auto* s = mine.sqe();
            io_uring_prep_nop(s);
            s->user_data = tag;
        }
        if (!g_ring_epoll_mode) mine.submit_and_wait(static_cast<unsigned>(tags.size()));
    }
    unsigned take(uint64_t wanted) {
        return mine.for_each_cqe_filtered([&](io_uring_cqe* cqe) { return cqe->user_data == wanted; });
    }
};

void run(bool epoll) {
    using Tags = std::vector<uint64_t>;
    Pair ring(epoll);
    Tags seen;
    unsigned found = 0;
    // 1 brings a command that waits for 3, and while it waits 5 and 6 come.
    ring.post({1, 2, 3, 4});
    assert(ring.take(99) == 0);
    assert(epoll || ring.mine.buffered_completion_ready());
    const unsigned handed = ring.mine.for_each_cqe([&](io_uring_cqe* cqe) {
        const uint64_t tag = cqe->user_data;
        seen.push_back(tag);
        if (tag != 1) return;
        found += ring.take(3);
        ring.post({5, 6});
        found += ring.take(5);
    });
    if (epoll) ring.mine.for_each_cqe([&](io_uring_cqe* cqe) { seen.push_back(cqe->user_data); });
    if (found != 2 || seen != Tags{1, 2, 4, 6}) {
        std::printf("FAIL %s: the wait found %u of 2 messages, and the loop was handed", epoll ? "epoll" : "io_uring",
                    found);
        for (const uint64_t tag : seen) std::printf(" %llu", static_cast<unsigned long long>(tag));
        std::printf(" (%u) instead of 1 2 4 6\n", handed);
        std::exit(1);
    }
    assert(ring.mine.for_each_cqe([](io_uring_cqe*) {}) == 0);
    // The same when the command comes straight from the ring and not from the line.
    seen.clear();
    ring.post({1, 2, 3});
    ring.mine.for_each_cqe([&](io_uring_cqe* cqe) {
        seen.push_back(cqe->user_data);
        if (cqe->user_data == 1) found += ring.take(3);
    });
    ring.mine.for_each_cqe([&](io_uring_cqe* cqe) { seen.push_back(cqe->user_data); });
    assert(found == 3 && (seen == Tags{1, 2}));
    std::printf("PASS %s\n", epoll ? "epoll" : "io_uring");
}
}  // namespace

int main() {
    run(true);
    run(false);
}
