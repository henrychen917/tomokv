// What the clients of one history send: made at random from a seed, written and read as text.
#pragma once

#include "checker.h"

#include <cmath>
#include <random>
#include <set>
#include <sstream>

namespace history {

using Rng = std::mt19937_64;
inline int below(Rng& rng, int n) { return static_cast<int>(rng() % static_cast<uint64_t>(n)); }
inline bool chance(Rng& rng, double p) { return static_cast<double>(rng() >> 11) / 9007199254740992.0 < p; }
template <class T> const T& one_of(Rng& rng, const std::vector<T>& v) { return v[below(rng, static_cast<int>(v.size()))]; }

struct Batch {
    int wait_us = 0;     // pause before it is sent
    int in_flight = 0;   // it is sent as soon as no more than so many earlier commands are unanswered
    std::vector<Op> ops;
};

struct Program {
    std::vector<std::pair<int, int>> places;   // for each key: which worker, which shard (numbers of classes, not of the server)
    std::vector<std::pair<std::string, long long>> hooks; // DEBUG <name> <value> for the whole history
    int scale = 1;                             // every letter of a value stands for so many bytes: values as long as real ones
    int wide = 1;                              // every element of a collection stands for so many elements
    int databases = 1;                         // 2: the second half of the keys has the names of the first half in another database
    std::vector<Op> start;                     // what the keys hold before the clients begin
    std::vector<std::vector<Batch>> clients;
    std::vector<std::pair<int, std::string>> side; // other commands beside the history: after so many us, DEBUG HANDOFF, BGSAVE ...

