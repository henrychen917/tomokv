// E §4.5. Use the production HSET mutator on an installed hash but omit
// ObjectSizeTracker on purpose. DEL must return exactly the original debit.
#define main storage_regression_main
#include "tests/store_regression.cc"
#undef main
#include "src/cmd/t_hash.cc"

int main() {
    unsigned failures = 0;
    for (bool armed : {false, true}) {
        FlatStore s;
        arm(s, armed);
        auto* survivor = put(s, "survivor");
        const auto debit = kvobj_size(survivor);
        auto* object = kvobj_new_hash(Slice("h"), new HashVal);
        require(object, "external hash");
        CollectionRef value(object);
        const auto limits = TypeLimits{}.hash;
        require(hash_set(value, limits, Slice("f"), Slice("x")) == HashSetKind::Inserted,
                "initial HSET");
        require(s.insert(hash("h"), object) == FlatStore::InsertResult::Inserted, "install");
        const size_t original = kvobj_size(object);
        require(s.object_bytes() == debit + original, "initial size");
        const std::string bigger(original + debit, 'a');
        require(hash_set(value, limits, Slice("f"), slice(bigger)) == HashSetKind::Updated,
                "unbracketed HSET");
        const size_t grown = kvobj_size(object);
        require(grown > original + debit, "growth exceeds survivor");
        require(s.erase(hash("h"), Slice("h")), "DEL hash");
        const auto residual = s.object_bytes();
        require(s.find(hash("survivor"), Slice("survivor")) == survivor, "survivor retained");
        require(s.erase(hash("survivor"), Slice("survivor")), "DEL survivor");
        const bool ok = residual == debit && s.object_bytes() == 0;
        std::printf("%s unbracketed RL=%d original=%zu grown=%zu survivor=%zu residual=%zu final=%zu\n",
                    ok ? "PASS" : "FAIL", armed, original, grown, debit, residual, s.object_bytes());
        failures += !ok;
    }
    return failures != 0;
}
