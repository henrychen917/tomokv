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
| `2s` / `split` | IO threads receive, parse, route, retire, and send. Executor threads own shards and execute tasks. Each selected thread has one active role. | [main.cc](../src/main.cc), [io_loop.h](../src/core/io_loop.h), [ex_loop.h](../src/core/ex_loop.h) |
| `1s` / `fused` | Every selected thread has IO and executor loop objects. A rotation does connection work, bounded executor work, and reply work. Ordinary commands, including commands for self-owned shards, enter task lanes. | [genthread.cc](../src/core/genthread.cc), `FusedExLoop` in [ex_loop.h](../src/core/ex_loop.h) |

`1s` has no IO/executor ratio to change, so it rejects `--ratio`, `--flip-auto 1`,
and runtime `FLIP`. Both modes retain cross-thread owner dispatch. The optional
local-read lane exists in `1s` only: `--read-local 1` with `2s` is refused at boot. The long-read scheduler is also `1s` only: `2s`
executors are FIFO, and `--reorder 1` with `2s` is refused at boot. See
[configuration.md](configuration.md#threads-placement-and-execution).

The shipped posture is `thread-mode 2s`, `read-local 0`,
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

### Long commands

The yielding paths are command-specific. `BITCOUNT` runs in
slices of 262,144 bytes in both modes and `SCAN` in slices of 128 entries in
`1s` ([long_yield.h](../src/cmd/long_yield.h),
[ex_long_yield.inc](../src/core/ex_long_yield.inc)); between slices the owner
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
lowest level and sustained pressure reaches the highest. A connection's order
is kept: a command that cannot be held admits that connection's held commands
first. Special commands drain that connection's held work; snapshot
preparation, hand-off and shutdown drain the owner's held work. Replies still retire in issue order; with `--reorder 1`
write-back serves a connection's ready replies at once when the next reply
belongs to a command the parser stamped Long. None of these budgets is a
wall-time latency guarantee: one handler that cannot yield runs to its end.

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

## Local reads

Admission, outstanding-write tracking, and demotion are in
[io_loop.h](../src/core/io_loop.h), [rob.h](../src/net/rob.h), and
[read_local.h](../src/core/read_local.h). Execution is in
[ex_loop.h](../src/core/ex_loop.h). Only eligible GET/MGET commands enter this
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
PUBLISH/SUBSCRIBE or FUNCTION changes until those effects are durable.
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
  client census/movement while retaining the current IO/executor counts. Both
  default on.
  [weighted_lb.h](../src/core/weighted_lb.h)
  partitions sampled demand while enforcing count balance; its policy derives
  sampling rates, jitter bands, move caps, and cooldowns. The controller in
  [server.h](../src/core/server.h) requires sustained evidence and coordinates
  owner or connection drains before moving work.
- `FLIP` changes the role split of existing physical threads in `2s`.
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
balancing but has no role-split actuator.

## Layout and code boundaries

The current source asserts these byte sizes: `Op` 384 (64-byte aligned), `Client` 1984,
`ThreadCtx` 1408, `Shard` 1440, `FlatStore` 944, `Rob<64>` 192,
`AtomicEntry` 144, and `Config` **624**. These assertions
constrain object layout; optional state often
lives behind owner-managed sidecars.

Many mechanisms are header-defined for specialization. The `.inc` files are
textually included implementations, not separate translation units. In
particular, `flatstore_atomic.inc` supplies members inside `FlatStore`, and
`xshard.cc` includes several command-execution mechanisms. The
[directory map](../src/README.md) names each boundary; the [Makefile](../Makefile)
is the authoritative list of compiled translation units.
