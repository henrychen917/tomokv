// Compiled in a private source copy by v13_s3_trace.py. Require an observed
// store access on every row so a syntax-error reply cannot pass this test.
#define main s2_native_main
#include "v13_s2_native.cc"
#undef main
#include "src/cmd/command_keys.h"
#include <map>
namespace tomo {
static Slice wanted;
static unsigned touches,wrong;
static void observe(uint64_t hash, Slice key) {
    ++touches;
    if (!wanted.key_eq(key) || FlatStore::hash_key(wanted)!=hash) ++wrong;
}
static int trace() {
    const std::map<std::string,std::vector<std::string>> forms{
        {"BITFIELD",{"GET","i8","0"}},{"BITFIELD_RO",{"GET","i8","0"}},
        {"LINSERT",{"BEFORE","x","y"}},{"LPOS",{"x"}},
        {"ZRANGEBYLEX",{"-","+"}},{"ZREVRANGEBYLEX",{"+","-"}},
        {"ZREMRANGEBYLEX",{"-","+"}},{"ZLEXCOUNT",{"-","+"}},
        {"GEOSEARCH",{"FROMMEMBER","x","BYRADIUS","1","km"}},
        {"GEORADIUS_RO",{"0","0","1","km"}},
        {"GEORADIUSBYMEMBER_RO",{"x","1","km"}},
        {"XADD",{"*","field","value"}},{"XRANGE",{"-","+"}},{"XREVRANGE",{"+","-"}},
        {"XTRIM",{"MAXLEN","1"}},{"XSETID",{"1-0"}},{"XDEL",{"1-0"}},
        {"HEXPIRE",{"1","FIELDS","1","x"}},{"HPEXPIRE",{"1","FIELDS","1","x"}},
        {"HEXPIREAT",{"1","FIELDS","1","x"}},{"HPEXPIREAT",{"1","FIELDS","1","x"}},
        {"HTTL",{"FIELDS","1","x"}},{"HPTTL",{"FIELDS","1","x"}},
        {"HEXPIRETIME",{"FIELDS","1","x"}},{"HPEXPIRETIME",{"FIELDS","1","x"}},
        {"HPERSIST",{"FIELDS","1","x"}},{"HGETEX",{"FIELDS","1","x"}},
        {"HGETDEL",{"FIELDS","1","x"}},{"HSETEX",{"FIELDS","1","x","value"}},
    };
    FusedDrainTest f(false);
    unsigned points=0, failures=0;
    for (unsigned j=0; j<command_registry_size(); ++j) {
        const auto* spec = command_registry_at(j);
        if (spec->first_key<=0 || spec->last_key!=spec->first_key) continue;
        f.key = "touch-"+std::to_string(j);
        f.fresh_key();
        Op op;
        f.init(op,spec->name);
        if (!command_point_route(op) || (spec->flags & (r7::kExReorderSpecial|CmdFlags::AlwaysBroad)))
            continue;
        ++points;
        auto form = forms.find(spec->name);
        if (form!=forms.end()) {
            for (auto& arg : form->second) if (!op.push_arg(Slice(arg))) std::abort();
        }
        while (int(op.argc()) < spec->min_arity) if (!op.push_arg(Slice("1"))) std::abort();
        auto plan = command_keys(op);
        if (plan.key_count!=1) std::abort();
        wanted = command_key(op,plan,0);
        touches=wrong=0;
        s3_observe = observe;
        op.spec->handler(f.srv->shard(f.shard()),op);
        s3_observe = nullptr;
        const bool ok = touches && !wrong;
        std::printf("%s %s touches=%u wrong=%u",ok?"ok":"FAIL",spec->name,touches,wrong);
        if (!ok) std::printf(" reply=%.*s",int(op.reply.size()),op.reply.data());
        std::puts("");
        failures+=!ok;
    }
    std::printf("registry=%u points=%u failures=%u\n",unsigned(command_registry_size()),points,failures);
    return !points || failures;
}
}
int main() {
    std::setvbuf(stdout,nullptr,_IONBF,0);
    if (!tomo::command_registry_init(false)) std::abort();
    return tomo::trace();
}
