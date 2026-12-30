// Every order of steps of a shortage of reply memory, on the real rule: net/reply_shortage.h and
// core/client_budget.h decide, this file only moves them. Two workers, three clients, one of which
// may have CLIENT NO-EVICT ON. The script tests/v13_clientmem_model.py also builds this with one
// rule taken out at a time, and each of those has to fail. Proof: docs/design/reply-memory.md.
#include "src/core/client_budget.h"
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

using namespace tomo;
using output_limit::shortage;
using output_limit::Shortage;
using output_limit::storage;
using output_limit::Credit;
using Budget = ClientBudget<2>;
constexpr int W = 2, C = 3;

struct Client {
    Budget::Balance balance;
    uint8_t size, seen;        // replies it holds (with the rest never nothing: its own structures count), and what it held when its worker last put it down
    uint8_t args, lent;        // memory that is not a reply, and values that it only borrows
    uint8_t phase;             // 0 lives, 1 is closing, 2 is freed
    uint8_t promised;
    uint64_t stamp;            // the round in which `seen` was put down
};
struct World {
    alignas(64) unsigned char budget[sizeof(Budget)];
    alignas(64) unsigned char shortage[sizeof(Shortage)];
    unsigned char storage[sizeof(Credit)];
    Client client[C];
    uint64_t reported[W];
    uint8_t reads[W];          // this worker completed the figures and now reads what there is
    int8_t candidate[W];
    uint8_t asks, drains, moves, barren, gave_up, paid;   // paid: what came back since the figures of this round
    uint64_t enough;           // the last round whose reading covered what was lent
};
static int large;              // the size of the larger reply
static int machine, max_asks, max_drains, max_moves;
static bool hog;               // client 0 has NO-EVICT
static World now;
static Budget& budget = *reinterpret_cast<Budget*>(now.budget);
static const char* wrong;

static uint64_t used() {
    uint64_t n = 0;
    for (auto& c : now.client) n += c.phase == 2 ? 0 : c.size + c.args;
    return n;
}
static uint64_t can_give() { return used() >= uint64_t(machine) ? 0 : machine - used(); }
static void put(Client& c, int owner) {
    const uint64_t lent = shortage.watched() ? c.lent : c.balance.lent;
    budget.publish(c.balance, c.phase == 2 ? 0 : c.size + c.args + c.lent, owner, c.phase != 0, lent);
}
static void publish(Client& c) {
    put(c, c.balance.owner);
    if (c.size < c.seen) now.barren = 0;   // only now do the figures say what it gave back
    c.seen = c.size;
    c.stamp = shortage.round;
}
static auto choose(int w, Client* confirm) {
    return budget.choose<Client>([&](auto&& one) {
        for (int i = 0; i < C; ++i) one(i + 1, now.client[i].balance, now.client[i].phase == 0, &now.client[i]);
    }, w, confirm);
}

// A step returns false if it cannot be taken. `own` steps are those of the rule itself: they have
// to come to an end by themselves, whatever clients do or leave.
struct Step { const char* name; bool own; int count; bool (*take)(int); };

