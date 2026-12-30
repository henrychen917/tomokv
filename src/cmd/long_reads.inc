// Multi-key reads and SORT (docs/design/long-reads.md). Included inside namespace tomo by xshard_commands.inc.
//
// Two steps of such a read are long. An owner reads its keys: it pins every large object and copies the
// rows into the private image in slices (pinned_read.h). Then one owner computes the answer from the
// images, which nobody else sees, and writes the reply; no store is touched, so a scatter lets go of its
// read cut before that. There is one algebra for all forms: a read that is long runs it in slices, and a
// small one, a STORE, or the child of a transaction runs it to the end.
namespace {

bool long_read_kind(const ScatterState& state) {
    return is_plain_setop(state.kind) || state.kind == Kind::Sintercard || is_plain_zsetop(state.kind) ||
           state.kind == Kind::Zintercard || state.kind == Kind::Lcs ||
           (state.kind == Kind::Sort && !state.sort_options.store);
}
// A child of EXEC or of a script is a part of an atomic unit, and a strict optimistic reader collects
// its reads in one step.
bool may_go_on_in_slices(const ScatterState& state) {
#if TOMO_STRICT_BUILD
    if (order::read_collect) return false;
#endif
    return !state.multi_child && long_read_kind(state);
}

// ---------------------------------------------------------------- reading the inputs

// True: the rows of this object are read in slices, from the version that is pinned here. `image` gets
// everything but its payload. An object of a type that the command refuses is never pinned.
bool pin_for_gather(Kind kind, KvObj* object, ObjectImage& image, std::vector<GatherPart>& parts) {
    if (!object || object->is_type(Type::String) || object->is_type(Type::Stream)) return false;
    const CollectionRef ref(object);
    if (ref.encoding() == CollectionEncoding::Compact ||
        ref.entries() <= slices::targets[slices::sized(slices::Gather, ref.payload_bytes(), ref.entries())].units)
        return false;
    const Type type = static_cast<Type>(object->type);
    const bool wanted = kind == Kind::Sort ? type != Type::Hash
                                           : type == Type::Set || (type == Type::Zset && is_any_zsetop(kind));
    if (!wanted) return false;
    auto rows = pin_all(object);
    if (!rows) return false;
    // The same limit as serialize_object: an image is addressed with 32 bits.
    if (rows->bytes + rows->count * (type == Type::Zset ? 12 : 4) > UINT32_MAX) return false;
    image = ObjectImage{};
    image.present = image.expanded = true;
    image.type = type;
    image.entries = static_cast<uint32_t>(rows->count);
    image.expire_at_ms = object->expire_at_ms();
    image.reserve_ttl_slot = object->has_ttl_slot();
    parts.push_back({std::move(rows), &image});
    return true;
}

// The payload is the one that serialize_object writes: the decoders do not know the difference.
void copy_rows(PinnedRead& rows, uint32_t n, ObjectImage& image) {
    const bool scored = image.type == Type::Zset;
    auto& out = image.payload;
    rows.next(n, [&](const PinnedRow& row) {
        size_t at = out.size();
        out.resize(at + (scored ? 12 : 4) + row.name.n);
        if (scored) {
            uint64_t bits;
            std::memcpy(&bits, &row.score, sizeof(bits));
            snapshot_put_u64(out.data() + at, bits);
            at += 8;
        }
        snapshot_put_u32(out.data() + at, row.name.n);
        if (row.name.n) std::memcpy(out.data() + at + 4, row.name.p, row.name.n);
    });
}

uint64_t gather_rows(const std::vector<GatherPart>& parts) {
    uint64_t rows = 0;
    for (const auto& part : parts) rows += part.rows->count;
    return rows;
}
// The work of an operation in rows of its inputs: one that sorts goes over them once per level.
uint64_t work_rows(Kind kind, uint64_t rows) {
    return kind == Kind::Sort || is_plain_zsetop(kind) ? rows * std::bit_width(rows) : rows;
}
slices::Kind gather_kind(const std::vector<GatherPart>& parts) {
    uint64_t rows = 0, bytes = 0;
    for (const auto& part : parts) {
        rows += part.rows->count;
        bytes += part.rows->bytes;
    }
    return slices::sized(slices::Gather, bytes, rows);
}

LongWork long_gather(std::vector<GatherPart> parts) {
    uint64_t left = co_await gather_kind(parts);
    for (auto& part : parts) {
        auto& rows = *part.rows;
        // Address space, not memory: the pages come one by one as the slices fill them.
        part.image->payload.reserve(rows.bytes + rows.count * (part.image->type == Type::Zset ? 12 : 4));
        for (uint64_t at = 0; at < rows.count;) {
            const auto n = static_cast<uint32_t>(std::min(left, rows.count - at));
            copy_rows(rows, n, *part.image);
            at += n;
            left = co_await Units{n};
        }
        part.rows.reset();
    }
}

// The part of one owner of a scatter. Other owners work on the same command at the same time: a
// failure is noted in the group, as in the one-step path, and never written into the reply.
LongWork long_gather_part(std::vector<GatherPart> parts, ShardGroup& group) {
    try {
        co_await long_gather(std::move(parts));
    } catch (const std::bad_alloc&) {
        group.error = WorkError::Oom;
    }
}
void long_gather_request(ShardGroup& group, std::vector<GatherPart>&& parts) {
    const auto first = gather_kind(parts);
    const auto rows = gather_rows(parts);
    long_yield_hook.request = new LongRequest{first, long_gather_part(std::move(parts), group), rows};
}

// ---------------------------------------------------------------- rows of an image, found by their bytes

struct LongRow {
    const char* p = nullptr;
    uint32_t n = 0;
    uint32_t mark = 0;  // how many inputs have it so far (an intersection), or whether it is still in
    double score = 0;
};
static_assert(std::is_trivially_copyable_v<LongRow>);

// The bytes stay in the payload, which nobody changes any more.
struct ImageRows {
    const uint8_t* p;
    const uint8_t* end;
    bool scored;
    explicit ImageRows(const ObjectImage& image)
        : p(image.payload.data()), end(p + image.payload.size()), scored(image.type == Type::Zset) {}
    bool more() const { return p < end; }
    // Up to `limit` rows; answers how many there were.
    template <class Fn>
    uint64_t each(uint64_t limit, Fn&& fn) {
        uint64_t n = 0;
        for (; n < limit && p < end; ++n) {
            LongRow row;
            row.score = 1;  // a member of a set in a sorted-set operation
            if (scored) {
                const uint64_t bits = snapshot_get_u64(p);
                std::memcpy(&row.score, &bits, sizeof(row.score));
                p += 8;
            }
            row.n = snapshot_get_u32(p);
            row.p = reinterpret_cast<const char*>(p + 4);
            p += 4 + uint64_t{row.n};
            fn(row);
        }
        return n;
    }
};

class RowTable {
    struct Free {
        void operator()(uint32_t* p) const { std::free(p); }
    };
    std::unique_ptr<uint32_t, Free> slots_;
    uint64_t mask_ = 0;

public:
    std::vector<LongRow> rows;  // in the order they came

