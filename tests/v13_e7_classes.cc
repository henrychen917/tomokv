// Compare all capacity transitions to the thread's live allocation delta.
// In particular, a matching insert and erase error must not cancel.
#define main storage_regression_main
#include "tests/store_regression.cc"
#undef main
#include "src/cmd/t_list.cc"
#include <cstdio>
#include <cstdlib>

// No command or waiter dispatch in this storage test.
void tomo::blocking_publish_list_op(Shard&, Op&) { std::abort(); }

using namespace tomo;
namespace {
void check(bool ok) {
    if (!ok) std::abort();
}

uint64_t live() {
    auto counter = [](const char* name) {
        uint64_t v;
        size_t n = sizeof v;
        check(mallctl(name, &v, &n, nullptr, 0) == 0 && n == sizeof v);
        return v;
    };
    return counter("thread.allocated") - counter("thread.deallocated");
}

struct Checkpoints {
    unsigned total = 0, failed = 0;
    uint64_t baseline = live();
    void verify(uint64_t charge) {
        ++total;
        failed += charge != live() - baseline;
    }
    bool finish(const char* label) {
        verify(0);
        std::printf("%s %s %u/%u exact\n", failed ? "FAIL" : "PASS", label, total - failed, total);
        return !failed;
    }
};

bool members() {
    // Cross the inline boundary and several heap classes. Keep all inputs
    // outside the measured interval, including strings used for deletes.
    std::vector<std::string> input;
    for (size_t n = 0; n <= TypeLimits{}.set.max_entries; ++n)
        input.emplace_back(n, 'x');
    Checkpoints points;
    {
        SetMemberTable table;
        for (auto& v : input) {
            Slice s(v);
            check(table.insert(s, FlatStore::hash_key(s)) == SetMemberTable::InsertResult::Inserted);
            points.verify(table.allocation_bytes());
        }
        check(table.generation() > 1);
        for (auto& v : input) {
            Slice s(v);
            uint32_t n = 0;
            check(table.erase(s, FlatStore::hash_key(s), n) && n == v.size());
            points.verify(table.allocation_bytes());
        }
    }
    return points.finish("M.M06 set");
}

bool nodes() {
    const auto limit = TypeLimits{}.list;
    std::string v(limit.max_value / 4, 'z');
    Checkpoints points;
    {
        ListVal list;
        for (unsigned i = 0; i < limit.max_value / v.size() * 2; ++i) {
            check(expanded_push(list, Slice(v), i % 2, limit));
            points.verify(list.node_allocation_bytes);
        }
        check(list.head && list.head != list.tail);
        while (list.head) {
            uint32_t n = 0;
            check(expanded_pop(list, true, n) && n == v.size());
            points.verify(list.node_allocation_bytes);
        }
    }
    return points.finish("M.M07 list");
}
}  // namespace

int main() {
    const bool sets = members();
    const bool lists = nodes();
    return !sets || !lists;
}
