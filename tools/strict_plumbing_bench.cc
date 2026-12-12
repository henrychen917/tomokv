// Standalone visibility plumbing experiment. No TomoKV headers or objects.
// Metrics include simulation and invariant checks; this is not a server rate.
#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numeric>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <time.h>
#include <vector>

using Clock = std::chrono::steady_clock;
static uint64_t ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
static uint64_t cpu_ns() {
    timespec ts{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts)) std::abort();
    return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}
static void require(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "invariant failed: %s\n", what); std::abort(); }
}
static void pause_cpu() { __builtin_ia32_pause(); }
static void pin(int cpu) {
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    require(!pthread_setaffinity_np(pthread_self(), sizeof(set), &set), "CPU affinity");
}
static std::vector<unsigned> numbers(const std::string& s, bool ranges = false) {
    std::vector<unsigned> out;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t end = s.find(',', pos); if (end == s.npos) end = s.size();
        auto token = s.substr(pos, end-pos); auto dash = token.find('-');
        auto number = [](const std::string& v) {
            size_t used = 0; unsigned long x = std::stoul(v, &used);
            if (used != v.size() || x > 1000000 || v.empty() || v[0] == '-')
                throw std::runtime_error("invalid integer");
            return unsigned(x);
        };
        unsigned first = number(token.substr(0, dash)), last = first;
        if (dash != token.npos) {
            if (!ranges) throw std::runtime_error("ranges allowed only in CPU lists");
            last = number(token.substr(dash+1));
        }
        if (last < first) throw std::runtime_error("descending range");
        for (unsigned x = first; x <= last; ++x) out.push_back(x);
        pos = end+1;
    }
    if (out.empty()) throw std::runtime_error("empty list");
    return out;
}
struct Options {
    std::vector<unsigned> threads{32,64,128}, cpus, reader_cpus, ticks{1,2,5,10};
    unsigned readers=2, writes=1, duration_ms=1000, delay_min=1, delay_max=20;
    unsigned outlier_every=1000, outlier_us=200, max_passes=64;
    uint64_t seed=1;
    std::string impl="all";
};
// 64 sub-buckets per power of two: bounded storage, <1.6% quantile error.
// Exact maximum, no sampling; buckets and counters are private to a thread.
struct Histogram {
    std::vector<uint64_t> bins = std::vector<uint64_t>(4096);
    uint64_t count=0, maximum=0;
    void add(uint64_t value) {
        unsigned log = value ? 63-__builtin_clzll(value) : 0;
        unsigned shift = log > 6 ? log-6 : 0;
        unsigned index = shift*64 + unsigned(value >> shift);
        require(index < bins.size(), "histogram range");
        ++bins[index]; ++count; maximum=std::max(maximum,value);
    }
    void merge(const Histogram& h) {
        for (size_t i=0;i<bins.size();++i) bins[i]+=h.bins[i];
        count+=h.count; maximum=std::max(maximum,h.maximum);
    }
    uint64_t percentile(unsigned percent) const {
        uint64_t left=(count*percent+99)/100;
        if (!left) return 0;
        for (unsigned i=0;i<bins.size();++i) {
            if (left<=bins[i]) {
                unsigned shift=i<128?0:(i/64-1);
                return uint64_t(i-shift*64)<<shift;
            }
            left-=bins[i];
        }
        return maximum;
    }
    void print() const {
        std::printf("{\"samples\":%llu,\"p50\":%.3f,\"p99\":%.3f,\"max\":%.3f}",
            (unsigned long long)count, percentile(50)/1000., percentile(99)/1000., maximum/1000.);
    }
};
struct alignas(128) Counter { std::atomic<uint64_t> value{0}; };
struct alignas(128) Lane {
    // The published floor stays conservative even while idle. A worker never
    // publishes infinity until it has stopped issuing AND completed every write.
    std::atomic<uint64_t> floor{1};
    std::atomic<uint64_t> observed{0};
    // Independent oldest-incomplete oracle, published before floor's release.
    std::atomic<uint64_t> audit_oldest{1};
};
struct Job { uint64_t tag, issued, due, completed; };
struct WorkerResult {
    uint64_t writes=0, passes=0;
    Histogram lag, completion_lag;
};
struct Exact {
    static constexpr uint64_t slots=1u<<20, mask=slots-1;
    Counter sequence, safe;
    std::unique_ptr<std::atomic<uint64_t>[]> ring{new std::atomic<uint64_t>[slots]{}};
    std::unique_ptr<std::atomic<uint64_t>[]> oracle{new std::atomic<uint64_t>[slots]{}};
    uint64_t reserve(unsigned count) {
        uint64_t first=sequence.value.fetch_add(count,std::memory_order_relaxed)+1;
        require(first+count-1-safe.value.load(std::memory_order_acquire)<=slots,
                "completion ring capacity (includes completed but uncovered writes)");
        return first;
    }
    void complete(uint64_t ticket) {
        oracle[ticket&mask].store(ticket,std::memory_order_release);
        ring[ticket&mask].store(ticket,std::memory_order_release);
    }
    void advance() {
        // One advance per serve visit after storing ALL completions. The fence
        // prevents two concurrent finishers both missing the other's store.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        uint64_t old=safe.value.load(std::memory_order_acquire);
        while (true) {
            uint64_t next=old;
            while (ring[(next+1)&mask].load(std::memory_order_acquire)==next+1) {
                // Another advancer can cover this prefix, then a full ring can
                // turn over while this thread is descheduled between loads.
                // An already-covered prefix was checked by that advancer;
                // every newly covered ticket still requires its oracle tag.
                require(oracle[(next+1)&mask].load(std::memory_order_acquire)==next+1 ||
                        safe.value.load(std::memory_order_acquire)>=next+1,
                        "watermark covers an incomplete ticket");
                ++next;
            }
            if (next==old) {
                // A stalled advancer can resume after this ring slot has been
                // reused. Rejoin the current prefix before declaring no work.
                const uint64_t latest=safe.value.load(std::memory_order_acquire);
                if (latest!=old) { old=latest; continue; }
                return;
            }
            if (safe.value.compare_exchange_weak(old,next,
                    std::memory_order_acq_rel,std::memory_order_acquire)) return;
        }
    }
};
static uint64_t random_next(uint64_t& state) {
    state ^= state<<13; state ^= state>>7; state ^= state<<17; return state;
}
static void run(const Options& o, unsigned n, const char* implementation, unsigned tick_us) {
    const bool epoch=std::string(implementation)=="epoch", chunk=std::string(implementation)=="chunk";
    const unsigned capacity=o.max_passes*o.writes;
    require(uint64_t(n)*capacity < Exact::slots/2, "bounded per-worker outstanding window");
    auto exact=epoch?nullptr:std::make_unique<Exact>();
    Counter current, watermark; current.value.store(1);
    auto lanes=std::make_unique<Lane[]>(n);
    std::vector<WorkerResult> results(n);
    std::vector<Histogram> holds(o.readers);
    std::atomic<unsigned> finished{0};
    std::barrier start(n+o.readers+unsigned(epoch)+1);
    uint64_t begin=0, deadline=0;
    auto safe=[&] { return epoch?watermark.value.load(std::memory_order_acquire)
                                :exact->safe.value.load(std::memory_order_acquire); };
    std::vector<std::thread> workers, readers;
    std::thread ticker;
    for (unsigned id=0;id<n;++id) workers.emplace_back([&,id] {
        pin(o.cpus[id]);
        std::vector<Job> active, completed;
        active.reserve(capacity); completed.reserve(capacity);
        uint64_t rng=o.seed+id*0x9e3779b97f4a7c15ULL; if (!rng) rng=1;
        auto& result=results[id];
        start.arrive_and_wait();
        while (true) {
            const uint64_t now=ns(), covered=safe();
            require(now<deadline+30000000000ULL,"drain exceeded 30 seconds");
            bool changed=false;
            uint64_t observed=lanes[id].observed.load(std::memory_order_relaxed);
            for (size_t i=0;i<active.size();) {
                Job& job=active[i];
                // Independent per-write invariant, including epochs still open.
                require(covered<job.tag,"watermark covered an incomplete write");
                if (job.due>now) { ++i; continue; }
                job.completed=now;
                observed=std::max(observed,job.tag);
                if (!epoch) exact->complete(job.tag);
                completed.push_back(job); active[i]=active.back(); active.pop_back();
                changed=true;
            }
            if (changed) {
                lanes[id].observed.store(observed,std::memory_order_release);
                if (!epoch) exact->advance();
            }
            const uint64_t visible=safe();
            for (size_t i=0;i<completed.size();) {
                const auto& job=completed[i];
                if (job.tag>visible) { ++i; continue; }
                const uint64_t seen=ns();
                result.lag.add(seen-job.issued);
                result.completion_lag.add(seen-job.completed);
                completed[i]=completed.back(); completed.pop_back();
            }
            if (now<deadline && active.size()+completed.size()+o.writes<=capacity) {
                // One pass samples an epoch once, or reserves one exact chunk.
                const uint64_t pass_tag=epoch?current.value.load(std::memory_order_acquire)
                                             :chunk?exact->reserve(o.writes):0;
                for (unsigned k=0;k<o.writes;++k) {
                    uint64_t tag=epoch?pass_tag:chunk?pass_tag+k:exact->reserve(1);
                    uint64_t draw=random_next(rng);
                    uint64_t delay=o.delay_min+draw%(o.delay_max-o.delay_min+1);
                    if (o.outlier_every && random_next(rng)%o.outlier_every==0) delay+=o.outlier_us;
                    const uint64_t issued=ns();
                    active.push_back({tag,issued,issued+delay*1000,0});
                    ++result.writes;
                }
                ++result.passes;
            }
            if (epoch) {
                uint64_t oldest=std::numeric_limits<uint64_t>::max();
                for (const Job& job:active) oldest=std::min(oldest,job.tag);
                lanes[id].audit_oldest.store(oldest,std::memory_order_release);
                // This load also bounds the next pass's epoch: read-read
                // coherence prevents a later pass from tagging an older epoch.
                uint64_t floor=std::min(oldest,current.value.load(std::memory_order_acquire));
                if (now>=deadline && active.empty()) floor=std::numeric_limits<uint64_t>::max();
                lanes[id].floor.store(floor,std::memory_order_release);
            }
            if (now>=deadline && active.empty() && completed.empty()) break;
            pause_cpu();
        }
        finished.fetch_add(1,std::memory_order_release);
    });
    for (unsigned id=0;id<o.readers;++id) readers.emplace_back([&,id] {
        pin(o.reader_cpus[id%o.reader_cpus.size()]);
        unsigned victim=id%n;
        start.arrive_and_wait();
        while (finished.load(std::memory_order_acquire)<n) {
            uint64_t ticket=lanes[victim].observed.load(std::memory_order_acquire);
            victim=(victim+1)%n;
            if (!ticket) { pause_cpu(); continue; }
            uint64_t observed=ns();
            while (safe()<ticket) {
                require(ns()<deadline+30000000000ULL,"reader hold exceeded 30 seconds");
                pause_cpu();
            }
            holds[id].add(ns()-observed);
        }
    });
    if (epoch) ticker=std::thread([&] {
        pin(o.reader_cpus[o.readers%o.reader_cpus.size()]);
        start.arrive_and_wait();
        uint64_t next=begin;
        while (finished.load(std::memory_order_acquire)<n) {
            uint64_t now=ns();
            if (now<next) { pause_cpu(); continue; }
            // Actual ticks, not assumed wall-clock progress under preemption.
            next=now+uint64_t(tick_us)*1000;
            uint64_t e=current.value.fetch_add(1,std::memory_order_acq_rel)+1;
            uint64_t minimum=e;
            for (unsigned i=0;i<n;++i) minimum=std::min(minimum,lanes[i].floor.load(std::memory_order_acquire));
            uint64_t next_safe=minimum-1;
            require(next_safe>=watermark.value.load(std::memory_order_relaxed),"monotone epoch watermark");
            for (unsigned i=0;i<n;++i)
                require(next_safe<lanes[i].audit_oldest.load(std::memory_order_acquire),
                        "watermark covers an incomplete epoch");
            watermark.value.store(next_safe,std::memory_order_release);
        }
    });
    const uint64_t cpu_start=cpu_ns();
    begin=ns(); deadline=begin+uint64_t(o.duration_ms)*1000000;
    start.arrive_and_wait();
    for (auto& thread:workers) thread.join();
    for (auto& thread:readers) thread.join();
    if (epoch) ticker.join();
    const uint64_t elapsed=ns()-begin, cpu=cpu_ns()-cpu_start;
    uint64_t writes=0, passes=0; Histogram lag, completion_lag, hold;
    for (auto& result:results) {
        writes+=result.writes; passes+=result.passes;
        lag.merge(result.lag); completion_lag.merge(result.completion_lag);
    }
    for (auto& h:holds) hold.merge(h);
    require(writes>0 && lag.count==writes && hold.count>0,"non-vacuous writes, visibility, readers");
    if (!epoch) require(exact->safe.value.load()==exact->sequence.value.load(),"all tickets drained");
    std::printf("{\"implementation\":\"%s\",\"threads\":%u,\"readers\":%u,\"writes_per_pass\":%u,"
                "\"tick_us\":%u,\"writes\":%llu,\"passes\":%llu,\"seconds_including_drain\":%.6f,"
                "\"writes_per_second\":%.3f,\"writes_per_second_per_thread\":[",
        implementation,n,o.readers,o.writes,tick_us,(unsigned long long)writes,
        (unsigned long long)passes,elapsed/1e9,writes/(elapsed/1e9));
    for (unsigned i=0;i<n;++i) std::printf("%s%.3f",i?",":"",results[i].writes/(elapsed/1e9));
    std::printf("],\"cpu_ns_per_write\":%.3f,\"cpu_seconds\":%.6f,\"watermark_lag_us\":",cpu/double(writes),cpu/1e9);
    lag.print(); std::printf(",\"completion_to_visibility_us\":"); completion_lag.print();
    std::printf(",\"reader_hold_us\":"); hold.print();
    std::printf(",\"final_watermark\":%llu,\"assertions\":\"PASS\"}",(unsigned long long)safe());
    std::fflush(stdout);
}
int main(int argc,char** argv) {
    try {
        Options o;
        for (int i=1;i<argc;++i) {
            std::string key=argv[i];
            if (key=="--help") {
                std::puts("strict-plumbing-bench --cpus LIST [--reader-cpus LIST] [--threads 32,64,128]\n"
                    "  --implementation all|exact|chunk|epoch --writes-per-pass 1..32 --duration-ms N\n"
                    "  --tick-us 1,2,5,10 --readers N --max-passes N --delay-min-us N --delay-max-us N\n"
                    "  --outlier-every N (0 disables) --outlier-us N --seed N\n"
                    "JSON stdout. Rates include drain. Lag = issue until worker observes covering watermark.\n"
                    "CPU/write includes workers, readers, ticker, simulation and invariant checks.\n"
                    "Every worker has its own listed CPU; readers/ticker cycle over reader-cpus.");
                return 0;
            }
            if (++i==argc) throw std::runtime_error("missing value for "+key);
            const std::string value=argv[i];
            if (key=="--cpus") o.cpus=numbers(value,true);
            else if (key=="--reader-cpus") o.reader_cpus=numbers(value,true);
            else if (key=="--threads") o.threads=numbers(value);
            else if (key=="--tick-us") o.ticks=numbers(value);
            else if (key=="--implementation") o.impl=value;
            else {
                auto parsed=numbers(value); if (parsed.size()!=1) throw std::runtime_error("expected scalar");
                unsigned x=parsed[0];
                if (key=="--readers") o.readers=x;
                else if (key=="--writes-per-pass") o.writes=x;
                else if (key=="--duration-ms") o.duration_ms=x;
                else if (key=="--delay-min-us") o.delay_min=x;
                else if (key=="--delay-max-us") o.delay_max=x;
                else if (key=="--outlier-every") o.outlier_every=x;
                else if (key=="--outlier-us") o.outlier_us=x;
                else if (key=="--max-passes") o.max_passes=x;
                else if (key=="--seed") o.seed=x;
                else throw std::runtime_error("unknown option "+key);
            }
        }
        if (o.cpus.empty() || !o.readers || o.readers>256 || !o.duration_ms || !o.max_passes ||
            !o.writes || o.writes>32 || o.delay_max<o.delay_min ||
            (o.impl!="all" && o.impl!="exact" && o.impl!="chunk" && o.impl!="epoch"))
            throw std::runtime_error("invalid options; see --help");
        if (o.reader_cpus.empty()) o.reader_cpus=o.cpus;
        cpu_set_t allowed; CPU_ZERO(&allowed);
        if (sched_getaffinity(0,sizeof(allowed),&allowed)) throw std::runtime_error("sched_getaffinity");
        for (const auto& list:{o.cpus,o.reader_cpus}) for (unsigned c:list)
            if (c>=CPU_SETSIZE || !CPU_ISSET(c,&allowed)) throw std::runtime_error("CPU outside process affinity");
        auto unique=o.cpus; std::sort(unique.begin(),unique.end());
        if (std::adjacent_find(unique.begin(),unique.end())!=unique.end()) throw std::runtime_error("duplicate worker CPU");
        for (unsigned n:o.threads)
            if (!n || n>o.cpus.size() || uint64_t(n)*o.max_passes*o.writes>=Exact::slots/2)
                throw std::runtime_error("invalid worker count/window or insufficient CPUs");
        for (unsigned t:o.ticks) if (!t) throw std::runtime_error("tick must be positive");
        std::printf("{\"schema\":1,\"correctness_checks\":true,\"seed\":%llu,\"duration_ms\":%u,"
                    "\"delay_min_us\":%u,\"delay_max_us\":%u,\"outlier_every\":%u,\"outlier_us\":%u,"
                    "\"max_passes\":%u,\"worker_cpus\":[",(unsigned long long)o.seed,o.duration_ms,
                    o.delay_min,o.delay_max,o.outlier_every,o.outlier_us,o.max_passes);
        for (size_t i=0;i<o.cpus.size();++i) std::printf("%s%u",i?",":"",o.cpus[i]);
        std::printf("],\"reader_and_ticker_cpus\":[");
        for (size_t i=0;i<o.reader_cpus.size();++i) std::printf("%s%u",i?",":"",o.reader_cpus[i]);
        std::printf("],\"results\":[\n"); bool first=true;
        for (unsigned n:o.threads) for (const char* impl:{"exact","chunk","epoch"}) {
            if (o.impl!="all" && o.impl!=impl) continue;
            for (unsigned tick:(std::string(impl)=="epoch"?o.ticks:std::vector<unsigned>{0})) {
                if (!first) std::printf(",\n");
                first=false;
                run(o,n,impl,tick);
            }
        }
        std::puts("\n]}");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"strict-plumbing-bench: %s\n",e.what()); return 2;
    }
}
