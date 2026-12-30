// In-flight command and reply storage shared by parser, executor and ROB headers.
// An Op owns its argument array and reply buffer, but argv slices usually borrow the connection's
// read buffer. The ROB pins those bytes through retirement. MULTI's heap child Ops and the
// stack-local Ops used by scripts and MULTI are never ROB slots; callers manage their lifetimes.
// Ownership handoff: IO fills an unpublished slot; Task publication hands its mutable fields
// to the executing owner, whose release Done hands them back before IO's acquire and retirement.
// Apart from state, no field may be written while another thread reads it. While an owner runs
// the Op, others may read only state and parser-published immutable metadata
// (see the immutable rank stamp in core/reorder.h); special completion protocols are described below.
// The connection owner retires replies in order and sends them. Borrowed values and tagged state have separate cleanup
// hooks; reset/destruction alone do not release those resources. sizeof(Op) is locked at 384 bytes.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>
#include "../base/slice.h"
#include "../cmd/txnorder_debug.h"
#if TOMO_STRICT_BUILD
#include "../core/order_watermark.h"
#endif

namespace tomo {

struct CommandSpec;
class Client;
struct ScatterState;
struct BlockingState;

enum class OpState : uint8_t {
    Free = 0,     // slot is reusable
    Issued = 1,   // shutdown drain sentinel; runtime dispatch does not store Issued
    Done = 2,     // worker finished; reply is complete and safe to read
    AofWait = 3,  // owner finished; persistence still owns the completion
    Waits = 4,    // not finished: it waits for somebody else, and for long (ExLoop::tell_wait)
};

// Most commands are 2-3 arguments (GET k / SET k v / DEL k). Spill only for the multi-key forms.
inline constexpr uint32_t kInlineArgv = 8;

// A GET reply for a 64-byte value is about 72 bytes, fitting the 96-byte inline buffer.
// The inline capacity budgets room for direct-reply and borrowed-value descriptors within
// the 384-byte Op stride.
inline constexpr size_t kInlineReply = 96;

// Coded replies carry a predetermined result or an executor-computed integer. For armed ROB
// slots, the connection owner formats these at retirement with format_reply_code() in net/resp.h;
// the executor need not write the final reply bytes. Reads carrying value bytes use the byte sink.
// Code arming belongs to the ROB, so child/script Ops keep replies their callers can parse.
enum class ReplyCode : uint8_t {
    None = 0,
    Ok = 1,         // "+OK\r\n"
    Nil = 2,        // "$-1\r\n"      RESP2 null bulk
    Pong = 3,       // "+PONG\r\n"
    NullArray = 4,  // "*-1\r\n"      RESP2 null array
    EmptyStr = 5,   // "$0\r\n\r\n"
    NullResp3 = 6,  // "_\r\n"        RESP3 null
    True = 7,       // "#t\r\n"
    False = 8,      // "#f\r\n"
    Int = 9,        // ":<reply_ival_>\r\n"
};

// Longest coded reply: ":-2147483648\r\n" is 14. Reserving one constant keeps the owner's
// materialise to a single capacity test with no per-code arithmetic.
inline constexpr uint32_t kReplyCodeMax = 16;

// The parser initializes an unpublished slot. Its completer writes the reply and publishes
// Done with release: the routed shard owner for an ordinary Task, or the connection owner for
// connection-local commands, local errors and read-local hits. Scatter, blocking, MULTI,
// pub/sub, script-escalation and persistence paths own their completion protocols until Done.
// The connection owner acquires Done before retirement/reuse. Argument slices, direct buffers and
// borrowed/tagged zc_ptr state must outlive their consumers; Op owns only its argv allocation and
// SmallBuf. push_arg returns false on allocation failure. A failed reply stays marked through
// the Done handoff to writeback. reset requires a reusable slot with all
// external resources already released.
class Op;

// The bytes of a reply. Everybody may read them. Only the op itself writes them, for everyone else
// through its Sink, which charges what it takes to the account of a connection with an output limit.
// A writer that went past it put bytes on the wire that nobody had charged, and giving them back
// stopped the server (audit NET.1). The compiler refuses such a writer now.
class ReplyBytes : private SmallBuf<kInlineReply, true> {
    using Buffer = SmallBuf<kInlineReply, true>;
    friend class Op;

public:
    const char* data() const { return Buffer::data(); }
    using Buffer::cap;
    using Buffer::empty;
    using Buffer::failed;
    using Buffer::size;
};
template <class Bytes>
concept WritableReply =
    requires(Bytes& b) { b.append("x", size_t{1}); } ||
    requires(Bytes& b) { b.reserve(size_t{1}); } || requires(Bytes& b) { b.advance(size_t{1}); } ||
    requires(Bytes& b) { b.commit_raw(size_t{1}); } || requires(Bytes& b) { b.push_back('x'); } ||
    requires(Bytes& b) { b.clear(); } || requires(Bytes& b) { *b.data() = 'x'; };
static_assert(WritableReply<SmallBuf<kInlineReply, true>> && !WritableReply<ReplyBytes>,
              "a reply is written through Op::sink() only");

class alignas(64) Op {
public:
    static constexpr int32_t kScatterStateMarker = -2;
    static constexpr int32_t kLocalXshardMarker = -3;
    static constexpr int32_t kBlockingStateMarker = -4;
    static constexpr int32_t kMultiStateMarker = -5;
    // A scatter whose final RESP/code is already in this Op. Its state still needs the
    // ordinary IO retire hook, but WB can count the reply without walking the arena.
    static constexpr int32_t kScatterReplyMarker = -6;
    // IO owns this KvObj until the remote SET handler detaches it or the post is abandoned.
    static constexpr int32_t kPrebuiltSetMarker = kScatterReplyMarker - 1;
    static_assert(kPrebuiltSetMarker < -1 && kPrebuiltSetMarker != kScatterStateMarker &&
                  kPrebuiltSetMarker != kLocalXshardMarker &&
                  kPrebuiltSetMarker != kBlockingStateMarker &&
                  kPrebuiltSetMarker != kMultiStateMarker &&
                  kPrebuiltSetMarker != kScatterReplyMarker);
    bool has_prebuilt_set() const { return aside_ && zc_ptr && zc_shard == kPrebuiltSetMarker; }
    void attach_prebuilt_set(const void* value) {
        zc_ptr = static_cast<const char*>(value);
        zc_len = 0;
        zc_shard = kPrebuiltSetMarker;
        aside_ = true;
    }
    // The parser left a state, a prepared value or a routing marker with this command.
    bool has_attachment() const { return aside_ && (zc_ptr || local_xshard()); }
    Op() = default;
    ~Op() { std::free(argv_heap_); }
    Op(const Op&) = delete;
    Op& operator=(const Op&) = delete;

