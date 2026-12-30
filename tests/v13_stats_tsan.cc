// Exercise the real INFO STATS and LB capture code in a serverless unit.
// Compile both the hot inline writers and the read side under TSAN.
#include "src/cmd/lbsignals.cc"
#include "src/cmd/t_server.cc"
#include <barrier>

int main() {
    using namespace tomo;
    Config cfg;
    cfg.shards = 16;
    cfg.databases = 1;
    cfg.key_lb = cfg.client_lb = 0;
    cfg.read_local = 1;
    Server s;
    if (!command_registry_init(false) || !s.prepare_boot(cfg) || !s.init(cfg)) return 2;
    command_bind_server(&s);
    ThreadCtx& thread = s.thread(0);
    Shard& shard = s.shard(0);
    std::barrier start(2);
    std::thread writer([&] {
        Rob<kRobWindow> rob;
        rob.set_read_local_arm_stats(thread.read_local_arm_stats_or_null());
        start.arrive_and_wait();
        ++thread.sig().ops;
        shard.note_execution(thread.domain());
        thread.note_atomic_group();
        shard.store().note_field_expired(1);
        rob.read_local_arm();
    });
    start.arrive_and_wait();
    const auto snap = lbsignals_capture(s);
    Op info;
    if (!info.push_arg(Slice("INFO")) || !info.push_arg(Slice("STATS"))) std::abort();
    cmd_info(s.shard(1), info);
    writer.join();
    if (snap.shards.empty() || snap.threads.empty() || info.reply.empty() ||
        !s.atomic_groups() || !shard.store().field_expired() ||
        !thread.read_local_stats().arm.arms || !thread.sig().ops || !shard.stats().ops)
        return 2;
    std::puts("INFO STATS and LB capture completed, all five owner writes observed after join");
}
