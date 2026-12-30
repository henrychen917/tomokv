// Deterministic, one failed allocation per fresh owner. Count the allocations on
// a successful call so an unarmed run cannot masquerade as a passing sweep.
#include "v13_local_fixture.h"
#include "src/cmd/hll.h"
#include <new>

using namespace data_test;
namespace {
bool armed = false;
size_t calls, fail_at;
bool hit;
}

void* operator new(size_t size) {
    if (armed && ++calls == fail_at) {
        hit = true;
        throw std::bad_alloc();
    }
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

namespace {
const Slice key("s", 1);
const std::string field(2 * sizeof(std::string), 'f');
const std::string large(kCollectionEmbedMax + 1, 'v');

std::string run(Fixture& f, const Args& args, size_t fault) {
    Request req(args);
    calls = 0;
    hit = false;
    fail_at = fault;
    armed = true;
    bool threw = false;
    try {
        req.run(f.sh);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    armed = false;
    return threw ? "exception" : req.reply();
}

struct State {
    std::string reply, reverse, ttl, pending;
    size_t charge = 0;
    uint64_t added = 0, first = 0, last = 0;
    uint32_t length = 0;
    bool operator==(const State&) const = default;
};
bool index_ok(StreamVal& v) {
    if (v.index.size() != v.nodes.size()) return false;
    for (size_t i = 0; i < v.index.size(); ++i)
        if (v.index[i].base_id.ms != v.nodes[i].base_id.ms ||
            v.index[i].base_id.seq != v.nodes[i].base_id.seq) return false;
    return true;
}
StreamVal& stream(Fixture& f) {
    KvObj* o = f.lookup(key);
    require(o && static_cast<Enc>(o->enc) == Enc::Extern, "external stream");
    return *static_cast<StreamVal*>(o->external_ptr());
}

State state(Fixture& f, const Args& read, bool is_stream) {
    State s;
    s.reply = f.call(read);
    s.charge = f.store.accounted_bytes();
    s.ttl = f.call({"PEXPIRETIME", "s"});
    if (is_stream) {
        auto& v = stream(f);
        s.reverse = f.call({"XREVRANGE", "s", "+", "-"});
        s.pending = f.call({"XPENDING", "s", "g"});
        s.added = v.header.entries_added;
        s.first = v.first_id.ms;
        s.last = v.header.last_id.ms;
        s.length = v.entries();
    } else if (read[0] == "HGETALL") {
        s.pending = f.call({"HPEXPIRETIME", "s", "FIELDS", "1", "a"});
    }
    return s;
}

struct Case {
    std::string name;
    Args write, read;
    std::vector<Args> seed;
    unsigned records = 0;
    bool capture = false;
    void setup(Fixture& f) const {
        for (auto& args : seed) require(!f.call(args).starts_with('-'), "seed aggregate");
        if (records) {
            for (unsigned i = 1; i <= records; ++i)
                require(f.call({"XADD", "s", std::to_string(i) + "-0", "a", large}).starts_with('$'),
                        "seed stream");
            require(f.call({"XGROUP", "CREATE", "s", "g", "0"}) == "+OK\r\n", "group");
            require(f.call({"XGROUP", "CREATECONSUMER", "s", "g", "c"}) == ":1\r\n",
                    "consumer");
            if (name == "first")
                require(f.call({"XTRIM", "s", "MAXLEN", "0"}) == ":1\r\n", "empty stream");
            require(index_ok(stream(f)), "seed index");
        }
        require(f.call({"PEXPIREAT", "s", "9000"}) == ":1\r\n", "ttl");
        if (capture) {
            f.capture();
            f.preimage(key);
        }
    }
};

void sweep(Results& results, const Case& test) {
    TypeLimits limits;
    limits.list = list_compact_limit(1);
    StreamLimits nodes{0, 2};
    Fixture control(limits, nodes);
    test.setup(control);
    const auto success = run(control, test.write, 0);
    const auto sites = calls;
    require(!success.empty() && success != "exception" && success.front() != '-', "control reply");
    require(sites > 0, "control allocated");
    const State committed = state(control, test.read, test.records);
    size_t changed = 0, escaped = 0, index_errors = 0, header_errors = 0, missed = 0;
    for (size_t i = 1; i <= sites; ++i) {
        Fixture f(limits, nodes);
        test.setup(f);
        const State before = state(f, test.read, test.records);
        const auto reply = run(f, test.write, i);
        if (!hit) ++missed;
        if (reply == "exception") ++escaped;
        if (test.records && !index_ok(stream(f))) {
            ++index_errors;
            continue;  // do not traverse an inconsistent index
        }
        const State after = state(f, test.read, test.records);
        if (reply == success) {
            if (after != committed) ++changed;
        } else {
            if (after.last != before.last || after.added != before.added) ++header_errors;
            if (after != before || !reply.starts_with('-') ||
                reply.find("corrupt") != std::string::npos) {
                ++changed;
                continue;
            }
            if (f.call(test.write) != success || state(f, test.read, test.records) != committed)
                ++changed;
        }
        if (test.capture) require(f.store.snapshot_active(), "capture remains active");
    }
    std::printf("  sites=%zu unarmed=%zu changed/retry=%zu exceptions=%zu header=%zu index=%zu\n",
                sites, missed, changed, escaped, header_errors, index_errors);
    results.check(!changed && !escaped && !index_errors && !header_errors && !missed, test.name);
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    Results results;
    const Args range{"XRANGE", "s", "-", "+"};
    sweep(results, {"rollover", {"XADD", "s", "3-0", field, large}, range, {}, 2, true});
    sweep(results, {"first", {"XADD", "s", "2-0", field, large}, range, {}, 1});
    sweep(results, {"in-node", {"XADD", "s", "2-0", field, large}, range, {}, 1});
    sweep(results, {"trim", {"XTRIM", "s", "MAXLEN", "1"}, range, {}, 4});
    sweep(results, {"PEL", {"XCLAIM", "s", "g", "c", "0", "1-0", "2-0", "FORCE", "JUSTID"},
                    range, {}, 2});
    sweep(results, {"list", {"RPUSH", "s", large, large}, {"LRANGE", "s", "0", "-1"},
                    {{"RPUSH", "s", large, "a"}}});
    sweep(results, {"hash", {"HSET", "s", "a", large, "b", large}, {"HGETALL", "s"},
                    {{"HSET", "s", "a", "one", "keep", large},
                     {"HPEXPIREAT", "s", "5000", "FIELDS", "1", "a"}}});
    sweep(results, {"set", {"SADD", "s", field, large}, {"SMEMBERS", "s"},
                    {{"SADD", "s", large + "a"}}});
    sweep(results, {"zset", {"ZADD", "s", "2", field, "3", large}, {"ZRANGE", "s", "0", "-1"},
                    {{"ZADD", "s", "1", large + "a"}}});
    {
        Fixture f;
        require(f.call({"PFADD", "s", "one", "two"}) == ":1\r\n", "HLL");
        const auto old = f.call({"GET", "s"});
        const auto got = run(f, {"PFCOUNT", "s"}, 1);
        results.check(hit && got == ":2\r\n" && old == f.call({"GET", "s"}), "PFCOUNT cache OOM");
    }
    {
        Fixture f;
        require(f.call({"HSET", "s", "f", "lapsed", "keep", "one"}) == ":2\r\n", "hash");
        require(f.call({"HPEXPIREAT", "s", "1100", "FIELDS", "1", "f"}) == "*1\r\n:1\r\n", "expiry");
        f.sh.set_cached_now_ms(1101);
        const auto got = run(f, {"HGET", "s", "f"}, 1);
        results.check(!hit && got == "$-1\r\n" &&
                          f.call({"HLEN", "s"}) == ":1\r\n", "field reap needs no scratch allocation");
    }
    return results.finish();
}
