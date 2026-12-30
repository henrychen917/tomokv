// xshard_commands.inc — cross-shard classification, computation, and reply assembly.
//
// This file is textually included by xshard.cc. It deliberately remains part of that one
// translation unit and shares its anonymous namespace; there are no new external symbols or
// build-system inputs.

namespace tomo {
void reply_maxmemory_oom(Op& op);  // shared canonical spelling from t_string.cc
namespace {

bool name_is(const Op& op, const char* name) { return std::strcmp(op.spec->name, name) == 0; }

bool parse_u64(Slice s, uint64_t& value) {
    if (!s.n) return false;
    uint64_t v = 0;
    for (uint32_t i = 0; i < s.n; i++) {
        const uint8_t c = static_cast<uint8_t>(s.p[i]);
        if (c < '0' || c > '9') return false;
        if (v > (std::numeric_limits<uint64_t>::max() - (c - '0')) / 10) return false;
        v = v * 10 + (c - '0');
    }
    value = v;
    return true;
}

bool parse_i64(Slice s, int64_t& out) {
    if (!s.n) return false;
    uint32_t pos = 0;
    bool negative = false;
    if (s.p[pos] == '-') {
        negative = true;
        if (++pos == s.n) return false;
    }
    // Canonical decimal, as redis's string2ll: no leading '+', no leading zeroes, no negative
    // zero. "SINTERCARD 05 key" and "ZINTERCARD 1 key LIMIT 05" were accepted before this.
    if (s.p[pos] == '0') {
        if (negative || pos + 1 != s.n) return false;
        out = 0;
        return true;
    }
    if (s.p[pos] < '1' || s.p[pos] > '9') return false;
    uint64_t value = 0;
    const uint64_t limit =
        negative ? (uint64_t{1} << 63) : static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    for (; pos < s.n; pos++) {
        const uint8_t c = static_cast<uint8_t>(s.p[pos]);
        if (c < '0' || c > '9') return false;
        const uint32_t digit = c - '0';
        if (value > (limit - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = negative ? (value == (uint64_t{1} << 63) ? std::numeric_limits<int64_t>::min()
                                                   : -static_cast<int64_t>(value))
                   : static_cast<int64_t>(value);
    return true;
}

void reply_invalid_integer(Op& op);

// A WEIGHTS operand is a double VALUE, so it takes the getDoubleFromObject grammar: "0x10" is a
// weight of 16 and "1e309" is an error. See src/base/numeric.h.
bool parse_weight(Slice s, double& out) { return parse_double_strict(s, out); }

bool parse_zset_operation(Op& op, Kind kind, uint32_t& count, std::vector<double>& weights,
                          ZAggregate& aggregate, bool& withscores, uint64_t& limit) {
    const bool store = is_store_zsetop(kind);
    const uint32_t num_arg = store ? 2 : 1;
    int64_t parsed_count = 0;
    if (!parse_i64(op.arg(num_arg), parsed_count)) {
        reply_invalid_integer(op);
        return false;
    }
    if (parsed_count < 1) {
        if (kind == Kind::Zunion)
            reply_err(op.sink(), "ERR at least 1 input key is needed for 'zunion' command");
        else if (kind == Kind::Zinter)
            reply_err(op.sink(), "ERR at least 1 input key is needed for 'zinter' command");
        else if (kind == Kind::Zdiff)
            reply_err(op.sink(), "ERR at least 1 input key is needed for 'zdiff' command");
        else if (kind == Kind::Zunionstore)
            reply_err(op.sink(), "ERR at least 1 input key is needed for 'zunionstore' command");
        else if (kind == Kind::Zinterstore)
            reply_err(op.sink(), "ERR at least 1 input key is needed for 'zinterstore' command");
        else if (kind == Kind::Zdiffstore)
            reply_err(op.sink(), "ERR at least 1 input key is needed for 'zdiffstore' command");
        else
            reply_err(op.sink(), "ERR at least 1 input key is needed for 'zintercard' command");
        return false;
    }
    if (static_cast<uint64_t>(parsed_count) > UINT32_MAX) {
        reply_syntax(op.sink());
        return false;
    }
    count = static_cast<uint32_t>(parsed_count);
    const uint64_t tail64 = static_cast<uint64_t>(num_arg) + 1 + count;
    if (tail64 > op.argc()) {
        reply_syntax(op.sink());
        return false;
    }
    uint32_t arg = static_cast<uint32_t>(tail64);
    aggregate = ZAggregate::Sum;
    withscores = false;
    limit = 0;
    try {
        weights.assign(count, 1.0);
    } catch (const std::bad_alloc&) {
        reply_err(op.sink(), "ERR out of memory");
        return false;
    }

    if (kind == Kind::Zintercard) return children_limits(op, arg, limit);

    const bool difference = kind == Kind::Zdiff || kind == Kind::Zdiffstore;
    while (arg < op.argc()) {
        if (!difference && op.arg(arg).eq_icase("weights") && arg + count < op.argc()) {
            for (uint32_t i = 0; i < count; i++) {
                if (!parse_weight(op.arg(arg + 1 + i), weights[i])) {
                    reply_err(op.sink(), "ERR weight value is not a float");
                    return false;
                }
            }
            arg += count + 1;
        } else if (!difference && op.arg(arg).eq_icase("aggregate") && arg + 1 < op.argc()) {
            const Slice mode = op.arg(arg + 1);
            if (mode.eq_icase("sum"))
                aggregate = ZAggregate::Sum;
            else if (mode.eq_icase("min"))
                aggregate = ZAggregate::Min;
            else if (mode.eq_icase("max"))
                aggregate = ZAggregate::Max;
            else {
                reply_syntax(op.sink());
                return false;
            }
            arg += 2;
        } else if (!store && op.arg(arg).eq_icase("withscores")) {
            withscores = true;
            arg++;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }
    return true;
}

void reply_invalid_integer(Op& op) {
    reply_err(op.sink(), "ERR value is not an integer or out of range");
}

// LMPOP and ZMPOP: numkeys key... LEFT|RIGHT|MIN|MAX [COUNT n]. Their blocking forms have the timeout in front.
// BLPOP and its family: key... timeout, and the name says from which end.
bool parse_pop(Op& op, Kind kind, PopArgs& pop) {
    const bool blocking = op.spec->flags & CmdFlags::Blocking;
    if (blocking && (name_is(op, "BLPOP") || name_is(op, "BRPOP") || name_is(op, "BZPOPMIN") ||
                     name_is(op, "BZPOPMAX"))) {
        pop.first = 1;
        pop.keys = op.argc() - 2;
        pop.edge = name_is(op, "BRPOP") || name_is(op, "BZPOPMAX");
        pop.shape = kind == Kind::Lmpop ? PopReplyShape::ListPair : PopReplyShape::ZsetTriple;
        return true;
    }
    const uint32_t numkeys_arg = blocking ? 2 : 1;
    int64_t parsed_numkeys = 0;
    if (!parse_i64(op.arg(numkeys_arg), parsed_numkeys) || parsed_numkeys < 1) {
        reply_err(op.sink(), "ERR numkeys should be greater than 0");
        return false;
    }
    pop.first = numkeys_arg + 1;
    if (static_cast<uint64_t>(parsed_numkeys) > UINT32_MAX ||
        static_cast<uint64_t>(parsed_numkeys) + pop.first >= op.argc()) {
        reply_syntax(op.sink());
        return false;
    }
    pop.keys = static_cast<uint32_t>(parsed_numkeys);
    const uint32_t edge_arg = pop.first + pop.keys;
    const bool list = kind == Kind::Lmpop;
    pop.edge = op.arg(edge_arg).eq_icase(list ? "right" : "max");
    if (!pop.edge && !op.arg(edge_arg).eq_icase(list ? "left" : "min")) {
        reply_syntax(op.sink());
        return false;
    }
    bool count_seen = false;
    for (uint32_t i = edge_arg + 1; i < op.argc(); i++) {
        if (count_seen || !op.arg(i).eq_icase("count") || i + 1 >= op.argc()) {
            reply_syntax(op.sink());
            return false;
        }
        int64_t parsed_count = 0;
        if (!parse_i64(op.arg(++i), parsed_count) || parsed_count < 1) {
            reply_err(op.sink(), "ERR count should be greater than 0");
            return false;
        }
        pop.count = static_cast<uint64_t>(parsed_count);
        count_seen = true;
    }
    return true;
}

bool parse_zrangestore_options(Op& op, ImageRangeOptions& options) {
    bool kind_seen = false;
    bool reverse_seen = false;
    for (uint32_t i = 5; i < op.argc(); i++) {
        if (!kind_seen && op.arg(i).eq_icase("byscore")) {
            options.kind = ImageRangeKind::Score;
            kind_seen = true;
        } else if (!kind_seen && op.arg(i).eq_icase("bylex")) {
            options.kind = ImageRangeKind::Lex;
            kind_seen = true;
        } else if (!reverse_seen && op.arg(i).eq_icase("rev")) {
            options.reverse = true;
            reverse_seen = true;
        } else if (op.arg(i).eq_icase("limit") && i + 2 < op.argc()) {
            if (!parse_i64(op.arg(i + 1), options.offset) ||
                !parse_i64(op.arg(i + 2), options.limit)) {
                reply_invalid_integer(op);
                return false;
            }
            options.limit_seen = true;
            i += 2;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }
    // Redis rejects LIMIT on an index range only when the COUNT actually bounds the answer: its
    // guard tests the parsed count against the -1 default and ignores the offset entirely, so
    // "ZRANGE k 0 -1 LIMIT 0 -1" (and any offset with count -1) is accepted and the LIMIT is a
    // no-op. Client libraries that always emit LIMIT depend on that.
    if (options.limit_seen && options.limit != -1 && options.kind == ImageRangeKind::Rank) {
        reply_err(
            op.sink(),
            "ERR syntax error, LIMIT is only supported in combination with either BYSCORE or BYLEX");
        return false;
    }
    return true;
}

// The last dynamic BY wins until a constant BY disables ordering for the
// whole command. Retain that constant as the effective BY so that even a
// gather for GET cannot read discarded weights. EXEC uses the same decision.
struct SortLookups {
    uint32_t by_arg = 0;
    bool constant_by = false;
    bool get_lookup = false;

    void add_by(uint32_t arg, Slice pattern) {
        if (constant_by) return;
        by_arg = arg;
        constant_by = !sort_pattern_reads_key(pattern);
    }
    void add_get(Slice pattern) { get_lookup |= sort_pattern_reads_key(pattern); }
    bool any() const { return get_lookup || (by_arg && !constant_by); }
};

bool parse_sort_options(Op& op, SortOptions& options) {
    SortLookups lookups;
    for (uint32_t i = 2; i < op.argc(); i++) {
        if (op.arg(i).eq_icase("alpha")) {
            options.alpha = true;
        } else if (op.arg(i).eq_icase("asc")) {
            options.descending = false;
        } else if (op.arg(i).eq_icase("desc")) {
            options.descending = true;
        } else if (op.arg(i).eq_icase("limit") && i + 2 < op.argc()) {
            if (!parse_i64(op.arg(i + 1), options.offset) ||
                !parse_i64(op.arg(i + 2), options.count)) {
                reply_invalid_integer(op);
                return false;
            }
            i += 2;
        } else if (op.arg(i).eq_icase("by") && i + 1 < op.argc()) {
            ++i;
            lookups.add_by(i, op.arg(i));
        } else if (op.arg(i).eq_icase("get") && i + 1 < op.argc()) {
            const uint32_t arg = ++i;
            lookups.add_get(op.arg(arg));
            try {
                options.get_args.push_back(arg);
            } catch (const std::bad_alloc&) {
                set_oom(op);
                return false;
            }
        } else if (op.arg(i).eq_icase("store") && i + 1 < op.argc()) {
            // SORT_RO is the read-only alias: it shares every option EXCEPT STORE, which would
            // make it a write. Redis reports the rejection as a plain syntax error.
            if (name_is(op, "SORT_RO")) {
                reply_syntax(op.sink());
                return false;
            }
            options.store = true;
            options.store_arg = ++i;
        } else {
            reply_syntax(op.sink());
            return false;
        }
    }
    options.by_arg = lookups.by_arg;
    options.deref = lookups.any();
    return true;
}

void set_oom(Op& op) { reply_err(op.sink(), "ERR out of memory"); }

bool classify(const Op& op, Kind& kind) {
    struct Entry {
        const char* name;
        Kind kind;
    };
    static constexpr Entry entries[] = {
        {"MGET", Kind::Mget},
        {"MSET", Kind::Mset},
        {"DEL", Kind::Del},
        {"UNLINK", Kind::Unlink},
        {"EXISTS", Kind::Exists},
        {"TOUCH", Kind::Touch},
        {"KEYS", Kind::Keys},
        {"PFCOUNT", Kind::Pfcount},
        {"MSETNX", Kind::Msetnx},
        {"PFMERGE", Kind::Pfmerge},
        {"RENAME", Kind::Rename},
        {"MOVE", Kind::Renamenx},
        {"RENAMENX", Kind::Renamenx},
        {"COPY", Kind::Copy},
        {"SMOVE", Kind::Smove},
        {"LMOVE", Kind::Lmove},
        {"BLMOVE", Kind::Lmove},
        {"RPOPLPUSH", Kind::Rpoplpush},
        {"BRPOPLPUSH", Kind::Rpoplpush},
        {"SINTER", Kind::Sinter},
        {"SUNION", Kind::Sunion},
        {"SDIFF", Kind::Sdiff},
        {"SINTERCARD", Kind::Sintercard},
        {"SINTERSTORE", Kind::Sinterstore},
        {"SUNIONSTORE", Kind::Sunionstore},
        {"SDIFFSTORE", Kind::Sdiffstore},
        {"ZUNION", Kind::Zunion},
        {"ZINTER", Kind::Zinter},
        {"ZDIFF", Kind::Zdiff},
        {"ZINTERCARD", Kind::Zintercard},
        {"ZUNIONSTORE", Kind::Zunionstore},
        {"ZINTERSTORE", Kind::Zinterstore},
        {"ZDIFFSTORE", Kind::Zdiffstore},
        {"BITOP", Kind::Bitop},
        {"LMPOP", Kind::Lmpop},
        {"BLPOP", Kind::Lmpop},
        {"BRPOP", Kind::Lmpop},
        {"BLMPOP", Kind::Lmpop},
        {"ZMPOP", Kind::Zmpop},
        {"BZPOPMIN", Kind::Zmpop},
        {"BZPOPMAX", Kind::Zmpop},
        {"BZMPOP", Kind::Zmpop},
        {"ZRANGESTORE", Kind::Zrangestore},
        {"SORT", Kind::Sort},
        {"GEOSEARCHSTORE", Kind::Geosearchstore},
        {"GEORADIUS", Kind::Georadius},
        {"GEORADIUS_RO", Kind::Georadius},
        {"GEORADIUSBYMEMBER", Kind::Georadiusbymember},
        {"GEORADIUSBYMEMBER_RO", Kind::Georadiusbymember},
        {"SORT_RO", Kind::Sort},
        {"LCS", Kind::Lcs},
        {"XREAD", Kind::Xread},
        {"XREADGROUP", Kind::Xreadgroup},
        {"EVAL", Kind::Script},
        {"EVALSHA", Kind::Script},
        {"EVAL_RO", Kind::Script},
        {"EVALSHA_RO", Kind::Script},
        {"FCALL", Kind::Script},
        {"FCALL_RO", Kind::Script},
    };
    for (const Entry& entry : entries)
        if (name_is(op, entry.name)) {
            kind = entry.kind;
            return true;
        }
    return false;
}

bool append_key_span(const Op& op, XshardKeyPlan& keys, uint32_t first, uint32_t count,
                     uint32_t step, XshardKeyUse use) {
    if (!count) return true;
    if (!step || keys.span_count >= 2 || count > UINT32_MAX - keys.key_count) return false;
    const uint64_t last = static_cast<uint64_t>(first) + static_cast<uint64_t>(count - 1) * step;
    if (last >= op.argc()) return false;
    keys.spans[keys.span_count++] = XshardKeySpan{first, count, step, use};
    keys.key_count += count;
    return true;
}

bool classify_keys(const Op& op, Kind kind, const XshardKeyHints& hints, XshardKeyPlan& keys) {
    keys = XshardKeyPlan{};
    const auto add_read = [&](uint32_t first, uint32_t count, uint32_t step = 1) {
        return append_key_span(op, keys, first, count, step, XshardKeyUse::Read);
    };
    const auto add_write = [&](uint32_t first, uint32_t count, uint32_t step = 1) {
        return append_key_span(op, keys, first, count, step, XshardKeyUse::SnapshotWrite);
    };
    const uint32_t after_command = op.argc() > 1 ? op.argc() - 1 : 0;

    switch (kind) {
        case Kind::AllShards:
        case Kind::DebugReload:
        case Kind::DebugLoadAof:
        case Kind::DebugBorrowCount:
        case Kind::DbsizeExact:
        case Kind::RandomKey:
        case Kind::DatabaseInfo:
        case Kind::Swapdb:
        case Kind::Keys:
            return true;
        case Kind::Mget:
        case Kind::Exists:
        case Kind::Touch:
        case Kind::Pfcount:
        case Kind::Sinter:
        case Kind::Sunion:
        case Kind::Sdiff:
            return add_read(1, after_command);
        case Kind::Mset:
        case Kind::Msetnx:
            return add_write(1, after_command / 2, 2);
        case Kind::Del:
        case Kind::Unlink:
            return add_write(1, after_command);
        // Option-hidden stream positions live here once for routing, the own-write fence, and
        // snapshot COW. XREADGROUP stays writable, since it changes the group.
        case Kind::Xread:
            return add_read(hints.first, hints.count);
        case Kind::Xreadgroup:
            return add_write(hints.first, hints.count);
        case Kind::Lcs:
            return add_read(1, 2);
        case Kind::Rename:
        case Kind::Renamenx:
        case Kind::Smove:
        case Kind::Lmove:
        case Kind::Rpoplpush:
            return add_write(1, 2);
        case Kind::Copy:
            return add_read(1, 1) && add_write(2, 1);
        case Kind::Sintercard:
            return add_read(2, hints.count);
        case Kind::Sinterstore:
        case Kind::Sunionstore:
        case Kind::Sdiffstore:
            return add_write(1, 1) && add_read(2, op.argc() - 2);
        case Kind::Zunion:
        case Kind::Zinter:
        case Kind::Zdiff:
        case Kind::Zintercard:
            return add_read(2, hints.count);
        case Kind::Zunionstore:
        case Kind::Zinterstore:
        case Kind::Zdiffstore:
            return add_write(1, 1) && add_read(3, hints.count);
        case Kind::Bitop:
            return add_write(2, 1) && add_read(3, op.argc() - 3);
        case Kind::Pfmerge:
            return add_write(1, 1) && add_read(2, op.argc() - 2);
        case Kind::Lmpop:
        case Kind::Zmpop:
            return add_write(hints.first, hints.count);
        case Kind::Zrangestore:
            return add_write(1, 1) && add_read(2, 1);
        case Kind::Sort:
            if (hints.store) return add_write(hints.destination, 1) && add_read(1, 1);
            return add_read(1, 1);
        case Kind::Geosearchstore:
        case Kind::Georadius:
        case Kind::Georadiusbymember:
            if (hints.store) return add_write(hints.destination, 1) && add_read(hints.source, 1);
            return add_read(hints.source, 1);
        case Kind::Script: {
            const bool needs_snapshot_cow =
                (op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite)) != 0;
            return needs_snapshot_cow ? add_write(hints.first, hints.count)
                                      : add_read(hints.first, hints.count);
        }
    }
    return false;
}

// Shared by the pre-dispatch key walk and the validated owner walk.
bool classify_key_count(const Op& op, Kind kind, XshardKeyHints& hints) {
    if (kind == Kind::Sintercard) {
        int64_t count = 0;
        if (!parse_i64(op.arg(1), count) || count < 1 || static_cast<uint64_t>(count) > UINT32_MAX)
            return false;
        hints.count = static_cast<uint32_t>(count);
    } else if (is_any_zsetop(kind)) {
        int64_t count = 0;
        const uint32_t count_arg = is_store_zsetop(kind) ? 2 : 1;
        if (!parse_i64(op.arg(count_arg), count) || count < 1 ||
            static_cast<uint64_t>(count) > UINT32_MAX)
            return false;
        hints.count = static_cast<uint32_t>(count);
    } else if (is_atomic_pop_kind(kind)) {
        hints.first = 2;
        if (op.spec->flags & CmdFlags::Blocking) {
            hints.first = 1;
            hints.count = op.argc() - 2;
            if (!name_is(op, "BLMPOP") && !name_is(op, "BZMPOP")) return true;
            hints.first = 3;
        }
        int64_t count = 0;
        if (!parse_i64(op.arg(hints.first - 1), count) || count < 1 ||
            static_cast<uint64_t>(count) > UINT32_MAX)
            return false;
        hints.count = static_cast<uint32_t>(count);
    }
    return true;
}

// Owner-side localfast consumers reconstruct only the dynamic positions. xshard_prepare already
// validated the full grammar before marking an op local, so count-only families do not allocate
// the weights/result scratch their execution parser already built and discarded on IO.
bool classify_keys(Op& op, Kind kind, XshardKeyPlan& keys) {
    XshardKeyHints hints;
    if (!classify_key_count(op, kind, hints)) return false;
    if (kind == Kind::Sort) {
        SortOptions options;
        if (!parse_sort_options(op, options)) return false;
        hints.store = options.store;
        hints.destination = options.store_arg;
    } else if (is_geo_kind(kind)) {
        GeoRoute route;
        if (!geo_prepare_route(op, route)) return false;
        hints.store = route.store;
        hints.source = route.source_arg;
        hints.destination = route.destination_arg;
    } else if (kind == Kind::Xread) {
        StreamXreadArgs parsed;
        if (!stream_parse_xread(op, parsed)) return false;
        hints.first = parsed.first_key;
        hints.count = parsed.key_count;
    } else if (kind == Kind::Xreadgroup) {
        StreamXreadGroupArgs parsed;
        if (!stream_parse_xreadgroup(op, parsed)) return false;
        hints.first = parsed.key_arg;
        hints.count = 1;
    } else if (kind == Kind::Script) {
        if (!command_script_key_range(op, hints.first, hints.count)) return false;
    }
    return classify_keys(static_cast<const Op&>(op), kind, hints, keys);
}

bool decode_elements(const ObjectImage& image, std::vector<std::string>& out) {
    out.clear();
    const uint8_t* p = image.payload.data();
    size_t left = image.payload.size();
    try {
        out.reserve(image.entries);
        while (left) {
            if (left < 4) return false;
            const uint32_t len = snapshot_get_u32(p);
            p += 4;
            left -= 4;
            if (left < len) return false;
            out.emplace_back(reinterpret_cast<const char*>(p), len);
            p += len;
            left -= len;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    return true;
}

bool encode_elements(const std::vector<std::string>& elements, ObjectImage& image, Type type,
                     int64_t expire_at_ms, bool reserve_ttl_slot = false) {
    uint64_t total = 0;
    for (const std::string& element : elements) total += 4ull + element.size();
    if (total > UINT32_MAX) return false;
    try {
        image = ObjectImage{};
        image.present = true;
        image.type = type;
        image.encoding = 0;
        image.entries = static_cast<uint32_t>(elements.size());
        image.expire_at_ms = expire_at_ms;
        image.reserve_ttl_slot = reserve_ttl_slot;
        image.payload.resize(static_cast<size_t>(total));
    } catch (const std::bad_alloc&) {
        return false;
    }
    uint8_t* p = image.payload.data();
    for (const std::string& element : elements) {
        snapshot_put_u32(p, static_cast<uint32_t>(element.size()));
        p += 4;
        std::memcpy(p, element.data(), element.size());
        p += element.size();
    }
    return true;
}

bool bitop_operation(Slice name, BitOperation& operation) {
    if (name.eq_icase("and"))
        operation = BitOperation::And;
    else if (name.eq_icase("or"))
        operation = BitOperation::Or;
    else if (name.eq_icase("xor"))
        operation = BitOperation::Xor;
    else if (name.eq_icase("not"))
        operation = BitOperation::Not;
    else
        return false;
    return true;
}

bool decode_string_image(const ObjectImage& image, std::string& value, WorkError& error) {
    value.clear();
    if (!image.present) return true;
    if (image.type != Type::String) {
        error = WorkError::WrongType;
        return false;
    }
    try {
        const Enc encoding = static_cast<Enc>(image.encoding);
        if (encoding == Enc::Int) {
            if (image.payload.size() != sizeof(int64_t)) {
                error = WorkError::Corrupt;
                return false;
            }
            char integer[24];
            const int64_t decoded = static_cast<int64_t>(snapshot_get_u64(image.payload.data()));
            value.assign(integer, i64_to_dec(integer, decoded));
        } else if (encoding == Enc::Raw || encoding == Enc::Extern) {
            if (!image.payload.empty())
                value.assign(reinterpret_cast<const char*>(image.payload.data()),
                             image.payload.size());
        } else {
            error = WorkError::Corrupt;
            return false;
        }
    } catch (const std::bad_alloc&) {
        error = WorkError::Oom;
        return false;
    }
    return true;
}

int binary_compare(Slice a, Slice b) {
    const uint32_t common = std::min(a.n, b.n);
    const int cmp = common ? std::memcmp(a.p, b.p, common) : 0;
    if (cmp != 0) return cmp < 0 ? -1 : 1;
    if (a.n == b.n) return 0;
    return a.n < b.n ? -1 : 1;
}

bool parse_image_score_range(Slice min, Slice max, ImageScoreRange& range) {
    if (min.n && min.p[0] == '(') {
        range.min_exclusive = true;
        min.p++;
        min.n--;
    }
    if (max.n && max.p[0] == '(') {
        range.max_exclusive = true;
        max.p++;
        max.n--;
    }
    return parse_double_lenient(min, range.min) && parse_double_lenient(max, range.max);
}

bool parse_image_lex_bound(Slice input, ImageLexBound& bound) {
    if (input.n == 1 && input.p[0] == '-') {
        bound.infinity = ImageInfinity::Minus;
        bound.exclusive = true;
        return true;
    }
    if (input.n == 1 && input.p[0] == '+') {
        bound.infinity = ImageInfinity::Plus;
        bound.exclusive = true;
        return true;
    }
    if (!input.n || (input.p[0] != '(' && input.p[0] != '[')) return false;
    bound.exclusive = input.p[0] == '(';
    bound.value = Slice(input.p + 1, input.n - 1);
    return true;
}

int member_bound_compare(Slice member, const ImageLexBound& bound) {
    if (bound.infinity == ImageInfinity::Minus) return 1;
    if (bound.infinity == ImageInfinity::Plus) return -1;
    return binary_compare(member, bound.value);
}

bool parse_zrangestore_range(Op& op, const ImageRangeOptions& options, ImageRangeSpec& range) {
    uint32_t min_arg = 3, max_arg = 4;
    if (options.reverse && options.kind != ImageRangeKind::Rank) std::swap(min_arg, max_arg);
    if (options.kind == ImageRangeKind::Rank) {
        if (!parse_i64(op.arg(min_arg), range.rank_start) ||
            !parse_i64(op.arg(max_arg), range.rank_stop)) {
            reply_invalid_integer(op);
            return false;
        }
    } else if (options.kind == ImageRangeKind::Score) {
        if (!parse_image_score_range(op.arg(min_arg), op.arg(max_arg), range.score)) {
            reply_err(op.sink(), "ERR min or max is not a float");
            return false;
        }
    } else if (!parse_image_lex_bound(op.arg(min_arg), range.lex.min) ||
               !parse_image_lex_bound(op.arg(max_arg), range.lex.max)) {
        reply_err(op.sink(), "ERR min or max not valid string range item");
        return false;
    }
    return true;
}

struct ZImageItem {
    std::string member;
    double score = 0;
};

bool decode_zset_image(const ObjectImage& image, std::vector<ZImageItem>& items) {
    items.clear();
    const uint8_t* p = image.payload.data();
    uint64_t left = image.payload.size();
    try {
        items.reserve(image.entries);
        while (left) {
            if (left < 12) return false;
            const uint64_t bits = snapshot_get_u64(p);
            double score;
            std::memcpy(&score, &bits, sizeof(score));
            const uint32_t len = snapshot_get_u32(p + 8);
            p += 12;
            left -= 12;
            if (left < len || std::isnan(score)) return false;
            items.push_back({std::string(reinterpret_cast<const char*>(p), len), score});
            p += len;
            left -= len;
        }
    } catch (const std::bad_alloc&) {
        items.clear();
        return false;
    }
    return true;
}

bool compute_bitop(const ObjectImage* images, uint32_t first, uint32_t count, Slice operation_name,
                   ObjectImage& output, long long& output_length, WorkError& error) {
    BitOperation operation;
    if (!bitop_operation(operation_name, operation)) {
        error = WorkError::Corrupt;
        return false;
    }
    std::vector<std::string> sources;
    try {
        sources.resize(count);
        size_t max_length = 0;
        for (uint32_t i = 0; i < count; i++) {
            if (!decode_string_image(images[first + i], sources[i], error)) return false;
            max_length = std::max(max_length, sources[i].size());
        }
        output = ObjectImage{};
        output_length = static_cast<long long>(max_length);
        if (!max_length) return true;

        output.present = true;
        output.type = Type::String;
        output.encoding = static_cast<uint8_t>(Enc::Raw);
        output.expire_at_ms = -1;
        output.payload.resize(max_length);
        for (size_t byte = 0; byte < max_length; byte++) {
            uint8_t result = byte < sources[0].size() ? static_cast<uint8_t>(sources[0][byte]) : 0;
            if (operation == BitOperation::Not) {
                result = static_cast<uint8_t>(~result);
            } else {
                for (uint32_t source = 1; source < count; source++) {
                    const uint8_t next = byte < sources[source].size()
                                             ? static_cast<uint8_t>(sources[source][byte])
                                             : 0;
                    if (operation == BitOperation::And)
                        result &= next;
                    else if (operation == BitOperation::Or)
                        result |= next;
                    else
                        result ^= next;
                }
            }
            output.payload[byte] = result;
        }
    } catch (const std::bad_alloc&) {
        error = WorkError::Oom;
        return false;
    }
    return true;
}

bool encode_zset_image(const std::vector<ZImageItem>& items, ObjectImage& image) {
    uint64_t total = 0;
    for (const ZImageItem& item : items) total += 12ull + item.member.size();
    if (total > UINT32_MAX || items.size() > UINT32_MAX) return false;
    try {
        image = ObjectImage{};
        image.present = true;
        image.type = Type::Zset;
        image.encoding = 0;
        image.entries = static_cast<uint32_t>(items.size());
        image.expire_at_ms = -1;
        image.payload.resize(static_cast<size_t>(total));
    } catch (const std::bad_alloc&) {
        return false;
    }
    uint8_t* p = image.payload.data();
    for (const ZImageItem& item : items) {
        uint64_t bits;
        std::memcpy(&bits, &item.score, sizeof(bits));
        snapshot_put_u64(p, bits);
        snapshot_put_u32(p + 8, static_cast<uint32_t>(item.member.size()));
        if (!item.member.empty()) std::memcpy(p + 12, item.member.data(), item.member.size());
        p += 12 + item.member.size();
    }
    return true;
}

// Retain source encoding in this image interface; the current LIMIT-offset rule is
// encoding-independent and shared with the single-shard range path.
bool select_zrange(const std::vector<ZImageItem>& input, const ImageRangeOptions& options,
                   const ImageRangeSpec& range, bool expanded, std::vector<ZImageItem>& selected) {
    selected.clear();
    try {
        if (options.kind == ImageRangeKind::Rank) {
            int64_t start = range.rank_start;
            int64_t stop = range.rank_stop;
            const int64_t size = static_cast<int64_t>(input.size());
            if (start < 0) start += size;
            if (stop < 0) stop += size;
            if (start < 0) start = 0;
            if (start > stop || start >= size || stop < 0) return true;
            if (stop >= size) stop = size - 1;
            selected.reserve(static_cast<size_t>(stop - start + 1));
            for (int64_t i = start; i <= stop; i++) {
                const size_t index =
                    options.reverse ? static_cast<size_t>(size - i - 1) : static_cast<size_t>(i);
                selected.push_back(input[index]);
            }
            return true;
        }

        if (options.limit == 0) return true;
        std::vector<size_t> matches;
        matches.reserve(input.size());
        bool started = false;
        for (size_t i = 0; i < input.size(); i++) {
            const Slice member(input[i].member.data(),
                               static_cast<uint32_t>(input[i].member.size()));
            bool at_or_after = false;
            bool at_or_before = false;
            if (options.kind == ImageRangeKind::Score) {
                at_or_after = range.score.min_exclusive ? input[i].score > range.score.min
                                                        : input[i].score >= range.score.min;
                at_or_before = range.score.max_exclusive ? input[i].score < range.score.max
                                                         : input[i].score <= range.score.max;
            } else {
                const int lo = member_bound_compare(member, range.lex.min);
                const int hi = member_bound_compare(member, range.lex.max);
                at_or_after = range.lex.min.exclusive ? lo > 0 : lo >= 0;
                at_or_before = range.lex.max.exclusive ? hi < 0 : hi <= 0;
            }
            if (!started && !at_or_after) continue;
            if (!at_or_before) break;
            started = true;
            matches.push_back(i);
        }
        uint64_t offset = 0;
        if (!zset_resolve_limit_offset(options.offset, matches.size(), expanded, offset))
            return true;
        const uint64_t available = matches.size() - offset;
        const uint64_t take =
            options.limit < 0 ? available
                              : std::min<uint64_t>(available, static_cast<uint64_t>(options.limit));
        selected.reserve(static_cast<size_t>(take));
        for (uint64_t i = 0; i < take; i++) {
            const size_t match = options.reverse
                                     ? matches[matches.size() - 1 - static_cast<size_t>(offset + i)]
                                     : matches[static_cast<size_t>(offset + i)];
            selected.push_back(input[match]);
        }
    } catch (const std::bad_alloc&) {
        selected.clear();
        return false;
    }
    return true;
}

void sort_image_spec(const ObjectImage& image, const Op& op, const SortOptions& options,
                     SortSpec& spec) {
    spec = SortSpec{};
    spec.alpha = options.alpha;
    spec.descending = options.descending;
    spec.store = options.store;
    spec.offset = options.offset;
    spec.count = options.count;
    spec.source_is_set = image.type == Type::Set;
    spec.source_is_list = image.type == Type::List;
    spec.by_given = options.by_arg != 0;
    if (spec.by_given) {
        sort_pattern_parse(op.arg(options.by_arg), spec.by);
        spec.dontsort = !spec.by.has_star;
    }
    spec.gets.reserve(options.get_args.size());
    for (uint32_t arg : options.get_args) {
        SortPattern pattern;
        sort_pattern_parse(op.arg(arg), pattern);
        spec.gets.push_back(pattern);
    }
}

// Decode the source at its natural order and build the stable option spec. Dereferencing SORT keeps
// both objects in its arena sidecar across the owner-grouped gather wave; ordinary SORT immediately
// passes them to sort_image_finish below.
WorkError sort_image_prepare(const ObjectImage& image, const Op& op, const SortOptions& options,
                             SortSpec& spec, std::vector<std::string>& elements) {
    spec = SortSpec{};
    elements.clear();
    if (!image.present) return WorkError::None;
    if (image.type != Type::List && image.type != Type::Set && image.type != Type::Zset)
        return WorkError::WrongType;
    try {
        if (image.type == Type::Zset) {
            std::vector<ZImageItem> zitems;
            if (!decode_zset_image(image, zitems)) return WorkError::Corrupt;
            elements.reserve(zitems.size());
            for (ZImageItem& item : zitems) elements.push_back(std::move(item.member));
        } else if (!decode_elements(image, elements)) {
            return WorkError::Corrupt;
        }
        sort_image_spec(image, op, options, spec);
    } catch (const std::bad_alloc&) {
        elements.clear();
        return WorkError::Oom;
    }
    return WorkError::None;
}

WorkError sort_image_finish(const SortSpec& spec, SortResolved* resolved,
                            std::vector<std::string>& elements, std::vector<std::string>& values,
                            std::vector<uint8_t>& present, bool& conversion_error) {
    conversion_error = false;
    switch (sort_run(spec, resolved, elements, values, present)) {
        case SortStatus::Ok:
            return WorkError::None;
        case SortStatus::ConversionError:
            conversion_error = true;
            values.clear();
            present.clear();
            return WorkError::None;
        case SortStatus::Oom:
            return WorkError::Oom;
    }
    return WorkError::None;
}

// ONE ordering implementation for every SORT form: `sort_run` in src/cmd/t_sort.cc. This wrapper
// is the immediate path for forms with no dynamic gather.
WorkError sort_image(const ObjectImage& image, const Op& op, const SortOptions& options,
                     SortResolved* resolved, std::vector<std::string>& values,
                     std::vector<uint8_t>& present, bool& conversion_error) {
    SortSpec spec;
    std::vector<std::string> elements;
    const WorkError prepared = sort_image_prepare(image, op, options, spec, elements);
    if (prepared != WorkError::None) {
        conversion_error = false;
        values.clear();
        present.clear();
        return prepared;
    }
    return sort_image_finish(spec, resolved, elements, values, present, conversion_error);
}

// A stored SORT result is always a list of plain strings: an absent GET becomes an empty element,
// which is what the reference stores too.
bool sort_encode_store(const std::vector<std::string>& values, const std::vector<uint8_t>& present,
                       ObjectImage& image) {
    std::vector<std::string> flat;
    try {
        flat.reserve(values.size());
        for (size_t i = 0; i < values.size(); i++)
            flat.push_back(i < present.size() && !present[i] ? std::string() : values[i]);
    } catch (const std::bad_alloc&) {
        return false;
    }
    return encode_elements(flat, image, Type::List, -1);
}

void sort_reply_row(Op& op, const std::vector<std::string>& values,
                    const std::vector<uint8_t>& present, size_t i) {
    if (i < present.size() && !present[i])
        reply_null(op.sink(), op.resp3());
    else
        reply_bulk(op.sink(), Slice(values[i].data(), static_cast<uint32_t>(values[i].size())));
}
void sort_reply_rows(Op& op, const std::vector<std::string>& values,
                     const std::vector<uint8_t>& present) {
    reply_array_header(op.sink(), values.size());
    for (size_t i = 0; i < values.size(); i++) sort_reply_row(op, values, present, i);
}
void reply_sort_conversion(Op& op) {
    reply_err(op.sink(), "ERR One or more scores can't be converted into double");
}

bool same_key(const Op& op) {
    const Slice a = op.arg(1), b = op.arg(2);
    return a.key_mem_eq(b);
}

bool image_type(const ObjectImage& image, Type type) {
    return !image.present || image.type == type;
}

bool contains(const std::vector<std::string>& values, Slice wanted) {
    for (const std::string& value : values)
        if (value.size() == wanted.n &&
            (wanted.n == 0 || std::memcmp(value.data(), wanted.p, wanted.n) == 0))
            return true;
    return false;
}

bool erase_member(std::vector<std::string>& values, Slice wanted) {
    for (auto it = values.begin(); it != values.end(); ++it)
        if (it->size() == wanted.n &&
            (wanted.n == 0 || std::memcmp(it->data(), wanted.p, wanted.n) == 0)) {
            values.erase(it);
            return true;
        }
    return false;
}

void reply_work_error(Op& op, WorkError error) {
    if (error == WorkError::WrongType)
        reply_wrongtype(op.sink());
    else if (error == WorkError::BadHll)
        reply_err(op.sink(), "WRONGTYPE Key is not a valid HyperLogLog string value.");
    else if (error == WorkError::CorruptHll)
        reply_err(op.sink(), "INVALIDOBJ Corrupted HLL object detected");
    else if (error == WorkError::Maxmemory)
        reply_maxmemory_oom(op);
    else if (error == WorkError::Oom)
        reply_err(op.sink(), "ERR out of memory");
    else if (error == WorkError::InsertFailed)
        reply_err(op.sink(), "ERR keyspace insert failed");
    else if (error == WorkError::GeoMember)
        reply_err(op.sink(), "ERR could not decode requested zset member");
    else if (error == WorkError::LogClosed && command_server())
        command_server()->aof().reply_write_error(op);
    else
        reply_err(op.sink(), "ERR internal cross-shard value error");
}

WorkError merge_hll_image(const ObjectImage& image, std::array<uint8_t, hll::kRegisters>& maximum,
                          bool& any_dense, hll::SparseChanges* changes = nullptr) {
    if (!image.present) return WorkError::None;
    if (image.type != Type::String) return WorkError::WrongType;
    if (static_cast<Enc>(image.encoding) == Enc::Int ||
        static_cast<Enc>(image.encoding) == Enc::Compact)
        return WorkError::BadHll;
    const Slice value(reinterpret_cast<const char*>(image.payload.data()),
                      static_cast<uint32_t>(image.payload.size()));
    if (!hll::header_valid(value)) return WorkError::BadHll;
    any_dense |= hll::is_dense(value);
    return hll::merge_registers(value, maximum, changes) ? WorkError::None : WorkError::CorruptHll;
}

void finish_pfcount(ScatterState& state) {
    WorkError error;
    if (first_error(state, error)) {
        state.final_reply = FinalReply::Work;
        state.final_error = error;
        return;
    }
    std::array<uint8_t, hll::kRegisters> maximum{};
    bool any_dense = false;
    for (uint32_t i = 0; i < state.key_count; i++) {
        error = merge_hll_image(state.images[i], maximum, any_dense);
        if (error != WorkError::None) {
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            return;
        }
    }
    state.final_reply = FinalReply::Integer;
    state.final_integer = static_cast<long long>(hll::count_registers(maximum));
}

// Runs on the executor that closed the group, with acquire-ordered visibility of both images.
// Non-trivial CPU here follows the established precedent (SORT sorts, BITOP walks every byte,
// PFCOUNT merges 16384 registers); the reply itself is still emitted on IO.
void finish_lcs(ScatterState& state) {
    WorkError error;
    if (first_error(state, error)) {
        state.final_reply = FinalReply::Work;
        state.final_error = error;
        return;
    }
    ResultHeap* result = ensure_result(state);
    if (!result) {
        state.final_reply = FinalReply::Work;
        state.final_error = WorkError::Oom;
        return;
    }

    // A non-string key is not a WRONGTYPE here: redis has a dedicated message for LCS.
    for (uint32_t i = 0; i < 2; i++)
        if (state.images[i].present && state.images[i].type != Type::String) {
            result->bulk = "ERR The specified keys must contain string values";
            state.final_reply = FinalReply::LcsError;
            return;
        }

    if (const char* wrong = state.lcs_options.error()) {
        result->bulk = wrong;
        state.final_reply = FinalReply::LcsError;
        return;
    }

    std::string a, b;
    if (!decode_string_image(state.images[0], a, error) ||
        !decode_string_image(state.images[1], b, error)) {
        state.final_reply = FinalReply::Work;
        state.final_error = error;
        return;
    }
    const char* message = nullptr;
    try {
        run_to_end(slices::LcsCell, lcs_compute(a, b, state.lcs_options, result->lcs, message));
    } catch (const std::bad_alloc&) {
        message = "ERR out of memory";
    }
    if (message) {
        result->bulk = message;
        state.final_reply = FinalReply::LcsError;
        return;
    }
    state.final_reply = FinalReply::Lcs;
}

bool compute_pfmerge(ScatterState& state) {
    std::array<uint8_t, hll::kRegisters> maximum{};
    hll::SparseChanges changes;
    bool any_dense = false;
    for (uint32_t i = 0; i < state.key_count; i++) {
        const WorkError error =
            merge_hll_image(state.images[i], maximum, any_dense, i && !any_dense ? &changes : nullptr);
        if (error != WorkError::None) {
            state.final_reply = FinalReply::Work;
            state.final_error = error;
            return false;
        }
    }

    ObjectImage& destination = state.images[0];
    try {
        if (!hll::merge_result(destination.payload, maximum, any_dense, changes)) {
            state.final_reply = FinalReply::Work;
            state.final_error = WorkError::CorruptHll;
            return false;
        }
        ObjectImage& apply = state.apply[0];
        apply = ObjectImage{};
        apply.present = true;
        apply.type = Type::String;
        apply.encoding = static_cast<uint8_t>(Enc::Extern);
        apply.expire_at_ms = destination.present ? destination.expire_at_ms : -1;
        apply.reserve_ttl_slot = destination.present && destination.reserve_ttl_slot;
        // Gather has joined. Later observers use only the old image's metadata.
        apply.payload = std::move(destination.payload);
    } catch (const std::bad_alloc&) {
        state.final_reply = FinalReply::Work;
        state.final_error = WorkError::Oom;
        return false;
    }
    return true;
}

// True means phase one is terminal. False means hop2[] is complete and ready for one all-or-none
// capacity preflight/publication.
bool finish_phase1(ScatterState& state, Op& op) {
    WorkError error;
    if (first_error(state, error)) {
        state.final_reply = FinalReply::Work;
        state.final_error = error;
        return true;
    }

    if (state.atomic_write) {
        if (state.kind == Kind::Msetnx) {
            for (uint32_t i = 0; i < state.key_count; i++)
                if (state.values[i].kind != ValueKind::Nil) {
                    state.final_reply = FinalReply::Integer;
                    state.final_integer = 0;
                    return true;
                }
            state.final_integer = 1;
        }
        state.hop2_count = state.key_count;
        for (uint32_t i = 0; i < state.key_count; i++) state.hop2[i] = i;
        return false;
    }

    switch (state.kind) {
        case Kind::RandomKey:
            return !randomkey_next(state);
        case Kind::Pfmerge:
            if (!compute_pfmerge(state)) return true;
            state.hop2[0] = 0;
            state.hop2_count = 1;
            return false;
        case Kind::Msetnx:
            for (uint32_t i = 0; i < state.key_count; i++)
                if (state.values[i].kind != ValueKind::Nil) {
                    state.final_reply = FinalReply::Integer;
                    state.final_integer = 0;
                    return true;
                }
            state.final_integer = 1;
            state.hop2_count = state.key_count;
            for (uint32_t i = 0; i < state.key_count; i++) state.hop2[i] = i;
            return false;
        case Kind::Rename:
        case Kind::Renamenx: {
            const ObjectImage& source = state.images[0];
            if (!source.present) {
                state.final_reply =
                    op.cmd_name().eq_icase("move") ? FinalReply::Integer : FinalReply::NoSuchKey;
                state.final_integer = 0;
                return true;
            }
            if (same_key(op)) {
                state.final_reply =
                    state.kind == Kind::Rename ? FinalReply::Ok : FinalReply::Integer;
                state.final_integer = 0;
                return true;
            }
            if (state.kind == Kind::Renamenx && !state.atomic_apply && state.images[1].present) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 0;
                return true;
            }
            try {
                state.apply[1] = source;
                state.apply[0] = ObjectImage{};
            } catch (const std::bad_alloc&) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            // Hop two may erase the source before this install; never refuse it for memory.
            state.apply[1].mover_install = true;
            state.final_integer = state.kind == Kind::Renamenx ? 1 : -1;
            state.hop2[0] = 1;
            state.hop2[1] = 0;
            state.hop2_count = 2;
            return false;
        }
        case Kind::Copy:
            if (same_key(op)) {
                state.final_reply = FinalReply::SameObject;
                return true;
            }
            if (!state.images[0].present ||
                (!state.atomic_apply && state.images[1].present && !state.copy_replace)) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 0;
                return true;
            }
            try {
                state.apply[1] = state.images[0];
                // COPY creates a new destination lifetime. A live TTL allocates its own slot;
                // a source that was merely PERSISTed does not donate its historical reservation.
                state.apply[1].reserve_ttl_slot = false;
            } catch (const std::bad_alloc&) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            state.final_integer = 1;
            state.hop2[0] = 1;
            state.hop2_count = 1;
            return false;
        case Kind::Smove: {
            const ObjectImage& source = state.images[0];
            const ObjectImage& dest = state.images[1];
            if (!source.present) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 0;
                return true;
            }
            if (!image_type(source, Type::Set) || !image_type(dest, Type::Set)) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::WrongType;
                return true;
            }
            if (!state.atomic_apply) {
                if (state.final_integer == 0) {
                    state.final_reply = FinalReply::Integer;
                    return true;
                }
                if (same_key(op)) {
                    state.final_reply = FinalReply::Integer;
                    state.final_integer = 1;
                    return true;
                }
                state.final_integer = 1;
                state.hop2[0] = 0;
                state.hop2[1] = 1;
                state.hop2_count = 2;
                return false;
            }
            std::vector<std::string> src, dst;
            if ((!source.expanded && !decode_elements(source, src)) ||
                (dest.present && !dest.expanded && !decode_elements(dest, dst))) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            const Slice member = op.arg(3);
            if (!(source.expanded ? source.member_present : contains(src, member))) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 0;
                return true;
            }
            if (same_key(op)) {
                state.final_reply = FinalReply::Integer;
                state.final_integer = 1;
                return true;
            }
            const bool add_destination =
                !(dest.expanded ? dest.member_present : contains(dst, member));
            try {
                if (!source.expanded) erase_member(src, member);
                if (add_destination && !dest.expanded) dst.emplace_back(member.p, member.n);
            } catch (const std::bad_alloc&) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            if (source.expanded) {
                state.apply[0].present = source.entries > 1;
                state.apply[0].entries = source.entries - 1;
                state.apply[0].type = Type::Set;
            } else if (src.empty())
                state.apply[0] = ObjectImage{};
            else if (!encode_elements(src, state.apply[0], Type::Set, source.expire_at_ms,
                                      source.reserve_ttl_slot)) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            if (dest.expanded && add_destination) {
                state.apply[1].present = true;
                state.apply[1].entries = dest.entries + 1;
                state.apply[1].type = Type::Set;
            } else if (add_destination && !encode_elements(dst, state.apply[1], Type::Set,
                                                           dest.present ? dest.expire_at_ms : -1,
                                                           dest.present && dest.reserve_ttl_slot)) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            state.final_integer = 1;
            state.hop2[0] = 0;
            state.hop2[1] = 1;
            state.hop2_count = add_destination ? 2 : 1;
            return false;
        }
        case Kind::Lmove:
        case Kind::Rpoplpush: {
            const ObjectImage& source = state.images[0];
            const ObjectImage& dest = state.images[1];
            if (!source.present) {
                state.final_reply = FinalReply::Nil;
                return true;
            }
            if (!image_type(source, Type::List) || !image_type(dest, Type::List)) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::WrongType;
                return true;
            }
            if (!state.atomic_apply) {
                if (!source.entries) {
                    state.final_reply = FinalReply::Nil;
                    return true;
                }
                if (!state.result) {
                    state.final_reply = FinalReply::Work;
                    state.final_error = WorkError::Oom;
                    return true;
                }
                state.hop2[0] = 0;
                state.hop2[1] = 1;
                state.hop2_count = 2;
                return false;
            }
            std::vector<std::string> src, dst;
            const bool edge_source = source.expanded && !same_key(op);
            const bool edge_dest = dest.expanded && !same_key(op);
            if ((!edge_source && !decode_elements(source, src)) ||
                (!edge_dest && dest.present && !decode_elements(dest, dst))) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            if (!edge_source && src.empty()) {
                state.final_reply = FinalReply::Nil;
                return true;
            }
            ResultHeap* result_heap = ensure_result(state);
            if (!result_heap) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            try {
                if (!edge_source) {
                    result_heap->bulk = state.from_left ? src.front() : src.back();
                    if (state.from_left)
                        src.erase(src.begin());
                    else
                        src.pop_back();
                }
                if (same_key(op)) {
                    if (state.to_left)
                        src.insert(src.begin(), result_heap->bulk);
                    else
                        src.push_back(result_heap->bulk);
                    if (!encode_elements(src, state.apply[0], Type::List, source.expire_at_ms,
                                         source.reserve_ttl_slot))
                        throw std::bad_alloc();
                    state.hop2[0] = 0;
                    state.hop2_count = 1;
                } else {
                    if (!edge_dest) {
                        if (state.to_left)
                            dst.insert(dst.begin(), result_heap->bulk);
                        else
                            dst.push_back(result_heap->bulk);
                    }
                    if (edge_source) {
                        state.apply[0].present = source.entries > 1;
                        state.apply[0].type = Type::List;
                        state.apply[0].entries = source.entries - 1;
                    } else if (src.empty())
                        state.apply[0] = ObjectImage{};
                    else if (!encode_elements(src, state.apply[0], Type::List, source.expire_at_ms,
                                              source.reserve_ttl_slot))
                        throw std::bad_alloc();
                    if (edge_dest) {
                        state.apply[1].present = true;
                        state.apply[1].type = Type::List;
                        state.apply[1].entries = dest.entries + 1;
                    } else if (!encode_elements(dst, state.apply[1], Type::List,
                                                dest.present ? dest.expire_at_ms : -1,
                                                dest.present && dest.reserve_ttl_slot))
                        throw std::bad_alloc();
                    state.hop2[0] = 0;
                    state.hop2[1] = 1;
                    state.hop2_count = 2;
                }
            } catch (const std::bad_alloc&) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            return false;
        }
        case Kind::Bitop:
            if (!compute_bitop(state.images, 1, state.key_count - 1, op.arg(1), state.apply[0],
                               state.final_integer, state.final_error)) {
                state.final_reply = FinalReply::Work;
                return true;
            }
            state.hop2[0] = 0;
            state.hop2_count = 1;
            return false;
        case Kind::Lmpop:
        case Kind::Zmpop: {
            const Type wanted = state.kind == Kind::Lmpop ? Type::List : Type::Zset;
            for (uint32_t i = 0; i < state.key_count; i++) {
                const ObjectImage& probe = state.images[i];
                if (!probe.present) continue;
                if (probe.type != wanted) {
                    state.final_reply = FinalReply::Work;
                    state.final_error = WorkError::WrongType;
                    return true;
                }
                if (!probe.entries) continue;
                if (!ensure_result(state)) {
                    state.final_reply = FinalReply::Work;
                    state.final_error = WorkError::Oom;
                    return true;
                }
                state.selected = i;
                state.hop2[0] = i;
                state.hop2_count = 1;
                return false;
            }
            state.final_reply = FinalReply::NullArray;
            return true;
        }
        case Kind::Zrangestore: {
            const ObjectImage& source = state.images[1];
            if (source.present && source.type != Type::Zset) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::WrongType;
                return true;
            }
            std::vector<ZImageItem> input, selected;
            if (source.present && !decode_zset_image(source, input)) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            if (!select_zrange(input, state.range_options, state.range_spec, source.expanded,
                               selected)) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            if (selected.empty())
                state.apply[0] = ObjectImage{};
            else if (!encode_zset_image(selected, state.apply[0])) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            state.final_integer = static_cast<long long>(selected.size());
            state.hop2[0] = 0;
            state.hop2_count = 1;
            return false;
        }
        case Kind::Geosearchstore:
        case Kind::Georadius:
        case Kind::Georadiusbymember: {
            if (!state.geo_store) {
                state.final_reply = FinalReply::Internal;
                return true;
            }
            const ObjectImage& source = state.images[1];
            if (source.present && source.type != Type::Zset) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::WrongType;
                return true;
            }
            std::vector<ZImageItem> decoded;
            if (source.present && !decode_zset_image(source, decoded)) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            std::vector<ZsetEntry> input, output;
            try {
                input.reserve(decoded.size());
                for (ZImageItem& item : decoded)
                    input.push_back({std::move(item.member), item.score});
            } catch (const std::bad_alloc&) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            const GeoBuildResult built = geo_build_store(op, input, output);
            if (built == GeoBuildResult::Invalid) {
                state.final_reply = FinalReply::Prepared;
                return true;
            }
            if (built != GeoBuildResult::Ok) {
                state.final_reply = FinalReply::Work;
                state.final_error =
                    built == GeoBuildResult::MissingMember ? WorkError::GeoMember : WorkError::Oom;
                return true;
            }
            std::vector<ZImageItem> encoded;
            try {
                encoded.reserve(output.size());
                for (ZsetEntry& item : output)
                    encoded.push_back({std::move(item.member), item.score});
            } catch (const std::bad_alloc&) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            if (encoded.empty())
                state.apply[0] = ObjectImage{};
            else if (!encode_zset_image(encoded, state.apply[0])) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            state.apply[0].preserve_eviction_meta = true;
            state.final_integer = static_cast<long long>(encoded.size());
            state.hop2[0] = 0;
            state.hop2_count = 1;
            return false;
        }
        case Kind::Sort: {
            ResultHeap* result = ensure_result(state);
            if (!result) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            bool conversion_error = state.sort_conversion_error;
            if (!state.sort_general_done) {
                // Non-store SORT has ONE key at index 0; only the STORE form puts the destination
                // at 0 and the source at 1. This arm historically ran only for STORE (localfast
                // covered every single-key group), so the store-shaped indexing and the
                // unconditional hop-2 below sat unexercised until atomic tracking started routing
                // same-owner groups here.
                //
                // A dereferencing BY/GET form lands here only after its owner-grouped gather has
                // already populated state.result and set sort_general_done.
                const ObjectImage& source = state.images[state.sort_options.store ? 1 : 0];
                const WorkError error =
                    sort_image(source, op, state.sort_options, nullptr, result->members,
                               result->present, conversion_error);
                if (error != WorkError::None) {
                    state.final_reply = FinalReply::Work;
                    state.final_error = error;
                    return true;
                }
            }
            if (conversion_error) {
                state.final_reply = FinalReply::SortConversion;
                return true;
            }
            if (!state.sort_options.store) {
                state.final_reply = FinalReply::Array;
                return true;
            }
            if (result->members.empty())
                state.apply[0] = ObjectImage{};
            else if (!sort_encode_store(result->members, result->present, state.apply[0])) {
                state.final_reply = FinalReply::Work;
                state.final_error = WorkError::Oom;
                return true;
            }
            state.final_integer = static_cast<long long>(result->members.size());
            state.hop2[0] = 0;
            state.hop2_count = 1;
            return false;
        }
        default:
            if (is_any_zsetop(state.kind)) {
                if (!compute_zsetop(state)) return true;
                if (state.kind == Kind::Zintercard) {
                    state.final_reply = FinalReply::Integer;
                    return true;
                }
                if (is_plain_zsetop(state.kind)) {
                    state.final_reply = FinalReply::Array;
                    return true;
                }
                std::vector<ZImageItem> output;
                try {
                    output.reserve(state.result->members.size());
                    for (size_t i = 0; i < state.result->members.size(); i++) {
                        output.push_back({state.result->members[i], state.result->scores[i]});
                    }
                } catch (const std::bad_alloc&) {
                    state.final_reply = FinalReply::Work;
                    state.final_error = WorkError::Oom;
                    return true;
                }
                if (output.empty())
                    state.apply[0] = ObjectImage{};
                else if (!encode_zset_image(output, state.apply[0])) {
                    state.final_reply = FinalReply::Work;
                    state.final_error = WorkError::Oom;
                    return true;
                }
                state.final_integer = static_cast<long long>(output.size());
                state.hop2[0] = 0;
                state.hop2_count = 1;
                return false;
            }
            if (is_plain_setop(state.kind) || state.kind == Kind::Sintercard ||
                is_store_setop(state.kind)) {
                if (!compute_setop(state)) return true;
                if (state.kind == Kind::Sintercard) {
                    state.final_reply = FinalReply::Integer;
                    return true;
                }
                if (is_plain_setop(state.kind)) {
                    state.final_reply = FinalReply::Array;
                    return true;
                }
                if (state.result->members.empty())
                    state.apply[0] = ObjectImage{};
                else if (!encode_elements(state.result->members, state.apply[0], Type::Set, -1)) {
                    state.final_reply = FinalReply::Work;
                    state.final_error = WorkError::Oom;
                    return true;
                }
                state.final_integer = static_cast<long long>(state.result->members.size());
                state.hop2[0] = 0;
                state.hop2_count = 1;
                return false;
            }
            state.final_reply = FinalReply::Internal;
            return true;
    }
}

