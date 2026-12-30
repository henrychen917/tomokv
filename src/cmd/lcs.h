// lcs.h — LCS key1 key2 [LEN] [IDX] [MINMATCHLEN n] [WITHMATCHLEN].
//
// The two keys may live on different shards, so the command is lowered through the ordinary
// scatter/gather machinery: each owner serializes its string into the coordinating op's
// ObjectImage, and the last owner to finish runs the dynamic program. The algorithm and the reply
// shapes live here rather than in the shared scatter file so the feature stays one file.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "long_work.h"

namespace tomo {

class Op;

struct LcsOptions {
    bool len = false;
    bool idx = false;
    bool withmatchlen = false;
    // What is wrong with them. One byte: ScatterState, which carries the options, has room for no
    // more before its decision line.
    enum class Wrong : uint8_t { Nothing, Number, Syntax, BothForms } wrong = Wrong::Nothing;
    uint64_t minmatchlen = 0;
    // The reply for it, null when they are right.
    const char* error() const;
};
static_assert(sizeof(LcsOptions) == 16);

// One aligned run of the longest common subsequence, in the order redis emits them: from the end
// of both strings backwards.
struct LcsMatch {
    uint32_t a_start = 0, a_end = 0;
    uint32_t b_start = 0, b_end = 0;
    uint32_t length = 0;
};

struct LcsResult {
    std::string value;  // the subsequence itself; empty for LEN/IDX
    uint64_t length = 0;
    std::vector<LcsMatch> matches;
};

// Parses the trailing option words starting at argv[3]. What is wrong with them goes to `out.wrong`
// and not to the client: Redis looks at the types of both keys first, and the keys may be with
// other threads.
void lcs_parse_options(const Op& op, LcsOptions& out);

// Classic O(n*m) dynamic program, as work that goes on in slices. `error` stays null, or names the
// redis-compatible message when the DP table cannot be had. The arguments must outlive the work.
LongWork lcs_compute(const std::string& a, const std::string& b, const LcsOptions& options,
                     LcsResult& out, const char*& error);

// Emits the RESP for a completed result. Called on the connection's IO thread at retirement.
void lcs_reply(Op& op, const LcsOptions& options, const LcsResult& result);

}  // namespace tomo
