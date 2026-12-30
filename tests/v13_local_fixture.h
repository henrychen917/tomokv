#pragma once

#include "src/core/server.h"
#include "src/cmd/command.h"
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace data_test {
using namespace tomo;
using Args = std::vector<std::string>;

inline void require(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "fixture setup failed at %s\n", what);
    std::exit(2);
}

struct Request {
    Op op;
    explicit Request(const Args& args) {
        op.reset();
        for (const auto& arg : args) require(op.push_arg(Slice(arg)), "arguments");
        op.spec = command_lookup(op.cmd_name());
        require(op.spec, "command lookup");
        if (op.spec->first_key > 0) op.hash = FlatStore::hash_key(op.arg(op.spec->first_key));
        if (op.spec->flags & CmdFlags::MultiShard) op.mark_local_xshard();
        op.shard = 0;
    }
    void run(Shard& sh) { op.spec->handler(sh, op); }
    std::string reply() const { return {op.reply.data(), op.reply.size()}; }
};

struct Fixture {
    Shard sh;
    FlatStore& store = sh.store();
    explicit Fixture(TypeLimits types = {}, StreamLimits streams = {}) {
        sh.init_private(nullptr, 0, types, streams);
        sh.set_cached_now_ms(1000);
    }
    std::string call(const Args& args) {
        Request req(args);
        req.run(sh);
        return req.reply();
    }
    KvObj* lookup(Slice key) { return store.find_no_touch(FlatStore::hash_key(key), key); }
    size_t capture() {
        const auto old = store.capacity();
        require(store.snapshot_prepare(1, 1000) == FlatStore::SnapshotWriteResult::Ready &&
                    store.snapshot_mark(0, 1000) && store.snapshot_active(), "capture");
        return store.capacity() - old;
    }
    void preimage(Slice key) {
        for (;;) {
            const auto r = store.snapshot_prepare_write(FlatStore::hash_key(key), key);
            if (r == FlatStore::SnapshotWriteResult::Ready) return;
            require(r == FlatStore::SnapshotWriteResult::Pending, "preimage");
            store.snapshot_progress(1u << 20, 0);
            (void)store.snapshot_take_chunk();
        }
    }
    // D9 can rebuild a full post-cut table. Refuse those allocations during
    // the fill so its fallback reaches the actual probe sentinel. Arm the
    // command separately to prove that its preflight tried to grow.
    void fill_capture(size_t spare) {
        const auto capacity = capture();
        preimage(Slice("a"));
        require(capacity > store.size() + spare, "initial room");
        const auto target = capacity - 1 - spare;
        flatstore_debug_fail_table_allocations(UINT32_MAX);
        for (size_t i = 0; store.size() < target; ++i)
            require(call({"SET", "pad" + std::to_string(i), "p"}) == "+OK\r\n", "fill cut");
        require(store.size() == target && store.snapshot_active() &&
                g_flatstore_table_alloc_failures.load() < UINT32_MAX, "post-cut growth refused");
        flatstore_debug_fail_table_allocations(0);
    }
    void arm_growth() { flatstore_debug_fail_table_allocations(1); }
    void check_growth() {
        require(store.snapshot_active() && !g_flatstore_table_alloc_failures.load(),
                "command reached refused table growth");
    }
    ~Fixture() {
        if (store.snapshot_active()) store.snapshot_cancel();
    }
};

struct Results {
    unsigned ran = 0, failed = 0;
    void check(bool ok, const std::string& name) {
        ++ran;
        failed += !ok;
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", name.c_str());
    }
    int finish() const {
        std::printf("%u/%u passed\n", ran - failed, ran);
        return failed != 0;
    }
};
}  // namespace data_test