    // Room for `count` rows from the start: growing would copy everything in one step. So would calloc
    // zero the slots, where the allocator has the memory from somebody else.
    LongWork reserve(uint64_t count) {
        if (count >= UINT32_MAX) throw std::bad_alloc();
        const uint64_t slots = std::bit_ceil(2 * count + 2);  // at most half full: short probes
        slots_.reset(static_cast<uint32_t*>(std::malloc(slots * sizeof(uint32_t))));
        if (!slots_) throw std::bad_alloc();
        mask_ = slots - 1;
        rows.reserve(count);
        uint64_t left = co_await slices::Merge;
        for (uint64_t at = 0; at < slots;) {
            const uint64_t n = std::min(slots - at, std::min<uint64_t>(left, UINT32_MAX) * (slices::kLine / sizeof(uint32_t)));
            std::memset(slots_.get() + at, 0, n * sizeof(uint32_t));
            at += n;
            left = co_await Units{slices::lines(n * sizeof(uint32_t))};
        }
    }
    LongWork give_back_all() {
        co_await give_back(rows);
        co_await give_pages_back(slots_.get(), slots_ ? (mask_ + 1) * sizeof(uint32_t) : 0);
        slots_.reset();
        co_await SliceEnd{};
    }
    LongRow* find(const LongRow& key, bool add) {
        for (uint64_t at = FlatStore::hash_key(Slice(key.p, key.n)) & mask_;; at = (at + 1) & mask_) {
            const uint32_t i = slots_.get()[at];
            if (!i) {
                if (!add) return nullptr;
                rows.push_back(key);
                slots_.get()[at] = static_cast<uint32_t>(rows.size());
                return &rows.back();
            }
            LongRow& row = rows[i - 1];
            if (row.n == key.n && !std::memcmp(row.p, key.p, key.n)) return &row;
        }
    }
};

uint64_t image_rows(const ObjectImage& image) { return image.present ? image.entries : 0; }

// One question for every way that an operation can take: is one of the inputs of a type it refuses? The
// type is known from the lookup on, before any row is read.
bool wrong_inputs(const ScatterState& state) {
    if (state.kind == Kind::Lcs) return !image_type(state.images[0], Type::String) || !image_type(state.images[1], Type::String);
    if (state.kind == Kind::Sort) {
        const ObjectImage& source = state.images[0];
        return source.present && source.type != Type::List && source.type != Type::Set && source.type != Type::Zset;
    }
    for (uint32_t i = 0; i < state.set_count; ++i) {
        const ObjectImage& image = state.images[state.set_first + i];
        if (!image_type(image, Type::Set) && !(image.type == Type::Zset && is_any_zsetop(state.kind))) return true;
    }
    return false;
}

// What an operation found. The bytes belong to the images.
struct LongRows {
    RowTable table;
    std::vector<LongRow> rows;
    uint64_t count = 0;  // rows.size(), or what a CARD form asks for
};

// The rows and bytes of the inputs together.
struct ImageTotal {
    uint64_t rows = 0, bytes = 0;
    // What `n` rows of the usual size take.
    uint64_t share(uint64_t n) const { return rows ? uint64_t(slices::Wide(bytes) * n / rows) : 0; }
};
ImageTotal image_total(const ScatterState& state) {
    ImageTotal total;
    for (uint32_t i = 0; i < state.set_count; ++i) {
        const ObjectImage& image = state.images[state.set_first + i];
        total.rows += image_rows(image);
        total.bytes += image.payload.size();
    }
    return total;
}
slices::Kind probe_kind(const ScatterState& state) {
    const auto total = image_total(state);
    return slices::sized(slices::Probe, total.bytes, total.rows);
}

// The rows of the table that are still marked: cheap work of its own kind.
LongWork keep_marked(LongRows& found) {
    const auto& all = found.table.rows;
    uint64_t left = co_await slices::Merge;
    for (size_t at = 0; at < all.size();) {
        const size_t end = at + std::min<uint64_t>(left, all.size() - at);
        const uint64_t n = end - at;
        for (; at < end; ++at)
            if (all[at].mark) found.rows.push_back(all[at]);
        left = co_await Units{n};
    }
}

// ---------------------------------------------------------------- set and sorted-set algebra

// The table holds the rows of one input, or of all for a union; the other inputs are only probed. An
// intersection begins with its smallest input, and a CARD form with a limit stops when it is reached.
LongWork set_rows(ScatterState& state, LongRows& found) {
    const ObjectImage* const in = state.images + state.set_first;
    const uint32_t count = state.set_count;
    const bool all = state.kind == Kind::Sunion || state.kind == Kind::Sunionstore;
    const bool diff = state.kind == Kind::Sdiff || state.kind == Kind::Sdiffstore;
    uint64_t total = 0;
    uint32_t first = 0;
    for (uint32_t i = 0; i < count; ++i) {
        total += image_rows(in[i]);
        if (!all && !diff && image_rows(in[i]) < image_rows(in[first])) first = i;
    }
    const uint64_t limit = state.kind == Kind::Sintercard && state.sinter_limit ? state.sinter_limit : UINT64_MAX;
    auto& table = found.table;
    co_await table.reserve(all ? total : image_rows(in[first]));
    const auto take = [&](const LongRow& row) { table.find(row, true)->mark = 1; };
    uint64_t left = co_await probe_kind(state);
    for (uint32_t i = all ? 0 : first; i < (all ? count : first + 1); ++i)
        for (ImageRows rows(in[i]); rows.more();) {
            const uint64_t n = rows.each(left, take);
            left = co_await Units{n};
        }
    found.count = table.rows.size();
    if (all || count == 1) {
        found.rows = std::move(table.rows);
        found.count = std::min(found.count, limit);
        co_return;
    }
    if (!diff) found.rows.reserve(found.count);
    uint32_t seen = 1;  // inputs that a marked row was in
    for (uint32_t i = 0; i < count && found.count; ++i) {
        if (i == first) continue;
        const bool last = seen + 1 == count;
        uint64_t hits = 0;
        const auto probe = [&](const LongRow& row) {
            auto* hit = table.find(row, false);
            if (!hit) return;
            if (diff) {
                found.count -= hit->mark;
                hit->mark = 0;
            } else if (hit->mark == seen) {
                hit->mark = seen + 1;
                ++hits;
                if (last) found.rows.push_back(*hit);
            }
        };
        for (ImageRows rows(in[i]); rows.more() && !(last && hits >= limit);) {
            const uint64_t n = rows.each(left, probe);
            left = co_await Units{n};
        }
        if (!diff) found.count = std::min(hits, limit);
        ++seen;
    }
    if (diff && found.count) co_await keep_marked(found);
}

// Rows and scores of a sorted-set operation, sorted by score and member.
//
// ACCUMULATION ORDER. The oracle folds the sources smallest-cardinality-first (a stable
// reorder, so equal cardinalities keep argument order), not in argument order. That is
// invisible for a commutative aggregate over ordinary values, but it decides two results we
// compare byte-for-byte:
//   * which operand is the incumbent when MIN/MAX tie, which is what prints -0 vs 0;
//   * the rounding of a SUM, because float addition is not associative -- with cardinalities
//     ONE=1, NEG=3, BIG=8, `ZUNION 3 NEG BIG ONE AGGREGATE SUM` is 0 on the oracle (it folds
//     1 + -1e16 + 1e16) and 1 in argument order (-1e16 + 1e16 + 1).
// A difference is no fold: it starts from source 0 whatever its size, and the others only take away.
LongWork zset_rows(ScatterState& state, LongRows& found) {
    const ObjectImage* const in = state.images + state.set_first;
    const uint32_t count = state.set_count;
    const bool all = state.kind == Kind::Zunion || state.kind == Kind::Zunionstore;
    const bool diff = state.kind == Kind::Zdiff || state.kind == Kind::Zdiffstore;
    std::vector<uint32_t> order(count);
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        order[i] = i;
        total += image_rows(in[i]);
    }
    if (!diff)
        std::stable_sort(order.begin(), order.end(),
                         [&](uint32_t a, uint32_t b) { return image_rows(in[a]) < image_rows(in[b]); });
    const auto weighted = [&](const LongRow& row, uint32_t source) {
        const double score = row.score * state.zset_weights[source];
        return std::isnan(score) ? 0.0 : score;
    };
    // MIN/MAX are STRICT comparisons against the running accumulator, so a tie keeps the incumbent, the
    // value contributed by the EARLIER source. That is the whole rule for signed zeroes here, because
    // -0 == +0: MIN(+0 then -0) is +0 and MAX(-0 then +0) is -0 on the oracle, purely by fold order.
    const auto fold = [&](double& score, double next) {
        if (state.zset_aggregate == ZAggregate::Min) {
            if (next < score) score = next;
        } else if (state.zset_aggregate == ZAggregate::Max) {
            if (next > score) score = next;
        } else {
            score += next;
            if (std::isnan(score)) score = 0;
        }
    };
    const uint64_t limit = state.kind == Kind::Zintercard && state.zset_limit ? state.zset_limit : UINT64_MAX;
    auto& table = found.table;
    co_await table.reserve(all ? total : image_rows(in[order[0]]));
    uint64_t left = co_await probe_kind(state);
    for (uint32_t at = 0; at < count; ++at) {
        const uint32_t source = order[at];
        const bool add = all || !at, last = at && at + 1 == count;
        if (at && !all && !found.count) break;
        if (last && !all && !diff) found.rows.reserve(found.count);
        uint64_t hits = 0;
        const auto visit = [&](const LongRow& row) {
            auto* hit = table.find(row, add);
            if (!hit) return;
            if (add && !hit->mark) {
                hit->mark = 1;
                hit->score = weighted(row, source);
            } else if (diff) {
                found.count -= hit->mark;
                hit->mark = 0;
            } else if (all) {
                fold(hit->score, weighted(row, source));
            } else if (hit->mark == at) {  // in every source so far
                // A weight can make a NaN (0 times infinity). Redis makes it zero where it is a term by
                // itself, but in an intersection the one of a later source goes into the aggregate: a sum
                // becomes zero as a whole, MIN and MAX, which only compare, keep what they have.
                fold(hit->score, row.score * state.zset_weights[source]);
                hit->mark = at + 1;
                ++hits;
                if (last) found.rows.push_back(*hit);
            }
        };
        for (ImageRows rows(in[source]); rows.more() && !(last && hits >= limit);) {
            const uint64_t n = rows.each(left, visit);
            left = co_await Units{n};
        }
        if (add) found.count = table.rows.size();
        else if (!diff) found.count = hits;
    }
    found.count = std::min(found.count, limit);
    if (state.kind == Kind::Zintercard) co_return;
    if (all || count == 1) found.rows = std::move(table.rows);
    else if (diff && found.count) co_await keep_marked(found);
    co_await stable_sort_in_slices(found.rows, [](const LongRow& a, const LongRow& b) {
        if (a.score < b.score) return true;
        if (a.score > b.score) return false;
        const int cmp = std::memcmp(a.p, b.p, std::min(a.n, b.n));
        return cmp ? cmp < 0 : a.n < b.n;
    });
}

