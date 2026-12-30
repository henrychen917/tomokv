// Does the checker see what it should? Three ways to ask:
//   1. histories written by hand: the litmus table of docs/ARCHITECTURE.md ("Strict order") and the faults that were found;
//   2. small random histories, right and wrong ones, judged by the search and by trying every order without any shortcut;
//   3. longer random histories made by a run of the model itself, which have to fit, and the same with one fault put in.
#include "lag.h"
#include "program.h"

#include <cstdio>

using namespace history;

namespace {

int failures = 0;

// "1 0 10 SET k0 1 -> OK": client, sent, answered (microseconds), command, reply.
History written(const std::string& lines) {
    std::istringstream in(lines);
    std::string all;
    int n = 0;
    for (std::string line; std::getline(in, line);) {
        if (line.starts_with("#")) { // what holds for the whole history (program.h)
            all += line + "\n";
            continue;
        }
        std::istringstream words(line);
        std::string client, sent, answered, rest;
        if (!(words >> client >> sent >> answered)) continue;
        std::getline(words >> std::ws, rest);
        const size_t arrow = rest.rfind(" -> ");
        all += std::to_string(n++) + " c" + client + " " + sent + " .. " + answered + " " + rest.substr(0, arrow) + "  ->  " + rest.substr(arrow + 4) + "\n";
    }
    std::istringstream text(all);
    return parse_histories(text).at(0);
}

bool fits(const History& h, const std::string& mode) {
    Checker c;
    const Verdict v = c.check(h, mode == "redis" ? Rules::Redis : mode == "strict" ? Rules::Strict : Rules::Relaxed);
    if (mode != "default" || v.kind == Verdict::Fits) return v.kind == Verdict::Fits;
    LagChecker lag;
    return lag.check(h).kind == Verdict::Fits;
}

struct Litmus { const char* name; const char* lines; bool strict, relaxed; }; // whether each order allows it
const Litmus kLitmus[] = {
    {"MP", "1 0 10 SET k0 1 -> OK\n1 0 10 SET k1 1 -> OK\n2 0 4 GET k1 -> \"1\"\n2 5 9 GET k0 -> nil", false, true},
    {"MP, one after the other", "1 0 10 SET k0 1 -> OK\n1 11 20 SET k1 1 -> OK\n2 0 14 GET k1 -> \"1\"\n2 15 30 GET k0 -> nil", false, false},
    {"MP with overwrite", "1 0 20 SET k0 1 -> OK\n1 0 20 SET k1 1 -> OK\n2 0 20 GETSET k1 2 -> \"1\"\n3 0 10 GET k1 -> \"2\"\n3 11 20 GET k0 -> nil", false, true},
    {"WRC", "1 0 30 SET k0 1 -> OK\n2 0 10 GET k0 -> \"1\"\n2 11 20 SET k1 1 -> OK\n3 0 22 GET k1 -> \"1\"\n3 23 30 GET k0 -> nil", false, false},
    {"WRC with INCR", "1 0 30 SET k0 1 -> OK\n2 0 10 INCRBY k0 1 -> 2\n2 11 20 SET k1 1 -> OK\n3 0 22 GET k1 -> \"1\"\n3 23 30 GET k0 -> nil", false, false},
    {"WRC with INCR, all answered", "1 0 9 SET k0 1 -> OK\n2 0 10 INCRBY k0 1 -> 2\n2 11 20 SET k1 1 -> OK\n3 0 22 GET k1 -> \"1\"\n3 23 30 GET k0 -> nil", false, false},
    {"WRC with INCR, a commit under way", "1 0 9 SET k0 1 -> OK\n2 0 10 INCRBY k0 1 -> 2\n2 11 20 SET k1 1 -> OK\n3 0 22 GET k1 -> \"1\"\n3 23 30 GET k0 -> nil\n4 0 40 MSET k2 1 k3 1 -> OK", false, true},
    {"ISA2", "1 0 40 SET k0 1 -> OK\n1 0 40 SET k1 1 -> OK\n2 0 10 GET k1 -> \"1\"\n2 11 20 SET k2 1 -> OK\n3 0 22 GET k2 -> \"1\"\n3 23 30 GET k0 -> nil", false, true},
    {"hand-off", "1 0 10 SET k0 1 -> OK\n2 11 20 GET k0 -> nil", false, false},
    {"hand-off, a commit under way", "1 0 10 SET k0 1 -> OK\n2 11 20 GET k0 -> nil\n3 0 30 MSET k2 1 k3 1 -> OK", false, true},
    {"hand-off, commits without a gap", "1 0 10 SET k0 1 -> OK\n2 22 30 GET k0 -> nil\n3 0 20 MSET k2 1 k3 1 -> OK\n4 15 40 MULTI ; GET k2 ; EXEC -> [\"1\"]", false, true},
    {"hand-off, commits with a gap", "1 0 10 SET k0 1 -> OK\n2 24 30 GET k0 -> nil\n3 0 20 MSET k2 1 k3 1 -> OK\n4 21 40 MULTI ; GET k2 ; EXEC -> [\"1\"]", false, false},
    {"hand-off, the commit came later", "1 0 10 SET k0 1 -> OK\n2 12 20 GET k0 -> nil\n3 11 30 MSET k2 1 k3 1 -> OK", false, false},
    {"coherence across connections", "1 0 40 SET k0 1 -> OK\n2 0 10 GET k0 -> \"1\"\n3 11 20 GET k0 -> nil\n4 0 40 MSET k2 1 k3 1 -> OK", false, false},
    {"SB with waits", "1 0 10 SET k0 1 -> OK\n1 11 20 GET k1 -> nil\n2 0 10 SET k1 1 -> OK\n2 11 20 GET k0 -> nil", false, false},
    {"SB with waits, a commit under way", "1 0 10 SET k0 1 -> OK\n1 11 20 GET k1 -> nil\n2 0 10 SET k1 1 -> OK\n2 11 20 GET k0 -> nil\n3 0 30 MSET k2 1 k3 1 -> OK", false, true},
    {"IRIW with waits", "1 0 40 SET k0 1 -> OK\n2 0 40 SET k1 1 -> OK\n3 0 10 GET k0 -> \"1\"\n3 11 20 GET k1 -> nil\n4 0 10 GET k1 -> \"1\"\n4 11 20 GET k0 -> nil\n5 0 40 MSET k2 1 k3 1 -> OK", false, false},
    {"2+2W", "1 0 10 SET k0 1 -> OK\n1 0 10 SET k1 2 -> OK\n2 0 10 SET k1 1 -> OK\n2 0 10 SET k0 2 -> OK\n3 11 20 GET k0 -> \"1\"\n3 11 20 GET k1 -> \"1\"", false, true},
    {"R", "1 0 20 SET k0 1 -> OK\n1 0 20 SET k1 1 -> OK\n2 0 10 GETSET k1 2 -> \"1\"\n2 11 20 GET k0 -> nil", false, true},
    {"S", "1 0 20 SET k0 2 -> OK\n1 0 20 SET k1 1 -> OK\n2 0 10 GET k1 -> \"1\"\n2 11 20 SET k0 1 -> OK\n3 21 30 GET k0 -> \"2\"", false, true},
    {"INCR reveal", "1 0 20 SET k0 1 -> OK\n1 0 20 SET k1 1 -> OK\n2 0 10 INCRBY k1 1 -> 2\n2 11 20 GET k0 -> nil", false, true},
    {"MP, pipelined reader", "1 0 20 SET k0 1 -> OK\n1 0 20 SET k1 1 -> OK\n2 0 20 GET k1 -> \"1\"\n2 0 20 GET k0 -> nil", true, true},
    {"SB, pipelined", "1 0 20 SET k0 1 -> OK\n1 0 20 GET k1 -> nil\n2 0 20 SET k1 1 -> OK\n2 0 20 GET k0 -> nil", true, true},
    {"LB, pipelined", "1 0 20 GET k0 -> \"1\"\n1 0 20 SET k1 1 -> OK\n2 0 20 GET k1 -> \"1\"\n2 0 20 SET k0 1 -> OK", true, true},
    {"MGET of ordered writes", "1 0 20 SET k0 1 -> OK\n1 0 20 SET k1 1 -> OK\n2 0 20 MGET k1 k0 -> [\"1\" nil]", false, true},
    {"torn atomic group", "1 0 20 MSET k0 1 k1 1 -> OK\n2 0 20 MGET k0 k1 -> [\"1\" nil]", false, false},
    {"torn atomic group, a commit under way", "1 0 9 MSET k0 1 k1 1 -> OK\n2 10 20 MGET k0 k1 -> [\"1\" nil]\n3 0 30 MSET k2 1 k3 1 -> OK", false, false},
    {"two reads of several keys disagree", "1 0 40 SET k0 1 -> OK\n2 0 40 SET k1 1 -> OK\n3 0 40 MGET k0 k1 -> [\"1\" nil]\n4 0 40 MGET k0 k1 -> [nil \"1\"]", false, true},
    {"two reading transactions disagree", "1 0 40 SET k0 1 -> OK\n2 0 40 SET k1 1 -> OK\n3 0 40 MULTI ; GET k0 ; GET k1 ; EXEC -> [\"1\" nil]\n4 0 40 MULTI ; GET k0 ; GET k1 ; EXEC -> [nil \"1\"]", false, false},
    {"an own write is seen", "1 0 20 SET k0 1 -> OK\n1 0 20 GET k0 -> nil", false, false},
    {"an own write is seen, a commit under way", "1 0 10 SET k0 1 -> OK\n1 11 20 GET k0 -> nil\n3 0 30 MSET k2 1 k3 1 -> OK", false, false},
    {"WATCH, a lost update", "1 0 10 SET k0 5 -> OK\n2 11 12 WATCH k0 -> OK\n2 13 14 GET k0 -> \"5\"\n1 15 20 SET k0 6 -> OK\n2 21 30 MULTI ; SET k0 7 ; EXEC -> [OK]", false, false},
    {"WATCH, an abort", "1 0 10 SET k0 5 -> OK\n2 11 12 WATCH k0 -> OK\n2 13 14 GET k0 -> \"5\"\n1 15 20 SET k0 6 -> OK\n2 21 30 MULTI ; SET k0 7 ; EXEC -> nil", true, true},
    {"WATCH, an abort without a cause", "1 0 10 SET k0 5 -> OK\n2 11 12 WATCH k0 -> OK\n2 13 14 GET k0 -> \"5\"\n2 21 30 MULTI ; SET k0 7 ; EXEC -> nil", false, false},
    {"WATCH reads an old value, a commit under way", "1 0 10 SET k0 6 -> OK\n3 0 40 MSET k2 1 k3 1 -> OK\n2 11 12 WATCH k0 -> OK\n2 13 14 GET k0 -> nil\n2 21 30 MULTI ; SET k0 7 ; EXEC -> [OK]", false, false},
    // Found by this test or shortly before it, December 2026
    {"MSET lost to an APPEND", "1 0 20 MSET k0 7 k1 7 -> OK\n2 0 20 APPEND k0 9 -> 1\n3 21 30 MGET k0 k1 -> [\"9\" \"7\"]", false, false},
    {"half of a FLUSHDB", "0 0 5 MSET k0 1 k1 1 -> OK\n1 6 20 FLUSHDB -> OK\n2 6 20 MULTI ; GET k0 ; GET k1 ; EXEC -> [\"1\" nil]", false, false},
    {"LMPOP passes a key that is full", "0 0 5 RPUSH k1 1 -> 1\n1 6 20 COPY k1 k0 -> 1\n2 6 20 LMPOP 2 k0 k1 LEFT -> [\"k1\" [\"1\"]]", false, false},
    {"BLPOP passes a key that is full", "0 0 5 RPUSH k1 1 -> 1\n1 6 20 COPY k1 k0 -> 1\n2 6 20 BLPOP k0 k1 0 -> [\"k1\" \"1\"]", false, false},
    {"BLPOP waited, both keys are filled at once and it takes from the second", "1 0 30 BLPOP k0 k1 0 -> [\"k1\" \"2\"]\n2 11 20 MULTI ; RPUSH k0 1 ; RPUSH k1 2 ; EXEC -> [1 1]", false, false},
    {"BLPOP waited, both keys are filled at once and it takes from the first", "1 0 30 BLPOP k0 k1 0 -> [\"k0\" \"1\"]\n2 11 20 MULTI ; RPUSH k1 2 ; RPUSH k0 1 ; EXEC -> [1 1]", true, true},
    {"BLPOP waited, the second key is filled before the first and it takes from the second", "1 0 30 BLPOP k0 k1 0 -> [\"k1\" \"2\"]\n2 11 15 RPUSH k1 2 -> 1\n2 16 20 RPUSH k0 1 -> 1", true, true},
    {"BLPOP waited, the first key is filled before the second and it takes from the second", "1 0 30 BLPOP k0 k1 0 -> [\"k1\" \"2\"]\n2 11 15 RPUSH k0 1 -> 1\n2 16 20 RPUSH k1 2 -> 1", false, false},
    {"an own write on half of a group", "1 0 20 MSET k0 1 k1 1 -> OK\n2 0 20 INCRBY k0 1 -> 2\n2 0 20 MGET k0 k1 -> [\"2\" nil]", false, false},
    {"KEYS names a key twice", "0 0 5 SET k0 1 -> OK\n1 6 20 DEL k0 -> 1\n2 6 20 KEYS * -> [\"k0\" \"k0\"]", false, false},
    {"XREAD sees both sides of a RENAME", "0 0 5 XADD k0 7-* f 1 -> \"7-0\"\n1 6 20 RENAME k0 k1 -> OK\n2 6 20 XREAD STREAMS k0 k1 0 0 -> [[\"k0\" [[\"7-0\" [\"f\" \"1\"]]]] [\"k1\" [[\"7-0\" [\"f\" \"1\"]]]]]", false, false},
    {"a key ends in the middle of an EXEC", "0 0 5 SET k0 1 PX 9 -> OK\n1 9000 9900 MULTI ; EXISTS k0 ; EXISTS k0 ; EXEC -> [1 0]", false, false},
    {"a key ends at its time", "0 0 5 SET k0 1 PX 9 -> OK\n1 8000 8900 GET k0 -> \"1\"\n1 30000 30005 GET k0 -> nil", true, true},
    {"a key ends too late", "0 0 5 SET k0 1 PX 9 -> OK\n1 30000 30005 GET k0 -> \"1\"", false, false},
    {"a key comes back", "0 0 5 SET k0 1 PX 9 -> OK\n1 9000 9100 GET k0 -> nil\n1 9200 9300 GET k0 -> \"1\"", false, false},
    {"a write finds a key gone, a read finds it", "0 0 5 SET k0 1 PX 9 -> OK\n1 9000 9100 PEXPIRE k0 1 -> 0\n1 9000 9100 MGET k0 k1 -> [\"1\" nil]", false, false},
    // A unit that was under way when somebody heard that the key is gone judges by the instant at which it began.
    {"a key comes back for an EXEC under way", "0 0 5 SET k0 1 PX 9 -> OK\n0 6 7 SET k1 1 -> OK\n1 9000 9100 GET k0 -> nil\n1 9200 9300 GET k1 -> \"1\"\n2 9050 9500 MULTI ; INCRBY k1 1 ; EXISTS k0 ; EXEC -> [2 1]", false, true},
    {"a key comes back for an EXEC sent later", "0 0 5 SET k0 1 PX 9 -> OK\n0 6 7 SET k1 1 -> OK\n1 9000 9100 GET k0 -> nil\n1 9200 9300 GET k1 -> \"1\"\n2 9150 9500 MULTI ; INCRBY k1 1 ; EXISTS k0 ; EXEC -> [2 1]", false, false},
    {"a key comes back for its own connection", "0 0 5 SET k0 1 PX 9 -> OK\n0 6 7 SET k1 1 -> OK\n2 9050 9500 GET k0 -> nil\n2 9050 9500 MULTI ; INCRBY k1 1 ; EXISTS k0 ; EXEC -> [2 1]", false, false},
    {"a key comes back for an EXEC that writes, another such had found it gone", "0 0 5 SET k0 1 PX 9 -> OK\n0 6 7 SET k1 1 -> OK\n1 9000 9100 MULTI ; INCRBY k2 1 ; MGET k0 k1 ; EXEC -> [1 [nil \"1\"]]\n2 9050 9500 MULTI ; INCRBY k1 1 ; EXISTS k0 ; EXEC -> [2 1]", false, false},
    {"a read had found it gone, before a write that this EXEC finds", "0 0 5 SET k0 1 PX 9 -> OK\n1 9000 9100 GET k0 -> nil\n1 9101 9102 SET k1 7 -> OK\n2 9050 9500 MULTI ; INCRBY k2 1 ; GET k1 ; EXISTS k0 ; EXEC -> [1 \"7\" 1]", false, false},
    {"the same for an EXEC under way that only reads", "0 0 5 SET k0 1 PX 9 -> OK\n1 9000 9100 GET k0 -> nil\n1 9101 9102 SET k1 7 -> OK\n2 9050 9500 MULTI ; GET k1 ; EXISTS k0 ; EXEC -> [\"7\" 1]", false, true},
    {"a key comes back for an EXEC sent after the answer of the unit that found it gone", "0 0 5 SET k0 1 PX 9 -> OK\n0 6 7 SET k1 1 -> OK\n1 9000 9100 MULTI ; INCRBY k2 1 ; MGET k0 k1 ; EXEC -> [1 [nil \"1\"]]\n2 9150 9500 MULTI ; INCRBY k1 1 ; EXISTS k0 ; EXEC -> [2 1]", false, false},
    {"a key comes back within a connection", "0 0 5 SET k0 1 PX 9 -> OK\n0 6 7 SET k1 1 -> OK\n2 9000 9100 MULTI ; INCRBY k2 1 ; MGET k0 k1 ; EXEC -> [1 [nil \"1\"]]\n2 9050 9500 MULTI ; INCRBY k1 1 ; EXISTS k0 ; EXEC -> [2 1]", false, false},
    {"a key whose time is up has been written since: nobody finds the old value", "0 0 5 SET k0 1 PX 9 -> OK\n0 6 7 SET k1 1 -> OK\n1 9000 9100 MULTI ; SETNX k0 5 ; GET k1 ; EXEC -> [1 \"1\"]\n2 9050 9500 MULTI ; INCRBY k1 1 ; GET k0 ; EXEC -> [2 \"1\"]", false, false},
    {"MGET saw one key before its end, the other much later", "1 0 100 SET k1 5 PX 1 -> OK\n2 3000 3075 APPEND k1 2 -> 1\n2 3862 4000 SET k0 1 -> OK\n3 1000 16000 MGET k0 k1 -> [\"1\" \"5\"]", false, true},
    {"a script and a transaction each before the other", "0 0 5 MSET k0 1 k1 1 -> OK\n1 6 30 EVAL @last 2 k0 k1 5 -> [\"1\" \"1\"]\n2 6 30 MULTI ; GET k1 ; APPEND k0 6 ; EXEC -> [\"1\" 2]", false, false},
    {"a stream that never was", "0 0 5 XADD k0 7-* f 1 -> \"7-0\"\n0 6 9 XADD k0 7-* f 2 -> \"7-1\"\n1 10 20 XADD k0 MAXLEN 2 7-* f 3 -> \"7-2\"\n2 10 20 XREAD BLOCK 0 STREAMS k0 0 -> [[\"k0\" [[\"7-1\" [\"f\" \"2\"]]]]]", false, false},
    // A command that was refused, or whose reply never came
    {"a refused command gives no order to its neighbours", "1 0 40 SET k0 1 -> OK\n1 0 40 MSET k0 2 k1 2 -> (OOM command not allowed)\n1 0 40 GET k1 -> nil\n2 0 10 SET k1 5 -> OK\n2 11 20 GET k0 -> nil", true, true},
    {"a WATCH without a reply", "1 0 - WATCH k0 -> NO REPLY\n1 0 - MULTI ; SET k0 1 ; EXEC -> NO REPLY\n0 50 60 GET k0 -> \"1\"", true, true},
    {"the later of two writes without a reply", "1 0 - APPEND k0 1 -> NO REPLY\n1 0 - APPEND k0 2 -> NO REPLY\n0 50 60 GET k0 -> \"2\"", false, false},
    // The server was killed and has read its log
    {"killed, and the later of two writes is there", "# killed in the middle, started again\n1 0 - APPEND k0 1 -> NO REPLY\n1 0 - APPEND k0 2 -> NO REPLY\n0 50 60 GET k0 -> \"2\"", true, true},
    {"killed, and an answered write is gone", "# killed in the middle, started again\n1 0 9 SET k0 1 -> OK\n0 50 60 GET k0 -> nil", false, false},
    {"killed, and half of an MSET is in the write behind it", "# killed in the middle, started again\n1 0 - MSET k0 1 k1 1 -> NO REPLY\n2 0 - APPEND k0 2 -> NO REPLY\n0 50 60 GET k0 -> \"12\"\n0 61 70 GET k1 -> nil", false, false},
};

// ---- every order, without a shortcut ------------------------------------------------------------------------------------

bool naive(Model& model, const History& h, const std::vector<Mask>& before, Mask done, const State& s) {
    const int n = static_cast<int>(h.ops.size());
    bool all = true;
    for (int i = 0; i < n; i++) {
        if (done >> i & 1) continue;
        all = false;
        if (before[i] & ~done) continue;
        State t = s;
        if (take(model, h.ops[i], t) && naive(model, h, before, done | bit(i), t)) return true;
    }
    return all;
}

// A random history: a few clients with pipelines; an order of the commands is drawn, legal or not, and gives the replies.
History random_history(Rng& rng, int most, bool legal, Rules rules, const std::vector<std::string>& kinds, int fault = 0) {
    History h;
    const int keys = 2 + below(rng, 2), clients = 2 + below(rng, 2), n = 3 + below(rng, most - 2);
    static const std::set<std::string> none;
    Maker maker(rng, keys, false, none);
    h.keys = keys;
    std::vector<long long> clock(clients + 1, 0), last(clients + 1, 0);
    for (int i = 0; i < n; i++) {
        Op op = maker.make(one_of(rng, kinds), kinds)[0];
        op.client = 1 + below(rng, clients);
        long long &t = clock[op.client], &l = last[op.client];
        if (chance(rng, .5)) t = l + 1 + below(rng, 5); // after the reply of the one before; otherwise in the same pipeline
        op.sent = t * 1000;
        l = std::max(l, t + 1 + below(rng, 12));
        op.answered = l * 1000;
        h.ops.push_back(std::move(op));
    }
    std::vector<int> order;
    if (legal) {
        const auto before = predecessors(h, rules);
        Mask done = 0;
        while (static_cast<int>(order.size()) < n) {
            const int i = below(rng, n);
            if ((done >> i & 1) || (before[i] & ~done)) continue;
            order.push_back(i);
            done |= bit(i);
        }
    } else {
        for (int i = 0; i < n; i++) order.push_back(i);
        std::shuffle(order.begin(), order.end(), rng);
    }
    Model model;
    State s;
    const int hurt = fault ? below(rng, n) : -1;
    for (int i : order) {
        Op& op = h.ops[i];
        State before = s;
        std::vector<Reply> out;
        for (const Command& c : op.commands) out.push_back(model.run(c, s, Reply{}));
        op.got = op.exec ? array(std::move(out)) : out[0];
        if (i == hurt && fault == 1) s = before;   // its effect is lost
        if (i == hurt && fault == 2)               // only half of it is seen: the lower keys keep what they held
            for (int k = 0; k < keys / 2 + 1; k++) s.key[k] = before.key[k];
    }
    return h;
}

const std::vector<std::string> kSmallKinds{"set", "get", "append", "incr", "mset", "mget", "del", "deln", "existsn", "rename", "copy", "setnx", "msetnx", "getset", "exec", "eval", "readeval"};

} // namespace