bool finish_phase2(ScatterState& state) {
    WorkError error;
    if (first_error(state, error)) {
        if (state.atomic_apply) state.aborted.store(true, std::memory_order_release);
        state.final_reply = FinalReply::Work;
        state.final_error = error;
        return false;
    }
    if (state.atomic_direct && state.final_reply != FinalReply::None) return false;
    bool commit_ready = false;
    if (state.atomic_apply) {
        if (state.conditional_failed.load(std::memory_order_acquire)) {
            state.final_reply = FinalReply::Integer;
            state.final_integer = 0;
            return false;
        }
        if (state.aborted.load(std::memory_order_acquire)) {
            state.final_reply = FinalReply::Internal;
            return false;
        }
        commit_ready = !state.multi_child;
    }
    switch (state.kind) {
        case Kind::Msetnx:
            state.final_reply = FinalReply::Integer;
            state.final_integer = 1;
            break;
        case Kind::Rename:
            state.final_reply = FinalReply::Ok;
            break;
        case Kind::Renamenx:
        case Kind::Copy:
        case Kind::Smove:
        case Kind::Sinterstore:
        case Kind::Sunionstore:
        case Kind::Sdiffstore:
        case Kind::Zunionstore:
        case Kind::Zinterstore:
        case Kind::Zdiffstore:
            state.final_reply = FinalReply::Integer;
            break;
        case Kind::Bitop:
            state.final_reply = FinalReply::Integer;
            break;
        case Kind::Pfmerge:
            state.final_reply = FinalReply::Ok;
            break;
        case Kind::Lmove:
        case Kind::Rpoplpush:
            state.final_reply =
                !state.atomic_apply && state.direct_ready.load(std::memory_order_acquire) == 2
                    ? FinalReply::Nil
                    : FinalReply::Bulk;
            break;
        case Kind::Lmpop:
            state.final_reply = state.result && !state.result->members.empty()
                                    ? FinalReply::Lmpop
                                    : FinalReply::NullArray;
            break;
        case Kind::Zmpop:
            state.final_reply = state.result && !state.result->members.empty()
                                    ? FinalReply::Zmpop
                                    : FinalReply::NullArray;
            break;
        case Kind::Zrangestore:
        case Kind::Geosearchstore:
        case Kind::Georadius:
        case Kind::Georadiusbymember:
        case Kind::Sort:
            state.final_reply = FinalReply::Integer;
            break;
        default:
            state.final_reply = FinalReply::Internal;
            break;
    }
    return commit_ready;
}

