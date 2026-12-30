# How a worker shares a pass

One worker reads requests, executes commands for its shards and writes
replies. A client with a full pipeline could monopolize all three stages.
Scanning every connection on each pass also charged a busy connection for
thousands of idle ones.

A gather has room for 32 operations. It starts with whatever is ready.
The worker snapshots the producer queues before a sweep. An arrival during
the sweep belongs to the next one. A cut preserves both the cursor and
the notification for unconsumed work. Otherwise continuous arrivals could
extend a sweep forever, or a cut could strand its last item.

The acquire at capture covers each slot through its pop. Only this
consumer can advance the head. The dependency check can use the captured
front, and the three prefetch stages can share a list of slot addresses.
That list ends before the first pop. After a forced predecessor, even
one that ran a nested pass, the worker asks for the current front again.
No arrival can change a captured slot before the consumer releases it.
When all contributing lanes give one task, the same integer quotient
applies to every lane except the last, which keeps the rounding residue.
For unequal counts the worker can use a 32-bit product if the elapsed
time times the gather width fits in that word. Each positive count is at
most the total, bounded by the width. Division therefore gives the same
integer as the wide product, and subtracting from the 64-bit remainder
leaves the same charge for the final lane. Longer intervals keep the wide
product. The limit comes from integer range alone.

The executor takes the wall clock for a batch after gathering its last
task. Maintenance uses the latest batch time. In an empty pass the first
consumer, usually maintenance, reads the clock. Work before the gather
can need a time of its own, for example to count blocked clients whose
timeouts have elapsed. That reading never supplies the next batch.

The active list records connections with work. A connection leaves it when
only an event lets it go on, and that event brings it back: input, the end
of a command, the end of a send. Serving finished replies is no such event.
So a connection stays while replies are to be served and more input waits
behind them, in its buffer or still in the socket.

A separate FIFO gives the next turn to connections refused admission. The
worker counts dispatched work still awaiting answers, including keys and
values. The allowance is a gather per destination worker, with room for at
least one connection window. When replies stop returning, a bounded extra
turn can break a wait on another client. It uses the duration of recent passes. Time and
space for this escape are separate from the ordinary allowance.

With few workers a gather per worker is little. While a worker works on one, the next should wait there, or it
runs dry. So two for each worker may be under way, as long as the core's own cache holds them. A key needs about
4 KB of it on its way, with its command, its reply and what the kernel keeps for both. With 1 MB that is room for
256 keys: 128 are under way with two workers, 192 with three and 256 with four to eight. From there on a gather
for each worker is more. One worker keeps to the window of one connection, 64. With twice as many its clients got
their batches back in pieces, and SET at depth 32 lost a third.

| Keys under way against a gather per worker, 256 bytes | 2 workers, 128 | 256 | 512 | 4 workers, 256 | 512 | 1,024 |
|---|---:|---:|---:|---:|---:|---:|
| GET, depth 32 | +2.8% | -6.5% | -6.5% | +6.0% | -0.8% | -19.4% |
| SET, depth 32 | +6.0% | +10.7% | -1.2% | +4.6% | +6.8% | +3.6% |
| GET and SET 1:1, depth 16 | +4.2% | -4.2% | -5.6% | +4.1% | +5.8% | -14.2% |
| MGET and MSET of 8 keys 1:1, depth 1 | +1.1% | +8.3% | +13.2% | +4.3% | +8.4% | +10.2% |
| the same, depth 8 | +7.2% | +12.6% | +15.1% | +5.1% | +9.6% | +12.2% |

Where the workers use several L3 slices or sockets, commands with one key get more room. A cache line from
another slice takes about four times as long as one from the same slice: 202 to 219 ns against 55 on the test
machine. So the fixed price of a gather for a worker over there is four times as high, and it takes four times
as many commands to spread it as far. `handover_price` is the average over all workers, rounded: 1 on a single slice,
3 for 16 workers on two slices of eight, 4 for 128. That many times as much may be under way. A command over
several workers is different. It keeps its state until the last of them has answered, and what bounds such
commands is the cache of the worker, wherever the workers are. Everything that they name counts `price` times,
so for them the bound stays where it was.