// The one-step forms, for STORE, for children of a transaction and for small reads: the rows go into the
// result heap, the count of a CARD form into final_integer.
bool compute_rows(ScatterState& state, bool zset) try {
    ResultHeap* result = ensure_result(state);
    if (!result) throw std::bad_alloc();
    if (wrong_inputs(state)) {
        state.final_reply = FinalReply::Work;
        state.final_error = WorkError::WrongType;
        return false;
    }
    LongRows found;
    run_to_end(probe_kind(state), zset ? zset_rows(state, found) : set_rows(state, found));
    state.final_integer = static_cast<long long>(found.count);
    result->members.clear();
    result->scores.clear();
    if (state.kind == Kind::Sintercard || state.kind == Kind::Zintercard) return true;
    result->members.reserve(found.rows.size());
    if (zset) result->scores.reserve(found.rows.size());
    for (const LongRow& row : found.rows) {
        result->members.emplace_back(row.p, row.n);
        if (zset) result->scores.push_back(row.score);
    }
    return true;
} catch (const std::bad_alloc&) {
    state.final_reply = FinalReply::Work;
    state.final_error = WorkError::Oom;
    return false;
}
bool compute_setop(ScatterState& state) { return compute_rows(state, false); }
bool compute_zsetop(ScatterState& state) { return compute_rows(state, true); }