void assemble_mget(Client& client, Op& op, ScatterState& state, void* release_ctx,
                   void (*release_fn)(void*, int32_t, const char*), void (*suppressed_fn)(void*)) {
    collect_mget(state);
    // A suppressed public reply owes no bytes. The ordinary scatter
    // teardown returns every loan that was never moved into the queue.
    if (release_fn && op.reply_skip()) return;
    // MULTI assembles child replies on an executor, where no IO->owner release callback is
    // available. Copy a TLS child into its Op and leave the borrow descriptors in ScatterState;
    // multi_retire_entry returns them from the owning IO before destroying the state.
    if (client.is_tls() && !release_fn) {
        reply_array_header(op.sink(), state.key_count);
        for (uint32_t i = 0; i < state.key_count; i++) {
            const ValueSlot& slot = state.values[i];
            if (slot.kind == ValueKind::Nil)
                reply_null(op.sink(), op.resp3());
            else if (slot.kind == ValueKind::Inline)
                reply_bulk(op.sink(), Slice(slot.small, slot.len));
            else
                reply_bulk(op.sink(), Slice(slot.ptr, slot.len));
        }
        return;
    }
    // The scan for a loan also sizes a fully copied reply. Reserve its
    // exact wire length once through the ordinary sink, including any hard
    // limit. No intermediate spill grows or copies a partial array.
    auto digits = [](uint32_t n) {
        size_t d = 1;
        while (n >= 10) {
            ++d;
            n /= 10;
        }
        return d;
    };
    const bool resp3 = op.resp3();
    size_t bytes = 3 + digits(state.key_count);
    uint32_t run_end = 0;
    for (; run_end < state.key_count; ++run_end) {
        const auto& slot = state.values[run_end];
        if (slot.kind == ValueKind::Borrow) break;
        const size_t n =
            slot.kind == ValueKind::Nil ? (resp3 ? 3 : 5) : digits(slot.len) + 5 + slot.len;
        if (__builtin_add_overflow(bytes, n, &bytes)) {
            op.fail_reply();
            return;
        }
    }
    if (run_end == state.key_count) {
        auto sink = op.sink();
        char* start = sink.reserve(bytes);
        if (!start) return;
        char* out = start;
        auto header = [&](char type, uint32_t n) {
            *out++ = type;
            out += u32_to_dec_direct(out, n);
            *out++ = '\r';
            *out++ = '\n';
        };
        header('*', state.key_count);
        for (uint32_t i = 0; i < state.key_count; ++i) {
            const auto& slot = state.values[i];
            if (slot.kind == ValueKind::Nil) {
                if (resp3) {
                    std::memcpy(out, "_\r\n", 3);
                    out += 3;
                } else {
                    std::memcpy(out, "$-1\r\n", 5);
                    out += 5;
                }
                continue;
            }
            header('$', slot.len);
            bytes_copy(out, slot.kind == ValueKind::Inline ? slot.small : slot.ptr, slot.len);
            out += slot.len;
            *out++ = '\r';
            *out++ = '\n';
        }
        if (out != start + bytes) std::abort();
        sink.advance(bytes);
        return;
    }

    client.seal_fill_segment();
    // NO CODED REPLIES FOR THE REST OF THIS OP. flush_bytes below hands bytes to the connection
    // and then EMPTIES the sink, mid-op. A coded reply is only equivalent to its bytes because a
    // code is taken on an empty sink and therefore stands for the WHOLE reply; here the sink goes
    // empty again with elements already on the wire, so the very next reply_null() would code a
    // "$-1" that retire then emits ahead of everything staged after it. That desynchronises the
    // connection -- it is exactly how the MGET-with-a-hole row in tests/edgeenc.py failed.
    // Disarming for the remainder of the op keeps this whole assembly on the byte path it has
    // always used; it runs once per borrowed MGET, not per reply.
    op.reply_code_ok_ = 0;
    op_materialise_code(op);  // anything already coded becomes bytes, in place, in order
    auto flush_bytes = [&](uint32_t loans) {
        client.append_loan_header(op, loans);
        op.reply_staged();
    };
    reply_array_header(op.sink(), state.key_count);
    for (uint32_t i = 0; i < state.key_count; i++) {
        ValueSlot& slot = state.values[i];
        if (slot.kind == ValueKind::Nil)
            reply_null(op.sink(), op.resp3());
        else if (slot.kind == ValueKind::Inline || slot.kind == ValueKind::Owned)
            reply_bulk(op.sink(),
                       Slice(slot.kind == ValueKind::Inline ? slot.small : slot.ptr, slot.len));
        else {
            // Reserve only for this contiguous run. A copied bulk may need
            // its own block, so reserving for all loans at every gap is quadratic.
            if (i >= run_end) {
                run_end = i + 1;
                while (run_end < state.key_count && state.values[run_end].kind == ValueKind::Borrow)
                    ++run_end;
            }
            reply_bulk_header(op.sink(), slot.len);
            flush_bytes(run_end - i);
            if (client.is_tls()) {
                client.append_buf_segment(slot.ptr, slot.len);
                if (release_fn) release_fn(release_ctx, slot.shard, slot.ptr);
                if (suppressed_fn) suppressed_fn(release_ctx);
            } else if (!client.append_borrow_segment(slot.ptr, slot.len, slot.shard)) {
                // No ownership transfer. xshard_retire returns every remaining Borrow.
                return;
            }
            client.append_loan_crlf();
            // Ownership moved to the connection queue. Arena teardown must not return it again.
            slot.kind = ValueKind::Nil;
        }
    }
}

