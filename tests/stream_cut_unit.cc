// What a trim reads (src/cmd/t_stream.cc, StreamCut), without a server.
//
// A trim drops whole head nodes by their counters and last ID, and reads the records of one node
// at most: the one an exact trim cuts inside. Reading a node copies every record, so the count of
// allocations in a command tells whether it read one. "capped": an XADD with MAXLEN ~ or MINID ~
// on a stream at its cap allocates the same whatever the size of a node. "exact": an exact XTRIM
// allocates the same whether it drops two nodes or seven before the one it cuts inside. Both check
// what is left of the stream as well. "directory": the base IDs of the nodes (StreamIndex) against
// a plain vector, and a stream held at a size, which must never make the directory grow.
#include "v13_local_fixture.h"
#include "src/cmd/t_stream.h"

#include <algorithm>

using namespace data_test;
namespace {
size_t calls;
bool armed;
}  // namespace
void* operator new(size_t n) {
    calls += armed;
    if (auto* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](size_t n) { return ::operator new(n); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

namespace {
std::string id_text(unsigned i) { return std::to_string(i) + "-0"; }

struct Stream {
    Fixture f;
    unsigned node, next = 1;
    explicit Stream(unsigned node_entries)
        : f(TypeLimits{}, StreamLimits{0, node_entries}), node(node_entries) {}
    void fill(unsigned entries) {
        for (unsigned i = 0; i < entries; ++i, ++next)
            require(f.call({"XADD", "s", id_text(next), "field", "value"}).starts_with('$'),
                    "XADD");
    }
    // The reply and the allocations of one command.
    std::pair<std::string, size_t> run(const Args& args) {
        Request command(args);
        calls = 0;
        armed = true;
        command.run(f.sh);
        armed = false;
        return {command.reply(), calls};
    }
    std::string length() { return f.call({"XLEN", "s"}); }
    std::string first() {
        const std::string reply = f.call({"XRANGE", "s", "-", "+", "COUNT", "1"});
        const size_t at = reply.find("-0\r\n");
        require(at != std::string::npos, "first entry");
        return reply.substr(reply.rfind('\n', at) + 1, at + 2 - reply.rfind('\n', at) - 1);
    }
};

std::string integer(uint64_t n) { return ":" + std::to_string(n) + "\r\n"; }

void capped(Results& results) {
    // Eight full nodes and half a ninth: over a cap of eight nodes, but no node can go yet.
    size_t allocations[2][2];
    bool right = true;
    const unsigned sizes[2] = {10, 1000};
    for (unsigned which = 0; which < 2; ++which) {
        const unsigned node = sizes[which];
        Stream s(node);
        s.fill(8 * node + node / 2);
        const std::string cap = std::to_string(8 * node);
        auto added = s.run({"XADD", "s", "MAXLEN", "~", cap, id_text(s.next++), "field", "value"});
        allocations[which][0] = added.second;
        right &= added.first.starts_with('$') && s.length() == integer(8 * node + node / 2 + 1) &&
                 s.first() == "1-0";
        added = s.run({"XADD", "s", "MINID", "~", "1", id_text(s.next++), "field", "value"});
        allocations[which][1] = added.second;
        right &= added.first.starts_with('$') && s.length() == integer(8 * node + node / 2 + 2) &&
                 s.first() == "1-0";
        // The node does go once the stream is a whole node over its cap, and by MINID at once.
        s.fill(node / 2);
        right &= s.run({"XADD", "s", "MAXLEN", "~", cap, id_text(s.next++), "field", "value"})
                     .first.starts_with('$') &&
                 s.length() == integer(8 * node + 3) && s.first() == id_text(node + 1);
        right &= s.run({"XADD", "s", "MINID", "~", id_text(2 * node + 1), id_text(s.next++),
                        "field", "value"})
                     .first.starts_with('$') &&
                 s.length() == integer(7 * node + 4) && s.first() == id_text(2 * node + 1);
    }
    std::printf(
        "capped XADD allocations: MAXLEN ~ %zu (nodes of 10) %zu (nodes of 1000); MINID ~ %zu, %zu\n",
        allocations[0][0], allocations[1][0], allocations[0][1], allocations[1][1]);
    results.check(right, "capped XADD keeps the stream until a whole node can go, then drops it");
    // Reading a node of 1,000 records allocates more than 1,000 times.
    results.check(
        allocations[1][0] < allocations[0][0] + 10 && allocations[1][1] < allocations[0][1] + 10,
        "a capped XADD does not read its head node, whatever its size");
}

void exact(Results& results) {
    constexpr unsigned kNode = 200;
    size_t allocations[2];
    bool right = true;
    const unsigned drops[2] = {2, 7};
    for (unsigned which = 0; which < 2; ++which) {
        Stream s(kNode);
        s.fill(9 * kNode);
        // Leave half of the node after the dropped ones.
        const unsigned keep = 9 * kNode - drops[which] * kNode - kNode / 2;
        const auto trimmed = s.run({"XTRIM", "s", "MAXLEN", std::to_string(keep)});
        allocations[which] = trimmed.second;
        right &= trimmed.first == integer(9 * kNode - keep) && s.length() == integer(keep) &&
                 s.first() == id_text(9 * kNode - keep + 1);
        // The same cut by MINID on what is left, and a trim that has nothing to do.
        right &=
            s.run({"XTRIM", "s", "MINID", id_text(9 * kNode - keep + 11)}).first == integer(10) &&
            s.first() == id_text(9 * kNode - keep + 11) &&
            s.run({"XTRIM", "s", "MAXLEN", std::to_string(keep)}).first == integer(0);
    }
    std::printf("exact XTRIM allocations: %zu dropping 2 nodes, %zu dropping 7 (nodes of %u)\n",
                allocations[0], allocations[1], kNode);
    results.check(right, "exact XTRIM drops whole nodes and cuts inside one");
    // Five more dropped nodes, read record by record, would allocate over a thousand times more.
    results.check(allocations[1] < allocations[0] + kNode,
                  "an exact XTRIM reads only the node it cuts inside");
}
void directory(Results& results) {
    // A plain sorted vector is the model: erase at the front, erase inside, append at the end.
    StreamIndex index;
    std::vector<StreamID> model;
    uint64_t state = 20261224, next = 1;
    auto random = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    auto push = [&] {
        if (index.full()) {
            auto bigger = index.grown();
            index.adopt(bigger);
        }
        const StreamID base{next / 3, next % 3};  // equal milliseconds and equal sequences occur
        ++next;
        index.push_back(base);
        model.push_back(base);
    };
    bool same = true;
    for (unsigned step = 0; step < 200000 && same; ++step) {
        const uint64_t kind = random() % 8;
        if (kind < 4 || model.empty()) {
            push();
        } else if (kind < 7) {
            const size_t n = 1 + random() % std::min<size_t>(model.size(), 3);
            index.pop_front(n);
            model.erase(model.begin(), model.begin() + n);
        } else {
            const size_t at = random() % model.size();
            index.erase(at);
            model.erase(model.begin() + at);
        }
        same = index.size() == model.size() && index.empty() == model.empty();
        // An ID at, between and beyond the bases, searched from the start and from a later entry.
        const StreamID id{random() % (next / 3 + 2), random() % 4};
        const size_t from = model.empty() ? 0 : random() % (model.size() + 1);
        const auto above = [&](const StreamID& base) {
            return id.ms != base.ms ? id.ms < base.ms : id.seq < base.seq;
        };
        same = same &&
               index.after(id) ==
                   size_t(std::find_if(model.begin(), model.end(), above) - model.begin()) &&
               index.after(id, from) ==
                   size_t(std::find_if(model.begin() + from, model.end(), above) - model.begin());
        if (step % 1009 == 0)
            for (size_t i = 0; same && i < model.size(); ++i)
                same = index[i].base_id.ms == model[i].ms && index[i].base_id.seq == model[i].seq;
    }
    results.check(same,
                  "the directory equals a sorted vector through appends, head drops and erases");

    // Held at a size: one node retired for every node added. The storage settles and stays.
    StreamIndex held;
    auto add = [&](uint64_t i) {
        if (held.full()) {
            auto bigger = held.grown();
            held.adopt(bigger);
        }
        held.push_back(StreamID{i, 0});
    };
    constexpr unsigned kNodes = 5000;
    for (unsigned i = 1; i <= kNodes; ++i) add(i);
    for (unsigned i = kNodes + 1; i <= 3 * kNodes; ++i) {
        held.pop_front(1);
        add(i);
    }
    const size_t settled = held.capacity();
    bool steady = true;
    for (unsigned i = 3 * kNodes + 1; i <= 40 * kNodes; ++i) {
        held.pop_front(1);
        steady &= !held.full();  // a full directory would be copied to make room
        add(i);
    }
    std::printf("directory of %u nodes held at that size: capacity %zu\n", kNodes, held.capacity());
    results.check(steady && held.capacity() == settled && settled <= 4 * kNodes &&
                      held.size() == kNodes && held[0].base_id.ms == 39 * kNodes + 1 &&
                      held.after(StreamID{40 * kNodes, 0}) == kNodes,
                  "a directory held at a size never grows and is never copied");
}
}  // namespace

int main(int argc, char** argv) {
    require(command_registry_init(false), "registry");
    Results results;
    const std::string focus = argc > 1 ? argv[1] : "";
    if (focus.empty() || focus == "capped") capped(results);
    if (focus.empty() || focus == "exact") exact(results);
    if (focus.empty() || focus == "directory") directory(results);
    return results.ran ? results.finish() : 2;
}
