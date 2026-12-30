# What a connection can read

Each connection remembers the decisions it has observed. A read of several
keys needs a point that includes the relevant completed writes. It must
also account for earlier changes on that connection which have no decision
yet. An observed ticket for an unrelated key cannot settle such a change.
For a single key the order of work in its queue supplies the dependency.

For example, after MSET a 1 b 1, an MGET a b must not see half the MSET.
Two separate SETs have two separate decisions. The default engine can
combine results of separate writes. The strict engine requires one common
point across the read.

## Proof of the first lookup

The IO worker starts keeping a list of writes when a command first needs it.
Marking the whole earlier pipeline as a write makes even an unrelated MGET
wait for a long read to retire. The worker has two sources of information.

* Before the oldest live slot, any command could have written any key. The
  highest ticket drawn at startup of the list covers those commands. Keep
  the retired prefix as an unknown write until the read cut covers that
  ticket. A blind write cannot discard that information.
* From the oldest slot to the next dispatch, the IO worker still owns every
  command's arguments. It visits each published slot once, in issue order.
  Reads add nothing. For a possible write it records the command number
  and all hashes from the routing plan, including sources. An opaque plan
  or lack of room keeps the conservative all-keys wait. While the list is
  being built, even a resize cannot forget a live command. The retired
  prefix is accounted for after the last resize.

No other worker can advance either end of this connection's buffer, reuse
a slot or change its arguments during the visit. A worker can finish a
command concurrently. The visit uses only the parser's command metadata,
never its reply. The normal lookup checks execution with an acquire load.
It either waits for a matching writer or includes the completed writer's
ticket. Retirement transfers outstanding MSET tickets to the same list.
Thus the first lookup has the same dependencies as subsequent lookups
plus any history whose keys are no longer available.

With local reads, publication marks each pre-arming write in the buffer.
These writes and opaque writes may match any key. Later recorded writes
match by hash or key set. A match still excludes local service through
retirement. When a command goes to the workers, the parser checks the
matching slots for execution. A slot number identifies one live operation
throughout the lookup. Its state can progress to `AofWait` or `Done`,
and neither can return to execution. The first successful acquire per
slot therefore covers duplicate keys too. It exposes the single-key
writer's observation or the group's decision ticket. The read takes
the maximum over all matches. A blind write needs only execution.
Strict order uses its own admission rule.

The initial visit ends at a fixed dispatch position. A local ring hit
can check at most one window of distinct slots. Each unfinished writer
eventually completes under worker progress. The existing execution wait
requests notification even for a writer waiting on the log. The worker
still orders operations on each key and the sender still retires replies
in order. Neither loop acquires new work.

[`open_writes_unit.cc`](../../tests/open_writes_unit.cc) tries both orders of
a read and a write, every completion, retirement and lookup order, and
cuts on either side of the retired ticket. Its controls erase each part of
the rule. [`v13_units_unit.cc`](../../tests/v13_units_unit.cc) checks the
parser before any worker runs and every order of two writer completions
and a worker lookup behind a held reply. [`read_local_write_ring_unit.cc`](../../tests/read_local_write_ring_unit.cc)
checks both pre-arming slot types. These checks assume the routing plan
names all affected keys and say nothing about scheduling speed.

## Reads on the connection thread

With `read-local 1` a worker can serve a clean read directly. It uses an
immutable value and announces when it has finished using old storage. A
writer publishes a replacement. Reclamation waits for the readers that
could still have seen the old address. This keeps the read free of retry
loops. A dependency that cannot be resolved locally takes the ordinary
execution path.

A local hash copy must fit both the shard's budget and the
[limits on hash views](long-reads.md). For instance, dividing 256 MiB
evenly among 256 shards leaves 1 MiB per shard. A large hash remains
readable by the worker responsible for its shard.

### Proof for a run of local reads

Only the connection worker adds to its queue. Behind a queued MGET it
may add another read that qualifies for that queue. It keeps any other
frame for the next pass, before recording a write, ordering worker work
or running command hooks. The newest queued MGET fences the connection.
The pending filter includes every argument of every queued MGET. Clearing
a prefix can leave extra bits, never a missing key. Once the fence lifts,
a write still checks any remaining point reads in the usual way.

The worker copies a mixed run in order. A successful copy has no pending
version on any key, so even a read with the old pass cut can see that
base value or a successor. A failed GET normally takes its overlapping reads
to the workers. With an MGET still queued, the whole remaining run follows
in issue order. Otherwise a later MGET could leave before an earlier,
disjoint one and clear its fence. Each worker read starts at the current
watermark, which covers the original cut and its `Client::seen` check.
Registering a scatter can advance that cut again. The next read takes
its cut afterwards, even for one shard. A deferred suffix keeps at least
the last such cut and its worker routing. Thus neither a local prefix nor
a confirmed scatter can be followed on the same key by an older view.

Local completion and worker handoff remove prefixes, so only removing the
last MGET releases the fence. With worker progress each wave takes at
least one whole command once there is room. The lane charges keys,
including repeats, and gives way between gathers. Reply order remains
the ROB's job. Strict order retains its own admission rule.

### Work per pass

The lane already has room for one gather per worker, at least one
connection window and one task per shard, rounded up to a power of two
by `task_lane_slots`. A GET or hash lookup uses one place. An MGET uses
one per key, even for 100 copies of the same hot key on one shard.
An MGET larger than a gather runs alone. The existing width check sends
one larger than a gather per worker to the workers. Thus every eligible
command fits an empty lane. Arity excludes zero keys. An invalid lane
size fails initialization. No cache sizes, clock or traffic samples enter
the calculation.

For 16 shards and one worker per core up to the worker limit, these are
the capacities of an empty lane before any smaller visit or ROB limit.
The container has the same result with one or two workers.

| Capacity | M1 | M2 | M3 | M4 | M5 | M6 | M7 | M8 | M9 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Workers | 128 | 8 | 14 | 28 | 64 | 4 | 1–2 | 4 | 128 |
| Keys | 4096 | 256 | 512 | 1024 | 2048 | 128 | 64 | 128 | 4096 |
| 100-key commands | 40 | 2 | 5 | 10 | 20 | 1 | 0 | 1 | 40 |

## Checks

[`rltopo_unit.cc`](../../tests/rltopo_unit.cc) forces a wide gather and a
partial worker wave. [`rlfence_unit.cc`](../../tests/rlfence_unit.cc)
checks the newest fence across slot reuse. The model assumes a clean
base and ordered worker queues. It explores local copies and partial
handoffs across two commits. Packet counts are checked separately in
[`read_local_lane.py`](../../tests/read_local_lane.py).

[`v13_owncut_model.py`](../../tests/v13_owncut_model.py) and [`own_reads.py`](../../tests/own_reads.py) check reads after earlier writes.
[`v13_reader_window_litmus.py`](../../tests/v13_reader_window_litmus.py) checks publication against reclamation.
[`readlocal_cost.py`](../../tests/readlocal_cost.py) compares replies with Redis. With eight loopback workers
and local reads enabled, INCR gained 3% and SET gained 7% over 1.2.1.
