// t_sort.cc -- SORT's ordering core. The scatter engine owns BY/GET key dereference; see t_sort.h.
#include "t_sort.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <locale.h>
#include <mutex>

#include "../base/numeric.h"

namespace tomo {
namespace {

struct LocaleState {
    std::mutex mutex;
    locale_t locale = nullptr;
    ~LocaleState() {
        if (locale) freelocale(locale);
    }
};
LocaleState g_collate;

struct SortLocale {
    locale_t value = nullptr;
    explicit SortLocale(bool needed) {
        if (!needed) return;
        std::lock_guard<std::mutex> lock(g_collate.mutex);
        value = g_collate.locale ? duplocale(g_collate.locale)
                                 : newlocale(LC_COLLATE_MASK, "", nullptr);
        if (!value) throw std::bad_alloc();
    }
    ~SortLocale() {
        if (value) freelocale(value);
    }
};

// Local copies of two three-line helpers that live in other translation units' anonymous
// namespaces.  Duplicating the bytes is cheaper than widening two unrelated headers, and both are
// pinned by the differ suite against the reference.
int sort_binary_compare(Slice a, Slice b) {
    const uint32_t common = std::min(a.n, b.n);
    const int cmp = common ? std::memcmp(a.p, b.p, common) : 0;
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    if (a.n == b.n) return 0;
    return a.n < b.n ? -1 : 1;
}

// Redis 8 SORT validates the entire weight with the score grammar. A missing
// BY value still sorts as zero, but a present empty value is a conversion error.
bool sort_number(const std::string& text, double& number) {
    return parse_double_strict(Slice(text), number);
}

// One weighted row.  `weight_present` is the reference's NULL: a BY pattern whose key is missing,
// holds a non-string, or lacks the named hash field.
struct SortItem {
    uint32_t index = 0;  // position in the caller's `elements`, for stable ties
    double score = 0;
    const std::string* weight = nullptr;  // null is the reference's NULL
};

}  // namespace

bool sort_locale_valid(const char* name) {
    locale_t value = newlocale(LC_COLLATE_MASK, name, nullptr);
    if (!value) return false;
    freelocale(value);
    return true;
}

bool sort_locale_set(const char* name) {
    locale_t value = newlocale(LC_COLLATE_MASK, name, nullptr);
    if (!value) return false;
    sort_locale_install(value);
    return true;
}

void sort_locale_install(void* prepared) {
    std::lock_guard<std::mutex> lock(g_collate.mutex);
    if (g_collate.locale) freelocale(g_collate.locale);
    g_collate.locale = static_cast<locale_t>(prepared);
}

void sort_pattern_parse(Slice pattern, SortPattern& out) {
    out = SortPattern{};
    out.raw = pattern;
    const auto tokens = sort_pattern_tokens(pattern);
    out.self = tokens == "#";
    const auto star = tokens.find('*');
    if (star == std::string_view::npos) return;
    out.has_star = true;
    const auto raw = pattern.sv();
    out.prefix = Slice(raw.substr(0, star));
    const auto arrow = tokens.find("->", star + 1);
    if (arrow != std::string_view::npos && arrow + 2 < tokens.size()) {
        out.suffix = Slice(raw.substr(star + 1, arrow - star - 1));
        out.field = Slice(raw.substr(arrow + 2));
    } else {
        out.suffix = Slice(raw.substr(star + 1));
    }
}

bool sort_pattern_key(const SortPattern& pattern, Slice element, std::string& key) {
    if (!pattern.has_star) return false;
    key.assign(pattern.prefix.p, pattern.prefix.n);
    key.append(element.p, element.n);
    key.append(pattern.suffix.p, pattern.suffix.n);
    return true;
}

LongWork sort_rows(const SortSpec& spec, SortResolved* resolved, std::vector<std::string>& elements,
                   std::vector<std::string>& values, std::vector<uint8_t>& present,
                   SortStatus& status) {
    values.clear();
    present.clear();
    status = SortStatus::Ok;
    // THE DETERMINISM RULE.  A set has no order of its own, so the reference refuses to let an
    // unordered dump become durable: BY <no-star> over a SET that is being STOREd is forced
    // back to an alphabetic sort.  (The reference applies the same rule to a SORT issued from
    // a script; SORT is not callable from scripts here, so that half has no site.)
    bool dontsort = spec.dontsort;
    bool alpha = spec.alpha;
    bool by_lookup = spec.by_given && spec.by.has_star;
    if (dontsort && spec.source_is_set && spec.store) {
        dontsort = false;
        alpha = true;
        by_lookup = false;
    }

    SortLocale locale(alpha && !spec.store && !dontsort);
    std::vector<SortItem> items;
    items.reserve(elements.size());
    uint64_t left = co_await slices::Gather;
    const auto item = [&](uint32_t i) {
        SortItem row;
        row.index = i;
        if (!dontsort) {
            if (!by_lookup)
                row.weight = &elements[i];
            else if (resolved && i < resolved->by_present.size() && resolved->by_present[i])
                row.weight = &resolved->by_values[i];
            // A missing weight is zero, exactly as the reference leaves its initialised
            // score untouched; only a PRESENT non-numeric weight is an error.
            if (!alpha && row.weight && !sort_number(*row.weight, row.score)) return false;
        }
        items.push_back(row);
        return true;
    };
    while (items.size() < elements.size()) {
        const uint64_t n = std::min<uint64_t>(left, elements.size() - items.size());
        for (uint64_t i = 0; i < n; ++i)
            if (!item(static_cast<uint32_t>(items.size()))) {
                status = SortStatus::ConversionError;
                co_return;
            }
        left = co_await Units{n};
    }

    if (!dontsort) {
        // Ties: the reference falls back to comparing the ELEMENTS for a numeric sort and
        // leaves alphabetic BY ties to its sort algorithm.  A stable sort makes the second case
        // reproducible (input order) instead of implementation-defined.
        const auto text = [](const std::string& s) {
            return Slice(s.data(), static_cast<uint32_t>(s.size()));
        };
        const auto less = [&](const SortItem& a, const SortItem& b) {
            int cmp = 0;
            if (!alpha) {
                cmp = a.score < b.score ? -1
                      : a.score > b.score
                          ? 1
                          : sort_binary_compare(text(elements[a.index]), text(elements[b.index]));
            } else if (!a.weight || !b.weight) {
                // NULL sorts before every present weight; two NULLs compare equal.
                cmp = a.weight ? 1 : (b.weight ? -1 : 0);
            } else if (spec.store) {
                cmp = sort_binary_compare(text(*a.weight), text(*b.weight));
            } else {
                cmp = strcoll_l(a.weight->c_str(), b.weight->c_str(), locale.value);
            }
            return spec.descending ? cmp > 0 : cmp < 0;
        };
        co_await stable_sort_in_slices(items, less, alpha ? slices::Collate : slices::Merge);
    } else if (spec.descending && !spec.source_is_set) {
        // With ordering suppressed the reference still honours DESC for the two types that
        // HAVE an order of their own (list insertion order, sorted-set score order) and
        // ignores it for a set.
        left = co_await slices::Merge;
        for (size_t i = 0; i < items.size() / 2;) {
            const size_t end = i + std::min<uint64_t>(left, items.size() / 2 - i);
            const uint64_t n = end - i;
            for (; i < end; ++i) std::swap(items[i], items[items.size() - 1 - i]);
            left = co_await Units{n};
        }
    }

    const int64_t size = static_cast<int64_t>(items.size());
    const int64_t start = std::min<int64_t>(std::max<int64_t>(spec.offset, 0), size);
    const int64_t wanted = std::min<int64_t>(std::max<int64_t>(spec.count, -1), size);
    const int64_t end = wanted < 0 ? size : std::min<int64_t>(size, start + wanted);
    const size_t rows = static_cast<size_t>(std::max<int64_t>(end - start, 0));
    const size_t per_row = spec.gets.empty() ? 1 : spec.gets.size();
    if (rows > values.max_size() / per_row) throw std::bad_alloc();
    if (resolved && !spec.gets.empty()) resolved->page.reserve(rows);
    values.reserve(rows * per_row);
    present.reserve(rows * per_row);
    left = co_await slices::Gather;
    const auto project = [&](const SortItem& row) {
        std::string& element = elements[row.index];
        if (spec.gets.empty()) {
            values.push_back(std::move(element));
            present.push_back(1);
            return;
        }
        if (resolved) resolved->page.push_back(row.index);
        for (const SortPattern& pattern : spec.gets) {
            if (pattern.self)
                values.push_back(element);
            else
                values.emplace_back();
            present.push_back(pattern.self);
        }
    };
    for (int64_t i = start; i < end;) {
        const int64_t stop =
            i + static_cast<int64_t>(std::min<uint64_t>(left, static_cast<uint64_t>(end - i)));
        const uint64_t n = static_cast<uint64_t>(stop - i) * per_row;
        for (; i < stop; ++i) project(items[i]);
        left = co_await Units{n};
    }
    if (items.capacity() * sizeof(SortItem) >= freed_to_system()) co_await give_back(items);
}

SortStatus sort_run(const SortSpec& spec, SortResolved* resolved,
                    std::vector<std::string>& elements, std::vector<std::string>& values,
                    std::vector<uint8_t>& present) try {
    SortStatus status = SortStatus::Ok;
    run_to_end(slices::Gather, sort_rows(spec, resolved, elements, values, present, status));
    return status;
} catch (const std::bad_alloc&) {
    values.clear();
    present.clear();
    return SortStatus::Oom;
}

}  // namespace tomo