    size_t commands() const {
        size_t n = 0;
        for (const auto& c : clients)
            for (const auto& b : c) n += b.ops.size();
        return n;
    }
};

inline std::string text(const Command& c) {
    std::string out;
    for (const auto& a : c.args) out += (out.empty() ? "" : " ") + a;
    return out;
}
inline std::string text(const Op& op) {
    if (!op.exec) return text(op.commands[0]);
    std::string out = "MULTI";
    for (const auto& c : op.commands) out += " ; " + text(c);
    return out + " ; EXEC";
}

inline std::string text(const Program& p) {
    std::string out = "place";
    for (auto [w, s] : p.places) out += " " + std::to_string(w) + ":" + std::to_string(s);
    out += "\n";
    for (const auto& [name, value] : p.hooks) out += "hook " + name + " " + std::to_string(value) + "\n";
    if (p.scale > 1) out += "scale " + std::to_string(p.scale) + "\n";
    if (p.wide > 1) out += "wide " + std::to_string(p.wide) + "\n";
    if (p.databases > 1) out += "databases " + std::to_string(p.databases) + "\n";
    for (const auto& [at, what] : p.side) out += "side +" + std::to_string(at) + " " + what + "\n";
    if (!p.start.empty()) {
        out += "start ";
        for (size_t i = 0; i < p.start.size(); i++) out += (i ? " ; " : "") + text(p.start[i]);
        out += "\n";
    }
    for (size_t c = 0; c < p.clients.size(); c++)
        for (const auto& b : p.clients[c]) {
            out += "c" + std::to_string(c + 1) + " +" + std::to_string(b.wait_us) + (b.in_flight ? "/" + std::to_string(b.in_flight) : "") + " ";
            for (size_t i = 0; i < b.ops.size(); i++) out += (i ? " ; " : "") + text(b.ops[i]);
            out += "\n";
        }
    return out;
}

inline std::vector<Op> parse_ops(const std::string& line) {
    std::vector<Op> out;
    std::vector<std::vector<std::string>> commands(1);
    std::istringstream words(line);
    for (std::string w; words >> w;) {
        if (w == ";") commands.emplace_back();
        else commands.back().push_back(w);
    }
    bool open = false;
    for (auto& args : commands) {
        if (args.empty()) continue;
        if (args[0] == "MULTI") {
            out.emplace_back().exec = true;
            open = true;
        } else if (args[0] == "EXEC") {
            open = false;
            if (out.empty() || out.back().commands.empty()) {
                fprintf(stderr, "an EXEC without a command: %s\n", line.c_str());
                exit(2);
            }
        }
        else {
            if (!open) out.emplace_back();
            out.back().commands.push_back(command(args));
        }
    }
    return out;
}

inline Program parse_program(std::istream& in) {
    Program p;
    for (std::string line; std::getline(in, line);) {
        std::istringstream words(line);
        std::string head;
        if (!(words >> head) || head[0] == '#') continue;
        if (head == "place") {
            for (std::string w; words >> w;) p.places.emplace_back(std::atoi(w.c_str()), std::atoi(w.c_str() + w.find(':') + 1));
        } else if (head == "hook") {
            std::string name;
            long long value;
            words >> name >> value;
            p.hooks.emplace_back(name, value);
        } else if (head == "scale") {
            words >> p.scale;
        } else if (head == "wide") {
            words >> p.wide;
        } else if (head == "databases") {
            words >> p.databases;
        } else if (head == "side") {
            std::string at, rest;
            words >> at;
            std::getline(words >> std::ws, rest);
            p.side.emplace_back(std::atoi(at.c_str() + 1), rest);
        } else if (head == "start") {
            std::string rest;
            std::getline(words, rest);
            p.start = parse_ops(rest);
        } else if (head[0] == 'c' && std::isdigit(static_cast<unsigned char>(head[1]))) {
            const size_t c = std::stoul(head.substr(1));
            if (p.clients.size() < c) p.clients.resize(c);
            std::string at, rest;
            words >> at;
            std::getline(words, rest);
            Batch b;
            b.wait_us = std::atoi(at.c_str() + 1);
            if (const auto slash = at.find('/'); slash != std::string::npos) b.in_flight = std::atoi(at.c_str() + slash + 1);
            b.ops = parse_ops(rest);
            p.clients[c - 1].push_back(std::move(b));
        } else if (head == "end") break;
    }
    const uint32_t placed = (1u << p.places.size()) - 1;
    const auto check = [&](const std::vector<Op>& ops) {
        for (const auto& op : ops)
            for (const auto& c : op.commands)
                if (!c.whole && (c.touches & ~placed)) {
                    fprintf(stderr, "%s: a key without a place (line \"place WORKER:SHARD ...\", one for each key)\n", text(c).c_str());
                    exit(2);
                }
    };
    check(p.start);
    for (const auto& client : p.clients)
        for (const auto& batch : client) check(batch.ops);
    return p;
}

// A recorded history as text, and read again: number, client, microseconds from sent to answered, command, reply.
inline constexpr char kLossy[] = "# killed in the middle, started again"; // each write without a reply is there or lost
inline constexpr char kShared[] = "# other clients were at work on the same server";
inline std::string text(const History& h) {
    std::string out = (h.lossy ? std::string(kLossy) + "\n" : "") + (h.shared ? std::string(kShared) + "\n" : "");
    long long begin = LLONG_MAX;
    for (const auto& op : h.ops)
        if (op.sent) begin = std::min(begin, op.sent); // 0: never sent
    for (size_t i = 0; i < h.ops.size(); i++) {
        const Op& op = h.ops[i];
        char line[96];
        if (!op.sent) snprintf(line, sizeof line, "%4zu  c%d  not sent ..         -  ", i, op.client);
        else if (op.answered == LLONG_MAX) snprintf(line, sizeof line, "%4zu  c%d  %9.1f ..         -  ", i, op.client, static_cast<double>(op.sent - begin) / 1e3);
        else snprintf(line, sizeof line, "%4zu  c%d  %9.1f .. %9.1f  ", i, op.client, static_cast<double>(op.sent - begin) / 1e3, static_cast<double>(op.answered - begin) / 1e3);
        out += line + text(op) + "  ->  " + text(op.got) + "\n";
    }
    return out;
}

inline std::vector<History> parse_histories(std::istream& in) {
    std::vector<History> out;
    int expected = 0;
    bool lossy = false, shared = false;
    for (std::string line; std::getline(in, line);) {
        lossy |= line.starts_with(kLossy);
        shared |= line.starts_with(kShared);
        std::istringstream words(line);
        std::string number, client, sent, dots, answered, rest;
        if (!(words >> number >> client >> sent >> dots >> answered) || dots != ".." || client[0] != 'c') continue;
        if (number == "0") out.emplace_back(), expected = 0, out.back().lossy = lossy, out.back().shared = shared, lossy = shared = false;
        if (out.empty() || std::atoi(number.c_str()) != expected++) continue;
        std::getline(words >> std::ws, rest);
        const size_t arrow = rest.rfind("  ->  ");
        std::vector<Op> ops = parse_ops(rest.substr(0, arrow));
        if (ops.empty()) continue;
        Op op = std::move(ops[0]);
        op.client = std::atoi(client.c_str() + 1);
        op.sent = std::llround(std::stod(sent) * 1e3);
        op.answered = answered == "-" ? LLONG_MAX : std::llround(std::stod(answered) * 1e3);
        size_t at = 0;
        op.got = parse_reply(rest.substr(arrow + 6), at);
        for (const auto& c : op.commands)
            if (!c.whole)
                for (int k : c.keys) out.back().keys = std::max(out.back().keys, k + 1);
        out.back().ops.push_back(std::move(op));
    }
    return out;
}

// ---- making programs ----------------------------------------------------------------------------------------------------

struct Mix {
    std::string name;
    double weight;
    std::vector<std::string> kinds;     // two or three of them are the subject of a history
    std::vector<std::string> watchers;  // these show what the others did
    std::vector<std::string> start;     // kinds for the values at the start
};

inline const std::vector<Mix>& mixes() {
    static const std::vector<Mix> all{
        {"string", 40,
         {"set", "getset", "append", "incr", "del", "setnx", "mset", "msetnx", "deln", "unlink", "rename", "renamenx", "copy", "bitop",
          "getdel", "exec", "watch", "eval", "mget", "existsn", "setget"},
         {"get", "mget", "existsn", "exists", "strlen", "lcs", "readexec", "readeval"}, {"set", "mset", "append"}},
        {"list", 14, {"push", "pop", "lmove", "lmpop", "lrem", "linsert", "ltrim", "lset", "sortstore", "del", "deln", "rename", "copy", "exec", "watch", "evalpush", "evalmove"},
         {"lrange", "llen", "existsn", "readexec"}, {"push"}},
        {"set", 12, {"sadd", "srem", "spop", "smove", "sinterstore", "sunionstore", "sdiffstore", "sortstore", "del", "deln", "rename", "copy", "exec", "watch"},
         {"smembers", "scard", "sinter", "sunion", "sintercard", "existsn", "readexec"}, {"sadd"}},
        {"count", 3, {"pfadd", "pfadd", "pfmerge", "pfmerge", "del", "deln", "rename", "copy", "exec"}, {"pfcount", "pfcount", "existsn", "readexec"}, {"pfadd"}},
        {"sort", 3, {"set", "incr", "mset", "del", "deln", "exec", "sortset", "rename", "append"}, {"sortget", "sortby", "mget"}, {"mset", "sortset", "sortset"}},
        {"hash", 8, {"hset", "hsetnx", "hincr", "hdel", "hpexpire", "hpexpire", "hpersist", "del", "deln", "rename", "copy", "exec", "watch"}, {"hget", "hgetall", "hlen", "hpttl", "readexec"}, {"hset", "hset", "hpexpire"}},
        {"zset", 10, {"zadd", "zincr", "zrem", "zpop", "zunionstore", "zinterstore", "zdiffstore", "zrangestore", "geostore", "del", "deln", "rename", "copy", "exec", "watch"},
         {"zrange", "zcard", "zunion", "zinter", "zdiff", "zintercard", "readexec"}, {"zadd"}},
        {"whole", 12, {"flushdb", "flushall", "set", "append", "mset", "msetnx", "deln", "rename", "copy", "exec", "eval", "incr"},
         {"dbsize", "keys", "randomkey", "mget", "get", "existsn", "readexec", "readeval"}, {"set", "mset"}},
        // Who gets a message sees what its sender did before.
        {"publish", 4, {"publish", "publish", "set", "append", "incr", "mset", "del", "rename", "copy", "exec", "eval"},
         {"get", "mget", "existsn", "readexec", "readeval"}, {"set", "mset"}},
        // Values of kilobytes: zero-copy replies, edits in place, objects outside of the table.
        {"long", 10, {"set", "getset", "append", "append", "setrange", "setrange", "mset", "del", "deln", "rename", "copy", "getdel", "setnx", "bitop", "exec", "evaltext", "watch"},
         {"get", "get", "mget", "getrange", "strlen", "readexec", "readeval"}, {"set", "mset", "append"}},
        {"longlist", 4, {"push", "push", "pop", "lmove", "del", "rename", "copy", "exec", "evalpush", "evalmove"}, {"lrange", "llen", "readexec"}, {"push"}},
        // Collections of thousands of elements: a read of one takes many steps, and others write meanwhile.
        {"widelist", 0, {"push", "push", "pop", "ltrim", "del", "deln", "rename", "copy", "exec"}, {"lrange", "lrange", "llen", "existsn", "readexec"}, {"push"}},
        {"wideset", 0, {"sadd", "srem", "sinterstore", "sunionstore", "sdiffstore", "del", "deln", "rename", "copy", "exec"},
         {"smembers", "smembers", "scard", "sinter", "sunion", "sintercard", "readexec"}, {"sadd"}},
        {"widehash", 0, {"hset", "hset", "hdel", "del", "deln", "rename", "copy", "exec"}, {"hgetall", "hgetall", "hget", "hlen", "readexec"}, {"hset"}},
        {"widezset", 0, {"zadd", "zadd", "zrem", "zpop", "zunionstore", "zinterstore", "zdiffstore", "zrangestore", "del", "deln", "rename", "copy", "exec"},
         {"zrange", "zrange", "zcard", "zunion", "zinter", "zdiff", "readexec"}, {"zadd"}},
        // Two databases: every connection goes from one to the other.
        {"databases", 0, {"swapdb", "swapdb", "movedb", "copydb", "flushall", "set", "append", "incr", "del", "deln", "mset", "msetnx", "rename", "copy", "getset", "exec", "watch", "eval"},
         {"get", "mget", "existsn", "readexec", "readeval"}, {"set", "mset"}},
        {"expiry", 0, {"setpx", "setpx", "pexpire", "persist", "set", "append", "incr", "del", "deln", "rename", "copy", "mset", "getset", "setnx", "exec", "eval", "setkeep"},
         {"get", "mget", "pttl", "exists", "existsn", "strlen", "readexec", "keys"}, {"setpx", "set"}}, // DBSIZE counts keys whose time is up until somebody removes them
        {"blocklist", 0,
         {"blpop", "brpop", "blmove", "blmpop", "push", "push", "exec", "evalpush", "evalmove", "lmove", "rename", "copy", "pop", "del", "flushdb"},
         {"lrange", "llen", "push"}, {"push"}},
        // Whoever waits when the databases change places waits for other keys from then on, with other owners.
        {"blockdatabases", 0, {"swapdb", "swapdb", "movedb", "copydb", "blpop", "brpop", "blmpop", "blmove", "push", "push", "exec", "pop", "del"}, {"lrange", "llen", "push"}, {"push"}},
        {"blockzset", 0, {"bzpop", "bzmpop", "zadd", "zadd", "zadd", "exec", "zunionstore", "rename", "copy", "zrem", "del"},
         {"zrange", "zcard", "zadd"}, {"zadd"}},
        {"stream", 8, {"xadd", "xadd", "xadd", "xdel", "xtrim", "xreadgroup", "xack", "del", "rename", "copy", "exec", "xaddexec"},
         {"xread", "xread", "xrange", "xlen", "xpending"}, {"xgroup", "xadd"}},
        {"blockstream", 0, {"xadd", "xadd", "xadd", "bxread", "bxreadgroup", "xdel", "rename", "copy", "exec"},
         {"xread", "xrange", "xlen", "xpending"}, {"xgroup", "xadd"}},
        {"types", 6, {"set", "push", "sadd", "hset", "zadd", "del", "deln", "rename", "copy", "mset", "exec", "getset", "append"},
         {"get", "lrange", "smembers", "hgetall", "zrange", "mget", "existsn", "readexec"}, {"set", "push", "sadd"}},
    };
    return all;
}

class Maker {
public:
    Maker(Rng& rng, int keys, bool exact_dbsize, const std::set<std::string>& known, int databases = 1)
        : rng_(rng), keys_(keys / databases), databases_(databases), exact_dbsize_(exact_dbsize), known_(known) {}
    bool lifetimes = false; // keys can have some in this history

