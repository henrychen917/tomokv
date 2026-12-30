// A small Redis for a few keys: what each command of a history answers, and what it leaves behind.
//
// The checker tries orders of the commands. For every step it asks this model for the reply that the command gives in the
// present state, and compares it with the reply that the server gave. A state is a few small numbers: every value that
// occurs in a history is kept once, in a pool, and a key holds the number of its value.
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace history {

inline constexpr int kKeys = 6;    // keys of one history at most
inline constexpr int kClients = 7; // connections of one history at most, with the one that prepares and looks at the end

struct Reply {
    char kind = '?'; // + status, - error, : integer, $ string, _ nil, * array, ? none has come
    long long number = 0;
    std::string text;
    std::vector<Reply> items;
    bool operator==(const Reply&) const = default;
};
inline Reply status(std::string s) { return {'+', 0, std::move(s), {}}; }
inline Reply error(std::string s) { return {'-', 0, std::move(s), {}}; }
inline Reply integer(long long n) { return {':', n, {}, {}}; }
inline Reply bulk(std::string s) { return {'$', 0, std::move(s), {}}; }
inline Reply nil() { return {'_', 0, {}, {}}; }
inline Reply array(std::vector<Reply> v) { return {'*', 0, {}, std::move(v)}; }

inline std::string text(const Reply& r) {
    switch (r.kind) {
        case '+': return r.text;
        case '-': return "(" + r.text + ")";
        case ':': return std::to_string(r.number);
        case '$': {
            std::string out = "\"";
            for (const char ch : r.text) {
                char hex[5];
                snprintf(hex, sizeof hex, "\\x%02x", static_cast<unsigned char>(ch));
                out += ch < ' ' || ch > '~' || ch == '"' || ch == '\\' ? std::string(hex) : std::string(1, ch);
            }
            return out + "\"";
        }
        case '_': return "nil";
        case '*': {
            std::string out = "[";
            for (const auto& x : r.items) out += (out.size() > 1 ? " " : "") + text(x);
            return out + "]";
        }
    }
    return "NO REPLY";
}

// The reply that text() wrote.
inline Reply parse_reply(const std::string& in, size_t& at) {
    while (at < in.size() && in[at] == ' ') at++;
    const char first = at < in.size() ? in[at] : '?';
    if (first == '[') {
        Reply r = array({});
        for (at++; at < in.size() && in[at] != ']';) {
            r.items.push_back(parse_reply(in, at));
            while (at < in.size() && in[at] == ' ') at++;
        }
        at++;
        return r;
    }
    if (first == '"') {
        std::string out;
        for (at++; at < in.size() && in[at] != '"'; at++) {
            if (in[at] == '\\') out += static_cast<char>(std::stoi(in.substr(at + 2, 2), nullptr, 16)), at += 3;
            else out += in[at];
        }
        at++;
        return bulk(std::move(out));
    }
    if (first == '(') { // an error; its text may have brackets of its own
        const size_t begin = ++at;
        for (int depth = 1; at < in.size(); at++) {
            depth += (in[at] == '(') - (in[at] == ')');
            if (!depth) break;
        }
        return error(in.substr(begin, at++ - begin));
    }
    const size_t begin = at;
    while (at < in.size() && in[at] != ' ' && in[at] != ']') at++;
    const std::string word = in.substr(begin, at - begin);
    if (word == "nil") return nil();
    if (word == "NO") return at = in.size(), Reply{};
    if (!word.empty() && (std::isdigit(static_cast<unsigned char>(word[0])) || word[0] == '-')) return integer(std::atoll(word.c_str()));
    return status(word);
}

inline constexpr char kTimed = '\1';
struct Value {
    char type = 0; // 0 absent, s string, l list, t set, h hash, z sorted set, x stream, p HyperLogLog (its elements)
    std::vector<std::string> items; // string: one; set: sorted; hash: field, value, ... (kTimed behind the value of a field with a
                                    // lifetime); sorted set: member, score, ...
    std::string bytes() const {
        std::string out(1, type);
        for (const auto& x : items) {
            out += static_cast<char>(x.size() & 255);
            out += static_cast<char>(x.size() >> 8);
            out += x;
        }
        return out;
    }
};

struct State {
    uint32_t key[kKeys]{};      // number of the value of each key, 0 = absent
    uint8_t watched[kClients]{}; // the keys that each connection watches
    uint8_t dirty = 0;          // connections with a watched key that has changed since
    uint8_t empty[kClients]{};  // the keys that the pop of a connection has found empty, before it takes from another
    uint8_t ends[kKeys]{};      // the deadline of each key: a number of the history's list of them, 0 = none
    uint8_t spare[3]{};
    bool operator==(const State&) const = default;
};

enum class Verb : uint8_t {
    Set, Get, GetSet, GetDel, Append, IncrBy, StrLen, SetNx, MSet, MSetNx, MGet, Del, Exists, Rename, RenameNx, Copy, BitOp,
    Type, LPush, RPush, LPop, RPop, LRange, LLen, LMove, LMPop, SAdd, SRem, SMembers, SCard, SIsMember, SMove, SInterStore,
    SUnionStore, SDiffStore, SInter, SUnion, SDiff, HSet, HGet, HGetAll, HIncrBy, HDel, HLen, ZAdd, ZIncrBy, ZRem, ZRange,
    ZCard, ZScore, ZUnionStore, ZInterStore, ZUnion, ZMPop, FlushDb, DbSize, KeysAll, Eval, EvalRo, Watch, BLPop, BRPop,
    BLMove, BLMPop, BZPopMin, BZPopMax, BZMPop, PExpire, Persist, PTtl, XAdd, XRead, XRange, XLen, XDel, XTrim, XGroup,
    XReadGroup, XAck, XPending, SetRange, GetRange, SortSet, SortGet, SortBy, SortStore, ZRangeStore, ZDiffStore, PfAdd, PfCount,
    PfMerge, SInterCard, SPop, HSetNx, ZPop, LRem, LInsert, LTrim, LSet, HPExpire, HPersist, HPTtl, Publish, SwapDb, Move, Reset,
    ZInter, ZDiff, ZInterCard, Lcs, GeoStore, RandomKey, None
};

struct VerbFacts {
    Verb verb;
    bool write;     // may change keys
    int first, last, step; // where its keys stand: arguments first..last by step; last -1: to the end; first 0: elsewhere
};
inline const std::map<std::string, VerbFacts, std::less<>>& verbs() {
    static const std::map<std::string, VerbFacts, std::less<>> table{
        {"SET", {Verb::Set, true, 1, 1, 1}}, {"GET", {Verb::Get, false, 1, 1, 1}},
        {"GETSET", {Verb::GetSet, true, 1, 1, 1}}, {"GETDEL", {Verb::GetDel, true, 1, 1, 1}},
        {"APPEND", {Verb::Append, true, 1, 1, 1}}, {"INCRBY", {Verb::IncrBy, true, 1, 1, 1}},
        {"STRLEN", {Verb::StrLen, false, 1, 1, 1}}, {"SETNX", {Verb::SetNx, true, 1, 1, 1}},
        {"MSET", {Verb::MSet, true, 1, -1, 2}}, {"MSETNX", {Verb::MSetNx, true, 1, -1, 2}},
        {"MGET", {Verb::MGet, false, 1, -1, 1}}, {"DEL", {Verb::Del, true, 1, -1, 1}},
        {"UNLINK", {Verb::Del, true, 1, -1, 1}}, {"EXISTS", {Verb::Exists, false, 1, -1, 1}},
        {"TOUCH", {Verb::Exists, false, 1, -1, 1}}, {"RENAME", {Verb::Rename, true, 1, 2, 1}},
        {"RENAMENX", {Verb::RenameNx, true, 1, 2, 1}}, {"COPY", {Verb::Copy, true, 1, 2, 1}},
        {"BITOP", {Verb::BitOp, true, 2, -1, 1}}, {"TYPE", {Verb::Type, false, 1, 1, 1}},
        {"LPUSH", {Verb::LPush, true, 1, 1, 1}}, {"RPUSH", {Verb::RPush, true, 1, 1, 1}},
        {"LPOP", {Verb::LPop, true, 1, 1, 1}}, {"RPOP", {Verb::RPop, true, 1, 1, 1}},
        {"LRANGE", {Verb::LRange, false, 1, 1, 1}}, {"LLEN", {Verb::LLen, false, 1, 1, 1}},
        {"LMOVE", {Verb::LMove, true, 1, 2, 1}}, {"RPOPLPUSH", {Verb::LMove, true, 1, 2, 1}}, {"LMPOP", {Verb::LMPop, true, 0, 0, 0}},
        {"SADD", {Verb::SAdd, true, 1, 1, 1}}, {"SREM", {Verb::SRem, true, 1, 1, 1}},
        {"SMEMBERS", {Verb::SMembers, false, 1, 1, 1}}, {"SCARD", {Verb::SCard, false, 1, 1, 1}},
        {"SISMEMBER", {Verb::SIsMember, false, 1, 1, 1}}, {"SMOVE", {Verb::SMove, true, 1, 2, 1}},
        {"SINTERSTORE", {Verb::SInterStore, true, 1, -1, 1}}, {"SUNIONSTORE", {Verb::SUnionStore, true, 1, -1, 1}},
        {"SDIFFSTORE", {Verb::SDiffStore, true, 1, -1, 1}}, {"SINTER", {Verb::SInter, false, 1, -1, 1}},
        {"SUNION", {Verb::SUnion, false, 1, -1, 1}}, {"SDIFF", {Verb::SDiff, false, 1, -1, 1}},
        {"HSET", {Verb::HSet, true, 1, 1, 1}}, {"HGET", {Verb::HGet, false, 1, 1, 1}},
        {"HGETALL", {Verb::HGetAll, false, 1, 1, 1}}, {"HINCRBY", {Verb::HIncrBy, true, 1, 1, 1}},
        {"HDEL", {Verb::HDel, true, 1, 1, 1}}, {"HLEN", {Verb::HLen, false, 1, 1, 1}},
        {"ZADD", {Verb::ZAdd, true, 1, 1, 1}}, {"ZINCRBY", {Verb::ZIncrBy, true, 1, 1, 1}},
        {"ZREM", {Verb::ZRem, true, 1, 1, 1}}, {"ZRANGE", {Verb::ZRange, false, 1, 1, 1}},
        {"ZCARD", {Verb::ZCard, false, 1, 1, 1}}, {"ZSCORE", {Verb::ZScore, false, 1, 1, 1}},
        {"ZUNIONSTORE", {Verb::ZUnionStore, true, 0, 0, 0}}, {"ZINTERSTORE", {Verb::ZInterStore, true, 0, 0, 0}},
        {"ZUNION", {Verb::ZUnion, false, 0, 0, 0}}, {"ZINTER", {Verb::ZInter, false, 0, 0, 0}}, {"ZDIFF", {Verb::ZDiff, false, 0, 0, 0}},
        {"ZINTERCARD", {Verb::ZInterCard, false, 0, 0, 0}}, {"LCS", {Verb::Lcs, false, 1, 2, 1}}, {"RANDOMKEY", {Verb::RandomKey, false, 0, 0, 0}},
        // GEOSTORE destination source: GEOSEARCHSTORE with a circle that holds every member
        {"GEOSTORE", {Verb::GeoStore, true, 1, 2, 1}}, {"FLUSHDB", {Verb::FlushDb, true, 0, 0, 0}},
        {"HPEXPIRE", {Verb::HPExpire, true, 1, 1, 1}}, {"HPERSIST", {Verb::HPersist, true, 1, 1, 1}}, {"HPTTL", {Verb::HPTtl, false, 1, 1, 1}},
        {"SWAPDB", {Verb::SwapDb, true, 0, 0, 0}}, {"MOVE", {Verb::Move, true, 1, 2, 1}}, // MOVE k0 k3: these two have the same name
        {"PUBLISH", {Verb::Publish, false, 0, 0, 0}}, {"DBSIZE", {Verb::DbSize, false, 0, 0, 0}}, {"KEYS", {Verb::KeysAll, false, 0, 0, 0}},
        {"EVAL", {Verb::Eval, true, 0, 0, 0}}, {"EVAL_RO", {Verb::EvalRo, false, 0, 0, 0}},
        {"WATCH", {Verb::Watch, false, 1, -1, 1}}, {"BLPOP", {Verb::BLPop, true, 0, 0, 0}},
        {"BRPOP", {Verb::BRPop, true, 0, 0, 0}}, {"BLMOVE", {Verb::BLMove, true, 1, 2, 1}},
        {"BRPOPLPUSH", {Verb::BLMove, true, 1, 2, 1}},
        {"BZPOPMIN", {Verb::BZPopMin, true, 0, 0, 0}}, {"BZPOPMAX", {Verb::BZPopMax, true, 0, 0, 0}},
        {"BLMPOP", {Verb::BLMPop, true, 0, 0, 0}}, {"BZMPOP", {Verb::BZMPop, true, 0, 0, 0}},
        {"ZMPOP", {Verb::ZMPop, true, 0, 0, 0}}, {"FLUSHALL", {Verb::FlushDb, true, 0, 0, 0}}, {"PEXPIRE", {Verb::PExpire, true, 1, 1, 1}},
        {"PERSIST", {Verb::Persist, true, 1, 1, 1}}, {"PTTL", {Verb::PTtl, false, 1, 1, 1}},
        {"SETRANGE", {Verb::SetRange, true, 1, 1, 1}}, {"GETRANGE", {Verb::GetRange, false, 1, 1, 1}},
        {"XADD", {Verb::XAdd, true, 1, 1, 1}}, {"XRANGE", {Verb::XRange, false, 1, 1, 1}}, {"XLEN", {Verb::XLen, false, 1, 1, 1}},
        {"XDEL", {Verb::XDel, true, 1, 1, 1}}, {"XTRIM", {Verb::XTrim, true, 1, 1, 1}}, {"XGROUP", {Verb::XGroup, true, 2, 2, 1}},
        {"XACK", {Verb::XAck, true, 1, 1, 1}}, {"XPENDING", {Verb::XPending, false, 1, 1, 1}},
        {"XREAD", {Verb::XRead, false, 0, 0, 0}}, {"XREADGROUP", {Verb::XReadGroup, true, 0, 0, 0}},
        // Four names of this test. SORTSET list a b: a list of what stands behind the first letter of the names of a and b.
        // SORTGET list a b: SORT list BY nosort GET <first letter>*, which reads a and b.
        // SORTBY list a b: SORT list BY <first letter>* ALPHA GET <first letter>*, which reads them twice: their values in order.
        // SORTTOP list a b: the same with LIMIT 0 1, which reads only one of them again.
        {"SORTSET", {Verb::SortSet, true, 1, -1, 1}}, {"SORTGET", {Verb::SortGet, false, 1, -1, 1}}, {"SORTBY", {Verb::SortBy, false, 1, -1, 1}},
        {"SORTTOP", {Verb::SortBy, false, 1, -1, 1}},
        {"SORTSTORE", {Verb::SortStore, true, 1, 2, 1}}, // SORT source ALPHA STORE destination
        {"ZRANGESTORE", {Verb::ZRangeStore, true, 1, 2, 1}}, {"ZDIFFSTORE", {Verb::ZDiffStore, true, 0, 0, 0}},
        {"PFADD", {Verb::PfAdd, true, 1, 1, 1}}, {"PFCOUNT", {Verb::PfCount, false, 1, -1, 1}}, {"PFMERGE", {Verb::PfMerge, true, 1, -1, 1}},
        {"SINTERCARD", {Verb::SInterCard, false, 0, 0, 0}}, {"SPOP", {Verb::SPop, true, 1, 1, 1}},
        {"HSETNX", {Verb::HSetNx, true, 1, 1, 1}}, {"ZPOPMIN", {Verb::ZPop, true, 1, 1, 1}}, {"ZPOPMAX", {Verb::ZPop, true, 1, 1, 1}},
        {"LREM", {Verb::LRem, true, 1, 1, 1}}, {"LINSERT", {Verb::LInsert, true, 1, 1, 1}}, {"LTRIM", {Verb::LTrim, true, 1, 1, 1}},
        {"LSET", {Verb::LSet, true, 1, 1, 1}},
        // What makes the start of a history: whatever was there is gone. Its reply says nothing.
        {"RESET", {Verb::Reset, true, 0, 0, 0}},
    };
    return table;
}

// The scripts that histories use, by name. The model knows what they do; the server gets their text.
struct Script { const char* name; const char* lua; bool write; };
inline constexpr Script kScripts[] = {
    {"@append", "local r={} for i=1,#KEYS do r[i]=redis.call('GET',KEYS[i]) redis.call('APPEND',KEYS[i],ARGV[1]) end return r", true},
    {"@incr", "local r={} for i=1,#KEYS do r[i]=redis.call('INCRBY',KEYS[i],ARGV[1]) end return r", true},
    {"@set", "local r={} for i=1,#KEYS do r[i]=redis.call('GET',KEYS[i]) redis.call('SET',KEYS[i],ARGV[1]) end return r", true},
    {"@read", "local r={} for i=1,#KEYS do r[i]=redis.call('GET',KEYS[i]) end return r", false},
    {"@last", "local r={} for i=1,#KEYS do r[i]=redis.call('GET',KEYS[i]) end redis.call('APPEND',KEYS[#KEYS],ARGV[1]) return r", true},
    // Writes only when it is told to, as a script does that fills a cache: the server can have taken it for a reader.
    {"@some", "local r={} for i=1,#KEYS do r[i]=redis.call('GET',KEYS[i]) end if string.sub(ARGV[1],1,1)~='0' then redis.call('APPEND',KEYS[#KEYS],ARGV[1]) end return r", true},
    {"@push", "local r={} for i=1,#KEYS do r[i]=redis.call('RPUSH',KEYS[i],ARGV[1]) end return r", true},
    {"@move", "local v=redis.call('LPOP',KEYS[1]) if v then redis.call('RPUSH',KEYS[#KEYS],v) end return v", true},
};
inline const Script* script(std::string_view name) {
    for (const auto& s : kScripts)
        if (name == s.name) return &s;
    return nullptr;
}

struct Command {
    Verb verb = Verb::None;
    bool write = false;
    std::vector<std::string> args; // as a person writes them: k0..k5 are the keys, @name a script
    std::vector<int> keys;         // the numbers of its keys, in the order of the arguments
    uint32_t touches = 0;          // one bit for each key that it names; whole-keyspace commands: all
    uint32_t writes = 0;           // keys that it may change
    bool whole = false;            // takes the whole keyspace
    double wait = -1;              // a blocking command: how many seconds it waits, 0 = for ever
    long long lifetime = 0;        // ms that it gives its key, 0 = none
    mutable uint8_t deadline = 0;  // the number of that deadline in the history
    bool scattered = false;        // its keys lie in several shards of the server
};

inline bool key_number(std::string_view arg, int& number) {
    if (arg.size() != 2 || arg[0] != 'k' || arg[1] < '0' || arg[1] >= '0' + kKeys) return false;
    number = arg[1] - '0';
    return true;
}

inline Command command(std::vector<std::string> args) {
    Command c;
    std::string name = args.at(0);
    for (auto& ch : name) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    const auto it = verbs().find(name);
    if (it == verbs().end()) {
        fprintf(stderr, "the model does not know %s\n", name.c_str());
        exit(2);
    }
    const VerbFacts& f = it->second;
    c.verb = f.verb;
    c.write = f.write;
    std::vector<size_t> places;
    const size_t n = args.size();
    const auto counted = [&](size_t at) { // a number of keys, then the keys
        for (size_t i = 0; i < std::stoul(args.at(at)); i++) places.push_back(at + 1 + i);
    };
    switch (f.verb) {
        case Verb::LMPop: case Verb::ZUnion: case Verb::ZMPop: case Verb::SInterCard: case Verb::ZInter: case Verb::ZDiff:
        case Verb::ZInterCard: counted(1); break;
        case Verb::BLMPop: case Verb::BZMPop:
            counted(2);
            c.wait = std::atof(args[1].c_str());
            break;
        case Verb::ZUnionStore: case Verb::ZInterStore: case Verb::ZDiffStore: places.push_back(1); counted(2); break;
        case Verb::Eval: case Verb::EvalRo:
            counted(2);
            if (!script(args[1])->write) c.write = c.write && f.verb == Verb::Eval;
            break;
        case Verb::BLPop: case Verb::BRPop: case Verb::BZPopMin: case Verb::BZPopMax:
            for (size_t i = 1; i + 1 < n; i++) places.push_back(i);
            c.wait = std::atof(args.back().c_str());
            break;
        case Verb::XRead: case Verb::XReadGroup: { // ... [BLOCK ms] STREAMS key... id...
            const size_t at = static_cast<size_t>(std::find(args.begin(), args.end(), "STREAMS") - args.begin()) + 1;
            for (size_t i = at; i < at + (n - at) / 2; i++) places.push_back(i);
            for (size_t i = 1; i + 1 < n; i++)
                if (args[i] == "BLOCK") c.wait = std::atof(args[i + 1].c_str()) / 1000;
            break;
        }
        case Verb::FlushDb: case Verb::DbSize: case Verb::KeysAll: case Verb::RandomKey: case Verb::SwapDb: case Verb::Reset: c.whole = true; break;
        case Verb::Publish: break; // no key
        case Verb::BLMove: c.wait = std::atof(args.back().c_str()); [[fallthrough]];
        default:
            for (size_t i = f.first; i <= (f.last < 0 ? n - 1 : static_cast<size_t>(f.last)); i += f.step) places.push_back(i);
    }
    for (size_t at : places) {
        int k = -1;
        if (!key_number(args.at(at), k)) {
            fprintf(stderr, "%s: argument %zu (%s) is no key\n", name.c_str(), at, args[at].c_str());
            exit(2);
        }
        c.keys.push_back(k);
        c.touches |= 1u << k;
    }
    if (c.whole) c.touches = (1u << kKeys) - 1;
    if (f.verb == Verb::SortSet) c.touches = 1u << c.keys[0]; // the others are only named
    if (c.write) {
        switch (f.verb) {
            case Verb::BitOp: case Verb::SInterStore: case Verb::SUnionStore: case Verb::SDiffStore: case Verb::ZUnionStore:
            case Verb::ZInterStore: case Verb::ZDiffStore: case Verb::ZRangeStore: case Verb::PfMerge: case Verb::SortSet: case Verb::GeoStore:
                c.writes = 1u << c.keys[0]; break;
            case Verb::Copy: case Verb::SortStore: c.writes = 1u << c.keys[1]; break;
            default: c.writes = c.touches;
        }
    }
    if (f.verb == Verb::PExpire) c.lifetime = std::atoll(args.at(2).c_str());
    if (f.verb == Verb::Set)
        for (size_t i = 3; i + 1 < n; i++)
            if (args[i] == "PX") c.lifetime = std::atoll(args[i + 1].c_str());
    c.args = std::move(args);
    return c;
}

inline bool to_integer(const std::string& s, long long& out) { // as string2ll of Redis: one spelling for every number
    if (s.empty() || s.size() > 20) return false;
    size_t i = s[0] == '-';
    if (i == s.size()) return false;
    if (s == "0") { out = 0; return true; }
    if (s[i] < '1' || s[i] > '9') return false;
    for (size_t j = i; j < s.size(); j++)
        if (s[j] < '0' || s[j] > '9') return false;
    errno = 0;
    out = std::strtoll(s.c_str(), nullptr, 10);
    return errno == 0;
}

class Model {
public:
    std::vector<Value> values{Value{}};
    uint8_t looked = 0;   // the keys that the pop that runs now has found empty before
    uint32_t touched = 0; // the keys that were written since somebody set this to 0
    bool keys_twice = false; // a known defect: KEYS may name a key more than once

    void clear() {
        values.assign(1, Value{});
        ids_.clear();
    }

    const Value& at(const State& s, int k) const { return values[s.key[k]]; }

    static void touch(State& s, uint32_t which) {
        for (int c = 0; c < kClients; c++)
            if (s.watched[c] & which) s.dirty |= 1u << c;
    }

    uint32_t id(Value v) {
        if (!v.type) return 0;
        const auto [it, fresh] = ids_.try_emplace(v.bytes(), static_cast<uint32_t>(values.size()));
        if (fresh) values.push_back(std::move(v));
        return it->second;
    }

    // A write that leaves the key's deadline as it is; a key that goes loses it.
    void put(State& s, int k, Value v) {
        s.key[k] = id(std::move(v));
        if (!s.key[k]) s.ends[k] = 0;
        touched |= 1u << k;
        touch(s, 1u << k);
    }
    // A write that makes the key anew: without a deadline, or with this one.
    void make(State& s, int k, Value v, uint8_t deadline = 0) {
        put(s, k, std::move(v));
        s.ends[k] = s.key[k] ? deadline : 0;
    }

    // Runs one command. `got` is what the server answered: a few commands may choose, and it says what they chose.
    Reply run(const Command& c, State& s, const Reply& got);

    // Whether the server's reply is the model's. Sets, hashes and key lists have no order of their own.
    bool same(const Command& c, const Reply& want, const Reply& got) const {
        if (want.kind != got.kind) return false;
        if (keys_twice && c.verb == Verb::KeysAll && got.kind == '*') {
            auto names = sorted(got, 1);
            names.erase(std::unique(names.begin(), names.end()), names.end());
            return names == sorted(want, 1);
        }
        // An error of a script goes on with the place in it, NOGROUP with the name of the key.
        if (want.kind == '-' && (c.verb == Verb::Eval || c.verb == Verb::EvalRo || want.text == "NOGROUP")) return got.text.starts_with(want.text);
        if (want.kind != '*') return want == got;
        if (want.items.size() != got.items.size()) return false;
        switch (c.verb) {
            case Verb::SMembers: case Verb::SInter: case Verb::SUnion: case Verb::SDiff: case Verb::KeysAll:
                return sorted(want, 1) == sorted(got, 1);
            case Verb::HGetAll: return sorted(want, 2) == sorted(got, 2);
            default: return want == got;
        }
    }

    // One step of an order: the command takes effect now. False: its reply does not fit. A command whose reply never came
    // (its connection was closed) has done whatever it does.
    bool step(const Command& c, State& s, const Reply& got) {
        if (refused(c, got)) return true;
        const Reply want = run(c, s, got);
        return got.kind == '?' || same(c, want, got);
    }

    // What Redis refuses at the memory limit ("denyoom"): commands that can make a value longer. Those that take away, move or read never.
    static bool may_grow(Verb v) {
        switch (v) {
            case Verb::Set: case Verb::SetNx: case Verb::GetSet: case Verb::MSet: case Verb::MSetNx: case Verb::Append: case Verb::SetRange:
            case Verb::IncrBy: case Verb::BitOp: case Verb::Copy: case Verb::LPush: case Verb::RPush: case Verb::LInsert: case Verb::LSet:
            case Verb::LMove: case Verb::BLMove: case Verb::SAdd: case Verb::SInterStore: case Verb::SUnionStore: case Verb::SDiffStore:
            case Verb::ZAdd: case Verb::ZIncrBy: case Verb::ZUnionStore: case Verb::ZInterStore: case Verb::ZDiffStore: case Verb::ZRangeStore: case Verb::GeoStore:
            case Verb::HSet: case Verb::HSetNx: case Verb::HIncrBy: case Verb::HPExpire: case Verb::PfAdd: case Verb::PfMerge: case Verb::SortStore: case Verb::SortSet: case Verb::SortGet: case Verb::SortBy: case Verb::XAdd:
            case Verb::XGroup: case Verb::Eval: case Verb::EvalRo: return true;
            default: return false;
        }
    }

    // A command that was refused as a whole and did nothing: a write at the memory limit, a script whose copies do not fit
    // below it, and, a documented limit of the server, a script inside EXEC whose keys lie in several shards.
    static bool refused(const Command& c, const Reply& got) {
        if (got.kind != '-') return false;
        if (got.text.starts_with("OOM")) return may_grow(c.verb);
        if (c.verb != Verb::Eval && c.verb != Verb::EvalRo) return false;
        return (c.keys.size() > 1 && got.text.starts_with("CROSSSLOT")) || got.text.starts_with("ERR cross-shard script");
    }

private:
    std::unordered_map<std::string, uint32_t> ids_;

    static std::vector<std::vector<std::string>> sorted(const Reply& r, size_t width) {
        std::vector<std::vector<std::string>> out;
        for (size_t i = 0; i + width <= r.items.size(); i += width) {
            out.emplace_back();
            for (size_t j = 0; j < width; j++) out.back().push_back(r.items[i + j].text);
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    static Reply wrong_type() { return error("WRONGTYPE Operation against a key holding the wrong kind of value"); }
    static Reply no_integer() { return error("ERR value is not an integer or out of range"); }
    static Value string_value(std::string s) { return {'s', {std::move(s)}}; }
    static Reply list_reply(const std::vector<std::string>& v) {
        std::vector<Reply> out;
        for (const auto& x : v) out.push_back(bulk(x));
        return array(std::move(out));
    }
    static std::string untimed(const std::string& value) { return value.back() == kTimed ? value.substr(0, value.size() - 1) : value; }
    // A collection without members is no key.
    static Value whole(Value v) { return v.items.empty() ? Value{} : v; }
    static Reply ranked(const Command& c, const Value& v) { // members, with their scores if the command asks for them
        std::vector<Reply> reply;
        for (size_t i = 0; i < v.items.size(); i++)
            if (i % 2 == 0 || c.args.back() == "WITHSCORES") reply.push_back(bulk(v.items[i]));
        return array(std::move(reply));
    }
    static Value sorted_set(std::vector<std::pair<long long, std::string>> pairs) {
        std::sort(pairs.begin(), pairs.end());
        Value v{'z', {}};
        for (auto& [score, member] : pairs) {
            v.items.push_back(std::move(member));
            v.items.push_back(std::to_string(score));
        }
        return whole(std::move(v));
    }
    static std::vector<std::pair<long long, std::string>> pairs(const Value& v) {
        std::vector<std::pair<long long, std::string>> out;
        for (size_t i = 0; i + 1 < v.items.size(); i += 2) out.emplace_back(std::atoll(v.items[i + 1].c_str()), v.items[i]);
        return out;
    }
    Reply push(State& s, int k, const std::vector<std::string>& elements, bool left) {
        Value v = at(s, k);
        if (v.type && v.type != 'l') return wrong_type();
        v.type = 'l';
        for (const auto& x : elements) v.items.insert(left ? v.items.begin() : v.items.end(), x);
        const auto n = static_cast<long long>(v.items.size());
        put(s, k, std::move(v));
        return integer(n);
    }
    std::string take(State& s, int k, bool left) { // the list is not empty
        Value v = at(s, k);
        std::string x = left ? v.items.front() : v.items.back();
        v.items.erase(left ? v.items.begin() : v.items.end() - 1);
        put(s, k, whole(std::move(v)));
        return x;
    }
    std::vector<std::string> combine(const State& s, const std::vector<int>& from, Verb verb, bool& wrong) const {
        std::vector<std::string> out;
        for (int k : from) wrong |= at(s, k).type && at(s, k).type != 't';
        if (wrong) return out;
        out = at(s, from[0]).items;
        for (size_t i = 1; i < from.size(); i++) {
            const auto& other = at(s, from[i]).items;
            std::vector<std::string> next;
            if (verb == Verb::SUnionStore || verb == Verb::SUnion)
                std::set_union(out.begin(), out.end(), other.begin(), other.end(), std::back_inserter(next));
            else if (verb == Verb::SInterStore || verb == Verb::SInter)
                std::set_intersection(out.begin(), out.end(), other.begin(), other.end(), std::back_inserter(next));
            else
                std::set_difference(out.begin(), out.end(), other.begin(), other.end(), std::back_inserter(next));
            out = std::move(next);
        }
        return out;
    }
    Reply run_script(const Command& c, State& s);
    Reply run_stream(const Command& c, State& s);
    Reply pop_first(const Command& c, State& s, const Reply& got);
};

inline Reply Model::run(const Command& c, State& s, const Reply& got) {
    const auto& a = c.args;
    const auto k = [&](size_t i = 0) { return c.keys[i]; };
    const auto is = [&](int key, char type) { return at(s, key).type == type; };
    const auto absent = [&](int key) { return at(s, key).type == 0; };
    switch (c.verb) {
        case Verb::Reset:
            for (int key = 0; key < kKeys; key++) put(s, key, {});
            return got;
        case Verb::Set: {
            bool nx = false, xx = false, get = false;
            for (size_t i = 3; i < a.size(); i++) {
                nx |= a[i] == "NX";
                xx |= a[i] == "XX";
                get |= a[i] == "GET";
            }
            if (get && !absent(k()) && !is(k(), 's')) return wrong_type();
            const Reply old = absent(k()) ? nil() : bulk(at(s, k()).items[0]);
            if ((nx && !absent(k())) || (xx && absent(k()))) return get ? old : nil();
            make(s, k(), string_value(a[2]), std::find(a.begin() + 3, a.end(), "KEEPTTL") != a.end() ? s.ends[k()] : c.deadline);
            return get ? old : status("OK");
        }
        case Verb::Get:
            if (absent(k())) return nil();
            return is(k(), 's') ? bulk(at(s, k()).items[0]) : wrong_type();
        case Verb::GetSet: case Verb::GetDel: {
            if (!absent(k()) && !is(k(), 's')) return wrong_type();
            const bool there = !absent(k());
            const Reply old = there ? bulk(at(s, k()).items[0]) : nil();
            if (c.verb == Verb::GetSet) make(s, k(), string_value(a[2]));
            else if (there) put(s, k(), {});
            return old;
        }
        case Verb::Append: {
            if (!absent(k()) && !is(k(), 's')) return wrong_type();
            std::string v = (absent(k()) ? "" : at(s, k()).items[0]) + a[2];
            const auto n = static_cast<long long>(v.size());
            put(s, k(), string_value(std::move(v)));
            return integer(n);
        }
        case Verb::IncrBy: {
            if (!absent(k()) && !is(k(), 's')) return wrong_type();
            long long v = 0, by = std::atoll(a[2].c_str());
            if (!absent(k()) && !to_integer(at(s, k()).items[0], v)) return no_integer();
            if (__builtin_add_overflow(v, by, &v)) return error("ERR increment or decrement would overflow");
            put(s, k(), string_value(std::to_string(v)));
            return integer(v);
        }
        case Verb::StrLen:
            if (absent(k())) return integer(0);
            return is(k(), 's') ? integer(static_cast<long long>(at(s, k()).items[0].size())) : wrong_type();
        case Verb::SetRange: {
            if (!absent(k()) && !is(k(), 's')) return wrong_type();
            std::string v = absent(k()) ? "" : at(s, k()).items[0];
            const size_t offset = std::stoul(a[2]);
            v.resize(std::max(v.size(), offset + a[3].size()), '\0');
            v.replace(offset, a[3].size(), a[3]);
            const auto n = static_cast<long long>(v.size());
            put(s, k(), string_value(std::move(v)));
            return integer(n);
        }
        case Verb::GetRange: { // from and to are not negative
            if (!absent(k()) && !is(k(), 's')) return wrong_type();
            const std::string v = absent(k()) ? "" : at(s, k()).items[0];
            const size_t from = std::stoul(a[2]), to = std::stoul(a[3]);
            return bulk(from < v.size() ? v.substr(from, to - from + 1) : "");
        }
        case Verb::SetNx:
            if (!absent(k())) return integer(0);
            make(s, k(), string_value(a[2]));
            return integer(1);
        case Verb::MSet: case Verb::MSetNx:
            if (c.verb == Verb::MSetNx)
                for (int key : c.keys)
                    if (!absent(key)) return integer(0);
            for (size_t i = 0; i < c.keys.size(); i++) make(s, k(i), string_value(a[2 + 2 * i]));
            return c.verb == Verb::MSet ? status("OK") : integer(1);
        case Verb::MGet: {
            std::vector<Reply> out;
            for (int key : c.keys) out.push_back(is(key, 's') ? bulk(at(s, key).items[0]) : nil());
            return array(std::move(out));
        }
        case Verb::Del: {
            long long n = 0;
            for (int key : c.keys)
                if (!absent(key)) put(s, key, {}), n++;
            return integer(n);
        }
        case Verb::Exists: {
            long long n = 0;
            for (int key : c.keys) n += !absent(key);
            return integer(n);
        }
        case Verb::Type: {
            static const std::map<char, const char*> names{{0, "none"}, {'s', "string"}, {'l', "list"}, {'t', "set"}, {'h', "hash"}, {'z', "zset"}, {'x', "stream"}, {'p', "string"}};
            return status(names.at(at(s, k()).type));
        }
        case Verb::Rename: case Verb::RenameNx: {
            if (absent(k())) return error("ERR no such key");
            const Reply done = c.verb == Verb::Rename ? status("OK") : integer(1);
            if (c.verb == Verb::RenameNx && !absent(k(1))) return integer(0);
            if (k() == k(1)) return done;
            Value v = at(s, k());
            const uint8_t deadline = s.ends[k()];
            put(s, k(), {});
            make(s, k(1), std::move(v), deadline);
            return done;
        }
        case Verb::Move: { // to the other database
            if (absent(k()) || !absent(k(1))) return integer(0);
            Value v = at(s, k());
            const uint8_t deadline = s.ends[k()];
            put(s, k(), {});
            make(s, k(1), std::move(v), deadline);
            return integer(1);
        }
        case Verb::SwapDb: { // a[1] keys of each database, the names in the same order
            const int names = std::atoi(a[1].c_str());
            for (int i = 0; i < names; i++) {
                if (absent(i) && absent(i + names)) continue;
                Value one = at(s, i), other = at(s, i + names);
                const uint8_t one_ends = s.ends[i], other_ends = s.ends[i + names];
                make(s, i, std::move(other), other_ends);
                make(s, i + names, std::move(one), one_ends);
            }
            return status("OK");
        }
        case Verb::Copy: {
            const bool replace = a.size() > 3;
            if (absent(k()) || (!replace && !absent(k(1)))) return integer(0);
            make(s, k(1), at(s, k()), s.ends[k()]);
            return integer(1);
        }
        case Verb::BitOp: {
            size_t longest = 0;
            for (size_t i = 1; i < c.keys.size(); i++) {
                if (!absent(k(i)) && !is(k(i), 's')) return wrong_type();
                if (!absent(k(i))) longest = std::max(longest, at(s, k(i)).items[0].size());
            }
            if (!longest) {
                if (!absent(k())) put(s, k(), {});
                return integer(0);
            }
            std::string out(longest, '\0');
            for (size_t b = 0; b < longest; b++)
                for (size_t i = 1; i < c.keys.size(); i++) {
                    const std::string* v = absent(k(i)) ? nullptr : &at(s, k(i)).items[0];
                    const char x = v && b < v->size() ? (*v)[b] : '\0';
                    if (i == 1) out[b] = x;
                    else if (a[1] == "AND") out[b] &= x;
                    else if (a[1] == "OR") out[b] |= x;
                    else out[b] ^= x;
                }
            make(s, k(), string_value(std::move(out)));
            return integer(static_cast<long long>(longest));
        }
        case Verb::LPush: case Verb::RPush:
            return push(s, k(), {a.begin() + 2, a.end()}, c.verb == Verb::LPush);
        case Verb::LPop: case Verb::RPop:
            if (absent(k())) return nil();
            if (!is(k(), 'l')) return wrong_type();
            return bulk(take(s, k(), c.verb == Verb::LPop));
        case Verb::LRange:
            if (!absent(k()) && !is(k(), 'l')) return wrong_type();
            return list_reply(at(s, k()).items);
        case Verb::LMove: {
            if (absent(k())) return nil();
            if (!is(k(), 'l') || (!absent(k(1)) && !is(k(1), 'l'))) return wrong_type();
            const bool sides = a[0] == "LMOVE"; // RPOPLPUSH: from the right to the left
            std::string x = take(s, k(), sides && a[3] == "LEFT");
            push(s, k(1), {x}, !sides || a[4] == "LEFT");
            return bulk(std::move(x));
        }
        case Verb::LMPop: case Verb::ZMPop: case Verb::BLPop: case Verb::BRPop: case Verb::BLMPop: case Verb::BZPopMin:
        case Verb::BZPopMax: case Verb::BZMPop: return pop_first(c, s, got);
        case Verb::LLen: case Verb::SCard: case Verb::HLen: case Verb::ZCard: {
            const char type = c.verb == Verb::LLen ? 'l' : c.verb == Verb::SCard ? 't' : c.verb == Verb::HLen ? 'h' : 'z';
            if (!absent(k()) && !is(k(), type)) return wrong_type();
            return integer(static_cast<long long>(at(s, k()).items.size() / (type == 'h' || type == 'z' ? 2 : 1)));
        }
        case Verb::SAdd: case Verb::SRem: {
            if (!absent(k()) && !is(k(), 't')) return wrong_type();
            Value v = at(s, k());
            v.type = 't';
            long long n = 0;
            for (size_t i = 2; i < a.size(); i++) {
                const auto it = std::lower_bound(v.items.begin(), v.items.end(), a[i]);
                const bool there = it != v.items.end() && *it == a[i];
                if (there == (c.verb == Verb::SAdd)) continue;
                if (there) v.items.erase(it);
                else v.items.insert(it, a[i]);
                n++;
            }
            if (n) put(s, k(), whole(std::move(v)));
            return integer(n);
        }
        case Verb::SMembers:
            if (!absent(k()) && !is(k(), 't')) return wrong_type();
            return list_reply(at(s, k()).items);
        case Verb::SIsMember: {
            if (!absent(k()) && !is(k(), 't')) return wrong_type();
            const auto& v = at(s, k()).items;
            return integer(std::binary_search(v.begin(), v.end(), a[2]));
        }
        case Verb::SMove: {
            if (absent(k())) return integer(0);
            if (!is(k(), 't') || (!absent(k(1)) && !is(k(1), 't'))) return wrong_type();
            Value from = at(s, k());
            const auto it = std::lower_bound(from.items.begin(), from.items.end(), a[3]);
            const bool there = it != from.items.end() && *it == a[3];
            if (k() == k(1) || !there) return integer(there);
            from.items.erase(it);
            put(s, k(), whole(std::move(from)));
            Value to = at(s, k(1));
            to.type = 't';
            const auto place = std::lower_bound(to.items.begin(), to.items.end(), a[3]);
            if (place == to.items.end() || *place != a[3]) {
                to.items.insert(place, a[3]);
                put(s, k(1), std::move(to));
            }
            return integer(1);
        }
        case Verb::SInter: case Verb::SUnion: case Verb::SDiff: {
            bool wrong = false;
            const auto out = combine(s, c.keys, c.verb, wrong);
            return wrong ? wrong_type() : list_reply(out);
        }
        case Verb::SInterStore: case Verb::SUnionStore: case Verb::SDiffStore: {
            bool wrong = false;
            auto out = combine(s, {c.keys.begin() + 1, c.keys.end()}, c.verb, wrong);
            if (wrong) return wrong_type();
            const auto n = static_cast<long long>(out.size());
            if (n || !absent(k())) make(s, k(), whole({'t', std::move(out)}));
            return integer(n);
        }
        // A field gets a lifetime far longer than the history, loses it, or says whether it has one. HSET takes it away, HINCRBY not.
        case Verb::HPExpire: case Verb::HPersist: case Verb::HPTtl: {
            if (!absent(k()) && !is(k(), 'h')) return wrong_type();
            Value v = at(s, k());
            for (size_t i = 0; i + 1 < v.items.size(); i += 2) {
                if (v.items[i] != a[2]) continue;
                std::string& value = v.items[i + 1];
                const bool timed = value.back() == kTimed;
                if (c.verb == Verb::HPTtl || (c.verb == Verb::HPersist && !timed)) return array({integer(timed ? 1 : -1)});
                if (timed) value.pop_back();
                if (c.verb == Verb::HPExpire) value += kTimed;
                put(s, k(), std::move(v));
                return array({integer(1)});
            }
            return array({integer(-2)});
        }
        case Verb::HSet: case Verb::HIncrBy: case Verb::HDel: {
            if (!absent(k()) && !is(k(), 'h')) return wrong_type();
            const Value& old = at(s, k());
            std::map<std::string, std::string> fields;
            for (size_t i = 0; i + 1 < old.items.size(); i += 2) fields[old.items[i]] = old.items[i + 1];
            long long n = 0;
            if (c.verb == Verb::HSet) {
                for (size_t i = 2; i + 1 < a.size(); i += 2) n += fields.insert_or_assign(a[i], a[i + 1]).second;
            } else if (c.verb == Verb::HIncrBy) {
                const auto it = fields.find(a[2]);
                const bool timed = it != fields.end() && it->second.back() == kTimed;
                if (timed) it->second.pop_back();
                if (it != fields.end() && !to_integer(it->second, n)) return error("ERR hash value is not an integer");
                n += std::atoll(a[3].c_str());
                fields[a[2]] = std::to_string(n) + (timed ? std::string(1, kTimed) : "");
            } else {
                for (size_t i = 2; i < a.size(); i++) n += static_cast<long long>(fields.erase(a[i]));
                if (!n) return integer(0);
            }
            Value v{'h', {}};
            for (auto& [f, x] : fields) v.items.push_back(f), v.items.push_back(x);
            put(s, k(), whole(std::move(v)));
            return integer(n);
        }
        case Verb::HGet: {
            if (!absent(k()) && !is(k(), 'h')) return wrong_type();
            const auto& v = at(s, k()).items;
            for (size_t i = 0; i + 1 < v.size(); i += 2)
                if (v[i] == a[2]) return bulk(untimed(v[i + 1]));
            return nil();
        }
        case Verb::HGetAll: {
            if (!absent(k()) && !is(k(), 'h')) return wrong_type();
            std::vector<std::string> items = at(s, k()).items;
            for (size_t i = 1; i < items.size(); i += 2) items[i] = untimed(items[i]);
            return list_reply(items);
        }
        case Verb::ZAdd: case Verb::ZIncrBy: case Verb::ZRem: {
            if (!absent(k()) && !is(k(), 'z')) return wrong_type();
            auto old = pairs(at(s, k()));
            if (c.verb == Verb::ZRem) {
                const size_t before = old.size();
                std::erase_if(old, [&](const auto& p) { return std::find(a.begin() + 2, a.end(), p.second) != a.end(); });
                const auto n = static_cast<long long>(before - old.size());
                if (n) put(s, k(), sorted_set(std::move(old)));
                return integer(n);
            }
            long long added = 0, changed = 0, score = 0;
            for (size_t i = 2; i + 1 < a.size(); i += 2) {
                score = std::atoll(a[i].c_str());
                const auto it = std::find_if(old.begin(), old.end(), [&](const auto& p) { return p.second == a[i + 1]; });
                if (it == old.end()) old.emplace_back(score, a[i + 1]), added++;
                else {
                    if (c.verb == Verb::ZIncrBy) score += it->first;
                    changed += it->first != score;
                    it->first = score;
                }
            }
            if (added || changed) put(s, k(), sorted_set(std::move(old)));
            return c.verb == Verb::ZIncrBy ? bulk(std::to_string(score)) : integer(added);
        }
        case Verb::ZRange: {
            if (!absent(k()) && !is(k(), 'z')) return wrong_type();
            const auto& v = at(s, k()).items;
            std::vector<Reply> out;
            for (size_t i = 0; i < v.size(); i++)
                if (a.size() > 4 || i % 2 == 0) out.push_back(bulk(v[i]));
            return array(std::move(out));
        }
        case Verb::ZScore: {
            if (!absent(k()) && !is(k(), 'z')) return wrong_type();
            const auto& v = at(s, k()).items;
            for (size_t i = 0; i + 1 < v.size(); i += 2)
                if (v[i] == a[2]) return bulk(v[i + 1]);
            return nil();
        }
        case Verb::SortSet: {
            std::vector<std::string> v;
            for (size_t i = 1; i < c.keys.size(); i++) v.push_back("#" + std::to_string(k(i)));
            make(s, k(), {});
            return push(s, k(), v, false);
        }
        case Verb::SortGet: case Verb::SortBy: {
            if (!absent(k()) && !is(k(), 'l')) return wrong_type();
            std::vector<Reply> out;
            for (const auto& x : at(s, k()).items) {
                const int key = x[0] == '#' ? x[1] - '0' : -1;
                out.push_back(key >= 0 && is(key, 's') ? bulk(at(s, key).items[0]) : nil());
            }
            if (c.verb == Verb::SortBy) // what is missing comes first
                std::stable_sort(out.begin(), out.end(), [](const Reply& x, const Reply& y) {
                    return (x.kind == '$') != (y.kind == '$') ? y.kind == '$' : x.text < y.text;
                });
            if (a[0] == "SORTTOP" && out.size() > 1) out.resize(1);
            return array(std::move(out));
        }
        case Verb::SortStore: {
            if (!absent(k()) && !is(k(), 'l') && !is(k(), 't')) return wrong_type();
            std::vector<std::string> v = at(s, k()).items;
            std::sort(v.begin(), v.end());
            const auto n = static_cast<long long>(v.size());
            if (n || !absent(k(1))) make(s, k(1), whole({'l', std::move(v)}));
            return integer(n);
        }
        case Verb::ZRangeStore: { // ZRANGESTORE destination source 0 last
            if (!absent(k(1)) && !is(k(1), 'z')) return wrong_type();
            auto p = pairs(at(s, k(1)));
            const long long last = std::atoll(a[4].c_str());
            if (last >= 0 && p.size() > static_cast<size_t>(last) + 1) p.resize(static_cast<size_t>(last) + 1);
            const auto n = static_cast<long long>(p.size());
            if (n || !absent(k())) make(s, k(), sorted_set(std::move(p)));
            return integer(n);
        }
        case Verb::GeoStore: { // the score is the place, and stays
            if (!absent(k(1)) && !is(k(1), 'z')) return wrong_type();
            auto p = pairs(at(s, k(1)));
            const auto n = static_cast<long long>(p.size());
            if (n || !absent(k())) make(s, k(), sorted_set(std::move(p)));
            return integer(n);
        }
        case Verb::Lcs: {
            for (int key : c.keys)
                if (!absent(key) && !is(key, 's')) return error("ERR The specified keys must contain string values");
            const std::string x = absent(k()) ? "" : at(s, k()).items[0], y = absent(k(1)) ? "" : at(s, k(1)).items[0];
            std::vector<std::vector<int>> length(x.size() + 1, std::vector<int>(y.size() + 1));
            for (size_t i = 1; i <= x.size(); i++)
                for (size_t j = 1; j <= y.size(); j++)
                    length[i][j] = x[i - 1] == y[j - 1] ? length[i - 1][j - 1] + 1 : std::max(length[i - 1][j], length[i][j - 1]);
            std::string out;
            for (size_t i = x.size(), j = y.size(); i && j;) // of several, the one that Redis takes
                if (x[i - 1] == y[j - 1]) out += x[i - 1], i--, j--;
                else if (length[i - 1][j] > length[i][j - 1]) i--;
                else j--;
            return bulk({out.rbegin(), out.rend()});
        }
        case Verb::RandomKey: { // the server chooses; the test can have put other keys beside those of the history
            if (got.kind == '$' && got.text == "another") return got;
            int key = -1, there = 0;
            for (int i = 0; i < kKeys; i++) there += !absent(i);
            return !there ? nil() : got.kind == '$' && key_number(got.text, key) && !absent(key) ? got : error("no key");
        }
        case Verb::ZDiffStore: case Verb::ZDiff: {
            const size_t first = c.verb == Verb::ZDiffStore;
            for (size_t i = first; i < c.keys.size(); i++)
                if (!absent(k(i)) && !is(k(i), 'z') && !is(k(i), 't')) return wrong_type();
            auto p = is(k(first), 'z') ? pairs(at(s, k(first))) : std::vector<std::pair<long long, std::string>>{};
            if (is(k(first), 't')) for (const auto& m : at(s, k(first)).items) p.emplace_back(1, m);
            for (size_t i = first + 1; i < c.keys.size(); i++) {
                const Value& other = at(s, k(i));
                std::erase_if(p, [&](const auto& x) {
                    for (size_t j = 0; j < other.items.size(); j += other.type == 'z' ? 2 : 1)
                        if (other.items[j] == x.second) return true;
                    return false;
                });
            }
            if (c.verb == Verb::ZDiff) return ranked(c, sorted_set(std::move(p)));
            const auto n = static_cast<long long>(p.size());
            if (n || !absent(k())) make(s, k(), sorted_set(std::move(p)));
            return integer(n);
        }
        case Verb::PfAdd: case Verb::PfCount: case Verb::PfMerge: { // few elements: the estimate is the number
            for (int key : c.keys)
                if (!absent(key) && !is(key, 'p')) return error("WRONGTYPE Key is not a valid HyperLogLog string value.");
            std::vector<std::string> all;
            for (int key : c.keys) all.insert(all.end(), at(s, key).items.begin(), at(s, key).items.end());
            const size_t before = at(s, k()).items.size();
            if (c.verb == Verb::PfAdd) all.insert(all.end(), a.begin() + 2, a.end());
            std::sort(all.begin(), all.end());
            all.erase(std::unique(all.begin(), all.end()), all.end());
            const size_t n = all.size();
            if (c.verb == Verb::PfCount) return integer(static_cast<long long>(n));
            if (c.verb == Verb::PfMerge) return put(s, k(), {'p', std::move(all)}), status("OK");
            const bool changed = n != before || absent(k());
            if (changed) put(s, k(), {'p', std::move(all)});
            return integer(changed);
        }
        case Verb::SInterCard: {
            bool wrong = false;
            const auto out = combine(s, c.keys, Verb::SInter, wrong);
            return wrong ? wrong_type() : integer(static_cast<long long>(out.size()));
        }
        case Verb::SPop: { // the server chooses, and its reply says what
            if (absent(k())) return nil();
            if (!is(k(), 't')) return wrong_type();
            Value v = at(s, k());
            const auto it = std::find(v.items.begin(), v.items.end(), got.text);
            if (got.kind != '$' || it == v.items.end()) return error("no member");
            v.items.erase(it);
            put(s, k(), whole(std::move(v)));
            return got;
        }
        case Verb::HSetNx: {
            if (!absent(k()) && !is(k(), 'h')) return wrong_type();
            const auto& v = at(s, k()).items;
            for (size_t i = 0; i + 1 < v.size(); i += 2)
                if (v[i] == a[2]) return integer(0);
            return run(command({"HSET", a[1], a[2], a[3]}), s, got);
        }
        case Verb::ZPop: {
            if (absent(k())) return array({});
            if (!is(k(), 'z')) return wrong_type();
            Value v = at(s, k());
            const auto place = v.items.begin() + (a[0] == "ZPOPMIN" ? 0 : static_cast<long>(v.items.size()) - 2);
            const Reply out = array({bulk(place[0]), bulk(place[1])});
            v.items.erase(place, place + 2);
            put(s, k(), whole(std::move(v)));
            return out;
        }
        case Verb::LRem: { // LREM key 0 element
            if (!absent(k()) && !is(k(), 'l')) return wrong_type();
            Value v = at(s, k());
            const auto n = static_cast<long long>(std::erase(v.items, a[3]));
            if (n) put(s, k(), whole(std::move(v)));
            return integer(n);
        }
        case Verb::LInsert: { // LINSERT key BEFORE|AFTER pivot element
            if (absent(k())) return integer(0);
            if (!is(k(), 'l')) return wrong_type();
            Value v = at(s, k());
            auto it = std::find(v.items.begin(), v.items.end(), a[3]);
            if (it == v.items.end()) return integer(-1);
            v.items.insert(it + (a[2] == "AFTER"), a[4]);
            const auto n = static_cast<long long>(v.items.size());
            put(s, k(), std::move(v));
            return integer(n);
        }
        case Verb::LTrim: { // LTRIM key first last, neither negative
            if (absent(k())) return status("OK");
            if (!is(k(), 'l')) return wrong_type();
            Value v = at(s, k());
            const size_t first = std::stoul(a[2]), last = std::stoul(a[3]);
            if (last + 1 < v.items.size()) v.items.resize(last + 1);
            v.items.erase(v.items.begin(), v.items.begin() + static_cast<long>(std::min(first, v.items.size())));
            put(s, k(), whole(std::move(v)));
            return status("OK");
        }
        case Verb::LSet: {
            if (absent(k())) return error("ERR no such key");
            if (!is(k(), 'l')) return wrong_type();
            Value v = at(s, k());
            const size_t place = std::stoul(a[2]);
            if (place >= v.items.size()) return error("ERR index out of range");
            v.items[place] = a[3];
            put(s, k(), std::move(v));
            return status("OK");
        }
        case Verb::ZUnionStore: case Verb::ZInterStore: case Verb::ZUnion: case Verb::ZInter: case Verb::ZInterCard: {
            const bool store = c.verb == Verb::ZUnionStore || c.verb == Verb::ZInterStore, all = c.verb != Verb::ZUnionStore && c.verb != Verb::ZUnion;
            std::map<std::string, std::pair<long long, size_t>> sums;
            for (size_t i = store; i < c.keys.size(); i++) {
                if (!absent(k(i)) && !is(k(i), 'z') && !is(k(i), 't')) return wrong_type();
                if (is(k(i), 't'))
                    for (const auto& m : at(s, k(i)).items) sums[m].first += 1, sums[m].second++;
                else
                    for (const auto& [score, m] : pairs(at(s, k(i)))) sums[m].first += score, sums[m].second++;
            }
            std::vector<std::pair<long long, std::string>> out;
            for (const auto& [m, sum] : sums)
                if (!all || sum.second == c.keys.size() - store) out.emplace_back(sum.first, m);
            const auto n = static_cast<long long>(out.size());
            Value v = sorted_set(std::move(out));
            if (store) {
                if (n || !absent(k())) make(s, k(), std::move(v));
                return integer(n);
            }
            return c.verb == Verb::ZInterCard ? integer(n) : ranked(c, v);
        }
        case Verb::FlushDb:
            for (int key = 0; key < kKeys; key++)
                if (!absent(key)) put(s, key, {});
            return status("OK");
        case Verb::Publish: return integer(1); // the driver listens; when the message came is part of the time of the command
        case Verb::DbSize: {
            long long n = 0;
            for (int key = 0; key < kKeys; key++) n += !absent(key);
            return integer(n);
        }
        case Verb::KeysAll: {
            std::vector<Reply> out;
            for (int key = 0; key < kKeys; key++)
                if (!absent(key)) out.push_back(bulk("k" + std::to_string(key)));
            return array(std::move(out));
        }
        case Verb::Eval: case Verb::EvalRo: return run_script(c, s);
        case Verb::XAdd: case Verb::XRead: case Verb::XRange: case Verb::XLen: case Verb::XDel: case Verb::XTrim: case Verb::XGroup:
        case Verb::XReadGroup: case Verb::XAck: case Verb::XPending: return run_stream(c, s);
        case Verb::BLMove: {
            if (absent(k())) return nil();
            if (!is(k(), 'l') || (!absent(k(1)) && !is(k(1), 'l'))) return wrong_type();
            const bool sides = a[0] == "BLMOVE"; // BRPOPLPUSH: from the right to the left
            std::string x = take(s, k(), sides && a[3] == "LEFT");
            push(s, k(1), {x}, !sides || a[4] == "LEFT");
            return bulk(std::move(x));
        }
        case Verb::PExpire: case Verb::Persist: {
            if (absent(k()) || (c.verb == Verb::Persist && !s.ends[k()])) return integer(0);
            make(s, k(), at(s, k()), c.deadline);
            return integer(1);
        }
        case Verb::PTtl: // how much is left depends on the clock; whether anything is, does not
            if (absent(k())) return integer(-2);
            if (!s.ends[k()]) return integer(-1);
            return got.kind == ':' && got.number >= 0 ? got : integer(0);
        case Verb::Watch: case Verb::None: break;
    }
    return error("the model has no rule for " + a[0]);
}

// Streams with one group, g. All IDs are 7-n: XADD with the ID 7-* gets the number after the last one, so that its reply says
// how many came before it.
struct Stream {
    long long last = -1;                              // the number of the last ID that was given
    std::vector<std::pair<long long, std::string>> entries;
    bool group = false;
    long long delivered = -1;                         // the last ID that the group was given
    std::map<long long, std::string> pending;         // ID -> consumer

    static Stream of(const Value& v) {
        Stream s;
        if (v.type != 'x') return s;
        size_t i = 0;
        const auto number = [&] { return std::atoll(v.items[i++].c_str()); };
        s.last = number();
        for (long long n = number(); n > 0; n--) {
            const long long id = number();
            s.entries.emplace_back(id, v.items[i++]);
        }
        s.group = number();
        s.delivered = number();
        while (i < v.items.size()) {
            const long long id = number();
            s.pending[id] = v.items[i++];
        }
        return s;
    }
    Value value() const {
        Value v{'x', {std::to_string(last), std::to_string(entries.size())}};
        for (const auto& [id, x] : entries) v.items.push_back(std::to_string(id)), v.items.push_back(x);
        v.items.push_back(std::to_string(group));
        v.items.push_back(std::to_string(delivered));
        for (const auto& [id, consumer] : pending) v.items.push_back(std::to_string(id)), v.items.push_back(consumer);
        return v;
    }
    static std::string id(long long n) { return "7-" + std::to_string(n); }
    static long long number(const std::string& id) { return id.starts_with("7-") ? std::atoll(id.c_str() + 2) : -1; }
    Reply list(long long after, size_t most) const {
        std::vector<Reply> out;
        for (const auto& [n, x] : entries)
            if (n > after && out.size() < most) out.push_back(array({bulk(id(n)), array({bulk("f"), bulk(x)})}));
        return array(std::move(out));
    }
};

inline Reply Model::run_stream(const Command& c, State& s) {
    const auto& a = c.args;
    for (int k : c.keys)
        if (at(s, k).type && at(s, k).type != 'x') return wrong_type();
    const int k = c.keys[0];
    Stream x = Stream::of(at(s, k));
    const auto option = [&](const char* name) {
        const auto it = std::find(a.begin(), a.end(), name);
        return it == a.end() ? static_cast<size_t>(-1) : static_cast<size_t>(std::atoll((it + 1)->c_str()));
    };
    switch (c.verb) {
        case Verb::XAdd: { // XADD key [MAXLEN n] 7-* f value
            x.entries.emplace_back(++x.last, a.back());
            const size_t most = option("MAXLEN");
            if (x.entries.size() > most) x.entries.erase(x.entries.begin(), x.entries.end() - static_cast<long>(most));
            put(s, k, x.value());
            return bulk(Stream::id(x.last));
        }
        case Verb::XTrim: {
            const size_t most = option("MAXLEN"), before = x.entries.size();
            if (before <= most) return integer(0);
            x.entries.erase(x.entries.begin(), x.entries.end() - static_cast<long>(most));
            put(s, k, x.value());
            return integer(static_cast<long long>(before - most));
        }
        case Verb::XLen: return integer(static_cast<long long>(x.entries.size()));
        case Verb::XRange: return x.list(-1, static_cast<size_t>(-1));
        case Verb::XDel: {
            const size_t n = std::erase_if(x.entries, [&](const auto& e) { return std::find(a.begin() + 2, a.end(), Stream::id(e.first)) != a.end(); });
            if (n) put(s, k, x.value());
            return integer(static_cast<long long>(n));
        }
        case Verb::XGroup: // XGROUP CREATE key g 0 MKSTREAM
            if (x.group) return error("BUSYGROUP Consumer Group name already exists");
            x.group = true;
            put(s, k, x.value());
            return status("OK");
        case Verb::XRead: case Verb::XReadGroup: {
            std::vector<Reply> out;
            const size_t ids = a.size() - c.keys.size(), most = option("COUNT");
            for (size_t i = 0; i < c.keys.size(); i++) {
                Stream y = Stream::of(at(s, c.keys[i]));
                const bool group = c.verb == Verb::XReadGroup;
                if (group && !y.group) return error("NOGROUP");
                Reply found = y.list(group ? y.delivered : Stream::number(a[ids + i]), most);
                if (found.items.empty()) continue;
                if (group) { // GROUP g consumer ... >
                    for (const auto& e : found.items) y.pending[y.delivered = Stream::number(e.items[0].text)] = a[3];
                    put(s, c.keys[i], y.value());
                }
                out.push_back(array({bulk("k" + std::to_string(c.keys[i])), std::move(found)}));
            }
            return out.empty() ? nil() : array(std::move(out));
        }
        case Verb::XAck: {
            long long n = 0;
            for (size_t i = 3; i < a.size(); i++) n += static_cast<long long>(x.pending.erase(Stream::number(a[i])));
            if (n) put(s, k, x.value());
            return integer(n);
        }
        default: { // XPENDING key g
            if (!x.group) return error("NOGROUP");
            if (x.pending.empty()) return array({integer(0), nil(), nil(), nil()});
            std::map<std::string, long long> each;
            for (const auto& [id, consumer] : x.pending) each[consumer]++;
            std::vector<Reply> consumers;
            for (const auto& [name, n] : each) consumers.push_back(array({bulk(name), bulk(std::to_string(n))}));
            return array({integer(static_cast<long long>(x.pending.size())), bulk(Stream::id(x.pending.begin()->first)),
                          bulk(Stream::id(x.pending.rbegin()->first)), array(std::move(consumers))});
        }
    }
}

// A pop takes from the first of its keys that has an element, in the order of the arguments, also when the client has waited.
// (`looked`: only with the known defect "pops", see Checker::pops_look_apart. Then the reply says from which.)
inline Reply Model::pop_first(const Command& c, State& s, const Reply& got) {
    const auto& a = c.args;
    const bool sorted = c.verb == Verb::ZMPop || c.verb == Verb::BZPopMin || c.verb == Verb::BZPopMax || c.verb == Verb::BZMPop;
    const bool many = c.verb == Verb::LMPop || c.verb == Verb::ZMPop || c.verb == Verb::BLMPop || c.verb == Verb::BZMPop;
    int key = -1, named = -1;
    if (got.kind == '*' && !got.items.empty()) key_number(got.items[0].text, named);
    for (int k : c.keys)
        if (at(s, k).type && (k == named || !(looked >> k & 1))) { key = k; break; }
    if (key < 0) return nil();
    if (at(s, key).type != (sorted ? 'z' : 'l')) return wrong_type();
    bool first = c.verb == Verb::BLPop || c.verb == Verb::BZPopMin;
    long long count = 1;
    if (many) {
        const size_t end = (c.wait >= 0 ? 3 : 2) + c.keys.size();
        first = a[end] == "LEFT" || a[end] == "MIN";
        if (a.size() > end + 2) count = std::atoll(a[end + 2].c_str());
    }
    std::vector<Reply> taken;
    Value v = at(s, key);
    for (long long n = 0; n < count && !v.items.empty(); n++) {
        if (!sorted) {
            taken.push_back(bulk(first ? v.items.front() : v.items.back()));
            v.items.erase(first ? v.items.begin() : v.items.end() - 1);
            continue;
        }
        const size_t place = first ? 0 : v.items.size() - 2;
        const Reply member = bulk(v.items[place]), score = bulk(v.items[place + 1]);
        if (many) taken.push_back(array({member, score}));
        else taken.push_back(member), taken.push_back(score);
        v.items.erase(v.items.begin() + static_cast<long>(place), v.items.begin() + static_cast<long>(place) + 2);
    }
    put(s, key, whole(std::move(v)));
    std::vector<Reply> out{bulk("k" + std::to_string(key))};
    if (many) out.push_back(array(std::move(taken)));
    else out.insert(out.end(), taken.begin(), taken.end());
    return array(std::move(out));
}

inline Reply Model::run_script(const Command& c, State& s) {
    const auto& a = c.args;
    const std::string& name = a[1];
    const std::string argument = a.size() > 3 + c.keys.size() ? a[3 + c.keys.size()] : "";
    const Reply none;
    std::vector<Reply> out;
    const auto call = [&](std::vector<std::string> args, Reply& result) { // what redis.call does: an error ends the script
        result = run(command(std::move(args)), s, none);
        return result.kind != '-';
    };
    const auto key = [&](size_t i) { return "k" + std::to_string(c.keys[i]); };
    Reply r, ignored;
    if (name == "@move") {
        if (!call({"LPOP", key(0)}, r)) return r;
        if (r.kind != '_' && !call({"RPUSH", key(c.keys.size() - 1), r.text}, ignored)) return ignored;
        return r;
    }
    for (size_t i = 0; i < c.keys.size(); i++) {
        if (name == "@incr" || name == "@push") {
            if (!call({name == "@incr" ? "INCRBY" : "RPUSH", key(i), argument}, r)) return r;
            r.number = static_cast<long long>(static_cast<double>(r.number)); // a number of Lua
            out.push_back(r);
            continue;
        }
        if (!call({"GET", key(i)}, r)) return r;
        out.push_back(r);
        if (name == "@append" && !call({"APPEND", key(i), argument}, ignored)) return ignored;
        if (name == "@set" && !call({"SET", key(i), argument}, ignored)) return ignored;
    }
    if ((name == "@last" || (name == "@some" && argument != "0")) && !call({"APPEND", key(c.keys.size() - 1), argument}, ignored)) return ignored;
    return array(std::move(out));
}

} // namespace history
