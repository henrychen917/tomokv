// server_tail.h — the introspection tail: OBJECT/MEMORY plus the CONFIG and COMMAND subcommands
// that the compatibility surface was still missing.
//
// Only the pieces t_server.cc has to call are declared here. Everything else is file-local: this
// translation unit is cold by construction and nothing in it may appear on the GET/SET path.
#pragma once
#include <cstdint>
#include <atomic>
#include "../base/slice.h"

namespace tomo {

class Op;
class Client;
class Server;
struct CommandSpec;

enum class WaitCommandResult : uint8_t { Error, Immediate, Unsatisfied };

// Validate WAIT's integer surface.  Unsatisfied means this standalone, replica-less server must
// defer the reply for timeout_ms (zero means forever); MULTI calls the ordinary handler and turns
// the same result into its required immediate integer element.
WaitCommandResult server_tail_prepare_wait(Op& op, uint64_t& timeout_ms, Client* client = nullptr);
void server_tail_reply_wait(Op& op, Client* client = nullptr);
bool server_tail_wait_ready(const Op& op, Client* client);
// SAVE, or a SHUTDOWN that saves, while a client move is past withdrawal. The capture would run on
// this IO, which may itself be one end of that move. The dispatcher leaves the frame unread until
// the move is over, so neither command is refused for load balancing.
bool server_tail_capture_waits(const Server& server, const Op& op);

// CONFIG subcommands owned by this file. Each returns false when `op` names a subcommand it does
// not handle, leaving the caller's own dispatch (GET/SET) and error reply untouched.
bool server_tail_config_subcommand(Op& op);
// Cold rewrite diagnostic, published for INFO server.
inline std::atomic<uint64_t> rewrite_normalized_values{0};
inline uint64_t config_rewrite_normalized_values() {
    return rewrite_normalized_values.load(std::memory_order_relaxed);
}

// COMMAND subcommands owned by this file: LIST / GETKEYS / GETKEYSANDFLAGS / HELP.
bool server_tail_command_subcommand(Op& op);

}  // namespace tomo