    // The commands of one kind. WATCH gives several: the transaction comes later on the same connection.
    std::vector<Op> make(const std::string& kind, const std::vector<std::string>& others) {
        choose_database();
        const auto one = [&](std::vector<std::string> args) {
            Op op;
            op.commands.push_back(command(std::move(args)));
            return std::vector<Op>{std::move(op)};
        };
        if (kind == "xaddexec") { // one group of entries for several streams
            Op op;
            op.exec = true;
            for (const auto& k : several(2, keys_)) op.commands.push_back(command({"XADD", k, "7-*", "f", token()}));
            return {std::move(op)};
        }
        if (kind == "exec" || kind == "readexec") return {transaction(kind == "readexec" ? readers(others) : others)};
        if (kind == "watch") {
            std::vector<Op> out = one(with({"WATCH"}, several(1, 2)));
            if (chance(rng_, .4)) out.push_back(one({"GET", out[0].commands[0].args[1]})[0]);
            out.push_back(transaction(others));
            return out;
        }
        return one(plain(kind));
    }

    std::vector<std::string> plain(const std::string& kind) {
        const std::string a = key(), t = token();
        if (kind == "set") return {"SET", a, "5" + t};
        if (kind == "setget") return {"SET", a, "5" + t, "GET"};
        const auto lifetime = [&] { return std::to_string(one_of(rng_, std::vector<int>{1, 2, 4, 9})); };
        if (kind == "setpx") return {"SET", a, "3" + t, "PX", lifetime()};
        if (kind == "setkeep") return {"SET", a, "2" + t, "KEEPTTL"};
        if (kind == "pexpire") return {"PEXPIRE", a, lifetime()};
        if (kind == "persist") return {"PERSIST", a};
        if (kind == "pttl") return {"PTTL", a};
        if (kind == "get") return {"GET", a};
        if (kind == "getset") return {"GETSET", a, "6" + t};
        if (kind == "getdel") return {"GETDEL", a};
        if (kind == "append") return {"APPEND", a, t};
        if (kind == "incr") return {"INCRBY", a, std::to_string(1 + below(rng_, 3))};
        if (kind == "strlen") return {"STRLEN", a};
        if (kind == "del") return {chance(rng_, .8) ? "DEL" : "UNLINK", a};
        if (kind == "deln") return with({"DEL"}, several(2, keys_));
        if (kind == "unlink") return with({"UNLINK"}, several(2, keys_));
        if (kind == "exists") return {"EXISTS", a};
        if (kind == "existsn") return with({chance(rng_, .8) ? "EXISTS" : "TOUCH"}, several(2, keys_));
        if (kind == "setnx") return {"SETNX", a, "4" + t};
        if (kind == "mset" || kind == "msetnx") {
            std::vector<std::string> out{kind == "mset" ? "MSET" : "MSETNX"};
            for (const auto& k : several(2, keys_)) out.push_back(k), out.push_back((kind == "mset" ? "7" : "8") + t);
            return out;
        }
        if (kind == "mget") return with({"MGET"}, several(2, keys_));
        if (kind == "swapdb") return {"SWAPDB", std::to_string(keys_)};
        if (kind == "movedb" || kind == "copydb") {
            const int from = below(rng_, keys_), to = kind == "movedb" ? from : below(rng_, keys_), side = below(rng_, 2) * keys_;
            const std::string source = "k" + std::to_string(from + side), target = "k" + std::to_string(to + keys_ - side);
            if (kind == "movedb") return {"MOVE", source, target};
            return chance(rng_, .7) ? std::vector<std::string>{"COPY", source, target, "REPLACE"} : std::vector<std::string>{"COPY", source, target};
        }
        const auto two = several(2, 2);
        if (kind == "rename") return {"RENAME", two[0], two[1]};
        if (kind == "renamenx") return {"RENAMENX", two[0], two[1]};
        if (kind == "copy") return chance(rng_, .7) ? std::vector<std::string>{"COPY", two[0], two[1], "REPLACE"} : std::vector<std::string>{"COPY", two[0], two[1]};
        const auto store = [&](std::string name) { // destination, then one to three sources; the destination may be among them
            std::vector<std::string> out{std::move(name), a};
            for (const auto& k : several(1, std::min(3, keys_))) out.push_back(k);
            return out;
        };
        if (kind == "bitop") {
            auto out = store("BITOP");
            out.insert(out.begin() + 1, one_of(rng_, std::vector<std::string>{"OR", "XOR", "AND"}));
            return out;
        }
        if (kind == "setrange") return {"SETRANGE", a, std::to_string(below(rng_, 6)), t};
        if (kind == "getrange") return {"GETRANGE", a, std::to_string(below(rng_, 3)), std::to_string(3 + below(rng_, 5))};
        if (kind == "eval" || kind == "readeval" || kind == "evaltext") {
            const bool read = kind == "readeval";
            const auto ks = several(1, std::min(3, keys_));
            const std::string name = read ? "@read" : kind == "evaltext" ? one_of(rng_, std::vector<std::string>{"@append", "@set", "@last", "@some"})
                                                    : one_of(rng_, std::vector<std::string>{"@append", "@incr", "@set", "@last", "@some"});
            std::vector<std::string> out{read && chance(rng_, .5) ? "EVAL_RO" : "EVAL", name, std::to_string(ks.size())};
            out.insert(out.end(), ks.begin(), ks.end());
            if (!read) out.push_back(name == "@incr" ? "1" : name == "@set" ? "9" + t : name == "@some" && chance(rng_, .5) ? "0" : t);
            return out;
        }
        if (kind == "evalpush" || kind == "evalmove") {
            const auto ks = several(kind == "evalmove" ? 2 : 1, std::min(3, keys_));
            std::vector<std::string> out{"EVAL", kind == "evalmove" ? "@move" : "@push", std::to_string(ks.size())};
            out.insert(out.end(), ks.begin(), ks.end());
            if (kind == "evalpush") out.push_back(t);
            return out;
        }
        const auto side = [&] { return std::string(chance(rng_, .5) ? "LEFT" : "RIGHT"); };
        if (kind == "push") return chance(rng_, .75) ? std::vector<std::string>{chance(rng_, .5) ? "LPUSH" : "RPUSH", a, t}
                                                     : std::vector<std::string>{chance(rng_, .5) ? "LPUSH" : "RPUSH", a, t, token()};
        if (kind == "pop") return {chance(rng_, .5) ? "LPOP" : "RPOP", a};
        if (kind == "lrange") return {"LRANGE", a, "0", "-1"};
        if (kind == "lrem") return {"LREM", a, "0", std::to_string(11 + below(rng_, std::max(1, token_)))};
        if (kind == "linsert") return {"LINSERT", a, chance(rng_, .5) ? "BEFORE" : "AFTER", std::to_string(11 + below(rng_, std::max(1, token_))), token()};
        if (kind == "ltrim") return {"LTRIM", a, std::to_string(below(rng_, 2)), std::to_string(1 + below(rng_, 4))};
        if (kind == "lset") return {"LSET", a, std::to_string(below(rng_, 3)), t};
        if (kind == "sortstore") return {"SORTSTORE", two[0], two[1]};
        if (kind == "sortset" || kind == "sortget" || kind == "sortby") { // the last key is the list, the others are what it leads to
            std::vector<std::string> out{kind == "sortset" ? "SORTSET" : kind == "sortget" ? "SORTGET" : chance(rng_, .7) ? "SORTBY" : "SORTTOP", "k" + std::to_string(keys_ - 1)};
            for (int i = 0; i + 1 < keys_; i++) out.push_back("k" + std::to_string(i));
            return out;
        }
        if (kind == "pfadd") return {"PFADD", a, std::string(1, static_cast<char>('a' + below(rng_, 7)))};
        if (kind == "pfcount") return with({"PFCOUNT"}, several(1, std::min(3, keys_)));
        if (kind == "pfmerge") return store("PFMERGE");
        if (kind == "llen") return {"LLEN", a};
        if (kind == "lmove" && chance(rng_, .2)) return {"RPOPLPUSH", two[0], two[1]};
        if (kind == "lmove") return {"LMOVE", two[0], chance(rng_, .85) ? two[1] : two[0], side(), side()};
        if (kind == "lmpop") {
            const auto ks = several(1, keys_);
            auto out = with({"LMPOP", std::to_string(ks.size())}, ks);
            out.push_back(side());
            if (chance(rng_, .4)) out.push_back("COUNT"), out.push_back("2");
            return out;
        }
        // Most blocking pops wait as long as it takes: the driver pushes something for whoever still waits at the end.
        const auto seconds = [&] { return std::string(chance(rng_, .85) ? "0" : "0.02"); };
        if (kind == "blpop" || kind == "brpop" || kind == "bzpop") {
            auto out = with({kind == "blpop" ? "BLPOP" : kind == "brpop" ? "BRPOP" : chance(rng_, .5) ? "BZPOPMIN" : "BZPOPMAX"}, several(1, keys_));
            out.push_back(seconds());
            return out;
        }
        if (kind == "blmove" && chance(rng_, .2)) return {"BRPOPLPUSH", two[0], two[1], seconds()};
        if (kind == "blmove") return {"BLMOVE", two[0], two[1], side(), side(), seconds()};
        if (kind == "blmpop" || kind == "bzmpop") {
            const auto ks = several(1, keys_);
            auto out = with({kind == "blmpop" ? "BLMPOP" : "BZMPOP", seconds(), std::to_string(ks.size())}, ks);
            out.push_back(kind == "blmpop" ? side() : chance(rng_, .5) ? "MIN" : "MAX");
            if (chance(rng_, .4)) out.push_back("COUNT"), out.push_back("2");
            return out;
        }
        const auto member = [&] { return std::string(1, static_cast<char>('a' + below(rng_, 4))); };
        const auto members = [&](std::vector<std::string> out) {
            out.push_back(member());
            if (chance(rng_, .3))
                if (auto m = member(); m != out.back()) out.push_back(std::move(m));
            return out;
        };
        if (kind == "sadd") return members({"SADD", a});
        if (kind == "srem") return members({"SREM", a});
        if (kind == "spop") return {"SPOP", a};
        if (kind == "sintercard") {
            const auto ks = several(2, std::min(3, keys_));
            return with({"SINTERCARD", std::to_string(ks.size())}, ks);
        }
        if (kind == "smembers") return {"SMEMBERS", a};
        if (kind == "scard") return {"SCARD", a};
        if (kind == "smove") return {"SMOVE", two[0], two[1], member()};
        if (kind == "sinterstore") return store("SINTERSTORE");
        if (kind == "sunionstore") return store("SUNIONSTORE");
        if (kind == "sdiffstore") return store("SDIFFSTORE");
        if (kind == "sinter") return with({"SINTER"}, several(2, std::min(3, keys_)));
        if (kind == "sunion") return with({"SUNION"}, several(2, std::min(3, keys_)));
        const auto field = [&] { return "f" + std::to_string(below(rng_, 3)); };
        if (kind == "hset") return {"HSET", a, field(), t};
        if (kind == "hsetnx") return {"HSETNX", a, field(), t};
        if (kind == "hincr") return {"HINCRBY", a, field(), "1"};
        if (kind == "hdel") return {"HDEL", a, field()};
        if (kind == "hpexpire") return {"HPEXPIRE", a, field()};
        if (kind == "hpersist") return {"HPERSIST", a, field()};
        if (kind == "hpttl") return {"HPTTL", a, field()};
        if (kind == "hget") return {"HGET", a, field()};
        if (kind == "hgetall") return {"HGETALL", a};
        if (kind == "hlen") return {"HLEN", a};
        if (kind == "zadd") return {"ZADD", a, t, member()};
        if (kind == "zincr") return {"ZINCRBY", a, "1", member()};
        if (kind == "zrem") return members({"ZREM", a});
        if (kind == "zrange") return {"ZRANGE", a, "0", "-1", "WITHSCORES"};
        if (kind == "zcard") return {"ZCARD", a};
        const auto counted = [&](std::vector<std::string> out) {
            const auto ks = several(1, std::min(3, keys_));
            out.push_back(std::to_string(ks.size()));
            out.insert(out.end(), ks.begin(), ks.end());
            return out;
        };
        if (kind == "zpop") return {chance(rng_, .5) ? "ZPOPMIN" : "ZPOPMAX", a};
        if (kind == "zrangestore") return {"ZRANGESTORE", two[0], two[1], "0", std::to_string(below(rng_, 4) - 1)};
        if (kind == "zdiffstore") return counted({"ZDIFFSTORE", a});
        if (kind == "zunionstore") return counted({"ZUNIONSTORE", a});
        if (kind == "zinterstore") return counted({"ZINTERSTORE", a});
        if (kind == "zunion") return counted({"ZUNION"});
        if (kind == "zintercard") return counted({"ZINTERCARD"});
        if (kind == "zinter" || kind == "zdiff") {
            auto out = counted({kind == "zinter" ? "ZINTER" : "ZDIFF"});
            if (chance(rng_, .5)) out.push_back("WITHSCORES");
            return out;
        }
        if (kind == "geostore") return {"GEOSTORE", two[0], two[1]};
        if (kind == "lcs") return {"LCS", two[0], two[1]};
        if (kind == "randomkey") return {"RANDOMKEY"};
        if (kind == "flushdb") return {"FLUSHDB"};
        if (kind == "publish") return {"PUBLISH", "channel", t};
        if (kind == "flushall") return {"FLUSHALL"};
        if (kind == "dbsize") return exact_dbsize_ ? std::vector<std::string>{"DBSIZE", "NOW"} : std::vector<std::string>{"DBSIZE"};
        if (kind == "keys") return {"KEYS", "*"};
        if (kind == "xadd") return chance(rng_, .8) ? std::vector<std::string>{"XADD", a, "7-*", "f", t} : std::vector<std::string>{"XADD", a, "MAXLEN", "2", "7-*", "f", t};
        const auto id = [&] { return "7-" + std::to_string(below(rng_, 6)); };
        if (kind == "xdel") return {"XDEL", a, id()};
        if (kind == "xtrim") return {"XTRIM", a, "MAXLEN", std::to_string(1 + below(rng_, 3))};
        if (kind == "xrange") return {"XRANGE", a, "-", "+"};
        if (kind == "xlen") return {"XLEN", a};
        if (kind == "xgroup") return {"XGROUP", "CREATE", a, "g", "0", "MKSTREAM"};
        if (kind == "xack") return {"XACK", a, "g", id(), id()};
        if (kind == "xpending") return {"XPENDING", a, "g"};
        const auto milliseconds = [&] { return std::string(chance(rng_, .85) ? "0" : "20"); };
        if (kind == "xreadgroup" || kind == "bxreadgroup") {
            std::vector<std::string> out{"XREADGROUP", "GROUP", "g", std::string(1, static_cast<char>('x' + below(rng_, 3))), "COUNT", std::to_string(1 + below(rng_, 3))};
            if (kind == "bxreadgroup") out.push_back("BLOCK"), out.push_back(milliseconds());
            out.insert(out.end(), {"STREAMS", a, ">"});
            return out;
        }
        if (kind == "xread" || kind == "bxread") {
            std::vector<std::string> out{"XREAD"};
            if (chance(rng_, .3)) out.push_back("COUNT"), out.push_back("2");
            if (kind == "bxread") out.push_back("BLOCK"), out.push_back(milliseconds());
            out.push_back("STREAMS");
            const auto ks = several(1, keys_);
            out.insert(out.end(), ks.begin(), ks.end());
            for (size_t i = 0; i < ks.size(); i++) out.push_back(chance(rng_, .6) ? "0" : id());
            return out;
        }
        fprintf(stderr, "no such kind: %s\n", kind.c_str());
        exit(2);
    }

