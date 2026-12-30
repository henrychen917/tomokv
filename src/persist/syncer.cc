#include "syncer.h"
#include "../core/hw_facts.h"
#include <cerrno>
#include <exception>
#include <new>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <thread>
#include <unistd.h>

// Only the server has read the boot facts.
namespace tomokv_hw { const Facts& facts() __attribute__((weak)); }

namespace tomo::storage {

// Never destroyed: a thread can sit in a device that does not answer while the process exits.
Syncer& Syncer::instance(Lane lane) {
    static Syncer* const lanes = new Syncer[kLanes];
    return lanes[static_cast<int>(lane)];
}

bool Syncer::submit(Lane lane, Ring& ring, uint64_t tag, int fd, bool data) {
    if (ring.wake_fd() < 0) {
        errno = ENOSYS;
        return false;
    }
    const int own = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (own < 0) return false;
    const int refused = enqueue(lane, {&ring, tag, own, data});
    if (!refused) return true;
    ::close(own);
    errno = refused;
    return false;
}

bool Syncer::submit(Lane lane, Ring& ring, uint64_t tag, int (*function)(void*), void* argument) {
    const int refused = ring.wake_fd() < 0 ? ENOSYS : enqueue(lane, {&ring, tag, -1, false, function, argument});
    if (refused) errno = refused;
    return !refused;
}

bool Syncer::call(Lane lane, int (*function)(void*), void* argument) {
    return !enqueue(lane, {nullptr, 0, -1, false, function, argument});
}

int Syncer::enqueue(Lane lane, const Job& job) {
    Syncer& syncer = instance(lane);
    const std::lock_guard<std::mutex> lock(syncer.mutex_);
    int refused = syncer.stopping_ ? ESHUTDOWN : 0;
    if (!refused && !syncer.running_) {
        // Signals are for the workers. The mask is inherited.
        sigset_t all, before;
        ::sigfillset(&all);
        ::pthread_sigmask(SIG_SETMASK, &all, &before);
        try {
            static constexpr const char* names[kLanes] = {"tomo-sync", "tomo-write", "tomo-save", "tomo-create"};
            const char* const name = names[static_cast<int>(lane)];
            std::thread([&syncer, name] { syncer.run(name); }).detach();
            syncer.running_ = true;
        } catch (const std::exception&) {
            refused = EAGAIN;
        }
        ::pthread_sigmask(SIG_SETMASK, &before, nullptr);
    }
    if (!refused) try {
        syncer.jobs_.push_back(job);
    } catch (const std::bad_alloc&) {
        refused = ENOMEM;
    }
    if (!refused) syncer.work_.notify_one();
    return refused;
}

void Syncer::run(const char* name) {
    ::pthread_setname_np(::pthread_self(), name);
    // It was started by a worker, which is bound to its CPU. This thread sleeps nearly always, and it
    // must not wait for that worker to let go when it has something to do.
    if (tomokv_hw::facts && !tomokv_hw::facts().usable.empty()) {
        const auto& cpus = tomokv_hw::facts().usable;
        const int most = cpus.back() + 1;
        if (cpu_set_t* const set = CPU_ALLOC(most)) {
            const size_t bytes = CPU_ALLOC_SIZE(most);
            CPU_ZERO_S(bytes, set);
            for (int cpu : cpus) CPU_SET_S(cpu, bytes, set);
            (void)::sched_setaffinity(0, bytes, set);
            CPU_FREE(set);
        }
    }
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        work_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
        if (stopping_) return;
        const Job job = jobs_.front();
        jobs_.pop_front();
        busy_ = true;
        lock.unlock();
        int result;
        if (job.call) {
            result = job.call(job.argument);
        } else {
            result = (job.data ? ::fdatasync(job.fd) : ::fsync(job.fd)) == 0 ? 0 : -errno;
            ::close(job.fd);
        }
        lock.lock();
        busy_ = false;
        if (stopping_) return;
        if (job.ring) job.ring->post_completion(job.tag, result);
    }
}

void Syncer::stop() {
    for (Lane lane : {Lane::Log, Lane::LogWrite, Lane::Save, Lane::Create}) {
        Syncer& syncer = instance(lane);
        const std::lock_guard<std::mutex> lock(syncer.mutex_);
        syncer.stopping_ = true;
        for (const Job& job : syncer.jobs_)
            if (job.fd >= 0) ::close(job.fd);
        syncer.work_.notify_one();
    }
}

}  // namespace tomo::storage
