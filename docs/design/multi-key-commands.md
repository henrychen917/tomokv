# Routing a command that names several keys

Each key carries its position in the argument list. The server groups work
by destination and uses those positions to assemble the reply, including
repeated keys. It can reuse the routing plan if a destination lacks room.
Publishing a partial plan and then starting over could apply a change twice.
The server reserves the resources for dispatch before publishing the work.

## How much may be open

A group keeps versions. A read keeps a block for the keys and their answers
until they come back together. For example, an eight-key MGET of 256-byte
values can keep about 8 KiB open. A large population of those blocks competes
for cache even with no writers. Count both kinds of work in the same place,
on the worker that parses the command.

### Who takes room

* MSET counts keys, a script its declared keys, EXEC its queued
  commands and FLUSH one. An EXEC returns its charge while it stands
  in line at an older claim (W5 below). With atomic off, EXEC,
  scripts, multi-key pops, FLUSH and work protecting script reservations
  still need room. Other mutations keep their old ungrouped path.
* In the default engine, a parser head with read work on multiple shards
  takes one receipt for its explicit key positions, including repeats. This
  covers MGET, EXISTS, TOUCH, PFCOUNT, SINTER, SUNION, SDIFF, SINTERCARD,
  ZINTER, ZUNION, ZDIFF, ZINTERCARD, LCS and nonblocking XREAD. A SORT or
  SORT_RO that dereferences BY or GET without STORE can fan out from one
  explicit key. It counts that key. Decide before combining shards into
  worker tasks. Even when two shards have the same worker the parser builds
  the scatter block. Neither a change of workers nor atomic off changes
  this rule.
* A local reply, a read-local hit and a one-shard read need no such block
  across shards. A read-local fallback takes the ordinary scatter path.
  EXEC owns its children. A blocked request takes no read receipt while
  waiting for data. A saved cursor (SCAN), a sample (RANDOMKEY), a census
  (DBSIZE) and a walk over the database (KEYS) have no input key vector
  to charge. Whole-server mutations which are groups keep their charge.
* Strict reads use their own ordered cut slots (`kStrictSnapshotWindow`).
  The read charge is compiled out there. A cut marks the versions a reader
  can see. A receipt limits the work in flight. Each has its own lifetime.

### Proof of admission and progress

**State and steps.** Each parser owns its gross key sum, current visit, line
and clock. Only that worker changes them. Check the older prefix, own writes,
blocking state, cut availability and worker room before publishing. In
[`server.h`](../../src/core/server.h), `atomic_try_admit` charges once and
returns the key count tagged with read and timing bits. Only a group checks
the group barrier and enters the active count. An empty worker has room
even for a very wide command. Once a visit opens, its bounded suffix
shares the turn, including across a pass interruption. The visit grants
no exemption from a group barrier.

A refusal publishes no worker task. The head can join the line once.
A change of reason replaces its old count. Advancing, closing, migrating
or cancelling removes the count, even when the list node must survive
the walk. A prepared scatter abandoned for a later check gives its receipt
back before waiting. On success the receipt travels with the scatter
until retirement or joined shutdown. `atomic_retire_group` consumes either
kind. A timed abort clears the clock without sampling service time.

**Invariant.** The sum is initially zero. Each successful admission increases
it by exactly the low bits of its receipt. No failed attempt adds to it.
A prepared state has one destruction path at a time. Destruction clears its
admission flag and subtracts those bits once. Returning a read decrements
only the read count, so a barrier waiting for active groups never waits
on the window's readers. The line's two counts are the numbers of living
heads waiting as groups and reads. Every insertion, change and unlink
uses `Line::change`. A separate worker-inbox refusal reserves no window
credit. The parser never publishes part of a refused fan-out.

**Progress (W1, W4).** Take the oldest eligible head in list order. With a
barrier up, skip groups in place. A fresh read can then pass only if no
read is waiting. When the barrier ends the older groups retain their order.
A visit that gives way keeps its claim to room. No new arrival increases
the number of eligible predecessors under a stable barrier. Each visit
is finite. A completion brings this worker back. With no completion for
twice a recent round trip, the worker's own deadline lets another batch
open, including a read behind barred groups. With no timing history the
first such check succeeds. Thus each waiting head eventually gets a turn
given worker progress, finite earlier visits, memory for the line and
eventual release of other preconditions. This gives no wall-time bound
for a barrier or a connection waiting on its own earlier work.