    // ---- built by the IO thread while parsing ------------------------------------------------
    // `Codes` MUST match the ROB's arming (Rob::acquire<Codes>). When it is false this op can
    // never carry a code -- Sink::code() declines on reply_code_ok_, which acquire<false> also
    // leaves alone -- so reply_code_ and reply_ival_ keep the zero they were constructed with and
    // re-zeroing them is pure per-op work on the io thread's parse path, in the mode that gets no
    // benefit from it. Defaults to true so the heap child Ops in multi.inc, which call reset()
    // directly and are never acquired, keep the unconditional clear.
    template <bool Codes = true>
    [[gnu::always_inline]] void reset(uint8_t route_flags = 0) {
#if TOMO_STRICT_BUILD
        ord_prev = UINT64_MAX;
        ord_x.store(0, std::memory_order_relaxed);
        ord_dispatch_us = 0;
        ord_flags = 0;
        ord_gate_owners[0].store(0, std::memory_order_relaxed);
        ord_gate_owners[1].store(0, std::memory_order_relaxed);
#endif
        cost_width = 0;
        aside_ = false;
        argc_ = 0;
        spec = nullptr;
        shard = -1;
        route_flags_ = route_flags;
        // A parser retry can abandon a slot before publication. First, for the words below hold
        // what is to go back.
        if (auto* a = output_account()) a->give(take_receipt());
        if constexpr (Codes) {
            reply_code_ = 0;
            reply_ival_ = 0;
        }
        output_bound_ = false;
        reply.clear();
        direct = nullptr;
        direct_cap = direct_len = 0;
        zc_ptr = nullptr;
        zc_len = 0;
        zc_shard = -1;
        wb_prefix.head = UINT64_MAX;
        wb_group_valid = false;
        state.store(OpState::Free, std::memory_order_relaxed);
    }

    // Bit 7 belongs to Client::kBlocked and bit 6 is reserved for local reads.
    [[gnu::always_inline]] void reset_read_local(uint8_t route_flags = 0) {
        reset<true>(static_cast<uint8_t>(route_flags &
                                         static_cast<uint8_t>(~(kReadLocal | kClientBlocked))));
    }

    bool push_arg(Slice s) {
        if (!argv_heap_ && argc_ < kInlineArgv) {
            argv_inline_[argc_++] = s;
            return true;
        }
        const uint32_t need = argc_ + 1;
        if (need > argv_cap_) {
            uint32_t new_capacity = argv_cap_ ? argv_cap_ * 2 : kInlineArgv * 2;
            while (new_capacity < need) new_capacity *= 2;
            auto* new_argv =
                static_cast<Slice*>(std::realloc(argv_heap_, new_capacity * sizeof(Slice)));
            if (!new_argv) return false;
            if (!argv_heap_) std::memcpy(new_argv, argv_inline_, kInlineArgv * sizeof(Slice));
            argv_heap_ = new_argv;
            argv_cap_ = new_capacity;
        }
        argv_heap_[argc_++] = s;
        return true;
    }

