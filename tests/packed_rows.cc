// The real packed pins, with all orders of two readers, two same-size writes
// and a worker giving up its reference. No listener or scheduler.
#include "v13_local_fixture.h"
#include "src/cmd/long_reply.h"

#include <algorithm>
#include <array>

using namespace data_test;
namespace {
Results results;

std::string text(Slice s) { return {s.p, s.n}; }

KvObj* packed(Fixture& f, std::string_view key) {
    auto* object = f.lookup(Slice(key));
    require(object && CollectionRef(object).encoding() == CollectionEncoding::Compact, "compact");
    return object;
}

PinnedRow row(const PinnedReadPtr& pin, uint64_t i) {
    require(pin && i < pin->count, "row in range");
    return static_cast<PackedRows&>(*pin).row(i);
}

void sharing() {
    Fixture f;
    for (unsigned i = 0; i < 300; ++i)
        for (const char* key : {"h", "copy", "other"})
            require(f.call({"HSET", key, "f" + std::to_string(i),
                            i == 299 && key[0] == 'o' ? "b" : "a"}) == ":1\r\n", "fill");
    release_packed_rows();
    const auto before = output_limit::outstanding();
    auto* hash = packed(f, "h");
    std::vector<PinnedReadPtr> readers;
    readers.push_back(pin_hash(hash));
    const char* original = row(readers.front(), 0).name.p;
    const auto used = output_limit::outstanding();
    bool shared = true;
    for (unsigned i = 1; i < 256; ++i) {
        auto& pin = readers.emplace_back(pin_hash(hash));
        shared &= row(pin, 0).name.p == original;
        pin->next(i, [](PinnedRow) {});
    }
    auto copy = pin_hash(packed(f, "copy"));
    auto hidden = pin_hash(hash, {0, 1, 298});
    results.check(shared && row(copy, 0).name.p == original && used > before &&
                  output_limit::outstanding() == used, "256 readers and an equal key share one charge");
    results.check(hidden->count == 297 && row(hidden, 0).name.p == row(copy, 2).name.p &&
                  text(row(hidden, 296).name) == "f299" && copy->count == 300,
                  "different omitted fields, same block");
    auto other = pin_hash(packed(f, "other"));
    results.check(row(other, 0).name.p != original && text(row(other, 299).value) == "b",
                  "equal length with a different last byte misses");
    other.reset();
    copy.reset();
    hidden.reset();
    auto old = pin_hash(hash);
    require(f.call({"HSET", "h", "f299", "z"}) == ":0\r\n", "replace");
    auto changed = pin_hash(packed(f, "h"));
    results.check(row(old, 0).name.p != row(changed, 0).name.p &&
                  text(row(old, 299).value) == "a" && text(row(changed, 299).value) == "z",
                  "a write keeps the old bytes and gives the next reader new bytes");
    changed.reset();
    old.reset();
    results.check(output_limit::outstanding() == used + (used - before),
                  "only the newest block survives its readers");
    release_packed_rows();
    bool independent = output_limit::outstanding() == used;
    for (unsigned i = 0; i < readers.size(); ++i) {
        unsigned next = i;
        readers[i]->next(300 - i, [&](PinnedRow r) {
            independent &= text(r.name) == "f" + std::to_string(next++) && text(r.value) == "a";
        });
        independent &= next == 300;
    }
    readers.clear();
    results.check(independent && output_limit::outstanding() == before,
                  "idle drops only the worker reference, last reader returns the charge");
}

void views() {
    Fixture f;
    const int16_t integer = 0x4142;
    const std::string binary(reinterpret_cast<const char*>(&integer), sizeof(integer));
    f.call({"SADD", "numbers", std::to_string(integer)});
    f.call({"SADD", "texts", binary});
    auto numbers = pin_set(packed(f, "numbers"));
    auto again = pin_set(packed(f, "numbers"));
    auto strings = pin_set(packed(f, "texts"));
    const auto a = CollectionRef(packed(f, "numbers")).compact();
    const auto b = CollectionRef(packed(f, "texts")).compact();
    require(a.encoded_bytes() == b.encoded_bytes() &&
            !std::memcmp(a.data(), b.data(), a.encoded_bytes()), "identical integer and raw bytes");
    results.check(row(numbers, 0).name.p != row(again, 0).name.p &&
                  text(row(numbers, 0).name) == std::to_string(integer) && text(row(strings, 0).name) == binary,
                  "private number scratch and distinct decoders for identical bytes");
    f.call({"ZADD", "z", "1", "a", "2", "bb", "3", "ccc", "4", "dddd", "5", "eeeee"});
    auto* z = packed(f, "z");
    auto down = pin_zset(z, 4, 3, true);
    auto up = pin_zset(z, 2, 3, false);
    auto all = pin_zset(z, 1, 5, false);
    bool right = down->count == 3 && up->count == 3 && up->bytes == down->bytes &&
                 up->bytes < all->bytes;
    for (unsigned i = 0; i < 3; ++i) {
        const auto expected = row(all, i + 1);
        right &= row(down, 2 - i).name.p == expected.name.p && row(up, i).name.p == expected.name.p;
        down->next(1, [&](PinnedRow r) { right &= r.score == 4 - i && text(r.name) == text(row(all, 3 - i).name); });
        up->next(1, [&](PinnedRow r) { right &= r.score == 2 + i && text(r.name) == text(expected.name); });
    }
    results.check(right, "partial and reverse ZRANGE share the whole first pin's index");

    f.call({"HSET", "h", "f", "v"});
    release_packed_rows();
    const auto capacity = output_limit::storage.capacity.exchange(0);
    const auto spare = std::exchange(output_limit::credit.spare, 0);
    const auto before = output_limit::outstanding();
    const bool refused = !pin_hash(packed(f, "h")) && !pin_set(packed(f, "texts")) &&
                         !pin_zset(z, 1, 5, false);
    const bool unchanged = output_limit::outstanding() == before && !output_limit::shortage.round.load();
    output_limit::credit.spare = spare;
    output_limit::storage.capacity.store(capacity);
    results.check(refused && unchanged && text(row(all, 0).name) == "a",
                  "no credit returns null without a loan or damage to an older pin");
}

// Drive the handlers through their actual one-row grants. Both older
// readers must pause in the body before the write. Finish the newer one
// first, after the worker has given up its reference.
void replies(const Args& fill, const Args& read, const Args& change) {
    Fixture f;
    require(f.call(fill) == ":3\r\n", "three packed rows");
    packed(f, read[1]);
    const auto before = f.call(read);
    require(before.starts_with('*'), "direct packed reply");
    slices::targets = {};
    auto start = [&](Request& r) {
        const auto saved = long_yield_hook;
        long_yield_hook = {};
        long_yield_hook.plain = &r.op;
        r.run(f.sh);
        std::unique_ptr<LongRequest> pin(long_yield_hook.request);
        long_yield_hook = saved;
        require(bool(pin), "a suspended reply");
        pin->work.begin(pin->first);
        const auto header = r.op.reply.size();
        uint64_t used;
        require(!pin->work.run(1, used) && used == 1 && r.op.reply.size() > header,
                "exactly one row before the next step");
        return pin;
    };
    Request a(read), b(read), c(read);
    auto first = start(a);
    auto second = start(b);
    require(f.call(change).starts_with(':'), "change a packed row");
    const auto after = f.call(read);
    require(after.starts_with('*') && after != before, "the direct answer must change");
    auto third = start(c);
    release_packed_rows();
    for (auto* pin : {third.get(), second.get(), first.get()}) {
        uint64_t used;
        unsigned emitted = 1;
        while (!pin->work.run(1, used))
            require(used == 1 && ++emitted <= 3, "one row per grant, at most three rows");
    }
    results.check(a.reply() == before && b.reply() == before && c.reply() == after,
                  read[0] + " preserves both in-flight replies and serves new bytes after a write");
}

void orders() {
    Fixture f;
    std::string steps = "AAABBBIXY";
    size_t tried = 0;
    bool right = true;
    do {
        f.call({"HSET", "h", "a", "0", "b", "0"});
        std::string state = "00";
        struct Reader {
            PinnedReadPtr pin;
            std::string want;
            unsigned next = 0;
        };
        std::array<Reader, 2> readers;
        for (char step : steps) {
            if (step == 'I') {
                release_packed_rows();
            } else if (step == 'X' || step == 'Y') {
                const bool second = step == 'Y';
                state[second] = '1';
                require(f.call({"HSET", "h", second ? "b" : "a", "1"}) == ":0\r\n", "write");
            } else {
                auto& r = readers[step - 'A'];
                if (!r.pin) {
                    r.pin = pin_hash(packed(f, "h"));
                    require(r.pin && r.pin->count == 2, "pin");
                    r.want = state;
                } else {
                    r.pin->next(1, [&](PinnedRow item) {
                        right &= text(item.name) == (r.next ? "b" : "a") &&
                                 text(item.value) == r.want.substr(r.next, 1);
                        ++r.next;
                    });
                }
            }
        }
        for (const auto& r : readers) right &= r.next == 2;
        ++tried;
    } while (std::next_permutation(steps.begin(), steps.end()));
    release_packed_rows();
    results.check(right && tried == 10080, std::to_string(tried) + " orders of pins, slices, idle and writes");
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    sharing();
    views();
    replies({"HSET", "h", "a", "0", "b", "0", "c", "0"}, {"HGETALL", "h"}, {"HSET", "h", "c", "1"});
    replies({"SADD", "s", "a", "b", "c"}, {"SMEMBERS", "s"}, {"SREM", "s", "c"});
    replies({"ZADD", "z", "1", "a", "2", "b", "3", "c"},
            {"ZRANGE", "z", "0", "-1", "WITHSCORES"}, {"ZADD", "z", "4", "b"});
    orders();
    return results.finish();
}
