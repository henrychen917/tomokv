#pragma once
// To everybody but the open unit a held key is gone. Each command runs twice: on a
// key (or hash field) that has lapsed and that an open unit still sees, and on one
// that nothing holds. The reply and all stored state must match, at once, after more
// visitors, and when the hold is over. Included by v13_expirycut_unit.cc.
#include <csignal>
#include <sstream>

namespace {
// K is the key under test, O exists beside it, D does not. P is a DUMP payload.
// `~` marks a STORE whose result is empty. Redis then deletes the destination whatever
// its deadline and counts no expiry. An EXEC that lowers it onto two owners looks the
// destination up first, and counts one if nothing holds the key. So no count there.
// `!` marks a command that is refused because of O. By then K's owner may have displaced a
// held key: it goes back, and its expiry is counted a second time when it really goes.
struct TwinFamily {
    const char* other;
    const char* commands;
};
const TwinFamily kTwinFamilies[] = {
    {"SET O other",
     R"(GET K
SET K n
SET K n NX
SET K n XX
SET K n GET
SET K n KEEPTTL
SET K n EX 100
SET K n XX KEEPTTL GET
GETSET K n
GETDEL K
GETEX K
GETEX K EX 5
GETEX K PERSIST
SETNX K n
SETEX K 100 n
PSETEX K 100000 n
INCR K
DECR K
INCRBY K 5
DECRBY K 5
INCRBYFLOAT K 1.5
APPEND K n
STRLEN K
GETRANGE K 0 -1
SUBSTR K 0 -1
SETRANGE K 2 n
SETBIT K 7 1
GETBIT K 7
BITCOUNT K
BITPOS K 1
BITFIELD K INCRBY u8 0 1
BITFIELD K GET u8 0
BITFIELD_RO K GET u8 0
DEL K
UNLINK K
EXISTS K
TOUCH K
TYPE K
TTL K
PTTL K
EXPIRETIME K
PEXPIRETIME K
EXPIRE K 10
EXPIRE K 10 NX
EXPIRE K 10 XX
EXPIRE K 10 GT
EXPIRE K 10 LT
PEXPIRE K 10000
EXPIREAT K 4000000000
PEXPIREAT K 4000000000000
EXPIRE K -1
PERSIST K
DUMP K
OBJECT ENCODING K
RESTORE K 0 P
RESTORE K 0 P REPLACE
RESTORE K 5000 P
PFADD K e
PFCOUNT K
SORT K
SORT_RO K
MGET K O
EXISTS K O K
TOUCH K O
DEL K O
UNLINK K O
MSET K n O m
MSETNX K n D m
!MSETNX K n O m
RENAME K D
RENAMENX K D
RENAME O K
RENAMENX O K
COPY K D
COPY O K
COPY O K REPLACE
COPY K O REPLACE
BITOP AND D K O
BITOP OR K O O
BITOP NOT D K
BITOP NOT K O
~BITOP AND K D D
LCS K O)"},
    {"PFADD O a b",
     R"(PFCOUNT K O
PFMERGE K O
PFMERGE K D
PFMERGE D K O)"},
    {"HSET O f v",
     R"(HSET K g n
HSET K f n
HSETNX K f n
HMSET K f n
HGET K f
HMGET K f keep
HGETALL K
HKEYS K
HVALS K
HLEN K
HEXISTS K f
HSTRLEN K f
HDEL K f
HDEL K f keep
HINCRBY K c 1
HINCRBY K f 1
HINCRBYFLOAT K c 1.5
HRANDFIELD K
HRANDFIELD K 10 WITHVALUES
HSCAN K 0
HEXPIRE K 10 FIELDS 1 f
HEXPIRE K 10 NX FIELDS 2 f keep
HTTL K FIELDS 2 f keep
HPTTL K FIELDS 1 f
HEXPIRETIME K FIELDS 1 f
HPEXPIRETIME K FIELDS 1 f
HPERSIST K FIELDS 1 f)"},
    {"RPUSH O 2 1",
     R"(LPUSH K n
RPUSH K n
LPUSHX K n
RPUSHX K n
LPOP K
LPOP K 1
RPOP K
LLEN K
LRANGE K 0 -1
LINDEX K 0
LSET K 0 n
LINSERT K BEFORE x n
LREM K 0 x
LTRIM K 0 0
LPOS K x
LMPOP 1 K LEFT
LMPOP 2 K O LEFT
LMOVE K D LEFT RIGHT
LMOVE O K LEFT RIGHT
RPOPLPUSH K D
RPOPLPUSH O K
SORT O STORE K
~SORT D STORE K
SORT K STORE O)"},
    {"SADD O m o",
     R"(SADD K m
SADD K z
SREM K m
SCARD K
SISMEMBER K m
SMISMEMBER K m z
SMEMBERS K
SPOP K
SRANDMEMBER K
SRANDMEMBER K 5
SSCAN K 0
SMOVE K D m
SMOVE O K m
SINTER K O
SUNION K O
SDIFF O K
SDIFF K O
SINTERCARD 2 K O
SINTERSTORE D K O
SINTERSTORE O K O
SINTERSTORE K O O
~SINTERSTORE K O D
SUNIONSTORE D K O
SUNIONSTORE K O
~SUNIONSTORE K D D
SDIFFSTORE D O K
SDIFFSTORE K O
~SDIFFSTORE K O O
SDIFFSTORE O K O)"},
    {"ZADD O 1 m 5 o",
     R"(ZADD K 3 m
ZADD K XX 3 m
ZADD K GT CH 3 m
ZADD K INCR 1 m
ZINCRBY K 1 m
ZSCORE K m
ZMSCORE K m z
ZREM K m
ZCARD K
ZCOUNT K -inf +inf
ZLEXCOUNT K - +
ZRANGE K 0 -1 WITHSCORES
ZREVRANGE K 0 -1
ZRANGEBYSCORE K -inf +inf
ZREVRANGEBYSCORE K +inf -inf
ZRANGEBYLEX K - +
ZREVRANGEBYLEX K + -
ZRANK K m
ZREVRANK K m
ZPOPMIN K
ZPOPMAX K 2
ZRANDMEMBER K 10
ZREMRANGEBYRANK K 0 0
ZREMRANGEBYSCORE K -inf +inf
ZREMRANGEBYLEX K - +
ZSCAN K 0
ZMPOP 1 K MIN
ZMPOP 2 K O MIN
ZUNION 2 K O WITHSCORES
ZINTER 2 K O
ZDIFF 2 O K
ZINTERCARD 2 K O
ZUNIONSTORE D 2 K O
ZUNIONSTORE K 1 O
ZINTERSTORE D 2 K O
ZINTERSTORE O 2 K O
ZINTERSTORE K 2 O O
~ZINTERSTORE K 2 O D
ZDIFFSTORE D 2 O K
~ZDIFFSTORE K 2 O O
ZRANGESTORE D K 0 -1
ZRANGESTORE O K 0 -1
ZRANGESTORE K O 0 -1
~ZRANGESTORE K O 7 9)"},
    {"GEOADD O 13.36 38.11 m",
     R"(GEOADD K 13.36 38.11 m
GEOPOS K m
GEODIST K m n
GEOHASH K m
GEOSEARCH K FROMLONLAT 13 38 BYRADIUS 500 km
GEORADIUS K 13 38 500 km
GEOSEARCHSTORE D K FROMLONLAT 13 38 BYRADIUS 500 km
GEOSEARCHSTORE O K FROMLONLAT 13 38 BYRADIUS 500 km
GEOSEARCHSTORE K O FROMLONLAT 13 38 BYRADIUS 500 km
~GEOSEARCHSTORE K O FROMLONLAT 13 38 BYRADIUS 1 km
GEORADIUS O 13 38 500 km STORE K
GEORADIUS K 13 38 500 km STORE O)"},
    {"XADD O 1-0 f v",
     R"(XADD K 2-0 f v
XADD K NOMKSTREAM 2-0 f v
XLEN K
XRANGE K - +
XREVRANGE K + -
XDEL K 1-0
XTRIM K MAXLEN 0
XSETID K 5-0
XGROUP CREATE K g 0
XGROUP CREATE K g 0 MKSTREAM
XGROUP DESTROY K g
XINFO STREAM K
XPENDING K g
XACK K g 1-0
XCLAIM K g c 0 1-0
XAUTOCLAIM K g c 0 0
XREAD STREAMS K 0
XREAD STREAMS K O 0 0
XREADGROUP GROUP g c STREAMS K >)"},
    // Scripts. K is read, only declared, written, deleted, both, or moved over.
    {"SET O other",
     R"(EVAL_RO return{redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])} 2 K O
EVAL return{redis.call('GET',KEYS[1]),redis.call('GET',KEYS[2])} 2 K O
EVAL return(redis.call('SET',KEYS[2],'n')) 2 K O
EVAL return(redis.call('SET',KEYS[1],'n')) 2 K O
EVAL return(redis.call('SET',KEYS[1],'n','XX')) 2 K O
EVAL return(redis.call('DEL',KEYS[1])) 2 K O
EVAL redis.call('SET',KEYS[1],'n')return(redis.call('DEL',KEYS[1])) 2 K O
EVAL redis.call('DEL',KEYS[1])return(redis.call('SET',KEYS[1],'n')) 2 K O
EVAL return(redis.call('PERSIST',KEYS[1])) 2 K O
EVAL return(redis.call('EXPIRE',KEYS[1],'10')) 2 K O
EVAL return(redis.call('RENAME',KEYS[2],KEYS[1])) 2 K O
EVAL return(redis.call('HGETALL',KEYS[1])) 2 K O
EVAL return(redis.call('HLEN',KEYS[1])) 2 K O
EVAL return(redis.call('HSET',KEYS[1],'g','n')) 2 K O
EVAL return(redis.call('HDEL',KEYS[1],'f','keep')) 2 K O)"},
};
// What lapses: the whole key, one field of a hash, or a hash's last field.
struct TwinKey {
    const char* make;
    bool field;
};
const TwinKey kTwinKeys[] = {
    {"SET K 41", false},       {"HSET K f v keep v", false}, {"RPUSH K x y", false},
    {"SADD K m n", false},     {"ZADD K 1 m 2 n", false},    {"XADD K 1-0 f v", false},
    {"HSET K f v keep v", true}, {"HSET K f v", true},
};
enum class Route { Plain, Versioned, ExecOneOwner, ExecTwoOwners, Bare };
const char* const kRoutes[] = {"plain", "versioned", "EXEC one owner", "EXEC two owners",
                               "bare fan-out"};

struct Twin {
    Bed bed;
    Server& s = bed.s;
    const std::string k = key_on(s, 1, "key");
    int64_t start = 0;
    std::string other, target, payload, counted;
    unsigned cases = 0, different = 0, miscounted = 0;
    unsigned kept = 0;  // the hold outlived the command
    bool empty_store = false, refused = false;
    inline static char running[256];

