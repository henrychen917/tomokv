// Single-current-image control for R.C24. The strict and ordinary engines
// must agree on cardinality, raw HLL bytes and the real WATCH registration.
#include "v13_local_fixture.h"
#include "src/cmd/hll.h"

using namespace data_test;
int main() {
    require(command_registry_init(false), "registry");
    Client watcher{-1};
    watcher.set_id(1);
    Fixture f;
    Results results;
    const Slice key("h");
    const auto generation = watcher.next_watch_generation();
    require(f.call({"PFADD", "h", "a", "b"}) == ":1\r\n", "PFADD");
    require(f.sh.watch_add(key, &watcher, generation), "watch");
    for (unsigned count : {2u, 3u}) {
        if (count == 3)
            require(f.call({"PFADD", "h", "c"}) == ":1\r\n", "invalidate");
        const auto before = f.lookup(key)->str_value();
        require(!hll::cache_valid(before), "dirty cache");
        std::string expected(before.p, before.n);
        hll::set_cached_count(expected, count);
        watcher.clear_watch_dirty();
        const std::string answer = ":" + std::to_string(count) + "\r\n";
        const auto prefix = "R.C24 count=" + std::to_string(count);
        results.check(f.call({"PFCOUNT", "h"}) == answer, prefix + " reply");
        results.check(f.lookup(key)->str_value() == Slice(expected), prefix + " image");
        results.check(watcher.watch_dirty(), prefix + " WATCH");
        watcher.clear_watch_dirty();
        results.check(f.call({"PFCOUNT", "h"}) == answer && !watcher.watch_dirty(),
                      prefix + " repeat");
    }
    f.sh.watch_remove(key, &watcher, generation);
    return results.finish();
}