**Wake.** A limit rise and a barrier release can occur on another worker.
After arming its park the parser publishes its bit and checks readiness
again. The publisher changes the limit or barrier before checking the bits
and ringing waiters. Those operations are sequentially consistent. Missing
both would order the recheck before the change and the check of the bits
before registration, a cycle. An earlier exchange that took the bit
already owes the wake. A worker that is awake checks again on its next
pass. The deadline tests the same eligible population as the walk.

**Checks and limits.** [The window model](../../tests/v13_window_model.cc)
runs the real header. It checks two workers against arbitrary limits and a
stuck command, then checks two reads and two groups in 907,200 orders of
arrival, close, barrier, return, raise and timeout. Removing the empty
worker rule or patience gives starvation. Removing FIFO, bypass of barred
groups, unlink accounting or read readiness gives a counterexample.
[The wake model](../../tests/v13_wakerule_model.py) reads the orders from
source and checks the registration race and its four negative controls
under C++ and x86. [Real rings](../../tests/atomwake_unit.cc) check both
publication orders. F1, F3, X0, mset_batch and window_live exercise the
parser, rollback, shutdown, loss of a client and the two barrier directions.
The models assume clock and scheduler progress and representable counters.
They do not prove the network, allocator, kernel, or a throughput bound.

### Proof that a key wait needs no polling

**State.** There are two different lists. The shard's claim index orders
units by the existing stamp (age, worker, sequence). A unit can be in
several key queues. The executor owns one retry node per fragment and
puts it on exactly one list. Fast and rotation still get polled. The
third list in [TxnRetryQueues](../../src/cmd/txn_retry_queue.h) keeps a
sublist per represented shard. Joining or leaving costs a fixed number
of worker-local links, regardless of the number of clients.

**Join.** An EXEC can stand there only after placement refused it and
pinned a live older unit. The arrival and completion waits for a blind
group also say `OlderUnit`. They have no such pin and keep their old
polls. A shard that may contain blind records keeps them too. A cancelled
or decided fragment goes through the ordinary readiness check. The pin
holds a reference across the check. The retry task owns the ROB lifetime
until completion or forwarding. Joining tries `tell_wait` immediately.
The first part to change Free to Waits tells write-back to send the
earlier replies. Other parts see Waits. A quiet wait adds no looks or
elapsed passes to `usual_wait_`. Only an actual attempt can train it.

**Key release.** Consider one worker. A refused unit registers on every
claimed key before it parks. It needs just one pin, on the first older
conflict it finds. A writer appending in order can use the live tail.
Otherwise it can use a previous waiter, a head or an older holder. A
pin never grants permission to execute. Every attempt checks the full
claim set again. A younger placer that may need wounding prevents caching
a pin. Compatible readers may share claims.

Induct on the number of earlier units on the pinned key. With no earlier
waiter, removal of the holder exposes this head. With earlier waiters,
placing one removes it from the waiting prefix and promotes the next
head. Its finish promotes again, including when the new head was pinned
to the new holder. Cancelling an unplaced unit also finishes its claims,
even if another lookup already unlinked its dead position. A dead head
is skipped. Thus a waiter behind it inherits the same argument with a
shorter prefix. If the head is pinned elsewhere, apply the argument
there. Each such dependency is on a strictly earlier stamp. A group
head runs in the existing deferred group queue. Its placement and the
release of its anchor use the same head promotion, even for a script or
pop without an EXEC callback. An exact release also checks the whole
shard head. A whole-shard release restores the affected shard to polling.

**Other events.** A wound, a blind restart (including help between the
phase and epoch stores), a failed WATCH or an allocation failure while
placing claims or reserving a clean WATCH can end the wait on a different
worker. The reservation failure bypasses the dirty WATCH check. Each publishes the
decision and increments the cancellation count once per affected worker
before raising its worker door, including locally. An acquire of a changed
count checks that worker's lines once. Multiple increments coalesce.
Before a join, the join check sees a cancellation already consumed by
that worker. After the last check, the door either prevents sleep or
wakes the worker. A phase change alone never authorizes execution.
A successful placement barrier, execution errors, strict read validation
and normal decisions come after every fragment left placement. The last
placer helping a wound also acquired every arrival. Unpublished setup has no
parked task. Closing a published connection leaves the task with its
worker. Stopped-worker cleanup finishes the claims directly.

