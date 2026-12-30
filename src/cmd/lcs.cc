// lcs.cc — the LCS dynamic program, its option grammar, and its reply shapes.
//
// Reply shapes were established by byte-probing a vanilla Redis 7.4 binary.
// Allocation guards follow Redis 7.4 t_string.c. Note the reply details:
//   - matches are emitted from the END of both strings backwards, not in reading order;
//   - MINMATCHLEN filters the emitted runs but does NOT change the reported `len`.
//
// The complete table must fit the configured proto-max-bulk-len before allocation.
#include "lcs.h"

#include <algorithm>
#include <memory>
#include <new>

#include "command.h"
#include "../base/numeric.h"
#include "../base/slice.h"
#include "../exec/op.h"
#include "../net/resp.h"

#include <cstring>
#include <new>

namespace tomo {
namespace {}  // namespace

const char* LcsOptions::error() const {
    switch (wrong) {
        case Wrong::Nothing:
            return nullptr;
        case Wrong::Number:
            return "ERR value is not an integer or out of range";
        case Wrong::Syntax:
            return "ERR syntax error";
        case Wrong::BothForms:
            return "ERR If you want both the length and indexes, please just use IDX.";
    }
    return nullptr;
}

void lcs_parse_options(const Op& op, LcsOptions& out) {
    out = LcsOptions{};
    for (uint32_t i = 3; i < op.argc(); i++) {
        if (op.arg(i).eq_icase("len")) {
            out.len = true;
        } else if (op.arg(i).eq_icase("idx")) {
            out.idx = true;
        } else if (op.arg(i).eq_icase("withmatchlen")) {
            out.withmatchlen = true;
        } else if (op.arg(i).eq_icase("minmatchlen") && i + 1 < op.argc()) {
            // A signed 64-bit integer, as in Redis; a negative one filters nothing.
            int64_t length = 0;
            if (!parse_canonical_i64(op.arg(++i), length)) {
                out.wrong = LcsOptions::Wrong::Number;
                return;
            }
            out.minmatchlen = length < 0 ? 0 : static_cast<uint64_t>(length);
        } else {
            out.wrong = LcsOptions::Wrong::Syntax;
            return;
        }
    }
    if (out.len && out.idx) out.wrong = LcsOptions::Wrong::BothForms;
}

namespace {

// The table and where its two passes stand.
struct LcsTable {
    const std::string& a;
    const std::string& b;
    const size_t n = a.size(), m = b.size(), cols = m + 1;
    std::unique_ptr<uint32_t[]> cells;  // not zeroed at once: up to half a gigabyte
    size_t i = 0, j = 0;
    uint32_t& at(size_t row, size_t col) { return cells[row * cols + col]; }

