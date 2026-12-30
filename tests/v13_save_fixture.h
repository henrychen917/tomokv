// Real fused owner state machines and file IO, driven synchronously without a listener.
#pragma once
#include "src/core/io_loop.h"
#include <filesystem>
#include <functional>
#include <memory>

namespace tomo {
inline void check_save(bool ok, const char* why) {
    if (!ok) {
        std::fprintf(stderr, "fixture setup failed: %s\n", why);
        std::exit(2);
    }
}

// The records of every stream of a file, as a loader gets them.
[[maybe_unused]] static std::vector<std::vector<uint8_t>> contents(const RecoveryStreams& plan) {
    std::vector<uint32_t> which(plan.frames.size());
    for (uint32_t sid = 0; sid < which.size(); ++sid) which[sid] = sid;
    std::vector<std::vector<uint8_t>> out(which.size());
    std::string error;
    check_save(plan.feed(which, [&](size_t i, const uint8_t* bytes, uint64_t length) {
        out[i].insert(out[i].end(), bytes, bytes + length);
        return true;
    }, error), "stream read");
    return out;
}

struct CoreConcurrencyTest {
    using Phase = SnapshotManager::Phase;
    using Result = SnapshotManager::StartResult;
    char directory[sizeof("build/snap-XXXXXX")] = "build/snap-XXXXXX";
    Server server;
    Ring ring;
    std::vector<std::unique_ptr<ExLoop>> owners;
    std::function<void()> before_pass;
    size_t passes = 0;
    size_t driver = 0;  // the IO that drives captures: the first, or the log's elected writer