Each pass tests the current route and the store's conservative blind
predicate once per represented shard. A change restores just that sublist
to its old poll priorities, allowing forwarding or the blind scan that
breaks a dependency through a unit placed elsewhere. The handoff residue
test includes these lists. No old worker reads a moved store. The last
idle sweep checks again after deferred work, and closes decided group
anchors even when routine cleanup ran out of budget. The sleeper publishes
its step bit and fences before checking. The deciding group fences before
testing the bits, so a decision missed by this look must ring. A timer
audit independently tests every hidden task. No progress argument needs
a timer.

**Limits and checks.** Assume finite older work, fair worker scheduling,
eventual decisions or cancellation, the existing wound and blind rules,
and fewer than a full counter wrap between checks. The claim argument
bounds precedence by older stamps, with no bound on seconds or on the
rate of a competing plain writer. [The line model](../../tests/v13_exec_line_model.py)
checks the source branches, all interleavings at the sleep boundary and
three units on two keys, including a group. Each missing event has a
stranded witness. [The chain unit](../../tests/txnorder_chain.cc) drives
the worker code. The wake model checks memory orders. These checks do
not prove the scheduler, kernel delivery or throughput.

### Proof that the window counts running work (W5)

**State and steps.** An EXEC reaches the parser with its commands already
queued. A connection can have only one such EXEC. Holding it at the
window would retain the same queue it needs at the key. By contrast, an
unadmitted MSET, script or pop leaves a frame in the input buffer. Those
commands keep their receipt throughout. An EXEC enters by W1 as before.
The first refusal with a live older pin returns its charge, even when
blind records require continued polling. A blind refusal alone returns
nothing. The last placer reclaims the charge on entering Executing. It
never asks for permission, even above the limit.

Let G be the parser's gross sum of receipts and S its separate atomic
sum of charges returned by EXECs. The parser alone changes G. Workers
change S on a separate cache line. The usable charge is G − S. If G
is already below the limit, the parser need never read S. Patience uses
the running charge both when granting extra room and when retiring a
receipt. Group activity, apply pins, timed receipts and barriers keep
their original lifetimes.

**Invariant.** Initially G and S are zero. Admission increases only G.
One atomic exchange wins among refusals of a given parent and adds the
low bits of its receipt once to S. Each such addition precedes that
fragment's arrival at the placement barrier. Its last participant
acquires the earlier arrivals and alone can win the phase transition.
It subtracts once and clears the mark. On a wound, all tasks instead
join before the parser may transfer the receipt. The mark follows the
receipt to the next attempt, like `TxnRefusal`, and follows it back if
posting fails. A terminal failure, close or shutdown that still owns
the mark removes it before deducting the receipt from G. Thus every
contribution to S has exactly one outstanding receipt, including during
a restart. In particular 0 ≤ S ≤ G. Concurrent admissions may observe a
temporary surplus of room. As for a parse batch already open, this
affects the search and cannot authorize a write or drop a barrier.

**Progress.** A return can free a waiting frame. The worker adds to S
before testing the parser's waiter bit. The parser arms that bit before
its last charge check. Both pairs use sequentially consistent operations.
The cycle excluded in the admission proof applies again. An intervening
exchange that clears the bit owes the wake. A return leaves a shared bit
in place because another worker can use the same bit. It rings just the
admitter. A local return precedes that worker's own park check. Reclaim
can only reduce room. Since a head that has all claims never waits at the
window again, the window adds no edge to the dependency chain above.
W1 and W4 continue to apply to eligible frames.

**Checks and limits.** The window model runs the header for two receipts
of different widths in 7,000 orders with restart, failed post, close,
OOM and shutdown. Six omissions break the sum. The chain unit checks a
real full window, reuse of room, placement above the limit, wound, restart,
failed rebuild, close and shutdown. The wake model
checks the single-worker wake. The argument assumes the existing one-EXEC
connection barrier, finite receipts and release of earlier preconditions.
It proves neither the best limit nor equality of client rates.

For M1 through M9 the only new input is the live set of receipts.
With N two-command EXECs, one running and the rest behind it, the values
below are keys. With an empty set both sums are zero. A workload of
uncontended reads, scripts or large scatters has S = 0 and exactly the
prior charge. Neither topology nor missing timing samples enter W5.
The wider sums accommodate the existing bounded receipt size for every
connection. The alignment follows the worker cache-line layout.

| N | M1 | M2 | M3 | M4 | M5 | M6 | M7 | M8 | M9 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| 1,000 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |
| 10,000 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 | 2 |

### Search (W2, W3)

The workers publish totals. One worker ends each due turn, using the
shortest nonzero measured service time and the changes in the totals.
Seed a cold probe from keys per visit already observed. For a target of
`n` batches, allow a visit while open keys are below
`1 + (n - 1) × mean keys per visit`. The final batch can cross the limit.
Compare high, low, low, high to expose each side to the same drift.

