#pragma once
// A scripted world for the production balancer (src/core/pull.h): the caller says which worker passes when and how
// much owner work the pass holds. Virtual clock, no sockets. Every worker owns two shards, `id` and `id + n`: work
// in both can be shared out, work in one cannot.
#include "src/core/pull.h"
#include <cassert>
#include <numeric>
namespace tomo::pull_test {
using namespace pull;
static constexpr uint64_t ms = shard_seal::Board::kTickNs;

struct World {
    uint64_t time = ms, epoch = 0, shape = 0, dt = ms/10, held = 0;
    unsigned n;
    Controller ctl;
    std::vector<Snapshot> s;
    std::vector<unsigned> owner_of, bells;
    std::vector<uint64_t> commands;  // per shard, as a shard counts them
    std::vector<Proposal> attempts;
    bool refuse = false;
    // With connections (client-lb 1): each worker serves four at first, and each sends 16 commands in a pass of
    // its worker. Identities start at 1.
    struct Line { uint64_t commands = 0; unsigned at = 0; };
    std::vector<Line> lines;
    std::vector<uint64_t> read_in;
    std::vector<uint64_t> landed;  // the connections of the last bundle that was begun
    explicit World(unsigned workers, bool clients = false)
        : n(workers), ctl(workers,2*workers,clients), s(workers), owner_of(2*workers), bells(workers),
          commands(2*workers), read_in(workers) {
        for (unsigned j=0; j<2*n; ++j) owner_of[j] = j%n;
        for (auto& v : s) v.shards.resize(2*n);
        if (clients) for (unsigned c=0; c<4*n; ++c) lines.push_back({0,c%n});
    }
    uint64_t parsed(unsigned id) const { return read_in[id]; }
    uint64_t connections(unsigned id) const {
        return uint64_t(std::count_if(lines.begin(),lines.end(),[&](const Line& l) { return l.at == id; }));
    }
    void census(unsigned id, std::vector<Census>& out) const {
        out.clear();
        for (unsigned c=0; c<lines.size(); ++c)
            if (lines[c].at == id) out.push_back({uint64_t(c)+1,lines[c].commands});
    }
    // The taker begins the move. Here it is over at once: the connections are between two batches.
    bool install_clients(const Proposal& p, const Connections& bid) {
        assert(ctl.current(p,*this) && p.count && p.count == bid.count && p.client == bid.order.front().id &&
               p.gain>=2*p.price && p.allowance);
        attempts.push_back(p);
        if (refuse) return false;
        ctl.begin(p,++epoch,held);
        landed.clear();
        for (unsigned k=0; k<p.count; ++k) {
            lines[bid.order[k].id-1].at = p.to;
            landed.push_back(bid.order[k].id);
        }
        ++s[p.from].route;
        ++s[p.to].route;
        ctl.finish(epoch,true,time+dt);
        return true;
    }
    uint64_t topology() const { return shape; }
    uint64_t route(unsigned id) const { return s[id].route; }
    unsigned owner(unsigned sid) const { return owner_of[sid]; }
    uint64_t clock() const { return time; }
    bool parked(unsigned id) const { return s[id].idle || !s[id].passes; }
    uint64_t begun(unsigned sid) const { return commands[sid]; }
    void wake(unsigned id) { ++bells[id]; }
    void control(unsigned, uint64_t) {}
    bool install(const Proposal& p) {
        assert(ctl.current(p,*this) && p.gain>=2*p.price && p.price);
        attempts.push_back(p);
        if (refuse) return false;
        ctl.begin(p,++epoch,held);
        return true;
    }
    // The move ends: it was sealed for one step and held up four commands for that long.
    void finish(bool moved) {
        auto p = attempts.back();
        if (moved) {
            owner_of[p.sid] = p.to;
            ++s[p.from].route;
            ++s[p.to].route;
        }
        held += 4*dt;
        ctl.finish(epoch,moved,time+dt,held,time);
    }
    // One pass of `dt` with `dt/divisor` of owner work: in the given shard, else in both of its own alike. A
    // command takes 100 ns.
    void demand(unsigned id, unsigned divisor, unsigned sid = UINT32_MAX) {
        auto& v = s[id];
        unsigned mine = 0;
        for (unsigned j=0; j<2*n; ++j) mine += owner_of[j] == id && (sid == UINT32_MAX || j == sid);
        const uint64_t work = mine ? dt/divisor : 0;
        v.stamp = time;
        v.idle = false;
        v.last_pass = dt;
        v.owner_ns += work;
        v.owner_exact += work;
        v.io_ns += dt-work;
        for (unsigned j=0; j<2*n; ++j) {
            if (owner_of[j] != id || (sid != UINT32_MAX && j != sid)) continue;
            v.shards[j].exact += work/mine;
            commands[j] += work/mine/100;
            v.starts += work/mine/100;
        }
        for (auto& l : lines)
            if (l.at == id) {
                l.commands += 16;
                read_in[id] += 16;
            }
        ++v.passes;
        ctl.pass(*this,id,v);
    }
    void idle(unsigned id, bool service = true) {
        auto& v = s[id];
        if (!v.idle) ++v.generation;
        v.idle_ns += time-v.stamp;
        v.stamp = time;
        v.idle = true;
        ctl.pass(*this,id,v);
        if (service) ctl.idle(*this,id,v);
    }
};

} // namespace tomo::pull_test
