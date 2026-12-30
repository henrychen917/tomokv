    // Neither pair starts a rewrite. The percentage of one with the size limit of the other does.
    void settings_pair() {
        aof.current_size_.store(3 << 20);
        aof.rewrite_base_size_.store(1 << 20);  // grown by 200 %
        aof.set_auto_rewrite_config(1, 1ull << 40);
        bool switched = false;
        at_clock = [&] {
            aof.set_auto_rewrite_config(1000000, 0);
            switched = true;
        };
        aof.maybe_schedule_auto_rewrite();
        require(switched, "CONFIG SET between the two reads");
        check(!aof.rewrite_scheduled(), "O.P11 both limits come from one CONFIG SET");
        aof.maybe_schedule_auto_rewrite();
        check(!aof.rewrite_scheduled(), "adjacent control, the new pair starts nothing either");
        aof.set_auto_rewrite_config(1, 0);
        aof.maybe_schedule_auto_rewrite();
        check(aof.rewrite_scheduled(), "adjacent control, a pair that allows a rewrite starts one");
    }
    // A placement change or another save was faster. BGREWRITEAOF has already answered "started".
    void busy_start() {
        char directory[] = "build/v13-manifest-XXXXXX";
        require(::mkdtemp(directory), "private directory");
        aof.directory_path_ = directory;
        aof.appendfilename_ = "a";
        aof.server_ = &server;
        require(aof.request_rewrite() && cfgfix_control_begin(server), "request during a CONFIG");
        // The next increment is on the device before a start is tried, and one serves for all tries.
        for (int i = 0; i < 100; ++i) {
            aof.maybe_start_rewrite(server.thread(0), ring);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        cfgfix_control_end(server);
        const std::string next = aof.next_ ? aof.next_->path : "";
        check(aof.rewrite_scheduled() && !aof.rewrite_in_progress() && !aof.rewrite_failures() &&
                  !aof.rewrite_completions() && !next.empty() && ::access(next.c_str(), F_OK) == 0,
              "E.A10 a busy start is no attempt and keeps the request");
        aof.drop_next();
        check(::rmdir(directory) == 0, "a rewrite that never began leaves no file");
    }
    // A producer fails while the writer ends the initial rewrite of a live enable (run under TSan).
    void enable_race() {
        char directory[] = "build/v13-manifest-XXXXXX";
        require(::mkdtemp(directory), "private directory");
        aof.server_ = &server;
        aof.configured_ = true;
        aof.directory_path_ = directory;
        aof.manifest_path_ = std::string(directory) + "/a.manifest";
        aof.rewrite_base_name_ = "a.base";
        const std::string base = std::string(directory) + "/a.base";
        const int fd = ::open(base.c_str(), O_CREAT | O_WRONLY, 0600);
        require(fd >= 0 && !::close(fd), "base file");
        aof.increments_ = {{2, "a.incr"}};
        aof.increment_starts_ = {{0, 0}};
        aof.active_incr_sequence_ = 2;
        aof.rewrite_target_sequence_ = 2;
        aof.writer_ring_.store(&ring);
        aof.set_fsync_policy(AppendFsyncPolicy::Always);
        aof.runtime_enabling_ = true;  // and writer_ready_ unset: a failure does not end the process
        aof.rewrite_in_progress_.store(true);
        aof.chunk_in_[aof.writer_tid_].rewrite_epoch = 1;
        // Relaxed on purpose, and the producer lives until the writer is done: a thread that exits
        // orders itself before others through the allocator's locks.
        std::atomic<bool> failing{}, done{};
        std::thread producer([&] {
            aof.fail("out of memory in a producer");
            failing.store(true, std::memory_order_relaxed);
            while (!done.load(std::memory_order_relaxed)) std::this_thread::yield();
        });
        while (!failing.load(std::memory_order_relaxed)) std::this_thread::yield();
        auto end = AofManager::RewriteEnd::Waiting;
        while ((end = aof.rewrite_complete(base, 1)) == AofManager::RewriteEnd::Waiting) std::this_thread::yield();
        const bool complete = end == AofManager::RewriteEnd::Done;
        done.store(true, std::memory_order_relaxed);
        producer.join();
        check(complete && aof.failed(), "O.P12 enable flag against a producer's failure");
        ::unlink(base.c_str());
        ::unlink(aof.manifest_path_.c_str());
        ::rmdir(directory);
    }
