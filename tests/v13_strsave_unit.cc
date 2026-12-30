#include "v13_local_fixture.h"

using namespace data_test;
unsigned long long record_visits, pending_visits;

namespace {
std::string save(KvObj* value, size_t room) {
    const auto& hooks = snapshot_type_hooks(static_cast<Type>(value->type));
    SnapshotSaveCursor cursor;
    uint8_t encoding;
    record_visits = pending_visits = 0;
    require(hooks.begin_save(*value, cursor, encoding) == SnapshotHookStatus::Ok, "begin");
    std::string bytes(cursor.total, '\0');
    while (cursor.offset < cursor.total) {
        const size_t start = cursor.offset, cap = std::min(room, bytes.size() - start);
        size_t written = 0;
        auto* out = reinterpret_cast<uint8_t*>(bytes.data() + start);
        require(hooks.read_save(cursor, out, cap, written) == SnapshotHookStatus::Ok &&
                written && written <= cap && cursor.offset == start + written, "progress");
    }
    return bytes;
}

void visits(Results& results, unsigned n) {
    Fixture f;
    for (unsigned i = 1; i <= n; ++i)
        require(f.call({"XADD", "s", std::to_string(i)+"-0", "f", "v"}).starts_with('$'), "add");
    save(f.lookup(Slice("s")), 1024);
    const auto records = record_visits;
    require(f.call({"XGROUP", "CREATE", "s", "g", "0"}) == "+OK\r\n", "group");
    const auto reply = f.call({"XREADGROUP","GROUP","g","c","STREAMS","s",">"});
    require(reply.starts_with("*1\r\n*2\r\n$1\r\ns\r\n*" + std::to_string(n) + "\r\n"), "PEL");
    const auto bytes = save(f.lookup(Slice("s")), 1024);
    const auto pending = pending_visits, grouped = record_visits;
    std::printf("n=%u records=%llu grouped=%llu pending=%llu\n", n, records, grouped, pending);
    results.check(records == 2*n && grouped == 2*n, "one sizing and one encoding decode");
    // At most one incomplete PEL row per boundary.
    results.check(pending >= 2*n && pending <= 2*n + bytes.size()/1024, "linear PEL");
    results.check(bytes == save(f.lookup(Slice("s")), SIZE_MAX), "same bytes across boundaries");
}

void splits(Results& results) {
    Fixture f;
    const auto check = [&](const char* name) {
        auto* object = f.lookup(Slice(name));
        require(object, name);
        const auto bytes = save(object, SIZE_MAX);
        results.check(!bytes.empty() && bytes == save(object, 1), std::string("byte splits ") + name);
        return bytes;
    };
    const auto run = [&](Args args) {
        const auto reply = f.call(args);
        require(!reply.empty() && reply.front() != '-', args[0].c_str());
    };
    run({"HSET", "h", "a", "v", "b", ""});
    run({"SADD", "ints", "-1", "22", "33"});
    run({"SADD", "set", "a", "b"});
    run({"ZADD", "z", "1", "a", "2", "b"});
    run({"RPUSH", "l", "a", "", "b"});
    run({"XADD", "x", "1-0", "a", "v", "b", ""});
    for (auto name : {"h", "ints", "set", "z", "l", "x"}) check(name);

    const std::string big(2 * kSnapshotChunkBytes + 3, 'v');
    run({"HSET", "h", "c", big});
    run({"HPEXPIREAT", "h", "4000000000000", "FIELDS", "1", "c"});
    run({"SADD", "set", big});
    run({"ZADD", "z", "3", big});
    run({"RPUSH", "l", big, "tail"});
    const auto hash = check("h");
    require(hash.size() == 3*16 + 4 + big.size(), "field deadline widths");
    for (auto name : {"set", "z", "l"}) check(name);

    for (int i = 2; i <= 150; ++i)
        run({"XADD", "x", std::to_string(i)+"-0", "a", "v", "b", ""});
    run({"XTRIM", "x", "MINID", "12-0"});
    run({"XDEL", "x", "50-0"});
    run({"XADD", "x", "151-0", "a", big, "b", "tail"});
    for (auto group : {"a", "b"}) {
        run({"XGROUP", "CREATE", "x", group, "0"});
        for (auto consumer : {"first", "second"})
            run({"XREADGROUP", "GROUP", group, consumer, "COUNT", "5", "STREAMS", "x", ">"});
    }
    check("x");
    results.check(record_visits <= 2*151 && pending_visits >= 40, "split record decoded once");
    f.capture();
    const auto key = Slice("x");
    auto prepare = [&] { return f.store.snapshot_prepare_write(FlatStore::hash_key(key), key); };
    require(prepare() == FlatStore::SnapshotWriteResult::Pending, "preimage started");
    f.store.snapshot_progress(512, 0);
    require(prepare() == FlatStore::SnapshotWriteResult::Pending, "borrow protected");
    f.preimage(key);
    results.check(prepare() == FlatStore::SnapshotWriteResult::Ready, "released after last byte");
}

}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    Results results;
    for (unsigned n : {1000, 2000, 4000, 8000}) visits(results, n);
    splits(results);
    return results.finish();
}
