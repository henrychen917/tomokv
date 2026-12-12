// Exhaustive registry/argument equivalence against the pre-rl12final predicates.
#include "src/core/broad_order.h"
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>

using namespace tomo;

static bool before_broad(const Op& op) {
    const CommandSpec& spec = *op.spec;
    if (spec.flags & CmdFlags::StreamRoute) return false;
    if (spec.first_key == 0) {
        const Slice name(spec.name);
        if (name == Slice("PING") || name == Slice("ECHO") || name == Slice("TIME") ||
            name == Slice("LOLWUT") || name == Slice("COMMAND")) return false;
        return true;
    }
    if (spec.flags & (CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::ConfigRoute))
        return true;
    if (static_cast<uint32_t>(spec.first_key) >= op.argc()) return true;
    if (spec.flags & CmdFlags::ScriptRoute) {
        const Slice count = op.arg(2);
        for (uint32_t i = 0; i < count.n; ++i)
            if (count.p[i] != '0' && !(i == 0 && (count.p[i] == '-' || count.p[i] == '+')))
                return false;
        return true;
    }
    return false;
}

static bool before_publish(const Op& op) {
    if (!op.spec || op.spec->first_key != 0) return false;
    const Slice name(op.spec->name);
    return name == Slice("PUBLISH") || name == Slice("SPUBLISH");
}

int main(int argc, char**) {
    const bool armed = argc > 1;
    if (!command_registry_init(true, armed, armed)) return 1;
    unsigned shapes = 0, admitted = 0, always = 0, maybe = 0;
    for (unsigned id = 0; id < command_registry_size(); ++id) {
        const auto* row = command_registry_at(id);
        always += !!(row->flags & CmdFlags::AlwaysBroad);
        maybe += !!(row->flags & CmdFlags::BroadRoute) && !(row->flags & CmdFlags::AlwaysBroad);
        std::set<unsigned> counts{0, 1, 2, 3, 4, 5, 8, unsigned(row->min_arity)};
        for (int n = row->first_key - 1; n <= row->first_key + 1; ++n)
            if (n >= 0) counts.insert(n);
        if (row->max_arity >= 0) counts.insert(row->max_arity);
        for (const CommandSpec* spec : {row, command_notify_variant(row), command_tls_variant(row),
                                       command_tls_variant(command_notify_variant(row))})
            for (unsigned argc : counts)
                for (const char* sub : {"HELP", "STATS", "ENCODING", "GET", "SET", "KILL", "STREAMS", "invalid"})
                    for (const char* count : {"0", "1", "+0", "-0", "00", "+00", "-00", "", "+", "-", "invalid", "01", "-1", "+1", "0x0"}) {
                        Op op;
                        op.spec = spec;
                        for (unsigned i = 0; i < argc; ++i)
                            if (!op.push_arg(Slice(i == 0 ? spec->name : i == 1 ? sub : i == 2 ? count : "key")))
                                return 1;
                        const bool old = before_broad(op);
                        const bool valid = command_arity_ok(*spec, argc);
                        if (command_is_broad_route(op) != old ||
                            command_is_publish(op) != before_publish(op) ||
                            (valid && command_is_broad_admission(op) != old)) {
                            std::fprintf(stderr, "FAIL route equivalence %s argc=%u sub=%s numkeys=%s valid=%d\n",
                                         spec->name, argc, sub, count, valid);
                            return 1;
                        }
                        ++shapes;
                        admitted += valid;
                    }
    }
    Op unknown;
    if (command_is_publish(unknown) || before_publish(unknown)) return 1;
    std::printf("PASS route equivalence armed=%d rows=%u variants=4 shapes=%u arity-valid=%u always=%u maybe=%u size=%zu\n",
                armed, command_registry_size(), shapes, admitted, always, maybe, sizeof(CommandSpec));
}
