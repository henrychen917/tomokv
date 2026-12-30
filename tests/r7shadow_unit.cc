// The parser latches advisory owner hints. Issued ranks survive later
// publications. Admission still uses the executing owner's history.
#include "src/core/reorder.h"
#include <cstdio>
namespace tomo {
void multi_session_destroy(MultiSession* s) {
    if (s) std::abort();
}
}
namespace {
using namespace tomo;
using namespace tomo::r7;
void require(bool yes, const char* what) {
    if (!yes) {
        std::fprintf(stderr, "FAIL held rank: %s\n", what);
        std::exit(1);
    }
}
void unused(Shard&, Op&) { std::abort(); }
CommandSpec spec(const char* name, unsigned id, uint32_t flags) {
    CommandSpec s(name, 1, -1, flags, unused, 1, 1, 1, unused);
    s.id = id;
    return s;
}
}
int main(int argc, char** argv) {
    const auto control = argc == 2 ? std::strtoul(argv[1], nullptr, 10) : 0;
    cost::Hints hints;
    hints.init(2, 4 * cost::widths);
    auto range = spec("LRANGE", 1, CmdFlags::Readonly);
    auto write = spec("SETRANGE", 2, CmdFlags::Write);
    auto admin = spec("DEBUG", 3, CmdFlags::Admin);
    Client client(-1);
    auto issue = [&](const CommandSpec& verb, const char* key) {
        auto* op = client.rob().acquire();
        require(op, "ROB slot");
        op->spec = &verb;
        for (const char* arg : {verb.name, key, "0", "9"})
            require(op->push_arg(Slice(arg)), "args");
        op->state.store(OpState::Issued, std::memory_order_release);
        Task task{&client, client.rob().dispatch_id(), -1, nullptr};
        client.rob().publish();
        return task;
    };
    const auto task = issue(range, "key");
    const auto cell = cost::shape(client.rob().at(task.op_id));
    auto stamp = [&](Task raw, unsigned owner = 0) {
        const auto& op = client.rob().at(raw.op_id);
        parser_stamp(raw, *op.spec, op, hints.late(owner, cost::shape(op)));
        return raw;
    };
    require(stamp(task).shard == ~2, "unknown shape is late");
    hints.publish(0, cell, 1, true);
    if (control != 1) hints.collect(1);
    const auto issued = stamp(task);
    require(issued.shard == ~1, "parser latches ordinary owner hint");
    require(stamp(task, 1).shard == ~2, "owner hints are independent");
    const auto wide = issue(range, "longer-key");
    const auto other = cost::shape(client.rob().at(wide.op_id));
    require(other != cell, "distinct widths");
    if (control == 2) {
        hints.publish(0, other, 1, true);
        hints.collect(1);
    }
    require(stamp(wide).shard == ~2, "an unobserved width stays late");
    hints.publish(0, cell, 1, false);
    hints.collect(1);
    require(stamp(task).shard == ~2 && issued.shard == ~1, "issued rank survives promotion");
    const auto writer = issue(write, "key");
    hints.publish(0, cost::shape(client.rob().at(writer.op_id)), 1, true);
    hints.collect(1);
    require(stamp(writer).shard == ~1, "independent write shape");
    hints.collect(2);
    require(stamp(writer).shard == ~2, "new route forgets prior hints");
    const auto special = issue(admin, "key");
    require(stamp(special).shard == special.shard, "admin command stays special");
    if (control) return 2;
    std::puts("PASS held rank on owner, shape, publication and route changes");
}
