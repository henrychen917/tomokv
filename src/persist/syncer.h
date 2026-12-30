// Syncs, and the writes of a slow device, for the workers of the epoll engine.
//
// A ring takes a sync and reports its end. The syscall engine has only fsync(), and that takes as long as
// the device likes: 12 s in one test, during which the worker that wrote the log served none of its
// connections and none of its shards. A write takes long too when the kernel stops who writes faster than
// the device. So the process has some threads more in that engine, each from its first use on. They do one
// thing after the other as it is asked for, and hand each result to the asking worker as a completion in its
// mailbox, where a ring would put it. They own nothing: a request belongs to its worker until the completion
// is there, as with a ring.
// Four lanes. A dump can take minutes to write and to sync, and the log has promised its records in seconds.
// The log goes on writing while a sync of it is under way. And whoever has to wait until a new file exists
// must not wait for the removal of a large old one as well.
#pragma once
#include "../net/uring.h"
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>

namespace tomo::storage {

class Syncer {
    struct Job {
        Ring* ring;
        uint64_t tag;
        int fd;  // its own, so that the asking worker may close the file before the sync has run
        bool data;
        int (*call)(void*) = nullptr;  // instead of a sync
        void* argument = nullptr;
    };
    std::mutex mutex_;
    std::condition_variable work_;
    std::deque<Job> jobs_;
    bool running_ = false, busy_ = false, stopping_ = false;
    void run(const char* name);
public:
    enum class Lane : uint8_t { Log, LogWrite, Save, Create };
private:
    static constexpr int kLanes = 4;
    static Syncer& instance(Lane lane);
    static int enqueue(Lane lane, const Job& job);
public:
    // False, with errno: the caller has to make the sync itself. Only a worker with a mailbox has one
    // that can take the answer.
    static bool submit(Lane lane, Ring& ring, uint64_t tag, int fd, bool data);
    // The same for something else: what `function(argument)` returns is the completion.
    static bool submit(Lane lane, Ring& ring, uint64_t tag, int (*function)(void*), void* argument);
    // And for a caller that looks for the end itself, whatever its engine is.
    static bool call(Lane lane, int (*function)(void*), void* argument);
    // No completion reaches any ring after this. A sync that a silent device never ends is left alone.
    static void stop();
};

}  // namespace tomo::storage
