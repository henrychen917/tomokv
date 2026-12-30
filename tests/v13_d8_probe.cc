// The S2 sample may end in MemberSample's destructor, inside ExecutionScope
// but after the command's StrictReadContext. RoundProbe uses its own shard.
#include "src/core/ex_loop.h"
#include <cstdio>

namespace tomo {
struct FusedDrainTest {
    static int run() {
        Op read;
        read.reset();
        read.spec = command_lookup(Slice("GET"));
        if (!read.spec || !(read.spec->flags & CmdFlags::Readonly)) return 1;
        order::ExecutionScope client(0, &read);
        auto& probe = ExLoop::round_probe();
        if (probe.empty.store().atomic_read_epoch() != UINT64_MAX) return 1;
        probe.measure(1);
        if (order::current_op != &read || order::current_owner != 0 ||
            probe.empty.store().atomic_read_epoch() != UINT64_MAX)
            return 1;
        std::puts("PASS strict private GET during an outer read and scope restoration");
        return 0;
    }
};
} // namespace tomo

int main() {
    if (!tomo::command_registry_init(false)) return 1;
    return tomo::FusedDrainTest::run();
}
