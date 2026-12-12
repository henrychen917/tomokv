// Deterministic production-path witnesses. No listener, worker loop, real io_uring, or load.
// Kernel SQ submission is intercepted; one armed allocation fault also exercises
// completion-notice recovery. Real parser/inbox/execution/writeback bodies run.
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <sched.h>
#include "src/core/io_loop.h"

// Split parsers are emitted by this serverless fixture, so instantiate its
// capped caller here too, including the isolated clause-deletion builds.
template uint32_t tomo::IoLoop::visit_active_rotating<false, false, false>();

static const char* selected;
static unsigned submissions = 0, submitted_sends = 0;
static bool refuse_submission = false;
static bool fail_notice_allocation = false;
void* operator new(size_t size) {
    if (fail_notice_allocation) { fail_notice_allocation = false; throw std::bad_alloc(); }
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void* operator new[](size_t size) { return ::operator new(size); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
// Test grammar only: each invocation drives one production IO schedule.
extern "C" int __wrap_io_uring_submit(io_uring* ring) {
    if (refuse_submission) return -EBUSY;
    const unsigned count = ring->sq.sqe_tail - ring->sq.sqe_head;
    if (count > ring->sq.ring_entries) std::abort();
    for (unsigned i = ring->sq.sqe_head; i != ring->sq.sqe_tail; ++i) {
        const auto& sqe = ring->sq.sqes[i & ring->sq.ring_mask];
        if (sqe.opcode != IORING_OP_SEND && sqe.opcode != IORING_OP_SENDMSG &&
            sqe.opcode != IORING_OP_SEND_ZC && sqe.opcode != IORING_OP_SENDMSG_ZC)
            std::abort();
        ++submitted_sends;
    }
    ++submissions;
    ring->sq.sqe_head = ring->sq.sqe_tail;
    *ring->sq.khead = ring->sq.sqe_tail;
    return static_cast<int>(count);
}
extern "C" int __wrap_io_uring_submit_and_get_events(io_uring* ring) {
    return __wrap_io_uring_submit(ring);
}

namespace tomo {
static_assert(sizeof(Op) == 384 && sizeof(Client) == 1984 && sizeof(ThreadCtx) == 1408);
static_assert(sizeof(Shard) == 1440 && sizeof(FlatStore) == 944 && sizeof(Rob<64>) == 192);
static_assert(sizeof(AtomicEntry) == 144 && sizeof(Config) == 624);
// C++ explicit instantiation permits naming a private member here. This test-only
// accessor installs the historical synthetic SQ without editing Ring or its layout.
struct RingSqAccess {
    using Type = io_uring Ring::*;
    friend Type ring_sq(RingSqAccess);
};
template <RingSqAccess::Type Member>
struct RingSqMember {
    friend RingSqAccess::Type ring_sq(RingSqAccess) { return Member; }
};
template struct RingSqMember<&Ring::r_>;
#define AOF_ACCESS(Name, Type, Member)              \
    struct Name {                                   \
        using Ptr = Type AofManager::*;             \
        friend Ptr member(Name);                    \
    };                                              \
    template <Name::Ptr P>                          \
    struct Name##Member {                           \
        friend Name::Ptr member(Name) { return P; } \
    };                                              \
    template struct Name##Member<&AofManager::Member>;
AOF_ACCESS(AofConfigured, bool, configured_)
AOF_ACCESS(AofRecording, std::atomic<bool>, recording_)
AOF_ACCESS(AofPosted, std::atomic<uint64_t>, posted_sequence_)
AOF_ACCESS(AofDurable, std::atomic<uint64_t>, durable_sequence_)
#undef AOF_ACCESS
struct CoreConcurrencyTest {
    static void require(bool ok, const char* message) {
        if (!ok) {
            std::fprintf(stderr, "FAIL wb-rule %s: %s\n", selected, message);
            std::_Exit(1);
        }
    }
    static Slice slice(const std::string& s) { return {s.data(), static_cast<uint32_t>(s.size())}; }
    template <bool Fused>
    struct Fixture {
        Server server;
        ExLoopT<Fused> ex;
        IoLoop io;
        const uint32_t owner = Fused ? 0 : 6;
        uint32_t now = 1000;
        std::atomic<uint8_t> limits{false};
        unsigned sq_head = 0;
        unsigned cq_head = 0, cq_tail = 0;
        std::array<io_uring_sqe, 8> sqes{};
        explicit Fixture(int policy = 1, unsigned small = 64, int wait_us = -1, bool reorder = false) {
            cpu_set_t cpus;
            CPU_ZERO(&cpus);
            require(sched_getaffinity(0, sizeof cpus, &cpus) == 0, "read affinity");
            std::string domain;
            unsigned count = 0;
            for (int cpu = 0; cpu < CPU_SETSIZE && count < 8; ++cpu) {
                if (!CPU_ISSET(cpu, &cpus)) continue;
                if (count++) domain += '+';
                domain += std::to_string(cpu);
            }
            require(count == 8, "eight allowed CPUs, no skip");
            require(server.topo_.declare(domain.c_str()), "topology");
            require(Fused ? server.placement_.build_fused(server.topo_, nullptr)
                          : server.placement_.build_even(server.topo_, 6, 2),
                    "placement");
            require(server.placement_.reserve_runtime_roles(8), "roles");
            Config config;
            config.thread_mode = Fused ? ThreadMode::Fused : ThreadMode::Split;
            config.wb_policy = policy;
            config.reorder = reorder;
            config.wb_small_pipe = small;
            config.wb_complete_wait_us = wait_us;
            config.databases = kSingleDatabase ? 1 : 4;
            config.shards = 16;
            config.read_local = 0;
            config.atomic = 1;
            config.save.clear();
            require(server.init(config), "in-memory server state");
            for (unsigned tid = 0; tid < 8; ++tid) {
                ThreadCtx& thread = server.thread(tid);
                require(Fused ? thread.init_task_inbox_local_fused()
                              : thread.init_task_inbox_local(server.placement_.ifid_threads(),
                                                             server.placement_.ex_threads()),
                        "inbox");
            }
            ex.srv_ = &server;
            ex.self_ = &server.thread(owner);
            ex.cached_now_ms_ = 1000;
            server.bind_owner_notify_pending(owner, &ex.notify_keyless_pending_);
            ex.refresh_live_config();
            ex.slowlog_armed_ = false;
            g_ring_epoll_mode = true;
            require(ex.ring_.init(8), "eventfd-only owner doorbell");
            g_ring_epoll_mode = false;
            io.srv_ = &server;
            io.cache_writeback_config();
            io.wb_clock_.now_us = 1000;
            io.self_ = &server.thread(0);
            io.wb_group_bind();
            if constexpr (Fused) {
                io.fused_executor_ = &ex;
                ex.bind_fused_completion(nullptr, [](void*, Client*) {});
            }
            // A tiny real SQ data structure makes every ninth SEND use Ring::sqe's full path.
            auto& raw = io.ring_.*ring_sq(RingSqAccess{});
            raw.sq.khead = &sq_head;
            raw.sq.ring_entries = sqes.size();
            raw.sq.ring_mask = sqes.size() - 1;
            raw.sq.sqes = sqes.data();
            raw.cq.khead = &cq_head;
            raw.cq.ktail = &cq_tail;
            io.wb_.bind(
                &io.ring_, nullptr, [](void*, int32_t, const char*) {}, nullptr,
                [](void*, Client&, Op&) {}, &limits, nullptr, [](void*, Client&) { return false; },
                &now, &io.self_->sig());
        }
        std::string key(unsigned first = 0) {
            const int32_t sid = server.thread(owner).shards().front()->id();
            for (unsigned i = first; i < first + 100000; ++i) {
                std::string key = "wb-rule:" + std::to_string(i);
                if (server.router().shard_of(FlatStore::hash_key(slice(key))) == sid) return key;
            }
            require(false, "owner key search");
            return {};
        }
        void client(Client& c, unsigned id) {
            c.set_id(id);
            c.set_ifid_thread(0);
            c.set_wb_slot(server.thread(0).assign_wb_slot(&c));
            io.wb_group_attach(c);
            c.set_recv_armed(true);
        }
        Task get(Client& c, const std::string& key, bool set = false) {
            Op* op = c.rob().template acquire<false>();
            require(op != nullptr, "ROB acquire");
            require(op->push_arg({set ? "SET" : "GET", 3}) && op->push_arg(slice(key)),
                    "command argv");
            if (set) require(op->push_arg({"value", 5}), "SET value");
            op->wb_dispatch_us = io.wb_clock_.now_us;
            op->spec = command_lookup(op->arg(0));
            require(op->spec != nullptr, "GET registered");
            op->hash = FlatStore::hash_key(slice(key));
            op->shard = server.router().shard_of(op->hash);
            op->state.store(OpState::Issued, std::memory_order_release);
            Task task{&c, c.rob().dispatch_id(), -1, nullptr};
            c.rob().publish();
            return task;
        }
    };

    static void fill(Client& c, unsigned n, unsigned prefix, uint64_t dispatched = 1000) {
        for (unsigned i = 0; i < n; ++i) {
            Op* op = c.rob().acquire<false>();
            require(op, "ROB capacity");
            op->wb_dispatch_us = dispatched;
            op->reply.append("+OK\r\n", 5);
            c.rob().publish();
            op->state.store(i < prefix ? OpState::Done : OpState::Issued,
                            std::memory_order_release);
        }
    }
    template <bool Fused>
    static unsigned phase(Fixture<Fused>& f, bool r7 = false) {
        if constexpr (Fused) {
            if (r7) return f.io.template r7_flush_ready<false, false, true>();
        }
        return f.io.template flush_ready < false, false, Fused, false, false > ();
    }
    template <bool Fused>
    static void budget(bool r7) {
        Fixture<Fused> f;
        std::vector<std::unique_ptr<Client>> clients;
        constexpr unsigned count = 96;
        constexpr unsigned expected = count;
        for (unsigned i = 0; i < count; ++i) {
            auto c = std::make_unique<Client>(-1);
            f.client(*c, i + 1);
            fill(*c, 1, 1);
            f.io.enqueue_serve(c.get());
            clients.push_back(std::move(c));
        }
        submissions = submitted_sends = 0;
        phase(f, r7);
        require(f.io.wb_.stats().serves == expected, "exact mode-specific budget");
        require(f.io.pending_serve_.size() == count - expected, "exact FIFO suffix");
        for (unsigned i = 0; i < count; ++i) {
            require(clients[i]->serve_pending() == (i >= expected),
                    "served pin cleared; suffix pinned");
            require(clients[i]->rob().in_flight() == unsigned(i >= expected),
                    "budget retires exact prefix");
        }
        require(submissions > 1 && submitted_sends >= count - 8, "SQ full continues");
    }
    template <bool Fused = true>
    static void fastpath(bool r7) {
        Fixture<Fused> f;
        Client staged(-1), issued(-1);
        f.client(staged, 1);
        f.client(issued, 2);
        staged.fill_buf().append("+PUSH\r\n", 7);
        fill(issued, 1, 0);
        f.io.enqueue_serve(&staged);
        f.io.enqueue_serve(&issued);
        phase(f, r7);
        require(f.io.wb_.stats().serves == 2, "staged-only and p1 enter ordinary serve");
        require(staged.send_inflight() && !staged.serve_pending(), "zero-inflight output sent");
        require(issued.rob().in_flight() == 1 && !issued.send_inflight(),
                "p1 never retires Issued");
    }
    template <bool Fused = true>
    static void fifo(bool r7) {
        Fixture<Fused> f;
        Client a(-1), b(-1), c(-1);
        f.client(a, 1);
        f.client(b, 2);
        f.client(c, 3);
        fill(a, 32, 1);
        fill(b, 32, 0);
        fill(c, 1, 1);
        f.io.enqueue_serve(&a);
        f.io.enqueue_serve(&b);
        f.io.enqueue_serve(&c);
        phase(f, r7);
        require(c.rob().quiesced(), "younger eligible passes deferred head");
        require(f.io.pending_serve_.size() == 2 && f.io.pending_serve_[0] == &a &&
                    f.io.pending_serve_[1] == &b,
                "deferred rotation preserves order");
        require(a.serve_pending() && b.serve_pending(), "deferred lifetime pins kept");
        f.io.enqueue_serve(&a);
        require(f.io.pending_serve_.size() == 2, "pin deduplicates future notification");
        require(a.rob().in_flight() == 32 && b.rob().in_flight() == 32,
                "deferred prefix not retired");
    }
    template <bool Fused = true>
    static void capture(bool r7) {
        Fixture<Fused> f;
        Client a(-1), b(-1), added(-1);
        f.client(a, 1);
        f.client(b, 2);
        f.client(added, 3);
        fill(a, 32, 0);
        fill(b, 1, 1);
        fill(added, 1, 1);
        struct Context {
            Fixture<Fused>* f;
            Client* added;
            unsigned calls = 0;
        } ctx{&f, &added};
        b.rob().at(0).zc_ptr = reinterpret_cast<const char*>(&ctx);
        added.rob().at(0).zc_ptr = reinterpret_cast<const char*>(&ctx);
        f.io.wb_.bind(
            &f.io.ring_, nullptr, [](void*, int32_t, const char*) {}, &ctx,
            [](void* raw, Client&, Op& op) {
                auto& c = *static_cast<Context*>(raw);
                ++c.calls;
                op.zc_ptr = nullptr;
                c.f->io.enqueue_serve(c.added);
            },
            &f.limits, nullptr, [](void*, Client&) { return false; }, &f.now, &f.io.self_->sig());
        f.io.enqueue_serve(&a);
        f.io.enqueue_serve(&b);
        phase(f, r7);
        require(ctx.calls == 1, "callback cannot extend captured visit count");
        require(added.rob().in_flight() == 1 && added.serve_pending() &&
                    f.io.pending_serve_.size() == 2 && f.io.pending_serve_[0] == &a &&
                    f.io.pending_serve_[1] == &added,
                "new arrival stays queued and pinned");
    }
    template <bool Fused>
    static void dead(bool r7) {
        Fixture<Fused> f;
        Client corpse(-1), live(-1);
        f.client(corpse, 1);
        f.client(live, 2);
        fill(corpse, 32, 0);
        corpse.mark_dead();
        fill(live, 1, 1);
        f.io.enqueue_serve(&corpse);
        f.io.enqueue_serve(&live);
        phase(f, r7);
        require(!corpse.serve_pending() && f.io.pending_serve_.empty(),
                "dead entry removed and unpinned");
        require(f.io.wb_.stats().serves == 1 && live.rob().quiesced(),
                "dead entry consumes no service");
    }
    template <bool Fused = true>
    static void progress(bool r7) {
        Fixture<Fused> f;
        require(phase(f, r7) == 0, "empty fixture has no unrelated work");
        Client c(-1);
        f.client(c, 1);
        fill(c, 8, 1);
        f.io.enqueue_serve(&c);
        for (unsigned i = 0; i < 1024; ++i) {
            require(phase(f, r7) == 0 && f.io.wb_.stats().serves == 0 && c.serve_pending(),
                    "young finite deferral permits parking");
            require(f.io.wb_clock_.park_timeout_ms(50) == 4,
                    "young finite deferral arms a deadline");
        }
        f.io.wb_clock_.now_us += 4001;
        for (unsigned i = 0; i < 8; ++i)
            require(phase(f, r7) == 0 && f.io.wb_.stats().serves == 0 && c.serve_pending(),
                    "saturated deferral permits parking");
        require(f.io.wb_clock_.park_timeout_ms(50) == 50,
                "expired insufficient prefix removes deadline");
        // A long completion spanning a park must not lengthen future busy grace.
        wb_rule::IdleWindow idle;
        require(!idle.active(100), "untrained IO may park");
        idle.observe(100, true);
        idle.observe(110, true);
        const auto edge = 110 + 11 * wb_rule::kIdleMultiplier;
        require(idle.active(edge - 1) && !idle.active(edge), "completion-derived grace expires");
        idle.park();
        require(!idle.active(110), "park ends busy grace");
        idle.observe(1000000, false);
        idle.observe(2000000, true);
        require(idle.interval == 10, "parked interval excluded from learning");
        idle.observe(2000005, true);
        require(idle.interval == 10, "largest busy interval retained");
        for (unsigned i = 1; i < 8; ++i)
            c.rob().at(i).state.store(OpState::Done, std::memory_order_release);
        phase(f, r7);  // Deliberately no new request or completion enqueue.
        require(c.rob().quiesced() && !c.serve_pending(),
                "completion releases without fresh arrival");
        deadlines<Fused>(r7);
    }
    template <bool Fused>
    static void deadlines(bool r7) {
        for (int wait : {-1, 0, 1501}) {
            Fixture<Fused> f(1, 64, wait);
            Client early(-1), late(-1);
            f.client(early, 1); f.client(late, 2);
            fill(early, 8, 4, 1000); fill(late, 8, 4, 2000);
            f.io.wb_clock_.now_us = 2000;
            f.io.enqueue_serve(&late); f.io.enqueue_serve(&early);
            require(phase(f, r7) == 0, "multiple finite deferrals permit parking");
            const unsigned timeout = wait < 0 ? 3 : wait ? 1 : 50;
            require(f.io.wb_clock_.park_timeout_ms(50) == timeout,
                    "physical path uses earliest rounded deadline");
            f.io.wb_clock_.now_us = wait < 0 ? 5001 : wait ? 3000 : 100000;
            phase(f, r7);  // Timer expiry alone, with no owner completion or enqueue.
            require(early.rob().in_flight() == (wait ? 4u : 8u) && late.rob().in_flight() == 8,
                    "deadline expiry rechecks eligible prefix without completion");
            require(f.io.wb_clock_.park_timeout_ms(50) == (wait ? 1u : 50u),
                    "remaining deferred connection retains its deadline");
            for (Client* c : {&early, &late}) {
                for (unsigned i = 0; i < c->rob().in_flight(); ++i)
                    c->rob().at(c->rob().flush_id() + i).state.store(OpState::Done);
                f.io.enqueue_serve(c);
            }
            phase(f, r7);  // A wake/completion can release before the second timer.
            require(early.rob().quiesced() && late.rob().quiesced() &&
                        f.io.wb_clock_.park_timeout_ms(50) == 50,
                    "completion wake clears physical deadlines");
        }
    }
    template <bool Fused>
    static void cohorts(bool r7) {
        Fixture<Fused> f;
        Client c(-1); f.client(c, 1);
        fill(c, 16, 8, 1000);
        for (unsigned i = 8; i < 16; ++i) c.rob().at(i).wb_dispatch_us = 6000;
        f.io.wb_clock_.now_us = 6000;
        f.io.enqueue_serve(&c);
        require(phase(f, r7) == 0 && c.rob().in_flight() == 16 && c.serve_pending() &&
                    f.io.wb_clock_.park_timeout_ms(50) == 4,
                "young second cohort holds old completed prefix in physical path");
        f.io.wb_clock_.now_us = 10000;
        phase(f, r7);
        require(c.rob().in_flight() == 16, "cohort age boundary inclusive in physical path");
        f.io.wb_clock_.now_us++;
        phase(f, r7);
        require(c.rob().in_flight() == 8 && !c.serve_pending(),
                "old second cohort releases ordered prefix in physical path");
        for (unsigned i = 8; i < 16; ++i) c.rob().at(i).state.store(OpState::Done);
        f.io.enqueue_serve(&c); phase(f, r7);
        require(c.rob().quiesced(), "cohort tail drains");
    }
    static void split_policy() {
        // Exercise the wiring, ceil boundary and early-return rule in every IO schedule.
        for (unsigned n : {2u, 3u, 4u, 7u, 8u, 16u, 17u, 31u, 32u, 63u, 64u})
            for (uint64_t elapsed : {0ull, 4000ull, 4001ull}) {
                const unsigned threshold =
                    n <= wb_rule::kSmallPipe && elapsed <= 4000 ? n : (n + 1) / 2;
                for (unsigned prefix : {threshold - 1, threshold}) {
                    Fixture<false> f;
                    Client c(-1);
                    f.client(c, 1);
                    fill(c, n, prefix);
                    f.io.wb_clock_.now_us = 1000 + elapsed;
                    f.io.enqueue_serve(&c);
                    phase(f);
                    const bool deferred = prefix < threshold;
                    require(c.rob().in_flight() == (deferred ? n : n - prefix) &&
                                c.serve_pending() == deferred,
                            "2s uses exact composite fraction");
                }
            }
        for (unsigned bytes : {511u, 512u, 513u, 16383u, 16384u, 16385u}) {
            Fixture<false> f;
            Client c(-1);
            f.client(c, 1);
            fill(c, 32, 1);
            std::string payload(bytes - 5, 'b');
            c.rob().at(0).reply.append(payload.data(), payload.size());
            f.io.enqueue_serve(&c);
            phase(f);
            require(c.rob().in_flight() == (bytes < wb_rule::kWbLargeBytes ? 32u : 31u), "2s capped reply and large escape");
        }
        Fixture<false> f;
        Client c(-1);
        f.client(c, 1);
        fill(c, 32, 32);
        c.rob().at(0).state.store(OpState::Issued, std::memory_order_release);
        c.rob().at(1).reply.append(std::string(512, 'h').data(), 512);
        f.io.enqueue_serve(&c);
        phase(f);
        require(c.rob().in_flight() == 32 && c.serve_pending(), "2s hole cannot be crossed");
    }
    static void split_chunk() {
        Fixture<false> f;
        Client partial(-1);
        f.client(partial, 1);
        fill(partial, 32, 1);
        f.io.enqueue_serve(&partial);
        std::vector<std::unique_ptr<Client>> tails;
        for (unsigned i = 0; i < 96; ++i) {
            auto c = std::make_unique<Client>(-1);
            f.client(*c, i + 2);
            fill(*c, 1, 1);
            f.io.enqueue_serve(c.get());
            tails.push_back(std::move(c));
        }
        phase(f);
        require(f.io.wb_.stats().serves == 96, "2s captured pass crosses scratch bound");
        require(f.io.pending_serve_.size() == 1 && f.io.pending_serve_.front() == &partial &&
                    partial.rob().in_flight() == 32 && partial.serve_pending(),
                "2s partial head stays pinned");
        for (auto& c : tails)
            require(c->rob().quiesced() && !c->serve_pending(), "2s all eligible tails retired");
    }
    static void split_capture_multi() {
        Fixture<false> f;
        Client partial(-1), added(-1);
        f.client(partial, 1);
        f.client(added, 2);
        fill(partial, 32, 0);
        fill(added, 1, 1);
        f.io.enqueue_serve(&partial);
        struct Context {
            Fixture<false>* f;
            Client* added;
            unsigned calls = 0;
        } ctx{&f, &added};
        f.io.wb_.bind(
            &f.io.ring_, nullptr, [](void*, int32_t, const char*) {}, &ctx,
            [](void* raw, Client&, Op& op) {
                auto& c = *static_cast<Context*>(raw);
                ++c.calls;
                op.zc_ptr = nullptr;
                c.f->io.enqueue_serve(c.added);
            },
            &f.limits, nullptr, [](void*, Client&) { return false; }, &f.now, &f.io.self_->sig());
        std::vector<std::unique_ptr<Client>> originals;
        for (unsigned i = 0; i < 65; ++i) {
            auto c = std::make_unique<Client>(-1);
            f.client(*c, i + 3);
            fill(*c, 1, 1);
            c->rob().at(0).zc_ptr = reinterpret_cast<const char*>(&ctx);
            f.io.enqueue_serve(c.get());
            originals.push_back(std::move(c));
        }
        added.rob().at(0).zc_ptr = reinterpret_cast<const char*>(&ctx);
        phase(f);
        require(ctx.calls == 65 && added.rob().in_flight() == 1 && added.serve_pending(),
                "2s callback cannot extend captured chunks");
        require(f.io.pending_serve_.size() == 2 && f.io.pending_serve_[0] == &partial &&
                    f.io.pending_serve_[1] == &added,
                "2s deferred and callback FIFO order");
    }
    static void split_aof() {
        Fixture<false> f;
        Client c(-1);
        f.client(c, 1);
        fill(c, 1, 1);
        f.io.enqueue_serve(&c);
        auto& aof = f.server.aof();
        aof.*member(AofConfigured{}) = true;
        (aof.*member(AofRecording{})).store(true);
        aof.set_fsync_policy(AppendFsyncPolicy::Always);
        (aof.*member(AofPosted{})).store(1);
        require(!aof.reply_gate_ready(1), "AOF refusal armed");
        phase(f);
        require(c.rob().in_flight() == 1 && c.serve_pending() && f.io.wb_.stats().serves == 0,
                "AOF refusal precedes composite selection");
        require(f.io.aof_gate_target_ == 1, "AOF target retained");
        (aof.*member(AofDurable{})).store(1, std::memory_order_release);
        phase(f);
        require(c.rob().quiesced() && !c.serve_pending(), "AOF release needs no fresh enqueue");
        aof.*member(AofConfigured{}) = false;
        (aof.*member(AofRecording{})).store(false);
    }
    template <bool Fused>
    static void parse() {
        Fixture<Fused> f;
        Client c(-1);
        f.client(c, 1);
        const std::string key = f.key();
        const std::string request =
            "*2\r\n$3\r\nGET\r\n$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
        for (unsigned i = 0; i < 128; ++i) {
            std::memcpy(c.rbuf() + c.rlen(), request.data(), request.size());
            c.commit_read(request.size());
        }
        f.io.template parse_and_dispatch<false, Fused ? kGenthreadIfidBatchOps : 0>(&c);
        const unsigned n = c.rob().in_flight();
        require(n == (Fused ? 32u : 64u) && c.rpos() < c.rlen(), "unchanged parser quantum");
        const unsigned posted = f.ex.self_->drain_tasks_unmasked([&](const Task& task) {
            require(task.client == &c && task.op_id < n, "real parsed GET publication");
            const auto& op = c.rob().at(task.op_id);
            require(op.wb_dispatch_us == f.io.wb_clock_.now_us && op.wb_latency_sample,
                    "IO stamps owner dispatch and arms ordinary latency sample");
        });
        require(posted == n, "every parsed GET reached owner inbox");
    }
    inline static ExLoop* observed_ex;
    inline static decltype(CommandSpec::handler) get_handler;
    inline static unsigned observed_ops;
    static void observed_get(Shard& shard, Op& op) {
        // Observe the real notification-batch frontier at the handler boundary. This
        // distinguishes 32 from 64/128 even though drain_tasks consumes the whole queue.
        require(observed_ex->notify_batch_n_ == observed_ops % 32,
                "default split EX chunk remains 32");
        ++observed_ops;
        get_handler(shard, op);
    }
    static void split_ex(bool timed, bool unmasked) {
        Fixture<false> f;
        const std::string key = f.key();
        CommandSpec spec = *command_lookup(Slice{"GET", 3});
        get_handler = spec.handler;
        spec.handler = observed_get;
        observed_ex = &f.ex;
        observed_ops = 0;
        std::vector<std::unique_ptr<Client>> clients;
        // Each producer supplies one 32-op execution chunk, at or below
        // kSplitDrainCap. This pins execution batching independently of the
        // producer drain cap: a 64-op mutant combines the two chunks and
        // fails observed_get at operation 33.
        constexpr unsigned tasks = 2 * 32;
        for (unsigned i = 0; i < tasks; ++i) {
            auto c = std::make_unique<Client>(-1);
            f.client(*c, i + 1);
            Task task = f.get(*c, key);
            c->rob().at(0).spec = &spec;
            require(f.ex.self_->post_task_quiet(i % 2, task, f.io.self_->sig()),
                    "enqueue split GET");
            clients.push_back(std::move(c));
        }
        for (unsigned p = 0; p < 2; ++p)
            f.ex.self_->flush_task_notify(p, f.io.ring_, f.io.self_->sig());
        f.ex.slowlog_armed_ = timed;
        if (timed) f.ex.slowlog_state_.escalate_batches = 1;
        // Omit the template argument: pins the default entry, not an explicit test-only width.
        require(f.ex.drain_tasks<>(unmasked) == tasks && observed_ops == tasks,
                "default split EX full drain");
        for (auto& c : clients)
            require(c->rob().at(0).state.load() == OpState::Done, "all GETs Done");
        require(f.ex.self_->ex_inbound_quiesced(), "EX sources retired");
    }
    template <bool Fused>
    static void wbland_policies(bool r7) {
        for (const auto& [small, delay] : {std::pair{64u, -1}, {0u, -1}, {8u, 1}, {64u, 0}})
            for (unsigned depth : {2u, 4u, 5u, 8u, 16u, 17u, 32u, 64u})
                for (int policy : {0, 1}) {
                    Fixture<Fused> f(policy, small, delay);
                    require(f.io.wb_config_.policy == policy &&
                                f.io.wb_config_.small_pipe == small &&
                                f.io.wb_config_.complete_wait_us == delay,
                            "real boot cache preserves writeback knobs");
                    std::vector<std::unique_ptr<Client>> clients;
                    std::array<bool, 96> queued;
                    queued.fill(true);
                    for (unsigned i = 0; i < queued.size(); ++i) {
                        auto c = std::make_unique<Client>(-1);
                        f.client(*c, i + 1);
                        fill(*c, depth, i % depth + 1);
                        f.io.enqueue_serve(c.get());
                        clients.push_back(std::move(c));
                    }
                    Client staged(-1);
                    f.client(staged, 97);
                    staged.fill_buf().append("+OK\r\n", 5);
                    f.io.enqueue_serve(&staged);
                    unsigned total_served = 1;
                    for (unsigned pass = 0; pass < 4; ++pass) {
                        f.io.wb_clock_.now_us = 1000 + pass * (delay < 0 ? 2000 : 1);
                        phase(f, r7);
                        require(staged.send_inflight() && !staged.serve_pending(),
                                "wb-policy empty pipe sends");
                        unsigned pending = 0;
                        for (unsigned i = 0; i < clients.size(); ++i) {
                            Client& c = *clients[i];
                            const unsigned prefix = i % depth + 1;
                            const bool complete =
                                depth <= small && (delay == 0 ||
                                    f.io.wb_clock_.now_us - 1000 <=
                                        (delay < 0 ? 4000 : uint64_t(delay)));
                            const unsigned need = complete ? depth : depth / 2 + depth % 2;
                            if (queued[i] && (policy == 0 || prefix >= need)) {
                                queued[i] = false;
                                ++total_served;
                            }
                            require(c.rob().in_flight() == (queued[i] ? depth : depth - prefix),
                                    "wb-policy exact retirement in every physical schedule");
                            require(c.serve_pending() == queued[i],
                                    "wb-policy retains deferred pins");
                            require(c.wb_wait_active() == (queued[i] && complete && delay != 0),
                                    "physical serve resets and deferral saturates");
                            pending += queued[i];
                        }
                        require(f.io.pending_serve_.size() == pending, "captured FIFO count");
                        unsigned previous = 0;
                        for (Client* c : f.io.pending_serve_) {
                            require(c->id() > previous,
                                    "FIFO rotations preserve deferred relative order");
                            previous = c->id();
                        }
                        require(f.io.wb_.stats().serves == total_served,
                                "one visit per captured client");
                    }
                    // Complete remaining work and empty the FIFO before giving the SAME
                    // connections a new short pipe. Old sends may still be outstanding.
                    for (auto& c : clients) {
                        for (unsigned i = 0; i < c->rob().in_flight(); ++i)
                            c->rob()
                                .at(c->rob().flush_id() + i)
                                .state.store(OpState::Done, std::memory_order_release);
                        f.io.enqueue_serve(c.get());
                    }
                    phase(f, r7);
                    require(f.io.pending_serve_.empty(), "complete pipes leave FIFO");
                    for (auto& c : clients) {
                        require(c->rob().in_flight() == 0 && !c->wb_wait_active(),
                                "completion resets count");
                        fill(*c, 8, 4, f.io.wb_clock_.now_us);
                        f.io.enqueue_serve(c.get());
                    }
                    phase(f, r7);
                    for (auto& c : clients) {
                        const bool complete = policy != 0 && small >= 8;
                        require(c->rob().in_flight() == (complete ? 8u : 4u),
                                "served connection completes again next pipe");
                        require(c->wb_wait_active() == (complete && delay != 0),
                                "new pipe wait count");
                    }
                }
        // Dead entries bypass defer() but must clear a nonzero wait count, and closing
        // live entries must still drain. Exercise the physical envelope, including R7.
        Fixture<Fused> f;
        Client dead(-1), closing(-1);
        f.client(dead, 1);
        f.client(closing, 2);
        dead.wb_wait_set(true); closing.wb_wait_set(true);
        dead.mark_dead();
        closing.mark_closing();
        fill(closing, 1, 1);
        f.io.enqueue_serve(&dead);
        f.io.enqueue_serve(&closing);
        phase(f, r7);
        require(f.io.pending_serve_.empty() && !dead.serve_pending() && !closing.serve_pending(),
                "dead/closing pins released");
        require(!dead.wb_wait_active() && !closing.wb_wait_active() &&
                    closing.rob().in_flight() == 0,
                "dead and closing exits reset physical counter");
    }
    template <bool Fused>
    static void scatter_fragments() {
        Fixture<Fused> f(2);
        auto* row = f.server.wb_group_thread(0);
        wblat::Binding binding(row);
        Client c(-1); f.client(c, 81);
        fill(c, 1, 1); wblat::prepare(c.rob().at(0)); c.rob().at(0).wb_class = wblat::Read;
        std::string left = f.key(), right;
        for (unsigned i = 0; i < 100000; ++i) {
            auto candidate = "wb-fragment:" + std::to_string(i);
            const auto sid = f.server.router().shard_of(FlatStore::hash_key(slice(candidate)));
            if (f.server.worker_of_shard(sid) != f.owner) { right = candidate; break; }
        }
        require(!right.empty(), "second scatter owner");
        Op& op = *c.rob().acquire<false>();
        std::vector<std::string> args{"MGET", left, right};
        for (auto& arg : args) require(op.push_arg(slice(arg)), "scatter args");
        op.spec = command_lookup(op.arg(0));
        wblat::prepare(op); wblat::command(op, *op.spec);
        ScatterDispatch dispatch;
        require(xshard_prepare(f.server, op, f.io.scatter_pool_, 0, c.id(), dispatch, false, &c) ==
                    ScatterPrepare::Ready && dispatch.nshards == 2, "two real MGET fragments");
        op.attach_scatter_state(dispatch.state); c.atomic_group_started(); c.rob().publish();
        const int32_t sid0 = xshard_dispatch_shard(dispatch, 0), sid1 = xshard_dispatch_shard(dispatch, 1);
        const unsigned owner0 = f.server.worker_of_shard(sid0), owner1 = f.server.worker_of_shard(sid1);
        require(owner0 != owner1, "distinct fragment owners");
        wblat::route(c, op, 1, owner0, true); wblat::route(c, op, 1, owner1, true); wblat::form(c, 0);
        const auto bit0 = uint64_t{1} << owner0, bit1 = uint64_t{1} << owner1;
        require(xshard_wb_queued(op, bit0, 0) && xshard_wb_queued(op, bit1, 0), "both posted fragments queued");
        const Task first{&c, 1, sid0, dispatch.state}, second{&c, 1, sid1, dispatch.state};
        require(xshard_execute(first, f.server.shard(sid0), op, owner0) == ScatterTaskResult::Complete,
                "first owner executes real MGET fragment");
        require(xshard_complete(f.server, f.server.thread(owner0), f.ex.ring_, first, op) == ScatterFinish::Waiting,
                "first fragment leaves the request unfinished");
        require(!xshard_wb_queued(op, bit0, 0) && xshard_wb_queued(op, bit1, 0),
                "actual completion removes only its fragment from queued ownership");
        f.server.wb_group_thread(owner0)->slow.running.store(1); row->snapshot_busy();
        require(wb_rule::defer(c, wb_rule::Settings{2, 64, -1}), "busy completed fragment does not release the group");
        f.server.wb_group_thread(owner1)->slow.running.store(1); row->snapshot_busy();
        require(!wb_rule::defer(c, wb_rule::Settings{2, 64, -1}) && wblat::partial_reason == 2,
                "busy remaining fragment releases the group");
        for (unsigned owner : {owner0, owner1}) f.server.wb_group_thread(owner)->slow.running.store(0);
        require(xshard_execute(second, f.server.shard(sid1), op, owner1) == ScatterTaskResult::Complete,
                "second owner executes real MGET fragment");
        require(xshard_complete(f.server, f.server.thread(owner1), f.ex.ring_, second, op) == ScatterFinish::Final,
                "last fragment completes request");
        op.state.store(OpState::Done, std::memory_order_release);
        xshard_retire(f.server, f.server.thread(0), f.io.ring_, c, op, f.io.scatter_pool_, 0,
                      nullptr, [](void*, int32_t, const char*) {}, [](void*) {});
        c.rob().drain([](Op&) {});
        std::puts("PASS real scatter completed-owner exclusion and pending-owner escape");
    }
    template <bool Fused>
    static void notice_failure(bool r7) {
        Fixture<Fused> f(2);
        auto* t = f.server.wb_group_thread(0);
        wblat::Binding binding(t);
        Client c(-1); c.set_ifid_thread(0); c.set_recv_armed(true);
        require(c.wb_slot() == Client::kNoWbSlot, "channel-only fixture");
        f.io.wb_group_attach(c);
        fill(c, 8, 2);
        for (unsigned i = 0; i < 8; ++i) {
            wblat::prepare(c.rob().at(i)); c.rob().at(i).wb_class = wblat::Read;
            wblat::route(c, c.rob().at(i), i, f.owner);
        }
        wblat::form(c, 0); f.io.enqueue_serve(&c);
        require(phase(f, r7) == 0 && c.wb_dormant(), "channel-only client enters dormancy");
        for (unsigned i = 2; i < 8; ++i) c.rob().at(i).state.store(OpState::Done);
        c.retire_queued().store(true);
        require(f.server.notify_retries(f.owner).capacity() == 0, "fresh retry allocation must fail");
        fail_notice_allocation = true;
        f.server.defer_completion_notice(f.owner, &c);
        require(!fail_notice_allocation && !c.retire_queued().load() &&
                t->routes.missed_notice.load() && t->busy_changed(),
                "failed notice allocation publishes a park-visible recovery event");
        require(phase(f, r7) > 0 && c.rob().quiesced() && !c.wb_dormant() &&
                !t->routes.missed_notice.load() && !t->held_replies,
                "lost notice releases the exact dormant client without periodic scanning");
        f.io.wb_group_detach(c);
    }
    template <bool Fused>
    static void event_aof(bool r7) {
        Fixture<Fused> f(2); Client c(-1); f.client(c, 1);
        auto* t = f.server.wb_group_thread(0); wblat::Binding binding(t);
        fill(c, 8, 2);
        for (unsigned i = 0; i < 8; ++i) {
            wblat::prepare(c.rob().at(i)); c.rob().at(i).wb_class = wblat::Read;
            wblat::route(c, c.rob().at(i), i, f.owner);
        }
        wblat::form(c, 0); f.io.enqueue_serve(&c);
        require(phase(f, r7) == 0 && c.wb_dormant() && f.io.pending_serve_.empty(),
                "AOF event fixture starts with a dormant prefix and empty serving FIFO");
        auto& aof = f.server.aof();
        aof.*member(AofConfigured{}) = true;
        (aof.*member(AofRecording{})).store(true);
        aof.set_fsync_policy(AppendFsyncPolicy::Always);
        (aof.*member(AofPosted{})).store(1);
        t->pass(1000); f.server.wb_group_thread(f.owner)->slow.running.store(1);
        t->threads[0].routes.slow_epoch.fetch_add(1);
        phase(f, r7);
        require(!c.wb_dormant() && c.serve_pending() && c.rob().flush_id() == 0 &&
                f.io.wb_.stats().serves == 0 && f.io.aof_gate_target_ == 1,
                "owner news must enter the FIFO before the AOF reply fence");
        for (unsigned i = 2; i < 8; ++i) c.rob().at(i).state.store(OpState::Done);
        (aof.*member(AofDurable{})).store(1, std::memory_order_release);
        phase(f, r7);
        require(c.rob().quiesced(), "durable release serves event-ready client without another notice");
        f.server.wb_group_thread(f.owner)->slow.running.store(0);
        aof.*member(AofConfigured{}) = false;
        (aof.*member(AofRecording{})).store(false);
    }
    template <bool Fused>
    static void receive_pending() {
        Fixture<Fused> f(2); Client c(-1); f.client(c, 1); c.set_recv_armed(false);
        auto& raw = f.io.ring_.*ring_sq(RingSqAccess{});
        raw.sq.sqe_tail = f.sqes.size();
        refuse_submission = true;
        f.io.template arm_recv<false>(&c);
        refuse_submission = false;
        require(f.io.receive_work_pending_ && !c.recv_armed(),
                "SQ pressure retains runnable receive work in the park predicate");
        raw.sq.sqe_tail = raw.sq.sqe_head = f.sq_head = 0;
        f.io.receive_work_pending_ = false;
        f.io.template arm_recv<false>(&c);
        require(c.recv_armed() && !f.io.receive_work_pending_,
                "receive retry arms after SQ progress without a remote completion");
    }
    template <bool Fused>
    static void adaptive(bool r7) {
        receive_pending<Fused>();
        notice_failure<Fused>(r7);
        event_aof<Fused>(r7);
        scatter_fragments<Fused>();
        Fixture<Fused> f(2);
        auto* t = f.server.wb_group_thread(0);
        require(t != nullptr, "policy 2 owns boot-allocated state");
        wblat::Binding binding(t);
        auto group_fill = [&](Client& c, unsigned n, unsigned done) {
            const auto begin = c.rob().dispatch_id();
            fill(c, n, done);
            for (auto id = begin; id != c.rob().dispatch_id(); ++id) {
                wblat::prepare(c.rob().at(id));
                c.rob().at(id).wb_class = wblat::Read;
                wblat::route(c, c.rob().at(id), id, f.owner);
            }
            wblat::form(c, begin);
        };
        Client first(-1), second(-1);
        f.client(first, 1); f.client(second, 2);
        group_fill(first, 8, 2); group_fill(second, 8, 2);
        for (Client* c : {&first, &second}) { f.io.enqueue_serve(c); f.io.mark_active(c); }
        if (r7) first.reorder_long_slots() = uint64_t{1} << 7;
        require(phase(f, r7) == 0 && first.serve_pending() && second.serve_pending(),
                "policy 2 held FIFO has zero work in either physical mode");
        require(f.io.wb_clock_.park_wait_us == UINT32_MAX,
                "policy 2 adds no completion deadline");
        const auto visits = t->counters[wblat::Visits];
        const auto scanned = t->counters[wblat::Scanned];
        require(phase(f, r7) == 0 && f.io.active_.size() == 0 && f.io.pending_serve_.empty(),
                "dormant clients leave both parser and serving sets with their lifetime pins intact");
        for (unsigned i = 0; i < 100; ++i) require(phase(f, r7) == 0, "policy 2 repeated held visit");
        require(t->counters[wblat::Scanned] == scanned && t->counters[wblat::Visits] == visits,
                "physical/R7 dormant clients incur zero unchanged visits");
        group_fill(first, 4, 2);
        for (unsigned i = 2; i < 8; ++i) first.rob().at(i).state.store(OpState::Done);
        require(phase(f, r7) != 0 && first.rob().flush_id() == 8 && first.rob().in_flight() == 4 &&
                first.serve_pending(), "physical boundary excludes later group's ready prefix");
        require(t->counters[wblat::Sends] == 1 && !t->counters[wblat::PartialSends],
                "whole-group send is not partial merely because later requests exist");
        for (unsigned i = 2; i < 8; ++i) second.rob().at(i).state.store(OpState::Done);
        f.server.thread(0).ready().set(second.wb_slot());
        f.io.template collect_retire_work<false, false>();
        require(phase(f, r7) != 0 && second.rob().quiesced(), "completion notification releases without deadline");
        require(f.io.wb_clock_.park_wait_us == UINT32_MAX && t->held_replies == 2,
                "only the next group's ready replies remain held");
        require(t->counters[wblat::Groups] == 3 && t->counters[wblat::Sends] == 2,
                "physical counters match actual groups and send submissions");
        for (const char* name : {"EVAL", "EVALSHA", "FCALL", "LPOS", "SCAN", "HSCAN", "KEYS",
                                 "SORT", "LRANGE", "SETRANGE", "ZRANGE", "BLPOP", "MULTI", "EXEC"}) {
            const auto* spec = command_lookup(Slice(name));
            require(spec && spec->wb_class() == wblat::Heavy, "heavy command mapping");
        }
        require(command_lookup(Slice("GET"))->wb_class() == wblat::Read &&
                command_lookup(Slice("SET"))->wb_class() == wblat::Write &&
                command_lookup(Slice("MGET"))->wb_class() == wblat::Multi,
                "ordinary read/write/vector classes");
        for (uint32_t i = 0; i < command_registry_size(); ++i) {
            const auto* spec = command_registry_at(i);
            if (spec && spec->wb_class() == wblat::Heavy) std::printf("wblat-heavy %s\n", spec->name);
        }
    }
    template <bool Fused>
    static void group_parse(bool r7) {
        Fixture<Fused> f(2, 64, -1, r7); auto* t = f.server.wb_group_thread(0); wblat::Binding binding(t);
        Client c(-1); f.client(c, 1);
        const std::string key = f.key();
        const std::string request = "*2\r\n$3\r\nGET\r\n$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
        auto feed = [&](std::string_view bytes) {
            std::memcpy(c.rbuf() + c.rlen(), bytes.data(), bytes.size()); c.commit_read(bytes.size());
        };
        auto parse_pass = [&] {
            if constexpr (Fused) {
                if (r7) f.io.template r7_parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
                else f.io.template parse_and_dispatch<false, kGenthreadIfidBatchOps>(&c);
            } else f.io.template parse_and_dispatch<false, 0>(&c);
            f.ex.self_->drain_tasks_unmasked([](const Task&) {});
        };
        feed(request); feed(std::string_view(request).substr(0, request.size()/2));
        parse_pass();
        require(c.rob().dispatch_id() == 1 && c.rob().at(0).wb_group_end == 1,
                "partial second receive frame does not join the first group");
        feed(std::string_view(request).substr(request.size()/2)); parse_pass();
        require(c.rob().dispatch_id() == 2 && c.rob().at(1).wb_group_end == 2 &&
                c.rob().at(0).wb_group_end == 1, "finishing a frame on a later pass forms a new group");
        for (unsigned i = 0; i < 70; ++i) feed(request);
        parse_pass();
        const unsigned cap = Fused ? 32 : 62; // split stops at remaining ROB capacity
        require(c.rob().dispatch_id() == cap + 2 && c.rpos() < c.rlen(), "per-pass cap retains input");
        for (unsigned i = 2; i < cap + 2; ++i)
            require(c.rob().at(i).wb_group_end == cap + 2, "every capped-pass Op has the same exclusive end");
        for (unsigned i = 0; i < cap + 2; ++i) c.rob().at(i).state.store(OpState::Done);
        c.rob().drain([](Op&) {});
        parse_pass();
        const auto end = c.rob().dispatch_id();
        require(end > cap + 2 && c.rob().at(cap + 2).wb_group_end == end &&
                t->counters[wblat::Groups] == 4, "unparsed remainder belongs to the next pass group");
        for (auto id = c.rob().flush_id(); id != end; ++id) c.rob().at(id).state.store(OpState::Done);
        c.rob().drain([](Op&) {});
        // A global per-pass request cap, distinct from the fused quantum/ROB cap.
        PassRequests budget; budget.setting = 3;
        auto* saved = pass_requests_local; pass_requests_local = &budget;
        for (unsigned i = 0; i < 8; ++i) feed(request);
        const auto begin = c.rob().dispatch_id();
        { PassRequestWindow pass; parse_pass(); }
        require(c.rob().dispatch_id() == begin + 3 && c.rob().at(begin).wb_group_end == begin + 3,
                "explicit per-pass cap seals exactly the accepted requests");
        { PassRequestWindow pass; parse_pass(); }
        require(c.rob().dispatch_id() == begin + 6 && c.rob().at(begin + 3).wb_group_end == begin + 6 &&
                c.rob().at(begin).wb_group_end == begin + 3, "request cap remainder forms another group");
        pass_requests_local = saved;
    }
    static int run(int argc, char** argv) {
        require(argc == 2 || argc == 3, "usage: wb-rule-phase-unit CASE [r7]");
        selected = argv[1];
        const std::string name = selected;
        const bool r7 = argc == 3 && std::string(argv[2]) == "r7";
        require(argc == 2 || r7, "known fused schedule");
        require(command_registry_init(false), "command registry");
        if (name == "wbland-fused")
            wbland_policies<true>(r7);
        else if (name == "wbland-split")
            wbland_policies<false>(false);
        else if (name == "fused-budget")
            budget<true>(r7);
        else if (name == "split-budget")
            budget<false>(false);
        else if (name == "fastpath")
            fastpath(r7);
        else if (name == "fifo")
            fifo(r7);
        else if (name == "capture")
            capture(r7);
        else if (name == "dead")
            dead<true>(r7);
        else if (name == "split-dead")
            dead<false>(false);
        else if (name == "progress") {
            progress(r7); cohorts<true>(r7); adaptive<true>(r7); group_parse<true>(r7);
        }
        else if (name == "split-policy")
            split_policy();
        else if (name == "split-fastpath")
            fastpath<false>(false);
        else if (name == "split-fifo")
            fifo<false>(false);
        else if (name == "split-capture")
            capture<false>(false);
        else if (name == "split-progress") {
            progress<false>(false); cohorts<false>(false); adaptive<false>(false); group_parse<false>(false);
        }
        else if (name == "wblat-fused") { adaptive<true>(r7); group_parse<true>(r7); }
        else if (name == "wblat-split") { adaptive<false>(false); group_parse<false>(false); }
        else if (name == "split-chunk")
            split_chunk();
        else if (name == "split-aof")
            split_aof();
        else if (name == "split-capture-multi")
            split_capture_multi();
        else if (name == "fused-parse")
            parse<true>();
        else if (name == "split-parse")
            parse<false>();
        else if (name == "split-ex")
            split_ex(false, false);
        else if (name == "split-ex-unmasked")
            split_ex(false, true);
        else if (name == "split-ex-timed")
            split_ex(true, false);
        else
            require(false, "known proof");
        std::printf("PASS wb-rule %s\n", selected);
        return 0;
    }
};
}  // namespace tomo
int main(int argc, char** argv) { return tomo::CoreConcurrencyTest::run(argc, argv); }
