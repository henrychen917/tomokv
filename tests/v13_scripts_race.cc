// The script cache alone, under ThreadSanitizer: entries, evictions and flushes on some threads
// while others call warm scripts and hold leases.
#include "src/cmd/script_source_cache.h"
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace tomo;
using namespace tomo::scriptcost;

namespace {
ScriptCache cache;
std::atomic<bool> stop{false};
std::atomic<uint64_t> calls{0}, misses{0};

void need(bool pass, const char* what) {
    if (pass) return;
    std::fprintf(stderr, "FAIL %s\n", what);
    std::exit(1);
}
std::string text(const char* prefix, unsigned i) { return prefix + std::to_string(i); }

// Every call finds its script or enters it again, as EVAL does, and reads it while others evict.
void caller(unsigned seed) {
    for (unsigned i = seed; !stop.load(std::memory_order_relaxed); ++i) {
        const std::string body = text("warm ", i % 40);
        auto lease = cache.source(Slice(body));
        if (!lease) {
            std::string sha;
            need(cache.store(Slice(body), i % 7, 0, sha, true), "enter");
            misses.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        cache.use(*lease.owner());
        auto nested = cache.find(Slice(lease->sha));
        need(lease->source == body && lease->sha.size() == 40, "a lease reads its own script");
        need(!nested || nested->source == body, "a digest names one body");
        if (i % 64 == 0) cache.trim_local();
        calls.fetch_add(1, std::memory_order_relaxed);
    }
}
void producer(const char* prefix) {
    std::string sha;
    for (unsigned i = 0; i < 20000; ++i)
        need(cache.store(Slice(text(prefix, i)), 0, 0, sha, i % 100 != 0), "churn");
}
}  // namespace

int main() {
    std::thread threads[] = {std::thread(caller, 0), std::thread(caller, 17), std::thread(caller, 31)};
    std::thread churn(producer, "a "), more(producer, "b ");
    churn.join();
    more.join();
    // 200 loaded scripts from each producer, and as many of the others as EVAL may keep.
    need(cache.size() == 400 + ScriptCache::kEvalScripts, "bounded");
    for (unsigned i = 0; i < 200; ++i) {
        cache.flush();
        std::this_thread::yield();
    }
    stop = true;
    for (auto& thread : threads) thread.join();
    need(cache.size() <= 40 && cache.evicted() > 30000, "flushed and evicted");
    std::printf("PASS script cache race: %llu calls, %llu entered again, %llu evicted\n",
                static_cast<unsigned long long>(calls.load()),
                static_cast<unsigned long long>(misses.load()),
                static_cast<unsigned long long>(cache.evicted()));
}
