// Every order of steps of the count of what a worker has under way, on the code itself: PassRequests,
// PassVisit and PassRequestSuspend of src/core/pass_requests.h; this file only plays the connections and
// the clock. Two connections, commands that name 1, 2 or 5 keys and values, one that waits for an event.
// Between any two steps a visit can dispatch, any number of the oldest commands can be answered, a
// connection can go, nothing at all can happen until it is a standstill, and each of these can happen
// inside the pass that serves others while a script runs. After every step the passes that could follow
// are judged. All of it twice, for owners on one cache slice and on several, where a command with one key has
// `price` times as much room. The proof is in docs/design/worker-scheduling.md; tests/v13_underway_model.py also
// builds this without one rule at a time.
#include "src/core/pass_requests.h"
#include "src/core/genthread_pipeline.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>

namespace {
constexpr int N = 2;
constexpr uint32_t kSlots = 3, kAllowance = 6;
uint32_t slots = kSlots;
constexpr uint32_t kLongest = 8;  // a connection that never runs empty names no more than this and one batch
uint32_t price, bound;  // the bound counts where it is more than the allowance
uint32_t most() { return std::max(kAllowance, bound) * price; }

struct Spec { int first_key, last_key; uint32_t flags; };
constexpr Spec one{1, 1, 0}, several{1, -1, tomo::CmdFlags::MultiShard};
struct Op {
    uint32_t words;
    const Spec* spec;
    uint32_t argc() const { return words; }
};
struct Rob {
    uint64_t dispatch, flush;
    Op ops[4];
    uint64_t dispatch_id() const { return dispatch; }
    uint32_t in_flight() const { return uint32_t(dispatch - flush); }
    Op& at(uint64_t id) { return ops[id & 3]; }
};
struct Client {
    Rob r;
    uint32_t its, since;  // what is counted for it, and since which standstill
    uint32_t named;       // what it has named since it was last empty
    bool waits;
    Rob& rob() { return r; }
    uint32_t& under_way() { return its; }
    uint32_t& under_way_since() { return since; }
    bool blocked() const { return waits; }
    uint32_t rlen() const { return 0; }
    uint32_t rpos() const { return 0; }
    uint64_t id() const { return 1; }
    uint32_t last_interaction_s() const { return 0; }
    bool has_input(uint32_t) const { return false; }
    bool closing() const { return false; }
    bool dead() const { return false; }
};
struct World {
    Client c[N];
    uint64_t under_way;
    uint32_t standstills;
};
World now;
const char* wrong;
constexpr uint64_t kPass = 10;  // how long a pass of this worker takes
uint64_t clock_ns;

// What a visit dispatches: the words of each command (its name included); 0 waits for an event.
struct Batch { const char* text; int n; uint32_t words[2]; };
constexpr Batch batches[] = {{"1", 1, {1}}, {"1 key", 1, {2}}, {"5", 1, {6}}, {"5 and 1", 2, {6, 2}},
                             {"1 and 5", 2, {2, 6}}, {"2 and one that waits", 2, {3, 0}}, {"one that waits", 1, {0}}};
constexpr int kBatches = std::size(batches);

bool visit(int i, int b) {
    Client& c = now.c[i];
    const Batch& batch = batches[b];
    if (c.waits || c.r.in_flight() + batch.n > slots || c.named > kLongest * price) return false;
    const uint32_t before = c.since == tomo::pass_requests_local->standstills ? c.its : 0, named = c.named;
    {
    tomo::PassVisit<Client> visit(c, slots - c.r.in_flight());
    for (int k = 0; k < batch.n; ++k) {
        const bool lone = batch.words[k] <= 2;
        c.r.at(c.r.dispatch++) = {std::max(1u, batch.words[k]), batch.words[k] == 1 ? nullptr : lone ? &one : &several};
        c.named += (std::max(2u, batch.words[k]) - 1) * (batch.words[k] == 2 ? 1 : price);
        if (!batch.words[k]) c.waits = true;
    }
    }
    if (!c.waits && c.its != before + c.named - named) wrong = "a command does not count as much as it should";
    return true;
}
bool answer(int i, int n) {  // the oldest ones are done; one that waits is the youngest
    Client& c = now.c[i];
    if (n > int(c.r.in_flight())) return false;
    if (n == int(c.r.in_flight())) c.waits = false;
    c.r.flush += n;
    tomo::pass_answered(c, n);
    if (!c.r.in_flight()) c.named = 0;
    return true;
}
bool go(int i) {
    Client& c = now.c[i];
    tomo::pass_requests_local->forget(c);
    if (c.its) wrong = "a connection that is gone is still counted";
    const uint32_t since = c.since;  // it comes to the next worker with it
    c = {};
    c.since = since;
    return true;
}
// Passes go by, and turns are wanted.
bool ask(tomo::PassRequests& pass, uint64_t ns, bool disk = false) {
    pass.begin();
    pass.at(clock_ns += ns, 0, disk);
    return pass.offer_fresh();
}
bool hang(int) {
    auto& pass = *tomo::pass_requests_local;
    if (pass.under_way < most()) return false;
    pass.pace.learn(kPass);
    ask(pass, 1);
    const auto before = pass.standstills;
    if (!ask(pass, 2 * pass.pace.most())) wrong = "nobody has a turn although all hangs";
    if (pass.standstills == before) wrong = "a standstill that is not counted";
    if (pass.under_way) wrong = "what hangs still counts";
    return true;
}
struct Step { const char* name; int count; bool (*take)(int); };
const Step steps[] = {
    {"dispatch", N * kBatches, [](int x) { return visit(x % N, x / N); }},
    {"answer", N * int(kSlots), [](int x) { return answer(x % N, x / N + 1); }},
    {"go", N, go},
    {"hang", 1, hang},
};

void judge(tomo::PassRequests& pass) {
    uint64_t sum = 0;
    for (Client& c : now.c) {
        const uint32_t part = c.since == pass.standstills ? c.its : 0;
        sum += part;
        if (!c.r.in_flight() && part) wrong = "nothing is under way, and something is counted";
        if (c.waits && part) wrong = "a connection that waits for an event is counted";
        if (part > c.named) wrong = "more is counted than the connection has named";
    }
    if (sum != pass.under_way) wrong = "the worker's count is not the sum of its connections";
    // The passes that can follow. What they change is put back.
    const auto under_way = pass.under_way;
    const auto standstills = pass.standstills;
    pass.pace = {};
    pass.pace.learn(kPass);
    pass.answers = false;
    pass.wanted_ns = 0;
    const uint64_t most = pass.pace.most();
    const bool room = under_way < ::most();
    if (ask(pass, 1) != room) wrong = "the first turn does not follow the count";
    pass.fresh = true;
    if (pass.offer_fresh() != room) wrong = "a second turn does not follow the count";
    if (room) {
        pass.used = pass.allowance;
        if (pass.offer_fresh()) wrong = "a pass gives more turns than its allowance";
        pass.fresh = false;
        if (!pass.offer_fresh()) wrong = "a pass that has spent its allowance on others gives no turn at all";
        // It fills up only now. The time without an answer begins with that.
        pass.wanted_ns = 1;
        pass.offer_fresh();
        pass.under_way = ::most();
        if (ask(pass, 1)) wrong = "a standstill in the pass that finds no room";
    } else {
        if (ask(pass, 2 * most - 1)) wrong = "a turn without room, and it was no standstill yet";
        pass.answers = true;  // one comes that makes no room
        if (ask(pass, 1)) wrong = "a standstill although an answer has just come";
        if (ask(pass, 2 * most - 1)) wrong = "the time does not begin anew with an answer";
        if (!ask(pass, 1)) wrong = "a standstill, and nobody has a turn";
    }
    // Every answer waits for the disk: nobody waits for room.
    pass.under_way = 5 * kAllowance * price;
    pass.wanted_ns = 0;
    if (!ask(pass, 1, true) || pass.standstills != standstills + !room) wrong = "a turn waits for room although the disk answers";
    // A script runs: whoever wants to stop it gets a turn, whatever hangs behind it.
    pass.under_way = ::most();
    {
        tomo::PassRequestSuspend inner;
        tomo::pass_requests_local->begin();
        if (!tomo::pass_requests_local->offer_fresh()) wrong = "nobody can stop the script";
        tomo::pass_requests_local->answers = true;
    }
    if (!pass.answers) wrong = "answers beside a script are forgotten";
    // One pass that takes a thousand times as long does not make the next standstill wait for as long.
    pass.pace = {};
    pass.pace.learn(kPass);
    pass.begin();
    pass.answers = true;
    pass.at(clock_ns += 1000 * kPass, 0, false);
    if (pass.pace.most() != 2 * kPass) wrong = "one long pass counts more than twice";
    // And sleep is no part of a pass.
    pass.answers = true;
    pass.at(clock_ns += 1000 * kPass, 1000 * kPass - 1, false);
    pass.awake_ns = pass.pass_ns = clock_ns;
    if (pass.pace.most() != 2 * kPass) wrong = "sleep makes a pass long";
    pass.answers = false;
    pass.under_way = under_way;
    pass.standstills = standstills;
}

using State = std::string;
State save() {
    World w = now;
    for (Client& c : w.c) {  // only the distance of the two numbers counts
        const auto n = c.r.in_flight();
        Rob r{n, 0, {}};
        for (uint32_t k = 0; k < n; ++k) r.ops[k] = c.r.at(c.r.flush + k);
        c.r = r;
        // Whether its part counts, and not the number of standstills, makes the state.
        const bool counts = c.since == w.standstills;
        if (!counts) c.its = 0;
        c.since = counts;
    }
    w.standstills = 1;
    return State(reinterpret_cast<const char*>(&w), sizeof(w));
}
}  // namespace

