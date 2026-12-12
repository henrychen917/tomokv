// Standalone STRICTORDER2 v2 model, including binding amendments N1--N5.
// No server dependencies. Only the IO calls begin/end/arm/cancel for its id;
// any owner may complete, and any fused thread may be the combining steward.
#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

namespace strictorder {
inline void check(bool yes, const char* message) {
    if (!yes) { std::fprintf(stderr, "invariant failed: %s\n", message); std::abort(); }
}
constexpr auto sc = std::memory_order_seq_cst;
constexpr auto acquire = std::memory_order_acquire;
constexpr auto release = std::memory_order_release;
constexpr auto relaxed = std::memory_order_relaxed;
constexpr uint64_t idle = UINT64_MAX;

struct Stats {
    uint64_t passes=0, pass_ns=0, pass_cpu_ns=0, max_pass_ns=0, advances=0, kicks=0;
    uint64_t cas_failures=0, rings=0, deferred=0, max_combined=0, ring_overflows=0;
};
using ClockFn = uint64_t (*)();
using WakeFn = void (*)(void*, unsigned);
inline void cas_max(std::atomic<uint64_t>& x, uint64_t value, Stats* stats=nullptr) {
    uint64_t old=x.load(relaxed);
    while (old<value && !x.compare_exchange_weak(old,value,sc,relaxed))
        if (stats) ++stats->cas_failures;
}

// Consecutive tickets deliberately share a line. The cold overflow set permits
// a stalled prefix to outlive a ring revolution, without overwriting live slots.
// Used for M (2^16) and exact order (2^20). The caller checks every unfinished
// operation against the monotone watermark before actually completing it.
class Prefix {
    struct alignas(64) Line { std::atomic<uint64_t> slot[8]{}; };
    static_assert(sizeof(Line)==64);
    const uint64_t size_, mask_;
    std::unique_ptr<Line[]> ring_;
    std::mutex overflow_mutex_;
    std::set<uint64_t> overflow_;
    std::atomic<bool> has_overflow_{false};
    std::atomic<uint64_t>& at(std::unique_ptr<Line[]>& table,uint64_t t) {
        const auto index=t&mask_; return table[index/8].slot[index%8];
    }
    bool present(uint64_t t) {
        if (at(ring_,t).load(acquire)==t) return true;
        if (!has_overflow_.load(acquire)) return false;
        std::lock_guard guard(overflow_mutex_);
        return overflow_.contains(t);
    }
public:
    alignas(64) std::atomic<uint64_t> sequence{0};
    alignas(64) std::atomic<uint64_t> value{0};
    explicit Prefix(unsigned bits=16) : size_(uint64_t(1)<<bits), mask_(size_-1),
        ring_(new Line[(size_+7)/8]) {
        check(bits>=2 && bits<=20,"prefix ring bits");
    }
    uint64_t reserve(unsigned n=1) { return sequence.fetch_add(n,relaxed)+1; }
    void mark(uint64_t t, Stats& stats) {
        if (t-value.load(acquire)>=size_) {
            std::lock_guard guard(overflow_mutex_);
            overflow_.insert(t); has_overflow_.store(true,release); ++stats.ring_overflows;
        } else {
            at(ring_,t).store(t,release);
        }
    }
    bool advance(Stats& stats) {
        std::atomic_thread_fence(sc);
        uint64_t old=value.load(acquire);
        for (;;) {
            uint64_t next=old;
            while (present(next+1)) ++next;
            if (next==old) {
                const auto latest=value.load(acquire);
                if (latest!=old) { old=latest; continue; }
                return false;
            }
            if (value.compare_exchange_weak(old,next,sc,acquire)) {
                if (has_overflow_.load(acquire)) {
                    std::lock_guard guard(overflow_mutex_);
                    overflow_.erase(overflow_.begin(),overflow_.upper_bound(value.load(acquire)));
                    has_overflow_.store(!overflow_.empty(),release);
                }
                return true;
            }
            ++stats.cas_failures;
        }
    }
    bool publish(uint64_t first, unsigned n, Stats& stats) {
        for (unsigned i=0;i<n;++i) mark(first+i,stats);
        return advance(stats);
    }
};

struct alignas(64) IoLine {
    std::atomic<uint64_t> announce{idle};
    std::atomic<uint32_t> issued[8]{};
    std::atomic<uint64_t> wait_target{0};
    std::atomic<bool> active{false};
};
struct alignas(64) DoneLine { std::atomic<uint32_t> done[8]{}; };
static_assert(sizeof(IoLine)==64 && sizeof(DoneLine)==64);

// A bitset shared by Omega and M park handshakes; callbacks only notify events.
class Waiters {
    std::array<std::atomic<uint64_t>,2> bits_{};
public:
    void set(unsigned id) { bits_[id/64].fetch_or(uint64_t(1)<<(id%64),sc); }
    void clear(unsigned id) { bits_[id/64].fetch_and(~(uint64_t(1)<<(id%64)),sc); }
    bool any() const { return bits_[0].load(sc) || bits_[1].load(sc); }
    bool contains(unsigned id) const { return bits_[id/64].load(sc)&(uint64_t(1)<<(id%64)); }
    template<class F> void each(F f) const {
        for (unsigned word=0;word<2;++word) {
            uint64_t b=bits_[word].load(sc);
            while (b) { unsigned bit=__builtin_ctzll(b); b&=b-1; f(word*64+bit); }
        }
    }
    void ring_all(WakeFn wake, void* arg, Stats& stats) const {
        each([&](unsigned id) { wake(arg,id); ++stats.rings; });
    }
};

class Epoch {
    unsigned count_;
    uint64_t delta_;
    ClockFn clock_;
    ClockFn cpu_clock_;
    WakeFn wake_;
    void* wake_arg_;
public:
    std::unique_ptr<IoLine[]> io;
    std::unique_ptr<DoneLine[]> done;
private:
    // v2's steward line: all six fields fit on one 64-byte line. Neither
    // waiter bitset shares the read-mostly E or Omega publication line.
    alignas(64) std::atomic<unsigned> lock_{0};
    std::atomic<unsigned> request_{0};
    Waiters parked_;
    std::atomic<uint64_t> park_max_{0};
public:
    Waiters m_waiters;
private:
    void recompute_park_max(Stats& stats) {
        // Reset BEFORE the scan. A concurrent registration raises the new max;
        // CAS-max below cannot overwrite it with an older, smaller snapshot.
        park_max_.exchange(0,sc);
        uint64_t top=0;
        parked_.each([&](unsigned id) { top=std::max(top,io[id].wait_target.load(sc)); });
        cas_max(park_max_,top,&stats);
    }
    void pass(bool tick, Stats& stats) {
        const uint64_t started=clock_();
        const uint64_t cpu_started=cpu_clock_?cpu_clock_():0;
        uint64_t old=omega.load(sc), et=epoch.load(sc), target=0;
        // N5: load actual waiter targets BEFORE deciding a demand advance.
        parked_.each([&](unsigned id) { target=std::max(target,io[id].wait_target.load(sc)); });
        if (et-old<=6 && (tick || started>=next_tick_ns.load(relaxed) || target>=et)) {
            // N1: the proof starts at this STORE, not the preceding E load.
            epoch.store(++et,sc); ++stats.advances;
        }
        std::atomic_thread_fence(sc); // N1, also when this pass cannot advance.
        uint64_t first=et;
        for (unsigned id=0;id<count_;++id) {
            if (!io[id].active.load(sc)) continue;
            const uint64_t a=io[id].announce.load(sc);
            if (a!=idle) first=std::min(first,a);
            for (uint64_t e=old+1;e<first;++e) {
                if (done[id].done[e%8].load(sc)!=io[id].issued[e%8].load(relaxed)) {
                    first=e; break;
                }
            }
        }
        // An IO may pause between loading e0 and announcing it, while Omega
        // advances. Such a stale announce can be <= old; its reloaded tag is
        // fresh. It conservatively stops this pass, never moves Omega backward.
        if (first-1>old) omega.store(first-1,sc); // N2
        const auto covered=omega.load(sc);
        // N2: ring EVERY pass, even if Omega was unchanged.
        parked_.each([&](unsigned id) {
            if (io[id].wait_target.load(sc)<=covered) {
                wake_(wake_arg_,id); ++stats.rings;
            }
        });
        // The IO clears its own bit on wake/cancel. Clearing here could erase a
        // new registration if that IO was already awake and changed its target.
        last_pass_ns.store(started,release);
        if (cpu_clock_) stats.pass_cpu_ns+=cpu_clock_()-cpu_started;
        const uint64_t elapsed=clock_()-started;
        ++stats.passes; stats.pass_ns+=elapsed;
        stats.max_pass_ns=std::max(stats.max_pass_ns,elapsed);
    }
public:
    alignas(64) std::atomic<uint64_t> epoch{1};
    std::atomic<uint64_t> next_tick_ns{0}, last_pass_ns{0};
    alignas(64) std::atomic<uint64_t> omega{0};
    Epoch(unsigned count, uint64_t delta_ns, ClockFn clock, WakeFn wake, void* arg,ClockFn cpu_clock=nullptr)
        : count_(count),delta_(delta_ns),clock_(clock),cpu_clock_(cpu_clock),wake_(wake),wake_arg_(arg),
          io(new IoLine[count]),done(new DoneLine[count]) {
        check(count && count<=128 && delta_ns,"epoch dimensions");
        const auto line=[](const void* p) { return reinterpret_cast<uintptr_t>(p)/64; };
        check(line(&lock_)==line(&m_waiters) && line(&epoch)==line(&last_pass_ns) &&
              line(&omega)!=line(&epoch) && line(&omega)!=line(&m_waiters),"v2 publication line layout");
        next_tick_ns.store(clock_()+delta_,relaxed);
    }
    // Case B: if a scan misses this announce, the SC advance store precedes
    // that scan, which precedes our SC announce and tag load. Thus tag >= Et.
    uint64_t begin(unsigned id) {
        if (!io[id].active.load(relaxed)) io[id].active.store(true,sc);
        check(io[id].announce.load(relaxed)==idle,"nested IO parse pass");
        auto e0=epoch.load(sc);
        io[id].announce.store(e0,sc);
        auto tag=epoch.load(sc);
        check(tag>omega.load(sc),"I2: issuing a covered epoch");
        return tag;
    }
    void end(unsigned id,uint64_t tag,uint32_t n,Stats& stats) {
        auto& issued=io[id].issued[tag%8];
        issued.store(issued.load(relaxed)+n,relaxed); // cumulative, modulo 2^32
        io[id].announce.store(idle,release);
        if (tag<=park_max_.load(sc) && parked_.any()) kick(false,stats);
    }
    class Pass {
        Epoch* e_=nullptr; unsigned id_; Stats& stats_; uint32_t n_=0;
    public:
        uint64_t tag=0;
        Pass(unsigned id,Stats& s):id_(id),stats_(s) {}
        Pass(Epoch& e,unsigned id,Stats& s):Pass(id,s) { open(e); }
        Pass(const Pass&)=delete;
        void open(Epoch& e) { check(!e_,"pass already open"); e_=&e; n_=0; tag=e.begin(id_); }
        void add() { ++n_; }
        void refused() { check(n_>0,"refusal without tag"); --n_; }
        void finish() { if (e_) { e_->end(id_,tag,n_,stats_); e_=nullptr; } }
        ~Pass() { finish(); }
    };
    void kick(bool tick,Stats& stats) {
        ++stats.kicks;
        request_.fetch_or(tick?3u:1u,sc); // Preserve a tick across a failed lock claim.
        if (lock_.exchange(1,sc)) return;
        unsigned ran=0;
        for (;ran<2;++ran) { // N4: at most ONE extra pass under this hold.
            unsigned flags=request_.exchange(0,sc);
            if (!flags) break;
            pass(flags&2,stats);
        }
        stats.max_combined=std::max(stats.max_combined,uint64_t(ran));
        lock_.store(0,sc);
        // A pending request remains set. The fused loop services it on its next
        // visit; parked loops have a delta timer (not the server's ms backstop).
    }
    void poll(uint64_t now,Stats& stats) {
        uint64_t next=next_tick_ns.load(relaxed);
        if (now>=next) {
            if (next_tick_ns.compare_exchange_strong(next,now+delta_,sc,relaxed)) {
                kick(true,stats); return; // N5: claiming next_tick does not eat tick.
            }
            ++stats.cas_failures;
        }
        if (request_.load(sc)) kick(false,stats);
    }
    void complete(unsigned id,uint64_t tag,Stats& stats) {
        check(tag>omega.load(sc),"I1: watermark covers an incomplete tag");
        done[id].done[tag%8].fetch_add(1,sc);
        if (tag<=park_max_.load(sc) && parked_.any()) {
            const auto now=clock_(), last=last_pass_ns.load(acquire);
            if (now-last>=delta_/2) kick(false,stats); // N4
        }
    }
    bool arm(unsigned id,uint64_t target,Stats& stats) {
        io[id].wait_target.store(target,sc);
        parked_.set(id); cas_max(park_max_,target,&stats);
        kick(false,stats);
        if (omega.load(sc)>=target) { cancel(id,stats); return false; }
        return true;
    }
    void cancel(unsigned id,Stats& stats) {
        parked_.clear(id); recompute_park_max(stats); // N4: lower as well as raise.
    }
    uint64_t park_max() const { return park_max_.load(sc); }
    bool parked(unsigned id) const { return parked_.contains(id); }
    uint64_t delta_ns() const { return delta_; }
};

struct Deferred { unsigned io; uint64_t tag,x; };
// Owner-private list: no pointer to a client or reusable op, no global RMW on
// deferral. An owner with entries MUST keep running its fused loop (N3).
class DeferredList {
    std::vector<Deferred> items_;
public:
    explicit DeferredList(size_t reserve=16) { items_.reserve(reserve); }
    bool empty() const { return items_.empty(); }
    size_t size() const { return items_.size(); }
    void complete_or_defer(Epoch& e,Prefix& m,unsigned io,uint64_t tag,uint64_t x,Stats& s) {
        if (!x || m.value.load(acquire)>=x) e.complete(io,tag,s);
        else { items_.push_back({io,tag,x}); ++s.deferred; }
    }
    void drain(Epoch& e,Prefix& m,Stats& s) {
        auto covered=m.value.load(acquire);
        for (size_t i=0;i<items_.size();) {
            auto d=items_[i];
            if (d.x<=covered) { e.complete(d.io,d.tag,s); items_[i]=items_.back(); items_.pop_back(); }
            else { check(d.tag>e.omega.load(sc),"I1: covered deferred tag"); ++i; }
        }
    }
    bool prepare_park(Epoch& e,Prefix& m,unsigned owner,Stats& s) {
        if (empty()) { e.m_waiters.clear(owner); return true; }
        e.m_waiters.set(owner); // N3: set bit, THEN recheck M by draining.
        drain(e,m,s);
        if (empty()) { e.m_waiters.clear(owner); return true; }
        return false; // The fused park predicate includes the nonempty list.
    }
};
} // namespace strictorder