void assemble_final(Client& client, Op& op, ScatterState& state, void* release_ctx,
                    void (*release_fn)(void*, int32_t, const char*), void (*suppressed_fn)(void*)) {
    // The coordinator ran the original EVAL/FCALL handler, so its RESP (including a runtime error
    // after retained effects) is already complete. Engine refusals replace that buffer before
    // reaching retirement. Generic status bytes are the script read/write set, not WorkError.
    if (state.kind == Kind::Script) return;
    if (state.atomic_pop && !state.multi_child)  // where the next one begins (xshard_prepare)
        client.set_pop_from(state.selected >= state.key_count ? Client::PopFrom::Nowhere
                            : state.keys[state.selected].shard == state.keys[0].shard
                                ? Client::PopFrom::First
                                : Client::PopFrom::Later);
    if (state.final_reply != FinalReply::None) {
        switch (state.final_reply) {
            case FinalReply::Ok:
                reply_ok(op.sink());
                break;
            case FinalReply::Lcs:
                lcs_reply(op, state.lcs_options, state.result->lcs);
                break;
            case FinalReply::LcsError:
                reply_err(op.sink(), state.result->bulk.c_str());
                break;
            case FinalReply::Integer:
                reply_int(op.sink(), state.final_integer);
                break;
            case FinalReply::Nil:
                reply_null(op.sink(), op.resp3());
                break;
            case FinalReply::NullArray:
                reply_null_array(op.sink(), op.resp3());
                break;
            case FinalReply::Bulk:
                reply_bulk(op.sink(), Slice(state.result->bulk.data(),
                                            static_cast<uint32_t>(state.result->bulk.size())));
                break;
            case FinalReply::Array:
                // SORT's GET projection is the one Array result whose rows can be RESP nulls.
                if (state.kind == Kind::Sort) {
                    sort_reply_rows(op, state.result->members, state.result->present);
                    break;
                }
                if (is_plain_setop(state.kind))
                    reply_set_header(op.sink(), state.result->members.size(), op.resp3());
                else if (is_plain_zsetop(state.kind))
                    reply_array_header(op.sink(),
                                       state.result->members.size() *
                                           (state.zset_withscores && !op.resp3() ? 2 : 1));
                else
                    reply_array_header(op.sink(), state.result->members.size());
                for (size_t i = 0; i < state.result->members.size(); i++) {
                    const std::string& member = state.result->members[i];
                    if (is_plain_zsetop(state.kind) && state.zset_withscores && op.resp3())
                        reply_array_header(op.sink(), 2);
                    reply_bulk(op.sink(),
                               Slice(member.data(), static_cast<uint32_t>(member.size())));
                    if (is_plain_zsetop(state.kind) && state.zset_withscores)
                        reply_double(op.sink(), state.result->scores[i], op.resp3());
                }
                break;
            case FinalReply::Lmpop:
                reply_array_header(op.sink(), 2);
                reply_bulk(op.sink(), op.arg(state.keys[state.selected].arg));
                if (state.pop_reply_shape == PopReplyShape::ListPair) {
                    const std::string& member = state.result->members.front();
                    reply_bulk(op.sink(),
                               Slice(member.data(), static_cast<uint32_t>(member.size())));
                } else {
                    reply_array_header(op.sink(), state.result->members.size());
                    for (const std::string& member : state.result->members)
                        reply_bulk(op.sink(),
                                   Slice(member.data(), static_cast<uint32_t>(member.size())));
                }
                break;
            case FinalReply::Zmpop:
                reply_array_header(op.sink(),
                                   state.pop_reply_shape == PopReplyShape::ZsetTriple ? 3 : 2);
                reply_bulk(op.sink(), op.arg(state.keys[state.selected].arg));
                if (state.pop_reply_shape != PopReplyShape::ZsetTriple)
                    reply_array_header(op.sink(), state.result->members.size());
                for (size_t i = 0; i < state.result->members.size(); i++) {
                    if (state.pop_reply_shape != PopReplyShape::ZsetTriple)
                        reply_array_header(op.sink(), 2);
                    const std::string& member = state.result->members[i];
                    reply_bulk(op.sink(),
                               Slice(member.data(), static_cast<uint32_t>(member.size())));
                    reply_double(op.sink(), state.result->scores[i], op.resp3());
                }
                break;
            case FinalReply::SortConversion:
                reply_sort_conversion(op);
                break;
            case FinalReply::Work:
                reply_work_error(op, state.final_error);
                break;
            case FinalReply::NoSuchKey:
                reply_err(op.sink(), "ERR no such key");
                break;
            case FinalReply::SameObject:
                reply_err(op.sink(), "ERR source and destination objects are the same");
                break;
            case FinalReply::QueueFull:
                reply_err(op.sink(), "ERR cross-shard second hop queue is full");
                break;
            case FinalReply::Internal:
                reply_err(op.sink(), "ERR internal cross-shard completion error");
                break;
            case FinalReply::Prepared:  // GEO parser already emitted its error after source lookup.
            case FinalReply::None:
                break;
        }
        return;
    }

    WorkError error;
    if (first_error(state, error)) {
        if (state.kind == Kind::DebugLoadAof)
            reply_err(op.sink(), "ERR Error trying to load the AOF files, check server logs.");
        else if (state.kind == Kind::DebugReload)
            reply_err(op.sink(), "ERR Error trying to load the RDB dump, check server logs.");
        else
            reply_work_error(op, error);
        return;
    }
    switch (state.kind) {
        case Kind::AllShards:
            if (!command_config_apply_reply(op)) reply_ok(op.sink());
            break;
        case Kind::DebugReload:
        case Kind::DebugLoadAof:
            reply_ok(op.sink());
            break;
        case Kind::DebugBorrowCount:
        case Kind::DbsizeExact:
            reply_int(op.sink(),
                      static_cast<long long>(state.exact_sum.load(std::memory_order_relaxed)));
            break;
        case Kind::Mget:
            assemble_mget(client, op, state, release_ctx, release_fn, suppressed_fn);
            break;
        case Kind::Xread: {
            // Stream payloads are copied images, never zc borrows, so the TLS release plumbing
            // that Mget threads through does not apply here.
            uint32_t ready = 0;
            for (uint32_t i = 0; i < state.key_count; i++) ready += state.images[i].present;
            if (!ready) {
                reply_null_array(op.sink(), op.resp3());
                break;
            }
            if (op.resp3())
                reply_map_header(op.sink(), ready, true);
            else
                reply_array_header(op.sink(), ready);
            for (uint32_t i = 0; i < state.key_count; i++) {
                if (!state.images[i].present) continue;
                if (!stream_reply_xread_payload(op, op.arg(state.keys[i].arg),
                                                state.images[i].payload)) {
                    reply_err(op.sink(), "ERR corrupt stream encoding");
                    return;
                }
            }
            break;
        }
        case Kind::Mset:
            reply_ok(op.sink());
            break;
        case Kind::Del:
        case Kind::Unlink:
        case Kind::Exists:
        case Kind::Touch: {
            uint64_t count = 0;
            for (uint32_t i = 0; i < state.key_count; i++) count += state.status[i] != 0;
            reply_int(op.sink(), static_cast<long long>(count));
            break;
        }
        case Kind::Swapdb:
            reply_ok(op.sink());
            break;
        case Kind::DatabaseInfo: {
            DatabaseStatsTable stats{};
            for (uint32_t i = 0; i < state.nsub; ++i)
                if (state.groups[i].aux)
                    for (unsigned db = 0; db < stats.size(); ++db) {
                        const auto& row = (*state.groups[i].aux->database_stats)[db];
                        stats[db].keys += row.keys;
                        stats[db].expires += row.expires;
                        stats[db].ttl += row.ttl;
                        stats[db].subexpiry += row.subexpiry;
                    }
            command_info_with_databases(*state.server, op, stats);
            break;
        }
        case Kind::RandomKey: {
            uint64_t count = 0;
            for (uint32_t i = 0; i < state.nsub; ++i)
                if (state.groups[i].aux) count += state.groups[i].aux->randomkey.seen;
            if (!count) {
                reply_null(op.sink(), op.resp3());
                break;
            }
            uint64_t selected = multidb_random(count);
            for (uint32_t i = 0; i < state.nsub; ++i)
                if (state.groups[i].aux) {
                    const auto& sample = state.groups[i].aux->randomkey;
                    if (selected < sample.seen) {
                        reply_bulk(op.sink(), Slice(sample.key));
                        break;
                    }
                    selected -= sample.seen;
                }
            break;
        }
        case Kind::Keys: {
            uint64_t count = 0;
            for (uint32_t i = 0; i < state.nsub; i++)
                if (state.groups[i].aux) count += state.groups[i].aux->keys_result.size();
            reply_array_header(op.sink(), count);
            for (uint32_t i = 0; i < state.nsub; i++)
                if (state.groups[i].aux)
                    for (const std::string& key : state.groups[i].aux->keys_result)
                        reply_bulk(op.sink(), Slice(key.data(), static_cast<uint32_t>(key.size())));
            break;
        }
        default:
            reply_err(op.sink(), "ERR internal cross-shard completion error");
            break;
    }
}

}  // namespace

