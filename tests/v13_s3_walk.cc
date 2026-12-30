// COUNT is the length of a page. Stop only on a public cursor boundary and compare the
// complete replies against the same stable members in all representations.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
#include <set>
#include "src/cmd/collection_scan.h"
namespace tomo {
struct CoreConcurrencyTest {
    using F = FusedDrainTest;
    static void scores() {
        unsigned tested = 0;
        auto check = [&](double score) {
            char text[kDoubleTextMax];
            const auto end = std::to_chars(text, text + sizeof(text), score,
                                           std::chars_format::general,
                                           std::numeric_limits<double>::max_digits10);
            const auto wire = "$" + std::to_string(end.ptr - text) + "\r\n" +
                              std::string(text, end.ptr) + "\r\n";
            for (bool resp3 : {false, true}) {
                Op op;
                op.reset();
                if (resp3) op.mark_resp3();
                scan_score(op, score, true);
                F::require(std::string_view(op.reply.data(), op.reply.size()) == wire,
                           "expanded ZSCAN score changed");
                ++tested;
            }
        };
        for (double boundary : {0.0, 1.0, 0.1, 0.0001, 1e-5, 0x1p53, 1e16, 1e17, 1e18,
                                std::numeric_limits<double>::max()})
            for (double sign : {-1., 1.}) {
                check(sign * boundary);
                check(sign * std::nextafter(boundary, 0.));
                check(sign * std::nextafter(boundary, INFINITY));
            }
        for (int i = -1000; i <= 1000; ++i) check(i);
        std::printf("ok ZSCAN score spellings=%u\n", tested);
    }
    static bool walk(const char* verb,const char* put) {
        F f(false);
        f.loop.seed_round_cost();
        slices::threshold = 1000;  // a page of 16 microseconds, however slow this build is
        const bool set = !std::strcmp(put,"SADD");
        std::set<std::string> expected;
        constexpr unsigned population = 16*rounds::width*kRobWindow;  // more than a slice
        for (unsigned i=0; i<population; ++i) {
            const auto name = "m-"+std::to_string(i);
            expected.insert(name);
            Op op;
            f.init(op,put);
            if (!std::strcmp(put,"ZADD")) F::require(op.push_arg(Slice("1")),"score");
            F::require(op.push_arg(Slice(name)),"member");
            if (!std::strcmp(put,"HSET")) F::require(op.push_arg(Slice("1")),"value");
            op.spec->handler(f.srv->shard(f.shard()),op);
            F::require(op.reply.size() && op.reply.data()[0]!='-',"seed");
        }
        std::string cursor="0", count=std::to_string(uint64_t(population)*population);
        std::set<std::string> seen,cursors;
        do {
            F::require(cursors.insert(cursor).second && cursors.size()<=population*rounds::width,
                       "cursor progress");
            Op op;
            f.init(op,verb);
            for (auto a : {Slice(cursor),Slice("COUNT"),Slice(count)})
                F::require(op.push_arg(a),"cursor args");
            op.spec->handler(f.srv->shard(f.shard()),op);
            std::string_view remaining(op.reply.data(),op.reply.size());
            auto length = [&](char kind) {
                auto end = remaining.find("\r\n");
                F::require(end!=remaining.npos && end>1 && remaining[0]==kind,"valid header");
                auto number = std::stoull(std::string(remaining.substr(1,end-1)));
                remaining.remove_prefix(end+2);
                return number;
            };
            auto bulk = [&] {
                auto n = length('$');
                F::require(n<=remaining.size() && remaining.substr(n,2)=="\r\n","complete bulk");
                std::string value(remaining.substr(0,n));
                remaining.remove_prefix(n+2);
                return value;
            };
            F::require(length('*')==2,"pair");
            cursor = bulk();
            auto items = length('*');
            F::require(set || !(items%2),"even pair arity");
            for (unsigned i=0; i<items; i+=set?1:2) {
                F::require(seen.insert(bulk()).second,"stable visit once");
                if (!set) F::require(bulk()=="1","score/value");
            }
            F::require(remaining.empty(),"no extra bytes");
        } while (cursor!="0");
        F::require(seen==expected,"exact stable union");
        // As in Redis, COUNT bounds a page and nothing else does: neither the slices that it takes nor the
        // work that others have in between. A count of a thousand million is the whole collection.
        std::printf("%s %s visits=%zu members=%zu\n",cursors.size()==1?"ok":"FAIL",
                    verb,cursors.size(),seen.size());
        return cursors.size()==1;
    }
};
}
int main() {
    using namespace tomo;
    FusedDrainTest::require(command_registry_init(false),"registry");
    CoreConcurrencyTest::scores();
    unsigned failures=0;
    failures+=!CoreConcurrencyTest::walk("HSCAN","HSET");
    failures+=!CoreConcurrencyTest::walk("SSCAN","SADD");
    failures+=!CoreConcurrencyTest::walk("ZSCAN","ZADD");
    return failures!=0;
}
