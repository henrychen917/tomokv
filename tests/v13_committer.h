#pragma once
// OS threads that open and close commits on request. A commit belongs to the thread that opened
// it, so overlapping commits need threads of their own. Include after `Server` and `require`.
#include <atomic>
#include <thread>
#include <utility>

namespace {
class Committer {
public:
    explicit Committer(Server& server) : s(server), thread([this] { serve(); }) {}
    ~Committer() {
        if (ticket) close();
        tell(Order::End);
        thread.join();
    }
    void open() {
        require(!ticket, "one commit at a time");
        tell(Order::Open);
    }
    void close() {
        require(ticket, "a commit is open");
        tell(Order::Close);
        ++closed;
    }
    uint64_t ticket = 0;  // of the open commit
    unsigned closed = 0;

private:
    enum class Order { None, Open, Close, End };
    void tell(Order what) {
        order.store(what, std::memory_order_release);
        while (order.load(std::memory_order_acquire) != Order::None) std::this_thread::yield();
    }
    void serve() {
        for (;;) {
            const Order what = order.load(std::memory_order_acquire);
            if (what == Order::None) {
                std::this_thread::yield();
                continue;
            }
            if (what == Order::Open) ticket = s.atomic_commit_reserve();
            if (what == Order::Close) {
                s.atomic_commit_publish();
                ticket = 0;
            }
            order.store(Order::None, std::memory_order_release);
            if (what == Order::End) return;
        }
    }
    Server& s;
    std::atomic<Order> order{Order::None};
    std::thread thread;
};

// While this exists there is no moment without an open commit.
struct Overlap {
    Committer a, b;
    Committer *has = &a, *next = &b;
    explicit Overlap(Server& s) : a(s), b(s) { has->open(); }
    void hand_over() {
        next->open();
        has->close();
        std::swap(has, next);
    }
    unsigned commits() const { return a.closed + b.closed; }
};
}  // namespace