    std::string key() { return "k" + std::to_string(first_ + below(rng_, keys_)); }
    void choose_database() {
        if (databases_ > 1) first_ = below(rng_, databases_) * keys_;
    }

private:
    Rng& rng_;
    int keys_, databases_, first_ = 0; // so many in each database; the first one of that which is chosen
    bool exact_dbsize_;
    const std::set<std::string>& known_;
    int token_ = 0;

    std::string token() { return std::to_string(11 + token_++ % 89); } // unlike the others of its history
    std::vector<std::string> several(int least, int most) {
        std::vector<std::string> all;
        for (int i = 0; i < keys_; i++) all.push_back("k" + std::to_string(first_ + i));
        std::shuffle(all.begin(), all.end(), rng_);
        most = std::max(least, std::min(most, keys_));
        all.resize(std::min(keys_, least + below(rng_, most - least + 1)));
        return all;
    }
    static std::vector<std::string> with(std::vector<std::string> head, const std::vector<std::string>& tail) {
        head.insert(head.end(), tail.begin(), tail.end());
        return head;
    }
    static std::vector<std::string> readers(const std::vector<std::string>& kinds) {
        std::vector<std::string> out;
        for (const auto& k : kinds)
            for (const char* r : {"get", "mget", "existsn", "exists", "strlen", "getrange", "keys", "dbsize", "pttl", "lrange", "llen", "smembers", "scard", "sinter", "sunion", "sintercard", "pfcount", "sortget", "sortby",
                                  "hget", "hgetall", "hlen", "hpttl", "zrange", "zcard", "zunion", "zinter", "zdiff", "zintercard", "lcs", "randomkey", "xread", "xrange", "xlen", "xpending"})
                if (k == r) out.push_back(k);
        return out;
    }
    Op transaction(const std::vector<std::string>& kinds) {
        std::vector<std::string> fit;
        // A blocking command in a transaction does not wait: it takes what is there, or answers nil.
        for (const auto& k : kinds)
            if (k != "exec" && k != "readexec" && k != "watch" && k != "flushdb" && k != "flushall" && k != "xaddexec") fit.push_back(k); // the server refuses FLUSHDB in a transaction
        if (fit.empty()) fit.push_back("existsn");
        Op op;
        op.exec = true;
        for (int i = 1 + below(rng_, 4); i > 0; i--) {
            if (databases_ > 1 && chance(rng_, .3)) choose_database(); // the driver puts a SELECT there
            op.commands.push_back(command(plain(one_of(rng_, fit))));
        }
        // Known: a transaction that writes and has KEYS judges lifetimes by one earlier moment (docs/CORRECTNESS.md, rule 5).
        if (lifetimes && std::any_of(op.commands.begin(), op.commands.end(), [](const Command& c) { return c.write; }))
            std::erase_if(op.commands, [](const Command& c) { return c.whole; });
        return op;
    }
};

// It clears, exchanges or lists a whole database, so it needs the server for itself.
inline bool takes_databases(const Mix& mix) {
    static const std::set<std::string> kinds{"flushdb", "flushall", "swapdb", "dbsize", "keys", "randomkey"};
    const auto in = [](const std::vector<std::string>& list) { return std::any_of(list.begin(), list.end(), [](const std::string& k) { return kinds.count(k) != 0; }); };
    return in(mix.kinds) || in(mix.watchers);
}

struct Shape {
    int workers = 4;            // of the server; at most so many places
    bool shared = false;        // other hunts are at work on the same server, on keys of their own: no mix that takes_databases
    bool exact_dbsize = false;  // DBSIZE NOW instead of DBSIZE
    std::vector<std::string> only_mixes, only_kinds;
    std::set<std::string> known; // findings that are not repaired yet: what shows them is left out
    bool hooks = false;
    bool strict = false;
    bool killed = false;        // replies can stay away: nothing whose effect only the reply tells
    std::vector<std::string> side; // kinds of commands beside the history: handoff, bgsave, rewrite
    bool big = false;              // many long pipelines, too much for the checker: does every command get its reply?
    bool single = false;           // --atomic 0: only what is left there, commands on one key and reads that may look at each key by itself
};

inline Program make_program(uint64_t seed, const Shape& shape) {
    Rng rng(seed);
    Program p;
    int keys = 2 + below(rng, shape.big ? 5 : 3);
    // Where the keys lie: together in one shard; two shards of one worker; two workers; three; or anywhere.
    const int pattern = below(rng, 6);
    for (int i = 0; i < keys; i++) {
        const int w = pattern <= 1 ? 0 : pattern == 2 ? i % 2 : pattern == 3 ? i % 3 : below(rng, 3);
        const int s = pattern == 0 ? 0 : pattern == 1 ? i % 2 : pattern <= 3 ? 0 : below(rng, 2);
        p.places.emplace_back(w % shape.workers, s);
    }
    // One mix, two or three kinds of it, and something that looks at the result.
    std::vector<const Mix*> open;
    double sum = 0;
    for (const auto& m : mixes())
        if ((shape.only_mixes.empty() ? m.weight > 0 : std::find(shape.only_mixes.begin(), shape.only_mixes.end(), m.name) != shape.only_mixes.end()) &&
            !(shape.shared && takes_databases(m)))
            open.push_back(&m), sum += std::max(1., m.weight);
    double at = static_cast<double>(rng() >> 11) / 9007199254740992.0 * sum;
    const Mix* mix = open.back();
    for (const auto* m : open)
        if ((at -= std::max(1., m->weight)) < 0) { mix = m; break; }
    std::vector<std::string> kinds = shape.only_kinds.empty() ? mix->kinds : shape.only_kinds;
    // Known in strict order: a transaction that writes does not hold the clock still.
    if (shape.strict && mix->name == "expiry" && shape.known.count("exec-clock")) std::erase(kinds, "exec");
    if (shape.killed) std::erase(kinds, "spop");
    std::vector<std::string> watchers = mix->watchers;
    if (shape.single) {
        static const std::set<std::string> alone{
            "set", "getset", "append", "incr", "del", "setnx", "getdel", "setget", "get", "mget", "existsn", "exists", "strlen", "setrange", "getrange", "push", "pop", "lrem",
            "linsert", "ltrim", "lset", "lrange", "llen", "sadd", "srem", "spop", "smembers", "scard", "hset", "hsetnx", "hincr", "hdel", "hpexpire", "hpersist", "hpttl", "hget",
            "hgetall", "hlen", "zadd", "zincr", "zrem", "zpop", "zrange", "zcard", "xadd", "xdel", "xtrim", "xreadgroup", "xack", "xrange", "xlen", "xpending", "pfadd"};
        for (auto* list : {&kinds, &watchers}) std::erase_if(*list, [](const std::string& k) { return !alone.count(k); });
    }
    if (std::count(shape.side.begin(), shape.side.end(), "grow")) std::erase(watchers, "dbsize"), std::erase(kinds, "dbsize"); // it counts all keys
    if (kinds.empty()) kinds = {"set", "get"}; // nothing that was asked for is possible here
    std::shuffle(kinds.begin(), kinds.end(), rng);
    kinds.resize(std::min<size_t>(kinds.size(), 2 + below(rng, 2)));
    const size_t subjects = kinds.size();
    std::shuffle(watchers.begin(), watchers.end(), rng);
    kinds.insert(kinds.end(), watchers.begin(), watchers.begin() + std::min<long>(1 + below(rng, 2), static_cast<long>(watchers.size())));

    if (mix->name.starts_with("long")) p.scale = one_of(rng, std::vector<int>{50, 700, 1100, 3000, 24000});
    if (mix->name.starts_with("wide")) p.wide = one_of(rng, std::vector<int>{140, 600, 2500, 6000});

    if (mix->name.ends_with("databases")) { // the same names in both
        keys = std::min(keys, kKeys / 2);
        p.places.resize(static_cast<size_t>(keys));
        p.places.insert(p.places.end(), p.places.begin(), p.places.begin() + keys);
        p.databases = 2, keys *= 2;
    }

    Maker maker(rng, keys, shape.exact_dbsize, shape.known, p.databases);
    const auto gives_time = [](const std::string& k) { return k == "setpx" || k == "pexpire" || k == "hpexpire"; };
    maker.lifetimes = std::any_of(kinds.begin(), kinds.end(), gives_time) || std::any_of(mix->start.begin(), mix->start.end(), gives_time);
    if (chance(rng, .8))
        for (int i = 0; i < keys; i++)
            if (chance(rng, .6)) p.start.push_back(maker.make(one_of(rng, mix->start), kinds)[0]);
    const int clients = shape.big ? 6 + below(rng, 5) : 3 + below(rng, 4);
    const int total = shape.big ? 200 + below(rng, 600) : 10 + below(rng, 36);
    p.clients.resize(clients);
    const double pipelined = one_of(rng, std::vector<double>{0, .5, .8, 1});
    for (int c = 0; c < clients; c++) {
        std::vector<Op> ops;
        while (static_cast<int>(ops.size()) < std::max(1, total / clients)) {
            const auto& kind = chance(rng, .7) ? kinds[below(rng, static_cast<int>(subjects))] : one_of(rng, kinds);
            for (auto& op : maker.make(kind, kinds)) ops.push_back(std::move(op));
        }
        for (size_t i = 0; i < ops.size();) {
            Batch b;
            size_t size = chance(rng, pipelined) ? 1 + below(rng, shape.big ? 24 : 8) : 1;
            if (chance(rng, .3)) b.wait_us = below(rng, mix->name == "expiry" ? 4000 : 200);
            if (chance(rng, .15)) b.in_flight = 1 + below(rng, 4);
            for (; size && i < ops.size(); size--, i++) b.ops.push_back(std::move(ops[i]));
            p.clients[c].push_back(std::move(b));
        }
    }
    if (shape.hooks) {
        static const std::vector<std::pair<const char*, int>> hooks{
            {"ATOMIC-COMMIT-DELAY", 400}, {"ATOMIC-READ-DELAY", 100}, {"TXN-PLACE-DEFER", 400}, {"ATOMIC-FANOUT-DEFER", 400},
            {"ATOMIC-CONDITIONAL-DEFER", 400}, {"SCRIPT-STAGE-DEFER", 400}, {"SCRIPT-APPLY-DEFER", 400}, {"ATOMIC-DIRECT-DEFER", 20},
            {"SCRIPT-ESCALATE-FORCE", 1}, {"READ-LOCAL-LANE-CAP", 3}};
        for (int i = 1 + below(rng, 2); i > 0; i--) {
            const auto& [name, most] = one_of(rng, hooks);
            bool there = false;
            for (const auto& h : p.hooks) there |= h.first == name;
            if (!there) p.hooks.emplace_back(name, 1 + below(rng, most));
        }
    }
    if (!shape.side.empty() && chance(rng, .6)) {
        for (int i = 1 + below(rng, 3); i > 0; i--) {
            const std::string& what = one_of(rng, shape.side);
            const int at = below(rng, 300);
            if (what == "oom") { // no memory for a moment
                p.side.emplace_back(at, "CONFIG SET maxmemory 1");
                p.side.emplace_back(at + below(rng, 200), "CONFIG SET maxmemory 0");
            } else if (what == "pause") p.side.emplace_back(at, chance(rng, .5) ? "CLIENT PAUSE 1 WRITE" : "CLIENT PAUSE 1 ALL");
            else if (what == "log") { // the append-only file on, and off again
                p.side.emplace_back(at, std::string("CONFIG SET appendfsync ") + (chance(rng, .5) ? "always" : "everysec"));
                p.side.emplace_back(at, "CONFIG SET appendonly yes");
                p.side.emplace_back(at + below(rng, 200), "CONFIG SET appendonly no");
            } else p.side.emplace_back(at, what);
        }
        std::stable_sort(p.side.begin(), p.side.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    return p;
}

} // namespace history
