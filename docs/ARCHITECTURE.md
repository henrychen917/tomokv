# Architecture

This document describes the implementation in `src/`. The central objects are
`Server` (process state and placement), `ThreadCtx` (one physical worker's
queues and local state), `Shard` (one owned part of the keyspace), `FlatStore`
(its table), `Client` (one connection), and `Op` (one issued command).

## Design guides

[How the server chooses its limits](design/constants.md) covers startup, resource limits and the numeric inventory.

### Execution

- [How a worker shares a pass](design/worker-scheduling.md)
- [Sharing a worker with a long read](design/long-reads.md)
- [How concurrent commands take their places](design/key-claims.md)
- [Routing a command that names several keys](design/multi-key-commands.md)
- [Choosing the first ready key](design/blocking-commands.md)
- [What a connection can read](design/session-reads.md)
- [When a cached reply is out of date](design/client-tracking.md)
- [Drawing a random key inside a transaction](design/exec-random.md)

### Worker coordination

- [When a worker can sleep](design/sleep-and-wakeup.md)
- [Receiving requests and sending large replies](design/network-io.md)
- [Memory held by slow clients](design/reply-memory.md)
- [When a worker should give up work](design/balancing.md)

### Storage

- [Which old values survive a write](design/versions.md)
- [Sharing a memory limit](design/memory-and-eviction.md)
- [Growing tables and finding keys](design/tables-and-collections.md)
- [Walking all keys](design/key-walk.md)
- [How ZSCAN writes a score](design/zscan-scores.md)

### Side effects and recovery

- [Ordering notifications for a key](design/keyspace-events.md)
- [What a recovered file can contain](design/persistence.md)
- [Checking an append-only log](design/check-aof.md)

## Boot and thread modes

[main.cc](../src/main.cc) loads a configuration file, applies CLI overrides,
validates combinations, initializes hashing and the command registry, and
resolves placement. Snapshot/AOF validation and worker-side decoding finish
before listeners open. Boot failures stop initialization instead of exposing a
partially loaded keyspace.

