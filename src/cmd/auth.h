// auth.h -- narrow IO hook for requirepass's pre-dispatch connection gate.
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "../base/slice.h"

namespace tomo {
struct CommandSpec;
class Op;
bool auth_arity_reply(Op& op, const CommandSpec& spec, bool unauthenticated,
                      bool outer_rejected = false);
const char* auth_noauth_error(const Op& op);

class Client;
class IoLoop;
class Server;

// Called only after command lookup and arity validation, and only while requirepass is enabled.
// True means a complete NOAUTH reply was published locally.
bool auth_dispatch_entry(IoLoop& loop, Client& client, Op& op, uint32_t consumed);
void auth_publish_requirepass(Server& server, Slice password);
std::array<uint64_t, 4> auth_password_digest(Slice password);

// HELLO [version [AUTH user password] [SETNAME name] ...]. False: `error` is the answer.
struct HelloCall {
    int64_t version = 0;
    bool has_version = false, has_auth = false, has_name = false;
    Slice username, password, client_name;
};
bool auth_parse_hello(const Op& op, HelloCall& call, std::string& error);

}  // namespace tomo