1. A high probe that refused nobody still gets compared. If even low
   lets everyone through, sleep. No samples also ends a search.
2. When both constrain demand, require a 1% gain per doubling to pay for
   memory. When high is free, remove that discount and clear evidence
   collected under the other rule. Low must win on measured work.
3. When a free high wins, leave the actual high limit in place and sleep.
   A nonnegative balance after the two comparison orders suffices then.
   A single later refusal is dated. Another join within a measured round
   trip wakes the search. Retries of the same head supply no new evidence.
   Cold starts and missing timings need no second refusal. Strict keeps
   its group-only search and its stop at the first free limit.
4. The two limits can lie on a stretch where nothing changes, with better
   ones behind it. What returns after a pass in any case is answered as
   fast with one batch open as with two. So the search looks ahead when it
   begins. It compares its place with one where four times as much is open
   and moves there as often as that answers clearly more, within four
   comparisons. Then the ordinary steps go on. Further looks follow after
   pauses that grow from one to a hundred times the length of a look, so
   they take a hundredth of the time. Only clear evidence counts here. A
   look cannot jump over a peak to a free limit that is merely as good.
   Behind a high limit that lets everybody through there is nothing to see.
   A free limit that was reached with a wide step is first compared with
   the middle of that step.

**Inputs across machines.** No CPU, cache or RAM query enters the new
rule. The following are fixtures, not machine measurements. Give each
worker 64 keys per visit and a 100 µs last round trip. The first high
target is four batches, for the look ahead. Change to one eight-key command
per visit and the same computation gives 25 keys on any machine.

| Machine | First high, keys | Refusals close enough to restart | Patience |
|---|---:|---:|---:|
| M1 EPYC | 193 | ≤100 µs | 200 µs |
| M2 desktop | 193 | ≤100 µs | 200 µs |
| M3 mixed cores | 193 | ≤100 µs | 200 µs |
| M4 two sockets | 193 | ≤100 µs | 200 µs |
| M5 ARM | 193 | ≤100 µs | 200 µs |
| M6 VM, caches unknown | 193 | ≤100 µs | 200 µs |
| M7 quota | 193 | ≤100 µs | 200 µs |
| M8 board, no L3 | 193 | ≤100 µs | 200 µs |
| M9 128 workers | 193 | ≤100 µs | 200 µs |

One round trip is the interval in which a completion could remove a
transient backlog. A second join distinguishes recurring pressure from a
single event. No clock sample postpones a turn until a receipt is timed.
A missing batch size starts at one key. A backward clock sample has a
one-nanosecond floor, doubling and deadlines saturate, and a late sampling
pass restarts the comparison. The key charge and probe cap at a quarter
and half of the 32-bit range respectively to leave arithmetic headroom.

The existing search uses dimensionless policy choices. A 3:1 moving mean
damps visit-size noise. Two round trips settle a change, four measure
it (32 initially without a rate), targeting 256 visits for less than 1%
single-visit error and capping that estimate at 10 s. Doubling restarts
the bracket. The high/low ratio ranges from 1.2 to 4, split geometrically
about the current position, bounded to 1 through a billion batches.
Other work gets at most half the weight. A tenth of idle share favours
room. The log evidence threshold is 0.2 with each rate contribution
clipped to half that, so a single rate outlier cannot decide. These are
inherited statistical choices. The new stop rule uses the sign of the
existing score and one complete comparison, with no new time, size or
rate threshold. A changing workload can move the optimum indefinitely.

### Checks on the search

The 32-worker, eight-key sweeps in the model give rates in thousands
of commands per second. The unlimited endpoint is placed at 40 clients
per worker × depth 8 × eight keys. Intermediate rates use log interpolation.

| MGET to MSET | 32 | 64 | 128 | 256 | 512 | 1024 | Unlimited | Mean after settling / best | Worst run / best |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 9 to 1 | 1304 | 1568 | 1645 | 1650 | 1632 | 1594 | 1544 | 99.7% | 99.6% |
| 1 to 1 | 1154 | 1394 | 1485 | 1408 | 1289 | 1255 | 1265 | 98.8% | 98.8% |

