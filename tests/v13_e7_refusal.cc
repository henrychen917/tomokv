// Exercise both independent non-quota exits from version preparation.
// Use the same post-cut fill and allocation intercept as the Local card.
#define main local_unit_main
#include "v13_local_unit.cc"
#undef main
#include "src/cmd/xshard.h"

static void check_version_error(Results& out, bool full) {
    Server server;
    Fixture f;
    const Slice key("a");
    const auto hash = FlatStore::hash_key(key);
    require(f.call({"SET", "a", "old"}) == "+OK\r\n", "original");
    if (full) {
        f.fill_capture(0);
        f.arm_growth();
        require(!f.store.atomic_prepare_capacity(1), "capacity exhausted");
        f.check_growth();
    }
    require(f.store.atomic_script_pin(hash, key) && f.store.atomic_needs_version(hash, key),
            "version demand");
    const auto size = f.store.size();
    const Args args{"SET", "a", "new"};
    Request req(args);  // The Op borrows its argument slices through preparation.
    PlainForeignReadScope scope;
    refused = false;
    if (full) f.arm_growth();
    else countdown = 0;
    const bool ready = xshard_plain_prepare(server, f.sh, req.op, 1, scope);
    countdown = -1;
    if (full) f.check_growth();
    if (ready) xshard_plain_finish(f.sh, scope);
    f.store.atomic_script_unpin(hash, key);
    const auto reply = req.reply();
    const bool armed = full ? f.store.snapshot_active() : refused;
    const bool intact = f.store.size() == size && !f.store.atomic_has_record(hash, key) &&
                        f.call({"GET", "a"}) == "$3\r\nold\r\n";
    std::printf("  armed=%d intact=%d reply=%s", armed, intact, reply.c_str());
    out.check(armed && intact && !ready &&
                  reply == (full ? "-ERR keyspace insert failed\r\n" : "-ERR out of memory\r\n"),
              full ? "E.X06 capacity" : "E.X06 allocation");
}

int main() {
    require(command_registry_init(false), "registry");
    Results out;
    check_version_error(out, false);
    check_version_error(out, true);
    return out.finish();
}
