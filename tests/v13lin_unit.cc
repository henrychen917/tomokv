// Compare bytes requested by the handler. A freed temporary still counts.
// Build the arguments and check the complete reply outside the interval.
#include "v13_local_fixture.h"
#include <map>
using namespace data_test;

#ifndef TOMO_JEMALLOC
int main() {
    std::fprintf(stderr, "v13lin-unit requires jemalloc thread statistics\n");
    return 2;
}
#else
namespace {
// Check both sides of the short request boundary against jemalloc, including
// namespaced keys with an extended header. A failed growth must leave the old
// bytes reachable. Retry it through the normal replacement path.
void check_set_sizes() {
    for (uint32_t ns = 0; ns <= !kSingleDatabase; ++ns) {
        FlatStore store;
        for (uint32_t k : {0u, 1u, 7u, 24u, 111u, 119u, 120u, 254u, 255u}) {
            const std::string name(k, 'k');
            const Slice key(name.data(), k, ns);
            const auto hash = FlatStore::hash_key(key);
            const size_t prefix = sizeof(KvObj) + k + (ns || k >= 255 ? 4 : 0);
            auto* value = store.make_set_string(key, Slice("", 0));
            require(value && store.insert(hash, value) == FlatStore::InsertResult::Inserted, "seed SET");
            for (uint32_t n = 1; n <= 160; ++n) {
                const std::string next(n, 'x'), same(n, 'y');
                const bool fits = nallocx(prefix + n, 0) == nallocx(prefix + n - 1, 0);
                const auto result = store.try_overwrite(hash, key, Slice(next));
                if (!fits) {
                    require(result == FlatStore::OverwriteResult::NotPossible &&
                            value->str_value() == Slice(same.data(), n - 1), "SET changed class");
                    value = store.make_set_string(key, Slice(next));
                    require(value && store.insert(hash, value) == FlatStore::InsertResult::Inserted,
                            "replace SET");
                } else {
                    require(result == FlatStore::OverwriteResult::Updated, "grow within class");
                }
                require(value->str_value() == Slice(next) &&
                        store.try_overwrite(hash, key, Slice(same)) == FlatStore::OverwriteResult::Updated &&
                        store.find_no_touch(hash, key) == value && value->str_value() == Slice(same),
                        "same length SET");
            }
        }
    }
}

uint64_t allocated() {
    uint64_t value;
    size_t n = sizeof value;
    require(mallctl("thread.allocated", &value, &n, nullptr, 0) == 0 && n == sizeof value,
            "thread.allocated");
    return value;
}

using Costs = std::map<std::string, uint64_t>;
std::string number(int64_t v) { return ":" + std::to_string(v) + "\r\n"; }
std::string bulk(const std::string& v) {
    return "$" + std::to_string(v.size()) + "\r\n" + v + "\r\n";
}
std::string item(int i) { return "list-item-" + std::to_string(i); }

Costs measure(int n, bool finite) {
    Costs costs;
    Fixture f;
    if (finite)
        require(f.store.configure_maxmemory(true, SIZE_MAX, MaxmemoryPolicy::NoEviction, 1),
                "maxmemory");
    auto timed = [&](const Args& args, std::string name) {
        Request request(args);
        const auto start = allocated();
        request.run(f.sh);
        const auto bytes = allocated() - start;
        require(costs.emplace(name, bytes).second, "distinct case");
        size_t charge = 0;
        for (auto key : {"h", "s", "d", "l", "z", "lex", "queue", "v", "x"}) {
            if (auto* object = f.lookup(Slice(std::string(key)))) {
                require(kvobj_size(object) == kvobj_charged_size(object), "object charge");
                charge += kvobj_size(object);
            }
        }
        require(charge == f.store.object_bytes(), name.c_str());
        return request.reply();
    };
    auto run = [&](const Args& args, const std::string& want, std::string name = {}) {
        if (name.empty()) name = args.front();
        const auto reply = timed(args, name);
        if (reply != want) {
            std::fprintf(stderr, "%s expected %s got %.100s\n", name.c_str(), want.c_str(),
                         reply.c_str());
            std::exit(2);
        }
    };
    // The large arm stays off directory growth boundaries, with the
    // normal listpack limit. Both lists contain more than one node.
    for (int i = 0; i < n; i += 500) {
        Args h{"HSET","h"}, s{"SADD","s"}, z{"ZADD","z"}, l{"RPUSH","l"};
        for (int j = i; j < i + 500; ++j) {
            const auto x = std::to_string(j);
            h.insert(h.end(), {"f" + x, x});
            s.push_back("m" + x);
            z.insert(z.end(), {x, "m" + x});
            l.push_back(item(j));
        }
        Args lex{"ZADD","lex"};
        for (int j = i; j < i + 500; ++j) lex.insert(lex.end(), {"1", "m" + std::to_string(j)});
        require(f.call(lex) == number(500), "seed equal scores");
        Args other{"SADD","d"};
        other.insert(other.end(), l.begin()+2, l.end());
        require(f.call(other) == number(500), "seed set destination");
        require(f.call(h) == number(500) && f.call(s) == number(500) &&
                f.call(z) == number(500) && f.call(l) == number(i + 500), "seed collection");
        l[1] = "queue";
        require(f.call(l) == number(i + 500), "seed list destination");
    }
    for (auto key : {"h", "s", "z", "l", "d", "queue"})
        require(CollectionRef(f.lookup(Slice(std::string(key)))).encoding() != CollectionEncoding::Compact,
                "expanded setup");
    run({"HSET","h","f1","123"},number(0),"HSET one");
    run({"HSET","h","f1","a","f2","b"},number(0));
    run({"HMSET","h","new","1","also","2"},"+OK\r\n");
    run({"HSETNX","h","x","2"},number(1));
    run({"HINCRBY","h","f3","2"},number(5));
    run({"HINCRBYFLOAT","h","f4","0.5"},bulk("4.5"));
    run({"HEXPIRE","h","60","FIELDS","1","f5"},"*1\r\n:1\r\n");
    run({"HPEXPIRE","h","60000","FIELDS","1","f6"},"*1\r\n:1\r\n");
    run({"HEXPIREAT","h","4102444800","FIELDS","1","f7"},"*1\r\n:1\r\n");
    run({"HPEXPIREAT","h","4102444800000","FIELDS","1","f8"},"*1\r\n:1\r\n");
    run({"HPERSIST","h","FIELDS","1","f5"},"*1\r\n:1\r\n");
    run({"HDEL","h","new","also"},number(2));
    run({"EXPIRE","h","10"},number(1));
    run({"PEXPIRE","h","20000"},number(1));
    run({"EXPIREAT","h","4102444800"},number(1));
    run({"PEXPIREAT","h","4102444800000"},number(1));
    run({"PERSIST","h"},number(1));
    run({"SADD","s","x","y","x"},number(2));
    run({"SREM","s","y","x"},number(2));
    run({"SMOVE","s","d","m5"},number(1));
    run({"SMOVE","s","d","m7"},number(1),"SMOVE again");
    require(f.call({"SISMEMBER","s","m7"}) == number(0) &&
            f.call({"SISMEMBER","d","m7"}) == number(1), "moved once");
    require(f.call({"SISMEMBER","d","m5"}) == number(1) &&
            f.call({"SCARD","d"}) == number(n+2) && f.call({"SCARD","s"}) == number(n-2),
            "both moves retained");
    run({"SADD","s","m5"},number(1),"SADD after move");
    const auto popped = timed({"SPOP","s"}, "SPOP");
    const auto start = popped.find("\r\n");
    require(popped.starts_with('$') && start != std::string::npos && popped.size() >= start+5,
            "SPOP bulk");
    const auto member = popped.substr(start+2, popped.size()-start-4);
    require(popped == bulk(member) && member.starts_with('m') &&
            f.call({"SISMEMBER","s",member}) == number(0) && f.call({"SCARD","s"}) == number(n-2),
            "SPOP returns a removed member");
    run({"ZREMRANGEBYLEX","lex","[m3","[m3"},number(1));
    run({"ZMPOP","1","lex","MIN"},"*2\r\n"+bulk("lex")+"*1\r\n*2\r\n"+bulk("m0")+bulk("1"));
    run({"ZADD","z","CH","11","m1","12","m1","13","m2"},number(3));
    run({"ZADD","z","1","x","2","y"},number(2),"ZADD new");
    run({"ZINCRBY","z","1","m2"},bulk("14"));
    run({"ZREM","z","x","y"},number(2));
    run({"ZPOPMIN","z"},"*2\r\n"+bulk("m0")+bulk("0"));
    run({"ZPOPMAX","z"},"*2\r\n"+bulk("m"+std::to_string(n-1))+bulk(std::to_string(n-1)));
    run({"ZREMRANGEBYRANK","z","0","1"},number(2));
    run({"ZREMRANGEBYSCORE","z","20","21"},number(2));
    run({"GEOADD","z","13.3","38.1","g1","15.0","37.5","g2"},number(2));
    run({"LPUSH","l","x"},number(n+1));
    run({"RPUSH","l","y"},number(n+2));
    run({"LPUSHX","l","a"},number(n+3));
    run({"RPUSHX","l","b"},number(n+4));
    run({"LPOP","l"},bulk("a"));
    run({"RPOP","l"},bulk("b"));
    run({"LTRIM","l","1","-2"},"+OK\r\n");
    run({"LSET","l","5","new"},"+OK\r\n");
    run({"LSET","l","-5","tail"},"+OK\r\n","LSET tail");
    run({"LINSERT","l","BEFORE","new","mark"},number(n+1));
    run({"LPOS","l","mark"},number(5));
    run({"LREM","l","1","mark"},number(1));
    run({"LMOVE","l","l","LEFT","RIGHT"},bulk(item(0)));
    run({"RPOPLPUSH","l","l"},bulk(item(0)));
    require(f.call({"LINDEX","l","5"}) == bulk("new") &&
            f.call({"LINDEX","l","-5"}) == bulk("tail") &&
            f.call({"LLEN","l"}) == number(n), "edges and counts");

    run({"LMOVE","l","queue","LEFT","RIGHT"},bulk(item(0)),"LMOVE two lists");
    require(f.call({"LINDEX","l","0"}) == bulk(item(1)) &&
            f.call({"LINDEX","queue","-1"}) == bulk(item(0)), "first move edges");
    run({"RPOPLPUSH","queue","l"},bulk(item(0)),"RPOPLPUSH two lists");
    run({"LMOVE","queue","l","LEFT","RIGHT"},bulk(item(0)),"LMOVE again");
    run({"LMOVE","l","queue","RIGHT","LEFT"},bulk(item(0)),"LMOVE back");
    require(f.call({"LLEN","l"}) == number(n) && f.call({"LLEN","queue"}) == number(n) &&
            f.call({"LINDEX","l","-1"}) == bulk(item(n-1)) &&
            f.call({"LINDEX","queue","0"}) == bulk(item(0)), "move cycle");
    run({"LSET","queue","-1","end"}, "+OK\r\n", "LSET after move");

    run({"LMPOP","1","l","LEFT"},"*2\r\n"+bulk("l")+"*1\r\n"+bulk(item(0)));
    const auto length = n == 1000 ? 10000 : 10000000;
    require(f.call({"SET","v",std::string(length,'x')}) == "+OK\r\n", "seed string");
    run({"BITFIELD","v","SET","u8","8","5","GET","u8","8"},"*2\r\n:120\r\n:5\r\n");
    run({"SETBIT","v","0","1"},number(0));
    run({"SETRANGE","v","5","abc"},number(length));
    run({"APPEND","v","ab"},number(length+2));
    for (int i = 1; i <= n; ++i)
        require(f.call({"XADD","x",std::to_string(i)+"-0","f","v"}) ==
                    bulk(std::to_string(i)+"-0"), "seed stream");
    const auto id = std::to_string(n+1)+"-0";
    run({"XADD","x",id,"f","v"},bulk(id));
    run({"XDEL","x","2-0"},number(1));
    run({"XTRIM","x","MAXLEN",std::to_string(n-1)},number(1));
    const auto capped = std::to_string(n+2)+"-0";
    run({"XADD","x","MAXLEN","=",std::to_string(n-1),capped,"f","v"},bulk(capped),
        "XADD MAXLEN");
    require(f.call({"XLEN","x"}) == number(n-1), "trimmed length");
    const auto row = std::to_string(n)+"-0";
    run({"XSETID","x",std::to_string(n+3)+"-0"},"+OK\r\n");
    run({"XGROUP","CREATE","x","g",std::to_string(n-1)+"-0"},"+OK\r\n","XGROUP CREATE");
    run({"XREADGROUP","GROUP","g","a","COUNT","1","STREAMS","x",">"},
        "*1\r\n*2\r\n"+bulk("x")+"*1\r\n*2\r\n"+bulk(row)+"*2\r\n"+bulk("f")+bulk("v"));
    run({"XCLAIM","x","g","b","0",row,"JUSTID"},"*1\r\n"+bulk(row));
    run({"XAUTOCLAIM","x","g","c","0","0","COUNT","1","JUSTID"},
        "*3\r\n"+bulk("0-0")+"*1\r\n"+bulk(row)+"*0\r\n");
    run({"XACK","x","g",row},number(1));
    run({"XGROUP","DELCONSUMER","x","g","c"},number(0),"XGROUP DELCONSUMER");
    run({"XGROUP","CREATECONSUMER","x","g","c"},number(1),"XGROUP CREATECONSUMER");
    run({"XGROUP","SETID","x","g","0"},"+OK\r\n","XGROUP SETID");
    run({"XGROUP","DESTROY","x","g"},number(1),"XGROUP DESTROY");
    run({"SET","v","small"},"+OK\r\n");
    run({"DEL","lex"},number(1));
    run({"UNLINK","queue"},number(1));
    return costs;
}
}  // namespace

