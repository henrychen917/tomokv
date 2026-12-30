// Compare the actual coordinator helpers with the former register-at-a-time algorithm.
#include "src/cmd/hll.cc"

#include <cstdlib>
#include <random>

namespace tomo::hll {
namespace {
void check(bool ok) {
    if (!ok) std::abort();
}

Slice view(const std::string& s) { return Slice(s.data(), s.size()); }

unsigned cases = 0;
void compare(const std::vector<std::string>& inputs) {
    std::array<uint8_t, kRegisters> maximum{}, reference{};
    SparseChanges changes;
    bool dense = false;
    for (size_t i = 0; i < inputs.size(); ++i) {
        if (inputs[i].empty()) continue;
        const Slice image = view(inputs[i]);
        check(header_valid(image));
        check(merge_registers(image, maximum, i && !dense ? &changes : nullptr));
        auto scalar = inputs[i];
        check(make_dense(scalar));
        for (unsigned j = 0; j < kRegisters; ++j)
            reference[j] = std::max(reference[j], dense_get(bytes(scalar) + kHeaderBytes, j));
        dense |= is_dense(image);
    }
    check(reference == maximum);
    std::string expected = inputs.front().empty() ? create_sparse() : inputs.front();
    if (dense) {
        check(make_dense(expected));
        for (unsigned i = 0; i < kRegisters; ++i)
            dense_put(bytes(expected) + kHeaderBytes, i, reference[i]);
    } else {
        for (unsigned i = 0; i < kRegisters; ++i) {
            if (!reference[i]) continue;
            if (is_dense(view(expected)))
                dense_set(bytes(expected) + kHeaderBytes, i, reference[i]);
            else
                check(sparse_set(expected, i, reference[i]) >= 0);
        }
    }
    invalidate_cache(expected);
    std::vector<uint8_t> actual(inputs.front().begin(), inputs.front().end());
    auto* before = actual.data();
    check(merge_result(actual, maximum, dense, changes));
    if (is_dense(view(inputs.front()))) check(before == actual.data());
    check(actual.size() == expected.size() && !std::memcmp(actual.data(), expected.data(), actual.size()));
    ++cases;
}
}  // namespace

void exercise() {
    auto sparse = create_sparse();
    for (unsigned i : {0u, 1u, 2u, 63u, 64u, 65u, kRegisters - 1})
        check(sparse_set(sparse, i, 3) == 1);
    sparse[7] = 37;
    set_cached_count(sparse, 12345);
    compare({"", "", ""});
    compare({"", sparse, ""});
    compare({sparse, sparse});
    auto raised = sparse;
    check(sparse_set(raised, 1, 32) == 1);
    check(sparse_set(raised, 65, 31) == 1);
    compare({sparse, raised, sparse});
    std::mt19937 random(13);
    auto full = sparse;
    check(make_dense(full));
    for (unsigned round = 0; round < 64; ++round) {
        for (unsigned i = kHeaderBytes; i < full.size(); ++i) full[i] = char(random());
        compare({"", full});
        compare({full, sparse, full});
        compare({sparse, full});
        auto other = create_sparse();
        configure_sparse_max_bytes(kDenseSize);
        for (unsigned i = 0; i < round * 2; ++i)
            check(sparse_set(other, random() % kRegisters, 1 + random() % 32) >= 0);
        configure_sparse_max_bytes(round % 2 ? kDenseSize : other.size() / 2);
        compare({sparse, other, raised, ""});
    }
    std::array<uint8_t, kRegisters> maximum{};
    SparseChanges changes;
    auto broken = create_sparse();
    broken.pop_back();
    check(!merge_registers(view(broken), maximum, &changes));
    broken = sparse + char(make_zero(1));
    check(!merge_registers(view(broken), maximum, &changes));
    std::printf("PASS %u exact HLL images and two invalid streams\n", cases);
}
}  // namespace tomo::hll

int main() { tomo::hll::exercise(); }
