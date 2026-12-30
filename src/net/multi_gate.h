// The part of a connection's MULTI session that the parser asks for on every frame.
//
// The session object outlives the transaction that made it, so that the next one reuses its
// storage. Its existence therefore says nothing about the connection's state: "is there a
// transaction to consult" is what open() answers, and nothing else does.
#pragma once
#include "../core/watch_list.h"

namespace tomo {
struct MultiExecState;

struct MultiGate {
    MultiExecState* pending = nullptr;  // prepared, but not yet published to owner queues
    bool active = false;                // between MULTI and EXEC or DISCARD
    WatchedKeys watched;

    // False: a frame that is no transaction command cannot be queued, refused, or
    // find watches to give up, and no command queued bytes.
    bool open() const { return pending || active || !watched.empty(); }
};
}  // namespace tomo
