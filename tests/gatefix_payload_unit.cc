// Opaque task payloads must remain unreadable throughout the owner hint paths.
#include <sys/mman.h>
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "src/cmd/xshard.cc"
#define TOMO_EX_CHAIN_TEST
#include "owner_prefetch_unit.cc"

void tomo::CoreConcurrencyTest::chain_checks() {
    require(command_registry_init(false), "payload registry");
    Fixture f(ThreadMode::Fused, false);
    Client client(-1);
    f.client(client, 101);
    const auto key = f.key();
    Task ordinary = f.prepare(client, {Slice("GET"), slice(key)});
    Task blocking = f.prepare(client, {Slice("BLPOP"), slice(key), Slice("0")});
    // Use a real blocking preparation/marker, then substitute an inaccessible
    // payload. No hint path is allowed to consult even its first byte.
    auto& blocking_op = client.rob().at(blocking.op_id);
    BlockingDispatch dispatch;
    require(blocking_prepare(f.server, client, blocking_op, blocking.op_id, dispatch) ==
            BlockingPrepare::Ready, "prepare real blocking carrier");
    blocking_op.attach_blocking_state(dispatch.state);
    void* poison = mmap(nullptr, 16384, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    require(poison != MAP_FAILED, "allocate poisoned payload");
    std::memset(poison, 0xbe, 16384);
    require(mprotect(poison, 16384, PROT_NONE) == 0, "protect poisoned payload");
    auto* opaque = static_cast<ScatterState*>(poison);
    blocking.scatter = opaque;
    // Both independent control-task identity exclusions are exercised, with
    // untagged and tagged payload words. The sentinel must precede ROB lookup.
    Task controls[] = {{nullptr, ordinary.op_id, f.sid(), opaque},
                       {&client, UINT64_MAX, f.sid(), opaque},
                       {nullptr, UINT64_MAX, f.sid(), reinterpret_cast<ScatterState*>(
                           reinterpret_cast<uintptr_t>(opaque) | kMultiTaskTag)},
                       blocking};
    auto& store = f.server.shard(f.sid()).store();
    for (unsigned k = 0; store.size() < 1024; ++k) {
        auto name = "payload-floor-" + std::to_string(k);
        require(store.insert(FlatStore::hash_key(slice(name)),
                store.make_set_string(slice(name), Slice("v"))) == FlatStore::InsertResult::Inserted,
                "seed active sweep floor");
    }
    f.server.shard(f.sid()).publish_size();
    WeaveKey hints[4];
    const auto before = f.server.ex_weave_total(9);
    for (const auto& control : controls) {
        Task batch[2] = {ordinary, control};
        require(!f.loop.weave_unit_batch(batch, 2), "opaque payload cannot select unit batch");
        require(!f.loop.weave_rule_batch(batch, 2), "opaque payload cannot select unit rule");
        require(!f.loop.weave_eligible(batch, 2), "opaque payload cannot train gate");
        f.loop.prefetch_owner_batch(batch, 2);
        f.loop.prefetch_weave_batch(batch, 2, true);
        f.loop.prefetch_weave_batch(batch, 2, false);
        bool keyless = false;
        const Op& carrier = control.op_id == blocking.op_id && control.client
            ? blocking_op : client.rob().at(ordinary.op_id);
        // A valid Op argument deliberately cannot stand in for Task identity.
        require(!xshard_weave_unit(control, carrier), "opaque classifier rejects payload");
        require(!xshard_weave_keys(control, carrier, f.sid(), hints, 4, &keyless) &&
                !keyless, "opaque key walk rejects payload");
        require(!xshard_weave_keys(control, carrier, f.sid(), nullptr, 4, &keyless) &&
                !keyless, "opaque admission rejects payload");
    }
    require(f.server.ex_weave_total(9) == before + 4, "only ordinary commands emit hints");
    blocking_destroy_unpublished(dispatch.state);
    require(munmap(poison, 16384) == 0, "release poisoned payload");
    std::puts("PASS gatefix payload: 4 poisoned carriers, classifier/sweep/admission, zero opaque hints");
}

int main() {
    tomo::CoreConcurrencyTest::chain_checks();
}