static size_t walk() {
    tomo::PassRequests pass;
    pass.allowance = kAllowance;
    pass.price = price;
    pass.bound = bound;
    tomo::pass_requests_local = &pass;
    std::memset(static_cast<void*>(&now), 0, sizeof(now));
    now.standstills = 1;
    std::unordered_map<State, std::pair<State, std::string>> from;
    std::deque<State> open{save()};
    from.emplace(open.front(), std::pair<State, std::string>{});
    while (!open.empty()) {
        const State at = open.front();
        open.pop_front();
        for (const Step& step : steps)
            for (int i = 0; i < step.count; ++i)
                for (const bool nested : {false, true}) {
                    std::memcpy(static_cast<void*>(&now), at.data(), sizeof(now));
                    pass.under_way = now.under_way;
                    pass.standstills = now.standstills;
                    bool taken;
                    if (nested) {
                        tomo::PassRequestSuspend inner;
                        taken = step.take(i);
                    } else taken = step.take(i);
                    if (!taken) continue;
                    now.under_way = pass.under_way;
                    now.standstills = pass.standstills;
                    judge(pass);
                    State next = save();
                    const bool fresh = from.emplace(next, std::pair{at, std::string(step.name) + ' ' + std::to_string(i) +
                                                                            (nested ? " beside a script" : "")}).second;
                    if (wrong) {
                        std::string path;
                        for (State s = next; !from.at(s).second.empty(); s = from.at(s).first)
                            path = from.at(s).second + (path.empty() ? "" : ", ") + path;
                        std::printf("BROKEN: %s after: %s (price %u)\n", wrong, path.c_str(), price);
                        std::exit(1);
                    }
                    if (fresh) open.push_back(std::move(next));
                }
    }
    tomo::pass_requests_local = nullptr;
    return from.size();
}

int main() {
    // One slice; two slices of eight; the sixteenth of 128 workers. A machine that names no slices puts all on one.
    static_assert(tomo::handover_price(8, 8) == 1 && tomo::handover_price(16, 8) == 3 && tomo::handover_price(128, 8) == 4 &&
                  tomo::handover_price(9, 8) == 1 && tomo::handover_price(1, 1) == 1 && tomo::handover_price(2, 1) == 3);
    price = 1;
    size_t states = walk();
    // With few workers more may be under way than one pass takes in.
    bound = kAllowance + 3;
    states += walk();
    bound = 0;
    // The price changes how much a command counts and how much room there is. Two commands per connection show both.
    price = 3, slots = 2;
    states += walk();
    std::printf("%zu states, every claim holds\n", states);
}
