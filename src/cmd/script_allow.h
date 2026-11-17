#pragma once
#include "command.h"
namespace tomo {
inline bool script_legacy_name_allowed_at_boot(const char* command) {
    static constexpr const char* allowed[] = {
        "APPEND",
        "BITCOUNT",
        "BITPOS",
        "DECR",
        "DECRBY",
        "DEL",
        "EXISTS",
        "GET",
        "GETBIT",
        "GETRANGE",
        "GETSET",
        "HDEL",
        "HEXISTS",
        "HGET",
        "HGETALL",
        "HINCRBY",
        "HINCRBYFLOAT",
        "HKEYS",
        "HLEN",
        "HMGET",
        "HSET",
        "HSETNX",
        "HSTRLEN",
        "HVALS",
        "INCR",
        "INCRBY",
        "INCRBYFLOAT",
        "LINDEX",
        "LINSERT",
        "LLEN",
        "LPOP",
        "LPOS",
        "LPUSH",
        "LPUSHX",
        "LRANGE",
        "LREM",
        "LSET",
        "LTRIM",
        "PFADD",
        "PERSIST",
        "RPOP",
        "RPUSH",
        "RPUSHX",
        "SADD",
        "SCARD",
        "SISMEMBER",
        "SMEMBERS",
        "SMISMEMBER",
        "SREM",
        "SET",
        "SETBIT",
        "SETNX",
        "SETRANGE",
        "STRLEN",
        "TOUCH",
        "TYPE",
        "UNLINK",
        "ZADD",
        "ZCARD",
        "ZCOUNT",
        "ZINCRBY",
        "ZLEXCOUNT",
        "ZPOPMAX",
        "ZPOPMIN",
        "ZRANGE",
        "ZRANGEBYLEX",
        "ZRANGEBYSCORE",
        "ZRANK",
        "ZREM",
        "ZREMRANGEBYLEX",
        "ZREMRANGEBYRANK",
        "ZREMRANGEBYSCORE",
        "ZREVRANGE",
        "ZREVRANGEBYLEX",
        "ZREVRANGEBYSCORE",
        "ZREVRANK",
        "ZSCORE",
    };
    for (const char* name : allowed)
        if (!std::strcmp(command, name)) return true;
    return false;
}
inline bool script_name_is(const CommandSpec& spec, const char* name) {
    return !std::strcmp(spec.name, name);
}
// Boot rule: direct owner handlers for a fixed single key; reviewed pure keyless
// handlers; and the existing one-key forms of variadic direct handlers. Scatter
// placeholders cannot execute against a workbench, even when metadata says one key.
inline const char* script_exclusion_at_boot(const CommandSpec& spec) {
    if (spec.flags & CmdFlags::Blocking) return "blocking owner/IO continuation";
    if (spec.flags & CmdFlags::Transaction) return "transaction connection state";
    if (spec.flags & (CmdFlags::PubSub)) return "IO-owned delivery cannot join script commit";
    if (spec.flags & (CmdFlags::NoScript | CmdFlags::ScriptRoute)) return "script/control reentry";
    if (spec.flags & CmdFlags::ConnLocal) {
        for (const char* name : {"PING", "ECHO", "TIME", "LOLWUT", "ROLE", "LASTSAVE", "COMMAND", "PFSELFTEST"})
            if (script_name_is(spec, name)) return nullptr;
        return "connection or process control/introspection";
    }
    // OBJECT inspects the supplied shard (eviction forms are refused at dispatch);
    // PFDEBUG inspects/converts only its supplied HLL key.
    if ((spec.flags & CmdFlags::Admin) && !script_name_is(spec, "OBJECT") &&
        !script_name_is(spec, "PFDEBUG"))
        return "administrative surface (MEMORY includes process/allocator operations)";
    if (spec.flags & (CmdFlags::AllShards | CmdFlags::RandomShard | CmdFlags::ConfigRoute))
        return "whole database or special routing";
    if ((spec.flags & CmdFlags::CursorShard) && !(spec.flags & CmdFlags::SubcmdRoute))
        return "cursor/dynamic routing";
    if (spec.flags & CmdFlags::MultiShard) {
        for (const char* name : {"DEL", "UNLINK", "EXISTS", "TOUCH", "PFCOUNT"})
            if (script_name_is(spec, name)) return nullptr;
        return "scatter lowering required; may access additional keys";
    }
    if (spec.first_key > 0 && spec.last_key == spec.first_key && spec.key_step == 1)
        return nullptr;
    return "no reviewed direct single-key/keyless execution";
}
inline bool script_allowed_at_boot(const CommandSpec& spec) {
    return script_exclusion_at_boot(spec) == nullptr;
}
}