    // The IO parser alone reallocates a public slot's argv. Inline RESP
    // decoding can put the decoded bytes after the Slice array in this block.
    size_t argument_allocation() const {
        return argv_heap_ ? output_limit::allocated(argv_heap_) : 0;
    }
    size_t retained_heap_bytes() const {
        return (reply.cap() > kInlineReply ? reply.cap() : 0) + argv_cap_ * sizeof(Slice);
    }
    uint32_t argc() const { return argc_; }
    void prefetch_arguments() const {
        __builtin_prefetch(&argv_heap_, 0, 3);
        __builtin_prefetch(&argv_inline_[1], 0, 3);
    }
    Slice arg(uint32_t i) const { return argv_heap_ ? argv_heap_[i] : argv_inline_[i]; }
    // STRICT10EFF item 1 (strict weave warm): where argument slot i lives (a prefetch target only).
    const void* arg_slot(uint32_t i) const {
        return argv_heap_ ? static_cast<const void*>(argv_heap_ + i)
                          : static_cast<const void*>(argv_inline_ + i);
    }
    const void* arg_slots() const { return arg_slot(0); }
    __attribute__((always_inline)) Slice cmd_name() const { return argc_ ? arg(0) : Slice{}; }
    [[gnu::always_inline]] Slice key() const {
        return argc_ > 1 ? arg(1) : Slice{};
    }  // point-key accessor; routed subcommands may differ

    // Recycles heap growth so one MSET-1000 or one 64MB reply does not permanently inflate every
    // ring slot. Called from Rob::drain at retire, gated so the common case (inline argv, inline
    // reply) pays one predictable branch and frees nothing.
    static constexpr size_t kShrinkKeep =
        4096;  // reply heap above this is a burst, not a working size
    void shrink() {
        if (argv_heap_) {
            std::free(argv_heap_);
            argv_heap_ = nullptr;
            argv_cap_ = 0;
        }
        reply.shrink_to_inline();
    }
    bool oversized() const { return argv_heap_ != nullptr || reply.cap() > kShrinkKeep; }
    // Child Ops do not pass through ROB retirement. Retain small argv arrays as
    // well as small replies so repeated multi-key commands keep their allocation.
    bool release_recycled_burst() {
        bool released = false;
        if (argv_cap_ * sizeof(Slice) > kShrinkKeep) {
            std::free(argv_heap_);
            argv_heap_ = nullptr;
            argv_cap_ = 0;
            released = true;
        }
        // 8 KiB GET children grow to 12 KiB: keep that working set across EXECs.
        if (reply.cap() > 16 * 1024) {
            reply.shrink_to_inline();
            released = true;
        }
        return released;
    }

    // ---- fields --------------------------------------------------------------------------------
    const CommandSpec* spec = nullptr;
    int32_t shard = -1;  // resolved by the router before publishing

    // THE LINES OF A SLOT. A command's lines go from the parser's core to the owner's and back, so
    // a plain command should use few. The first has what each side needs of every command: what to
    // run, its completion, and the head of the reply. The second takes the rest of a short value
    // (written by the owner), the fourth the arguments (written by the parser). The third has what
    // few commands need. It stays with the connection's worker, which resets it at no cost, unless
    // `aside_` tells the owner that there is something for it.

    // The integer that goes with ReplyCode::Int -- a value the executor computed, not a format.
    // Integers outside the int32 range use byte replies, preserving the numeric result without
    // growing Op.
    int32_t reply_ival_ = 0;
    uint64_t hash = 0;  // computed once by IO, reused by the worker

    // The mutable field accessed concurrently. Release Done (or AofWait) publishes every
    // write the completer made to this Op, including flags/descriptors, before an acquiring
    // observer; IO must acquire Done before retirement.
    std::atomic<OpState> state{OpState::Free};
    uint8_t physical_db = 0;   // immutable routing namespace for this operation
    uint8_t secondary_db = 0;  // COPY/MOVE destination, captured with physical_db
    uint8_t target_db = 0;     // destination's logical name

    // A script names no second database, so its Op carries the ACL slot of its caller there: the
    // commands it runs at the owner answer to that user's rules. The slot is as wide as
    // kAclMaxUsers needs.
    void set_script_user(uint32_t user) {
        secondary_db = static_cast<uint8_t>(user);
        target_db = static_cast<uint8_t>(user >> 8);
    }
    uint32_t script_user() const { return secondary_db | uint32_t{target_db} << 8; }

