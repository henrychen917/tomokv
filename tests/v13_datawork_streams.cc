// Owner-only PEL and XREAD accounting. Replay the persisted representation
// and sweep actual allocation sites on fresh groups.
#include "v13_local_fixture.h"
#include "src/cmd/t_stream.h"

using namespace data_test;
namespace {
size_t calls, requested, fault;
bool armed, hit;
}
void* operator new(size_t n) {
    if (armed) {
        requested += n;
        if (++calls == fault) {
            hit = true;
            throw std::bad_alloc();
        }
    }
    if (auto* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }
void* operator new(size_t n, const std::nothrow_t&) noexcept {
    try { return ::operator new(n); } catch (...) { return nullptr; }
}
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {
const std::string name(4096, 'c');
Args read(const std::string& who, const std::string& after = ">") {
    return {"XREADGROUP", "GROUP", "g", who, "STREAMS", "s", after};
}

void seed(Fixture& f, unsigned n) {
    for (unsigned i = 1; i <= n; ++i)
        require(f.call({"XADD", "s", std::to_string(i)+"-0", "f", "v"}).starts_with('$'), "XADD");
    require(f.call({"XGROUP", "CREATE", "s", "g", "0"}) == "+OK\r\n", "XGROUP");
}

StreamVal& stream(Fixture& f) {
    return *static_cast<StreamVal*>(f.lookup(Slice("s"))->external_ptr());
}

std::string image(void* groups) {
    std::string bytes(stream_groups_snapshot_size(groups), '\0');
    SnapshotSaveCursor cursor;
    SnapshotElementEmitter e{reinterpret_cast<uint8_t*>(bytes.data()), bytes.size()};
    require(stream_groups_snapshot_emit(groups, cursor, e) && e.out == bytes.size(), "save");
    return bytes;
}

void arm(size_t fail_at) {
    requested = calls = 0;
    fault = fail_at;
    hit = false;
    armed = true;
}

std::string run(Fixture& f, const Args& args, size_t fail_at = 0) {
    Request command(args);
    arm(fail_at);
    try {
        command.run(f.sh);
    } catch (const std::bad_alloc&) {
        armed = false;
        return "throw";
    }
    armed = false;
    return command.reply();
}

void pel(Results& results) {
    size_t baseline = 0;
    for (auto who : {std::string("c"), name}) {
        Fixture f;
        seed(f, 64);
        const auto old = f.store.accounted_bytes();
        auto reply = run(f, read(who));
        const auto growth = f.store.accounted_bytes() - old;
        std::printf("M.M31 deliveries=64 name=%zu charged=%zu new_bytes=%zu\n", who.size(), growth, requested);
        require(reply.starts_with("*1\r\n*2\r\n$1\r\ns\r\n*64\r\n"), "delivery");
        if (who == "c") { baseline = growth; continue; }
        results.check(baseline && growth == baseline + good_size(name.size()+1), "M.M31 one long name");
        const auto next = who + "b";
        require(run(f, {"XCLAIM", "s", "g", next, "0", "2-0", "JUSTID"}) ==
                    "*1\r\n$3\r\n2-0\r\n", "claim");
        std::printf("M.M31 single claim new_bytes=%zu\n", requested);
        results.check(requested < who.size()*64, "M.M31 single claim avoids duplicating PEL");
        require(f.call({"XTRIM", "s", "MINID", "2-0"}) == ":1\r\n", "trim");
        const auto snapshot = image(stream(f).groups);
        StreamVal loaded;
        require(stream_groups_snapshot_load(loaded, Slice(snapshot)), "load");
        results.check(image(loaded.groups) == snapshot &&
                      stream_groups_allocation_bytes(loaded.groups) ==
                      stream_groups_allocation_bytes(stream(f).groups), "M.M31 restart bytes and charge");
        std::swap(loaded.groups, stream(f).groups);
        auto claimed = f.call({"XAUTOCLAIM", "s", "g", next, "0", "0", "COUNT", "2", "JUSTID"});
        results.check(claimed.ends_with("*1\r\n$3\r\n1-0\r\n") &&
                          f.call({"XGROUP", "DELCONSUMER", "s", "g", who}) == ":62\r\n" &&
                          f.call({"XACK", "s", "g", "2-0"}) == ":1\r\n" &&
                          f.call({"XPENDING", "s", "g"}).starts_with("*4\r\n:0\r\n"),
                      "M.M31 trim, autoclaim, delete consumer, ACK");
    }

    Fixture limited;
    seed(limited, 3);
    const auto before = image(stream(limited).groups);
    const auto limit = limited.store.accounted_bytes();
    require(limited.store.configure_maxmemory(true, limit, MaxmemoryPolicy::NoEviction, 1), "maxmemory");
    auto refused = limited.call(read(name));
    results.check(refused.starts_with("-OOM") && image(stream(limited).groups) == before &&
                      limited.store.accounted_bytes() == limit, "M.M31 pending reservation, no cursor or consumer leak");

    for (bool history : {false, true}) {
        auto setup = [&](Fixture& f) {
            seed(f, 3);
            if (history) require(f.call(read(name)).starts_with('*'), "seed pending");
        };
        Fixture control;
        setup(control);
        const auto args = read(name, history ? "0" : ">");
        const auto ok = run(control, args);
        const auto sites = calls;
        require(sites && ok.starts_with("*1\r\n"), "successful PEL control");
        unsigned bad = 0;
        for (size_t site = 1; site <= sites; ++site) {
            Fixture f;
            setup(f);
            const auto original = image(stream(f).groups);
            const auto charge = f.store.accounted_bytes();
            const auto response = run(f, args, site);
            require(hit, "PEL allocation reached");
            if (response == ok) {
                bad += image(stream(f).groups) != image(stream(control).groups);
                continue;
            }
            bad += !response.starts_with('-') || image(stream(f).groups) != original ||
                   f.store.accounted_bytes() != charge || f.call(args) != ok;
        }
        std::printf("M.M31 history=%d failure sites=%zu bad=%u\n", history, sites, bad);
        results.check(!bad, "M.M31 all allocation failures preserve metadata and retry");
    }
}

void ranges(Results& results) {
    Fixture f;
    seed(f, 1);
    const Slice key("s");
    auto gather = [&](std::vector<uint8_t>& bytes, uint64_t count, size_t fail_at) {
        arm(fail_at);
        auto result = StreamReadResult::Corrupt;
        try {
            result = stream_xread_gather(f.sh, key, FlatStore::hash_key(key), {}, false, count, bytes);
        } catch (const std::bad_alloc&) {}
        armed = false;
        return result;
    };
    std::vector<uint8_t> tiny, huge;
    require(gather(tiny, 1, 0) == StreamReadResult::Ready &&
            gather(huge, UINT64_MAX, 0) == StreamReadResult::Ready && tiny == huge, "same range");
    const size_t sites = calls;
    std::printf("R.C38 payload=%zu small=%zu large=%zu new_bytes=%zu\n",
                tiny.size(), tiny.capacity(), huge.capacity(), requested);
    results.check(tiny.capacity() == huge.capacity(), "R.C38 range scratch follows live output");
    unsigned bad = 0;
    require(sites, "range allocations");
    for (size_t site = 1; site <= sites; ++site) {
        std::vector<uint8_t> scratch;
        const auto state = gather(scratch, UINT64_MAX, site);
        require(hit, "range allocation reached");
        bad += state != StreamReadResult::Oom || !scratch.empty();
    }
    std::printf("R.C38 allocation sites=%zu bad=%u\n", sites, bad);
    results.check(!bad, "R.C38 no exception or partial data on OOM");
}
} // namespace
int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Results results;
    const std::string focus = argc > 1 ? argv[1] : "";
    if (focus.empty() || focus == "pel") pel(results);
    if (focus.empty() || focus == "range") ranges(results);
    return results.ran ? results.finish() : 2;
}
