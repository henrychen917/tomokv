// Stop at the producer channel. Require one complete frame for a small
// ordinary unit and one matching decision for both fragments of a split unit.
// An error must supply neither. Strict batches always use a reserved GCMT.
#include "v13_local_fixture.h"
#include "src/cmd/xshard.h"
#include "src/snapshot/format.h"

namespace tomo {
using data_test::require;

struct PersistFixTest {
    Server server;
    AofManager& log = server.aof();
    Ring ring;
    LoopSignals signals;
    AofOwnerContext context{0, &ring, &signals};

    PersistFixTest() {
        Config cfg;
        cfg.shards = 1;
        cfg.key_lb = cfg.client_lb = 0;
        cpu_set_t cpus;
        require(!sched_getaffinity(0, sizeof cpus, &cpus), "owner affinity");
        int cpu = 0;
        while (cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &cpus)) ++cpu;
        require(cpu < CPU_SETSIZE, "owner CPU");
        std::string placement = "ifid@" + std::to_string(cpu);
        cfg.place = placement.c_str();
        require(server.prepare_boot(cfg) && server.init(cfg), "private owner");
        command_bind_server(&server);
        log.server_ = &server;
        log.configured_ = true;
        log.nthreads_ = log.nshards_ = 1;
        log.chunk_in_ = std::make_unique<AofManager::ChunkChan[]>(log.nthreads_);
        log.writer_tid_ = 0;
        require(log.provision_storage(), "provision writer credits");
        // A split unit needs two fragments and its commit before this stopped writer drains.
        auto& window = log.chunk_in_[0].window;
        require(window.post_ceiling >= 3, "split group fits writer window");
        window.posting.store(3);
        log.recording_.store(true);
        auto& shard = server.shard(0);
        shard.set_cached_now_ms(1000);
        shard.store().aof().init(&log, shard.id(), 0);
    }
    ~PersistFixTest() {
        log.recording_.store(false);
        command_bind_server(nullptr);
    }

    bool check(const data_test::Args& args, const char* reply, bool refused = false) {
        auto& shard = server.shard(0);
        data_test::Request req(args);
        const bool changed = aof_execute_handler(shard, req.op, context);
        require(req.op.local_xshard(), "local dispatch");
        require(refused ? req.reply().starts_with('-') : req.reply() == reply, "command reply");
        if (changed) xshard_aof_emit_local(shard, req.op, context);
        require(shard.store().aof().flush(context) && !log.failed(), "producer flush");
        std::shared_ptr<AofGroupDecision> decision, fragment;
        const bool split = args[1].size() == kAofChunkBytes / 2;
#if TOMO_STRICT_BUILD
        const bool grouped = true;
#else
        const bool grouped = split;
#endif
        const bool rename = args[0] == "RENAME";
        unsigned chunks = 0, records = 0, commits = 0;
        bool matched = true;
        AofChunk* chunk;
        while (log.chunk_in_[0].recv(chunk)) {
            ++chunks;
            if (chunk->group_commit) {
                ++commits;
                decision = chunk->group;
            } else {
                if (!fragment) fragment = chunk->group;
                matched &= chunk->sid == shard.id() && chunk->group == fragment &&
                           bool(fragment) == grouped && chunk->records == (split ? 1u : 2u) &&
                           chunk->group_ticket_offsets.size() == (grouped ? chunk->records : 0);
                size_t start = 0;
                for (unsigned i = 0; matched && i < chunk->records; ++i, ++records) {
                    require(records < 2 && start + 40 <= chunk->bytes.size(), "two headers");
                    const auto* header = chunk->bytes.data() + start;
                    const auto length = snapshot_get_u32(header + 8);
                    const auto payload = snapshot_get_u64(header + 16);
                    const auto& key = args[rename ? 2 - records : 1 + 2 * records];
                    const bool erase = rename && records == 1;
                    const auto kind = grouped
                        ? (erase ? AofRecordKind::GroupDel : AofRecordKind::GroupPut)
                        : (erase ? AofRecordKind::Del : AofRecordKind::Put);
                    matched &= header[4] == static_cast<uint8_t>(kind) && key.size() == length &&
                        start + 40 + length <= chunk->bytes.size() &&
                        !std::memcmp(header + 40, key.data(), length) &&
                        snapshot_get_u64(header + 32) == (grouped ? fragment->ticket.load() : 0) &&
                        (!grouped || chunk->group_ticket_offsets[i] == start + 32);
                    start += 40 + length + payload;
                }
                matched &= start == chunk->bytes.size() &&
                           chunk->group_fragment_last == (grouped && records == 2);
            }
            delete chunk;
            log.chunk_in_[0].retire();
            --log.pending_chunks_;
        }
        require(!log.pending_chunks(), "channel drained");
        if (refused) return chunks == 0;
        if (!matched || records != 2 || commits != unsigned(grouped)) return false;
        if (!grouped) return chunks == 1;
        return chunks == (split ? 3u : 2u) && decision && fragment == decision &&
               decision->ticket && decision->commit_enqueued && !decision->aborted &&
               decision->participants == std::vector<uint32_t>{0};
    }
};
}  // namespace tomo

int main() {
    data_test::require(tomo::command_registry_init(false), "registry");
    tomo::PersistFixTest test;
    data_test::Results out;
    const size_t half = tomo::kAofChunkBytes / 2;
    const std::string a(half, 'a'), b(half, 'b'), c(half, 'c'), d(half, 'd');
    out.check(test.check({"MSET", "a", "one", "b", "two"}, "+OK\r\n") &&
              test.check({"MSET", a, "one", b, "two"}, "+OK\r\n"), "MSET small and split");
    out.check(test.check({"MSETNX", "c", "three", "d", "four"}, ":1\r\n") &&
              test.check({"MSETNX", c, "three", d, "four"}, ":1\r\n"), "MSETNX small and split");
    out.check(test.check({"RENAME", "a", "b"}, "+OK\r\n") &&
              test.check({"RENAME", a, b}, "+OK\r\n"), "RENAME small and split");
    out.check(test.check({"RENAME", "a", "b"}, "", true), "missing source is silent");
    data_test::require(test.server.shard(0).store().configure_maxmemory(
                           true, 1, tomo::MaxmemoryPolicy::NoEviction, 1), "quota");
    out.check(test.check({"MSET", "e", "five", "f", "six"}, "", true), "quota error is silent");
    return out.finish();
}