    // IO knows whether this command was issued behind an unfinished cross-shard atomic group on
    // the same connection. Capture that fact before publish so executors can skip the owner-local
    // pending lookup without reading a remote Client cache line. The bit shares route_flags_
    // before SmallBuf within the 384-byte footprint.
    void mark_atomic_hazard() { route_flags_ |= kAtomicHazard; }
    bool atomic_hazard() const { return route_flags_ & kAtomicHazard; }
    void mark_no_borrow() { route_flags_ |= kNoBorrow; }
    bool no_borrow() const { return route_flags_ & kNoBorrow; }
    void mark_resp3() { route_flags_ |= kResp3; }
    bool resp3() const { return route_flags_ & kResp3; }
    // CLIENT REPLY OFF/SKIP. Marked by the io thread's armed gate, honoured by the cold
    // suppressing serve variant. Bit 3 is unused in Client::connection_flags_, so reset's
    // wholesale byte copy leaves reply-skip clear; only the IO armed gate sets it.
    // Keep Op-only bits 0, 1, 3, 5 and 6 unused in connection_flags_.
    void mark_reply_skip() { route_flags_ |= kReplySkip; }
    void clear_reply_skip() { route_flags_ &= static_cast<uint8_t>(~kReplySkip); }
    bool reply_skip() const { return route_flags_ & kReplySkip; }
    // CLIENT NO-TOUCH, captured from the connection flag byte by reset(). Read only by ExLoop,
    // and only when maxmemory is enabled.
    bool no_touch() const { return route_flags_ & kNoTouch; }
    // Bit 5 is reserved for a read cut and is not set in Client::connection_flags_. An
    // unstamped operation therefore uses the newest view after reset() copies those flags.
    void set_read_cut(uint64_t cut) {
        read_cut_lo = static_cast<uint32_t>(cut);
        read_cut_hi = static_cast<uint32_t>(cut >> 32);
        route_flags_ |= kReadCut;
    }
    bool has_read_cut() const { return route_flags_ & kReadCut; }
    // Only valid on a stamped Op. reset clears kReadCut on slot reuse.
    uint64_t read_cut([[maybe_unused]] uint64_t now) const {
#if TOMO_STRICT_BUILD && !defined(TOMO_STRICT3_READ_PUBLICATION_CUT)
        // MODEL-1: the stamp retains history; it is not the strict read view.
        // Same-key owner FIFO supplies coherence, including after a bundle retry.
        return now;
#else
        return (uint64_t{read_cut_hi} << 32) | read_cut_lo;
#endif
    }
    // Fused read-local bookkeeping uses bit 6, cleared by reset_read_local() above.
    void mark_read_local() { route_flags_ |= kReadLocal; }
    bool read_local() const { return route_flags_ & kReadLocal; }
    uint8_t route_flags_ = 0;

    // The code shares the four-byte flag region before pointer-aligned SmallBuf, within the
    // 384-byte stride. Nonzero selects a reply the connection owner formats at retirement.
    uint8_t reply_code_ : 7 = 0;
    // The third line has something for the owner: a direct region, a prepared value or a state.
    bool aside_ : 1 = false;

    // WHO MAY CARRY A CODE. Only an Op the ROB handed out, because only those retire through
    // WbEngine::serve, which is the one place that knows how to turn a code back into bytes.
    //
    // The tree has Ops that never go near that path and whose reply bytes are read back by other
    // code: MULTI builds a heap child Op per queued command and splices its reply into the public
    // op's buffer (multi.inc make_child_op / set_state_reply), and redis.call() runs into a
    // stack-local Op whose bytes Lua parses back into a Lua value (scripting.cc). Those are
    // reset() but never acquired, so they default to unarmed and use byte replies. reset()
    // must not touch the arming. Rob::acquire<true>() and acquire_read_local() arm on every
    // acquisition; acquire<false>() leaves split slots unarmed. A borrowed-MGET splice
    // disarms its Op for the rest of that operation.
    uint8_t reply_code_ok_ : 1 = 0;
    bool output_bound_ : 1 = false;
    // Argument bit length + 1, zero for unstamped internal Ops (cost::stamped). The owner asks for
    // it before anything else, so it lies in the line the owner needs first, and not beside the
    // sender's reply groups, which are written again after the command has been posted.
    uint8_t cost_width : 6 = 0;
    // The lines an owner uses of a plain command: the first and the arguments.
    [[gnu::always_inline]] void warm_for_owner(bool shared) const {
        // Every fragment consults the same verb and shape. Only the last
        // completion publishes the command, so keep this line shared.
        if (shared)
            __builtin_prefetch(this, 0, 3);
        else
            __builtin_prefetch(this, 1, 3);
        __builtin_prefetch(&argc_, 0, 3);
    }
    // The lines a parser writes. The owner of the last command in this slot has read them, so the
    // first write takes them back from another core, and the first read after it waits for that.
    [[gnu::always_inline]] void warm_for_parser() const {
        __builtin_prefetch(this, 1, 3);
        __builtin_prefetch(&argc_, 1, 3);
    }
    // A short value lies in the slot's second line: an owner writes it, the sender reads it.
    [[gnu::always_inline]] void warm_value_to_write() const {
        __builtin_prefetch(reinterpret_cast<const char*>(this) + 64, 1, 3);
    }
    [[gnu::always_inline]] void warm_reply_to_read() const {
        __builtin_prefetch(this, 0, 3);
        __builtin_prefetch(reinterpret_cast<const char*>(this) + 64, 0, 3);
    }
    uint8_t db = 0;  // logical database captured at parse time