// ---------------------------------------------------------------- the answers in slices

LongWork algebra_answer(ScatterState& state, Op& op) {
    const bool zset = is_any_zsetop(state.kind);
    LongRows found;
    if (zset) co_await zset_rows(state, found);
    else co_await set_rows(state, found);
    const auto& rows = found.rows;
    if (state.kind == Kind::Sintercard || state.kind == Kind::Zintercard) {
        reply_int(op.sink(), static_cast<long long>(found.count));
    } else {
        const bool scores = zset && state.zset_withscores;
        if (zset) reply_array_header(op.sink(), rows.size() * (scores && !op.resp3() ? 2 : 1));
        else reply_set_header(op.sink(), rows.size(), op.resp3());
        const auto inputs = image_total(state);
        op.sink().expect(long_reply_bytes(rows.size(), inputs.share(rows.size()), scores ? RowShape::Score : RowShape::Name));
        uint64_t left = co_await slices::Kind(slices::ReplyRow + (probe_kind(state) - slices::Probe));
        for (size_t at = 0; at < rows.size() && !op.reply.failed();) {
            const size_t end = at + std::min<uint64_t>(left, rows.size() - at);
            const uint64_t n = end - at;
            for (; at < end; ++at) {
                if (scores && op.resp3()) reply_array_header(op.sink(), 2);
                reply_bulk(op.sink(), Slice(rows[at].p, rows[at].n));
                if (scores) reply_double(op.sink(), rows[at].score, op.resp3());
            }
            left = co_await Units{n};
        }
    }
    co_await give_back(found.rows);
    co_await found.table.give_back_all();
    for (uint32_t i = 0; i < state.set_count; ++i) co_await give_back(state.images[state.set_first + i].payload);
}

