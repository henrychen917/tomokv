// Serverless PS1/PS2/PS14 schedules. No listener, io_uring setup or load generator.
#include "src/core/server.h"
#include "src/cmd/command.h"
#include <chrono>
#include <fcntl.h>
#include <thread>
#include <unistd.h>

using namespace tomo;
static void require(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "FAIL persistfix: %s\n", why);
        std::exit(1);
    }
}
static std::atomic<bool> waited{false};

namespace tomo {
bool aof_debug_frame_state(const std::string&, uint32_t, uint64_t, uint64_t) noexcept;
struct PersistFixTest {
    Server server;
    AofManager& aof = server.aof();
    CommandSpec spec{"SET", 3, 3, CmdFlags::Write, nullptr, 1, 1, 1};
    unsigned notifications = 0;

    PersistFixTest() {
        aof.server_ = &server;
        aof.configured_ = true;
        aof.engine_ = PersistIoEngine::Normal;
        aof.nthreads_ = 2;
        aof.writer_tid_ = 0;
        aof.chunk_in_ = std::make_unique<AofManager::ChunkChan[]>(2);
        aof.recording_.store(true);
        aof.fsync_policy_.store(AppendFsyncPolicy::Always);
        aof.auto_rewrite_percentage_.store(0);
        spec.flags = CmdFlags::Write;
    }
    void posts(uint32_t owner, uint64_t sequence) {
        aof.posted_sequence_.store(sequence);
        aof.chunk_in_[owner].cover.store(sequence);
    }
    void complete(Op& op) {
        op.spec = &spec;
        op.state.store(OpState::Free);
        if (!aof.defer_completion(0, op, nullptr)) {
            op.state.store(OpState::Done, std::memory_order_release);
            ++notifications;
        }
    }
    void pass(bool posted) {
        aof.finish_completions(0, posted, this, [](void* p, Client*) {
            ++static_cast<PersistFixTest*>(p)->notifications;
        });
    }
    void ack_window() {
        Op op;
        complete(op);
        // Done must remain unavailable, both before post and after post but before fsync.
        pass(false);
        require(op.state.load() != OpState::Done && notifications == 0,
                "acknowledgement cannot precede post");
        posts(0, 1);
        aof.written_sequence_.store(1);
        pass(true);
        require(op.state.load() != OpState::Done && aof.send_gate_waits() > 0,
                "acknowledgement cannot precede fsync");
        aof.durable_sequence_.store(1);
        pass(true);
        require(op.state.load() == OpState::Done && notifications == 1,
                "durable batch releases exactly one completion");
        std::puts("PASS persistfix ack-window: unposted, posted, durable");
    }
    void remote_window() {
        Op op;
        op.attach_scatter_state(reinterpret_cast<ScatterState*>(uintptr_t{1}));
        aof.chunk_in_[1].buffered.store(7);
        complete(op);
        pass(true);
        require(op.state.load() != OpState::Done,
                "remote fragment must post before final completion");
        aof.chunk_in_[1].published.store(7);
        posts(1, 2);
        aof.written_sequence_.store(2);
        pass(true);
        require(op.state.load() != OpState::Done, "remote fragment must become durable");
        aof.durable_sequence_.store(2);
        pass(true);
        require(op.state.load() == OpState::Done && notifications == 1,
                "remote posted generation releases completion");
        op.detach_scatter_state();
        std::puts("PASS persistfix remote-window: final owner waits for buffered remote fragment");
    }
    void blocking_window() {
        Op op;
        op.spec = &spec;
        op.attach_blocking_state(reinterpret_cast<BlockingState*>(uintptr_t{1}));
        require(op.state.load() == OpState::Free, "blocking dispatch keeps reset Free state");
        // Two owners offer the same completion, including cancellation after execution.
        std::thread other([&] { require(aof.defer_completion(1, op, nullptr), "second offer"); });
        require(aof.defer_completion(0, op, nullptr), "first offer");
        other.join();
        require(op.state.load() == OpState::AofWait, "blocking completion claimed from Free");
        require(aof.chunk_in_[0].pending.size() + aof.chunk_in_[1].pending.size() == 1,
                "exactly one receipt across competing owners");
        aof.chunk_in_[1].buffered.store(1);
        posts(0, 1);
        posts(1, 1);
        auto both = [&] {
            for (uint32_t tid : {0u, 1u})
                aof.finish_completions(tid, false, this, [](void* p, Client*) {
                    ++static_cast<PersistFixTest*>(p)->notifications;
                });
        };
        for (uint32_t tid : {0u, 1u})
            aof.finish_completions(tid, true, this, [](void* p, Client*) {
                ++static_cast<PersistFixTest*>(p)->notifications;
            });
        require(op.state.load() == OpState::AofWait && notifications == 0,
                "posted blocking receipt cannot retire before fsync");
        require(aof.defer_completion(0, op, nullptr), "AofWait duplicate is absorbed");
        aof.durable_sequence_.store(1);
        both();
        require(op.state.load() == OpState::Done && notifications == 1,
                "durability releases one blocking completion");
        require(aof.defer_completion(1, op, nullptr), "Done duplicate is absorbed");
        both();
        require(notifications == 1 && !aof.completions_pending(0) && !aof.completions_pending(1),
                "no duplicate or stranded receipt");
        op.detach_blocking_state();
        std::puts(
            "PASS aofblock: Free claim, competing owners, delayed fsync, duplicate completion");
    }
    void shutdown_window() {
        char path[] = "build/persistfix/shutdown-XXXXXX";
        aof.fd_ = ::mkstemp(path);
        require(aof.fd_ >= 0, "create disposable shutdown file");
        ::unlink(path);
        aof.chunk_in_[0].stopped.store(true);
        ThreadCtx writer;
        Ring ring;
        waited.store(false);
        PersistFixHooks::shutdown_wait = [] { waited.store(true, std::memory_order_release); };
        std::thread closer([&] { aof.writer_shutdown(writer, ring); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!waited.load(std::memory_order_acquire) && aof.recording() &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        const bool held = waited.load() && aof.recording();
        aof.chunk_in_[1].stopped.store(true, std::memory_order_release);
        closer.join();
        PersistFixHooks::shutdown_wait = nullptr;
        require(held, "writer cannot close before producers stop posting");
        const auto report = aof.persistence_report();
        require(!report.recording && !report.failed && !report.drain_gave_up &&
                    report.producers_stopped == 2 && report.pending_chunks == 0,
                "shutdown persistence witness is clean after barrier");
        std::puts(
            "PASS persistfix shutdown-window: writer waited, all producers stopped, file closed");
    }
    void refusal() {
        aof.recording_.store(false);
        auto chunk = std::make_unique<AofChunk>();
        Ring ring;
        LoopSignals signals;
        require(!aof.post_chunk(1, chunk, ring, signals) && chunk,
                "refused chunk stays owned by producer");
        require(aof.persistence_report().refused == 1,
                "refused post appears in persistence report");
        std::puts("PASS persistfix refusal: retained chunk, counter and log line");
    }
    void frame_state() {
        char directory[] = "build/persistfix/frame-state-XXXXXX";
        require(::mkdtemp(directory), "create disposable DEBUG state directory");
        const std::string path = std::string(directory) + "/debug-aof-frame-state";
        auto contents = [&] {
            const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            require(fd >= 0, "DEBUG state was published");
            char text[80];
            const ssize_t count = ::read(fd, text, sizeof(text));
            ::close(fd);
            require(count > 0, "DEBUG state is complete");
            return std::string(text, static_cast<size_t>(count));
        };
        require(aof_debug_frame_state(directory, 5, 0, 100), "initial DEBUG state publication");
        require(contents() == "5 0 100\n", "initial counters are exact");
        require(aof_debug_frame_state(directory, 5, 4, 104), "replace DEBUG state publication");
        require(contents() == "5 4 104\n", "queued-window counters are exact");
        require(::access((path + ".tmp").c_str(), F_OK) != 0, "temporary file was renamed");
        require(aof_debug_frame_state(directory, UINT32_MAX, UINT64_MAX, UINT64_MAX),
                "full-width counters fit the publication buffer");
        require(contents() == "4294967295 18446744073709551615 18446744073709551615\n",
                "full-width counters are not truncated");
        ::unlink(path.c_str());
        aof.directory_path_ = directory;
        aof.maybe_pause_rewrite(AofRewriteDebugStage::AfterManifest);
        require(::access(path.c_str(), F_OK) != 0, "unarmed DEBUG pause publishes nothing");
        aof.posted_sequence_.store(100);
        aof.debug_rewrite_pause_.store(AofRewriteDebugStage::AfterManifest);
        std::thread paused([&] { aof.maybe_pause_rewrite(AofRewriteDebugStage::AfterManifest); });
        auto observe = [&](const std::string& expected) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (::access(path.c_str(), F_OK) == 0 && contents() == expected) return;
                std::this_thread::yield();
            }
            require(false, "armed DEBUG pause must publish actual queue counters");
        };
        observe("0 0 100\n");
        aof.pending_chunks_.store(4);
        aof.posted_sequence_.store(104);
        observe("0 4 104\n");
        aof.debug_rewrite_pause_.store(AofRewriteDebugStage::None);
        paused.join();
        aof.pending_chunks_.store(0);
        require(
            ::access(path.c_str(), F_OK) != 0 &&
                ::access((std::string(directory) + "/debug-aof-rewrite-stage").c_str(), F_OK) != 0,
            "DEBUG release removes both observations");
        ::rmdir(directory);
        require(!aof_debug_frame_state(directory, 5, 4, 104),
                "publication failure is not reported as a witness");
        std::puts(
            "PASS frame-state: unarmed/armed/released pause, exact counters, atomic rename, failed publication");
    }
    // Drive the actual production writer without a listener, worker, or initialized Ring: a group with a part from each
    // producer, its GCMT on either one, and a record of more frames than any write takes. Such a record goes to the
    // writer whole, its first frame owns the others (this unit used to post them one by one, which nobody does any
    // more). In a shard of its own, 2, it can open while a GCMT is ready: when a pass has room for one frame, markers
    // and data take turns. In a shard of the group, 1, it stands on the group and waits for the GCMT.
    void frame_order(bool drain_all, uint32_t committer, uint32_t shard, bool break_guard) {
        char path[] = "build/persistfix/frameorder-XXXXXX";
        aof.fd_ = ::mkstemp(path);
        require(aof.fd_ >= 0, "create disposable frame-order file");
        ::unlink(path);
        aof.nshards_ = 3;
        aof.next_sequence_.assign(3, 0);
        aof.fsync_policy_.store(AppendFsyncPolicy::No);
        ThreadCtx writer;
        Ring ring;
        LoopSignals signals;
        require(aof.provision_storage(), "room for the log");
        aof.chunk_in_[0].limits.frames = 1;
        auto group = aof_create_group(aof, {0, 1});
        require(bool(group), "create real group decision");
        group->ticket.store(1);
        const auto frame = [](uint32_t sid, uint32_t sequence, uint32_t flags) {
            auto chunk = std::make_unique<AofChunk>();
            chunk->sid = static_cast<int32_t>(sid);
            chunk->sequence = sequence;
            chunk->flags = flags;
            chunk->bytes.assign(8, 'L');  // physical-framing unit; no logical replay claim
            return chunk;
        };
        for (uint32_t producer : {0u, 1u}) {
            auto part = frame(producer, 0, 0);
            part->group = group;
            part->group_fragment_last = true;
            require(aof.post_chunk(producer, part, ring, signals), "post a part of the group");
        }
        AofOwnerContext context{committer, &ring, &signals};
        require(aof_commit_group(aof, group, 1, context), "post GCMT after both fragments");
        require(aof.pending_chunks() == 3, "complete group is queued before the record");
        constexpr uint32_t frames = 272;
        const bool behind = shard == 1;
        auto record = frame(shard, behind, AofFrameLargeBegin);
        AofChunk* last = record.get();
        for (uint32_t i = 1; i < frames; ++i) {
            last->next =
                frame(shard, behind + i, i + 1 == frames ? uint32_t{AofFrameLargeEnd} : 0u);
            last = last->next.get();
        }
        require(aof.post_chunk(1, record, ring, signals) && aof.pending_chunks() == 3 + frames,
                "the record is queued before writer release");
        for (int i = 0; i < 9 && aof.pending_commits_.empty(); ++i)
            aof.writer_pass(writer, ring, drain_all);
        require(aof.pending_commits_.size() == 1 && aof.group_dependencies_ready(*group) &&
                    aof.groups_committed() == 0 && aof.stream_owner_.open_token(),
                "the writer has a ready GCMT and no more room in this pass");
        aof.chunk_in_[0].data_first = true;  // as after a pass that began with a marker
        aof.writer_pass(writer, ring, drain_all);
        if (behind) {
            require(aof.groups_committed() == 1 && aof.stream_owner_.open_token(),
                    "a record that stands on the group lets its GCMT go first");
        } else {
            require(aof.stream_owner_.large_token() && aof.pending_commits_.size() == 1 &&
                        aof.group_dependencies_ready(*group),
                    "ready GCMT and OPEN large record coexist");
            if (break_guard) {
                // Throwaway negative control: bypass writer_pass's large-token guard using an
                // unrelated open token. The passes below must reject the premature GCMT.
                AofStreamOwner unrelated;
                uint32_t budget = 1;
                io_uring_sqe* last_write = nullptr;
                aof.chunk_in_[0].control_visits = 1;
                require(aof.drain_pending_commits(*unrelated.open_token(), budget, ring,
                                                  last_write) == 1,
                        "the control has put a GCMT into the record");
            }
            require(aof.control_defers() > 0 && aof.groups_committed() == 0,
                    "ready GCMT MUST stay outside the open large record");
        }
        for (uint32_t pass = 0; pass < 2 * frames && aof.pending_chunks() && !aof.failed();
             ++pass) {
            aof.writer_pass(writer, ring, drain_all);
            if (aof.stream_owner_.large_token())
                require(aof.groups_committed() == behind,
                        "no GCMT in any large-record continuation");
        }
        require(!aof.failed() && aof.pending_chunks() == 0 && aof.groups_committed() == 1 &&
                    aof.stream_owner_.open_token(),
                "GCMT commits only after LargeEnd");
        std::printf("PASS frame-order: drain_all=%u committer=%u record %s deferrals=%llu\n",
                    drain_all, committer, behind ? "behind the group" : "in a shard of its own",
                    static_cast<unsigned long long>(aof.control_defers()));
    }
};
}

