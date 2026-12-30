// cmdmeta.h -- cold Redis command/subcommand introspection metadata.
//
// CommandSpec is the dispatch row and must stay compact.  This side table is built once at boot
// and is touched only by COMMAND/ACL introspection and COMMAND GETKEYS*.  Pipe-qualified
// subcommands live here without becoming executable top-level dispatch names.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "../base/slice.h"

namespace tomo {

class Op;
struct CommandSpec;
struct CommandMetadata;

struct CommandKeyMetadata {
    uint32_t argument = 0;
    uint16_t flags = 0;
};

enum class CommandMetadataKeysResult : uint8_t {
    Success,
    InvalidArguments,
    NoKeyArguments,
};

// Allocate the dense top-level command-id index. The generated immutable metadata itself is
// static storage; this vector is the only startup allocation added by the feature.
bool command_metadata_init(const CommandSpec* specs, size_t count);

const CommandMetadata* command_metadata_for(const CommandSpec& spec);
const CommandMetadata* command_metadata_lookup(Slice name);
const CommandMetadata* command_metadata_resolve(Op& op, uint32_t command_argument);
uint32_t command_metadata_size();
const CommandMetadata* command_metadata_at(uint32_t index);
uint32_t command_metadata_index(const CommandMetadata& metadata);
const CommandMetadata* command_metadata_subcommand(const CommandSpec& spec, Slice child);

Slice command_metadata_name(const CommandMetadata& metadata);
int16_t command_metadata_first_key(const CommandMetadata& metadata);
uint64_t command_metadata_categories(const CommandMetadata& metadata);
bool command_metadata_is_subcommand(const CommandMetadata& metadata);
bool command_metadata_is_container(const CommandMetadata& metadata);
bool command_metadata_arity_ok(const CommandMetadata& metadata, uint32_t argc);
// Transaction admission uses Redis's generated flags, including subcommand flags.
bool command_metadata_no_multi(Op& op);
bool command_metadata_write(Op& op);
// Redis's own rule for scripts, subcommands included.
bool command_metadata_noscript(const CommandMetadata& metadata);
// Redis's deny-oom classification (getCommandFlags): the generated "denyoom" flag, subcommands
// included, or for EVAL/EVALSHA/FCALL forms the declared script or function flags.
bool command_metadata_deny_oom(Op& op);
bool command_metadata_never_oom(const CommandMetadata& metadata);  // a write without DENYOOM
bool command_metadata_skip_monitor(Op& op);

// Append one complete 10-field COMMAND INFO row, including rich flags, ACL categories, tips,
// key specifications, and nested subcommands. A null metadata pointer appends protocol-native
// null. This is intentionally out of line in the cold feature translation unit.
void command_metadata_reply_info(Op& op, const CommandMetadata* metadata);
void command_metadata_reply_docs(Op& op, const CommandMetadata& metadata);

// Extract keys and their Redis key-spec intent. `command_argument` identifies the full command's
// name within op.argv (2 for COMMAND GETKEYS*). The returned argument indexes address op.argv.
CommandMetadataKeysResult command_metadata_collect_keys(Op& op, uint32_t command_argument,
                                                        const CommandMetadata& metadata,
                                                        std::vector<CommandKeyMetadata>& keys);

// For a command whose keys stand at places that only the number of arguments decides, visits what
// command_metadata_collect_keys would collect, in its order, without an Op or memory; stops when
// `visit` returns false. Returns false, having visited nothing, for any other command.
bool command_metadata_visit_fixed_keys(const CommandSpec& command, uint32_t argc, void* context,
                                       bool (*visit)(void*, uint32_t));
uint32_t command_metadata_key_flag_count();
const char* command_metadata_key_flag_name(uint32_t index);

}  // namespace tomo