static bool ask(int i) {
    Client& c = now.client[i / 2];
    const uint64_t n = i % 2 ? large : 1;
    if (c.phase || now.asks == max_asks) return false;
    ++now.asks;
    bool stored = storage.take(n);      // as LocalCredit::take_now
    if (!stored && !shortage.round) {
        output_limit::follow(can_give());
        shortage.relief(can_give());
        stored = storage.take(n);
    }
    const uint64_t most = std::max(used(), shortage.held.load());
    if (!stored && shortage.lend(n)) {
        stored = true;
        if (now.barren) now.barren = 2;
        if (storage.owed() > most && storage.owed() > shortage.coming) wrong = "lent more than clients hold";
    }
    if (stored) c.size += n;
    else c.phase = 1, now.barren = 0, publish(c);     // the connection that asked is closed
    return true;
}
static bool drain(int i) {
    Client& c = now.client[i];
    if (c.phase || !c.size || c.size + c.args + c.lent < 2 || now.drains == max_drains) return false;
    storage.give(1), ++now.paid;
    return ++now.drains, --c.size, now.barren = 0, true;
}
static bool cron(int i) {              // a figure put down between rounds, or in one
    Client& c = now.client[i];
    if (c.phase || c.seen == c.size) return false;
    return publish(c), true;
}
static bool move(int i) {
    Client& c = now.client[i];
    if (c.phase || now.moves == max_moves) return false;
    for (int w = 0; w < W; ++w) if (now.candidate[w] == i) return false;  // its worker is at it
    ++now.moves;
    put(c, !c.balance.owner);  // put down where it arrives
    if (c.size < c.seen) now.barren = 0;
    c.seen = c.size, c.stamp = shortage.round;
    return true;
}
static bool freed(int i) {
    Client& c = now.client[i];
    if (c.phase != 1) return false;
    c.phase = 2;
    storage.give(c.size);
    if (!c.promised) now.paid += c.size;
    now.barren = 0;
    publish(c);
    if (c.promised) shortage.returned(c.promised);
    return true;
}
static bool report(int w) {
    const uint64_t round = shortage.round;
    if (!round || round == now.reported[w] || now.reads[w]) return false;
    now.reported[w] = round;
    for (auto& c : now.client) if (c.balance.owner == uint32_t(w) && c.phase == 0) publish(c);
    const auto report = budget.report(w, round);
    if (report.first) now.paid = 0;
    now.reads[w] = report.complete;
    return true;
}
static bool settle(int w) {
    if (!now.reads[w]) return false;
    now.reads[w] = false;
    if (can_give() >= storage.owed()) now.enough = now.reported[w];
    budget.settle(now.reported[w], can_give());
    now.candidate[w] = -2;             // it goes on to the choice
    return true;
}
// The choice ended with less owed: it gave up. Do those who may go really hold less than was owed?
static void gave_up(uint64_t owed) {
    uint64_t all = shortage.coming;
    for (auto& c : now.client) if (!c.phase && !c.balance.exempt) all += c.size + c.args;
    if (all >= owed + now.paid) wrong = "gave up though those who may go hold enough";
    now.gave_up = 1;
}
static bool pick(int w) {
    if (now.candidate[w] >= 0 || !shortage.round) { 
        if (now.candidate[w] != -2) return false;
        now.candidate[w] = -1;
        return true;
    }
    if (now.candidate[w] != -2 && !shortage.due(w, now.reported[w])) return false;
    if (now.reported[w] != shortage.round && now.candidate[w] != -2) return false;
    const uint64_t owed = storage.owed();
    const auto c = choose(w, nullptr);
    // A round that found nobody. What is lent after it has to find somebody, unless memory was given back,
    // or the figures say so only since then.
    if (storage.owed() < owed) {
        gave_up(owed);
        if (now.barren == 2) wrong = "lent again though nobody can go";
        now.barren = can_give() < shortage.wanted;   // else it came back after the last reading
    }
    now.candidate[w] = c.client ? int8_t(c.client - now.client) : -1;
    return true;
}
static bool claim(int w) {
    if (now.candidate[w] < 0) return false;
    Client& c = now.client[now.candidate[w]];
    now.candidate[w] = -1;
    if (c.phase == 0) publish(c);
    const uint64_t owed = storage.owed(), coming = shortage.coming, round = shortage.round;
    const auto taken = choose(w, &c);
    if (storage.owed() < owed) gave_up(owed);
    if (!taken.client) return true;
    if (!round || owed <= coming) wrong = "a second victim for one shortage";
    if (now.enough == round) wrong = "a victim though the memory was back";
    if (c.balance.exempt || (hog && &c == now.client)) wrong = "a client with NO-EVICT was chosen";
    for (auto& other : now.client) {
        if (other.phase || (hog && &other == now.client)) continue;
        if (other.seen + other.args > c.size + c.args) wrong = "not the largest";
        if (other.stamp != round) wrong = "chosen before all figures were in";
    }
    if (!(c.size + c.args)) wrong = "a client was chosen that gives nothing back";
    c.phase = 1;
    c.promised = taken.promised;
    now.barren = 0;
    return true;
}

static const Step steps[] = {
    {"ask", false, C * 2, ask}, {"drain", false, C, drain}, {"cron", false, C, cron},
    {"move", false, C, move}, {"freed", true, C, freed}, {"report", true, W, report},
    {"settle", true, W, settle}, {"pick", true, W, pick}, {"claim", true, W, claim}};

static std::string key() {
    std::memcpy(now.shortage, &shortage, sizeof(Shortage));
    std::memcpy(now.storage, &storage, sizeof(Credit));
    return {reinterpret_cast<const char*>(&now), sizeof(World)};
}
static void restore(const std::string& s) {
    std::memcpy(static_cast<void*>(&now), s.data(), sizeof(World));
    std::memcpy(static_cast<void*>(&shortage), now.shortage, sizeof(Shortage));
    std::memcpy(static_cast<void*>(&storage), now.storage, sizeof(Credit));
}