static_assert(sizeof(Op) == 384 && sizeof(Client) == 2048 && sizeof(ThreadCtx) == 1408);
static_assert(sizeof(Shard) == 1440 && sizeof(FlatStore) == 944 && sizeof(Rob<64>) == 192);
static_assert(sizeof(AtomicEntry) == 144 && sizeof(Config) == 624);

int main(int argc, char** argv) {
    require(argc == 2,
            "usage: persistfix-unit ack|remote|shutdown|refusal|frameorder|frameorder-no-guard");
    const std::string mode(argv[1]);
    if (mode == "frameorder" || mode == "frameorder-no-guard") {
        {
            PersistFixTest test;
            test.frame_state();
        }
        for (uint32_t shard : {2u, 1u})
            for (bool drain_all : {false, true})
                for (uint32_t committer : {0u, 1u}) {
                    PersistFixTest test;
                    test.frame_order(drain_all, committer, shard, mode == "frameorder-no-guard");
                }
        return 0;
    }
    PersistFixTest test;
    if (mode == "ack")
        test.ack_window();
    else if (mode == "remote")
        test.remote_window();
    else if (mode == "blocking")
        test.blocking_window();
    else if (mode == "shutdown")
        test.shutdown_window();
    else if (mode == "refusal")
        test.refusal();
    else
        require(false, "unknown schedule");
}