LongWork sort_answer(ScatterState& state, Op& op) {
    ResultHeap& result = *state.result;
    auto& payload = state.images[0].payload;
    const ImageTotal source{image_rows(state.images[0]), payload.size()};
    if (!state.sort_general_done) {
        SortSpec spec;
        sort_image_spec(state.images[0], op, state.sort_options, spec);
        std::vector<std::string> elements;
        elements.reserve(source.rows);
        const auto take = [&](const LongRow& row) { elements.emplace_back(row.p, row.n); };
        uint64_t left = co_await slices::sized(slices::Gather, source.bytes, source.rows);
        for (ImageRows rows(state.images[0]); rows.more();) {
            const uint64_t n = rows.each(left, take);
            left = co_await Units{n};
        }
        co_await give_back(payload);
        SortStatus status = SortStatus::Ok;
        co_await sort_rows(spec, nullptr, elements, result.members, result.present, status);
        co_await give_back(elements);
        if (status == SortStatus::ConversionError) {
            reply_sort_conversion(op);
            co_return;
        }
    }
    const auto& values = result.members;
    reply_array_header(op.sink(), values.size());
    if (state.sort_options.get_args.empty())
        op.sink().expect(long_reply_bytes(values.size(), source.share(values.size()), RowShape::Name));
    uint64_t left = co_await slices::sized(slices::ReplyRow, source.bytes, source.rows);
    for (size_t at = 0; at < values.size() && !op.reply.failed();) {
        const size_t end = at + std::min<uint64_t>(left, values.size() - at);
        const uint64_t n = end - at;
        for (; at < end; ++at) sort_reply_row(op, values, result.present, at);
        left = co_await Units{n};
    }
    co_await give_back(result.members);
    co_await give_back(result.present);
}

