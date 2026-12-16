# Architecture

This document describes the implementation in `src/`. The central objects are
`Server` (process state and placement), `ThreadCtx` (one physical worker's
queues and local state), `Shard` (one owned part of the keyspace), `FlatStore`
(its table), `Client` (one connection), and `Op` (one issued command).

## Boot and thread modes

[main.cc](../src/main.cc) loads a configuration file, applies CLI overrides,
validates combinations, initializes hashing and the command registry, and
resolves placement. Snapshot/AOF validation and owner-side decoding finish
before listeners open. Boot failures stop initialization instead of exposing a
partially loaded keyspace.

[topology.h](../src/base/topology.h) intersects Linux CPU/cache topology with the
process affinity mask. [placement.h](../src/core/placement.h) assigns dense
thread IDs to CPUs and roles. When complete SMT pairs are available, selected
pairs must be complete and share a role. Shard count defaults to
`min(8 × initial executor count, 256)`; the router initially assigns shards
round-robin to executors.

| Mode | Mechanism | Entry points |
| --- | --- | --- |
| `1s` / `fused` (`tomokv`) | Every selected thread has IO and executor loop objects. A rotation does connection work, bounded executor work, and reply work. Ordinary commands, including commands for self-owned shards, enter task lanes. | [genthread.cc](../src/core/genthread.cc), `FusedExLoop` in [ex_loop.h](../src/core/ex_loop.h) |
| `2s` / `split` (`tomokv-split` only) | IO threads receive, parse, route, retire, and send. Executor threads own shards and execute tasks. Each selected thread has one active role. | [main.cc](../src/main.cc), [io_loop.h](../src/core/io_loop.h), [ex_loop.h](../src/core/ex_loop.h) |

