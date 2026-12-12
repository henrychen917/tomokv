// Immutable held ranks replace the retired shadow/distance scheduler fixtures.
#define TOMO_REORDER_LEARN_TEST
#define TOMO_REORDER_STAMP_TEST
#include "src/core/reorder.h"
#include <cstdio>
namespace tomo { void multi_session_destroy(MultiSession* s) { if (s) std::abort(); } }
namespace {
using namespace tomo;
using namespace tomo::r7;
void require(bool yes, const char* what) {
    if (!yes) { std::fprintf(stderr, "FAIL held rank: %s\n", what); std::exit(1); }
}
void unused(Shard&, Op&) { std::abort(); }
CommandSpec spec(const char* name, unsigned id, unsigned length, uint32_t flags) {
    CommandSpec s(name, 1, -1, flags, unused, 1, 1, 1, unused);
    s.id = id; s.set_length_class(length); return s;
}
}
int main(int argc, char** argv) {
    parser_stamp_control = argc == 2 ? std::strtoul(argv[1], nullptr, 10) : 0;
    auto learn = std::make_unique<ReorderLearn>(1);
    auto range = spec("LRANGE", 1, 2, CmdFlags::Readonly);
    auto write = spec("SETRANGE", 2, 2, CmdFlags::Write);
    auto admin = spec("DEBUG", 3, 0, CmdFlags::Admin);
    for (const auto* s : {&range, &write, &admin}) learn->register_command(*s);
    require(learn->rank_by_command[1] == 2 && learn->rank_by_command[2] == 1 &&
            learn->rank_by_command[3] == 0, "boot bytes resolve static fallback and holdability");
    Client client(-1);
    auto* op = client.rob().acquire(); require(op, "ROB slot");
    op->spec = &range;
    for (const char* arg : {"LRANGE", "key", "0", "9"}) op->push_arg(Slice(arg));
    op->state.store(OpState::Issued, std::memory_order_release);
    client.rob().publish();
    Task task{&client, 0, -1, nullptr};
    learn->rank_by_command[1].store(1);
    learn_shape_calls = 0;
    parser_stamp(task, range, *op, *learn);
    require(learned_length(task, 2) == 0, "parser byte latches learned short over static long");
    require(learn_shape_calls == 0, "agreeing shapes never compute a shape");
    learn->rank_by_command[1].store(2);
    require(learned_length(task, 2) == 0, "publication cannot change an issued rank");
    learn->rank_by_command[1].store(3);
    learn->table[8 + 4].store(kLearnValid | 2);
    parser_stamp(task, range, *op, *learn);
    require(learned_length(task, 0) == 2 && learn_shape_calls == 1, "differing shapes select the cell");
    learn->fold(1);
    require(learn->rank_by_command[1] == 2 && learn->rank_by_command[2] == 1,
            "fold without samples preserves static fallback and short writes");
    if (parser_stamp_control) return 2;
    std::puts("PASS held rank: static/learned bytes, holdability, no shape, immutable issue rank");
}