static size_t explore() {
    struct Node { std::vector<uint32_t> own; uint8_t mark = 0; uint32_t from = 0; const char* by = ""; int arg = 0; };
    std::unordered_map<std::string, uint32_t> ids;
    std::vector<const std::string*> states;
    std::vector<Node> nodes;
    const auto id = [&] {
        auto [it, fresh] = ids.try_emplace(key(), uint32_t(states.size()));
        if (fresh) states.push_back(&it->first), nodes.emplace_back();
        return it->second;
    };
    const auto way = [&](uint32_t at) {     // the steps that led to a failure
        std::vector<uint32_t> path;
        for (; at; at = nodes[at].from) path.push_back(at);
        for (size_t i = path.size(); i--;) std::printf("  %s %d\n", nodes[path[i]].by, nodes[path[i]].arg);
    };
    id();
    for (uint32_t at = 0; at < states.size(); ++at) {
        for (const auto& step : steps)
            for (int i = 0; i < step.count; ++i) {
                restore(*states[at]);
                if (!step.take(i)) continue;
                if (wrong) return way(at), std::printf("BROKEN %s (step %s %d)\n", wrong, step.name, i), 0;
                const size_t before = states.size();
                const uint32_t to = id();
                if (states.size() > before) nodes[to].from = at, nodes[to].by = step.name, nodes[to].arg = i;
                if (step.own && to != at) nodes[at].own.push_back(to);
                if (step.own && to == at) return std::printf("BROKEN step %s %d changes nothing, for ever\n", step.name, i), 0;
            }
        restore(*states[at]);
        if (nodes[at].own.empty() && (shortage.round || storage.owed() || shortage.coming))
            return way(at), std::printf("BROKEN the shortage stays: round %d, owed %d, coming %d\n", bool(shortage.round),
                               int(storage.owed()), int(shortage.coming)), 0;
        if (nodes[at].own.empty() && used() > uint64_t(machine) && !now.gave_up)
            return way(at), std::printf("BROKEN more is held than there is, and nobody is asked to go\n"), 0;
        if (states.size() > 40'000'000) return std::printf("INCOMPLETE\n"), 0;
    }
    // The steps of the rule alone always end: there is no circle of them.
    for (uint32_t from = 0; from < nodes.size(); ++from) {
        if (nodes[from].mark) continue;
        std::vector<std::pair<uint32_t, uint32_t>> path{{from, 0}};
        nodes[from].mark = 1;
        while (!path.empty()) {
            auto& [n, next] = path.back();
            if (next == nodes[n].own.size()) { nodes[n].mark = 2; path.pop_back(); continue; }
            const uint32_t to = nodes[n].own[next++];
            if (nodes[to].mark == 1) return std::printf("BROKEN rounds go on for ever\n"), 0;
            if (!nodes[to].mark) nodes[to].mark = 1, path.push_back({to, 0});
        }
    }
    return states.size();
}

// lend() raises `owed` and then looks at the round, finish() ends the round and then looks at
// `owed`. Both in single steps, two lenders and one that finishes, every order.
static bool handshake(int one = 0, int two = 0, int end = 0) {
    if (one == 2 && two == 2 && end == 2) return shortage.round != 0;
    const auto lend = [&](int at) {
        if (!at) ++storage.used;
        else if (storage.owed() > shortage.coming) shortage.open();
    };
    const auto then = [&](int at, int limit, auto&& take, int o, int t, int e) {
        if (at == limit) return true;
        const uint64_t used = storage.used;
        unsigned char before[sizeof(Shortage)];
        std::memcpy(before, &shortage, sizeof(Shortage));
        take();
        const bool good = handshake(o, t, e);
        std::memcpy(static_cast<void*>(&shortage), before, sizeof(Shortage));
        storage.used = used;
        return good;
    };
    return then(one, 2, [&] { lend(one); }, one + 1, two, end) &&
           then(two, 2, [&] { lend(two); }, one, two + 1, end) &&
           then(end, 2, [&] {
               if (!end) shortage.round = 0;
               else if (!HANDSHAKE_OFF && storage.owed() > shortage.coming) shortage.open();
           }, one, two, end + 1);
}

int main() {
    shortage.round = 1;
    storage.used = storage.capacity = 0;
    if (!handshake()) return std::puts("BROKEN a loan that no round knows of"), 1;
    shortage.served = true;
    const std::string blank(sizeof(World), '\0');
    const Shortage fresh{};
    size_t all = 0;
    for (int exempt = 0; exempt < 2; ++exempt)
        for (int kind = 0; kind < 4; ++kind) {
            hog = exempt;
            machine = 5, max_asks = kind == 1 ? 5 : 4, max_drains = kind != 1, max_moves = kind == 2;
            if (kind == 2) max_asks = 3;
            large = kind == 1 ? 20 : 2;     // 20 is more than all of them hold
            std::memcpy(static_cast<void*>(&now), blank.data(), sizeof(World));
            std::memcpy(static_cast<void*>(&shortage), &fresh, sizeof(Shortage));
            shortage.served = true;
            new (now.budget) Budget;
            // In the last kind one client only borrows, and what another holds are arguments.
            const int sizes[C] = {3, kind == 3 ? 0 : 1, kind == 3 ? 0 : 1};
            storage.used = storage.capacity = kind == 3 ? 3 : 5;
            for (int i = 0; i < C; ++i) {
                now.client[i].balance.owner = i % W;
                now.client[i].size = sizes[i];   // the first has grown, and nobody has put that down yet
                now.client[i].lent = kind == 3 && i == 1 ? 4 : 0;
                now.client[i].args = kind == 3 && i == 2 ? 2 : 0;
                budget.publish(now.client[i].balance, 1, i % W, false);
            }
            for (int w = 0; w < W; ++w) now.candidate[w] = -1;
            if (hog) budget.exempt(now.client[0].balance, true);
            const size_t n = explore();
            if (!n) return 1;
            all += n;
        }
    std::printf("PASS %zu states: one victim per shortage, the largest, never one with NO-EVICT; every round ends\n", all);
}