The depth-one curve is synthetic. Demand stops at 320 keys and small
limits cost up to 20%. Over the same 20 seeds with 3% noise and 5% drift,
the prototype took 123.2 calls to the controller and 129.82 ms on average
(193.54 ms maximum). The new search took 114.5 calls and 92.23 ms
(142.95 ms maximum), and with the look ahead 135.5 calls and 178.5 ms
(242.8 ms maximum). All runs slept through ten isolated refusals and
woke on recurring pressure. Separate curves make a free high probe lose
on rate and win a tie. These are model times.

The flat stretch was found in the server. With eight workers, MGET of eight
keys and depth 8, a limit of 1 to 41 keys answers 546,000 commands/s, 65
keys 695,000 and 513 keys or more 819,000 to 862,000. A server that had
come down to one batch while the window made no difference could not see
the rise: 9 of 24 starts stayed below 700,000 for good. With the look ahead
none of 24 did. The model has the same curve, with the rise as far away as
a look can see. There 40 of 40 runs get up, after 0.8 s on average and
4.1 s at most. Without the look 34 do within 10 s.

The local check used eight workers on loopback and 1,024 connections of 16
memtier threads, with MGET and MSET of eight keys, in PRE, POST, POST, PRE
order. PRE is the supplied prototype image with its switches unset. POST is
the release candidate.
The table gives all five-second samples in thousands of commands/s.

| Mix | Depth | PRE samples | POST samples | PRE mean | POST mean |
|---|---:|---|---|---:|---:|
| 9 to 1 | 8 | 561, 599, 585, 597 | 579, 577, 577, 592 | 585.5 | 581.25 |
| 9 to 1 | 1 | 451, 443, 445, 442 | 444, 446, 436, 446 | 445.25 | 443 |
| Reads | 8 | 689, 616, 546, 592 | 655, 633, 470, 520 | 610.75 | 569.5 |
| 1 to 1 | 8 | 490, 453, 362, 495 | 470, 471, 492, 363 | 450 | 449 |
| Writes | 8 | 435, 469, 465, 471 | 437, 427, 458, 402 | 460 | 431 |
| Small reads | 1 | 213, 207 | 215, 214 | 210 | 214.5 |

With 9 to 1 at depth one, INFO showed 42.5, 32.9, 54.5 and 51.1 ms of
completed searches at the sample. Mean per-run p99.9 fell from 21.09 to
9.92 ms. At depth eight the read-only and write-only means fell by 6.8%
and 6.3% respectively. The 470k read run was still searching at the INFO
sample. Even successive identical PRE arms varied from 362 to 495k at
1 to 1. These losses need a quiet repeat before attributing them to a
particular change.

For small reads use the first order only, `KEYS=128 DATA=16`, four
load threads with two clients each. No search started. The prototype
with reads enabled and fixed limits of 32 and 256 gave 211 and 202
respectively in single runs. None of these cells measures a 64-worker
network send path.

### Interaction with the three loops

The receive loop knows the routes, batch boundary and refusal reason.
A single-key local command does no window work. The execute loop still
gets one gather per destination where grouping applies. It knows which
claim refused placement and which fragment placed last. A return changes
only the admitting worker's separate total. With no key waits the worker
skips the line checks. The reply loop visits the scatter to free its block,
returns the charge there and keeps the same send boundary. One receipt
per worker at a time measures elapsed service. Other receipts carry
their size and kind without a clock read. A due search samples totals
on one worker. A worker that loses the turn continues its pass. Long
commands still yield under the existing service budgets.

| Feature | Interaction and check |
|---|---|
| Default and strict order | Both engines use the same claim waits and W5. Only default scatter reads need a window receipt. claims_order and stallfix check both paths. |
| Atomic 0 and 1 | EXEC always needs a receipt. txnorder and txnorder_fifo_live cover both. |
| One and sixteen databases | Same worker events. txnorder_chain and txnorder_fifo_live cover both. |
| Read-local | A hit bypasses scatter. window_live uses EXISTS with the lane armed. |
| Reorder | Both parsers retain the same head. rlorder checks both with read-local. |
| io_uring and epoll | Same registration edge. atomwake exercises both rings. |
| TLS | Framing precedes admission. tls_close_reset covers close. |
| AOF always, everysec, no | Existing log barriers gate groups only. v13_storageio checks the log barrier. units_live checks a logged workload and restart. |
| Snapshots and rewrites | No new group activity. window_live holds SAVE and FLUSH beside a refused group. |
| MULTI, WATCH, EXEC | Parent pays once. txnorder_chain checks W5 and atomfix5_watch checks aborts. |
| Scripts and functions | Group anchors promote EXEC heads. claims_order mixes scripts and EXEC. |
| Blocking | A multi-key pop keeps its group charge. txnorder_chain checks a release without a callback. |
| Pub/sub | No key scatter receipt. same_pubsub_multi covers EXEC. |
| Client tracking | No extra publication. srvfix-tracking-exec checks the parent. |
| Keyspace notifications | Existing worker publication. rootcore-notify checks events. |
| ACL | Authorization precedes the scatter. acl_subcommands checks rejection. |
| Zero-copy | Loans and receipts are separate. F3 checks shutdown before and after assembly. |
| Shard and client moves | Charge stays at the admitting worker. Handoff checks standing tasks. units_live moves shards and F3 transfers a client. |
| Memory limit and eviction | Abandoning a prepared block returns room. F3 checks rollback, same_exec_oom checks EXEC. |
| CLIENT PAUSE and KILL | A paused frame takes no new receipt. srvfix-pause-fence checks the fence and window_live kills a refused read. |