#include "long_reads.inc"

namespace {
// Command handlers have no ring argument. Bind it only for the duration of the
// outer logged command. An EXEC or Lua child must never decide a second group.
struct LocalLogScope {
    Op& op;
    AofOwnerContext& context;
    LocalLogScope* previous;
    static thread_local LocalLogScope* current;

    LocalLogScope(Op& op, AofOwnerContext& context) : op(op), context(context), previous(current) {
        current = this;
    }
    ~LocalLogScope() { current = previous; }
    static AofOwnerContext* for_op(const Op& op) {
        return current && &current->op == &op ? &current->context : nullptr;
    }
};
thread_local constinit LocalLogScope* LocalLogScope::current = nullptr;
}  // namespace

// A handler reports each change of the data itself (log_record_effect), in its armed specialization: the
// one that also tells WATCH and the subscribers. What has reported nothing has changed nothing: a member
// that was there, a key that was not, a condition that did not hold, an empty result where nothing was, an
// error. Rows without such a specialization are taken to have changed their keys. So is PFMERGE, as in Redis,
// and what journals by itself before it changes anything (LocalBatch, xshard_aof_emit_local).
static bool local_journals(Kind kind) {
    return kind == Kind::Mset || kind == Kind::Msetnx || kind == Kind::Rename ||
           kind == Kind::Renamenx || kind == Kind::Smove || kind == Kind::Lmove ||
           kind == Kind::Rpoplpush || kind == Kind::Pfmerge;
}
bool aof_execute_handler(Shard& shard, Op& op, AofOwnerContext& context) {
    const bool local = op.local_xshard();
    const bool writes = op.spec->flags & (CmdFlags::Write | CmdFlags::SnapshotWrite);
    // SET without an option always changes its key, and most writes are that: nothing to find out.
    const bool plain_set = op.argc() == 3 && op.spec->id == g_hot_command_specs.set->id;
    bool reports = writes && !plain_set && command_reports_changes(*op.spec);
    if (local && reports && !(op.spec->flags & CmdFlags::ScriptRoute)) {
        Kind kind;
        reports = classify(op, kind) && !local_journals(kind);
    }
    bool changed = false;
    std::optional<LocalLogScope> journal;
    if (local) journal.emplace(op, context);
    LogEffectScope effects(reports ? &changed : nullptr);
    if (reports || shard.has_watches())
        watch_execute_handler(shard, op);
    else
        op.spec->handler(shard, op);
    return reports ? changed : writes;
}

