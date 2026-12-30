// Keep the private map types in their implementation TU. Count the
// allocator classes actually requested by make_shared, including its control
// block. The empty deque uses the same new/delete path. Bucket storage is
// allocated only after the first observation.
#include "src/cmd/t_hash.cc"
#include <cstdio>

namespace {
size_t requested;
}

void* operator new(std::size_t n) {
    requested += tomo::good_size(n);
    if (auto* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

int main() {
    using namespace tomo;
    requested = 0;
    HashFieldMap fields(1);
    const auto table = requested;
    const auto reported = fields.allocation_bytes();
    if (!fields.initialize(1) || !fields.build_insert(Slice("f"), Slice("a"))) return 2;
    {
        HashFieldMap other(fields);
        const auto prior = other.allocation_bytes();
        requested = 0;
        const auto result = other.set(Slice("f"), Slice("b"));
        if (result.kind != HashFieldMap::SetKind::Updated) return 2;
        const auto row = requested;
        const auto delta = other.allocation_bytes() - prior;
        std::printf("shared table+deque allocated=%zu charged=%zu, changed row allocated=%zu charged=%zu\n",
                    table, reported, row, delta);
        if (!table || table != reported || !row || row != delta) return 1;
        if (other.private_table() || !other.changed() ||
            other.reclaim_one() != ReclaimResult::Empty || other.changed() ||
            fields.size() != 1 || !fields.find(Slice("f")) ||
            fields.find(Slice("f"))->value != "a") return 1;
    }
    if (!fields.private_table() || fields.reclaim_one() != ReclaimResult::Progress ||
        fields.reclaim_one() != ReclaimResult::Empty) return 1;
    puts("PASS reclaim leaves a shared hash intact and drains its last owner");
}