int main() {
    require(command_registry_init(false), "registry");
    check_set_sizes();
    Results out;
    {
        TypeLimits limits;
        limits.list.max_value = 128;
        Fixture f(limits);
        const std::string giant(256, 'w');
        require(f.call({"RPUSH","left",giant,"tail"}) == number(2) &&
                CollectionRef(f.lookup(Slice("left"))).encoding() == CollectionEncoding::Deque,
                "oversized list edge");
        require(f.call({"LMOVE","left","right","LEFT","RIGHT"}) == bulk(giant) &&
                f.call({"LINDEX","left","0"}) == bulk("tail") &&
                CollectionRef(f.lookup(Slice("left"))).encoding() == CollectionEncoding::Compact,
                "moved list shrinks like LPOP");
    }
    for (bool finite : {false, true}) {
        const auto small = measure(1000, finite);
        const auto large = measure(100000, finite);
        for (const auto& [name, bytes] : large) {
            const auto baseline = small.at(name);
            // Allow a pair of node payloads and their offset arrays, or
            // one stream block rollover. No term depends on cardinality.
            const auto allowance = 4ull * TypeLimits{}.list.max_value;
            std::printf("  allocated %lu -> %lu ", baseline, bytes);
            out.check(bytes <= baseline + allowance, name + (finite ? " finite" : ""));
        }
    }
    return out.finish();
}
#endif