// The owner has the write scope and snapshot preimages on entry. Keep each
// candidate private through the last fallible reservation. Use the normal
// retirement path for physical predecessors (including borrows and QSBR).
class LocalBatch {
    struct Change {
        Slice key;
        uint64_t hash;
        uint32_t arg;
        KvObj* value = nullptr;
        bool expired = false, created = false;
    };
    FlatStore& store;
    std::vector<Change> changes;
    struct Hash {
        size_t operator()(Slice key) const { return FlatStore::hash_key(key); }
    };
    struct Equal {
        bool operator()(Slice a, Slice b) const { return a.key_eq(b); }
    };
    std::unordered_map<Slice, size_t, Hash, Equal> positions;

    bool protected_key(Slice key) const {
        if (!positions.empty()) return positions.contains(key);
        for (const auto& item : changes)
            if (item.key.key_eq(key)) return true;
        return false;
    }

    bool journal(Shard& shard, AofOwnerContext& context) {
        auto& log = shard.server()->aof();
        if (!log.recording()) return !log.failed();
        std::shared_ptr<AofGroupDecision> group;
        try {
            group = aof_create_group(log, {static_cast<uint32_t>(shard.id())}, context.client_id);
        } catch (const std::bad_alloc&) {
            log.fail("out of memory collecting local AOF group participant");
        }
        if (!group) return false;

        auto& producer = store.aof();
        if (producer.begin_group(group)) {
            bool ok = true;
            for (const auto& change : changes) {
                if (!producer.record_group_candidate(change.key, change.value)) {
                    ok = false;
                    break;
                }
            }
            if (producer.finish_group() && ok && producer.commit_local_group(group, context))
                return true;
        }
#if TOMO_STRICT_BUILD
        aof_abort_prepared(log, group, *context.ring);
#else
        aof_abort_group(group);
#endif
        return false;
    }

    WorkError prepare(Shard& shard, Op& op, std::optional<FlatStore::SlotPromise>& promise) {
        uint32_t additional = 0;
        size_t debit = 0, credit = 0, displaced = 0;
        FlatStore::HeldKeys held;
        for (auto& c : changes) {
            const KvObj* old = store.find_resident(c.hash, c.key);
            c.expired = old && store.deadline_elapsed(c.hash, old, store.cached_now_ms_);
            c.created = c.value && (!old || c.expired);
            if (c.value && !old) ++additional;
            if (!store.maxmemory_enabled_) continue;
            held.add(old);
            // A resident that is lent to a reply, or that local readers may still hold, stays
            // charged past this batch (FlatStore::admit_insert): no credit for it.
            if (old && !store.lent(old))
                (store.read_local_enabled_ ? displaced : credit) += kvobj_charged_size(old);
            if (c.value && __builtin_add_overflow(debit, kvobj_size(c.value), &debit))
                return WorkError::Maxmemory;
        }
        // Hold even across eviction. The distinct list already gives the exact
        // slot debit, and replacements retire here instead of entering MVCC.
        // Calling promise.admit as well would charge both slots and values twice.
        if (!promise.emplace(store, additional)) return WorkError::InsertFailed;
        if (__builtin_add_overflow(debit, size_t(additional) * FlatStore::kSlotOverheadPerKey,
                                   &debit))
            return WorkError::Maxmemory;

        // Until the log accepts the batch, the only linked reservations
        // besides the promise are deadline registrations. Withdraw the exact
        // prefix on every failure, including a refused producer or commit slot.
        struct Deadlines {
            LocalBatch& batch;
            size_t count = 0;
            ~Deadlines() {
                while (count) batch.store.atomic_unprepare_deadline(batch.changes[--count].value);
            }
        } deadlines{*this};
        for (const auto& c : changes) {
            if (!store.atomic_prepare_deadline(c.value)) return WorkError::Oom;
            ++deadlines.count;
        }
        if (store.maxmemory_enabled_) {
            auto demand = [&](FlatStore::ViewCharge charge) {
                size_t wanted;
                return __builtin_add_overflow(store.charged_bytes(charge) - credit, debit, &wanted)
                           ? SIZE_MAX
                           : wanted;
            };
            struct Keys {
                const LocalBatch& batch;
                const FlatStore::HeldKeys& all;
                bool operator()(Slice key) const { return batch.protected_key(key); }
                const FlatStore::HeldKeys& held() const { return all; }
            };
            if (!store.admit_memory(Keys{*this, held}, demand, nullptr, displaced))
                return WorkError::Maxmemory;
        }
        if (auto* context = LocalLogScope::for_op(op); context && !journal(shard, *context))
            return WorkError::LogClosed;
        deadlines.count = 0;
        return WorkError::None;
    }

public:
    explicit LocalBatch(FlatStore& s) : store(s) {}
    ~LocalBatch() {
        for (auto& c : changes) kvobj_free(c.value);
    }
    WorkError strings(Op& op) {
        changes.reserve(op.argc() / 2);
        for (uint32_t arg = 1; arg < op.argc(); arg += 2) {
            Slice key = op.arg(arg);
            const auto [pos, added] = positions.emplace(key, changes.size());
            if (added)
                changes.push_back({key, FlatStore::hash_key(key), arg});
            else
                changes[pos->second].arg = arg;
        }
        for (auto& c : changes) {
            c.value = xshard_make_string(c.key, op.arg(c.arg + 1), -1, true, false, &store);
            if (!c.value) return WorkError::Oom;
        }
        return WorkError::None;
    }
    WorkError rotate(Slice key, KvObj* old, bool from, bool to, std::string& moved) {
        const auto status = xshard_peek_list(old, from, moved);
        if (status != XshardElementResult::Ok) return element_work_error(status);
        changes.push_back({key, FlatStore::hash_key(key), 1});
        auto& image = changes.back().value;
        if (old->encoding() == Enc::Compact) {
            image = kvobj_reheader(old, old->expire_at_ms());
        } else {
            auto next = std::make_unique<ListVal>();
            static_cast<CompactValue&>(*next) = *CollectionRef(old).external_as<ListVal>();
            image = kvobj_new_list(key, next.get(), old->expire_at_ms(), old->has_ttl_slot());
            if (image) next.release();
        }
        if (!image) return WorkError::Oom;
        image->set_eviction_meta(old->eviction_meta());
        CollectionRef list(image);
        if (from != to && list.entries() > 1) {
            if (!(from ? list.pop_front() : list.pop_back())) return WorkError::Oom;
            if (!(to ? list.prepend(Slice(moved)) : list.append(Slice(moved))))
                return WorkError::Oom;
        }
        return WorkError::None;
    }

    WorkError list_change(Shard& shard, Slice key, uint32_t arg, KvObj* old, bool left,
                          Slice text) {
        changes.push_back({key, FlatStore::hash_key(key), arg});
        if (arg == 1 && CollectionRef(old).entries() == 1) return WorkError::None;
        auto& next = changes.back().value;
        if (!xshard_list_candidate(shard, old, next) ||
            !xshard_finish_list_candidate(next, shard.type_limits().list, arg == 2, left, text))
            return WorkError::Oom;
        return WorkError::None;
    }

    WorkError set_change(Shard& shard, Slice key, uint32_t arg, KvObj* old, Slice member) {
        changes.push_back({key, FlatStore::hash_key(key), arg});
        if (arg == 1 && CollectionRef(old).entries() == 1) return WorkError::None;
        return xshard_set_candidate(shard, old, member, arg == 2, changes.back().value)
                   ? WorkError::None
                   : WorkError::Oom;
    }

    WorkError image(Shard& shard, Slice key, uint32_t arg, const ObjectImage& image) {
        changes.push_back({key, FlatStore::hash_key(key), arg});
        if (!image.present) return WorkError::None;
        auto& c = changes.back();
        const auto result = load_object_image(key, image, shard.type_limits(), c.value, store);
        if (result == SnapshotHookStatus::Oom) return WorkError::Oom;
        if (result != SnapshotHookStatus::Ok || !c.value) return WorkError::Corrupt;
        if (image.preserve_eviction_meta) geo_store_preserve_metadata(shard, key, c.hash, c.value);
        return WorkError::None;
    }

    template <bool kNotify>
    WorkError commit(Shard& shard, Op& op, int32_t suppress_del_arg = -1) {
        {
            std::optional<FlatStore::SlotPromise> promise;
            const auto result = prepare(shard, op, promise);
            if (result != WorkError::None) return result;
            // Foreign readers take the batch whole or not at all: every key's cell opens
            // before the first change and closes after the last. Nothing below allocates or returns.
            const auto hash_at = [&](uint32_t i) { return changes[i].hash; };
            const auto keys = static_cast<uint32_t>(changes.size());
            store.foreign_read_scope_open_span(keys, hash_at);
            for (auto& c : changes) {
#if TOMO_STRICT_BUILD
                FlatStore::StrictMemberMark mark(store, c.hash);
#endif
                if (!c.value) {
                    if (!store.erase_in(0, c.hash, c.key) && store.rehashing())
                        store.erase_in(1, c.hash, c.key);
                    continue;
                }
                if (store.maxmemory_enabled_) store.install_meta(c.hash, c.value);
                if (store.rehashing() && store.erase_in(1, c.hash, c.key, nullptr, c.value) &&
                    c.expired && store.expired_counter_)
                    owner_increment(*store.expired_counter_);
                if (!store.insert_into(0, c.hash, c.value, true)) std::abort();
                store.copy_new(c.hash, c.value);
                c.value = nullptr;
            }
            store.foreign_read_scope_close_span(keys, hash_at);
        }
        // Callbacks (including blocking wakeups) must see the complete decision.
        for (const auto& c : changes) {
            auto* installed = store.find_resident(c.hash, c.key);
            if constexpr (kNotify) {
                if (c.expired)
                    notify_record(shard, op, NOTIFY_EXPIRED, NotifyEventId::Expired, c.key);
                if (c.created) notify_record(shard, op, NOTIFY_NEW, NotifyEventId::New, c.key);
                if (!installed && int32_t(c.arg) != suppress_del_arg)
                    notify_record(shard, op, NOTIFY_GENERIC, NotifyEventId::Del, c.key);
            }
            if (installed) store.note_loaded_object(c.hash, installed);
        }
        return WorkError::None;
    }
};

namespace {

template <bool kNotify>
void local_apply(Shard& shard, Op& op, const std::vector<ObjectImage>& apply,
                 std::initializer_list<uint32_t> args, WorkError& error,
                 int32_t suppress_del_arg = -1) {
    // A mover that changes only its source (an existing SMOVE member or a
    // same-key rotation) uses the same pre-decision journal as a two-key move.
    if (args.size() == 1 && !(*args.begin() == 1 && LocalLogScope::for_op(op) &&
                              (op.cmd_name().eq_icase("smove") || op.cmd_name().eq_icase("lmove") ||
                               op.cmd_name().eq_icase("rpoplpush")))) {
        const auto arg = *args.begin();
        error = apply_image<kNotify>(shard, op.arg(arg), FlatStore::hash_key(op.arg(arg)),
                                     apply[arg], static_cast<int32_t>(arg) == suppress_del_arg);
        return;
    }
    try {
        LocalBatch batch(shard.store());
        for (uint32_t arg : args) {
            error = batch.image(shard, op.arg(arg), arg, apply[arg]);
            if (error != WorkError::None) return;
        }
        error = batch.commit<kNotify>(shard, op, suppress_del_arg);
    } catch (const std::bad_alloc&) {
        error = WorkError::Oom;
    }
}

}  // namespace

// Pure admission view of the same spans as routing. Never emit grammar errors
// into the live Op or retain a borrowed argument. SORT can dereference keys
// absent from argv. For option-dependent shapes parse into private scratch.
XshardKeyPlan command_scatter_keys(const Op& op) {
    Kind kind;
    if (!classify(op, kind) || kind == Kind::Script) return {};
    XshardKeyHints hints;
    if (!classify_key_count(op, kind, hints)) return {};
    if (kind == Kind::Sort || is_geo_kind(kind)) {
        Op scratch;
        scratch.spec = op.spec;
        for (uint32_t i = 0; i < op.argc(); ++i)
            if (!scratch.push_arg(op.arg(i))) return {};
        if (kind == Kind::Sort) {
            SortOptions options;
            if (!parse_sort_options(scratch, options) || options.deref) return {};
            hints.store = options.store;
            hints.destination = options.store_arg;
        } else {
            GeoRoute route;
            if (!geo_prepare_route(scratch, route)) return {};
            hints.store = route.store;
            hints.source = route.source_arg;
            hints.destination = route.destination_arg;
        }
    }
    XshardKeyPlan keys;
    if (!classify_keys(op, kind, hints, keys)) return {};
    return keys;
}

