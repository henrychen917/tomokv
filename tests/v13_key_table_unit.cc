// Exhaust the shuffles of three owner's lines, including table growth
// under live handles. No server or external allocator.
#include "src/cmd/txn_key_table.h"
#include <array>
#include <cstdio>
#include <cstdlib>

using namespace tomo;
namespace {
int refuse = -1;
bool failed = false;
void check(bool ok) {
    if (!ok) std::abort();
}
}
void* operator new(size_t bytes) {
    if (refuse >= 0 && refuse-- == 0) {
        failed = true;
        throw std::bad_alloc();
    }
    if (auto* p = std::malloc(bytes)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }

// Force collisions, including with the whole-shard name and across namespaces.
uint64_t TxnKeyName::hash_slice(Slice) { return 0; }
namespace {
const std::array<TxnKeyName, 3> names{
    TxnKeyName{}, TxnKeyName(std::string("\0k", 2)), TxnKeyName(std::string("\1k", 2))};
const TxnKeyName next_name(std::string("\1n", 2));

void shuffle(const std::array<unsigned, 12>& order) {
    TxnKeyTable table;
    std::array<unsigned, 3> step{};
    TxnWaiter holder[3], waiter[3];
    for (auto i : order) {
        switch (++step[i]) {
            case 1: {
                auto& q = table[names[i]];
                q.held.emplace_back(TxnReservation{&holder[i]}, &holder[i]);
                holder[i].queue = &q;
                break;
            }
            case 2: {
                auto& q = table[names[i]];
                q.head = q.tail = &waiter[i];
                waiter[i].queue = &q;
                ++q.waiters;
                break;
            }
            case 3: {
                auto& q = table[names[i]];
                q.held.keep(0);
                holder[i].queue = nullptr;
                break;
            }
            case 4: {
                auto& q = table[names[i]];
                q.head = q.tail = nullptr;
                waiter[i].queue = nullptr;
                --q.waiters;
                table.erase(names[i]);
                break;
            }
        }
        size_t live = 0;
        for (unsigned k = 0; k < names.size(); ++k) {
            auto found = table.find(names[k]);
            if (!step[k] || step[k] == 4) {
                check(found == table.end());
                continue;
            }
            ++live;
            check(found != table.end());
            auto& q = found->second;
            check((holder[k].queue == &q) == (step[k] <= 2));
            check((waiter[k].queue == &q) == (step[k] >= 2));
            check(q.held.size() == unsigned(step[k] <= 2));
            if (!q.held.empty()) check(q.held.front().token == &holder[k]);
            check(q.head == (step[k] >= 2 ? &waiter[k] : nullptr));
        }
        check(table.size() == live);
        for (const auto& [name, q] : table) {
            check(live && &table.at(name) == &q);
            --live;
        }
        check(!live);
    }
    // A different physical key on a warmed table must not allocate.
    refuse = 0;
    auto& q = table[next_name];
    q.held.emplace_back(TxnReservation{}, nullptr);
    q.held.keep(0);
    table.erase(next_name);
    check(refuse == 0 && table.empty());
    refuse = -1;
}

// One packed owner can hold any length of key without allocating. A
// second party must take independent ownership before that owner can go.
void pinned_name() {
    TxnKeyTable table;
    table[names[0]];
    table.erase(names[0]);
    std::string bytes("a physical key longer than a short string");
    const auto key = TxnKeyName::borrowed(Slice(bytes.data(), bytes.size(), 7), 0);
    const auto saved = key;
    TxnWaiter holder;
    refuse = 0;
    auto& q = table.open(key, true);
    q.held.emplace_back(TxnReservation{&holder}, &holder);
    holder.queue = &q;
    check(refuse == 0 && table.begin()->first.borrows_name());
    failed = false;
    try {
        table.open(saved, true);
    } catch (const std::bad_alloc&) {
        check(failed);
    }
    refuse = -1;
    check(failed && table.begin()->first.borrows_name() && holder.queue == &table.at(saved));
    int next;
    auto& line = table[saved];
    check(!table.begin()->first.borrows_name());
    line.held.emplace_back(TxnReservation{&next}, nullptr);
    line.held.erase(0);
    holder.queue = nullptr;
    bytes[0] = '!';
    check(table.find(key) == table.end() && table.at(saved).held.front().token == &next);
    line.held.keep(0);
    table.erase(saved);
    check(table.empty());
    std::puts("PASS long pinned name, promotion OOM and owner retirement");
}

void errors() {
    for (int at = 0;; ++at) {
        TxnKeyTable table;
        TxnWaiter holder;
        auto& q = table[names[1]];
        q.held.emplace_back(TxnReservation{&holder}, &holder);
        holder.queue = &q;
        failed = false;
        refuse = at;
        try {
            auto& other = table[TxnKeyName::borrowed(Slice("a name longer than a short string"), 0)];
            other.marks.emplace_back();
            table[names[1]].held.emplace_back(TxnReservation{}, nullptr);
        } catch (const std::bad_alloc&) {
            check(failed);
        }
        refuse = -1;
        auto& after = table[names[1]];
        check(holder.queue == &after && after.held.front().token == &holder);
        check(after.held.size() == (!failed ? 2 : 1));
        holder.queue = nullptr;
        for (auto it = table.begin(); it != table.end();) {
            it->second.held.keep(0);
            it->second.marks.clear();
            it = table.erase(it);
        }
        check(table.empty());
        if (!failed) {
            check(at > 0);
            std::printf("PASS %d allocation failures\n", at);
            break;
        }
    }
}
}  // namespace

int main() {
    std::array<unsigned, 12> order{0,0,0,0, 1,1,1,1, 2,2,2,2};
    unsigned schedules = 0;
    do {
        shuffle(order);
        ++schedules;
    } while (std::next_permutation(order.begin(), order.end()));
    std::printf("PASS %u shuffles of insert, wait, release, remove\n", schedules);
    pinned_name();
    errors();
}
