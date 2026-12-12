// Direct production cache and registry checks; no server, sockets or worker loops.
#ifndef SCRIPT_COST_COMMANDS_HEADER
#define SCRIPT_COST_COMMANDS_HEADER "src/cmd/commands.cc"
#endif
#ifndef SCRIPT_COST_CACHE_HEADER
#define SCRIPT_COST_CACHE_HEADER "src/cmd/script_source_cache.h"
#endif
#include SCRIPT_COST_COMMANDS_HEADER
#include SCRIPT_COST_CACHE_HEADER
#include "src/cmd/scripting.h"
#include "src/core/shard.h"
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <string_view>

using namespace tomo;
using namespace tomo::scriptcost;
static ScriptCache cache;
static_assert(std::is_same_v<ScriptCache::Sources::key_type, std::string_view>);
static void need(bool value, const char* why) {
    if (!value) { std::fprintf(stderr, "FAIL: %s\n", why); std::exit(1); }
}
static bool old_allowed_name(const char* command) {
#include "scriptcost_allow_oracle.inc"
    for (const char* name : old_allowed)
        if (!std::strcmp(command, name)) return true;
    return false;
}
static void allow_test() {
    need(command_registry_init(true), "registry init");
    for (uint32_t i = 0; i < command_registry_size(); ++i) {
        const auto* spec = command_registry_at(i);
        need(spec->script_allowed() == old_allowed_name(spec->name), spec->name);
        const auto* notify = command_notify_variant(spec);
        need(notify && notify->script_allowed() == spec->script_allowed() &&
             notify->script_extended() == spec->script_extended(), "notify allow metadata");
        const auto* tls = command_tls_variant(spec);
        need(tls && tls->script_allowed() == spec->script_allowed() &&
             tls->script_extended() == spec->script_extended(), "TLS allow metadata");
        need(command_notify_variant(tls)->script_allowed() == spec->script_allowed(),
             "TLS notify allow metadata");
    }
#include "scriptcost_allow_oracle.inc"
    for (const char* name : old_allowed) {
        const auto* spec = command_lookup(Slice(name));
        need(spec && spec->script_allowed() && old_allowed_name(name), name);
    }
}
static void cache_test() {
    const Slice body("return 7");
    std::string sha;
    need(cache.store(body, 0, 0, sha), "store");
    std::barrier step(2);
    std::thread a([&] {
        {
            auto first = cache.find(Slice(sha));
            need(bool(first), "cold SHA lookup");
            auto by_body = cache.source(body);
            need(by_body && by_body.owner().get() == first.owner().get(), "EVAL source identity");
            auto refcount = first.owner().use_count();
            auto misses = script_cost_total(2);
            auto hits = script_cost_total(1);
            auto hit = cache.find(Slice(sha));
            need(hit && hit.owner().get() == first.owner().get(), "warm identity");
            need(first.owner().use_count() == refcount, "no shared refcount update on hit");
            need(script_cost_total(2) == misses && script_cost_total(1) == hits + 1, "hit counter");
            step.arrive_and_wait();
            step.arrive_and_wait();
            auto gone = cache.find(Slice(sha));
            need(!gone, "post-FLUSH SHA must miss (NOSCRIPT)");
            need(script_cost_total(2) == misses + 1, "post-FLUSH miss counter");
            need(!cache.source(body), "post-FLUSH EVAL source must miss");
            need(first->source == "return 7" && by_body->source == "return 7",
                 "active sources survive flush and nested lookup");
        }
        need(!cache.source(body), "source index invalidated");
        step.arrive_and_wait();
        step.arrive_and_wait();
        auto reloaded = cache.find(Slice(sha));
        need(bool(reloaded), "LOAD after negative lookup");
        std::string upper = sha;
        for (char& c : upper) if (c >= 'a' && c <= 'f') c -= 'a' - 'A';
        auto alias = cache.find(Slice(upper));
        need(alias && alias.owner().get() == reloaded.owner().get(), "mixed case identity");
        for (unsigned i = 0; i < 3; ++i) script_cost_note(0);
    });
    std::thread b([&] {
        step.arrive_and_wait();
        cache.flush();
        step.arrive_and_wait();
        step.arrive_and_wait();
        std::string loaded;
        need(cache.store(body, 0, 0, loaded) && loaded == sha, "reload original digest");
        for (unsigned i = 0; i < 5; ++i) script_cost_note(0);
        step.arrive_and_wait();
    });
    a.join(); b.join();
    need(script_cost_total(0) == 8, "per-thread accounting survives thread exit");
    auto original = cache.find(Slice(sha));
    auto misses = script_cost_total(2);
    std::string digest;
    need(cache.store(body, 0, 0, digest), "duplicate LOAD");
    auto duplicate = cache.find(Slice(sha));
    need(script_cost_total(2) == misses, "duplicate LOAD preserves cache generation");
    need(cache.store(Slice("return 8"), 0, 0, digest), "new EVAL/LOAD body");
    auto after_insert = cache.find(Slice(sha));
    need(after_insert && after_insert.owner().get() == original.owner().get(),
         "new body preserves immutable identity of existing SHA");
    need(script_cost_total(2) == misses, "new body preserves cache generation");

}
static void store_churn_test() {
    std::string sha;
    const std::string body(4096, ' ');
    need(cache.store(Slice(body), 0, 0, sha), "store churn seed");
    std::barrier step(2);
    std::thread a([&] {
        auto warm = cache.find(Slice(sha));
        auto source = cache.source(Slice(body));
        need(warm && source, "warm churn seed SHA and body");
        auto hits = script_cost_total(1);
        auto misses = script_cost_total(2);
        step.arrive_and_wait();
        step.arrive_and_wait();
        auto hit = cache.find(Slice(sha));
        auto body_hit = cache.source(Slice(body));
        need(hit && body_hit && hit.owner().get() == warm.owner().get() &&
             body_hit.owner().get() == source.owner().get(), "churn preserves source identity");
        need(script_cost_total(1) == hits + 2 && script_cost_total(2) == misses,
             "1,000 cross-thread stores preserve SHA and body hits without misses");
    });
    std::thread b([&] {
        step.arrive_and_wait();
        for (unsigned i = 0; i < 1000; ++i) {
            const auto added = "return " + std::to_string(1000 + i);
            std::string digest;
            need(cache.store(Slice(added), 0, 0, digest), "store distinct churn body");
        }
        step.arrive_and_wait();
    });
    a.join(); b.join();
}
static void production_flush_test() {
    need(command_registry_init(true), "registry init for direct handlers");
    Shard shard;
    auto command = [&](std::initializer_list<const char*> values) {
        Op op;
        for (auto* value : values) need(op.push_arg(Slice(value)), "push argument");
        op.spec = command_lookup(op.cmd_name());
        need(op.spec != nullptr, "direct handler registered");
        op.spec->handler(shard, op);
        return std::string(op.reply.data(), op.reply.size());
    };
    const char* source = "#!lua flags=no-writes\nreturn 7";
    auto sha = sha1_hex(Slice(source));
    need(command({"SCRIPT", "LOAD", source}).find(sha) != std::string::npos, "production LOAD");
    std::barrier step(2);
    std::thread a([&] {
        Op metadata;
        for (const char* arg : {"EVALSHA", sha.c_str(), "0"})
            need(metadata.push_arg(Slice(arg)), "metadata args");
        metadata.spec = command_lookup(metadata.cmd_name());
        need(!script_metadata_write(metadata), "production cached readonly flags");
        need(!script_metadata_write(metadata), "production warm SHA flags");
        step.arrive_and_wait();
        step.arrive_and_wait();
        need(script_metadata_write(metadata), "production flushed SHA misses metadata");
        need(command({"EVALSHA", sha.c_str(), "0"}) ==
                 "-NOSCRIPT No matching script. Please use EVAL.\r\n", "production NOSCRIPT");
    });
    std::thread b([&] {
        step.arrive_and_wait();
        need(command({"SCRIPT", "FLUSH"}) == "+OK\r\n", "production FLUSH");
        step.arrive_and_wait();
    });
    a.join(); b.join();
}
int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "inventory") {
        need(command_registry_init(true), "registry init");
        for (uint32_t i = 0; i < command_registry_size(); ++i) {
            const auto* spec = command_registry_at(i);
            std::printf("%s: %s\n", spec->name,
                        spec->script_allowed() ? "ALLOW" : script_exclusion_at_boot(*spec));
        }
        return 0;
    }
    if (argc == 1 || std::string_view(argv[1]) == "allow") allow_test();
    if (argc == 1 || std::string_view(argv[1]) == "cache") {
        cache_test();
        production_flush_test();
    }
    if (argc == 1 || std::string_view(argv[1]) == "churn") store_churn_test();
    std::puts("scriptcost PASS");
}