    ReplyBytes reply;  // worker writes RESP here through sink() (the spill/general sink)

    // DIRECT REPLY (owner's c->buf trick, both postures). When io dispatches an op that is the ROB
    // HEAD of a connection with an EMPTY fill buffer, it points `direct` at that buffer's storage.
    // The worker then formats RESP bytes straight into their final destination and only records the
    // length here; the SENDER publishes the length into the buffer at in-order retire (commit_raw).
    // The bytes cross threads under the same Done release/acquire as everything else; the buffer's
    // SIZE is only ever written by the sender, so no new sharing is introduced. Nothing can move or
    // grow the buffer in the window: there are no prior unretired ops (head) and no staged bytes
    // (empty), so no append and no fill/send swap can occur before our own retire.
    // Replies that do not fit fall back to `reply` mid-op; retire emits direct bytes first, then the
    // spill, preserving RESP order. The connection owner performs the send syscall.
    char* direct = nullptr;
    uint32_t direct_cap = 0;
    uint32_t direct_len = 0;
    void arm_direct(char* region, size_t capacity) {
        direct = region;
        direct_cap = static_cast<uint32_t>(std::min<size_t>(UINT32_MAX, capacity));
        aside_ = true;
    }
    // The command does not go out now, and gets no region. A bound op has none: there the words
    // hold its account and its receipt.
    void disarm_direct() {
        if (output_bound_) return;
        direct = nullptr;
        direct_len = direct_cap = 0;
    }

    // Tag the pointer explicitly. A direct prefix may have no writable
    // capacity left, and must remain readable through spill transfer.
    // A finite sink borrows the connection's debit until Done is consumed.
    void bind_output(output_limit::Account& a) {
        direct = reinterpret_cast<char*>(&a);
        output_bound_ = true;
        reply_code_ok_ = 0;
        set_receipt(0);
    }
    output_limit::Account* output_account() const {
        return output_bound_ ? reinterpret_cast<output_limit::Account*>(direct) : nullptr;
    }
    // The IO owner takes over existing charges without freeing headroom
    // between the worker handoff and the final staging reconciliation.
    void finish_output() {
        if (auto* a = output_account()) {
            a->settled += take_receipt();
            direct = nullptr;
            output_bound_ = false;
        }
    }
    // The connection has staged what was written so far, and the same command goes on writing.
    void reply_staged() {
        if (auto* a = output_account()) a->settled += take_receipt();
        direct_len = 0;
        reply.clear();
    }
    // The reply cannot be told. Its connection closes when the reply's turn comes.
    void fail_reply() { reply.fail(); }
    // The block of a large reply changes hands instead of being copied. `take(block)` says whether
    // it did.
    template <class Take>
    bool hand_over_block(Take&& take) {
        if (!take(reply.Buffer::data())) return false;
        reply.disown_heap();
        return true;
    }

    // A borrowed GET value is published with Done exactly like reply bytes. The pointer names
    // FlatStore-owned memory; the shard id is the return address for the eventual io->ex release.
    // No Client or socket state crosses to the executor through this descriptor.
    const char* zc_ptr = nullptr;
    uint32_t zc_len = 0;
    int32_t zc_shard = -1;

    // IO stamps read-only operations at prepare so GET and multi-key reads on one connection
    // use cuts in program order. Sampling a plain read only at execution could make an earlier
    // GET newer than a following MGET pinned before a foreign commit. Writes use the newest
    // view because a stale update base can lose an intervening write.
    //
    // A 64-slot ROB bounds one connection's outstanding operations, not the number of foreign
    // commits while a read is queued. An owner asks for the cut only while versions are kept.
    uint32_t read_cut_lo = 0;
    uint32_t read_cut_hi = 0;

    void set_arg_namespace(uint32_t i, uint8_t ns) {
        (argv_heap_ ? argv_heap_[i] : argv_inline_[i]).set_namespace(ns);
    }
    void replace_arg(uint32_t i, Slice value) {
        (argv_heap_ ? argv_heap_[i] : argv_inline_[i]) = value;
    }