## One task per worker

Batching by worker saves a trip for each additional shard on that worker.
For DEL, UNLINK and MSETNX the first visit can also prepare the edit.
All destinations must agree before any result becomes visible.

An atomic post first records the routes and counts the distinct workers.
If the two counts agree, every worker occurs once. Each bundle therefore
has one member and the order of first occurrence is the route order.
The IO worker can post directly from those routes. It checks all the
same capacities, clears the same scratch, publishes the command before
any post and samples age once per task. Each queue gets the same release
of its tail and the same notification at the end of the pass. A repeated
worker still gets its entire bundle in one release.

The worker opens its task into parts, one for each shard, and each part
waits by itself if it has to. Later commands of the same connection ask
for the parts of this one that wait. During a save a part can also be
refused, because the save has no room for the old value that it needs first.
Then everything behind that part waits in one queue. The remaining parts take
the place of their task in this queue, ahead of all that came later. At its
end they would let a GET behind an MSET find the old value.
[`units_live.py`](../../tests/units_live.py) sends such pairs while one save
follows the other.

For a first EXEC attempt the server can sometimes skip a separate arrival
round. Earlier slots must already be finished, including those that only
await the log. This shortcut cannot certify a conflicting unfinished command.
Strict execution has its own checks. See [session reads](session-reads.md).

### Proof of reusing one inbox check

The connection thread sometimes checks for one slot per destination
before building a scatter. It still does that in the order of the
first occurrences. A bit identifies a physical worker in this attempt
only. Even after a shortage the census finishes, so the same holders
are named for the same wait. A failed attempt does not post, and a new
attempt starts with no bits. A parked head retains no room information.

An inbox lane has one producer. Its usable room is physical capacity
less outstanding posts, reservations and older demand, clipped at zero
(`producer_free_slots`, `TaskInbox::floor`, `fresh_task_slots`). Other
producers have separate lanes. Only the consumer can act on this lane
between preflight and dispatch, and it can only free slots. This
includes the self lane. In that interval the parser builds the arena,
registers any cut or group and checks the configuration and barrier.
It never yields, posts, reserves a slot or changes that producer's
demand. A transaction's group preparation and AOF preparation build
metadata. Neither dispatches. A future call that could do any of these
producer operations would have to discard the bits first.

Thus one successful check remains sufficient for one post on that
physical lane. A repeat of that worker in the initial census needs no
new check. Both dispatch arms still enumerate the actual destinations
before publishing. A new destination or a demand above one is checked
in full. No assumption about a stable shard map or a particular number
of workers is required for this reuse. Every refusal, retry, reservation,
release, post, notification and reply stays in its old place. Progress
therefore follows from the original room and wake rules.

The `preflight` case in [the unit test](../../tests/v13_units_unit.cc)
uses the production mask for two lanes in different words. It enumerates
all initial and final assignments of two shards, all free counts through
two, and a pop on each lane in every interval of the census and dispatch.
Removing the lane test or the demand test can accept a full lane.
Missing a worker on refusal loses a wake. The test checks both, and
requires reuse where it is safe. It models available slots, not the
kernel or the memory ordering of the queue itself.

## Checks and costs

[`v13_multikey_model.py`](../../tests/v13_multikey_model.py) checks dispatch and [`v13_exec_window_model.py`](../../tests/v13_exec_window_model.py) checks
the window. [`execonewave_unit.cc`](../../tests/execonewave_unit.cc) checks when the extra round may be omitted.

