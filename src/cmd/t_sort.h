// t_sort.h -- SORT's ordering core and its BY/GET dereference.
//
// WHY THIS FILE EXISTS SEPARATELY FROM THE SCATTER ENGINE. Every other multi-key command names its
// keys in argv, so the router can resolve every owner before the first byte is read. SORT's BY and
// GET patterns do not: `SORT mylist BY weight_*` names one key per ELEMENT of mylist, and the
// element values are not known until mylist has already been read on its owner. The scatter engine
// therefore resolves those names in owner waves. BY precedes ordering and LIMIT. Only selected rows
// participate in GET. No shard/store access lives in this file.
//
// Patterns are SUBSTITUTION TEMPLATES, not globs.  The first '*' is replaced by the element and
// nothing else is special; a backslash escapes nothing.  A "->field" beginning after that '*' with
// a non-empty tail selects a hash field.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>
#include "../base/slice.h"
#include "long_work.h"

namespace tomo {

// Cold CONFIG/boot publication; SORT owns a locale snapshot for its whole comparison context.
bool sort_locale_valid(const char* name);
bool sort_locale_set(const char* name);
void sort_locale_install(void* prepared);

// Token searches stop at the first NUL. Substitution and field lengths still
// come from the entire RESP argument. Use the same boundary during routing.
inline std::string_view sort_pattern_tokens(Slice pattern) {
    const auto raw = pattern.sv();
    return raw.substr(0, raw.find('\0'));
}

inline bool sort_pattern_reads_key(Slice pattern) {
    return sort_pattern_tokens(pattern).find('*') != std::string_view::npos;
}

struct SortPattern {
    Slice raw;
    Slice prefix;           // bytes before the first '*'
    Slice suffix;           // bytes after it, up to "->field" when that is present
    Slice field;            // hash field, empty when the pattern names a plain string key
    bool has_star = false;  // false => this pattern never reads a key
    bool self = false;      // the literal "#": the element itself
};

void sort_pattern_parse(Slice pattern, SortPattern& out);
bool sort_pattern_key(const SortPattern& pattern, Slice element, std::string& key);

// A SORT that has to run the general path: BY and/or GET were given.  `dontsort` is the reference's
// rule that a BY pattern with no '*' suppresses ordering entirely.
struct SortSpec {
    bool alpha = false;
    bool descending = false;
    bool store = false;
    bool by_given = false;
    bool dontsort = false;
    bool source_is_set = false;
    bool source_is_list = false;
    int64_t offset = 0;
    int64_t count = -1;
    SortPattern by;
    std::vector<SortPattern> gets;
};

enum class SortStatus : uint8_t { Ok, ConversionError, Oom };

// Weights use source order. The ordering pass returns source indices for
// the selected page only. Non-self GETs initially occupy null result slots.
// The scatter engine fills those slots at the original snapshot/time cut.
// The immediate path (no derived keys) needs neither weights nor indices.
struct SortResolved {
    std::vector<std::string> by_values;
    std::vector<uint8_t> by_present;
    std::vector<uint32_t> page;
};

SortStatus sort_run(const SortSpec& spec, SortResolved* resolved,
                    std::vector<std::string>& elements, std::vector<std::string>& values,
                    std::vector<uint8_t>& present);
// The same as work that goes on in slices. Everything it is given must outlive it. Running out of
// memory is an exception here.
LongWork sort_rows(const SortSpec& spec, SortResolved* resolved, std::vector<std::string>& elements,
                   std::vector<std::string>& values, std::vector<uint8_t>& present,
                   SortStatus& status);

// Exported by t_hash.cc / t_hash_ttl.cc for the hash-field form of a pattern.  Both are read-only:
// a lapsed field reads as absent rather than being reaped, because the reaping path is written for
// the key the command was routed on and would emit and erase under the wrong name.
bool hash_field_value_ro(const struct KvObj* object, Slice field, Slice& value);
bool hash_ttl_field_lapsed(const struct KvObj* object, Slice field, int64_t now_ms);

}  // namespace tomo
