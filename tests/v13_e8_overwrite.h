#pragma once
#include "src/store/flatstore.h"
#include <string>

namespace tomo {
inline bool e8_same_class(uint32_t n) {
    FlatStore s;
    const std::string x(n, 'x'), y(n, 'y'), z(n, 'z');
    const Slice key("k"), value(x);
    const auto hash = FlatStore::hash_key(key);
    if (!string_embeds(value.n)) std::abort();
    auto* special = kvobj_new_string(key, Slice(y), -1, false, true);
    if (!special || special->encoding() != Enc::Extern ||
        s.insert(hash,special) != FlatStore::InsertResult::Inserted) std::abort();
    if (s.try_overwrite(hash,key,value) != FlatStore::OverwriteResult::NotPossible ||
        special->str_value() != Slice(y)) return false;
    auto* replacement = s.make_set_string(key,value);
    if (!replacement || s.insert(hash,replacement) != FlatStore::InsertResult::Inserted) std::abort();
    if (s.try_overwrite(hash,key,Slice(z)) != FlatStore::OverwriteResult::Updated) return false;
    const auto* now = s.find_no_touch(hash,key);
    return now == replacement && now->encoding() == Enc::Raw && now->str_value() == Slice(z);
}
} // namespace tomo
