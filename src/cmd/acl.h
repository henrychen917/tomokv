// acl.h -- ACL data model and narrow single-TU entry points. Bodies live in acl.inc.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace tomo {

class Client;
class IoLoop;
class Shard;
class Op;
class Server;
class ThreadCtx;
struct CommandSpec;
struct Config;
struct LoopSignals;
struct Slice;

inline constexpr uint32_t kAclDefaultUser = 0;
inline constexpr uint32_t kAclCommandWords = 4;
inline constexpr uint32_t kAclFutureCommandBit = 255;

enum AclPermFlags : uint32_t {
    AclAllKeys = 1u << 0,
    AclAllCommands = 1u << 1,
    AclAllChannels = 1u << 2,
};

enum AclUserFlags : uint32_t {
    AclUserEnabled = 1u << 0,
    AclUserDisabled = 1u << 1,
    AclUserNoPass = 1u << 2,
    AclUserSanitize = 1u << 3,
    AclUserSkipSanitize = 1u << 4,
};

struct AclSelector {
    uint64_t allowed_commands[kAclCommandWords] = {};
    uint32_t flags = 0;
    std::vector<std::string> key_patterns;
    std::vector<std::string> channel_patterns;
    std::vector<std::string> command_rules;
    // Allocated only by rules that address children. The bitmap is sized from
    // the generated metadata; an empty bitmap inherits the +/-@all baseline.
    std::vector<uint64_t> allowed_subcommands;
    std::vector<std::pair<uint32_t, std::string>> allowed_firstargs;
};

struct AclPerm : AclSelector {
    std::vector<AclSelector> selectors;
};

struct AclUser {
    std::string name;
    std::atomic<const AclPerm*> perm{nullptr};
    std::vector<std::array<uint64_t, 4>> passwords;
    uint32_t flags = AclUserDisabled;
    uint32_t index = 0;
    bool lent = false;  // of AclLent: nobody finds it by name
};

enum class AclDeniedReason : uint8_t { None, Command, Key, Channel, Auth };
enum class AclLogContext : uint8_t { Toplevel, Multi, Lua, Module };

bool acl_initialize(Server& server, const Config& config, std::string& error);
void acl_shutdown();
void acl_config_rewrite(std::string& output);
// True when the initialized ACL registry published the resulting admission state itself.
bool acl_update_default_requirepass(Server& server, Slice password);
bool acl_authenticate(Slice username, Slice password, uint32_t& user_index);
bool acl_find_user(Slice username, uint32_t& user_index);
bool acl_default_nopass();
const char* acl_username(uint32_t user_index);
void acl_set_pubsub_default(bool allchannels);
void acl_set_log_max_len(uint64_t max_len);
// One ACL LOG row for a command that the connection sent, inside MULTI or not.
void acl_log_denial(ThreadCtx& thread, const Client& client, AclDeniedReason reason, Slice object,
                    Slice username);
void acl_log_entry(ThreadCtx& thread, std::string client_info, AclDeniedReason reason,
                   AclLogContext context, Slice object, Slice username);
// Redis's full name of the command: `client|kill`.
std::string acl_command_full_name(Op& op);

// One guarded Wave-A/ACL dispatch call above subscriber-mode handling. True means a complete reply
// was published locally. `security_flags` is the one per-pass Wave-A/ACL latch.
bool acl_dispatch_entry(IoLoop& loop, Client& client, Op& op, uint32_t consumed,
                        uint8_t security_flags);
bool acl_finish_dispatch_denial(IoLoop& loop, Client& client, Op& op, uint32_t consumed,
                                AclDeniedReason denied, uint32_t denied_arg);
void acl_command_entry(IoLoop& loop, Client& client, Op& op);
// This worker drops its hold on the user's permission image. Each worker calls it for each change.
void acl_forget_held(uint32_t user_index);
void acl_broadcast_user_change(IoLoop& loop, uint32_t user_index, const AclPerm* permissions,
                               bool deleted);

bool acl_pubsub_channel_entry(Client& client, Op& op, bool pattern, ThreadCtx& thread);
bool acl_channel_allowed_any(const AclPerm& permissions, Slice channel, bool literal_pattern);
AclDeniedReason acl_check_queued(uint32_t user_index, const CommandSpec& spec,
                                 const std::vector<std::string>& argv,
                                 uint32_t* denied_arg = nullptr);
// The caller of a running script, named by the slot its Op carries: its live rules for one command
// of the script, and the error text of a denial, which is also counted and logged.
AclDeniedReason acl_check_script(uint32_t slot, const CommandSpec& spec, const Op& nested,
                                 uint32_t* denied_arg);
std::string acl_script_denial(ThreadCtx* thread, uint32_t slot, Op& nested, AclDeniedReason reason,
                              uint32_t denied_arg);
bool acl_reply_sort_option_denied(Op& op, AclDeniedReason reason, uint32_t denied_arg);
// Users that end with one transaction: the callers of its scripts, under the rules that its own
// commands will have made.
class AclLent {
public:
    AclLent() = default;
    AclLent(const AclLent&) = delete;
    ~AclLent();
    uint32_t add(const std::string& name, const AclPerm& permissions);

private:
    std::vector<uint32_t> handles_;
};

// Every command of an EXEC is checked with the permissions that its user has when it runs. The
// commands that touch data run before the ACL, AUTH, HELLO and CONFIG commands among them take
// effect, and an attempt can still abort. So the plan keeps the users as those commands will leave
// them. Without such a command it asks the registry and copies nothing.
class AclPlan {
public:
    explicit AclPlan(uint32_t user);
    ~AclPlan();
    AclDeniedReason check(const CommandSpec& spec, const Op& op, uint32_t* denied_arg);
    // The command that was just checked can change users, or who the connection is. If it will not
    // answer with an error, note() what it does.
    bool changes() const { return changes_; }
    void note(const Op& op);
    std::string username() const;
    // For Op::set_script_user.
    uint32_t script_user(std::unique_ptr<AclLent>& lent) const;

private:
    struct Ahead;
    Ahead& ahead();
    void login(Slice username, Slice password);
    uint32_t user_;
    bool changes_ = false;
    std::unique_ptr<Ahead> ahead_;
};
// Live ACL check of a parked command, by whichever thread is about to run it (or retire a reply
// it never executed for). True means it denied: the reply is now exactly that denial.
// `tell`: a denial is the reply, and stands in ACL LOG.
bool acl_recheck_blocking(Client& client, Op& op, ThreadCtx& thread, bool tell = true);

void cmd_acl(Shard& shard, Op& op);

}  // namespace tomo