    // Contract: a handler's temporary, non-owning view of one Op; the caller exclusively owns
    // reply construction. reserve/advance must stay paired on this Sink and within reserved
    // capacity. Direct storage is used until spill; SmallBuf owns spill allocation. Source bytes
    // must not overlap the destination. Sink publishes nothing: the enclosing completion path
    // releases Done. code() refuses unarmed/nonempty replies so callers can emit bytes instead.
    class Sink {
    public:
        explicit Sink(Op& o) : op_(o) {}
        bool bounded() const { return op_.output_account() != nullptr; }
        [[gnu::always_inline]] char* reserve(size_t n) {
            if (bounded()) [[unlikely]]
                return reserve_limited(n);
            if (op_.aside_ && op_.direct && op_.reply.empty() && !op_.reply.failed() &&
                n <= op_.direct_cap - op_.direct_len) {
                last_direct_ = true;
                return op_.direct + op_.direct_len;
            }
            last_direct_ = false;
            return op_.reply.reserve(n);
        }
        [[gnu::always_inline]] void advance(size_t n) {
            if (last_direct_)
                op_.direct_len += static_cast<uint32_t>(n);
            else
                op_.reply.advance(n);
        }
        // Runtime-length append: values, members, error texts -- every reply a handler builds from
        // bytes whose length it did not know at compile time. reserve() returns either the
        // connection's direct region or op.reply's storage, and neither can alias a handler's
        // source bytes, so the no-overlap contract holds. Small runtime copies use bytes_copy;
        // larger copies use memcpy. Fixed replies take the array overload below. The archived
        // instruction counts were compared for this layout.
        void append(const char* s, size_t n) {
            char* p = reserve(n);
            if (!p) [[unlikely]]
                return;
            if (__builtin_expect(n > kInlineByteCopyMax, false))
                std::memcpy(p, s, n);
            else
                bytes_copy(p, s, n);
            advance(n);
        }
        void append(std::string_view s) { append(s.data(), s.size()); }
        // Array references preserve literal length at compile time, allowing short RESP replies
        // to inline their copy. The 16-byte bound leaves larger texts on the runtime append path.
        // Both overloads append the same bytes, excluding the terminating NUL.
        template <size_t N>
        __attribute__((always_inline)) void append(const char (&lit)[N]) {
            static_assert(N >= 1, "append() takes a string literal");
            if constexpr (N - 1 <= kInlineLiteralMax) {
                char* p = reserve(N - 1);
                if (!p) [[unlikely]]
                    return;
                __builtin_memcpy(p, lit, N - 1);
                advance(N - 1);
            } else {
                append(static_cast<const char*>(lit), N - 1);
            }
        }
        // About n bytes will follow (SmallBuf::expect). Where the output of a client is limited, its reply
        // is charged, and refused, as it grows.
        void expect(size_t n) {
            if (!bounded()) op_.reply.expect(n);
        }
        void push_back(char ch) {
            char* p = reserve(1);
            if (!p) [[unlikely]]
                return;
            *p = ch;
            advance(1);
        }

        // CODED REPLY. Records "the reply is this" instead of writing its bytes. Returns false
        // when this sink is not empty, so the caller must format bytes. That
        // is what keeps composition safe: EXEC writes its array header first, so every element
        // reply inside it sees a non-empty sink and takes the byte path, and the coded form can
        // only ever stand for a WHOLE reply.
        //
        // Setting a code DISARMS the direct region. A code is materialised at the fill buffer's
        // frontier at retire, and direct bytes live at that same offset; disarming means any
        // append that follows spills to op.reply, which retire emits AFTER the coded bytes. So
        // "code, then more bytes" and "bytes only" both keep RESP order, and the direct region
        // loses nothing -- the owner is writing into that very buffer either way.
        __attribute__((always_inline)) bool code(ReplyCode c, int32_t v = 0) {
            // Arming has its own unhinted branch: fused acquisitions arm each time, split
            // slots stay unarmed, and borrowed-MGET assembly may disarm mid-op. Combining
            // it with the unlikely nonempty test would bias all modes toward
            // the same answer. Keep the layout/branch decision in the decision log.
            if (!op_.reply_code_ok_) return false;
            if (__builtin_expect(op_.reply_code_ != 0 || (op_.aside_ && op_.direct_len != 0) ||
                                     !op_.reply.empty(),
                                 false))
                return false;
            op_.reply_code_ = static_cast<uint8_t>(c);
            op_.reply_ival_ = v;
            if (op_.aside_) op_.direct = nullptr;
            return true;
        }

    private:
        [[gnu::noinline]] char* reserve_limited(size_t n) {
            last_direct_ = false;
            if (op_.reply.failed()) return nullptr;
            // A skipped reply has no wire charge. It still uses physical
            // credit if its builder needs storage.
            auto& a = *op_.output_account();
            if (op_.reply_skip() && op_.reply.empty()) {
                a.give(op_.take_receipt());
                op_.direct = nullptr;
                op_.output_bound_ = false;
                return op_.reply.reserve(n);
            }
            if (!a.take(n)) {
                op_.reply.fail();
                return nullptr;
            }
            // Whatever is written of it, and whether it finds storage: this was taken.
            op_.set_receipt(op_.receipt() + n);
            return op_.reply.reserve(n, a.hard.load(std::memory_order_relaxed));
        }
        Op& op_;
        bool last_direct_ = false;
    };
    Sink sink() { return Sink(*this); }