LongWork lcs_answer(Op& op, std::string a, std::string b, LcsOptions options) {
    LcsResult result;
    const char* refused = nullptr;
    co_await lcs_compute(a, b, options, result, refused);
    if (refused) reply_err(op.sink(), refused);
    else lcs_reply(op, options, result);
}

// The answer of `state` as work in slices, if it is more than one slice of its first kind; `first` is
// that kind. Else empty: the one-step path answers, and it also says what is wrong with the inputs.
LongWork answer_in_slices(ScatterState& state, Op& op, slices::Kind& first, uint64_t& units) {
    if (wrong_inputs(state)) return {};
    uint64_t rows = 0;
    if (state.kind == Kind::Lcs) {
        if (state.lcs_options.error()) return {};
        const ObjectImage &a = state.images[0], &b = state.images[1];
        first = slices::LcsCell;
        units = uint64_t{a.payload.size()} * b.payload.size();
        if (units <= slices::targets[first].units) return {};
        std::string texts[2];
        WorkError error = WorkError::None;
        if (!decode_string_image(a, texts[0], error) || !decode_string_image(b, texts[1], error)) return {};
        return lcs_answer(op, std::move(texts[0]), std::move(texts[1]), state.lcs_options);
    }
    if (state.kind == Kind::Sort) {
        const ObjectImage& source = state.images[0];
        if (state.sort_conversion_error) return {};
        rows = state.sort_general_done ? state.result->members.size() : image_rows(source);
        first = slices::sized(state.sort_general_done ? slices::ReplyRow : slices::Gather, source.payload.size(),
                              source.entries);
        units = state.sort_general_done ? rows : work_rows(state.kind, rows);
        return rows > slices::targets[first].units ? sort_answer(state, op) : LongWork{};
    }
    for (uint32_t i = 0; i < state.set_count; ++i) rows += image_rows(state.images[state.set_first + i]);
    first = probe_kind(state);
    units = work_rows(state.kind, rows);
    return rows > slices::targets[first].units ? algebra_answer(state, op) : LongWork{};
}