On loopback with eight workers, eight-key MSET, Zipf exponents 0.99 to 1.2
and 16 commands in flight, 1.2.1 delivered 9–16 thousand commands/s and 1.3
delivered 314–395 thousand. EXEC on hot keys at exponents 0.99 and 1.2 with
16 or 32 in flight was 7–12% slower. The earlier version admitted results
that fit no serial order. For uniform keys the EXEC change was −8% to +6%.

## Proof of a first worker visit and a counted miss

**State and steps.** Receive routes and deduplicates the physical names.
The attempt owns the per-shard claims, its age, the placement counter,
phase and decision. Each worker alone maintains its key queues, physical
table and retained versions. A first visit can place a fixed read or
write set, including COPY, RENAME, RENAMENX and STORE sources. A source
can gather its image immediately. Direct RENAME still publishes its image
before destination use. Gathered results still join before apply. FLUSH,
dynamic SORT, pop, script and EXEC retain their existing protocols.
Ordinary EXISTS has no write to order and continues to use a read cut.

A counted deletion needs protection even for a miss. For example, a
concurrent MSET can fill the first missing key and change the second key
before its worker visits. Counting the new second key alone can then be
impossible in any serial order. Keep a queue position even for a miss.
At first placement only, the worker checks **every** local name. Any
resident (including expired), version, whole-shard line, attached waiter,
writer mark, waiting party or holder other than a unit read disqualifies
the shortcut. Otherwise the worker takes shared read claims and leaves
the result slots at zero. It performs enabled miss lookups and installs
no tombstone. All other parts keep their original write modes, visibility
checks, lapsed-key handling and displaced records. Allocation failure
still aborts the group. A new holder or waiter is inserted at the position
already found. A queue with neither a waiter nor a promotable writer has
nobody to wake.

**Safety.** No other worker can mutate this shard between inspection,
placement and publication of the started bit. A compatible holder's
remote decision can only release a restriction. The eligibility checks
exclude every local reason for parking this read. A failed placement
ends the attempt or leaves its original write mode. A shared absence
therefore lasts until decision. Other reads can overlap, writers must
honor the same started bit as for a STORE source. For writes, placement
already inspected both the whole-shard and specific queues for all
blocking holders. A later writer cannot appear during that turn. A
resumed task still holds those claims and rechecks predecessor tickets.
The last placement must win the phase CAS before commit. An earlier
wound cancels the epoch and discards every private result. At successful
decision all the observed inputs hold together. Only actual changes
dirty WATCH or emit delete events. The group log still covers its
original routed names. The strict retire path still orders each read
until its ticket is visible, even when this shard has no record.

**Progress.** A claim wait uses the same age and wound order as other
groups. A completing blind predecessor has no remaining installation to
request. A crossing one cancels placement and lists the keys against
new blind arrivals. A retry keeps its age and waits for arrivals before
placement. Only the finite set already admitted can cross again.
Every successful part reduces the remaining work by one. This assumes
worker and decision progress and enough memory, as in the claims model.
No loop spins or adds a timer. The reply loop consumes the same statuses
after the same join. There is no new per-pass work, threshold or counter.
The predicate uses local state only on M1 through M9. At any depth a hot
missing name can share a line, while a single live version suffices to
require resolution. A burst of very long commands still uses the
existing cap and indexed builder.

**Checks and limits.** [The absence model](../../tests/v13_absent_model.py)
checks the source guards and explores two deletes, two workers, a SET,
abort, withdrawal and pin release. Removing guards admits a wrong count,
parking after observation, or unprotected storage. Removing sharing loses
the simultaneous misses. The [refusal model](../../tests/v13_refusal_model.py)
and claim schedules cover arrival, cancellation and retry. The actual
worker fixture tests both an empty and a still-undecided physical slot.
The models abstract away the scheduler, allocator, network and elapsed
time. They prove no latency bound.

### Interaction checks

The receive loop builds one compact backing store from the routed names
for an ordinary attempt. Indexed or dynamic lists keep their worker builder.
The execute loop owns all queue edits and arbitration. The existing task
and decision paths carry the answers and wake parked work. Writeback
needs no new state. These are the relevant boundaries and witnesses.