    ThreadCtx& writer() { return server.thread(server.placement().ifid_threads()[driver]); }
    std::string path() { return std::string(directory) + "/dump.tomo"; }
    explicit CoreConcurrencyTest(bool uring = false, bool log = false, bool enable = false) {
        check_save(mkdtemp(directory), "private storage");
        Config cfg;
        cfg.dir = directory;
        cfg.shards = 16;
        cfg.databases = kSingleDatabase ? 1 : 16;
        cfg.appendonly = log;
        cfg.thread_mode = ThreadMode::Fused;
        cfg.enable_debug_command = DebugCommandMode::Yes;
        cfg.key_lb = cfg.client_lb = 0;
        cfg.net_io = uring ? NetIoEngine::Uring : NetIoEngine::Epoll;
        // The last IO drives CONFIG on one of its own shards. With more
        // workers than shards it can have none, so use the gate geometry.
        auto cpus = hw::affinity();
        check_save(cpus.size() >= 8, "eight allowed workers");
        cpus.resize(8);
        check_save(server.prepare_boot(cfg, {cpus, {}, {}}) && server.init(cfg), "fused fixture");
        command_bind_server(&server);
        g_ring_epoll_mode = !uring;
        check_save(ring.init(64), "writer ring");
        for (auto tid : server.placement().ex_threads()) {
            auto& owner = owners.emplace_back(std::make_unique<ExLoop>());
            owner->srv_ = &server;
            owner->self_ = &server.thread(tid);
            if (log) owner->aof_manager_ = &server.aof();
            // Live CONFIG needs the production per-owner control callbacks.
            if (enable)
                check_save(owner->self_->init_task_inbox_local_fused() &&
                               owner->init(&server, owner->self_), "owner controls");
            else
                check_save(owner->ring_.init(64), "owner ring");
            owner->self_->set_ring(&owner->ring_);
        }
        if (log || enable) driver = server.placement().ifid_threads().size() - 1;
        writer().set_ring(&ring);
        snapshot_bind_io(&writer(), &ring);
        writer().bind_fused_executor_hooks(
            this, [](void* p) { return static_cast<CoreConcurrencyTest*>(p)->progress(); },
            [](void* p, SnapshotManager* m) {
                auto& f = *static_cast<CoreConcurrencyTest*>(p);
                f.owners[f.driver]->begin_snapshot(m);
            });
        std::string error;
        check_save(!log || (server.aof().writer_is(writer().id()) &&
                            server.aof().bind_writer(writer(), ring, error)), "log writer");
    }
    ~CoreConcurrencyTest() {
        writer().bind_fused_executor_hooks(nullptr, nullptr, nullptr);
        for (auto& owner : owners) owner->self_->set_ring(nullptr);
        snapshot_bind_io(nullptr, nullptr);
        command_bind_server(nullptr);
        std::filesystem::remove_all(directory);
    }
    uint32_t progress() {
        check_save(++passes < 1000000, "bounded progress");
        if (before_pass) before_pass();
        uint32_t work = 0;
        for (auto& owner : owners) {
            owner->ring_.for_each_cqe([&](io_uring_cqe* event) { owner->on_cqe(event); });
            work += owner->snapshot_control_pass();
            owner->ring_.submit_and_reap();
        }
        return work;
    }
    void finish() {
        auto& m = server.snapshot();
        while (m.in_progress()) {
            progress();
            // Behind its cut the log turns to the next increment, and the image waits for that.
            if (server.aof().turning()) server.aof().writer_pass(writer(), ring, true);
            m.writer_pass(writer(), ring, true);
            ring.submit_and_reap();
            m.pump_io_completions(writer(), ring);
        }
    }
    Result start(bool blocking = true, bool shutdown = false) {
        std::string error;
        return server.snapshot().start(server, writer(), ring, blocking, error,
                                       nullptr, nullptr, nullptr, shutdown);
    }
    bool reloadable() {
        std::string error;
        return snapshot_read_plan(path().c_str(), server.nshards(), error) != nullptr;
    }
    void stage(LbStage stage) { server.lb_stage_.store(stage); }
    // One frame through the real parser of the driving IO, offered again after `retry`.
    // Returns the reply. `unread` says whether the first offer left the frame in the buffer.
    std::string offer(const std::vector<std::string>& args, bool& unread,
                      const std::function<void()>& retry) {
        auto io = std::make_unique<IoLoop>();
        io->srv_ = &server;
        io->self_ = &writer();
        io->epoll_ = true;
        io->fused_executor_ = owners[driver].get();
        check_save(io->ring_.init(64), "IO ring");
        writer().set_ring(&io->ring_);
        Client client(-1);
        client.set_id(98);
        client.set_ifid_thread(writer().id());
        client.set_wb_slot(writer().assign_wb_slot(&client));
        writer().add_client(&client);
        std::string frame = "*" + std::to_string(args.size()) + "\r\n";
        for (const auto& arg : args)
            frame += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
        std::memcpy(client.rbuf(), frame.data(), frame.size());
        client.commit_read(frame.size());
        auto parse = [&] {
            (void)io->template parse_and_dispatch<false, kGenthreadIfidBatchOps>(&client);
        };
        parse();
        unread = client.has_input() && client.rob().quiesced();
        if (unread) {
            retry();
            parse();
        }
        std::string reply;
        client.rob().drain([&](Op& op) {
            op_materialise_code(op);
            if (op.direct_len) reply.append(op.direct, op.direct_len);
            reply.append(op.reply.data(), op.reply.size());
        });
        writer().remove_client(&client);
        writer().release_wb_slot(client.wb_slot());
        client.set_in_active(false);
        io->active_.erase(&client);
        client.set_serve_pending(false);
        io->pending_serve_.clear();
        writer().set_ring(&ring);
        snapshot_bind_io(&writer(), &ring);
        return reply;
    }
    auto* stop_mutex() { return server.shutdown_mu_.native_handle(); }
    uint64_t deadline() { return server.signal_shutdown_deadline_ns_.load(); }
    void expire_save() { server.snapshot().last_save_time_.store(0); }
    uint64_t progress_mark() { return server.snapshot().shutdown_progress(server); }
    bool late_completion();
    bool enable_boundary(bool combined);
    bool supervisor(std::string_view how);
};
}  // namespace tomo
