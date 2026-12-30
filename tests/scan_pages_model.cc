// Two pages pause on the real probe chains. Try every order of their steps, one
// insertion, one removal, one dense move and one change of table. At each pin
// a live walk supplies the reference including order, cursors and probe stops.
#include "src/store/flatstore.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <vector>

namespace {
using namespace tomo;
struct Cells {
    struct Slot { uint32_t hash, id; };
    static bool free(Slot s) { return !s.id; }
    static bool live(Slot s) { return s.id && s.id != UINT32_MAX; }
    static uint32_t home(Slot s) { return s.hash; }
    static uint32_t row(Slot s) { return s.id; }
    static void bury(Slot& s) { s.id = UINT32_MAX; }
    static void clear(Slot& s) { s.id = 0; }
    static void move(Slot& to, Slot& from) { to = from; }
};
using Table = SteppedTable<Cells>;
constexpr auto moved = [](Cells::Slot&, uint32_t) {};
using Trace = std::vector<uint64_t>;
void change(Table& table, uint32_t capacity) {
    Table::Growth growth;
    if (!growth.table.allocate(capacity)) std::abort();
    table.install(growth, moved);
}
void add(Table& table, uint32_t hash, uint32_t id) {
    table[table.take(hash, moved)] = {hash, id};
}
uint32_t find(Table& table, uint32_t hash) {
    auto name = table.find(hash, [&](auto slot) { return slot.hash == hash; });
    if (name == Table::npos) std::abort();
    return name;
}
struct Page {
    Table::Scan scan;
    Trace want, seen, selected;
    uint64_t cursor = 0;
    unsigned phase = 0;

    void step(Table& table, bool ignore_slot) {
        if (!phase++) {
            scan = table.pin_scan();
            if (!scan.current(table)) std::abort();  // the direct walk must be reached
            uint64_t next = 0, homes = 0, probes = 0;
            do {
                next = table.scan_step(next, [&](auto s, auto) { want.push_back(s.id); }, homes, probes);
                want.insert(want.end(), {next, homes, probes});
            } while (next);
            return;
        }
        // Keep the original pinned oracle, including probe and home counts.
        // Independently take the production shortcut once per slice.
        const bool live = scan.current(table) ||
            (ignore_slot && scan.first.version->has_saved() && scan.generation == table.generation());
        const auto take = [&](auto i, auto name) {
            if (live && table[name].id != i) std::abort();
            selected.push_back(i);
        };
        do {
            uint64_t next = cursor, h = homes, p = probes;
            next = live ? table.scan_rows(next, take, h, p) : scan.step(next, take, h, p);
            selected.insert(selected.end(), {next, h, p});
            cursor = scan.step(cursor, [&](auto i, auto) { seen.push_back(i); }, homes, probes);
            seen.insert(seen.end(), {cursor, homes, probes});
        } while (phase == 3 && cursor);
        if (phase == 3) scan = {};
    }
    uint64_t homes = 0, probes = 0;

    // Negative control: a writer failed to preserve the slots it just touched.
    void forget() {
        for (auto* part : {&scan.first, &scan.back})
            if (part->version) part->version->saved.clear();
    }
};

using Steps = std::array<char, 10>;
bool run(const Steps& steps, uint32_t from, uint32_t to, char omit) {
    Table table;
    change(table, from);
    add(table, 1, 1);
    add(table, 17, 2);  // collision, so removing 1 leaves a tombstone
    add(table, 7, 3);
    Page a, b;
    for (char step : steps) {
        switch (step) {
            case 'A': a.step(table, omit == 'L'); break;
            case 'B': b.step(table, omit == 'L'); break;
            case 'I': add(table, 33, 4); break;
            case 'D': table.remove(find(table, 1), moved); break;
            case 'N': {
                auto at = find(table, 7);
                if (omit != step) table.renumbering(at);
                table[at].id = 5;
                break;
            }
            case 'R':
                change(table, to);
                table.nudge(moved);
                break;
        }
        if (step == omit && step != 'N') {
            a.forget();
            b.forget();
        }
    }
    return a.want == a.seen && b.want == b.seen &&
           a.want == a.selected && b.want == b.selected;
}
}  // namespace

int main() {
    unsigned orders = 0;
    for (auto [from, to] : {std::pair{8u, 16u}, {16u, 8u}, {16u, 16u}}) {
        Steps steps{'A','A','A','B','B','B','D','I','N','R'};
        do {
            if (!run(steps, from, to, 0)) return 1;
            ++orders;
        } while (std::next_permutation(steps.begin(), steps.end()));
    }
    unsigned controls = 0;
    for (char omit : {'D','I','N','R'}) {
        Steps steps{'A',omit,'A','A','B','B','B'};
        unsigned next = 7;
        for (char step : {'D','I','N','R'}) if (step != omit) steps[next++] = step;
        if (run(steps, 8, 16, omit)) return 1;
        ++controls;
    }
    // Only a slot was saved. The new member must not appear in the old page.
    if (run({'A','I','A','A','B','B','B','D','N','R'}, 8, 16, 'L')) return 1;
    ++controls;
    std::printf("scan pages: %u orders, %u broken controls rejected\n", orders, controls);
}
