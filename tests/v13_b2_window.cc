// How far a connection is read ahead: every order in which a stream can be sent, received and parsed,
// against the real ReceiveCredit (src/net/recv_blocks.h). The proof is in docs/design/network-io.md.
//
// A run without an argument has to pass. With "no-extension" a receive never reaches past the window
// for a command that is larger than it, and has to fail: the connection waits for ever. The build
// against a header that adds visits up ($(B2_UNBOUND) in v13_b2.mk) has to fail as well: the window
// outgrows the parser.
#include "src/net/recv_blocks.h"
#include <cstdio>
#include <set>
#include <string_view>
#include <tuple>
#include <vector>

using namespace tomo;

namespace {
constexpr unsigned kVisit = 2;  // commands per visit, for the 64 of the reply window
bool extension = true;

struct State {
    ReceiveCredit credit;
    ReceiveCredit::Batch batch;
    uint32_t sent = 0, received = 0, parsed = 0;  // bytes of the stream so far
    uint64_t most = 0;                            // that one visit took
    bool partial = false;                         // the parser found the command in front incomplete
    auto key() const {
        return std::tuple(credit.allowance, credit.used, credit.last, credit.exhausted, credit.passed,
                          credit.mark, credit.several, batch.peak, batch.brought, sent, received, parsed, most, partial);
    }
    bool operator<(const State& o) const { return key() < o.key(); }
};

struct Stream {
    std::vector<uint32_t> ends, cuts;  // where commands end, and where the peer can pause: also inside one
    uint32_t largest = 0;
    explicit Stream(const std::vector<uint32_t>& sizes) {
        uint32_t at = 0;
        for (uint32_t n : sizes) {
            cuts.push_back(at + n / 2);
            cuts.push_back(at += n);
            ends.push_back(at);
            largest = std::max(largest, n);
        }
    }
};

const char* wrong(const Stream& stream, const State& s) {
    const uint64_t page = kRbufInitial, window = s.credit.allowance;
    if (window < page) return "a window below a page";
    if (window > std::max(page, 2 * s.most)) return "a window above twice the largest visit";
    if (s.received - s.parsed > 2 * std::max({page, s.most, uint64_t(stream.largest)}))
        return "read further ahead than two of the largest visit, command or page";
    return nullptr;
}

// All states that one step leads to.
std::vector<State> steps(const Stream& stream, const State& s) {
    std::vector<State> out;
    // The peer sends up to its next pause.
    for (uint32_t cut : stream.cuts)
        if (cut > s.sent) {
            out.push_back(s);
            out.back().sent = cut;
            break;
        }
    // A receive brings what is there, up to the room (IoLoop::receive_space, Client::commit_read).
    const uint32_t waiting = s.received - s.parsed;
    const uint64_t room = s.credit.room(waiting, s.partial && extension);
    if (const uint32_t n = std::min<uint64_t>(room, s.sent - s.received)) {
        State next = s;
        next.credit.queued();
        next.received += n;
        next.partial = false;
        out.push_back(next);
    }
    // A visit parses whole commands, at most kVisit (parse_and_dispatch, receive_frontier).
    if (waiting && !s.partial) {
        State next = s;
        unsigned taken = 0;
        size_t i = 0;
        while (i < stream.ends.size() && stream.ends[i] <= next.parsed) ++i;
        for (; taken < kVisit && i < stream.ends.size() && stream.ends[i] <= next.received; ++i, ++taken) {
            const uint32_t end = stream.ends[i];
            next.credit.admit(end - next.parsed, end < next.received, next.batch);
            next.parsed = end;
        }
        next.most = std::max<uint64_t>(next.most, next.parsed - s.parsed);
        if (next.received > next.parsed) {
            next.partial = taken < kVisit;  // it stopped at a command that is still arriving
            next.credit.left(next.partial, next.batch);
        } else if (next.credit.used || next.credit.exhausted || next.credit.allowance != kRbufInitial) {
            next.credit.next(next.batch);
        }
        out.push_back(next);
    } else if (!waiting && s.sent == s.received) {
        // The worker has nothing left to do (Client::receive_drain).
        State next = s;
        next.credit.drain(next.batch);
        if (next < s || s < next) out.push_back(next);
    }
    return out;
}
}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "no-extension") extension = false;
    const uint32_t page = kRbufInitial;
    size_t streams = 0, states = 0;
    for (uint64_t share : {uint64_t(UINT64_MAX), uint64_t(page)}) {
        memory_room::per_connection = share;
        // Six commands of a third of a page, a little more than a page, or five pages.
        const uint32_t sizes[] = {page / 3, page + page / 5, 5 * page};
        for (unsigned code = 0; code < 729; ++code) {
            std::vector<uint32_t> commands;
            for (unsigned i = 0, rest = code; i < 6; ++i, rest /= 3) commands.push_back(sizes[rest % 3]);
            const Stream stream(commands);
            std::set<State> seen{State{}};
            std::vector<State> open(seen.begin(), seen.end());
            while (!open.empty()) {
                const State s = open.back();
                open.pop_back();
                const char* why = wrong(stream, s);
                const auto next = steps(stream, s);
                if (!why && next.empty() && s.parsed != stream.ends.back()) why = "nobody can go on, and input is left";
                if (why) {
                    std::printf("FAIL window: %s. stream %u, sent %u, received %u, parsed %u, window %lu, "
                                "largest visit %lu\n", why, code, s.sent, s.received, s.parsed,
                                (unsigned long)s.credit.allowance, (unsigned long)s.most);
                    return 1;
                }
                for (const auto& n : next)
                    if (seen.insert(n).second) open.push_back(n);
            }
            ++streams;
            states += seen.size();
        }
    }
    std::printf("PASS window: %zu streams, %zu states, every order: at most twice the largest visit, and all is parsed\n",
                streams, states);
}