| Four times the room against the plain allowance, 1,024 connections, 256 bytes | 8 workers on one slice | on two | on eight | 16 workers on two | on eight |
|---|---:|---:|---:|---:|---:|
| GET, depth 32 | -1.9% | +2.1% | +3.3% | +3.4% | +4.0% |
| GET and SET 1:1, depth 8 (16 workers: 16) | +2.8% | +5.2% | +5.8% | +3.5% | +6.4% |
| the same with Zipf 1.2, depth 16 | +3.6% | +11.2% | +19.8% | +18.1% | +20.7% |
| GET with Zipf 1.2, depth 32 | -3.2% | +4.0% | +15.8% | +18.7% | +18.1% |

With 32 workers the same room made MSET of 32 keys 8% slower and MGET and MSET of eight keys at depth 8 6%
slower. That is why commands over several workers do not get it.

A gate can stop a connection in its turn: CLIENT PAUSE, a full queue of keyspace events, a monitor whose worker has no
room. That does not use the turn up. The connection waits beside the FIFO, and when the gate opens, the next round begins
with all that were held, in the order of their turns. Opening a gate costs work for these only, however many connections
there are. A gate that was shut stays so until this moment, so nobody who comes later goes past those that wait. A
connection with too many events of its own under way takes no place, for the end of these brings it back.

One EXEC can keep two counts high while it stands at a key. The
[multi-key window](multi-key-commands.md#proof-that-the-window-counts-running-work-w5)
counts its queued commands. The parser's allowance also counts the
dispatched request until its reply goes out. The worker tells write-back
when it waits. If that EXEC barrier is the last slot and the whole
prefix is ready, the IO drops the connection's share of the allowance,
as it does for a blocked connection. It can see this either with the
ready prefix or after it has sent that prefix. An earlier hole keeps
the share. This parser rule follows the barrier and the worker's Waits
notice, so it also covers a WATCH operation or a strict read that uses
the same full connection barrier. These operations have no EXEC charge
to return under W5. The barrier stays in place and the reply ring keeps
all its slots until the ordinary send path takes them.

## Proof and checks

The captured prefix is finite. Every visit either consumes an item or
records where to continue. A new arrival cannot pass an earlier refusal
on the FIFO. A completion releases room exactly once. Allowing new work
to refill the prefix or omitting the continuation breaks this argument.
While a connection that could go on waits for its turn, each other one gets one turn at most, also
when a queue is full after every single command.

Only the IO writes the connection's share. On a wait it subtracts that
share and sets it to zero in the same turn. A second notice, an intervening
standstill, close, movement or the eventual answer finds zero to subtract.
If completion wins the race, ordinary retirement clears the share instead.
The next dispatch starts a new share. Another connection therefore cannot
lose its turn because these waits alone filled the allowance. The parser
still checks its FIFO, the per-pass post limit, barriers and W5.
[`v13_b3_unit.cc`](../../tests/v13_b3_unit.cc) checks both send boundaries,
repeated notices and an unaffected peer.

[`v13_walk_model.py`](../../tests/v13_walk_model.py) and [`v13_underway_model.py`](../../tests/v13_underway_model.py) exercise these steps and
remove individual safeguards. The first also shows that whoever can go on is
in the list. [`v13_bwidth_model.py`](../../tests/v13_bwidth_model.py) varies the gather width.
With 256 connections on eight cores, measured demand for useful work per
gather ranged from 6 to 30. Capacity beyond 32 gave no consistent gain.
A gather is a ceiling, so a single ready command pays no batching delay.

### Command time

Each pass or idle sweep starts with its executor's clock unset. Only the
executor writes it. A local read, retry or maintenance step fills it if
necessary. Every new batch replaces it unconditionally in `exec_batch_body`,
including reordered batches. Snapshot intake does so per task. Thus for
each task the producer published it before the executor took it, and the
executor took it before sampling the clock. An interrupted gather, an
earlier timeout check or a nested pass cannot lend a reading to later
arrivals. A transaction or scatter that already chose its operation-wide
time keeps that time across its fragments.

No worker waits for a clock publication. A late arrival retains the same
queue position and wake as before. With no earlier consumer the first
batch and the maintenance turn together need one wall reading. This is
an order of events, even if the system wall clock itself jumps backwards.
The monotonic service measurements and the IO pause timer are independent.

[`clock_order`](../../tests/fused_drain_budget_unit.cc) tries every placement
of two posts before, inside and after the wall read of both kinds of pass
using the real inbox. Sampling at entry lets a post during the read run
with the earlier time.
[`ntnew4_clock.py`](../../tests/ntnew4_clock.py) checks the resulting replies
with separate producer and executor threads.
