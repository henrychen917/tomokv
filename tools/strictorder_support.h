#pragma once
#include "order_epoch_model.h"
#include <cerrno>
#include <cmath>
#include <fstream>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <sstream>
#include <string>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

namespace strictorder {
inline uint64_t ns() {
    timespec t{}; clock_gettime(CLOCK_MONOTONIC,&t);
    return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;
}
inline uint64_t thread_cpu_ns() {
    timespec t{}; clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
    return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;
}
inline uint64_t tsc() { _mm_lfence(); auto t=__rdtsc(); _mm_lfence(); return t; }
inline void relax() { _mm_pause(); }
inline uint64_t random_next(uint64_t& s) { s^=s<<13; s^=s>>7; s^=s<<17; return s; }
inline void spin_delay(uint64_t& rng,unsigned mask) {
    unsigned n=random_next(rng)&mask; for (unsigned i=0;i<n;++i) relax();
}
inline uint64_t integer(const std::string& s) {
    size_t end=0; auto v=std::stoull(s,&end);
    if (s.empty() || s[0]=='-' || end!=s.size()) throw std::runtime_error("invalid integer: "+s);
    return v;
}
inline std::vector<unsigned> cpu_list(const std::string& text) {
    std::vector<unsigned> result; std::istringstream input(text); std::string part;
    while (std::getline(input,part,',')) {
        size_t dash=part.find('-'); auto first=integer(part.substr(0,dash));
        auto last=dash==part.npos?first:integer(part.substr(dash+1));
        if (last<first || last>=CPU_SETSIZE) throw std::runtime_error("invalid CPU range");
        for (unsigned i=first;i<=last;++i) result.push_back(i);
    }
    if (result.empty()) throw std::runtime_error("--cpus must be nonempty");
    return result;
}
inline std::string sysfs(unsigned cpu,const char* leaf) {
    std::ifstream f("/sys/devices/system/cpu/cpu"+std::to_string(cpu)+"/"+leaf);
    std::string s; std::getline(f,s);
    if (!f) throw std::runtime_error("cannot read CPU topology");
    return s;
}
inline void validate_cpus(const std::vector<unsigned>& cpus) {
    cpu_set_t allowed; CPU_ZERO(&allowed);
    if (sched_getaffinity(0,sizeof(allowed),&allowed)) throw std::runtime_error("sched_getaffinity");
    std::set<std::string> physical;
    for (auto cpu:cpus) {
        if (!CPU_ISSET(cpu,&allowed)) {
            std::string mask;
            for (unsigned c=0;c<CPU_SETSIZE;++c) if (CPU_ISSET(c,&allowed)) mask+=(mask.empty()?"":",")+std::to_string(c);
            throw std::runtime_error("CPU outside taskset: "+std::to_string(cpu)+"; inherited mask="+mask);
        }
        auto key=sysfs(cpu,"topology/physical_package_id")+":"+sysfs(cpu,"topology/core_id");
        if (!physical.insert(key).second) throw std::runtime_error("duplicate physical core");
    }
}
inline unsigned box_cores() {
    std::set<std::string> cores;
    for (unsigned cpu=0;cpu<CPU_SETSIZE;++cpu) {
        std::ifstream f("/sys/devices/system/cpu/cpu"+std::to_string(cpu)+"/topology/core_id");
        std::string id; if (std::getline(f,id)) cores.insert(sysfs(cpu,"topology/physical_package_id")+":"+id);
    }
    return cores.size();
}
inline void pin(unsigned cpu) {
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu,&s);
    check(!pthread_setaffinity_np(pthread_self(),sizeof(s),&s),"thread pinning");
}
// Sequence-before-arm + SC sleeping + predicate recheck avoids lost work wakes.
struct alignas(64) Event {
    std::atomic<uint32_t> sequence{0};
    std::atomic<bool> sleeping{false};
    uint32_t arm() {
        auto before=sequence.load(sc); sleeping.store(true,sc); return before;
    }
    void cancel() { sleeping.store(false,sc); }
    void notify() {
        sequence.fetch_add(1,sc);
        if (sleeping.exchange(false,sc))
            syscall(SYS_futex,&sequence,FUTEX_WAKE_PRIVATE,1,nullptr,nullptr,0);
    }
    void wait(uint32_t before,uint64_t timeout_ns) {
        timespec duration{time_t(timeout_ns/1000000000),long(timeout_ns%1000000000)};
        if (sleeping.load(sc) && sequence.load(sc)==before)
            syscall(SYS_futex,&sequence,FUTEX_WAIT_PRIVATE,before,&duration,nullptr,0);
        cancel();
    }
};
inline void wake_event(void* arg,unsigned id) { static_cast<Event*>(arg)[id].notify(); }
struct Histogram {
    std::array<uint64_t,4096> bins{};
    uint64_t count=0,maximum=0;
    void add(uint64_t n) {
        unsigned log=n?63-__builtin_clzll(n):0,shift=log>6?log-6:0;
        unsigned index=shift*64+unsigned(n>>shift);
        check(index<bins.size(),"histogram bounds");
        ++bins[index]; ++count; maximum=std::max(maximum,n);
    }
    void merge(const Histogram& h) {
        for (unsigned i=0;i<bins.size();++i) bins[i]+=h.bins[i];
        count+=h.count; maximum=std::max(maximum,h.maximum);
    }
    uint64_t quantile(unsigned permille) const {
        uint64_t left=(count*permille+999)/1000; if (!left) return 0;
        for (unsigned i=0;i<bins.size();++i) {
            if (left<=bins[i]) {
                unsigned shift=i<128?0:(i/64-1);
                return std::min(maximum,((uint64_t(i-shift*64)+1)<<shift)-1);
            }
            left-=bins[i];
        }
        return maximum;
    }
};
struct Timer {
    uint64_t& total; uint64_t started,overhead;
    Timer(uint64_t& into,uint64_t cost):total(into),started(tsc()),overhead(cost) {}
    ~Timer() { uint64_t spent=tsc()-started; total+=spent>overhead?spent-overhead:0; }
};
inline uint64_t timer_overhead() {
    std::array<uint64_t,1001> samples{};
    for (auto& s:samples) { auto start=tsc(); s=tsc()-start; }
    std::sort(samples.begin(),samples.end()); return samples[samples.size()/2];
}
inline double tsc_per_ns() {
    auto start=ns(), first=tsc();
    while (ns()-start<20000000) relax();
    return double(tsc()-first)/double(ns()-start);
}
} // namespace strictorder
