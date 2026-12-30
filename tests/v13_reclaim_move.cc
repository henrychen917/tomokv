// The source has no stamped callbacks when it hands the shard over. The
// generation, cursor and loan must follow the shard, including on failure.
#define main native_main
#include "v13_d_w5_native.cc"
#undef main

namespace tomo {
struct CoreConcurrencyTest {
    static void frozen_service(FusedDrainTest& f) {
        auto check = FusedDrainTest::check;
        auto& server = *f.server;
        auto& self = server.thread(0);
        command_set_local_context(nullptr, &self);
        ExLoop ex;
        ex.srv_ = &server;
        ex.self_ = &self;
        ex.read_local_.impl = std::make_unique<ReadLocalExImpl>();
        auto& queue = ex.read_local_impl().deferred;
        check(queue.init(&server, &self), "frozen owner retirement queue");
        auto& store = self.shards().front()->store();
        store.configure_read_local(true, *queue.sink());
        const auto baseline = store.accounted_bytes();
        const unsigned population = rounds::width + 1;
        for (unsigned i = 0; i < population; ++i) {
            const auto name = std::to_string(i);
            const Slice key(name);
            check(store.insert(FlatStore::hash_key(key), kvobj_new_int(key, i)) ==
                  FlatStore::InsertResult::Inserted, "frozen seed");
        }
        store.detach_flush(0, true);
        server.lb_start_shard_drain();
        for (unsigned tid = 0; tid < server.nthreads(); ++tid) server.lb_ack(tid);
        check(server.lb_begin_ex_drain() && !server.lb_acked(0), "ExDrain before ACK");
        // The waiting range prevents the remaining captured producer
        // heads from advancing. A resumed prefix must not replenish its
        // own grant, even while a prerequisite needs another owner turn.
        auto& sweep = *server.fused_drain_budget(self.id()).sweep;
        sweep.active = true;
        const auto sid = self.shards().front()->id();
        Op command, unrelated;
        for (auto [op, name] : {std::pair{&command, "FLUSHDB"}, {&unrelated, "KEYS"}}) {
            op->reset();
            check(op->push_arg(Slice(name)), "command name");
            op->spec = command_lookup(op->cmd_name());
        }
        unsigned turns = 0;
        while (!store.flush_join()) {
            ExLoop::MaintenanceTurn turn(ex, false, true);
            const auto before = turn.state.spent;
            const auto saved = turn.state.actions;
            {
                ExLoop::MaintenanceTurn nested(ex, false, true);
                check(!ex.advance_flush_dependency(sid, command), "no nested grant");
            }
            check(!ex.advance_flush_dependency(sid, unrelated), "unrelated retry");
            const bool prerequisite = ex.advance_flush_dependency(sid, command);
            const auto did = ex.spend_maintenance(true);
            check(did == turn.state.spent - before && did <= rounds::width,
                  "frozen spend debited once");
            if (turns) {
                check(prerequisite && !did && !saved.remaining &&
                      saved.cursor == turn.state.actions.cursor &&
                      saved.due == turn.state.actions.due, "one dependency, no refill");
            } else check(!prerequisite && did == rounds::width, "first grant");
            check(++turns <= 2 * population, "bounded SYNC join");
        }
        sweep.active = false;
        check(turns >= 3 && queue.empty() && store.accounted_bytes() == baseline, "withdrew and graced");
        server.lb_ack(0);
        store.configure_read_local(true, *f.queue.sink());
        std::printf("PASS ExDrain SYNC owner turns=%u entries=%u\n", turns, population);
    }
};
}  // namespace tomo

int main() {
    using namespace tomo;
    FusedDrainTest f;
    auto check = FusedDrainTest::check;
    check(command_registry_init(false, true, true), "registry");
    f.setup();
    auto& server = *f.srv_;
    const auto name = f.foreign_key('f');
    const Slice k(name);
    const auto hash = FlatStore::hash_key(k);
    const auto sid = server.router().shard_of(hash);
    auto& shard = server.shard(sid);
    auto& store = shard.store();
    const std::string payload(4096, 'a');
    auto* value = kvobj_new_string(k, Slice(payload));
    const auto bytes = kvobj_size(value);
    const auto baseline = store.accounted_bytes();
    check(store.insert(hash, value) == FlatStore::InsertResult::Inserted, "first generation");
    const auto* loan = value->str_data();
    store.borrow(loan);
    bool pending = false;
    server.bind_owner_notify_pending(1, &pending);
    check(server.reserve_shard_capacity(1, 1), "destination capacity");
    {
        ReadLocalScope reader(server.thread(2), server);
        auto old = store.read_local_probe(hash, k);
        check(old.object == value, "reader sees old generation");
        store.detach_flush(-1, true);
        check(!store.flush_join() && !store.size() && !store.read_local_probe(hash, k).object,
              "detached words inaccessible to foreign probes");
        auto* current = kvobj_new_int(k, 7);
        check(store.insert(hash, current) == FlatStore::InsertResult::Inserted, "new generation");
        check(!server.transfer_shard_quiesced(sid, 1, 0) && server.worker_of_shard(sid) == 0,
              "wrong source must leave ownership intact");
        check(server.transfer_shard_quiesced(sid, 0, 1), "transfer with queued work");
        command_set_local_context(nullptr, &server.thread(1));
        // A CONFIG cut may revoke all growth credit. Existing storage
        // must still be withdrawable into a free, preallocated ring slot.
        f.other.set_credit(0);
        check(server.worker_of_shard(sid) == 1 && store.reclaim_step(), "adopted queue");
        check(f.queue.empty() && f.other.size() == 1 && !f.other.drain_ready() &&
              !store.flush_join(), "reader holds destination's grace stamp");
        check(!std::memcmp(old.object->str_data(), payload.data(), payload.size()) &&
              store.read_local_probe(hash, k).object == current, "coherent old and new views");
    }
    // The reader's grace is over, and so is the flush: the value that a reply has on loan stays
    // with the registry, whole and charged, until its last release. No flush waits for a client.
    check(f.other.drain_ready() == 1 && f.other.empty() && store.flush_join() &&
          !store.flush_busy() && !store.reclaim_due() && store.outstanding_borrows() == 1 &&
          !std::memcmp(loan, payload.data(), payload.size()) &&
          store.accounted_bytes() == baseline + bytes + store.object_bytes() +
                                      FlatStore::kSlotOverheadPerKey, "the flush is done, only the loan remains");
    store.unborrow(loan);
    check(!store.outstanding_borrows() && store.accounted_bytes() == baseline +
          store.object_bytes() + FlatStore::kSlotOverheadPerKey, "last release returns all debt");
    shard.bind_notify_pending(nullptr);
    server.bind_owner_notify_pending(1, nullptr);
    CoreConcurrencyTest::frozen_service(f);
    command_set_local_context(nullptr, nullptr);
    command_bind_server(nullptr);
    std::puts("PASS rejected transfer, live handoff, pinned reader, SYNC join and a loan that outlives it");
}
