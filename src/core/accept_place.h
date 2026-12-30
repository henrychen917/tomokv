// Cold admission only. The listener selected by the kernel is a hint.
#pragma once
#include <array>
#include <cstdint>
#include <mutex>

namespace tomo::accept_place {
// A new connection goes to the worker with the least work, by the measure that the balancer moves by (pull.h,
// burdens()), so that the balancer does not have to move it on. Work is counted in connections: each one that a worker
// serves or is about to serve counts as an average one, for nobody knows yet what a new one will ask for; and the owner
// work that a worker has more than the one with the least counts as so many connections as would take that time, as
// far as it lasts: a connection stays where it was placed, so what one long command did is no reason.
// Without a load, and with an even one, that is the plain number of connections.
//
// A connection has a home: the worker on whose core its packets arrive. Anywhere else the kernel handles it on two cores,
// and a request costs about a quarter more (SET of 256 bytes at depth 1 over a network card: 14,100 cycles at home,
// 17,900 on another core of the same L3). The larger part of the harm is not in that number, and no counter of ours shows
// it: away from home every request waits in two queues instead of one, first for the home core to get to its
// packets, then for the pass of the worker that serves it. So add up who waits longer for a new connection. At home:
// the home worker's others and the new one itself, behind the home worker's work (home + home). Away: the others
// there and the new one, behind that worker's work, and the new one at home as well (least + least + home). Home is the
// better place unless it has more than twice the work. What a connection costs more away from home only adds to that.
// While a worker has nothing, the next one always goes there: few connections spread over all.
constexpr bool stays_home(double home, double least) { return home <= 2 * least; }

// A worker installs one fresh client at a time. Its ordinary client_count
// starts including that client inside adopt_client, before epoll/first read
// can finish or close it. Until landing, use the count on entry plus the
// reservation, never both the new client and its reservation. No mutex spans
// registration, a handshake, allocation, publication to a peer, or receive.
template<class Server, unsigned Workers>
struct Book {
    inline static std::mutex mutex;
    struct Landing;
    inline static std::array<const Landing*, Workers> installing{};

    static uint64_t load(Server& srv, unsigned tid) {
        const auto* current = installing[tid];
        const uint32_t live = current && current->server == &srv
            ? current->before : srv.thread(tid).client_count();
        return uint64_t(live) + srv.accept_inflight(tid);
    }

    struct Landing {
        Server* server;
        unsigned tid;
        uint32_t before;
        Landing(Server* srv, unsigned target) : server(srv), tid(target) {
            if (!server) return;
            std::lock_guard guard(mutex);
            before = server->thread(tid).client_count();
            installing[tid] = this;
        }
        ~Landing() {
            if (!server) return;
            std::lock_guard guard(mutex);
            installing[tid] = nullptr;
            server->accept_handoff_landed(tid);
        }
        Landing(const Landing&) = delete;
        Landing& operator=(const Landing&) = delete;
    };
};
}  // namespace tomo::accept_place