| Feature | Boundary | Witness |
|---|---|---|
| Default and strict order | Same placement, strict retirement still guards reads | D8 and group-log units |
| Atomic 0 and 1 | Only a prepared attempt can take the shortcut | txnorder and onewave11 |
| One and 16 databases | Namespace belongs to the physical identity | table collisions and wound units |
| Read-local | Existing immutable store and reader lifetime | claims_order with rl |
| Reorder | Retry carries the same age and command | claims_order with rl |
| io_uring and epoll | No transport or poll changes | txnorder_fifo |
| TLS | No framing or encryption changes | tls_close_reset |
| AOF with no, everysec or always sync | Same postimages and commit before the sync policy | group-log refusal units, txngroup AOF |
| Saves and rewrites | Intent and decision spans still bound the cut | history saves, flush-rewrite in claims_order |
| MULTI, WATCH and EXEC | Holder promotion keeps dirty bits and the finalizer | txnorder2 and atomfix5_watch |
| Scripts and functions | Script pins still precede unit anchors | exec_script_order and claims_order |
| Blocking commands | Real writes still owe blocked clients, release still wakes | blocking claim checks and worker schedules |
| Pub/sub | Same frame and delivery path | same_pubsub_multi |
| Client tracking | No change to route or invalidation dispatch | srvfix-tracking-exec |
| Notifications | Notify-enabled lookup on misses, actual change bits for deletes | notify_order and notify_aof |
| ACL | Same validation before routing | acl_subcommands |
| Zero-copy replies | No reply points at the packed names or HLL scratch | zc_boot |
| Key and client moves | The shard retains the table and linked intents, the command retains the attempt | handoff histories and lbplanner_units |
| Memory and eviction | Live or elapsed residents keep the full path, no admission for an absent delete | table OOM, evictcap and version_room |
| CLIENT PAUSE and KILL | Outstanding task and pin lifetime crosses disconnect as before | srvfix-pause-fence, cancel and abort fixtures |

The table names checks of the named boundaries. A transport boot check
alone does not exercise all combinations. In particular an AOF refusal
test exercises the shared producer, not disk failure for every sync mode.

## Measurements on 28 December 2026

The release sweep used four server CPUs and 128 connections at depth one.
The two images ran successively on the same CPUs. The table pairs the
supplied v1.3 image `85e6992893` with the build from `efcc76a1b7`.
The source tree started at `365e3415e0`. Subsequent commits change tests
and notes only. The names were drawn from 1,000 and from a
million. DEL and MSET name four keys each, PFMERGE one destination and two
sources. The alternating cell sends MSET and DEL by turns and counts
individual commands.

Each entry gives PRE → POST. Instructions and cycles count user space.

| Names | Command | kcmd/s | p99 ms | k instructions/cmd | k cycles/cmd |
|---:|---|---:|---:|---:|---:|
| 1,000 | DEL | 215.0 → 359.7 | 1.78 → 0.70 | 65.3 → 31.2 | 42.4 → 19.2 |
| 1,000 | MSET | 370.1 → 376.5 | 0.51 → 0.50 | 27.5 → 27.5 | 16.9 → 16.6 |
| 1,000 | alternating | 230.4 → 252.4 | 1.84 → 1.49 | 55.3 → 42.8 | 38.1 → 32.6 |
| 1,000 | PFMERGE | 142.1 → 285.7 | 2.11 → 1.12 | 189.7 → 42.6 | 72.7 → 26.8 |
| 1,000,000 | DEL | 270.8 → 364.5 | 1.34 → 0.70 | 49.6 → 30.7 | 29.2 → 18.8 |
| 1,000,000 | MSET | 379.6 → 375.9 | 0.49 → 0.49 | 27.0 → 27.3 | 16.6 → 16.6 |
| 1,000,000 | alternating | 303.8 → 333.6 | 0.81 → 0.67 | 38.6 → 31.8 | 24.4 → 21.0 |
| 1,000,000 | PFMERGE | 160.4 → 317.2 | 1.75 → 1.03 | 169.9 → 39.0 | 64.1 → 23.8 |

The fill leaves the DEL names empty. The alternating cell exercises
real removals. The similar p99 of both DEL cells still exceeds MSET by
0.20–0.21 ms. The command sweep is a short closed-loop measurement.
Repeating it with the public v1.2.1 image `1837592e` gave the following
rates in thousands of commands/s (v1.2.1 → POST).
POST alone varies by up to 8% across the two sweeps, so small
changes need a quiet paired run before drawing conclusions.

| Names | DEL | MSET | alternating | PFMERGE |
|---:|---:|---:|---:|---:|
| 1,000 | 111.2 → 372.4 | 196.5 → 382.1 | 132.3 → 252.4 | 101.6 → 299.9 |
| 1,000,000 | 96.3 → 373.8 | 162.5 → 384.5 | 124.0 → 359.7 | 78.4 → 303.4 |

See [the HLL profile](tables-and-collections.md#merging-hyperloglogs)
for the actual sketch lengths and a separate dense measurement.