// The last owner of a scatter has all images: the answer now, or as work in slices that writes the reply
// on this owner before Done.
ScatterFinish long_answer(ScatterState& state, Op& op) {
    WorkError error;
    if (may_go_on_in_slices(state) && !first_error(state, error) && ensure_result(state)) try {
        slices::Kind first{};
        uint64_t units = 0;
        if (LongWork work = answer_in_slices(state, op, first, units)) {
            long_yield_hook.request = new LongRequest{first, std::move(work), units};
            state.final_reply = FinalReply::Prepared;
            return ScatterFinish::Paused;
        }
    } catch (const std::bad_alloc&) {
        // No memory to begin it in slices: the one-step path says what there is to say.
    }
    if (state.kind == Kind::Lcs) finish_lcs(state);
    else if (!finish_phase1(state, op)) std::abort();  // a read has no second phase
    return ScatterFinish::Final;
}

// ---------------------------------------------------------------- all keys on one owner

struct LocalLongRead {
    ScatterState state;
    ResultHeap result;
    std::vector<ObjectImage> images;
};
LongWork local_answer(std::shared_ptr<LocalLongRead> read, std::vector<GatherPart> parts, Op& op) {
    if (!parts.empty()) co_await long_gather(std::move(parts));
    if (read->state.kind == Kind::Sort) co_await sort_answer(read->state, op);
    else co_await algebra_answer(read->state, op);
}
// Such a read runs as an ordinary command. `images` is complete but for `parts`; `setup` fills in what
// the command asks for. True: it goes on in slices, or it has been refused. False: nothing is pinned and
// the read is small.
template <class Setup>
bool local_read_in_slices(Op& op, Kind kind, std::vector<ObjectImage>& images, std::vector<GatherPart>&& parts,
                          Setup&& setup) {
    if (parts.empty()) {
        uint64_t rows = 0, bytes = 0;
        for (const ObjectImage& image : images) {
            rows += image_rows(image);
            bytes += image.payload.size();
        }
        if (!collection_yielding(op, slices::sized(slices::Probe, bytes, rows), rows)) return false;
    }
    auto read = std::make_shared<LocalLongRead>();
    auto& state = read->state;
    state.kind = kind;
    state.result = &read->result;
    state.images = images.data();
    setup(state);
    if (wrong_inputs(state)) {
        reply_work_error(op, WorkError::WrongType);
        return true;
    }
    slices::Kind first{};
    uint64_t units = 0;
    LongWork work;
    if (parts.empty()) {
        if (!answer_in_slices(state, op, first, units)) return false;
        work = local_answer(read, {}, op);
    } else {
        first = gather_kind(parts);
        units = work_rows(kind, gather_rows(parts));
        work = local_answer(read, std::move(parts), op);
    }
    // The images keep their addresses when the vector moves: the parts and the state point at them.
    read->images = std::move(images);
    yield_work(op, first, std::move(work), units);
    return true;
}

}  // namespace