[topology.h](../src/base/topology.h) intersects Linux CPU/cache topology with the
process affinity mask. [placement.h](../src/core/placement.h) assigns dense
thread IDs, preferring separate cores. Automatic placement limits the worker
count to the available CPUs, the CPU quota rounded up, 128 and the count that
fits the [startup memory estimate](design/constants.md#at-startup). The count
stays fixed. When the quota or memory limits placement, workers share the
allowed CPU mask. Otherwise they verify their pins unless given `--no-pin`.
An explicit `--place` selects the workers and CPUs.
Fresh data defaults to
`min(8 × workers, 256)` shards with round-robin workers. Recovery uses the
stored routing identity and can assign new workers.

| Mode | Mechanism | Entry points |
| --- | --- | --- |
| `1s` / `fused` (`tomokv`) | Every selected thread has IO and executor loop objects. A rotation does connection work, bounded executor work, and reply work. Ordinary commands, including commands for self-owned shards, enter task lanes. | [genthread.cc](../src/core/genthread.cc), `FusedExLoop` in [ex_loop.h](../src/core/ex_loop.h) |

Each worker has IO and worker wake paths.
Worker identities are fixed for the life of a boot. Placement accepts both
historical CPU labels as worker aliases. Shards and clients can still move
between workers. The shared coordination stages cover database barriers and
load balancing. CONFIG listener changes use [listener.cc](../src/core/listener.cc).
The [close path](../src/cmd/closing_client.inc) retains WATCH cleanup and
multishot cancellation. See
[configuration.md](configuration.md#threads-placement-and-execution).

The shipped posture is `thread-mode 1s` (`tomokv`'s only mode), `read-local 0`,
`key-lb 1`, `client-lb 1` and `reorder 0`. Periodic snapshots use Redis's three clauses,
`save 3600 1`, `save 300 100`, `save 60 10000`.
Slowlog is armed: `slowlog-log-slower-than 10000`, `slowlog-max-len 128`,
and `latency-monitor-threshold 0`. These are defaults, not a benchmark configuration.

## Ownership and routing

[shard.h](../src/core/shard.h) defines the hash-bucket router and shard state.
Hashing selects a bucket, the bucket selects a shard, and the server's published
worker map selects its current executor. A `FlatStore` is a physical ownership
unit: moving only part of one store to another writer is rejected.

Only the current worker mutates a shard's keyspace. Tasks check ownership and
forward stale routes through worker channels. A migration changes routing,
thread shard lists, and worker publications at a quiescent boundary; it does not
rehash or copy the shard's dataset.

A script or function call without keys belongs to no shard. It runs on a shard of
its connection's worker, or, if that worker has none, on one chosen by the
connection. While frames of the connection are in flight the choice stays, so
that its keyless calls keep their order. Inside EXEC such a call joins a shard
that the unit works on already.

The [transfer protocol](#runtime-rebalancing) keeps ownership of the store,
retirement sink, block cache, timers and waiters together. No new worker
can execute against a partially rebound shard.

## Command and reply path

```mermaid
flowchart LR
    C[Client socket] --> N[Connection IO: receive and parse]
    N --> Q[Route to worker task lane]
    Q --> E[Worker executes against its shard]
    E --> R[Complete the Op in its ROB]
    R --> W[Connection IO: retire and send]
    W --> C
    N -. Eligible string or hash read .-> L[Local read lane]
    L --> R
```

1. [conn.h](../src/net/conn.h) owns the receive buffer and connection state.
   [resp.h](../src/net/resp.h) parses command arguments as slices into that
   buffer. What has arrived is always taken in, up to the query limit. A window
   decides whether a connection may ask for more. It is twice what the parser
   took in one visit, at most 64 commands: a steady batch arrives in one read,
   and when input comes faster than the connection is parsed, the rest stays in
   the socket and the connection reads one window at a time until the peer has
   no more. The [design note](design/network-io.md) has the proof. No
   window is larger than an equal share, among all connections, of the memory
   that the system can give ([memory_room.h](../src/net/memory_room.h)).
   Commands that wait for the parser never close a connection; the query limit
   bounds one command, as in Redis. [commands.cc](../src/cmd/commands.cc) builds the case-insensitive
   registry from each command family's `CommandSpec` table. Flags and key
   metadata select routing, ACL checks, blocking, scripting, and scatter paths.
2. The IO loop reserves an `Op` in the connection's reorder buffer and publishes
   a `Task` to the worker. [op.h](../src/exec/op.h) holds arguments, execution
   state, and reply storage; [thread.h](../src/core/thread.h) defines the task
   and channel relationships. Full queues apply backpressure.
3. [masked_queue.h](../src/exec/masked_queue.h) supplies one consumer-owned task
   allocation partitioned into private SPSC producer lanes. Each lane publishes
   initialized slots with release/acquire ordering. Its geometry is fixed at boot. Completion,
   borrowed-value release, and client-transfer channels use
   [exqueue.h](../src/exec/exqueue.h).
   A worker gathers up to 32 tasks from its lanes. Before it runs the first, it
   asks for the memory that all of them will need, step by step: queue entries,
   slots, table slots, objects, values, and for hashes with their own table the
   way to its rows. These trips then overlap instead of adding up.
4. The executor runs the handler on its shard, records any persistence and
   notification work, and publishes completion. Readiness masks and wakeups
   prompt IO to inspect completed operations. Parking paths also check actual
   queues; notification hints are not the sole evidence of pending work.
5. [rob.h](../src/net/rob.h) retires completed replies in issue order, even if
   workers finish out of order. [wb.h](../src/net/wb.h) stages reply bytes and
   iovecs and handles partial sends. IO owns socket submission and completion.
   A group covers an arrival window. Interrupted parsing preserves its first
   request ID and extends only the unconsumed suffix. What arrived together
   leaves together, in one send: the replies of a group are held until the
   group is complete. A group with a late member releases what is ready
   instead. Late means that the member is blocked, waits for replies before
   it, was set aside as long, or runs or queues behind a long command, or
   that the reply window is full and the next command needs a slot. It also
   means that its worker has parked it, because it waits for a transaction or
   an undecided MSET, and that this takes longer than such waits usually do
   there, or that the worker has nothing else to do. The worker then says so
   with a state of the command and an ordinary notice. A
   finished group also waits for the groups behind it that are already
   under way, if the worker is loaded; a worker that sleeps in between
   sends at once. No timer and no threshold of bytes or visits decides. A
   send a moment earlier gains nothing under load and costs: the client
   answers every send with a batch of its own, so what was cut once would
   stay cut. An unfinished head, a log wait or the strict visibility
   boundary stops every send. Later arrivals never prolong a wait. A
   blocked socket can delay transmission.

A ready prefix can also wait briefly for room. An ordinary final point
command needs one slot on a full producer lane. Earlier admissions are
settled. The worker must be in its first uninterrupted gather from that
lane. A barrier, pending send, push, transfer or pressure rules out the
wait. Only one waiter per worker on that IO can use it. The cutoff is the
earlier of the visit's start plus its allowance and now plus its unspent
allowance. A missing estimate releases the prefix.

The IO subscribes to room, visit completion and changes to a slower class.
It rechecks after registering. The earliest cutoff arms the worker's timer.
A changed head, end, route, control state or visit cancels the wait. A
retry cannot extend it. A move detaches the subscription. The next service
releases an overdue prefix in order. See [reply_group.h](../src/core/reply_group.h).

The default [uring.h](../src/net/uring.h) uses a ring per worker, including
executor wakeups. With `net-io epoll`, [epoll.h](../src/net/epoll.h) handles
network readiness and tagged eventfd mailboxes replace cross-ring messages.
[tls.cc](../src/net/tls.cc) owns OpenSSL state and attempts kernel TLS where
possible, with a userspace fallback. TCP listeners use IPv4 and `SO_REUSEPORT`;
[unix_listener.h](../src/net/unix_listener.h) owns the optional Unix socket.

### Waking a parked IO for a slow worker

An IO holding ready replies tracks the relevant workers in
[wblat.h](../src/core/wblat.h). Before sleeping it publishes a worker mask
and registers itself in a shared set. An empty prefix uses the ordinary
completion path.

On outermost Heavy entry the worker publishes its running state and advances
the slow epoch. It checks the registered IOs and wakes only parked peers
watching that worker. An executor still flushes earlier completions before
this check. All paths submit before entering the handler. A wake prompts
the IO to recheck unfinished work, including outstanding scatter fragments.
Only the IO inspects its clients or releases replies.

The IO sets its parked flag, registers, then checks the epoch before
sleeping. Registration and the final epoch load are sequentially consistent,
as are the worker's epoch increment and registration loads. A start that
misses registration is therefore visible to the recheck. A later start sees
the registration. Resume and a cancelled park both withdraw the IO bit.
A stale bit can cause an extra wake. Task, completion, control and strict
ordering notifications operate independently. Both the ordinary and
reorder loops use this protocol with io_uring and epoll.

### Fused executor drain

A producer lane connects one parsing worker to one worker. After IO and
deferred work the worker records the visible end of each lane and the local
read queue. A sweep visits those prefixes in producer order. A busy producer
cannot extend its turn by refilling. A gather can span lanes. The worker
charges elapsed service in proportion to each lane's task count. It flushes
the gather before a standalone command, a required predecessor or a control
transition. A cut saves the remaining turns. If ordered deferral closes the
inbox, the unexecuted suffix moves once to the deferred queue in FIFO order.

One unit is a batch, a standalone operation or a continuation slice.
The batch width B is 32. The worker estimates a task cost c from completed
work and private reference reads. The estimate can change between visits.
Each lane with g captured tasks gets an allowance of B × c × g. A competing
lane, local reads, held work or IO can cause a yield at a unit boundary.
IO admission accounts for pass duration relative to other workers.
A connection that waited gets a turn before fresh input. The IO pass
runs without recursively starting another sweep. Local service
takes a captured chunk between units when eligible.

#### Service bounds

These are conditional bounds on worker service. They assume a scheduled
worker, finite handlers, stable routing and eventual release of dependencies.
For each run use maxima in microseconds, including hooks in the largest unit
U. Let P be producer count, G the sum of captured lane lengths, I a full IO
phase and J internal and nested progress. Count local work L, scheduled held
work H, forced predecessors F and maintenance M separately.

| Rule | Bound or obligation |
| --- | --- |
| S1 | Visit at most g captured tasks per lane, including deferred tasks. |
| S2 | With continuous competition, wholly internal units cost at most `B c g + U`. Allow another U for a mixed leading batch. |
| S3 | An open sweep costs at most `(P+1)I + J + B c G + 2PU + L + H + F + M`, using the largest c and at most one IO interruption per lane, also for a lane whose head waits for held reads: a lane leaves the sweep before IO gets its turn. If competition lapses, replace `B c G + 2PU` with `G U`. |
| S4 | A completed open scan advances every eligible head or one predecessor needed by that head. Charge the predecessor separately. Deferral ends the turn. |
| S5 | Reopening resumes unfinished turns before fresh low-index traffic. If every unit fits its allowance per task, service cost alone does not cut the visit short. |
| S6 | With competition from entry, a turn of long work can exceed its length by at most U, and the others get that back before the next one. Only captured commands can receive repeated slices. |
| S7 | Beyond its turn long work checks readiness before the next unit. Forced chains cost F in addition to scheduled service. Audit work before sleeping. |
| S8 | Gather in FIFO order. Preserve conflicting key order and barriers across holds, continuation and resumption. |
| S9 | Each worker learns one cost class per command and argument bucket from recent samples. An unexpectedly expensive member can consume up to U within a batch. The class does not see the object: members of one class can differ in cost by any factor. |
| S10 | Two expensive samples close together only make a class suspect, because an interrupt makes any command look expensive. The next services are all timed, also inside a gather, up to 256 of them. The class becomes "long" if the expensive ones, without the longest of them, take more time than the others, or as soon as the rest cannot outweigh them. If the first 32 are cheap and take about the same time, the suspicion ends there. Until then nothing treats the class as long. Expensive members rarer than one in 32 are not noticed. A long class is examined in the same way again and again, every service timed, and becomes ordinary when 256 of them do not confirm it: a mistake lasts 512 commands at most. |

Include every partial local chunk in L and every forced slot in F. For a
late arrival add the unfinished unit and outstanding IO. Add closed periods
and intervening IO and internal work separately. These expressions give no
fixed latency bound for a stalled dependency, a socket or a running handler.
See the [measurement tables](RELEASE-1.3.md#measurements) for the evidence
needed to evaluate them. Record the hottest shard and worker occupancy
for each placement. Worker averages can hide one overloaded shard.

A command over several workers waits at each of them: for the arrival of the others,
for a claim of an older unit, for a decision. The task stays in its worker's queue, and
the test that sends it back says whether another worker will announce the step it waits
for. Then it is no work. A worker with nothing else to do sets its bit in one shared line,
looks at all its waiting tasks once more and sleeps. Whoever takes such a step (the last
arrival, a decision in the commit flush, a wound, the source hop of a move, a stage of
EXEC) looks at that line afterwards and wakes the participants that sleep. Each side has
a full fence between its write and its look, so one of the two sees the other
([step_wait.h](../src/core/step_wait.h), [model](../tests/step_sleep_model.py)). A command
can also be refused without a step to wait for: a commit is still open, a read from before
holds a FLUSH, a lane is full. Those ends ring too
([refusals](design/sleep-and-wakeup.md#refusals)). A connection whose next command has to wait
for its own earlier ones is no work either: their completion brings its worker back.

The worker carries unpaid maintenance forward. Work includes expiry,
eviction, keyless events, parked heads, version cleanup, grace callbacks
and destruction of large values. Nested progress spends the same grant.
Busy turns account for recent dispatches and owned shards. Idle turns
share 32 steps. A burst can outlive its service turn. A deadline makes
expiry eligible. A snapshot or a pinned version can delay physical removal.
Before sleeping, workers publish their parked state and recheck pending
work and deadlines. A newly earlier deadline wakes the worker. A sleep has
no limit: it ends with a message, a completion or one of the
[listed times](design/sleep-and-wakeup.md#times). The client cron beats while it has work
and then rests, so an idle server does not wake.

### Long commands

No command holds its worker longer than its share. A read whose work grows with
what it reads runs in slices ([long reads](design/long-reads.md) has the design and a
table of all read-only commands; a test walks the registry). The command looks
its object up and answers a small range itself; more rows than fit the time of
B cheap commands go through the cursor of the container, which keeps the
version of that moment while writers go on. Such a command takes its place and
begins when it has the turn. A turn of paused work belongs to one command. The
turns go round the sizes of the paused commands (powers of two of the estimated
time), and of one size to the command that came first: a small one never waits
for a large one, and there is one reply in the making per size, not one per
command. A multi-key read gathers its keys on their workers in slices, lets go
of its read cut, and the last worker computes the answer in slices. Commands
inside EXEC, scripts and strict optimistic reads are parts of atomic units and
run in one step.

A public scan cursor is different from the place where a worker paused.
HSCAN, SSCAN and ZSCAN walk hash homes in bit-reversed order. A page ends
after a group of homes when it has examined COUNT members, visited ten
homes per requested member, or reached the end. MATCH, hidden fields and
NOVALUES affect the reply. A compact collection takes one page even with
COUNT 1 because its positions would be meaningless after promotion.

The handler answers a small page directly. A long page in the default
engine pins the rows and the index at the start of the call. Both the walk
and the writing of the reply take turns with other work. Strict reads,
scripts and EXEC children use the same page bounds in one step. Separate
calls share no version. The next cursor works on the live table even after
a resize or rebuild. See [the cursor proof](design/long-reads.md#collection-pages).

A SCAN call serves one shard. It ends when it has examined COUNT keys of
its database, before MATCH and TYPE choose among them, or when its shard is
done; a shard that holds nothing of the database is passed at once. All
databases share the tables. A database that is sparse in the table of a shard
has an index of its keys there, and SCAN, KEYS and RANDOMKEY go by it, so they
cost the keys of their own database: see [keys indexed per
database](design/tables-and-collections.md). A walk through a table works in slices, so its
capacity costs time between other commands and no further calls. Where a call
is one step (a child of EXEC, the strict engine) it walks at most ten table
homes for every key asked for, as Redis does, and returns what it has.

With local reads disabled, short commands can pass a long read on an
unrelated key. With local reads enabled, a mix of GETs and SETs still
benefits from reordering. GETs on their own already bypass the long read.

With `--reorder 1`, a worker can postpone a costly read-only point command
in the middle of a sweep: it holds the command, and the turn of long work
right behind the sweep begins it. The command must have a single known key
and no atomic or strict ordering hazard. The worker uses its own cost history.
A parser prediction alone cannot authorize a hold. The command keeps its live
reply slot. If storage cannot grow, the worker runs the command directly.

A connection keeps the order of commands that name the same key. Without
reordering the queue to the worker of that key keeps it, and for a held read
its worker does: a later command that names the same key (database and full
key bytes), alone or among several, runs behind it. So does one that may
touch any key, and a worker-wide barrier, including administrative and
all-shard work, runs behind everything that the worker held when it came:
while one waits, nothing more is held. A later read of the
same key that is held as well waits behind the first in the same queue, and
nothing has to begin for it. All other commands pass, also MGET, MSET and the
parts of commands over several workers. The
parser asks nothing and keeps nobody waiting. Replies still retire in
request order. For example, a GET of b can finish before an older long read
of a, yet its reply must wait.

With nothing to hold, a server with `--reorder 1` runs the same parser, the
same gathers and the same write back as one without. Reordering acts without
`--read-local`, and with it when the short commands are GETs and SETs: GETs
alone are answered by the workers that receive them and never wait behind a
long read.

A worker takes turns: one for long work, held reads and paused commands
together, one for everything else it does. Let S be the time since the previous
turn of long work ended, without a freeze and without time in which the kernel
did not run the worker. The next one is S/p, plus what was carried over: a turn
that is not worth a slice waits for the next pass, and one that took too long
is paid back. At p = 1 the turns have equal length. The whole server shares
one p, from 1 to 32, and looks for the one at which the commands of the others
gain more, in percent, than long work loses
([how the time is shared](design/long-reads.md#how-the-time-is-shared)). While nothing else is visible a worker goes on
for as long as its last B passes took that found nothing (B: the width of a
gather), without breaking the work off: it looks at its inbox after every
piece, the time of B cheap commands. Each check can add some overhead. How many reads are held makes no difference. Within its turn the
worker begins held reads, in the order they came, and goes on with paused
commands, by equal time again, so a held read always begins, whatever arrives
behind it ([proof and values](design/long-reads.md)). A command that cannot yield can
overrun any turn.

## Storage and reclamation

[flatstore.h](../src/store/flatstore.h) is an open-addressed table with 64-bit
slots containing a pointer, hash tag, and tombstone bit. Normal incremental
rehashing uses current and old tables; lookups inspect both and migration moves
slot words. [kvobj.h](../src/store/kvobj.h) stores a small header, optional key
length and expiry fields, key bytes, and an inline value, integer, or external
pointer. A string of up to [`embed-max`](configuration.md#object-encoding-and-string-layout)
bytes is inline. The header says where a value is, so objects built at different
settings stand side by side, and recovery builds by the setting of its own
start.

Five bits in the header are for eviction: an LFU count, or under any other
policy the name of the step in which the key was last used. A step is over when
a share of the keys has been used in it, so steps are short in a busy cache and
long in a quiet one. [use_steps.h](../src/store/use_steps.h) keeps their order
and times, one small table per shard. LRU eviction and OBJECT IDLETIME read
from it; [memory and eviction](design/memory-and-eviction.md) has the rule, the proof and the figures.

The fused parser can build a remote SET after reserving the destination
slot when local reads are off. The worker still installs the value.

Each worker has an allocator arena of its own ([alloc.h](../src/base/alloc.h)).
jemalloc gives freed pages back to the system over ten seconds, but only looks
at the clock while its thread allocates or frees. A worker with nothing to do
has it look, 20 times a second, so memory that a mass expiry frees goes back on
an idle server, too. No allocator thread is started for it.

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
| Streams and consumer groups | [t_stream.cc](../src/cmd/t_stream.cc), [t_stream_groups.cc](../src/cmd/t_stream_groups.cc), [stream_pending.h](../src/cmd/stream_pending.h) |

Local foreign readers decode
strings only; collection internals remain worker-side. Expiration uses lazy
checks and bounded worker-side attention to key and hash-field deadlines.
[store_ttl.h](../src/store/store_ttl.h) distinguishes a reserved deadline slot
from a live TTL. [t_hash_ttl.cc](../src/cmd/t_hash_ttl.cc) implements hash-field
expiration. `maxmemory` is one budget for the server
([memory_budget.h](../src/store/memory_budget.h), [design](design/memory-and-eviction.md)): every
store holds a lease on it, sized from its measured growth and settled at its
worker's maintenance turn, and a command that fits its lease touches nothing
shared. [eviction.h](../src/store/eviction.h) names the policies; a store samples
candidates among its own keys when the budget cannot cover a write. Before promising new
slots it accounts for displaced values and space needed during rehash.
A claim can exclude eviction. A write that needs that space can receive
OOM. During capture only keys that the capture has read may go.

Without local readers the worker can overwrite eligible string storage.
With local reads armed it replaces values, including integer and deadline
changes. Old objects and detached tables enter a worker-private retire
ring. Threads publish quiescence once per fused rotation, after consuming their
captured foreign pointers. A sealed batch can be reclaimed only after all active
participants have passed its retirement epoch; parked participants hold no such
pointers. This is quiescent-state-based reclamation (QSBR), not per-read
enter/leave registration. See [read_local.h](../src/core/read_local.h) and
[read_local_reclaim.h](../src/store/read_local_reclaim.h).

[kv_block_cache.h](../src/store/kv_block_cache.h) reuses eligible blocks only
after the grace period. Its allocation and free lists are worker-private.
Borrowed reply buffers have a separate lifetime: the store's borrow registry
retains a value until send completion or cancellation, and IO routes its release
back to the worker. `zc-min` controls this copy-avoidance threshold. It means
avoiding an application reply copy, not a promise of a kernel zero-copy send.
Local-read replies copy their data before the rotation ends and retain no foreign
store pointer in socket work.

Reply bytes are written through `Op::sink()` only; the compiler refuses any other
writer ([op.h](../src/exec/op.h)). With an output limit the sink charges what it
takes to the connection's account and notes the amount in the op, and that amount,
not the size of a buffer, moves on or comes back. If a count of this kind is wrong
all the same, a release build corrects it, names it in the log and closes the
connection it belongs to ([accounting.h](../src/base/accounting.h)). References,
reorder slots and buffers that the kernel may write are not counts of this kind:
an error there stops the server, because nothing that follows could be trusted.

## Ordering and atomicity

By default (`--strict-order 0`), commands on the same key keep their order and
connections read their own writes unless another client changes the key. This
applies across the server, including worker execution with read-local disabled.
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
`dispatch_id == flush_id` is its quiescence test. Then the next command takes
the first slot again (`Client::restart_slots`), so a client that waits for every
reply stays in one slot and one chunk. Command numbers only grow, also across
that jump. A frame that is still to be dispatched and an open MULTI keep theirs.
Ordered retirement also keeps argument slices alive until their last consumer
finishes. Receive buffers and connection transfers respect those lifetimes.

[xshard.cc](../src/cmd/xshard.cc) includes
[scatter_engine.inc](../src/cmd/scatter_engine.inc),
[xshard_commands.inc](../src/cmd/xshard_commands.inc), and
[atomics_glue.inc](../src/cmd/atomics_glue.inc). They classify each command's
keys, prepare arena-backed scatter state, group work by shard and worker, and
assemble one final reply. A command with one wave, such as MGET, MSET or SUNION,
is cut by worker: one task for each, which that worker opens into a part for
every shard ([design](design/multi-key-commands.md#one-task-per-worker)). The others are cut
by shard. Read/probe and mutation phases differ by command;
worker-to-worker follow-up tasks preserve the single-writer rule. A same-shard
shortcut avoids a distributed group where the command permits it. The IO-owned
[ScatterArenaPool](../src/cmd/xshard.h) recycles state after retirement.

Each IO retries connections refused for shared capacity before new
receives. A waiter that publishes a prefix and loses the next slot
yields to the next waiter. A failed post rolls back the ROB cursor and
keeps its place. The FIFO preserves the first refusal time across a
partial grant. Unpublished transactions join on inbox refusal. An EXEC
that already holds a credit rechecks the snapshot barrier, cut and inbox
without needing another credit. Published retries have their own queue.

An atomic group needs room in its worker's window of open keys. The limit
is the same for all workers and is found by trying: while frames wait, two
limits are used by turns, and the one with which the server answers more wins
([the climb](design/multi-key-commands.md#how-much-may-be-open),
[atomic_admission.h](../src/core/atomic_admission.h)). Each worker counts only
its own groups. A worker with nothing open always has room, also for a command
larger than the limit. A batch that has opened one group opens every group that
arrived with it. A refused frame waits in its worker's line, oldest first, for
groups of that same worker to retire, which wakes the worker. A group can hang
behind a long command: if nothing has come back for twice as long as a group
usually takes, one more batch may open. A hard byte
refusal can still return OOM before install. See
[atomic admission](configuration.md#atomic-admission). While a slow read holds
its read point, writes over several keys leave one version per key. When the
memory that the kernel has left has halved meanwhile, new ones wait for the read
([versions](design/versions.md)).

With `atomic 1`, grouped mutations install candidates on participating workers
while their shared commit epoch remains undecided. Worker-private `AtomicEntry`
records retain displaced values and reference the group's decision words. One
published group ticket makes its installed effects logically visible together.
Read cuts name a committed epoch; worker-side resolution chooses a version at
that cut and accounts for the originating connection's program order. The IO
stamps the full 64-bit ticket (two words flanking `Op::hash`), so the cut does
not depend on how many commits happen while the read waits.

What a connection is shown of a key never goes back, also in the default order. A
command that writes looks at the newest state, which can be above the cut of a
read behind it, so three rules keep the read level with it. The cut of each
pass covers what commands that are over have made or found; if the watermark is
behind, it goes up first. A read of several keys waits for the commands under
way on its connection that name one of them and write, or look to decide whether
to; then it takes its cut and its instant. A read of one key does not wait: behind
a command that has looked at its key without writing it (the source of a COPY, a
script that only reads) its worker lifts it to the ticket of that look
([rule, proof and model](design/session-reads.md)).

The high word occupies the former `rbuf_off` bytes. The parser records the
frame start next to the command ID in `ClientMeta` for the `qbuf` field
of CLIENT LIST and CLIENT INFO. The ROB still pins borrowed argument bytes.
Published
read floors retain versions until every relevant reader has finished. The value
that a write replaced is kept while that write is undecided or a read point older
than it is in use; what a refused write installed goes at once. Physical collapse
is later worker work, for each record by itself and from any place in the list,
also while a save captures the shard. A plain write to a key whose newest version is a plain one changes that
version in place, and a paused read that owns its data gives its read point back
([versions](design/versions.md)). See [atomic_mvcc.h](../src/store/atomic_mvcc.h),
[flatstore_atomic.inc](../src/store/flatstore_atomic.inc), and the commit/read-floor
machinery in [server.h](../src/core/server.h). A recorded one-worker multi-key
write unit now retains history for every declared key, so a reader holding a
cut sees the unit all-or-nothing; read-only units do not create this write history.

MSET is the only blind group: it replaces values without looking at them. A
multi-shard MSETNX, DEL or UNLINK answers from the values it replaces. It claims
its keys first, in the same age order as EXEC and scripts, and each worker reads
a key in the step that installs its candidate. DEL and UNLINK therefore count
exactly the keys they remove, each key once. A worker claims, reads and installs in
its first visit, so without a rival such a command makes the same trips as MSET; if an
MSET crosses it, it starts again and first waits until it has arrived at every worker
([design](design/multi-key-commands.md#one-task-per-worker)).
The connection's next command waits until such a group has finished.

LMPOP and ZMPOP over keys of several shards look before they take as well. What a worker finds empty it claims for
reading, so it stays empty until the pop is over; a key that is there needs no claim, because it is popped in the step that
looks at it. The first key's worker looks alone, unless the connection's last pop found something else. A pop that
holds claims never waits for a key that it wants to take: it begins again, with claims for writing on all keys
([rules and proof](design/blocking-commands.md)). This holds with `atomic 0` as well.

`atomic 1` is the default since 1.1.2. `atomic 0` leaves ordinary multi-shard mutation waves without that group-wide
visibility guarantee, including when MSET races a claim-first script. It does
not remove the mechanism: `EXEC` and writing cross-shard scripts force admission
when they require a group. A read fanout can
hold a common cut even with the public atomic switch off.

[multi.inc](../src/cmd/multi.inc) owns transaction queuing, WATCH state,
execution, and aggregate replies. For a read-only EXEC, the workers preserve
earlier values while the keys are being read. A concurrent plain writer
can leave a version for the transaction. SORT with BY or GET reads in up to
three waves (the source, the weights, the values). In the same way it keeps what
it has read on a shard until its last wave there, so it sees all of an MSET,
script or transaction on that shard, or nothing of it. Expiry is evaluated against a
common time. A transaction fragment encountering an older
undecided unit from the same connection parks before execution; it must not
begin a handler and discover its ordering dependency midway through it.
The version resolver repairs same-connection ordering without imposing a total
order on unrelated clients. Conflicting writes can replace a client's earlier
value; this is distinct from returning its own stale version.

[scripting.cc](../src/cmd/scripting.cc) embeds Lua and enforces declared keys.
Ordinary script bodies have no instruction-count ceiling. The hook runs after at
most 1,000 VM instructions: it checks kill requests, shutdown and elapsed time.
When the last interval took longer than a millisecond, because some of its
instructions were slow native calls, the next one is shorter in proportion.
After `busy-reply-threshold` (default 5,000 ms), a process-wide busy word causes
all IO threads to reject eligible new commands with `BUSY`. The running thread
services restricted IO from its hook at most once per millisecond. A native
call must return before that hook can act. Already-dispatched commands and
connections with unfinished ordering barriers can wait silently; this is not
Redis's threshold-time response for a command already waiting on the worker.
`SCRIPT KILL` targets EVAL and `FUNCTION KILL` targets functions; written bodies
are unkillable. Threshold zero disables busy eligibility, not execution.
[script_busy.inc](../src/core/script_busy.inc) permits the control commands and
`SHUTDOWN NOSAVE` while busy. Nested replies convert by recursion in both
directions, until the Lua stack or the worker's own native stack is used up.
Lua's pattern matching recurses too and stops at the same native limit.
[functions.cc](../src/cmd/functions.cc) applies a
separate 500 ms deadline to FUNCTION LOAD and RESTORE; boot snapshot/AOF library
recovery has no such deadline.
A worker runs a library when one of its functions is first called there, without a
deadline: the body ended when the library entered the registry, and it sees nothing
but its own source. If the run fails all the same (killed, or out of memory), the
library's callers get the error until the next attempt, after a pause as long as the
failed run took, which doubles with each further failure. Other libraries are not
affected.

A cross-shard script runs in one of two ways. **Claim-first** (PLACE, RUN, APPLY) is the
ordinary one: each participating worker, in its first invocation, builds the script's claims
on its keys, checks for blind multi-key groups (a completing group is waited for; a crossing
one makes the script restart), places the claims and reads into a private workbench. There is
no barrier that waits for every participant to arrive. When all participants have read, the
Lua runs once on the coordinator worker and
one APPLY wave installs its writes under a single decision. Crossing blind
multi-key groups can restart placement, but they cannot keep doing so: a script, EXEC or
claimed multi-key command that a blind group has refused lists its keys on the server until
it has placed every claim. An MSET dispatched on a listed key takes claims
too, and age puts it behind the refused command. Only the blind groups already under way can
refuse that command again. Writes on other keys stay blind. The **optimistic** path
(PIN, READ, RUN) is for scripts that only read: those that cannot write, and those that did not
write the last time they ran. It pins the declared keys, reads a common cut into a private
workbench and runs Lua there; the pins make later writers keep the values of that cut, so nothing
has to be checked at the end (in strict order the keys are checked once more, VALIDATE). A script
that writes after all throws this run away and runs again claim-first. So whoever writes has had
claims on every key that it read since before it read them, and two scripts or transactions can never
each miss the other's write. A multi-shard `MULTI`/`EXEC` uses
the same claims and blind-group checks. On the first attempt of a writing EXEC the IO
can [prove the prefix finished](design/multi-key-commands.md) before sending any task. Then claims may be
placed on arrival. Other attempts keep the arrival barrier. All participants must
finish placement and WATCH validation before any queued command executes.
An EXEC whose keys all belong to one shard edits its values in place, as a single-worker script
does, when nothing can refuse it any more and nobody needs an old value. Any other EXEC first makes
a private version of each key it writes. [versions](design/versions.md) lists the conditions and
argues why nobody can see half of such a transaction.

Lifetimes do not wait for claims. A transaction that writes, a script or a command over several keys that writes
looks at its keys one by one and takes effect later, when the last claim is there and all parts have run. In between a key
can end, and another client can be told so. The unit comes after that answer, so it may not have found the key. Therefore
each part notes the earliest deadline among the keys that it has found alive, and among the fields of a hash that it has
looked at, and the last part compares it with the clock right before the decision. If it has passed, the unit starts over (`LiveUntil` in
[expiry_cut.h](../src/core/expiry_cut.h)). What a unit has found gone stays gone, because its claims keep writers out. So all
that it has found is true at one moment, its decision, although each part goes by the clock of its own step. A
transaction has one clock for all of its commands. It takes that when it has all its places, and the lifetimes that it sets
begin there. It fails if a key that it watches has ended by then. That is its answer, and it does not start over for it. Values that the unit has written itself do not count. It starts over at most once for each of its keys; if others
renew a key faster than the unit can compute, it then decides by its own clock. It also does so when it has claimed whole
shards, because among all keys of a shard some deadline always passes, and when it holds a CONFIG, FUNCTION or DEBUG SLEEP
command, which cannot be taken back. A pop from several keys notes nothing: it changes only the key that it takes from, and
it looks at that key again when it takes.

Script and function calls of a transaction run on the workers of their keys, and what they call
is what the commands queued before them left. A FUNCTION command therefore runs at its place
among the queued commands, on the worker of shard 0 between two joins of every worker, as CONFIG
does. SCRIPT commands run with the other connection commands when the transaction retires: the
worker that prepares the transaction follows, in the order of the queue, which scripts SCRIPT
LOAD and EVAL enter and SCRIPT FLUSH removes, and decides from that what each EVALSHA runs.
On either path the staged values, the workbench and its results are private
copies. Each is reserved in `Server` before it is made and returned when the
script retires. All running scripts share what physical memory leaves beside the
dataset and the function libraries. One workbench may hold what the keyspace
itself may: the live `maxmemory`, or the size of the dataset if that is larger. A
script that does not fit ends with an error of its own before any worker has seen
a write. The reply distinguishes `ERR cross-shard script staging limit exceeded`
from `ERR cross-shard script workbench limit exceeded` during execution.

[blocking.inc](../src/cmd/blocking.inc) registers waits with shard workers while
IO keeps responses pending. When one EXEC or script readies several keys on a
single shard, waiters are served in ready-key order. There is no global
ready-key order across shards. One waiter on several of these keys gets its element
from the first of them in its arguments that has one, at one instant for all of its keys: a worker that has
got hold of the client serves it on the spot when no worker of a key before its own owes it a look (one bit for each
shard); otherwise the command goes the way of LMPOP and keeps its places
([rules and proof](design/blocking-commands.md)). Deferred pops now emit keyspace notifications,
behind those of the push that serves them. The entries of SLOWLOG around a woken
BLPOP have no such order. Internal blocked-move continuations also prune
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
runs the same engine design: the same workers, pipelines, read-local lane and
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
   client, not merely applied by its shard worker.
2. **Reads are relaxed.** Pipelined reads of different keys may execute, and
   observe values, in any order. A read pipelined after a write to another key
   may run before that write takes effect, and a write pipelined after a read of
   another key may take effect before that read runs. Waiting for a reply orders
   everything sent afterwards after that command. A connection always reads its
   own writes, including unacknowledged ones earlier in the same pipeline, and
   finds no key older than an earlier command has found it, such as a COPY sent
   right before.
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

The end of a lifetime is an event like a write. Whoever is told that a key has
ended sees every command that found it alive. For this the strict engine has
one clock for all commands. It goes on only when everything is visible that was
decided by an earlier time, and it never goes back
([the rule and its proof](design/versions.md#one-clock-in-strict-order)).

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
| MP | A: `SET a 1; SET b 1` ‖ B: `GET b ⇒ GET a` | b=1, a=0 | Forbidden (rule 1) | Possible when a's worker runs late |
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
to a worker (for example, because that key holds versions).

| | Default (`--strict-order 0`) | Strict (`--strict-order 1`) |
|---|---|---|
| Same-key commands of a connection | In order | In order |
| Writes to different keys in one pipeline | May take effect in any order | Take effect in the order sent |
| A write's reply means | Applied by its worker; snapshot readers can miss it while another atomic commit is in flight | Visible to every client |
| Reads of different keys in one pipeline | Any order | Any order |
| Multi-key reads | Never split an atomic command; may pair a newer write of a pipeline with an older value of a key it wrote earlier | One instant |
| Modes | `1s`, `atomic` 0 or 1 | `1s`, `atomic 1` |

**Costs.** These are design expectations; measured costs are in the
[1.2 release notes](RELEASE-1.2.md#strict-mode). Single-key reads take the same path as in default mode, with slightly
larger per-command bookkeeping. A write that is pipelined behind an unfinished
write of its connection waits, before it changes anything, until that write is
performed, so consecutive writes to different shards form a chain that costs
about one worker hop and one wake-up per link. Pipelined write-heavy traffic and
MSET pipelines therefore lose much of their overlap. A write sent after the
previous reply has no unfinished predecessor. A write's reply also
waits until the committed prefix of atomic tickets covers the write; this
matters only for writes that create versions (atomic groups, writes to keys
that hold versions) while older atomic commits are still in flight.

A strict read-only EXEC, set or sorted-set combination, LCS or multi-worker
XREAD can take read claims up front. The last participant fixes a common
cut and time. MGET, EXISTS and TOUCH collect without claims and check that
no key changed meanwhile. If one did, they collect again, at most three
times, as long as that is likely to cost less than claims, which also hold
up the writers of these keys. Each worker judges that from its last reads.
Read-only scripts, RANDOMKEY and broad reads such as KEYS collect once
without claims and once more under them. This
is separate from a local read declining to its worker. A single worker
can finish a read in one step. A conflicting writer can wait behind a
claim. A write needing eviction while claims exclude it can fail with OOM.

In a pipeline, MGET, EXISTS, TOUCH, SUNION, SINTER, SDIFF,
SINTERCARD, ZUNION, ZINTER, ZDIFF, ZINTERCARD, LCS and PFCOUNT wait only for the
connection's earlier commands that may touch one of their keys (including
earlier local GETs still pending), and hold back only later commands that may
touch one of their keys: a later single-key command on another key, or a
keyless command that writes nothing, proceeds at once. Later multi-key,
script, transaction, blocking and whole-keyspace commands wait. KEYS, DBSIZE,
RANDOMKEY, SCAN, SORT, SORT_RO, XREAD and keyspace INFO wait for all earlier
commands of the connection to finish, and all its later commands wait for
them. With `read-local 1`, GET and the hash reads keep the local lane; MGET
goes to the workers.

**How it works.** When a write is parsed, the connection records its previous
unfinished write. Before the shard worker installs anything for the new write (no
value, version, claim or ticket), it checks that this predecessor is performed:
applied by its worker and covered by the committed prefix of atomic tickets. If
not, the task is deferred on that worker, in a queue per connection that writes
nothing shared. On every pass the worker checks the head of each such queue (one
progress word per connection, published by the worker that applies the
predecessor) and runs the tasks that became ready in the same batched path as its
other work; no message is sent to a busy worker. A worker about to sleep with
deferred tasks registers on those connections (and on the committed prefix), so
the predecessor's completion, its IO thread's retirement pass or the advancing
prefix wakes it. No wake is lost that way, in any order of these steps
([model](../tests/v13_gate_litmus.py)); in 1.3 a worker with deferred tasks or
replies under way also looks after 1 ms, which finds nothing new. Later
same-key commands of that connection wait behind it. A write's reply
retires only once the prefix covers its own ticket. Worker reads of keys with
versions resolve them against the prefix current at execution, and the
read-local lane refuses such keys. A multi-key read records, for every key, the
key's change mark (a per-worker counter per hash bucket, advanced by every
physical change of a key: write, in-place edit, delete, expiry or eviction,
TTL change, version install or collapse, and by every worker lookup that is not
a declared read), the object it returned and that version's commit ticket. It
then validates every key on its worker: same mark, same shard epoch (advanced by
FLUSH, SWAPDB and DEBUG RELOAD), the same object and ticket when resolved at
the prefix current at validation, and no crossing of the key's own deadline;
every worker also checks that the database map it was routed with is still the
published one (a SWAPDB in between makes it retry with the new map).
Readers of the whole keyspace (KEYS, DBSIZE, RANDOMKEY, keyspace INFO) instead
check a per-worker membership counter (creation, deletion, expiry, eviction, TTL
changes), an unchanged prefix unless the worker holds no versions, and no TTL
population when time moved. All samples precede all validations, so equal
marks and tickets mean every returned value was current at one common instant.
A worker that reports a key as expired
publishes an expiry watermark, and the read-local lane refuses TTL keys below
that watermark or within 2 ms of their deadline, so once any read has seen a key
expire no later read returns it. Units that write follow the rule on lifetimes
[above](#ordering-and-atomicity), as in the default order.

**Outside the contract.** RESP3 pushes keep the timing described above. Expiry
and eviction are deletions made by the server at times set by clocks and memory,
outside every connection's order. Server state (CONFIG, SCRIPT, FUNCTION, ACL,
CLIENT, DEBUG) is not part of the key-value model, and MONITOR shows commands
when they are parsed. A SCAN traversal over several calls is not a snapshot.
OBJECT FREQ and IDLETIME tell how the key has been used lately, and every read
changes that; it is not part of the key's state either.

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
number of pages; the strict thread-locals take a page-aligned prefix of the TLS block,
so every default TP-relative (`%fs`) offset is the same; strict static
initializers are kept out of `.init_array`; the GOT slots only the strict engine
needs are absorbed by its RELRO block (measured by a default-only reference link
of the same objects). `tools/strict_engine_layout.py` checks at build time that
every default section and symbol keeps its size and page offset, every default
TP offset, and identical dynamic symbols, PLT relocations and constructors. The
only default-mode costs are the selector's `strict_order` test at boot, the
static-TLS prefix in each thread (initialized by the C library at thread
creation, never touched by default code) and the file size. The Lua VM and its
helpers, the allocator, logging and signal handling have one worker: the default
objects (the strict engine shares the Lua VM; each engine installs its own
handlers only when it runs). In default mode the strict engine allocates nothing
and starts no thread; in strict mode the default engine has run only its static
initializers and the configuration parse, and starts no thread.

## Local reads

`read-local 1` enables eligible string GET/MGET and immutable hash reads in fused
mode. The hash commands are `HGET`, `HMGET`, `HGETALL`, `HKEYS`, `HVALS`,
`HEXISTS`, `HLEN` and `HSTRLEN`; hashes with field-expiry state use the worker.
Read-local 0 allocates no view state and uses the original worker command rows.
There are no separate hash-view or read-order switches.

A shard's views and directories share a [byte budget](info.md)
derived from cache capacity and the memory limit. `hash_view_limit` reports
it. A view can contain at most 8,192 fields. The reader copies at most
1,024 cache lines (64 KiB) per read. More than 32 fields use a hash index.
The field bound follows from the space for two four-byte entries per field
in that copy allowance. Hashes with field deadlines, missing views and
larger copies go to the worker responsible for the shard.

Reads served there pay for a view in bytes. A first read alone does not
build a view. A large build continues in slices and publishes only after
its last row. A write invalidates both a published view and work in
progress. When space runs out the clock scan evicts unused views.
See [local read safety](design/session-reads.md) and [slicing](design/long-reads.md).

A value that the worker would lend (`zc-min`) is not copied by a local read, and an
MGET with more keys than all workers take in one turn is not read in one local
attempt; both go to the workers. The slow log, the latency monitor and
`latency-tracking` see local reads by the workers' rules. With `maxmemory`, a
local read is reported to the key's worker only if the report would change the
key's age (LFU counts every read). The worker takes the reports before each
command and is not woken for them unless a reader's log is full.

Read-your-writes and per-key monotonic reads hold. An earlier unfinished command
orders a younger local read when their keys overlap; broad routes conservatively
conflict with every key. Reads of different keys on one connection may execute
out of order, as in Dragonfly. Replies still retire in request
order. A single MGET, MULTI/EXEC, script or atomic group retains its per-operation
atomicity under the configured atomicity contract. Default MGET sees an atomic write whole.
It can combine values from separate writes that never coexisted. Use a
transaction or script for a common instant.

Admission, outstanding-write tracking, and demotion are in
[io_loop.h](../src/core/io_loop.h), [rob.h](../src/net/rob.h), and
[read_local.h](../src/core/read_local.h). Execution is in
[ex_loop.h](../src/core/ex_loop.h). Eligible GET/MGET and hash commands enter this
lane, and only in 1s. Connection
state, outstanding overlapping writes, broad worker routes, and notification or
store-safety requirements can send them to ordinary worker tasks. **Capacity pressure defers, never demotes.** Quota
refusal and lane-full admission both end the parse pass with the frame still
unconsumed; no local or worker task has been published.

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
affected reads and their transitive key-overlap set into worker queues in program
order. It reserves queue capacity before publishing that change. Conservative
write sets demote conservatively; unrelated precise reads may remain local. This safety demotion is distinct from lane
admission deferral. Completed replies still retire through the same ROB.

GET, hash reads and every width of MGET get one local attempt. Before
probing, the worker records the lookup state of every requested key.
For pending mutations it also records the corresponding safety cell and
epoch. After copying a private reply it checks the whole set again.
A hash read must still have the same immutable view. A failed check
discards the copy and routes the command to the worker. No local retry
loop is needed. This validation is distinct from QSBR, which protects
the lifetime of every pointer used during the attempt.

During resize, readers search the old table first. The worker publishes a
destination before retiring the source. It marks unsafe keys before an
atomic exchange and keeps them marked through publication or rollback.
The filter can conservatively refuse a colliding key. Accepted accesses
go back to the worker for eviction and cache updates. It checks identity
before using a report. Readers do not modify the value or its score.

Each hash cache has a directory that doubles when it is half full. Old
directories stay allocated until shutdown, because the parser looks into
one without a reader window. Reserve the rounded array cost
before publication. A grant becomes allocated and live at publication.
Removing a view drops its live bytes. Only the grace callback returns
the physical charge. The projected cost after grace cannot fund a new
allocation. See [memory accounting](info.md#delivery-and-memory).

## Persistence and side effects

[snapshot.cc](../src/snapshot/snapshot.cc) prepares tables, closes new atomic
group admission and drains outstanding apply work, waits until every worker's
tables show for each key what the newest read finds, freezes workers, establishes
a common time/commit cut, and marks tables before capture. The wait is for the
read points that were in use before, with the relief a FLUSH in flight gets:
workers give back the read points of commands that have run. BGSAVE resumes normal
execution during capture; SAVE keeps execution paused through completion.
Workers serialize pre-images before mutating unvisited snapshot values and emit
bounded chunks through the hooks in [format.h](../src/snapshot/format.h). A
finished chunk waits in its shard's line in memory, not in the command that made
it. A slow device holds writers only once the save's share of the free memory is
used up. The same rule holds for the log, see [persistence](design/persistence.md).
One IO worker writes, syncs, and renames the completed file. While a snapshot
holds a connection's write on a worker, later scatter/EXEC tasks from that
connection wait behind it. A BGSAVE inside EXEC is scheduled for later service in both engines.
An interrupted capture cannot publish a partial image. The file of a capture whose
process died is deleted by the next boot; whoever writes one holds a lock on it. A save can
withdraw an unclaimed transfer. Once claimed, the transfer must finish.

A final save has no total deadline by default. Ten seconds without
progress can end a coordination wait. An outstanding device request can
keep waiting after a warning. A configured shutdown deadline covers the
final log drain as well. A failed save normally leaves the process running.
A failed final log drain can produce a nonzero exit.

[aof.cc](../src/persist/aof.cc) records logical per-shard streams in checksummed
binary frames, with one IO writer (and, with epoll, threads for the syncs and
for the writes of a slow device, [syncer.h](../src/persist/syncer.h)), group-commit dependencies, and recovery
validation. A loader ([recovery_stream.h](../src/persist/recovery_stream.h)) goes
through a file twice. The first pass checks every frame and record and keeps only
where each shard's frames are. In the second every worker fetches the frames of
its shards in file order and makes its values, one record at a time. Rewriting produces a snapshot base and incremental logs selected by
a manifest. [aof_stream_owner.h](../src/persist/aof_stream_owner.h) prevents
physical control records from interleaving inside a large record. A group
decision and its complete records must be recoverable together. The log
writer places a group's commit before a later write that depends on it, so
a power failure cannot leave the dependent write alone in the recovered
prefix. See [log order](design/persistence.md). A read
can depend on earlier writes from several workers. A log failure can leave
a visible effect without a recoverable record. See [write, sync and reply
rules](../README.md#aof-replies-and-recovery) for each policy.
`net-io` selects uring or syscall file operations. These persistence formats are
independent of the Redis value codec in [serialize.cc](../src/cmd/serialize.cc).

[pubsub.inc](../src/core/pubsub.inc) owns IO-side subscription and delivery work.
[notify.inc](../src/cmd/notify.inc) connects worker mutations to notifications,
tracking invalidations, and save-schedule mutation counts. The worker of the
connection publishes the events of a command. The worker gives each event its place
in the line of its key when the key changes, and a publisher waits for the units
ahead of its own, so the events of a key follow its changes
([rule and proof](design/keyspace-events.md)). With `--atomic 0` a command that spans
shards can interleave with another change before its events take their
places. An MSET being decided when the first subscription becomes active
can also miss its place. A subscriber sees no global order across keys.
The command registry
selects observer-enabled handlers when those facilities need them.
[tracking.cc](../src/cmd/tracking.cc), [climon.cc](../src/cmd/climon.cc), and
[acl.cc](../src/cmd/acl.cc) implement client tracking, client administration and
monitoring, and authorization respectively.

## Runtime rebalancing

A worker's pass is what everything that it owns and everybody that it serves
waits for. With `key-lb 1` a worker that has lastingly more to do than another
one gives a shard to it, with `client-lb 1` also connections. One rule decides
both ([pull.h](../src/core/pull.h)). The reasons, the proof and the model are in
[balancing](design/balancing.md).

Every worker publishes running totals at the end of a pass: its time as an
worker and at work, the commands it began and read, its passes. The worker with
more to do compares itself with the one that has least, over 32 intervals in a
row. It asks and wakes nobody. A unit leaves if

- it had more work of the unit's kind than the other, by more than the unit
  takes: worker work for a shard, all work for connections. Half of the
  difference has to be at least one part in 32 of its work. Less is left alone;
- the counts of commands say so in every one of the intervals. Time swings by up
  to 15% for seconds, because a worker that falls behind pays more per command.
  Counts hold still. They are weighed: a worker with one shard of long commands
  counts for what it has to do;
- whoever arrives waits longer at it than at the other, by more than the unit
  adds there;
- the waiting this saves in the time it was observed is at least twice what the
  move costs;
- a connection has no home, or its worker has more than twice the work of the
  other one. Home is the worker on whose core its packets arrive, wherever it is
  served. Connections over loopback have none.

An even load therefore moves nothing: 32 intervals in a row agree by chance once
in four billion comparisons. Nor does one long command or one long pause decide
anything. It lies in one interval, and averages leave the largest one out. A worker with one hot shard ends with that shard
alone. The hot shard stays, because moving it would only move the problem. With
`client-lb 1` its connections leave as well, as long as it has more to do than
the others. Idle time counts for nothing. A worker that waits for a slower one
is idle and has nothing to spare. Each move makes the longer of two waits
shorter, so moves come to an end under a steady load. At rest two workers differ
by at most one unit or a sixteenth of their work.

Worker work and connections are added up in one measure that is the same for all
workers: connections' worth, the time that reading and answering an average
connection takes. Connections count by their number, because how much they send
depends on how fast their worker is. Busy ones beside idle ones are told apart
after some seconds.

The price of a move is the waiting that the last one caused, measured from the
seal on, by how often the shard is named. An attempt that was given up is paid
once by the next one. A move that is taken back before it has paid for itself
makes the way back dearer until then. Nothing else is remembered.

A new connection goes by the same count to the worker with the least work, so the
balancer has nothing to move on and does not fill up a relieved worker again.
It stays where it was placed. So worker work counts for it only as far as it has
lasted, in every one of 32 counts (about 3 s): a hot key does, a script of some
seconds does not.
One whose packets arrive at the core of a worker stays there up to twice the
least work ([accept_place.h](../src/core/accept_place.h)): served elsewhere,
every request waits in two queues and takes the time of two cores. The balancer
keeps to the same rule, or it would undo what the listener has decided: up to
twice the least work, whoever has a home stays where the listener put it.

1. Workers report at the end of a pass. The source answers last. This round
   holds nobody up. It measures the longest step that anybody takes: a wake, a
   pass, the source's log and readers. That is how long nothing may happen
   afterwards, with a floor of one timer tick. Each answer and each task that
   the source works off renews the deadline. An attempt that ran out doubles
   the allowance, and the round itself has the same kind of deadline.
2. Workers stop new starts on the selected shard, finish existing work and
   post outstanding obligations before acknowledging. Frames for that shard
   stay unread. Scripts, EXEC and scans can also wait. Unrelated point
   traffic continues. A hold elsewhere does not veto the move.
3. The source drains its captured queues, notices, access reports, log and
   retirement positions. Until the claim, withdrawal or timeout leaves
   ownership intact. A running handler can delay a deadline check.
4. Claim excludes cancellation. The source detaches the shard and publishes
   the route. The recipient binds worker state and ends the transition.
   Only the worker retires storage. Workers with late releases or WATCH
   removals keep them until they can post to the current worker.

Connection moves require `client-lb 1`, the default. The source pauses parsing and
releases the admitted reply prefix, and waits until the commands and the
send under way are done, up to a deadline. An unread suffix can move. Active
MULTI, WATCH, a blocked operation, capacity wait, TLS or pinned buffers
prevent a transfer. An inactive transaction object
after DISCARD does not pin the connection. A failed attempt restores the
source's saved position. Requesting receive cancellation alone never
authorizes buffer reuse. The issuing worker waits for the terminal completion.
Until then the connection belongs to the source, and what is told to all
connections there reaches it too, as the end of a CLIENT PAUSE. So the source
takes it off its lists when it leaves, not when the move is asked for. Only
these two workers have a part in a move. The others go on or sleep.

For subscriptions the source fences each publishing home. The destination
installs the connection and tracking routes before publishing its address.
Old routes forward late arrivals until the fences complete. A client catalog
walk cannot skip a client in transit. This matters for CLIENT KILL and ACL
user deletion as well as for CLIENT LIST.

## Layout and code boundaries

The default engine locks `Op` at 384 bytes (64-byte aligned) and `Client`
at 1,984. Strict uses 448 and 2,112 respectively. Other locks in bytes
are `ThreadCtx` 1,408, `Shard` 1,440, `FlatStore` 944, `Rob<64>` 192,
`AtomicEntry` 144 and `Config` 624. Inert storage preserves the offsets of
surviving members. These sizes exclude queues, views, private scratch and
other separately allocated state.

Many mechanisms are header-defined for specialization. The `.inc` files are
textually included implementations, not separate translation units. In
particular, `flatstore_atomic.inc` supplies members inside `FlatStore`, and
`xshard.cc` includes several command-execution mechanisms. The
[directory map](../src/README.md) names each boundary; the [Makefile](../Makefile)
is the authoritative list of compiled translation units.