template <bool kNotify>
void cmd_xshard_only_impl(Shard& shard, Op& op) {
    if (!op.local_xshard()) {
        reply_err(op.sink(), "ERR internal cross-shard routing error");
        return;
    }
    Kind kind;
    if (!classify(op, kind)) {
        reply_err(op.sink(), "ERR internal cross-shard routing error");
        return;
    }

    if (kind == Kind::Mget) {
        reply_array_header(op.sink(), op.argc() - 1);
        for (uint32_t arg = 1; arg < op.argc(); arg++) {
            const uint64_t hash = arg == 1 ? op.hash : FlatStore::hash_key(op.arg(arg));
            KvObj* object = shard.store_find_read<kNotify>(hash, op.arg(arg));
            if (!object || static_cast<Type>(object->type) != Type::String) {
                reply_null(op.sink(), op.resp3());
                continue;
            }
            if (object->is_int()) {
                char integer[24];
                const uint32_t n = i64_to_dec(integer, object->int_value());
                reply_bulk(op.sink(), Slice(integer, n));
            } else {
                KvObjRawReadBuffer raw;
                reply_bulk(op.sink(), kvobj_string_value(object, raw));
            }
        }
        return;
    }
    if (is_geo_kind(kind)) {
        cmd_geo_xshard_local(shard, op, kNotify);
        return;
    }
    if (kind == Kind::Xread) {
        StreamXreadArgs parsed;
        if (!stream_parse_xread(op, parsed)) return;
        if (parsed.key_count != 1) {
            reply_err(op.sink(), "ERR internal XREAD local routing error");
            return;
        }
        StreamID cursor;
        bool latest = false;
        if (!stream_parse_xread_id(op.arg(parsed.first_id), cursor, latest)) {
            reply_err(op.sink(), "ERR Invalid stream ID specified as stream command argument");
            return;
        }
        std::vector<uint8_t> payload;
        const Slice key = op.arg(parsed.first_key);
        const StreamReadResult read = stream_xread_gather(shard, key, FlatStore::hash_key(key),
                                                          cursor, latest, parsed.count, payload);
        if (read == StreamReadResult::WrongType)
            reply_wrongtype(op.sink());
        else if (read == StreamReadResult::Oom)
            reply_err(op.sink(), "ERR out of memory");
        else if (read == StreamReadResult::Corrupt)
            reply_err(op.sink(), "ERR corrupt stream encoding");
        else if (read != StreamReadResult::Ready)
            reply_null_array(op.sink(), op.resp3());
        else {
            if (op.resp3())
                reply_map_header(op.sink(), 1, true);
            else
                reply_array_header(op.sink(), 1);
            if (!stream_reply_xread_payload(op, key, payload))
                reply_err(op.sink(), "ERR corrupt stream encoding");
        }
        return;
    }
    if (kind == Kind::Mset || kind == Kind::Msetnx) {
        if (kind == Kind::Msetnx) {
            for (uint32_t arg = 1; arg < op.argc(); arg += 2)
                if (shard.store_find<kNotify>(FlatStore::hash_key(op.arg(arg)), op.arg(arg))) {
                    reply_int(op.sink(), 0);
                    return;
                }
        }
        WorkError error;
        if (op.argc() == 3) {
            error =
                store_xstring<kNotify>(shard, op.arg(1), FlatStore::hash_key(op.arg(1)), op.arg(2));
        } else {
            try {
                LocalBatch batch(shard.store());
                error = batch.strings(op);
                if (error == WorkError::None) error = batch.commit<kNotify>(shard, op);
            } catch (const std::bad_alloc&) {
                error = WorkError::Oom;
            }
        }
        if constexpr (kNotify)
            if (error == WorkError::None)
                for (uint32_t arg = 1; arg < op.argc(); arg += 2)
                    notify_record(shard, op, NOTIFY_STRING, NotifyEventId::Set, op.arg(arg));
        if (error != WorkError::None)
            reply_work_error(op, error);
        else if (kind == Kind::Mset)
            reply_ok(op.sink());
        else
            reply_int(op.sink(), 1);
        return;
    }
    if (kind == Kind::Lmpop || kind == Kind::Zmpop) {
        PopArgs pop;
        if (!parse_pop(op, kind, pop)) return;
        uint32_t selected_arg = 0;
        const Type wanted = kind == Kind::Lmpop ? Type::List : Type::Zset;
        for (uint32_t i = 0; i < pop.keys; i++) {
            const uint32_t arg = pop.first + i;
            const uint64_t hash = FlatStore::hash_key(op.arg(arg));
            KvObj* object = shard.store_find<kNotify>(hash, op.arg(arg));
            if (!object) continue;
            if (static_cast<Type>(object->type) != wanted) {
                reply_wrongtype(op.sink());
                return;
            }
            if (CollectionRef(object).entries()) {
                selected_arg = arg;
                break;
            }
        }
        if (!selected_arg) {
            reply_null_array(op.sink(), op.resp3());
            return;
        }

        std::vector<std::string> members;
        std::vector<double> scores;
        const uint64_t hash = FlatStore::hash_key(op.arg(selected_arg));
        const XshardPopResult popped =
            kind == Kind::Lmpop
                ? xshard_pop_list(shard, op.arg(selected_arg), hash, !pop.edge, pop.count, members)
                : xshard_pop_zset(shard, op.arg(selected_arg), hash, pop.edge, pop.count, members,
                                  scores);
        if (popped == XshardPopResult::WrongType) {
            reply_wrongtype(op.sink());
            return;
        }
        if (popped == XshardPopResult::Oom) {
            set_oom(op);
            return;
        }
        if (popped == XshardPopResult::Missing) {
            reply_null_array(op.sink(), op.resp3());
            return;
        }
        reply_array_header(op.sink(), 2);
        reply_bulk(op.sink(), op.arg(selected_arg));
        reply_array_header(op.sink(), members.size());
        for (size_t i = 0; i < members.size(); i++) {
            if (kind == Kind::Zmpop) reply_array_header(op.sink(), 2);
            reply_bulk(op.sink(),
                       Slice(members[i].data(), static_cast<uint32_t>(members[i].size())));
            if (kind == Kind::Zmpop) reply_double(op.sink(), scores[i], op.resp3());
        }
        return;
    }
    if (kind == Kind::Zrangestore) {
        ImageRangeOptions options;
        ImageRangeSpec range;
        if (!parse_zrangestore_options(op, options) || !parse_zrangestore_range(op, options, range))
            return;
        ObjectImage source;
        const uint64_t source_hash = FlatStore::hash_key(op.arg(2));
        KvObj* object = shard.store_find_read<kNotify>(source_hash, op.arg(2));
        if (object && static_cast<Type>(object->type) != Type::Zset) {
            reply_wrongtype(op.sink());
            return;
        }
        if (object && !serialize_object(object, source)) {
            set_oom(op);
            return;
        }
        std::vector<ZImageItem> input, selected;
        if (source.present && !decode_zset_image(source, input)) {
            set_oom(op);
            return;
        }
        if (!select_zrange(input, options, range, source.expanded, selected)) {
            set_oom(op);
            return;
        }
        ObjectImage destination;
        if (!selected.empty() && !encode_zset_image(selected, destination)) {
            set_oom(op);
            return;
        }
        WorkError error = apply_image<kNotify>(shard, op.arg(1), FlatStore::hash_key(op.arg(1)),
                                               destination, true);
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            if constexpr (kNotify)
                if (!selected.empty())
                    notify_record(shard, op, NOTIFY_ZSET, NotifyEventId::Zrangestore, op.arg(1));
            reply_int(op.sink(), static_cast<long long>(selected.size()));
        }
        return;
    }
    if (kind == Kind::Sort) {
        SortOptions options;
        if (!parse_sort_options(op, options)) return;
        ObjectImage source;
        const uint64_t source_hash = FlatStore::hash_key(op.arg(1));
        // Before the pointer is taken: promoting replaces an embedded zset object.
        zset_sort_promote(shard, source_hash, op.arg(1), kNotify);
        KvObj* object = shard.store_find_read<kNotify>(source_hash, op.arg(1));
        if (object && static_cast<Type>(object->type) != Type::List &&
            static_cast<Type>(object->type) != Type::Set &&
            static_cast<Type>(object->type) != Type::Zset) {
            reply_wrongtype(op.sink());
            return;
        }
        if (!options.store && object &&
            collection_yielding(op,
                                slices::sized(slices::Gather, CollectionRef(object).payload_bytes(),
                                              CollectionRef(object).entries()),
                                CollectionRef(object).entries())) {
            std::vector<ObjectImage> images(1);
            std::vector<GatherPart> parts;
            if ((pin_for_gather(kind, object, images[0], parts) ||
                 serialize_object(object, images[0])) &&
                local_read_in_slices(op, kind, images, std::move(parts),
                                     [&](ScatterState& state) { state.sort_options = options; }))
                return;
        }
        if (object && !serialize_object(object, source)) {
            set_oom(op);
            return;
        }
        std::vector<std::string> values;
        std::vector<uint8_t> present;
        bool conversion_error = false;
        // An actual `*` dereference is structurally kept off this local arm and lowered through the
        // scatter engine. This immediate path covers plain SORT plus BY/GET forms that read no key.
        const WorkError sorted =
            sort_image(source, op, options, nullptr, values, present, conversion_error);
        if (sorted != WorkError::None) {
            reply_work_error(op, sorted);
            return;
        }
        if (conversion_error) {
            reply_sort_conversion(op);
            return;
        }
        if (!options.store) {
            sort_reply_rows(op, values, present);
            return;
        }
        ObjectImage destination;
        if (!values.empty() && !sort_encode_store(values, present, destination)) {
            set_oom(op);
            return;
        }
        const Slice key = op.arg(options.store_arg);
        const WorkError stored =
            apply_image<kNotify>(shard, key, FlatStore::hash_key(key), destination, true);
        if (stored != WorkError::None)
            reply_work_error(op, stored);
        else {
            if constexpr (kNotify)
                if (!values.empty())
                    notify_record(shard, op, NOTIFY_LIST, NotifyEventId::Sortstore, key);
            reply_int(op.sink(), static_cast<long long>(values.size()));
            blocking_publish_key(shard, FlatStore::hash_key(key), key.p, key.n, key.ns);
        }
        return;
    }

    // LCS's own local arm. It must precede the generic gather, which is bounded by argc and would
    // otherwise serialize the trailing option words as if they were keys. Same DP, same reply
    // builder as the cross-shard path -- one implementation, so the two cannot diverge.
    if (kind == Kind::Lcs) {
        LcsOptions options;
        lcs_parse_options(op, options);
        std::string values[2];
        for (uint32_t i = 0; i < 2; i++) {
            const Slice key = op.arg(1 + i);
            KvObj* object =
                shard.store_find_read<kNotify>(i == 0 ? op.hash : FlatStore::hash_key(key), key);
            if (!object) continue;
            if (static_cast<Type>(object->type) != Type::String) {
                reply_err(op.sink(), "ERR The specified keys must contain string values");
                return;
            }
            if (object->is_int()) {
                char integer[24];
                values[i].assign(integer, i64_to_dec(integer, object->int_value()));
            } else {
                KvObjRawReadBuffer raw;
                const Slice value = kvobj_string_value(object, raw);
                try {
                    values[i].assign(value.p, value.n);
                } catch (const std::bad_alloc&) {
                    set_oom(op);
                    return;
                }
            }
        }
        if (const char* wrong = options.error()) {
            reply_err(op.sink(), wrong);
            return;
        }
        const uint64_t cells = uint64_t{values[0].size()} * values[1].size();
        try {
            auto work = lcs_answer(op, std::move(values[0]), std::move(values[1]), options);
            if (collection_yielding(op, slices::LcsCell, cells))
                yield_work(op, slices::LcsCell, std::move(work));
            else
                run_to_end(slices::LcsCell, std::move(work));
        } catch (const std::bad_alloc&) {
            op.clear_reply();
            set_oom(op);
        }
        return;
    }

    if ((kind == Kind::Lmove || kind == Kind::Rpoplpush) && same_key(op)) {
        const Slice key = op.arg(1);
        const auto hash = FlatStore::hash_key(key);
        auto* object = shard.store_find<kNotify>(hash, key);
        if (!object) {
            reply_null(op.sink(), op.resp3());
            return;
        }
        if (!obj_type_check(object, Type::List, op.sink())) return;
        // A list inside its key's object gets a new object. Any other list is rotated where it
        // stands, unless the log takes this command as a part of a batch.
        const bool logged = LocalLogScope::for_op(op) != nullptr;
        const bool compact = CollectionRef(object).encoding() == CollectionEncoding::Compact &&
                             (logged || CollectionRef(object).is_embedded());
        if (compact || !logged) {
            const bool from = kind == Kind::Lmove && op.arg(3).eq_icase("left");
            const bool to = kind == Kind::Rpoplpush || op.arg(4).eq_icase("left");
            std::string moved;
            WorkError result = WorkError::None;
            if (compact) {
                MoverMemoryScope mover_memory(shard.store());
                try {
                    LocalBatch batch(shard.store());
                    result = batch.rotate(key, object, from, to, moved);
                    if (result == WorkError::None) result = batch.commit<kNotify>(shard, op);
                } catch (const std::bad_alloc&) {
                    result = WorkError::Oom;
                }
            } else {
                const auto status = xshard_rotate_list(shard, object, from, to, moved);
                if (status != XshardElementResult::Ok) result = element_work_error(status);
            }
            if (result != WorkError::None) {
                reply_work_error(op, result);
                return;
            }
            if constexpr (kNotify) {
                notify_record(shard, op, NOTIFY_LIST,
                              to ? NotifyEventId::Lpush : NotifyEventId::Rpush, op.arg(2));
                notify_record(shard, op, NOTIFY_LIST,
                              from ? NotifyEventId::Lpop : NotifyEventId::Rpop, key);
            }
            reply_bulk(op.sink(), Slice(moved));
            blocking_publish_key(shard, hash, key.p, key.n, key.ns);
            return;
        }
    }

    std::vector<ObjectImage> images, apply;
    try {
        images.resize(op.argc());
        apply.resize(op.argc());
    } catch (const std::bad_alloc&) {
        set_oom(op);
        return;
    }
    uint32_t gather_first = kind == Kind::Bitop                                 ? 3
                            : is_store_zsetop(kind)                             ? 3
                            : is_plain_zsetop(kind) || kind == Kind::Zintercard ? 2
                            : is_store_setop(kind)                              ? 2
                            : kind == Kind::Sintercard                          ? 2
                                                                                : 1;
    uint32_t gather_end = op.argc();
    if (kind == Kind::Rename || kind == Kind::Renamenx || kind == Kind::Copy ||
        kind == Kind::Smove || kind == Kind::Lmove || kind == Kind::Rpoplpush)
        gather_end = 3;
    if (kind == Kind::Sintercard) {
        uint64_t n = 0;
        parse_u64(op.arg(1), n);
        gather_end = 2 + static_cast<uint32_t>(n);
    }
    uint32_t local_zset_count = 0;
    uint64_t local_zset_limit = 0;
    std::vector<double> local_zset_weights;
    ZAggregate local_zset_aggregate = ZAggregate::Sum;
    bool local_zset_withscores = false;
    if (is_any_zsetop(kind)) {
        if (!parse_zset_operation(op, kind, local_zset_count, local_zset_weights,
                                  local_zset_aggregate, local_zset_withscores, local_zset_limit))
            return;
        gather_end = gather_first + local_zset_count;
    }
    const bool sources_are_reads = kind == Kind::Pfcount || kind == Kind::Pfmerge ||
                                   kind == Kind::Bitop || is_any_zsetop(kind) ||
                                   is_plain_setop(kind) || is_store_setop(kind) ||
                                   kind == Kind::Sintercard;
    const bool algebra = is_plain_setop(kind) || kind == Kind::Sintercard ||
                         is_plain_zsetop(kind) || kind == Kind::Zintercard;
    std::vector<GatherPart> parts;
    KvObj* expanded[3] = {};
    for (uint32_t arg = gather_first; arg < gather_end; arg++) {
        const uint64_t hash = FlatStore::hash_key(op.arg(arg));
        const bool read_lookup = sources_are_reads || (kind == Kind::Copy && arg == 1);
        KvObj* object = read_lookup ? shard.store_find_read<kNotify>(hash, op.arg(arg))
                                    : shard.store_find<kNotify>(hash, op.arg(arg));
        if ((kind == Kind::Lmove || kind == Kind::Rpoplpush) && !same_key(op) && object &&
            object->is_type(Type::List) &&
            CollectionRef(object).encoding() == CollectionEncoding::Deque) {
            expanded[arg] = object;
            images[arg].present = true;
            images[arg].type = Type::List;
            continue;
        }
        if (kind == Kind::Smove && object && object->is_type(Type::Set) &&
            CollectionRef(object).encoding() == CollectionEncoding::Hashtable) {
            expanded[arg] = object;
            auto& image = images[arg];
            image.present = image.expanded = true;
            image.type = Type::Set;
            xshard_set_contains(object, op.arg(3), image.member_present);
            continue;
        }
        if (algebra && collection_yielding(op, slices::Gather, UINT64_MAX) &&
            pin_for_gather(kind, object, images[arg], parts))
            continue;
        if (!serialize_object(object, images[arg])) {
            set_oom(op);
            return;
        }
    }
    WorkError error = WorkError::None;
    // One state for all set and sorted-set operations, in slices or in one step.
    const auto setup = [&](ScatterState& state) {
        state.set_first = gather_first;
        state.set_count = gather_end - gather_first;
        // Any number of LIMIT pairs, each one checked by the parser, and the last one counts.
        if (kind == Kind::Sintercard && gather_end < op.argc())
            parse_u64(op.arg(op.argc() - 1), state.sinter_limit);
        state.zset_limit = local_zset_limit;
        state.zset_weights = local_zset_weights;
        state.zset_aggregate = local_zset_aggregate;
        state.zset_withscores = local_zset_withscores;
    };
    if (algebra) try {
            if (local_read_in_slices(op, kind, images, std::move(parts), setup)) return;
        } catch (const std::bad_alloc&) {
            set_oom(op);
            return;
        }
    if (kind == Kind::Rename || kind == Kind::Renamenx) {
        if (!images[1].present) {
            reply_err(op.sink(), "ERR no such key");
            return;
        }
        if (same_key(op)) {
            if (kind == Kind::Rename)
                reply_ok(op.sink());
            else
                reply_int(op.sink(), 0);
            return;
        }
        if (kind == Kind::Renamenx && images[2].present) {
            reply_int(op.sink(), 0);
            return;
        }
        try {
            apply[2] = images[1];
            apply[1] = ObjectImage{};
        } catch (const std::bad_alloc&) {
            set_oom(op);
            return;
        }
        // RENAME/RENAMENX have no DENYOOM; neither half may be refused for memory.
        MoverMemoryScope mover_memory(shard.store());
        local_apply<kNotify>(shard, op, apply, {2, 1}, error, 1);
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            if constexpr (kNotify) {
                // Redis removes the old destination first: the name starts a new key either way.
                if (images[2].present)
                    notify_record(shard, op, NOTIFY_NEW, NotifyEventId::New, op.arg(2));
                notify_record(shard, op, NOTIFY_GENERIC, NotifyEventId::RenameFrom, op.arg(1));
                notify_record(shard, op, NOTIFY_GENERIC, NotifyEventId::RenameTo, op.arg(2));
            }
            if (kind == Kind::Rename)
                reply_ok(op.sink());
            else
                reply_int(op.sink(), 1);
            for (uint32_t arg : {2u, 1u}) {
                const Slice key = op.arg(arg);
                blocking_publish_key(shard, FlatStore::hash_key(key), key.p, key.n, key.ns);
            }
        }
        return;
    }
    if (kind == Kind::Copy) {
        if (same_key(op)) {
            reply_err(op.sink(), "ERR source and destination objects are the same");
            return;
        }
        bool replace = false;
        for (uint32_t i = 3; i < op.argc(); i++)
            if (op.arg(i).eq_icase("replace")) replace = true;
        if (!images[1].present || (images[2].present && !replace)) {
            reply_int(op.sink(), 0);
            return;
        }
        try {
            apply[2] = images[1];
            apply[2].reserve_ttl_slot = false;
        } catch (const std::bad_alloc&) {
            set_oom(op);
            return;
        }
        local_apply<kNotify>(shard, op, apply, {2}, error);
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            if constexpr (kNotify) {
                if (images[2].present)
                    notify_record(shard, op, NOTIFY_NEW, NotifyEventId::New, op.arg(2));
                notify_record(shard, op, NOTIFY_GENERIC, NotifyEventId::CopyTo, op.arg(2));
            }
            reply_int(op.sink(), 1);
        }
        return;
    }
    if (kind == Kind::Smove) {
        if (!images[1].present) {
            reply_int(op.sink(), 0);
            return;
        }
        if (!image_type(images[1], Type::Set) || !image_type(images[2], Type::Set)) {
            reply_wrongtype(op.sink());
            return;
        }
        std::vector<std::string> src, dst;
        if ((!expanded[1] && !decode_elements(images[1], src)) ||
            (images[2].present && !expanded[2] && !decode_elements(images[2], dst))) {
            set_oom(op);
            return;
        }
        if (!(expanded[1] ? images[1].member_present : contains(src, op.arg(3)))) {
            reply_int(op.sink(), 0);
            return;
        }
        if (same_key(op)) {
            reply_int(op.sink(), 1);
            return;
        }
        const bool add_destination =
            !(expanded[2] ? images[2].member_present : contains(dst, op.arg(3)));
        try {
            if (!expanded[1]) erase_member(src, op.arg(3));
            if (add_destination && !expanded[2]) dst.emplace_back(op.arg(3).p, op.arg(3).n);
        } catch (const std::bad_alloc&) {
            set_oom(op);
            return;
        }
        if (src.empty())
            apply[1] = ObjectImage{};
        else if (!encode_elements(src, apply[1], Type::Set, images[1].expire_at_ms,
                                  images[1].reserve_ttl_slot)) {
            set_oom(op);
            return;
        }
        if (add_destination && !expanded[2] &&
            !encode_elements(dst, apply[2], Type::Set,
                             images[2].present ? images[2].expire_at_ms : -1,
                             images[2].present && images[2].reserve_ttl_slot)) {
            set_oom(op);
            return;
        }
        // SMOVE has no DENYOOM. Install the destination before the source.
        MoverMemoryScope mover_memory(shard.store());
        try {
            LocalBatch batch(shard.store());
            for (uint32_t arg : {2u, 1u}) {
                if (arg == 2 && !add_destination) continue;
                error = expanded[arg]
                            ? batch.set_change(shard, op.arg(arg), arg, expanded[arg], op.arg(3))
                            : batch.image(shard, op.arg(arg), arg, apply[arg]);
                if (error != WorkError::None) break;
            }
            if (error == WorkError::None) error = batch.commit<kNotify>(shard, op, -1);
        } catch (const std::bad_alloc&) {
            error = WorkError::Oom;
        }
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            if constexpr (kNotify) {
                notify_record(shard, op, NOTIFY_SET, NotifyEventId::Srem, op.arg(1));
                if (add_destination)
                    notify_record(shard, op, NOTIFY_SET, NotifyEventId::Sadd, op.arg(2));
            }
            reply_int(op.sink(), 1);
        }
        return;
    }
    if (kind == Kind::Lmove || kind == Kind::Rpoplpush) {
        if (!images[1].present) {
            reply_null(op.sink(), op.resp3());
            return;
        }
        if (!image_type(images[1], Type::List) || !image_type(images[2], Type::List)) {
            reply_wrongtype(op.sink());
            return;
        }
        std::vector<std::string> src, dst;
        if ((!expanded[1] && !decode_elements(images[1], src)) ||
            (images[2].present && !expanded[2] && !decode_elements(images[2], dst))) {
            set_oom(op);
            return;
        }
        if (!expanded[1] && src.empty()) {
            reply_null(op.sink(), op.resp3());
            return;
        }
        const bool from_left = kind == Kind::Lmove ? op.arg(3).eq_icase("left") : false;
        const bool to_left = kind == Kind::Lmove ? op.arg(4).eq_icase("left") : true;
        std::string moved;
        if (expanded[1]) {
            const auto status = xshard_peek_list(expanded[1], from_left, moved);
            if (status != XshardElementResult::Ok) {
                reply_work_error(op, element_work_error(status));
                return;
            }
        } else {
            moved = std::move(from_left ? src.front() : src.back());
            if (from_left)
                src.erase(src.begin());
            else
                src.pop_back();
        }
        // The DENYOOM gate admitted this command before it ran; never refuse half way.
        MoverMemoryScope mover_memory(shard.store());
        try {
            auto& target = same_key(op) ? src : dst;
            if (!expanded[2]) {
                if (to_left)
                    target.insert(target.begin(), moved);
                else
                    target.push_back(moved);
            }
        } catch (const std::bad_alloc&) {
            set_oom(op);
            return;
        }
        if (same_key(op)) {
            if (!encode_elements(src, apply[1], Type::List, images[1].expire_at_ms,
                                 images[1].reserve_ttl_slot)) {
                set_oom(op);
                return;
            }
            local_apply<kNotify>(shard, op, apply, {1}, error);
        } else {
            if (src.empty())
                apply[1] = ObjectImage{};
            else if (!encode_elements(src, apply[1], Type::List, images[1].expire_at_ms,
                                      images[1].reserve_ttl_slot)) {
                set_oom(op);
                return;
            }
            if (!expanded[2] && !encode_elements(dst, apply[2], Type::List,
                                                 images[2].present ? images[2].expire_at_ms : -1,
                                                 images[2].present && images[2].reserve_ttl_slot)) {
                set_oom(op);
                return;
            }
            try {
                LocalBatch batch(shard.store());
                for (uint32_t arg : {2u, 1u}) {
                    error = expanded[arg]
                                ? batch.list_change(shard, op.arg(arg), arg, expanded[arg],
                                                    arg == 1 ? from_left : to_left, Slice(moved))
                                : batch.image(shard, op.arg(arg), arg, apply[arg]);
                    if (error != WorkError::None) break;
                }
                if (error == WorkError::None) error = batch.commit<kNotify>(shard, op, 1);
            } catch (const std::bad_alloc&) {
                error = WorkError::Oom;
            }
        }
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            if constexpr (kNotify) {
                // The order of Redis: the push, the pop, then the end of an emptied source.
                notify_record(shard, op, NOTIFY_LIST,
                              to_left ? NotifyEventId::Lpush : NotifyEventId::Rpush, op.arg(2));
                notify_record(shard, op, NOTIFY_LIST,
                              from_left ? NotifyEventId::Lpop : NotifyEventId::Rpop, op.arg(1));
                if (src.empty() && !same_key(op))
                    notify_record(shard, op, NOTIFY_GENERIC, NotifyEventId::Del, op.arg(1));
            }
            reply_bulk(op.sink(), Slice(moved.data(), static_cast<uint32_t>(moved.size())));
            const Slice destination = op.arg(2);
            blocking_publish_key(shard, FlatStore::hash_key(destination), destination.p,
                                 destination.n, destination.ns);
        }
        return;
    }
    if (kind == Kind::Bitop) {
        ObjectImage output;
        long long output_length = 0;
        if (!compute_bitop(images.data(), 3, op.argc() - 3, op.arg(1), output, output_length,
                           error)) {
            reply_work_error(op, error);
            return;
        }
        const Slice destination = op.arg(2);
        const uint64_t hash = FlatStore::hash_key(destination);
        if (!output.present) {
            if constexpr (kNotify)
                notify_erase_image(shard, hash, destination, true);
            else
                shard.store().erase_resident(hash, destination);
        } else {
            // Same contract as the scatter hop-2 arm: -1 clears TTL, raw encoding only.
            error =
                store_xstring<kNotify>(shard, destination, hash,
                                       Slice(reinterpret_cast<const char*>(output.payload.data()),
                                             static_cast<uint32_t>(output.payload.size())),
                                       -1, false);
        }
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            if constexpr (kNotify)
                if (output.present)
                    notify_record(shard, op, NOTIFY_STRING, NotifyEventId::Set, destination);
            reply_int(op.sink(), output_length);
        }
        return;
    }
    if (is_any_zsetop(kind)) {
        ScatterState local;
        ResultHeap result;
        local.kind = kind;
        local.images = images.data();
        local.result = &result;
        setup(local);
        if (!compute_zsetop(local)) {
            reply_work_error(op, local.final_error);
            return;
        }
        if (kind == Kind::Zintercard) {
            reply_int(op.sink(), local.final_integer);
            return;
        }
        if (is_plain_zsetop(kind)) {
            reply_array_header(
                op.sink(), result.members.size() * (local_zset_withscores && !op.resp3() ? 2 : 1));
            for (size_t i = 0; i < result.members.size(); i++) {
                if (local_zset_withscores && op.resp3()) reply_array_header(op.sink(), 2);
                reply_bulk(op.sink(), Slice(result.members[i].data(),
                                            static_cast<uint32_t>(result.members[i].size())));
                if (local_zset_withscores) reply_double(op.sink(), result.scores[i], op.resp3());
            }
            return;
        }
        std::vector<ZImageItem> output;
        try {
            output.reserve(result.members.size());
            for (size_t i = 0; i < result.members.size(); i++) {
                output.push_back({result.members[i], result.scores[i]});
            }
        } catch (const std::bad_alloc&) {
            set_oom(op);
            return;
        }
        if (!output.empty() && !encode_zset_image(output, apply[1])) {
            set_oom(op);
            return;
        }
        local_apply<kNotify>(shard, op, apply, {1}, error, 1);
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            if constexpr (kNotify)
                if (!output.empty()) {
                    const NotifyEventId event =
                        kind == Kind::Zunionstore   ? NotifyEventId::Zunionstore
                        : kind == Kind::Zinterstore ? NotifyEventId::Zinterstore
                                                    : NotifyEventId::Zdiffstore;
                    notify_record(shard, op, NOTIFY_ZSET, event, op.arg(1));
                }
            reply_int(op.sink(), static_cast<long long>(output.size()));
        }
        local.result = nullptr;
        return;
    }
    if (is_plain_setop(kind) || kind == Kind::Sintercard || is_store_setop(kind)) {
        ScatterState local;
        ResultHeap result;
        local.kind = kind;
        local.images = images.data();
        local.result = &result;
        setup(local);
        if (!compute_setop(local)) {
            reply_work_error(op, local.final_error);
            return;
        }
        if (kind == Kind::Sintercard) {
            reply_int(op.sink(), local.final_integer);
            return;
        }
        const std::vector<std::string>& members = result.members;
        if (is_plain_setop(kind)) {
            reply_set_header(op.sink(), members.size(), op.resp3());
            for (const std::string& member : members)
                reply_bulk(op.sink(), Slice(member.data(), static_cast<uint32_t>(member.size())));
            return;
        }
        if (members.empty())
            apply[1] = ObjectImage{};
        else if (!encode_elements(members, apply[1], Type::Set, -1)) {
            set_oom(op);
            return;
        }
        local_apply<kNotify>(shard, op, apply, {1}, error, 1);
        if (error != WorkError::None)
            reply_work_error(op, error);
        else {
            NotifyEventId event = NotifyEventId::Sinterstore;
            if (kind == Kind::Sunionstore)
                event = NotifyEventId::Sunionstore;
            else if (kind == Kind::Sdiffstore)
                event = NotifyEventId::Sdiffstore;
            if constexpr (kNotify)
                if (!members.empty()) notify_record(shard, op, NOTIFY_SET, event, op.arg(1));
            reply_int(op.sink(), static_cast<long long>(members.size()));
        }
        return;
    }
    reply_err(op.sink(), "ERR internal cross-shard completion error");
}

void cmd_xshard_only(Shard& shard, Op& op) { cmd_xshard_only_impl<false>(shard, op); }

void cmd_xshard_only_notify_body(Shard& shard, Op& op) { cmd_xshard_only_impl<true>(shard, op); }

void cmd_xshard_only_notify(Shard& shard, Op& op) {
    notify_execute_handler(shard, op, cmd_xshard_only_notify_body);
}

}  // namespace tomo