int main(int argc, char** argv) {
    const double scale = argc > 1 ? std::atof(argv[1]) : 1;
    for (const Litmus& l : kLitmus) {
        const History h = written(l.lines);
        const bool strict = fits(h, "strict"), relaxed = fits(h, "default");
        if (strict == l.strict && relaxed == l.relaxed) continue;
        printf("FAIL %s: strict order %s, default order %s\n", l.name, strict ? "allows it" : "forbids it", relaxed ? "allows it" : "forbids it");
        failures++;
    }
    printf("%zu histories by hand\n", std::size(kLitmus));

    Rng rng(1);
    int right = 0, wrong = 0;
    for (int i = 0; i < 60000 * scale; i++) {
        const Rules rules = static_cast<Rules>(below(rng, 3));
        const History h = random_history(rng, 7, chance(rng, .3), rules, kSmallKinds);
        Checker c;
        const Verdict v = c.check(h, rules);
        Model model;
        const bool every = naive(model, h, predecessors(h, rules), 0, State{});
        (every ? right : wrong)++;
        if (every == (v.kind == Verdict::Fits)) continue;
        printf("FAIL the search says %s and every order says %s (%s)\n%s", v.kind == Verdict::Fits ? "yes" : "no", every ? "yes" : "no", name(rules), text(h).c_str());
        if (++failures > 5) return 1;
    }
    printf("%d small histories with an order and %d without: the search agrees with trying every order\n", right, wrong);

    // Whatever has an order with one moment for each command fits the wider rules of the default order as well; the search
    // for those must not lose any of them.
    int wide = 0;
    for (int i = 0; i < 20000 * scale; i++) {
        const History h = random_history(rng, 12, true, Rules::Relaxed, kSmallKinds);
        LagChecker lag;
        const Verdict v = lag.check(h);
        if (v.kind == Verdict::Fits) { wide++; continue; }
        printf("FAIL the search for the default order loses an order\n%s", text(h).c_str());
        if (++failures > 5) return 1;
    }
    printf("%d longer histories fit the default order\n", wide);

    for (int fault = 1; fault <= 2; fault++) {
        int seen = 0, relaxed = 0, all = 0;
        for (int i = 0; i < 4000 * scale; i++) {
            History h = random_history(rng, 30, true, Rules::Strict, kSmallKinds, fault);
            // A look at the end, as the hunt does it.
            Model model;
            Checker c;
            const Verdict v = c.check(h, Rules::Strict);
            all++;
            seen += v.kind == Verdict::Violation;
            relaxed += !fits(h, "default");
        }
        printf("fault put in (%s): %d of %d histories show it to strict order, %d to the default order\n",
               fault == 1 ? "the effect of one command is lost" : "one command is seen by half", seen, all, relaxed);
        if (seen < all / 6 || relaxed < all / 8) printf("FAIL too few\n"), failures++;
    }
    printf("%s\n", failures ? "FAIL" : "ok");
    return failures != 0;
}
