// Reuse the serverless 6:2 split fixture; no sockets, kernel rings or worker threads.
#define TOMO_SCANSPREAD_FIXTURE_ONLY
#include "scanspread_split_unit.cc"
#include <array>

namespace tomo {
struct SplitDrainTest : CoreConcurrencyTest {
    static constexpr unsigned batch = kGenthreadExBatchOps;
    static constexpr unsigned cap = kSplitDrainCap;
    static constexpr unsigned per_lane = 4 * cap;
    inline static Fixture* fixture;
    inline static uint32_t owner;
    inline static unsigned next[6], done[6];
    inline static std::vector<std::unique_ptr<Client>> clients;
    inline static unsigned completed;
    inline static unsigned first_wake_task;

    static void post(unsigned p, unsigned i) {
        Client* c = clients[p * per_lane + i].get();
        require(fixture->server.thread(owner).post_task_quiet(
                    p, Task{c, 0, 0, nullptr}, fixture->server.thread(p).sig()), "refill lane");
    }
    static void completion(Client* c) {
        const unsigned p = c->ifid_thread();
        require(c->id() == p * per_lane + done[p] + 1, "producer FIFO unchanged");
        ++done[p]; ++completed;
        // Emulate an active IO producer filling newly available SPSC slots while
        // the executor is still in the drain. The finite source keeps the control small.
        if (p && next[p] < per_lane) post(p, next[p]++);
        auto* sq = fixture->loops[owner].ring_.raw();
        if (!first_wake_task && sq->sq.sqe_tail) first_wake_task = completed - 1;
    }
    static void run(bool unmasked) {
        Fixture f; fixture = &f;
        owner = f.server.worker_of_shard(0);
        auto& loop = f.loops[owner];
        // Built-in slicing leaves ordinary GET drains unchanged.
        command_bind_server(&f.server);
        command_set_local_context(nullptr, loop.self_);
        std::array<Ring, 6> targets;
        std::array<io_uring_sqe, 64> sqes{};
        unsigned sq_head = 0;
        auto* raw = loop.ring_.raw();
        raw->sq.khead = &sq_head;
        raw->sq.ring_entries = sqes.size(); raw->sq.ring_mask = sqes.size()-1;
        raw->sq.sqes = sqes.data();
        // liburing's real SQE preparation, with a serverless submission boundary:
        // an outer pass consumes prepared MSG_RING entries instead of entering Linux.
        for (unsigned p = 0; p < 6; ++p) {
            require(f.server.thread(p).init_task_inbox_local(
                        f.server.placement().ifid_threads(), f.server.placement().ex_threads()),
                    "IO inbox for production park protocol");
            targets[p].raw()->ring_fd = 100 + p; // In-memory identity, never a syscall fd.
            f.server.thread(p).set_ring(&targets[p]);
            if (!p) f.server.thread(p).arm_blocked();
            next[p] = done[p] = 0;
        }
        clients.clear(); completed = first_wake_task = 0;
        const auto key = f.key(0);
        for (unsigned p = 0; p < 6; ++p) for (unsigned i = 0; i < per_lane; ++i) {
            auto c = std::make_unique<Client>(-1);
            c->set_id(p * per_lane + i + 1); c->set_ifid_thread(p);
            c->set_wb_slot(f.server.thread(p).assign_wb_slot(c.get()));
            Op* op = c->rob().acquire<false>(); require(op, "ROB slot");
            require(op->push_arg(Slice("GET")) && op->push_arg(slice(key)), "arguments");
            op->spec = command_lookup(Slice("GET")); op->shard = 0;
            op->hash = FlatStore::hash_key(slice(key)); op->state.store(OpState::Issued);
            c->rob().publish(); clients.push_back(std::move(c));
        }
        for (unsigned p = 0; p < 6; ++p) {
            // IO 0 parks after its finite dispatch. The other five IO producers
            // remain active and refill while that parked IO waits for completions.
            const unsigned initial = p ? 2 * batch : per_lane;
            for (unsigned i = 0; i < initial; ++i) post(p, next[p]++);
            // Initial publication only. Refilled and retained suffixes get no extra hint.
            loop.self_->flush_task_notify(p, loop.ring_, f.server.thread(p).sig());
        }
        ExLoop::test_after_done_ = completion;
        unsigned passes = 0, wakes = 0, maximum = 0;
        unsigned retired[6] = {};
        while (completed < 6 * per_lane) {
            f.server.split_drain_stats(owner).pass_tasks = 0;
            const unsigned n = loop.drain_tasks(unmasked);
            loop.publish_split_drain_max();
            ++passes; maximum = std::max(maximum, n);
            unsigned notified = 0;
            for (unsigned i = raw->sq.sqe_head; i < raw->sq.sqe_tail; ++i) {
                const auto& sqe = sqes[i & raw->sq.ring_mask];
                require(sqe.opcode == IORING_OP_MSG_RING, "prepared cross-ring wake");
                require(ur_kind(sqe.off) == UrKind::Wake, "wake tag");
                require(sqe.fd >= 100 && sqe.fd < 106, "IO wake target");
                notified |= 1u << (sqe.fd - 100);
                ++wakes;
            }
            // The first wake is prepared during batch 1 but is not submitted until
            // this point. A bounded pass costs at most 6 producer caps, zero extra passes.
            std::printf("splitdrain unmasked=%u pass=%u tasks=%u first-prepared-at=%u wakes=%u\n",
                        unmasked, passes, n, first_wake_task, wakes);
            std::fflush(stdout);
            require(n == 6 * cap, "prepared wakes submitted after exactly six producer caps");
            require(notified == 1, "parked IO notified this pass");
            require(wakes == passes * (cap / batch), "every batch wake submitted this pass");
            raw->sq.sqe_head = raw->sq.sqe_tail; sq_head = raw->sq.sqe_tail;
            // IO consumes readiness and retires completed replies before parking
            // again on the remaining waiting connections. Producers send no new hint.
            for (unsigned p = 0; p < 6; ++p) {
                f.server.thread(p).clear_blocked();
                for (unsigned w = 0; w < ReadyMask::kWords; ++w)
                    f.server.thread(p).ready().take(w);
                while (retired[p] < done[p]) {
                    auto& c = clients[p * per_lane + retired[p]++];
                    require(c->rob().drain([](Op&) {}) == 1, "reply retires once");
                }
                if (!p && done[p] < per_lane) {
                    f.server.thread(p).arm_blocked();
                    require(!f.server.thread(p).any_io_inbound(), "IO parks only while waiting");
                }
            }
            if (completed < 6 * per_lane) require(loop.self_->any_ex_inbound(), "suffix prevents park");
            require(passes <= 8, "suffix progresses without notification");
        }
        require(wakes == passes * (cap / batch) && first_wake_task == batch && passes == 4,
                "parked IO receives every batch wake across four capped passes");
        require(f.server.split_drain_stats(owner).bounded.load() == passes, "bound counter");
        require(f.server.split_drain_stats(owner).max_tasks.load() == maximum, "maximum counter");
        Op info;
        require(info.push_arg(Slice("INFO")) && info.push_arg(Slice("STATS")), "INFO arguments");
        command_lookup(Slice("INFO"))->handler(f.server.shard(0), info);
        const std::string stats(info.reply.data(), info.reply.size());
        require(stats.find("split_drains_bounded:" + std::to_string(passes) + "\r\n") != std::string::npos,
                "INFO bounded total");
        require(stats.find("split_drain_max_tasks:" + std::to_string(maximum) + "\r\n") != std::string::npos,
                "INFO maximum across executors");
        for (auto& c : clients) require(c->rob().quiesced(), "every reply retired");
        ExLoop::test_after_done_ = nullptr;
        for (unsigned p = 0; p < 6; ++p) {
            f.server.thread(p).clear_blocked(); f.server.thread(p).set_ring(nullptr);
        }
        clients.clear(); command_set_local_context(nullptr,nullptr); command_bind_server(nullptr);
    }
};
}
int main() {
    tomo::CoreConcurrencyTest::require(tomo::command_registry_init(false), "registry");
    for (bool unmasked : {false, true}) tomo::SplitDrainTest::run(unmasked);
    std::puts("PASS splitdrain");
}
