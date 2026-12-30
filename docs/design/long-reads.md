# Sharing a worker with a long read

There are two decisions. Before execution, `reorder 1` can hold an
expensive read of one known key. During execution, a read that supports
suspension can pause even with reordering off. Neither changes the order
of replies on a connection.

## Admission and service

Execution history estimates the work. A prediction during parsing cannot
authorize a hold by itself. A later command can pass only when the
dependencies permit it. A conflicting operation forces the held work to
run first. If storage for a hold cannot grow, run the command directly.
With local reads off, short commands can pass unrelated long reads. With
local reads on, GETs already bypass them and a mix of GETs and SETs can
still use reordering.

The worker alternates ordinary and long work. Without reordering both get
turns of equal length, and with `reorder 1` the server looks for the
[better share](#how-the-time-is-shared). Within long work the worker shares
time between starting held reads and resuming paused ones. Unused time
goes to the other work. A slice is cooperative, so an individual native
operation can overrun a turn. A command alone can keep going while
checking for new arrivals between pieces.

## How the time is shared

Turns of equal length are fair, but not always a good bargain. A pipeline of
GETs is answered when the slowest of its workers has answered, and each of
them may be in a turn of long work. With a little more time for short
commands far more of them get through. GETs beside BITCOUNTs of 64 KB on
other connections, 16 workers, with a fixed share for each run:

| Time of the others, for one unit of long work | GET, M/s | BITCOUNT, M/s | Product |
|---:|---:|---:|---:|
| 1 | 1.95 | 0.80 | 1.56 |
| 2 | 4.37 | 0.54 | 2.36 |
| 3 | 6.24 | 0.38 | 2.34 |
| 4 | 7.23 | 0.29 | 2.11 |
| 6 | 8.44 | 0.19 | 1.61 |
| 12 | 9.93 | 0.09 | 0.87 |

So the server searches for the share, one for all workers
([time_share.h](../../src/core/time_share.h)). More time goes to the others as
long as they gain more by it, in percent, than long work loses. That is where
the product of the two rates is largest. Where time is worth the same at every
share this is one half for each. The others never get less than that, and
long work gets at least one part in 33.

- The server tries two shares in turn, 1.2 to 4 times apart, and goes toward
  the one whose product is larger. Differences add up until they are certain.
  The steps get longer in the same direction, and shorter when it turns back.
- A trial lasts until some worker has had 32 turns of long work while others
  waited. Its length therefore follows from the machine and the load. The
  first trial after a change is not counted, because what clients sent before
  is still on its way.
- Doubling the share of the others has to bring one percent. A load that asks
  for less than the server can do keeps equal turns.
- If both kinds of work waited at the same time for less than half of a trial,
  the turns are equal again. A single long command never meets another share
  for more than 32 turns.

### Medium reads

Setting a medium read aside is good for the others beside some loads and bad
beside others. 16 workers, half of the connections send GETs and half of them
the read, in million commands per second:

| Medium read | They run together: GET, read | The read is set aside, equal turns: GET, read |
|---|---:|---:|
| BITCOUNT of 64 KB | 1.12, 0.96 | 2.26, 0.76 |
| BITCOUNT of 16 KB | 1.14, 1.89 | 2.69, 1.31 |
| LRANGE of 100 elements | 2.90, 1.17 | 2.12, 1.15 |
| HGETALL of 20 fields | 2.89, 2.67 | 2.22, 1.78 |

So the server asks this question too. For some trials medium reads are set
aside, for some they run with the others. They are set aside for the sake of
the others, so they run with them only if the others get more commands done
that way, at least a twentieth more.

- The answer holds for 32 times as long as the question took. Trying the worse
  way therefore takes one part in 32 of the time at most.
- After a change nothing counts until the medium reads that were set aside
  before it have had their turn. While they wait, their clients send nothing
  new, and the others look faster than they are.
- Each worker judges every command by both borders all the time, so a change
  takes effect with its next pass. While medium reads run with the others they
  cost what they cost without reordering, and take no clock of their own.

`reorder_medium_aside` in INFO shows the answer.

### What is counted

The search counts the commands of the others and the time of long work.
Counting long commands instead would say little, since one of them may take
seconds. Commands on the connection of a long read wait for it, so with both on
the same connections more time for the others gains nothing, and the search
finds that out as well. `reorder_time_share` in INFO shows the share it has
reached.

A model runs the class of the server against loads measured with fixed shares
([v13_time_share.cc](../../tests/v13_time_share.cc)). It has to reach the best
product within 7% in every tenth of a second, to keep equal turns where they
are best, and to follow a load that changes. Two controls have to fail: a
search that counts the first trial after a change, and one that leaves out what
long work loses.

## When a read is set aside

A read is a candidate when it is longer than a gather of cheap commands on
this worker. To set it aside costs about one pass of the worker, P, and
everybody behind the read waits that much longer. It saves the ordinary
commands behind it the time of the read, R. With k ordinary commands for
every such read it pays when

    k * R > (k + 1) * P

The worker knows R from the pace of earlier slices of the same kind, P from
its last passes that found nothing, and k from a count over the last B * B
candidates, where B is the width of a gather. Three cases follow.

- All commands are alike. Then k is 0, a pause protects nobody, and the
  reads are answered as they come. The cheapest command ever seen on this
  worker makes no difference, so the rate does not depend on what a worker
  happened to measure at its start.
- Many commands are short. The right side approaches P, and every read
  longer than a pass goes behind them.
- R is B passes or more. The read is set aside in any case, since the price
  is at most one part in B of its own time.

A read whose pace is not known yet is always set aside, which measures it.

With `reorder 1` a read is set aside before it begins, and a gather alone is
no border. Long reads that come with every second command empty the caches,
the cheap commands get dear, and the gather grows beyond the read that makes
it long: beside BITCOUNTs of 64 KB, which take 7 us, it took 28 us, and
nothing was set aside any more. So a read whose work grows with its key, one
of those that can pause, counts as long from the time of four cheap commands
on. One cheap command alone can take that long with cold caches. Every other
command needs the time of a gather for it. Beside LPOS over 100,000 elements
many a GET took longer than four cheap ones. When those counted as long too, a
third of the GETs was lost.

A read between the two borders is a medium one. What it costs to set it
aside is more than P: passes with fewer commands, and shorter replies in
each. That depends on the size of the replies, the caches and the clients, so
the server [tries it](#medium-reads).

What shares a connection with a long read gains nothing, because replies
keep their order. With nine GETs and one such BITCOUNT mixed on every
connection `reorder 1` answers as many as `reorder 0`.

## How a slice finds its length

A slice gets as many rows as fit into its time at the pace of the slice
before. Short slices say little, so a slice teaches only if it was cut by its
time or had as many rows as fit into a piece at the pace so far. A turn never
begins with less than a piece. Therefore the first slice of every turn
teaches, unless the command ends in it, and a wrong pace lasts for one slice.

[`v13_s3_policy.cc`](../../tests/v13_s3_policy.cc) starts the rule from every
pace that can be stored and counts the slices of a turn, 2 at worst. The rule
before it, where only full slices taught, could stay at one row per slice for
good and is the negative control.

## Why a paused answer stays valid

A suspended read retains its cursor and pins the version it is reading.
Replacing a value leaves that version available. A cursor into the live
replacement would mix two instants. The last slice releases the pin.
Reply bytes stay with the original reorder slot until the command is
complete. A wake on completion prevents a final slice from leaving a
sleeping reply worker behind.

A large hash view is built in pieces. Reads at the shard pay for the
build in bytes. Publication follows the last row. A write discards a
draft as well as a published view. A local copy is bounded by 1,024
cache lines. Two four-byte index entries per field give the 8,192-field
limit. See [session reads](session-reads.md).

## Evidence

[`v13_reorder_model.py`](../../tests/v13_reorder_model.py) checks same-key order. [`v13_pause_native.cc`](../../tests/v13_pause_native.cc)
walks the command registry. [`v13_pause_pairs.py`](../../tests/v13_pause_pairs.py) changes data, moves
shards and flushes while a read is paused. In its view experiment the
longest HLEN contributing to a build on 8,000 fields held the worker
for 27–50 µs, against 182 µs before incremental construction. Copying
more than 64 KiB still requires service at the shard.

## Sharing a packed collection

### Proof

**State and steps.** A worker holds its most recent immutable block. Each
cursor holds a strong reference and owns its position, range, direction,
hidden fields and number buffer. On the worker, pinning compares the
decoder, kind, entry count, encoded length and every encoded byte. On a
miss the worker copies the bytes, records each payload's offset and length
in block order and sums those lengths. The completed copy takes one
charge against reply storage, including its index and shared allocation.
A failed allocation or charge publishes nothing and the handler can
answer directly. Optional credit cannot start a shortage round.

**One answer.** Both compact representations use the same length prefixes.
Equal blocks split at the same boundaries by induction from offset zero.
The same decoder therefore produces the same rows, including the choice
between binary integers and raw set members. Object addresses, keys and
time need no role in equality. Hash deadlines are resolved separately
for each pin. Hidden entry number i at offset h in row order has h − i
visible predecessors. Counting those predecessor counts at most equal to
the requested visible index gives exactly the hidden prefix to skip.
A sorted range adds or subtracts its own ordinal from its starting rank.
Writing, deleting, promoting or replacing the source cannot change the
copy or another cursor's place.

**Lifetime and progress.** The worker runs the continuation in its own
long-work queue. A hash view draft also takes a pin, and can follow its
store to a new worker. Its reader holds a reference independently of
the original worker. No stored span points into the live object or
into another reader. Replacement, quiet-worker input trimming and thread
exit drop only the worker reference. The last reference returns the
charge. One worker can thus retain at most one unneeded block. On M1
through M9 the size is the allocation for the actual bytes and entry
spans, with zero retained after idle. Even alternating distinct keys
need no history, hardware input or tuning. Every comparison and build
ends at the block length. Each row consumes one position under the
existing grant. No loop waits or changes receive batches or writeback.

**Checks and limits.** [The pin unit](../../tests/packed_rows.cc) drives
the real decoders, compares the storage addresses of 256 simultaneous
readers, checks credit refusal and tries all 10,080 orders of two pins
with two slices each, two same-length writes and an idle release.
Removing the byte comparison must fail the model. The packed case in
[the paired test](../../tests/v13_pause_pairs.py) requires an acknowledged
write inside a pause and checks every reply against all admissible states.
These checks assume serialized access to the source during a pin. They
give no bound on the cost of a miss or a sequence of distinct keys.
The feature interactions below apply to packed and expanded pins alike.

## Collection pages

HSCAN, SSCAN and ZSCAN used a worker's time estimate to end a public page
after 64 slices. A cache miss or a change of worker could change the reply.
The estimator now chooses only when to give the worker back. The keyspace
SCAN has its own shard boundary. Its strict path and RANDOMKEY still use
their existing service bounds.

### Proof

**State and steps.** The worker resolves the object, the field deadlines
and the options once. A short page runs in the handler. For a longer page
the worker pins the rows as for HGETALL, SMEMBERS or ZRANGE. It also pins
the front and any retiring index, including their masks and table marks.
Each physical array has its own versions. Insertion, removal, clearing a
tombstone, renumbering a dense row, and migration of a slot between arrays
preserve the old entry before changing it. Migration saves both ends.
Retiring an array transfers its storage to its readers. The worker can
replace or detach the key without borrowing a pointer from the new object.

**One version.** At each index the first saved entry, or the unchanged
live one, tells the same home, row identity and probe stop as at the pin.
This holds initially and each of the writes above preserves it. The row
pin supplies the corresponding original bytes even after swap deletion
or reuse of a sorted-set node address. Unfolded hash rows and extra set
members have their eventual homes. A shared set overlay cannot join its
base while pinned. A failed preservation raises an allocation error on
lookup and the executor discards any partial reply. Compact pins copy
the packed block. They have no public position beyond the call.

**Between calls.** In bit-reversed order a home is an interval of hash
prefixes. Doubling divides it into consecutive intervals. Halving can
revisit part of an interval. A step visits the small home and all
remaining children in the large table before advancing beyond that
interval. A rebuild uses the same member hash, including the original
hash field seed after random draws. Thus any continuously present member
whose prefix the cursor passes is visited on that page, even if it moved
while the page was running. No proof of uniqueness spans two calls.
Filtering may suppress a visit from the reply.

**Progress and cost.** Each group advances the cursor and spends at least
one home. COUNT counts examined members including ones that MATCH rejects.
The sparse bound is ten times COUNT with saturating multiplication, checked
at the same group boundary. On M1 through M9, COUNT 10 gives 100 homes
and COUNT 200,000 gives 2,000,000. The factor ten and omitted COUNT of ten
come from Redis. Zero and negative counts are errors. No hardware input
is needed, including for a cold worker, an empty MATCH result or one hot
key with large values. Each emission consumes a saved identity. The
worker schedules probes and reply rows with the existing slice grants.
The same Op retains its arguments and reply until completion or discard.
Receive and writeback need no new decision, wait or shared counter.

**Checks and limits.** [The model](../../tests/scan_pages_model.cc)
uses the production table, pins and cursor. It tries all interleavings
of two readers and four changes for growth, shrinkage and rebuild, then
requires each missing preservation to fail. [Worker tests](../../tests/v13_pause_native.cc)
compare suspended replies with direct replies after writes. [Live tests](../../tests/scan_pages.py)
check both engines, visibility, whole walks, peer service and release.
The proof assumes worker serialization, a free probe stop and service of
ready continuations. It does not bound scheduler delays, individual
probe chains, large individual values, kernel I/O or allocation time.

### Proof of the shortcut within one slice

**State and steps.** The executor takes both pins before starting a page.
The index pin records the generation and the addresses of both arrays.
A set owns its table through the row pin. A sorted set keeps its nodes
and member index through the same holder as ZRANGE. A hash pins its rows
separately, so its index also has a weak reference to the table header.
It becomes strong only within a slice. Holding it between slices would
change the writer's decision about whether the table is private.

**Safety.** At the start of each gather or emission, require that the
header is available, both array identities and generation still agree,
neither index version has saved a slot, the row version has saved nothing,
and the source has no overlay. A failed save counts as a change.
The old allocations stay owned while pinned, so even generation wrap
cannot give a different array the same address. By the preservation rule
above every probe, stop, row number and node then agrees with the pin.
The worker runs no writer inside a slice. The ordinary table step can
therefore use the same cursor and charge the same homes and probes.

A set keeps the marked slot beside its original dense index. Hashes and
sorted sets already have a direct address through a row number or node
identity. After any intervening change the indexed set lookup uses the
dense identity, and all three readers go through the pinned versions.
Even an emission following a clean walk must check again. Removal, a
renumbering, a new value without a slot change, migration of a slot,
replacement and retirement are all covered by the same rule. The existing
whole-table hash and set cursors already check for saved rows once per
run of visible fields or slice. They hold no slot across slices.

**Progress and cost.** The choice introduces no retry or new wait.
Each walk still consumes a group of homes and each emission consumes
one queued identity per row. Without MATCH, defer resolving each row
until emission. The body estimate uses the pinned payload times selected
rows divided by the original entry count, using a wide product. For a
score replace its binary width with the existing text buffer allowance.
An empty collection contributes zero. MATCH already reads the row and
can total the exact selected lengths. Only the reservation hint and
reply slice class use these bytes. A skewed page or NOVALUES can make
the hint inaccurate. The sink still checks every write and skips
speculative reservation when bounded.

| Machines | Pinned payload | Selected / entries | Estimated set payload |
|---|---:|---:|---:|
| M1, M2, M3, M4, M5, M6, M7, M8, M9 | 32,000 | 100 / 1,000 | 3,200 |
| All, even with no hardware data | 32,000 | 0 / 1,000 | 0 |

**Evidence.** The page model compares the pinned and selected walks
with the original direct trace for all 302,400 schedules. Forcing the
live walk across an insertion must expose an extra member. The worker
unit changes each collection after the first row is sent, counts row
resolutions with and without MATCH, and refuses compact copy credit.
It requires direct replies on refusal. Neither proof implies a rate.

### Interaction with other features

| Features | What the worker relies on | Check |
|---|---|---|
| Default and strict order, 1 and 16 databases, io_uring and epoll | The selected database supplies the object. Strict scans run directly. | scan_pages.py |
| Atomic reads, MULTI, WATCH, EXEC, scripts and functions | Resolution precedes the pin. Child operations keep the enclosing call's execution rule. No new write or watch event occurs. | scan_pages.py, v13_pause_native.cc |
| Read-local hashes and reorder | Both hash registries route HSCAN to the worker. A queued page stays with its original reply slot. | scan_pages.py, v13_pause_native.cc |
| Expiry, CLIENT PAUSE and KILL, snapshots and rewrites, eviction and memory limits | Capture the hidden rows at entry. The pins survive object withdrawal. Output still goes through the client's sink. | scan_pages.py, v13collfix_unit.cc, v13_pause_pairs.py |
| Shard and client moves, tracking and notifications | Existing long-work ownership and completion carry the command and its tracking effects. | v13_pause_pairs.py |
| TLS, zero-copy replies, ACL, blocking commands, pub/sub and all AOF sync policies | No new parse, authorization, blocking, publication, send or persistence path. Scan replies copy the fields into the Op. | Existing feature rows in the full gate |