    explicit Twin(bool armed) : bed(MaxmemoryPolicy::NoEviction, armed) {
        require(local(s, {"SET", k, "restored"}) == "+OK\r\n", "payload source");
        const auto dump = local(s, {"DUMP", k});
        payload = dump.substr(dump.find('\n') + 1);
        payload.resize(payload.size() - 2);
        bed.pass_one_ms();
        bed.reap();  // the bed's own keys
        start = instant;
    }
    Args words(const std::string& line) const {
        Args args;
        std::istringstream in(line);
        for (std::string word; in >> word;)
            args.push_back(word == "K" ? k : word == "O" ? other : word == "D" ? target
                           : word == "P" ? payload : word);
        return args;
    }
    std::string image() {
        std::string out;
        for (const auto& key : {k, other, target})
            for (const char* verb : {"TYPE", "PTTL", "DUMP", "HGETALL"})
                out += local(s, {verb, key});
        return out;
    }
    std::string world(bool hold, const TwinKey& key, const char* make, const std::string& line,
                      Route route) {
        // Both worlds run at one instant: some payloads carry absolute deadlines. The
        // IO pass before each of them ends whatever the previous one had registered.
        for (uint32_t io : {0u, 6u}) ExpiryCuts::settle(io);
        instant = start;
        require(ExpiryCuts::reap_bound(0) == 0, "nothing registered");
        for (const auto& name : {k, other, target}) local(s, {"DEL", name});
        const uint64_t keys = bed.expired(), fields = bed.late->field_expired();
        local(s, words(make));
        local(s, words(key.make));
        const auto deadline = std::to_string(instant + 1);
        local(s, key.field ? Args{"HPEXPIREAT", k, deadline, "FIELDS", "1", "f"}
                           : Args{"PEXPIREAT", k, deadline});
        bed.pass_one_ms();  // the deadline itself: still live, and the open unit's instant
        uint16_t ticket = 0;
        if (hold) ExpiryCuts::enter(6, ticket, [] { return instant.load(); });
        bed.pass_one_ms();
        require(bed.stored(k), "lapsed and still resident");
        std::string out;
        switch (route) {
            case Route::Plain:
                out = local(s, words(line));
                break;
            case Route::Versioned:  // a script's reservation demands a version of the key
                require(bed.late->atomic_script_pin(hash_of(k), slice(k)), "reserve the key");
                out = local(s, words(line));
                bed.late->atomic_script_unpin(hash_of(k), slice(k));
                release_records(s);
                break;
            case Route::ExecOneOwner:
            case Route::ExecTwoOwners:
                out = PublishedExec(s, {words(line)}).finish();
                break;
            case Route::Bare: {
                Fanout op(s, words(line));
                op.first(0);  // then K's owner is the first to run with all claims placed
                op.run([](const Task&, ScriptPhase) {});
                out = op.retire();
            }
        }
        bed.arm();
        ExpiryCuts::settle(0);  // the command's own unit, if it had one
        out += "\nat once " + image();
        bed.reap();
        out += "\nafter the timer " + image();
        const uint64_t gone = (bed.expired() - keys) + (bed.late->field_expired() - fields);
        kept += hold && !gone;
        ExpiryCuts::leave(ticket);
        ExpiryCuts::settle(6);
        bed.pass_one_ms();
        bed.reap();
        out += "\nat the end " + image();
        for (int shard = 0; shard < 2; ++shard) {
            auto& store = s.shard(shard).store();
            out += "keys " + std::to_string(store.size()) + " deadlines " +
                   std::to_string(store.expire_count()) + " hashes with a field deadline " +
                   std::to_string(store.field_expire_count()) + ' ';
        }
        counted = std::to_string(bed.expired() - keys) + " keys " +
                  std::to_string(bed.late->field_expired() - fields) + " fields";
        return out;
    }
    void compare(const TwinKey& key, const char* make, const std::string& line, Route route) {
        const int beside = route == Route::ExecOneOwner ? 1 : 0;
        other = key_on(s, beside, "other");
        target = key_on(s, beside, "target");
        std::snprintf(  // also for the crash handler: a crash must name its command
running, sizeof(running), "%s, %s after %s%s", line.c_str(),
                      kRoutes[static_cast<int>(route)], key.make, key.field ? " (field f)" : "");
        const auto free = world(false, key, make, line, route);
        const auto free_count = counted;
        const auto held = world(true, key, make, line, route);
        ++cases;
        if (free_count != counted && !refused &&
            !(empty_store && route == Route::ExecTwoOwners)) {
            ++miscounted;
            std::printf("  %s: expired unheld %s, held %s\n", running, free_count.c_str(),
                        counted.c_str());
        }
        if (free == held) return;
        ++different;
        size_t at = 0;
        while (free[at] == held[at]) ++at;
        at = at > 60 ? at - 60 : 0;
        std::printf("  %s\n    unheld %s\n    held   %s\n", running,
                    printable(free.substr(at, 200)).c_str(),
                    printable(held.substr(at, 200)).c_str());
    }
    static std::string printable(std::string reply) {
        for (char& c : reply)
            if (c < ' ' || c > '~') c = ' ';
        return reply;
    }
    void sweep() {
        for (const auto& family : kTwinFamilies) {
            std::istringstream lines(family.commands);
            for (std::string line; std::getline(lines, line);) {
                empty_store = line.front() == '~';
                refused = line.front() == '!';
                if (empty_store || refused) line.erase(0, 1);
                const std::string padded = line + ' ';
                const bool several = padded.find(" O ") != std::string::npos ||
                                     padded.find(" D ") != std::string::npos;
                const std::string verb = line.substr(0, line.find(' '));
                require(command_lookup(slice(verb)), "known command");
                for (const auto& key : kTwinKeys) {
                    if (!several && line.compare(verb.size(), 2, " K") == 0)
                        for (Route route : {Route::Plain, Route::Versioned})
                            compare(key, family.other, line, route);
                    compare(key, family.other, line, Route::ExecOneOwner);
                    if (!several) continue;
                    compare(key, family.other, line, Route::ExecTwoOwners);
                    compare(key, family.other, line, Route::Bare);
                }
            }
        }
    }
};
void name_crashes() {
    for (int crash : {SIGSEGV, SIGABRT, SIGBUS})
        std::signal(crash, [](int which) {
            const char* const parts[] = {"  CRASH in ", Twin::running, "\n"};
            for (const char* part : parts)
                if (write(2, part, std::strlen(part)) < 0) break;
            std::signal(which, SIG_DFL);
            std::raise(which);
        });
}
bool twin(bool armed) {
    name_crashes();
    Twin pair(armed);
    pair.sweep();
    std::printf("twin %s: of %u cases %u differ, %u count another number of expired keys, "
                "%u kept the key past the command\n", armed ? "armed" : "plain store", pair.cases,
                pair.different, pair.miscounted, pair.kept);
    return pair.kept && !pair.different && !pair.miscounted;
}
}  // namespace