**Split mode and FLIP live in the `tomokv-split` test build.** `TOMO_SPLIT_BUILD=1`
(`make tomokv-split`: `build/split/tomokv-split`, default engine only, never installed)
compiles split mode and the FLIP role controller in; the default build compiles them out.
`tomokv` is therefore fused only: `kSplitBuild` and `Server::thread_mode()` are compile-time
constants there, so every split-mode branch folds away; main's split runtime, the split IO
and executor loops, the split parse traversal (`pass_requests_split`), the FLIP controller
(`flipctl.cc`), the parse-pass workload fingerprints, the FLIP maneuver (planning, admission,
stage actions, output holds, session and liveness helpers, FLIP-stage listener hooks), the
FLIP report, `DEBUG FLIPCTL`/`FLIP-STAGE-HOLD`, the split drain statistics and the FLIP INFO
counters are `#if TOMO_SPLIT_BUILD` (INFO keeps the fused boot's constant FLIP witnesses). The FLIP-only members of `Server`, `IoLoop` and
`ThreadCtx` become inert padding of exactly their size, so every other member keeps its
offset. Two FLIP-named mechanisms stay in both builds because fused mode uses them: the stage
protocol (`flip_stage_`, `flip_epoch_`, `flip_ack_`, `flip_stage_owed`) that database
boundaries (SWAPDB) and the LB drains use, and the listener records (`FlipListenerState`,
`fliplisten.cc`) that `CONFIG SET port/bind/appendonly` rebinds use. The linked strict engine
is fused-only and compiles split mode and FLIP out the same way. `tomokv` refuses
`--thread-mode 2s` and `--flip-auto 1` at boot naming `tomokv-split`; `FLIP` replies with the
same refusal.

`1s` has no IO/executor ratio to change, so it rejects `--ratio`, `--flip-auto 1`,
and runtime `FLIP`. Both modes retain cross-thread owner dispatch. The optional
local-read lane exists in `1s` only: `--read-local 1` with `2s` is refused at boot. The long-read scheduler is also `1s` only: `2s`
executors are FIFO, and `--reorder 1` with `2s` is refused at boot. See
[configuration.md](configuration.md#threads-placement-and-execution).

The shipped posture is `thread-mode 1s` (`tomokv`'s only mode), `read-local 0`,
`key-lb 1`, `client-lb 0`, `wb-policy 2`, `net-incoming-cpu 1`, and `reorder 0`. Periodic snapshots use Redis's three clauses,
`save 3600 1`, `save 300 100`, `save 60 10000`.
Slowlog is armed: `slowlog-log-slower-than 10000`, `slowlog-max-len 128`,
and `latency-monitor-threshold 0`. These are defaults, not a benchmark configuration.

## Ownership and routing

[shard.h](../src/core/shard.h) defines the hash-bucket router and shard state.
Hashing selects a bucket, the bucket selects a shard, and the server's published
owner map selects its current executor. A `FlatStore` is a physical ownership
unit: moving only part of one store to another writer is rejected.

Only the current owner mutates a shard's keyspace. Tasks check ownership and
forward stale routes through owner channels. A migration changes routing,
thread shard lists, and owner publications at a quiescent boundary; it does not
rehash or copy the shard's dataset.

Ownership includes every pointer into per-owner state. In particular,
`Server::transfer_shard_quiesced` and `transfer_bucket_range_quiesced` call
`adopt_read_local_retire_sink` before publishing the new owner. The sink's
retirement context and block-cache pointer therefore change inside the same
critical section. Later executor refreshes rebind other loop-local services;
they are not a substitute for this ownership-edge rebind.
See [server.h](../src/core/server.h) and [read_local.h](../src/core/read_local.h).

## Command and reply path

```mermaid
flowchart LR
    C[Client socket] --> N[Connection IO: receive and parse]
    N --> Q[Route to owner task lane]
    Q --> E[Owner executes against its shard]
    E --> R[Complete the Op in its ROB]
    R --> W[Connection IO: retire and send]
    W --> C
    N -. Eligible GET or MGET in fused mode .-> L[Local read lane]
    L --> R
```

1. [conn.h](../src/net/conn.h) owns the receive buffer and connection state.
   [resp.h](../src/net/resp.h) parses command arguments as slices into that
   buffer. [commands.cc](../src/cmd/commands.cc) builds the case-insensitive
   registry from each command family's `CommandSpec` table. Flags and key
   metadata select routing, ACL checks, blocking, scripting, and scatter paths.
2. The IO loop reserves an `Op` in the connection's reorder buffer and publishes
   a `Task` to the owner. [op.h](../src/exec/op.h) holds arguments, execution
   state, and reply storage; [thread.h](../src/core/thread.h) defines the task
   and channel relationships. Full queues apply backpressure.
3. [masked_queue.h](../src/exec/masked_queue.h) supplies one consumer-owned task
   allocation partitioned into private SPSC producer lanes. Each lane publishes
   initialized slots with release/acquire ordering. Its geometry changes only
   after all claimed tasks retire during a quiescent role change. Completion,
   borrowed-value release, and client-transfer channels use
   [exqueue.h](../src/exec/exqueue.h).
4. The executor runs the handler on its shard, records any persistence and
   notification work, and publishes completion. Readiness masks and wakeups
   prompt IO to inspect completed operations. Parking paths also check actual
   queues; notification hints are not the sole evidence of pending work.
5. [rob.h](../src/net/rob.h) retires completed replies in issue order, even if
   owners finish out of order. [wb.h](../src/net/wb.h) stages reply bytes and
   iovecs and handles partial sends. IO owns socket submission and completion.
   A connection with more than one command in flight is served when one of
   these holds ([wb_rule.h](../src/core/wb_rule.h), `defer`): a pipeline of at
   most 16 is complete (for up to three visits); a contiguous Done prefix covers
   half of what is in flight; the ready replies amount to 512 reply units, a
   reply counting at most 71 bytes (one 64-byte bulk reply), so that the rule
   means "eight replies" at every value size; or 16,384 raw bytes are ready,
   so one large reply never waits. Bytes already staged keep their 512-byte
   escape.

The default [uring.h](../src/net/uring.h) uses a ring per worker, including
executor wakeups. With `net-io epoll`, [epoll.h](../src/net/epoll.h) handles
network readiness and tagged eventfd mailboxes replace cross-ring messages.
[tls.cc](../src/net/tls.cc) owns OpenSSL state and attempts kernel TLS where
possible, with a userspace fallback. TCP listeners use IPv4 and `SO_REUSEPORT`;
[unix_listener.h](../src/net/unix_listener.h) owns the optional Unix socket.

### Fused executor drain

A fused worker must return to its own connections even if other workers keep
refilling its inbox. In both engines, the ordinary task drain in
[ex_loop.h](../src/core/ex_loop.h) has a fixed 1,000 µs budget per call
(`kFusedDrainBudgetUs` in [config.h](../src/core/config.h)). The masked pass
and the unmasked idle audit use the same [drain](../src/core/fused_drain_budget.h).
It reads the monotonic clock on entry, after setup and once per nonempty
batch. Each batch sample checks the deadline and starts the next interval.
A final sample includes any trailing probes or notification repair in the
reported maximum.

As in 1.2, a fresh scan starts at producer zero and visits lanes in increasing
order. A masked scan takes each notification word just before visiting its
producers. The idle audit clears all words up front and probes every lane.
The worker gathers tasks in FIFO order within each lane, filling batches of
32 across lane boundaries. A full batch runs through `exec_batch` before its
last receive retires. A partial tail runs after the scan has finished.

On a deadline hit the worker restores any unfinished lanes and checks all
lane depths for quiet refills. It ORs the flags back so concurrent notifications
survive. If the scan was interrupted and work remains, the worker resumes
after the last producer served, advancing one position from the prior start
on an exact wrap or setup expiry. A batch averaging more than 50 µs per task
reduces the next batch to one. Below 50 µs the cap doubles up to 32. Equality
leaves it unchanged. This includes gathering, execution and scheduling delay.
The cursor and cap stay with the physical worker until the scan finishes.
Even if a partial tail exceeds the deadline, arrivals during that tail get
a fresh scan.

One batch can cross the deadline. For example, a first batch of 32 tasks at
2 ms each can occupy the worker for 64 ms. Individual commands run until they
finish or yield. Exit bookkeeping takes additional time. A rotation can make
several drain calls, and retries, snapshot work, interleaved local reads and
the active reorder scheduler have separate service rules. The budget therefore
gives no upper bound on reply latency. See the [INFO counters](info.md#fused-drain-statistics-in-121).

### Long commands

The yielding paths are command-specific. `BITCOUNT` runs in slices of 262,144
bytes in both modes. Aligning the step function to 64 bytes keeps its word
loop in one instruction cache line in both release engines. `SCAN` runs in
slices of 128 entries in `1s` ([long_yield.h](../src/cmd/long_yield.h),
[ex_long_yield.inc](../src/core/ex_long_yield.inc)). Between slices the owner
returns to its loop, and the suspended command is resumed by the long-command
service of each rotation. The service follows one rule
([long_yield_budget.h](../src/core/long_yield_budget.h), `kLongYieldRule`): with
`S` the time since the previous service ended and a quantum `Q` of 50 us, long
work is guaranteed `min(S, Q)` and may continue up to `max(S, Q)` while no
short work is visible. With `reorder 0`, entries already prepared in the ring
(reply sends, wake-ups) are submitted before the service, and that time counts
toward `S`.

`--reorder 1` (`1s` only) extends this to long reads that cannot be sliced
([reorder_held.h](../src/core/reorder_held.h), `held_owner_service` in
[reorder.cc](../src/core/reorder.cc)). The parser stamps each ordinary
single-owner command Short or Long from a table learned at run time
([reorder_learn.h](../src/core/reorder_learn.h): execution times sampled per
command and argument shape; Long when a quarter of the samples are at least
eight times the typical point command and at least 8 us). An owner that has
executed short work within the last 10 ms does not run a long read-only command
on arrival: it keeps it, and the read-only commands of the same connection that
follow it on that owner, in a private queue, and admits them later through the
ordinary execution path under the same service rule. From 32 held entries the
guarantee is `min(held / 32, 4, level)` quanta per rotation whatever short work
is visible; the level rises by one per 100 ms that the queue stays that deep
and decays the same way, so a short burst of long reads is absorbed at the
lowest level and sustained pressure reaches the highest.

With held commands still queued, an idle io_uring worker can continue past
either budget. Before each extra unit it checks for new work, pending IO,
retries, local reads and transitions. It stops taking extra units once 1 ms
has elapsed since service began. Epoll needs a poll to see new socket input,
so it skips this extra service. If long reads exceed capacity, their queue
can grow even while short commands on other connections stay fast.

A command that cannot be held admits that connection's held commands first.
Special commands drain that connection's held work. Snapshot preparation
and shutdown drain the owner's held work. Held commands prevent a
[shard move](#runtime-rebalancing). Replies still retire in issue order. With `--reorder 1`
write-back serves a connection's ready replies at once when the next reply
belongs to a command the parser stamped Long. None of these budgets is a
wall-time latency guarantee because a handler that cannot yield runs to its end.

## Storage and reclamation

[flatstore.h](../src/store/flatstore.h) is an open-addressed table with 64-bit
slots containing a pointer, hash tag, and tombstone bit. Normal incremental
rehashing uses current and old tables; lookups inspect both and migration moves
slot words. [kvobj.h](../src/store/kvobj.h) stores a small header, optional key
length and expiry fields, key bytes, and an inline value, integer, or external
pointer. Newly built noninteger strings through 192 bytes embed in the object.
With no memory limit, lengths 193..1,024 can embed when allocator-rounded
single-block cost fits `embed-budget` (default 25 percent above header-plus-value
cost); zero allows only free embedding. Any nonzero `maxmemory` disables
embedding above 192 bytes, including during boot recovery. There is no pressure
switch or hysteresis. Existing objects retain their layout until rebuilt;
eligible in-place updates can retain it. At budget 25, APPEND on an existing key,
SETRANGE and bit mutations materialize external storage. Compact collections
retain their separate 192-byte embedding limit. The fused parser prebuilds
remote SET/MSET values only above 8 KiB and when read-local is unarmed
([l4prebuild.cc](../src/cmd/l4prebuild.cc)); otherwise the owner constructs them.


[typeval.h](../src/store/typeval.h) defines compact collection storage and
per-type backing objects. Command-family files own expanded representations,
mutations, accounting, and serialization hooks:

| Family | Source |
| --- | --- |
| Strings and general key operations | [t_string.cc](../src/cmd/t_string.cc) |
| Hashes | [t_hash.cc](../src/cmd/t_hash.cc), [t_hash_ttl.cc](../src/cmd/t_hash_ttl.cc) |
| Lists | [t_list.cc](../src/cmd/t_list.cc) |
| Sets | [t_set.cc](../src/cmd/t_set.cc) |
| Sorted sets and geospatial operations | [t_zset.cc](../src/cmd/t_zset.cc), [t_zset_ops.cc](../src/cmd/t_zset_ops.cc), [geo.cc](../src/cmd/geo.cc) |
| Streams and consumer groups | [t_stream.cc](../src/cmd/t_stream.cc), [t_stream_groups.cc](../src/cmd/t_stream_groups.cc) |

Local foreign readers decode
strings only; collection internals remain owner-side. Expiration uses lazy
checks and bounded owner-side attention to key and hash-field deadlines.
[store_ttl.h](../src/store/store_ttl.h) distinguishes a reserved deadline slot
from a live TTL. [t_hash_ttl.cc](../src/cmd/t_hash_ttl.cc) implements hash-field
expiration. [eviction.h](../src/store/eviction.h) names the policies; store code
does sampling and eviction against each shard's share of `maxmemory`.

In the ordinary unarmed path, the owner can overwrite eligible string storage
in place. Arming local reads selects immutable replacement for ordinary string writes.
Aligned integer and deadline word-publication paths are exceptions in this
source; see [Reader contract](ARCHITECTURE.md#local-reads). Old objects and detached tables enter an owner-private retire
ring. Threads publish quiescence once per fused rotation, after consuming their
captured foreign pointers. A sealed batch can be reclaimed only after all active
participants have passed its retirement epoch; parked participants hold no such
pointers. This is quiescent-state-based reclamation (QSBR), not per-read
enter/leave registration. See [read_local.h](../src/core/read_local.h) and
[read_local_reclaim.h](../src/store/read_local_reclaim.h).

[kv_block_cache.h](../src/store/kv_block_cache.h) reuses eligible blocks only
after the grace period. Its allocation and free lists are owner-private.
Borrowed reply buffers have a separate lifetime: the store's borrow registry
retains a value until send completion or cancellation, and IO routes its release
back to the owner. `zc-min` controls this copy-avoidance threshold. It means
avoiding an application reply copy, not a promise of a kernel zero-copy send.
Local-read replies copy their data before the rotation ends and retain no foreign
store pointer in socket work.

## Ordering and atomicity

By default (`--strict-order 0`), commands on the same key keep their order and
connections read their own writes unless another client changes the key. This
applies across the server, including owner execution with read-local disabled.
Pipelined commands on different keys can take effect out of order, as in
Dragonfly; Redis preserves connection order. Whole-keyspace and session commands
keep their place: DBSIZE, KEYS, SCAN, FLUSH*, SWAPDB, SELECT, MULTI/EXEC, PUBLISH,
WAIT, zero-key scripts and other broad routes wait for preceding commands.
PUBLISH allows consecutive publications to overlap, then holds the following
non-publication command until every outstanding publication completes. Different
channel homes can deliver consecutive publications in either order. This costs
throughput when pipelines mix writes and PUBLISH while subscribers exist.

With `--strict-order 1` the server runs its strict engine, selected inside the
same `tomokv` executable at boot: the same engine built with strict ordering, so
each connection's writes take effect in the order they were sent and multi-key
reads observe one instant. See [Strict order](#strict-order) at the end of this
section.

In both modes, an observer's IO appends asynchronous RESP3 pushes (tracking
invalidations, keyspace events and pub/sub) when it drains its inbox. A reply
reflecting a later write can arrive before the push of an earlier write. This is
a documented limitation; Redis appends pushes synchronously. Cross-shard commands at `atomic 0` retain their documented
per-command atomicity limits (strict order requires `atomic 1`).

Reply order and execution visibility are separate mechanisms. The per-connection
ROB has a 64-operation window and allocates `Op` storage in chunks of eight.
`dispatch_id == flush_id` is its quiescence test. Ordered retirement also keeps
argument slices alive until their last consumer finishes. Receive buffers and
connection transfers respect those lifetimes.

[xshard.cc](../src/cmd/xshard.cc) includes
[scatter_engine.inc](../src/cmd/scatter_engine.inc),
[xshard_commands.inc](../src/cmd/xshard_commands.inc), and
[atomics_glue.inc](../src/cmd/atomics_glue.inc). They classify each command's
keys, prepare arena-backed scatter state, group work by shard and owner, and
assemble one final reply. Read/probe and mutation phases differ by command;
owner-to-owner follow-up tasks preserve the single-writer rule. A same-shard
shortcut avoids a distributed group where the command permits it. The IO-owned
[ScatterArenaPool](../src/cmd/xshard.h) recycles state after retirement.

An atomic group normally needs a credit from the shared window. When it
fills, a connection with no group in flight can borrow a credit. If bytes
follow an atomic MSET in the input buffer, the default engine first allows
up to 4 ms from queue entry for normal credits to return. This gives the
parser a chance to group several replies in one send. The strict engine
keeps the immediate waiver. See [atomic admission](configuration.md#atomic-admission).

With `atomic 1`, grouped mutations install candidates on participating owners
while their shared commit epoch remains undecided. Owner-private `AtomicEntry`
records retain displaced values and reference the group's decision words. One
published group ticket makes its installed effects logically visible together.
Read cuts name a committed epoch; owner-side resolution chooses a version at
that cut and accounts for the originating connection's program order. Published
read floors retain versions until every relevant reader has finished. Physical
collapse is later owner work. See [atomic_mvcc.h](../src/store/atomic_mvcc.h),
[flatstore_atomic.inc](../src/store/flatstore_atomic.inc), and the commit/read-floor
machinery in [server.h](../src/core/server.h). A recorded one-owner multi-key
write unit now retains history for every declared key, so a reader holding a
cut sees the unit all-or-nothing; read-only units do not create this write history.

`atomic 1` is the default since 1.1.2. `atomic 0` leaves ordinary multi-shard mutation waves without that group-wide
visibility guarantee, including when MSET races a claim-first script. It does
not remove the mechanism: `EXEC` and writing cross-shard scripts force admission
when they require a group. A read fanout can
hold a common cut even with the public atomic switch off.

[multi.inc](../src/cmd/multi.inc) owns transaction queuing, WATCH state,
execution, and aggregate replies. A transaction fragment encountering an older
undecided unit from the same connection parks before execution; it must not
begin a handler and discover its ordering dependency midway through it.
The version resolver repairs same-connection ordering without imposing a total
order on unrelated clients. Conflicting writes can replace a client's earlier
value; this is distinct from returning its own stale version.

[scripting.cc](../src/cmd/scripting.cc) embeds Lua and enforces declared keys.
Ordinary script bodies have no instruction-count ceiling. The hook runs every
1,000 VM instructions: it checks kill requests, shutdown and elapsed time.
After `busy-reply-threshold` (default 5,000 ms), a process-wide busy word causes
all IO threads to reject eligible new commands with `BUSY`. The running thread
services restricted IO from its hook at most once per millisecond. A native
call must return before that hook can act. Already-dispatched commands and
connections with unfinished ordering barriers can wait silently; this is not
Redis's threshold-time response for a command already waiting on the owner.
`SCRIPT KILL` targets EVAL and `FUNCTION KILL` targets functions; written bodies
are unkillable. Threshold zero disables busy eligibility, not execution.
[script_busy.inc](../src/core/script_busy.inc) permits the control commands and
`SHUTDOWN NOSAVE` while busy. [functions.cc](../src/cmd/functions.cc) applies a
separate 500 ms deadline to FUNCTION LOAD, RESTORE and first-use library
materialization; boot snapshot/AOF library recovery has no such deadline.

A cross-shard script runs in one of two ways. **Claim-first** (PLACE, RUN, APPLY) is the
ordinary one: each participating owner, in its first invocation, builds the script's claims
on its keys, checks for blind multi-key groups (a completing group is waited for; a crossing
one makes the script restart), places the claims and reads into a private workbench. There is
no barrier that waits for every participant to arrive. When all participants have read, the
Lua body runs once on the coordinator's owner in fused mode or on the
connection's IO thread in split mode, and
one APPLY wave installs its writes under a single decision. Crossing blind
multi-key groups can restart placement; sustained contention has no bounded
completion-time guarantee. The **optimistic** path
(PIN, READ, RUN, VALIDATE, APPLY) pins declared keys, reads a common cut into a private
workbench, runs Lua, validates, and applies through owner tasks. Reservations force
intervening writes to leave detectable version history. A multi-shard `MULTI`/`EXEC` uses
the same claims and blind-group checks, but retains an arrival barrier in
**both** modes. The attempted fused one-wave EXEC was reverted because it could
wait behind its own connection's earlier write. All participants must also
finish placement and WATCH validation before any queued command executes.
Script conflict retries and staging limits are derived in `Server`.

[blocking.inc](../src/cmd/blocking.inc) registers waits with shard owners while
IO keeps responses pending. When one EXEC or script readies several keys on a
single shard, waiters are served in ready-key order. There is no global
ready-key order across shards. Deferred pops now emit keyspace notifications;
notification order against a rival script writer and SLOWLOG ordering around a
woken BLPOP remain limitations. Internal blocked-move continuations also prune
stale cut-window FIFO membership before retrying admission.

### Strict order

`--strict-order 1` selects the strict engine at boot (fused mode and `atomic 1`
only; start-up and requirements are in
[session ordering](configuration.md#session-ordering)). The strict engine is the
same source compiled with strict ordering (`TOMO_STRICT_BUILD`) and linked into
the one `tomokv` executable beside the default engine, in its own namespaces
(`tomo_strict`, `tomo_strict_db0`). Selection happens once, in-process, right
after the configuration file and command line are resolved and before any
thread, listener or table exists; only one engine ever runs in a process. It
runs the same engine design: the same owners, pipelines, read-local lane and
atomic groups. It adds one constraint on writes and makes multi-key reads
instantaneous. Below, a *write*
is any command that may modify keys (SET, INCR, MSET, DEL, a writing EXEC or
script, ...), a *read* only reads keys, `;` separates pipelined commands, `⇒`
means that the client waits for the reply before it sends the next command, and
`‖` separates connections.

1. **A connection's writes are performed in order.** A write takes effect for
   every client only after the connection's previous write has taken effect for
   every client, so no client sees a later write of a pipeline without the
   earlier ones. A write's reply means that the write is visible to every
   client, not merely applied by its shard owner.
2. **Reads are relaxed.** Pipelined reads of different keys may execute, and
   observe values, in any order. A read pipelined after a write to another key
   may run before that write takes effect, and a write pipelined after a read of
   another key may take effect before that read runs. Waiting for a reply orders
   everything sent afterwards after that command. A connection always reads its
   own writes, including unacknowledged ones earlier in the same pipeline.
3. **Writes are multi-copy atomic, and causality is transitive.** A write
   becomes visible to all clients at one instant, so two clients never disagree
   about which of two writes became visible first. Order established by waiting
   for a reply carries across connections, clients and channels outside the
   server: if a client sees a value (or a write's reply) and only then tells
   another client, on another connection, through pub/sub or out of band, that
   client also sees the value and every write ordered before it.
4. **Coherence counts overwrites.** Each key behaves as sequentially consistent
   memory: no client sees a key return to an older value. Replacing another
   connection's value orders like reading it: a write that overwrote a value is
   ordered after that value's write and after every write that connection made
   before it.

Every command is one atomic event, including MSET, multi-key DEL and UNLINK,
MULTI/EXEC and scripts. Commands that read several keys read all of them at one
instant: MGET; EXISTS and TOUCH; SUNION, SINTER, SDIFF and SINTERCARD; ZUNION,
ZINTER, ZDIFF and ZINTERCARD (the forms without STORE); LCS; PFCOUNT; SORT
without STORE and SORT_RO, including their BY and GET keys; XREAD, also when a
blocked XREAD is served; read-only MULTI/EXEC; EVAL_RO, EVALSHA_RO and
FCALL_RO; and the whole-keyspace reads KEYS, DBSIZE, RANDOMKEY and the keyspace
section of INFO. Such a read never returns part of an atomic command, and never
returns a connection's later write together with an older value of a key that
connection wrote earlier. Each SCAN call is one instant; a complete cursor
traversal is not a snapshot. An EXEC aborted by WATCH replies only after the
write that aborted it is visible to every client. PUBLISH and SPUBLISH start
only after the connection's earlier writes are visible to every client, so a
subscriber that reads after receiving the message sees them.

In hardware terms this is the other-multi-copy-atomic model of ARMv8 with a
store barrier between consecutive writes of a connection and a full barrier plus
dependency at every reply wait, extended to atomic multi-key commands.
Formally: on each key, program order on that key, reads-from, coherence order
and from-read are acyclic; the read and write of a read-modify-write are
adjacent in coherence order and no command is observed in part; write-to-write
program order, reply waits and the reads-from, coherence and from-read edges
between different connections are acyclic together; and each multi-key read is
a single instantaneous event.

The litmus tests below name connections A to D; keys start empty (read as 0)
and live on different shards. "Default" is `--strict-order 0` with `atomic 1`.

| Test | Program | Outcome | Strict | Default |
|---|---|---|---|---|
| MP | A: `SET a 1; SET b 1` ‖ B: `GET b ⇒ GET a` | b=1, a=0 | Forbidden (rule 1) | Possible when a's owner runs late |
| MP with overwrite | A: `SET a 1; SET b 1` ‖ B: `SET b 2`, replacing A's b ‖ C: `GET b ⇒ GET a` | b=2, a=0 | Forbidden (rule 4) | Possible |
| WRC | A: `SET x 1` ‖ B: `GET x ⇒ SET y 1` ‖ C: `GET y ⇒ GET x` | B reads x=1; C reads y=1, x=0 | Forbidden (rule 3) | Forbidden for plain writes; possible when B's step is a read-modify-write such as INCR while another atomic commit holds visibility back |
| ISA2 | A: `SET x 1; SET y 1` ‖ B: `GET y ⇒ SET z 1` ‖ C: `GET z ⇒ GET x` | y=1, z=1, x=0 | Forbidden (rules 1, 3) | Possible |
| Hand-off | A: `SET a 1` ⇒ tells B by any channel ‖ B: `GET a` | a=0 | Forbidden (a reply means visible) | Possible only while another atomic commit holds visibility back |
| Read your writes on another connection | A: `SET a 1` ⇒ second connection: `GET a` | a=0 | Forbidden | Possible only while another atomic commit holds visibility back |
| Coherence across connections | A: `GET a` returns 1 ⇒ second connection: `GET a` | a=0 | Forbidden (rule 4) | Forbidden |
| SB with waits | A: `SET x 1 ⇒ GET y` ‖ B: `SET y 1 ⇒ GET x` | both 0 | Forbidden (rules 1, 3) | Possible only while another atomic commit holds visibility back |
| IRIW with waits | A: `SET x 1` ‖ B: `SET y 1` ‖ C: `GET x ⇒ GET y` ‖ D: `GET y ⇒ GET x` | C: x=1, y=0; D: y=1, x=0 | Forbidden (rule 3) | Forbidden |
| 2+2W | A: `SET x 1; SET y 2` ‖ B: `SET y 1; SET x 2` | final x=1, y=1 | Forbidden (rules 1, 4) | Possible |
| R | A: `SET x 1; SET y 1` ‖ B: `SET y 2 ⇒ GET x`, B's write replacing A's | x=0 | Forbidden (rules 1, 4) | Possible |
| S | A: `SET x 2; SET y 1` ‖ B: `GET y ⇒ SET x 1`, B reading y=1 | final x=2 | Forbidden (rules 1, 4) | Possible |
| INCR reveal | A: `SET x 1; SET y 1` ‖ B: `INCR y ⇒ GET x` | INCR returns 2, x=0 | Forbidden (rules 1, 4) | Possible |
| MP, pipelined reader | A: `SET a 1; SET b 1` ‖ B: `GET b; GET a` | b=1, a=0 | Allowed (rule 2) | Allowed |
| SB, pipelined | A: `SET x 1; GET y` ‖ B: `SET y 1; GET x` | both 0 | Allowed (rule 2) | Allowed |
| LB, pipelined | A: `GET x; SET y 1` ‖ B: `GET y; SET x 1` | both 1 | Allowed (rule 2) | Allowed |
| MGET of ordered writes | A: `SET a 1; SET b 1` ‖ B: `MGET b a` | b=1, a=0 | Forbidden (one instant) | Possible |
| Torn atomic group | A: `MSET a 1 b 1` ‖ B: `MGET a b` | a=1, b=0 | Forbidden | Forbidden |

The allowed rows stay allowed when the keys hold versions left by atomic
commands such as MSET. With `read-local 1`, one connection's local GETs run in
its program order, so the pipelined-reader outcome needs its first read to go
to an owner (for example, because that key holds versions).

| | Default (`--strict-order 0`) | Strict (`--strict-order 1`) |
|---|---|---|
| Same-key commands of a connection | In order | In order |
| Writes to different keys in one pipeline | May take effect in any order | Take effect in the order sent |
| A write's reply means | Applied by its owner; snapshot readers can miss it while another atomic commit is in flight | Visible to every client |
| Reads of different keys in one pipeline | Any order | Any order |
| Multi-key reads | Never split an atomic command; may pair a newer write of a pipeline with an older value of a key it wrote earlier | One instant |
| Modes | `1s` (`2s` only in `tomokv-split`), `atomic` 0 or 1 | `1s`, `atomic 1` |

**Costs.** These are design expectations; measured costs are in the
[1.2 release notes](RELEASE-1.2.md#strict-mode). Single-key reads take the same path as in default mode, with slightly
larger per-command bookkeeping. A write that is pipelined behind an unfinished
write of its connection waits, before it changes anything, until that write is
performed, so consecutive writes to different shards form a chain that costs
about one owner hop and one wake-up per link. Pipelined write-heavy traffic and
MSET pipelines therefore lose much of their overlap. Writes sent one at a time,
each after the previous reply, pay almost nothing extra. A write's reply also
waits until the committed prefix of atomic tickets covers the write; this
matters only for writes that create versions (atomic groups, writes to keys
that hold versions) while older atomic commits are still in flight. A multi-key read collects
its keys, then checks that none of the keys it returned has changed; only a
change to one of those keys (or a FLUSH, SWAPDB or DEBUG RELOAD of its shard)
makes it retry. Commits to other keys, other readers, owner maintenance and TTL
keys elsewhere on the shard do not. After two failed checks it reads under read
claims, like a transaction; those claims hold expiry back only for the claimed
keys (eviction on a shard pauses while any claim there is held, and a reader of
the whole keyspace still holds its shards entirely). A read whose keys all live
on one shard and that finishes in one owner step needs no check. A read-only
multi-key read draws no commit ticket once the server has committed its first
atomic ticket. In a pipeline, MGET, EXISTS, TOUCH, SUNION, SINTER, SDIFF,
SINTERCARD, ZUNION, ZINTER, ZDIFF, ZINTERCARD, LCS and PFCOUNT wait only for the
connection's earlier commands that may touch one of their keys (including
earlier local GETs still pending), and hold back only later commands that may
touch one of their keys: a later single-key command on another key, or a
keyless command that writes nothing, proceeds at once. Later multi-key,
script, transaction, blocking and whole-keyspace commands wait. KEYS, DBSIZE,
RANDOMKEY, SCAN, SORT, SORT_RO, XREAD and keyspace INFO wait for all earlier
commands of the connection to finish, and all its later commands wait for
them. With `read-local 1`, GET and the hash reads keep the local lane; MGET
goes to the owners.

**How it works.** When a write is parsed, the connection records its previous
unfinished write. Before the shard owner installs anything for the new write (no
value, version, claim or ticket), it checks that this predecessor is performed:
applied by its owner and covered by the committed prefix of atomic tickets. If
not, the task is deferred on that owner, in a queue per connection that writes
nothing shared. On every pass the owner checks the head of each such queue (one
progress word per connection, published by the owner that applies the
predecessor) and runs the tasks that became ready in the same batched path as its
other work; no message is sent to a busy owner. An owner about to sleep with
deferred tasks registers on those connections (and on the committed prefix), so
the predecessor's completion, its IO thread's retirement pass or the advancing
prefix wakes it. Later same-key commands of that connection wait behind it. A write's reply
retires only once the prefix covers its own ticket. Owner reads of keys with
versions resolve them against the prefix current at execution, and the
read-local lane refuses such keys. A multi-key read records, for every key, the
key's change mark (a per-owner counter per hash bucket, advanced by every
physical change of a key: write, in-place edit, delete, expiry or eviction,
TTL change, version install or collapse, and by every owner lookup that is not
a declared read), the object it returned and that version's commit ticket. It
then validates every key on its owner: same mark, same shard epoch (advanced by
FLUSH, SWAPDB and DEBUG RELOAD), the same object and ticket when resolved at
the prefix current at validation, and no crossing of the key's own deadline;
every owner also checks that the database map it was routed with is still the
published one (a SWAPDB in between makes it retry with the new map).
Readers of the whole keyspace (KEYS, DBSIZE, RANDOMKEY, keyspace INFO) instead
check a per-owner membership counter (creation, deletion, expiry, eviction, TTL
changes), an unchanged prefix unless the owner holds no versions, and no TTL
population when time moved. All samples precede all validations, so equal
marks and tickets mean every returned value was current at one common instant.
An owner that reports a key as expired
publishes an expiry watermark, and the read-local lane refuses TTL keys below
that watermark or within 2 ms of their deadline, so once any read has seen a key
expire no later read returns it.

**Outside the contract.** RESP3 pushes keep the timing described above. Expiry
and eviction are deletions made by the server at times set by clocks and memory,
outside every connection's order. Server state (CONFIG, SCRIPT, FUNCTION, ACL,
CLIENT, DEBUG) is not part of the key-value model, and MONITOR shows commands
when they are parsed. A SCAN traversal over several calls is not a snapshot.

**One executable, two engines.** `tomokv` holds the default engine (namespaces
`tomo`, `tomo_db0`: the multi- and single-database images) and the strict engine
(`tomo_strict`, `tomo_strict_db0`: the same sources compiled by a recursion of the
Makefile with `TOMO_STRICT_BUILD=1` and compiler-default inline budgets). Default
objects compile with unchanged commands and are linked first, so every shared
template instance keeps its default copy. The default `main`'s existing
`validate_config` call is redirected at the object relocation boundary to the
boot selector ([strict_boot.cc](../src/core/strict_boot.cc), wrapped by
`tools/strict_boot_link.py`, compiler code bytes unchanged): in default mode it
validates, tests `strict_order` and returns. With `--strict-order 1` and
`--atomic 1` it reads the original argv from `/proc/self/cmdline` (process-title
setup comes later), runs the strict engine's static initializers and calls the
strict engine's `main` (renamed `tomokv_strict_main` in its object, otherwise
compiled unchanged), then exits with its status. The strict `main` repeats the
configuration parse with the strict engine's parser and keeps every strict boot
refusal (`atomic 1`, fused mode only), with the same messages.

The link script (the toolchain's default script, patched by
`tools/strict_engine_ldscript.py`) keeps strict-off unchanged at the layout
level: strict code, constants, writable data and `.bss` follow the default
output sections, and each strict block that precedes default data is a whole
number of pages; the strict thread-locals are a 4 KiB prefix of the TLS block,
so every default TP-relative (`%fs`) offset is the same; strict static
initializers are kept out of `.init_array`; the GOT slots only the strict engine
needs are absorbed by its RELRO block (measured by a default-only reference link
of the same objects). `tools/strict_engine_layout.py` checks at build time that
every default section and symbol keeps its size and page offset, every default
TP offset, and identical dynamic symbols, PLT relocations and constructors. The
only default-mode costs are the selector's `strict_order` test at boot, the
4 KiB static-TLS prefix in each thread (initialized by the C library at thread
creation, never touched by default code) and the file size. The Lua VM and its
helpers, the allocator, logging and signal handling have one owner: the default
objects (the strict engine shares the Lua VM; each engine installs its own
handlers only when it runs). In default mode the strict engine allocates nothing
and starts no thread; in strict mode the default engine has run only its static
initializers and the configuration parse, and starts no thread.

## Local reads

`read-local 1` enables eligible string GET/MGET and immutable hash reads in fused
mode. The hash commands are `HGET`, `HMGET`, `HGETALL`, `HKEYS`, `HVALS`,
`HEXISTS`, `HLEN` and `HSTRLEN`. Views are limited to 128 fields and 4 KiB
including their header, field index, RESP encoding and allocation rounding;
hashes with field-expiry state use the owner. There are 256 cache slots per shard. Read-local 0 allocates none
of that state and uses the original owner command rows. There are no separate
hash-view or read-order switches.

Read-your-writes and per-key monotonic reads hold. An earlier unfinished command
orders a younger local read when their keys overlap; broad routes conservatively
conflict with every key. Reads of different keys on one connection may execute
out of order, as in Dragonfly. Replies still retire in request
order. A single MGET, MULTI/EXEC, script or atomic group retains its per-operation
atomicity under the configured atomicity contract. The MGET admission fence, F1
single-shard MSET protection, atomic cuts and write ring remain in place; two
separate GETs do not form an atomic multi-key observation.

Admission, outstanding-write tracking, and demotion are in
[io_loop.h](../src/core/io_loop.h), [rob.h](../src/net/rob.h), and
[read_local.h](../src/core/read_local.h). Execution is in
[ex_loop.h](../src/core/ex_loop.h). Eligible GET/MGET and hash commands enter this
lane, and only in 1s. Connection
state, outstanding overlapping writes, broad owner routes, and notification or
store-safety requirements can send them to ordinary owner tasks. **Capacity pressure defers, never demotes.** Quota
refusal and lane-full admission both end the parse pass with the frame still
unconsumed; no local or owner task has been published.

RYOW is checked by `Rob::read_local_write_conflicts(hash, keyset_touches_hash)`. It first resolves the arming fence, then rejects harmless
probes through the inactive/staged state and tag filter. Its exact path prunes
retired writes and tests staged/ring hashes, precise keysets, and the live
conservative overflow generation. The ring has 64 entries,
derived from the ROB window; entries name still-live ROB
operations. The first read arms tracking; pre-arming writes fence reads until
retirement. The sidecar is allocated on the first write
of an armed connection, not at accept. Cross-client order
is not a connection RYOW dependency.

If a later write overlaps unresolved local reads, the parser first demotes the
affected reads and their transitive key-overlap set into owner queues in program
order. It reserves queue capacity before publishing that change. Conservative
write sets demote conservatively; unrelated precise reads may remain local. This safety demotion is distinct from lane
admission deferral. Completed replies still retire through the same ROB.

The reader synchronization claim is deliberately narrow. **Ordinary
nonstructural immutable replacements publish only their own slot to readers.**
They do not change a shard-wide validation sequence. A local GET captures a
key-checked immutable object and validates `probe_sequence`, the table-topology
word. Structural moves and atomic physical exchanges bracket changes to that
word; an interfering change makes the active captured GET path decline to the
owner instead of recapturing in a loop. QSBR makes the captured object's lifetime safe even
if the slot has since changed. `try_overwrite_read_local` refuses ordinary byte overwrite. Separate aligned
integer/deadline word-publication paths remain, as recorded in the reader audit.

An atomic candidate can be physically present before it is logically visible.
[foreign_read_safety.h](../src/store/foreign_read_safety.h) therefore publishes
per-key unsafe references before that state can be observed. Foreign readers
probe counting fingerprint cells instead of traversing owner MVCC records.
Collisions can produce conservative fallback. Unenumerable changes poison the
whole shard's filter. References remain until abort restoration or committed
cleanup makes raw reads safe. Same-owner group/script scope publication also
uses a short table guard to close a probe-versus-publication race.

MGET copies a private aggregate reply before accepting its window. For up to
128 keys it brackets the copy with **every queried filter-cell epoch**, while
each individual probe validates topology. Larger MGETs instead compare table
generations across touched shards. Stable
misses produce nil elements; expired values or unsafe keys force owner execution.
Production takes one local attempt: failed validation clears the private reply
and unconditionally jumps to owner demotion before the retained retry body. The two-attempt loop remains a measurement/test
control, not the shipped retry behavior. Per-operation sequence validation
still exists. This is a remaining concern against the project contract banning
seqlocks on the per-operation path; removing retries alone does not establish
compliance with that contract. No universal progress claim follows from these checks.

## Persistence and side effects

[snapshot.cc](../src/snapshot/snapshot.cc) prepares tables, closes new atomic
group admission and drains outstanding apply work, freezes owners, establishes
a common time/commit cut, and marks tables before capture. BGSAVE resumes normal
execution during capture; SAVE keeps execution paused through completion.
Owners serialize pre-images before mutating unvisited snapshot values and emit
bounded chunks through the hooks in [format.h](../src/snapshot/format.h).
One IO owner writes, syncs, and renames the completed file. While a snapshot
holds a connection's write on an owner, later scatter/EXEC tasks from that
connection wait behind it. Snapshot drains service script front-RUN work owed
to their IO thread, so a split script can complete while a save is draining.

A final shutdown save has no total deadline by default (`shutdown-timeout 0`),
but cooperative waits fail after ten seconds without progress. A positive
value selects the configured coordination deadline instead of that stall timer. Failure keeps the server running
unless shutdown was forced. Worker teardown waits for all worker thread-local
exit scopes to finish before joining any worker, preventing late wakeups into
a joined thread's state.

[aof.cc](../src/persist/aof.cc) records logical per-shard streams in checksummed
binary frames, with one IO writer, group-commit dependencies, and recovery
validation. Rewriting produces a snapshot base and incremental logs selected by
a manifest. [aof_stream_owner.h](../src/persist/aof_stream_owner.h) prevents
physical control records from interleaving inside a large record. Reply
eligibility observes the AOF policy's required write/durable frontiers, with a
known gap: `appendfsync always` does not delay EXEC replies containing
PUBLISH/SUBSCRIBE or FUNCTION changes until those effects are durable. Owners
hold a write's completion for the durable frontier under `always` in both
engines; under `everysec` and `no` the strict engine also holds it until the
record's write(2) (the written frontier), while the default engine does not, so
a process crash can lose an acknowledged default-mode write
([appendfsync](configuration.md#persistence-databases-and-memory)).
`net-io` selects uring or syscall file operations. These persistence formats are
independent of the Redis value codec in [serialize.cc](../src/cmd/serialize.cc).

[pubsub.inc](../src/core/pubsub.inc) owns IO-side subscription and delivery work.
[notify.inc](../src/cmd/notify.inc) connects owner mutations to notifications,
tracking invalidations, and save-schedule mutation counts. The command registry
selects observer-enabled handlers when those facilities need them.
[tracking.cc](../src/cmd/tracking.cc), [climon.cc](../src/cmd/climon.cc), and
[acl.cc](../src/cmd/acl.cc) implement client tracking, client administration and
monitoring, and authorization respectively.

## Runtime rebalancing

The continuous balancer and the role controller have different jobs:

- `key-lb 1` and `client-lb 1` independently enable shard-demand sampling and
  client census/movement while retaining the current IO/executor counts. Key
  balancing defaults to on and client migration defaults to off.
  [weighted_lb.h](../src/core/weighted_lb.h)
  partitions sampled demand while enforcing count balance; its policy derives
  sampling rates, jitter bands, move caps, and cooldowns. The controller in
  [server.h](../src/core/server.h) requires sustained evidence and coordinates
  owner or connection drains before moving work.
  With `reorder 1`, [the planner](../src/core/lbplanner.cc) checks every
  owner's published held count before pausing dispatch for a shard move.
  Even an owner outside the move must quiesce, so any nonzero count defers
  the move. If work arrives after the check, it still prevents executor
  acknowledgement. The IO and executor drains share one 200 µs deadline.
  Any IO thread can request cancellation on expiry. A running command
  can outlast that deadline. Client moves keep their usual timeout.
- `FLIP` (`tomokv-split` only) changes the role split of existing physical threads in `2s`.
  [flipctl.cc](../src/core/flipctl.cc), enabled by `flip-auto 1`, invokes the same
  actuator after observing workload fingerprints and capacity/cost evidence.
  [flip_policy.h](../src/core/flip_policy.h) supplies the policy calculations.
  Fingerprints sample whole parse passes; enqueue-age sampling is armed during
  a maneuver and removed at its settled baseline. Automatic workload shifts do
  not restart an active maneuver; a forced diagnostic trigger can do so.

The FLIP actuator spans `server.h`, `io_loop.h`, and `ex_loop.h`. It drains
dispatch and outstanding work, prepares listeners and connection transfers,
commits and installs those transfers, changes shard owners and roles under
quiescence, and installs executor queue geometry before resuming dispatch.
Precommit failures can roll back; after connection commit the installation must
finish. Pinned services such as the AOF writer and Unix listener constrain which
threads can change roles. SMT siblings move together. Fused mode retains load
balancing but has no role-split actuator; the FLIP actuator and controller are compiled
only into the `tomokv-split` test build.

## Layout and code boundaries

The current source asserts these byte sizes: `Op` 384 (64-byte aligned), `Client` 1984,
`ThreadCtx` 1408, `Shard` 1440, `FlatStore` 944, `Rob<64>` 192,
`AtomicEntry` 144, and `Config` **624**; the default build keeps `Server`, `IoLoop` and
`ThreadCtx` at their split-build sizes by padding the compiled-out FLIP members. These assertions
constrain object layout; optional state often
lives behind owner-managed sidecars.

Many mechanisms are header-defined for specialization. The `.inc` files are
textually included implementations, not separate translation units. In
particular, `flatstore_atomic.inc` supplies members inside `FlatStore`, and
`xshard.cc` includes several command-execution mechanisms. The
[directory map](../src/README.md) names each boundary; the [Makefile](../Makefile)
is the authoritative list of compiled translation units.