    // Up to `limit` cells more, row by row; answers how many.
    uint64_t fill(uint64_t limit) {
        uint64_t done = 0;
        while (done < limit && i <= n) {
            const size_t end = j + std::min<uint64_t>(limit - done, cols - j);
            done += end - j;
            if (!i) {
                std::fill(&at(0, j), &at(0, 0) + end, 0u);
            } else {
                uint32_t* const row = &at(i, 0);
                const uint32_t* const above = &at(i - 1, 0);
                const char ch = a[i - 1];
                if (!j) row[j++] = 0;
                for (; j < end; ++j)
                    row[j] = ch == b[j - 1] ? above[j - 1] + 1 : std::max(above[j], row[j - 1]);
            }
            j = end;
            if (j == cols) {
                j = 0;
                ++i;
            }
        }
        return done;
    }
};

}  // namespace

LongWork lcs_compute(const std::string& a, const std::string& b, const LcsOptions& options,
                     LcsResult& out, const char*& error) {
    out = LcsResult{};
    error = nullptr;
    LcsTable table{a, b};
    const size_t n = table.n, m = table.m;
    if (n >= UINT32_MAX - 1 || m >= UINT32_MAX - 1) {
        error = "ERR String too long for LCS";
        co_return;
    }

    // (n+1) x (m+1) of uint32_t. The traceback needs the whole table, so there is no two-row trick
    // available for the IDX forms; LEN-only could use one, but keeping a single code path means
    // the answer can never differ between the forms.
    const size_t rows = n + 1, cols = m + 1;
    if (rows > SIZE_MAX / cols || rows * cols >= SIZE_MAX / sizeof(uint32_t)) {
        error = "ERR Insufficient memory, failed allocating transient memory for LCS";
        co_return;
    }
    if (rows * cols * sizeof(uint32_t) > command_proto_max_bulk_len_configured()) {
        error = "ERR Insufficient memory, transient memory for LCS exceeds proto-max-bulk-len";
        co_return;
    }
    if (n == 0 || m == 0) co_return;
    table.cells.reset(new (std::nothrow) uint32_t[rows * cols]);
    if (!table.cells) {
        error = "ERR Insufficient memory, failed allocating transient memory for LCS";
        co_return;
    }
    uint64_t left = co_await slices::LcsCell;
    while (table.i <= n) {
        const uint64_t done = table.fill(left);
        left = co_await Units{done};
    }

    out.length = table.at(n, m);

    // Traceback from the bottom-right corner. Emitting as we walk gives redis's ordering for free:
    // the first reported match is the one nearest the end of both strings.
    const bool want_value = !options.len && !options.idx;
    std::string reversed;
    if (want_value) reversed.reserve(out.length);
    size_t i = n, j = m;
    uint32_t run_end_a = 0, run_end_b = 0, run = 0;
    auto flush_run = [&]() {
        if (!run) return;
        if (options.idx && run >= options.minmatchlen) {
            LcsMatch match;
            match.a_end = run_end_a;
            match.b_end = run_end_b;
            match.a_start = run_end_a + 1 - run;
            match.b_start = run_end_b + 1 - run;
            match.length = run;
            out.matches.push_back(match);
        }
        run = 0;
    };
    const auto walk = [&](uint64_t limit) {
        uint64_t steps = 0;
        for (; steps < limit && i > 0 && j > 0; ++steps) {
            if (a[i - 1] == b[j - 1]) {
                if (want_value) reversed.push_back(a[i - 1]);
                if (!run) {
                    run_end_a = static_cast<uint32_t>(i - 1);
                    run_end_b = static_cast<uint32_t>(j - 1);
                }
                run++;
                i--;
                j--;
                continue;
            }
            flush_run();
            if (table.at(i - 1, j) > table.at(i, j - 1))
                i--;
            else
                j--;
        }
        return steps;
    };
    left = co_await slices::Merge;
    while (i > 0 && j > 0) {
        const uint64_t steps = walk(left);
        left = co_await Units{steps};
    }
    flush_run();

    if (want_value) {
        out.value.assign(reversed.rbegin(), reversed.rend());
    }
}

void lcs_reply(Op& op, const LcsOptions& options, const LcsResult& result) {
    auto sink = op.sink();
    if (options.idx) {
        reply_map_header(sink, 2, op.resp3());
        reply_bulk(sink, Slice("matches", 7));
        reply_array_header(sink, result.matches.size());
        for (const LcsMatch& match : result.matches) {
            reply_array_header(sink, options.withmatchlen ? 3 : 2);
            reply_array_header(sink, 2);
            reply_int(sink, match.a_start);
            reply_int(sink, match.a_end);
            reply_array_header(sink, 2);
            reply_int(sink, match.b_start);
            reply_int(sink, match.b_end);
            if (options.withmatchlen) reply_int(sink, match.length);
        }
        reply_bulk(sink, Slice("len", 3));
        reply_int(sink, static_cast<long long>(result.length));
        return;
    }
    if (options.len) {
        reply_int(sink, static_cast<long long>(result.length));
        return;
    }
    reply_bulk(sink, Slice(result.value.data(), static_cast<uint32_t>(result.value.size())));
}

namespace {
static const CommandSpec /* TOMO_TOOL_BIND kTable */ kTable[] = {
    // Two string keys, read-only, lowered by the scatter engine exactly like the other two-key
    // reads. min_arity 3 is `LCS k1 k2`; the trailing options are unbounded.
    {"LCS", 3, -1, CmdFlags::Readonly | CmdFlags::Pausable | CmdFlags::MultiShard, cmd_xshard_only,
     1, 2, 1},
};
}  // namespace

CommandTable lcs_command_table() { return {kTable, sizeof(kTable) / sizeof(kTable[0])}; }

}  // namespace tomo