    // "Has a handler already written a reply?" BOTH regions have to be consulted. A short reply
    // lands in the direct region and leaves `reply` empty, so `reply.empty()` alone reads as
    // "nothing written yet" and a caller that then emits its own fallback error puts TWO replies
    // on the wire, permanently shifting every later reply on that connection.
    bool replied() const { return !reply.empty() || direct_len != 0 || reply_code_ != 0; }

    // THE reply reset. Every caller that discards a half-written reply to put an error in its
    // place must drop the code too, or the discarded reply survives as five bytes the handler
    // no longer believes it wrote. One method so a future reset site cannot forget the field.
    void clear_reply() {
        if (auto* a = output_account()) a->give(take_receipt());
        reply.clear();
        direct_len = 0;
        reply_code_ = 0;
        reply_ival_ = 0;
    }

    bool has_scatter_state() const {
        return zc_ptr != nullptr &&
               (zc_shard == kScatterStateMarker || zc_shard == kScatterReplyMarker);
    }
    ScatterState* scatter_state() const {
        return has_scatter_state() ? reinterpret_cast<ScatterState*>(const_cast<char*>(zc_ptr))
                                   : nullptr;
    }
    void attach_scatter_state(ScatterState* state_) {
        zc_ptr = reinterpret_cast<const char*>(state_);
        zc_len = 0;
        zc_shard = kScatterStateMarker;
        aside_ = true;
    }
    void detach_scatter_state() {
        zc_ptr = nullptr;
        zc_len = 0;
        zc_shard = -1;
    }
    void mark_local_xshard() {
        zc_ptr = nullptr;
        zc_len = 0;  // the key that the gate of a save asks first
        zc_shard = kLocalXshardMarker;
        aside_ = true;
    }
    bool local_xshard() const { return zc_shard == kLocalXshardMarker; }
    void attach_multi_state(void* state_) {
        zc_ptr = static_cast<const char*>(state_);
        zc_len = 0;
        zc_shard = kMultiStateMarker;
        aside_ = true;
    }
    bool has_multi_state() const { return zc_ptr != nullptr && zc_shard == kMultiStateMarker; }
    void* multi_state() const { return has_multi_state() ? const_cast<char*>(zc_ptr) : nullptr; }

    bool has_blocking_state() const {
        return zc_ptr != nullptr && zc_shard == kBlockingStateMarker;
    }
    BlockingState* blocking_state() const {
        return has_blocking_state() ? reinterpret_cast<BlockingState*>(const_cast<char*>(zc_ptr))
                                    : nullptr;
    }
    void attach_blocking_state(BlockingState* state_) {
        zc_ptr = reinterpret_cast<const char*>(state_);
        zc_len = 0;
        zc_shard = kBlockingStateMarker;
        aside_ = true;
    }
    void detach_blocking_state() {
        zc_ptr = nullptr;
        zc_len = 0;
        zc_shard = -1;
    }

