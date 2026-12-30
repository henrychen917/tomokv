// The same semantic assertions run against the pre-S2 learner on 505ff8305b.
// No server or wall-clock observations. A mismatched witness fails the run.
#include "src/core/reorder_learn.h"
#if __has_include("src/core/cost_table.h")
#include "src/core/cost_table.h"
#endif
#include "src/core/round.h"
#include <cstdio>
#include <vector>
#include <deque>
#include <random>

// CommandSpec compares handler addresses during construction. Sanitized
// builds may retain these references even for null synthetic handlers.
namespace tomo {
void cmd_xshard_only(Shard&,Op&) { std::abort(); }
void cmd_xshard_only_notify(Shard&,Op&) { std::abort(); }
}
using namespace tomo;
namespace {
constexpr unsigned B = rounds::width;
int failures = 0;
void check(bool ok, const char* why) {
    std::printf("%s %s\n", ok ? "ok" : "FAIL", why);
    failures += !ok;
}
CommandSpec command(const char* name, uint16_t id, uint32_t flags) {
    CommandSpec spec{name,1,-1,flags,nullptr,1,-1,1};
    spec.id = id;
    return spec;
}

void shapes() {
    const auto set = command("SET", 1, CmdFlags::Write);
    const auto push = command("LPUSH", 2, CmdFlags::Write);
    const auto get = command("GET", 3, CmdFlags::Readonly);
    const auto shape = [](const CommandSpec& spec, std::initializer_list<uint32_t> sizes) {
        Op op;
        op.spec = &spec;
        if (!op.push_arg(Slice(spec.name))) std::abort();
        // Shape extraction must never touch argument payloads.
        for (auto n : sizes) if (!op.push_arg({nullptr, n})) std::abort();
#if __has_include("src/core/cost_table.h")
        return cost::shape(op);
#else
        return spec.id * r7::kLearnShapes + r7::learn_shape(r7::learn_descriptor(spec), op);
#endif
    };
    check(shape(set,{1,1}) != shape(set,{1,1u<<28}), "small and huge SET have distinct cells");
    check(shape(push,{1,1}) != shape(push,{1,1,1,1,1,1,1,1,1}) &&
          shape(push,{1,8}) == shape(push,{1,3,5}), "variadic argument bytes include spilled argv");
    check(shape(get,{0}) != shape(get,{1}) && shape(get,{7}) != shape(get,{8}) &&
          shape(get,{8}) == shape(get,{15}), "empty and exact bit-length boundaries");
    check(shape(set,{UINT32_MAX,1}) != shape(set,{1,UINT32_MAX-1}), "wide argument sum");
}

void baseline() {
    unsigned offset = 0, bad = 0;
#if __has_include("src/core/cost_table.h")
    cost::Sampler sampler(17);
    auto select = [&] { return sampler.select(); };
    cost::History h;
    auto observe = [&](uint64_t ns) {
        h.observe(ns, B*100);
        return h.state == cost::State::Protected;
    };
    for (unsigned i = 0; i < B-1; ++i) observe(20);
    check(!observe(100000) && !h.open(), "one IRQ is no reason to look");
    check(!observe(100000) && h.open(), "a second one across a block boundary is, but settles nothing");
    unsigned settled = 0;
    bool stays = true;
    for (unsigned i = 1; i <= 16*B; ++i) {
        const bool now = observe(i%(B-1) ? 50 : 100000);
        if (now && !settled) settled = i;
        stays &= now || !settled;
    }
    check(settled && settled < 8*B, "hidden work every 31 observations settles it early");
#else
    auto model = std::make_unique<r7::ReorderLearn>(1);
    auto& w = model->workers[0];
    auto select = [&] { return w.select(); };
    const auto get = command("GET", 1, CmdFlags::Readonly);
    Op point;
    point.spec = &get;
    model->register_command(get);
    unsigned beat = 0;
    auto observe = [&](uint64_t ns) {
        w.observe(r7::kLearnShapes, ns);
        w.publish(++beat);
        model->fold(beat);
        return model->parser_rank(point) == 2;
    };
#endif
    for (unsigned i = 0; i < B*B; ++i) {
        offset += select();
        if (i%B == B-1) { bad += offset != 1; offset = 0; }
    }
    check(!bad, "one selection in each block of 32 first starts");
#if !__has_include("src/core/cost_table.h")
    for (unsigned i = 0; i < B-1; ++i) observe(20);
    check(!observe(100000), "one IRQ cannot promote");
    check(observe(100000), "second dear protects across a block boundary");
    bool stays = true;
    for (unsigned i = 1; i <= 8*B; ++i) stays &= observe(i%(B-1) ? 50 : 100000);
#endif
    check(stays, "sustained hidden work every 31 observations stays protected");
}
#if __has_include("src/core/cost_table.h")
#include "v13_s2_replay.inc"
#endif
} // namespace
int main() {
    shapes();
    baseline();
#if __has_include("src/core/cost_table.h")
    history();
    coverage();
    tickets();
    paired_replay();
    parsed_widths();
    mailbox();
#endif
    return failures != 0;
}
