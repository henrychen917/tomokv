// For tests that play the worker by hand. A command over several shards of one worker posts one task there, and
// the worker opens it into a part for each shard before it runs anything (xshard_open_unit).
#pragma once
#include <cstdint>
#include <cstdlib>
template <class Server, class Task, class Fn>
void each_part(Server& server, const Task& task, uint32_t self, Fn&& fn) {
    uint16_t shards[tomo::kMaxShards];
    bool moved = false;
    const uint32_t parts = xshard_open_unit(server, task, self, shards, moved);
    if (moved) std::abort();  // these tests move no shard
    if (!parts) fn(task);
    Task part = task;
    for (uint32_t i = 0; i < parts; ++i) {
        part.shard = static_cast<int16_t>(shards[i]);
        fn(part);
    }
}