    // Notifications have two local slots: the ordinary non-borrow pointer and
    // the local-crossing marker plus pointer. The route marker is immutable
    // through attachment and abort; AOF, Rule-P and snapshot consumers still
    // need it after handlers emit their first event.
    bool has_notify_state() const {
        return zc_ptr != nullptr && (zc_shard == -1 || zc_shard == kLocalXshardMarker);
    }
    void attach_notify_state(void* state_) {
        zc_ptr = static_cast<const char*>(state_);
        zc_len = 0;
        if (!local_xshard()) zc_shard = -1;
        aside_ = true;
    }
    void detach_notify_state() {
        zc_ptr = nullptr;
        zc_len = 0;
        if (!local_xshard()) zc_shard = -1;
    }
    void* notify_state() const { return has_notify_state() ? const_cast<char*>(zc_ptr) : nullptr; }

private:
    // What the sink took from the account for this reply so far. A bound reply has no direct region
    // and no code; the words of those two hold it.
    uint64_t receipt() const {
        return uint64_t{static_cast<uint32_t>(reply_ival_)} << 32 | direct_cap;
    }
    void set_receipt(uint64_t n) {
        direct_cap = static_cast<uint32_t>(n);
        reply_ival_ = static_cast<int32_t>(static_cast<uint32_t>(n >> 32));
    }
    uint64_t take_receipt() {
        const uint64_t n = receipt();
        set_receipt(0);
        return n;
    }
    // The cold inline decoder stores Slices and their decoded bytes in one malloc block
    // at argv_heap_; shrink() and ~Op release both with the single argv free.
    friend struct RespInlineDecoder;
    static constexpr uint8_t kAtomicHazard = 1u << 0;
    static constexpr uint8_t kNoBorrow = 1u << 1;
    static constexpr uint8_t kResp3 = 1u << 2;
    static constexpr uint8_t kReplySkip = 1u << 3;
    static constexpr uint8_t kNoTouch = 1u << 4;
    static constexpr uint8_t kReadCut = 1u << 5;
    static constexpr uint8_t kReadLocal = 1u << 6;
    static constexpr uint8_t kClientBlocked = 1u << 7;
    // The hot pair is argc_ (reset/incremented by parsing, checked by execution) and argv_heap_
    // (tested by push_arg, every arg access, and oversized at retirement even when it is null).
    // The 16-byte argv header sits beside the first argument slots. At a 64-aligned base a GET's
    // header and two slots occupy 192..239. Every Op is cache-line aligned, so adjacent ROB
    // slots never share a line even when different owners execute them. argv_cap_ fills the
    // header's four-byte alignment gap; the 384-byte stride occupies six full cache lines.
    Slice* argv_heap_ = nullptr;
    uint32_t argv_cap_ = 0;
    uint32_t argc_ = 0;
    Slice argv_inline_[kInlineArgv];

public:
    // IO-owned routing snapshot. No owner reads this line.
    uint64_t wb_owners_lo = 0;
    uint8_t reserved_width_ = 0;
    uint8_t wb_class = 3;       // IO snapshot, independent of owner-mutated spec/retire hooks
    uint16_t wb_group_end = 0;  // low 16 bits of the exclusive IF/ID group end
    bool wb_group_valid = false;
    uint8_t wb_key_range = 0;          // first:2, step:2, last:4 (0 last = argc-1)
    uint16_t wb_route_shard = 0x7fff;  // low 15 bits: shard/unset; high bit: IO-attached scatter
    // Policy 2's connection cache lives in its current ROB head. The full head
    // generation validates it across retirement, slot reuse and connection moves.
    // Only IO writes it, even before Done; it shares no line with another Op.
    struct WbPrefix {
        uint64_t head = UINT64_MAX;
        uint64_t boundary = 0;  // last complete group end observed by this walk
        uint32_t bytes = 0;
        uint8_t count = 0;
        bool holding = false;
    };
    struct WbGroup {
        uint64_t owners[2];
        uint64_t slow;  // ROB slot bits, pruned only after acquiring Done
    };
    // The tail retains group metadata until its retirement. A held prefix uses
    // its head's cache, which cannot be this unfinished tail. Owners never touch
    // either structure; group formation happens after dispatch, before WB.
    union {
        WbPrefix wb_prefix{};
        WbGroup wb_group;
    };
    uint64_t wb_owners_hi = 0;
#if TOMO_STRICT_BUILD
    // UINT64_MAX is none: ROB ids start at zero and slots wrap independently.
    alignas(64) uint64_t ord_prev = UINT64_MAX;
    std::atomic<uint64_t> ord_x{0};  // fragments can draw concurrently on different owners
    uint32_t ord_dispatch_us = 0;
    uint8_t ord_flags = 0;
    // IO initializes; owners record their own gate passage atomically. In
    // particular ord_prev and ord_flags remain immutable after publication.
    std::atomic<uint64_t> ord_gate_owners[2]{};
    void ord_record_x(uint64_t ticket) {
        uint64_t old = ord_x.load(std::memory_order_relaxed);
        while (old < ticket &&
               !ord_x.compare_exchange_weak(old, ticket, std::memory_order_relaxed)) {
        }
    }
#endif
};

// Layout contract: the ROB uses a 64-aligned, 384-byte Op stride. New fields must fit that budget.
// Keep the operation stride fixed across builds.
static_assert(alignof(Op) == 64, "Op must keep neighbouring ROB slots on separate cache lines");
static_assert(offsetof(Op, state) < 64 && offsetof(Op, reply_ival_) < 64 &&
                  offsetof(Op, reply) < 64,
              "the first line holds what every command needs");
static_assert(offsetof(Op, direct) / 64 == 2 && offsetof(Op, zc_shard) / 64 == 2 &&
                  offsetof(Op, read_cut_hi) / 64 == 2,
              "the third line holds what few need");
#if TOMO_STRICT_BUILD
static_assert(sizeof(Op) == 448, "strict Op is exactly seven cache lines");
static_assert(offsetof(Op, ord_prev) == 384 && offsetof(Op, ord_x) == 392);
static_assert(offsetof(Op, ord_dispatch_us) == 400 && offsetof(Op, ord_flags) == 404);
#else
static_assert(sizeof(Op) == 384, "Op grew: pay for it inside the struct or re-run the 64c A/B");
#endif

}  // namespace tomo
