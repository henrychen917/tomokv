# Numeric inventory for TomoKV 1.3

See [Choosing limits](design/constants.md) for an overview and [Portability](PORTABILITY.md) for deployment advice. This page is the complete list behind it: thresholds, budgets, caps, periods, ratios, smoothing, table sizes that are a
policy. Paths are relative to `src/`. `tests/const_table.py` checks scalar constexpr and inline const names with arithmetic or literal numbers.
It reports a missing name and a documented k-name absent from the source. Its `--list` shows each location and initializer.
Changes to existing values and unnamed numbers in function bodies need review as well.

Four classes: **(a)** read from the machine, **(b)** measured while it runs, or live demand, **(c)** a setting, **(d)** fixed. A fixed number needs a reason that holds on every
machine and for every load. The last table identifies unresolved crossovers and limits.

*The machines.* M1 EPYC 9754, 128 cores, 1 MB own cache, 16 MB per 8 cores, 125 GB. M2 desktop, 8 cores with 16 threads, 32 MB for all, 32 GB. M3 laptop, 6 fast cores with 12
threads and 8 slow ones, 24 MB, 16 GB. M4 old server, 2 x 14 cores, 256 KB, 35 MB per socket, 128 GB. M5 64 cores without second threads, 32 MB for all, 128 GB. M6 virtual machine, 4 CPUs,
caches not named, 8 GB. M7 container on M1, 1.5 CPUs, 512 MB. M8 board, 4 cores, 512 KB for all, no third level, 4 GB. M9 192 cores, 2 MB, 32 MB per 8, 768 GB. The values are
those of the running release image under `tests/machines.py`.

## (a) Read from the machine

| Number | Rule | M1 | M2 | M3 | M4 | M5 | M6 | M7 | M8 | M9 | Not known |
|---|---|---|---|---|---|---|---|---|---|---|---|
| workers (`core/placement_impl.h`) | one for each allowed core, then one more on each; no more than the CPU quota rounded up, than the memory feeds, than 128 | 128 | 16 | 20 | 28 | 64 | 4 | 2 | 4 | 128 | no quota, no limit |
| workers that the memory feeds (`core/worker_budget.h`) | with read-local off, the estimated worker footprint fits 1/32 of process memory, with one worker mandatory | 128 | 128 | 128 | 128 | 128 | 102 | 13 | 63 | 128 | 128 |
| workers that the memory feeds with local reads | same share with the extra worker queues and per-shard filters, auto shards, io_uring | 128 | 128 | 128 | 128 | 128 | 86 | 8 | 52 | 128 | 128 |
| workers pinned (`shares_cpus`) | yes, unless a quota or the memory leaves CPUs without a worker | yes | yes | yes | yes | yes | yes | no | yes | yes | yes |
| shards (`cfg_default_shards`) | 8 for each worker, 256 at most. A saved data set keeps its own number | 256 | 128 | 160 | 224 | 256 | 32 | 16 | 32 | 256 | - |
| commands that a pass admits, Q (`task_pass_allowance`) | 32 for each worker, at least the window of one connection | 4,096 | 512 | 640 | 896 | 2,048 | 128 | 64 | 128 | 4,096 | - |
| keys that may be under way per worker (`under_way_allowance`) | 64 for each worker, as far as the own cache holds them at 4 KB each, and no less than Q | 4,096 | 512 | 640 | 896 | 2,048 | 128 | 128 | 128 | 4,096 | Q |
| the same for commands with one key: how many times as many (`handover_price`) | 1 for a worker on the same L3 slice, 4 for one elsewhere, the average over all workers, rounded | 4 | 1 | 1 | 3 | 1 | 1 | 1 | 1 | 4 | 1 |
| slots of a task queue (`task_lane_slots`) | Q or the shards, up to a power of two. A full one makes its producer wait for room | 4,096 | 512 | 1,024 | 1,024 | 2,048 | 128 | 64 | 128 | 4,096 | - |
| entries of the ring for a worker's connections (`worker_ring_entries`) | a receive and a send for each connection of a pass, a message to each worker, up to a power of two. A full one is submitted; without memory it is halved | 16,384 | 2,048 | 2,048 | 2,048 | 8,192 | 512 | 256 | 512 | 16,384 | - |
| entries of its ring as a worker (`owner_ring_entries`) | a message to each worker and three more, up to a power of two | 256 | 32 | 32 | 32 | 128 | 8 | 8 | 8 | 256 | - |
| what all views of hashes may hold (`Server::detect_cpu_cache`) | the outermost caches together, no more of them than workers; less under `maxmemory` | 256 MB | 32 MB | 24 MB | 70 MB | 32 MB | 0 | 32 MB | 512 KB | 768 MB | the C library's answer, else no views: the worker reads |
| up to what size a table is zeroed by the worker (`zeroed_here_bytes`) | the core's own cache | 1 MB | 1 MB | 2 MB | 256 KB | 1 MB | 256 KB | 1 MB | 512 KB | 2 MB | 256 KB, the least that cores have |
| first receive block, working buffers (`kRbufInitial`, `kWorkingBuffer`) | a page of the system | 4 KB | 4 KB | 4 KB | 4 KB | 4 KB | 4 KB | 4 KB | 4 KB | 4 KB | the server does not start |
| vectors and bytes of a send (`SendLimits`) | what the kernel takes | 1,024 | the same | | | | | | | | one vector |
| the least time (`rounds::Cost::tick`) | the resolution of the clock | 1 ns | the same | | | | | | | | the server does not start |
| a freed block that goes back at once (`freed_to_system`) | asked from the allocator | 8 MB | the same | | | | | | | | never |
| how long freed pages stay for the next use (`ArenaDecay`) | the allocator's `dirty_decay_ms` | 10 s | the same | | | | | | | | never by time |

## (b) Measured while it runs, or live demand

"At the start" is what holds before the first measurement, or while the input is missing.

| Number | Input and rule | At the start | Proof, other machines |
|---|---|---|---|
| what a cheap command costs, c; "long" is 32 c, and with `reorder 1` 4 c for a read whose work grows with its key (`rounds::Cost`, `ExLoop::long_from`) | the worker's time over 32 commands, the least of late | every command is timed | [long reads](design/long-reads.md) |
| which commands are long (`core/cost_table.h`) | by command and size of the arguments: what the last ones took | timed, alone | the same |
| units of one slice (`slices::Target`) | what fits into 32 c at the rate last seen, per kind and size; up by doubling, down at once | 32 cheap units | the same |
| the turn of a paused or held command | as long as everything else took since the last one | served at once | [long reads](design/long-reads.md), [long reads](design/long-reads.md) |
| service while nobody else is there | the time of the last 32 looks | one look | [long reads](design/long-reads.md) |
| with `reorder 1`, whether reads from 4 c to 32 c are set aside (`TimeShare::apart`) | try both ways in turn. No where the others get at least a twentieth more done without | yes | [long reads](design/long-reads.md#medium-reads) |
| with `reorder 1`, time of the other commands for a unit of long work (`TimeShare`) | try two shares in turn and go where the others gain more, in percent, than long work loses | 1: equal turns | [long reads](design/long-reads.md#how-the-time-is-shared) |
| running keys in the multi-key window (`atomic_window::Climb`) | try two limits in turn against gross receipts less EXEC charges returned at an older claim | one batch | [multi key commands](design/multi-key-commands.md#how-much-may-be-open) |
| when one more batch may open all the same (`Patience`) | nothing came back for twice as long as a group took | - | the same |
| when old versions make writers wait | half of the memory that was left | no bound if the kernel says nothing | [versions](design/versions.md#room-for-history) |
| where a new connection goes, and what moves between workers (`core/pull.h`) | what each has to do, and how long who arrives waits, in 32 intervals in a row | by the number of connections | [balancing](design/balancing.md) |
| when a move is given up (`shard_seal::Board::measure`) | the longest pass and silence of late, doubled after a failure | 1 ms | the same |
| how far a connection is read ahead (`ReceiveCredit`) | twice what the parser takes in a visit; at most the connection's share of the free memory | a page | [network io](design/network-io.md) |
| receive buffers of a worker (`RecvRingControl`) | arrivals in a pass; a step down that was wrong doubles the wait for the next | one page | `net/recv_ring_control.h` |
| spare receive blocks (`ReceiveStats::keep`) | no more bytes than the worker's connections have pinned | none | [network io](design/network-io.md) |
| memory for replies that nobody reads (`net/memory_room.h`) | what they hold and what the system can give now, read on every beat and before a refusal | no limit if nothing can be read | [network io](design/network-io.md) |
| leases of `maxmemory` (`store/memory_budget.h`) | how much the store has grown since it last gave room back | none without `maxmemory` | [memory and eviction](design/memory-and-eviction.md) |
| blocks kept for reuse (`atomic_visit_spares`) | what was asked for between two visits of the timer | none | [memory and eviction](design/memory-and-eviction.md) |
| upkeep in a pass (`rounds::Actions`, `Maintenance`) | as many steps as commands came since the last one, 32 at least; at most the time that these took | 32 steps | `core/round.h` |
| versions swept in a pass | those made since the last sweep | - | [versions](design/versions.md) |
| when a worker looks whether its readers have left (`look_due`) | when as many lines wait as there are workers | - | [session reads](design/session-reads.md) |
| when a hash gets a view | when the replies sent for it are as large as the copy; twice as much after a refusal | - | [session reads](design/session-reads.md) |
| size of a table, and steps per write | the keys in it | the least size | [tables and collections](design/tables-and-collections.md) |
| writes of the log under way, their size and pace, what may wait (`storage::LogWindow`) | how fast the device takes them; a third of the free memory | one write, one frame | [persistence](design/persistence.md) |
| pieces of a save (`SnapshotPace`) | 32 c, shared by the two streams | one row | `snapshot/snapshot.cc` |
| instructions between two looks of a script (`pace_count_hook`) | as many as take a millisecond, 1,000 at most | 1,000 | `cmd/scripting.cc` |
| how often a worker samples its queues (`ThreadCtx::sample_depth`) | a thousandth of the time by what a sample takes, 10,000 times a second at most | one sample | `core/thread.h` |
| whether a strict read is collected again (`LeanOdds`) | how many of the last 32 failed | yes | `store/strict_reads.h` |
| how long a finished reply waits for its batch (`core/wb_rule.h`) | until the batch is complete, or a long command holds it up | - | `core/reply_group.h` |
| from which size `zc-min -1` lends | the two ways, timed at boot | loans off | [network io](design/network-io.md) |

### How the rules work together

The machine columns above use the workers actually selected, including second threads. M1 to M9 use the same
formulas below. The examples hold demand and observations fixed to isolate what depends on hardware.

| Decision | Rule, inputs and boundaries | When there is no input |
|---|---|---|
| Empty worker memory | `empty_server_bytes` estimates 15 × 64 KiB of stack, arena, tables and stores per worker, two touched channel pages per ordered worker pair, and the two ring requests times the SQE plus two CQEs. The first term estimates this binary's footprint across worker counts. The page size comes from the system. The rings cost zero with explicit epoll. `ReadLocalFootprint` adds the retirement queue including its cache and initial FIFO plus thread state per worker (399,728 bytes), and one `ReadLocalStoreState` per actual or prospective shard (67,200 bytes). Both come from the build's types and are zero with local reads off. `rounds::share` budgets one gather's fraction of process memory for workers. The process image and the mandatory first worker are extra. This is an estimate, not a memory guarantee. | Unknown memory leaves the mask limit. A known tiny limit still gives one worker. Explicit placement remains the operator's choice. |
| [Oversized sends](design/network-io.md) | `SendTurn` starts with 32 kernel pages capped at the send limit. One full page at the start of each group of 32 successful samples prices a page. The fastest such price times 32 is the time budget. Full observations teach `slices::Target` to grow by at most twofold or fall immediately, between one gather and the kernel limit. | With 4 KiB pages the initial allowance on M1–M9 is 128 KiB. With 16 or 64 KiB pages it is 512 KiB or 2 MiB. Invalid pages count as one byte. Short, failed or untimed sends teach nothing. An ordinary batch below the allowance needs no clock. |
| [Distinct ZRANDMEMBER](design/network-io.md) | For a live population n, b = bit_width(n) bounds both the short sample length and the probes per draw. Each new member compares against fewer than b predecessors, within the rank descent budget. The 32-bit population bounds the stack array at 32 pointers. | On M1–M9, 1,000 members give b = 10 and one gives b = 1. An empty set returns directly. A duplicate or exhausted attempt switches to the rank shuffle. |
| Room for work in progress | [PassRequests](design/worker-scheduling.md) admits another whole turn below Q in the machine table. Each command costs its arguments after the verb, at least one. Answers return an average share and the last one returns the remainder. A blocked or departing connection returns its share. There is no bound when all answers wait for disk. | No measured pace lets a stalled count expire immediately. With a pace the deadline covers the current and next pass, twice the recent peak. A single slow sample can at most double that peak. Sums and products saturate. |
| Recent peak | `rounds::Peak` remembers the current and previous groups of 32 observations. The horizon is one to two gathers. This remembers a peak across a group boundary and drops it after two complete groups without it. | Zero until one observation. A pass that gives no answer contributes no pace sample. |
| MGET space | `ScatterArenaPool::value_lines` rounds the largest copied value up to whole 64-byte lines. It reserves the recent peak per key, at most `kMostValueLines` (1,024 lines in total, 64 KiB). This bounds the cost of a wrong guess to one gather of gathers of lines. A longer value gets its own block. Each group has a line for four value slots and extra lines as needed, with a 16-bit count for spare lines. | No guess at first. With 8 keys and a 256-byte peak the guess is 4 lines per key on every machine. With 1 MiB it saturates at 128 per key. |
| Remembered allocation size | `kSeenShift` puts a 48-bit object address and 16 bits of size in units of eight bytes into a word. | When either does not fit, or the pointer changed, use the allocator. |
| Keys of open writes | [OpenWrites](design/session-reads.md) starts at one 64-command window and doubles to `kMost` = 2^15 keys, half of the positions of a 16-bit cursor. `kBuckets` = 4 two-byte heads per 16-byte key costs half the key storage, with an expected quarter of a key per chain at capacity for uniform hashes. Collisions walk back to the oldest possible match. | Without room, record an unknown write. A later multi-key read covers all possible matching writes. A quiescent, silent client releases both arrays once its ticket is covered. |
| [EXEC waits](design/multi-key-commands.md#proof-that-a-key-wait-needs-no-polling) | On M1–M9 the number of standing fragments is exactly the number with a live older pin on a quiet shard. There is no poll quota. The first blind record restores polling on that shard. | No such waits means an empty list and zero returned charge. W5 subtracts the actual receipt once per waiting EXEC. |
| [EXEC and blind writes](design/multi-key-commands.md) | On M1–M9 a single shard needs no arrival exchange. With more than one shard, the first attempt can omit that exchange only with proof that the prefix finished. A blind writer behind a group reuses the write index. An unfinished overlap admits zero parts. | An unknown prefix waits. The blind check takes no read cut and discards no ticket. A retry keeps the full arrival round. The cleanup scan can reuse its first matching successor for key index zero and still checks every other key. |
| What a read has seen | `Looks` scans for obsolete tickets when the table reaches twice the surviving population, with a floor of 64 entries, one connection window. Each scan is paid for by at least half a table of insertions after the last scan. | No allocation until a look needs a record. On allocation failure the highest lost ticket covers the missing records. |
| When to build a hash view | The worker charges bytes of replies against the image cost. Under pressure the cost is multiplied by (builds tried + 1) / (builds used + 1). One virtual success prevents division by zero. Both counters halve at the end of a sweep. A refusal doubles the amount required, from at least one line, saturating at the 31-bit `kMostNeed`. | No cache means worker reads. No history means a multiplier of one. |
| Work on a hash view | `kOneGo` = 32 × 32 units bounds uninterrupted work. A lookup scans at most one gather of fields before using a table. Its power-of-two array holds at least two 32-bit slots per field. `kMostFields` = 1,024 × 64 / 8 = 8,192 bounds the single clear to 64 KiB. A larger hash stays on the worker. An overlong reply is sliced. | The first build uses the unmeasured slice size. Later pieces take the largest of the measured slice, that minimum and twice the fraction just written, capped at the number of entries. Two accounts for a reply containing just the keys or just the values. |
| Space for fields in a view | `most_items` counts two bulk strings per field. An empty bulk takes six bytes, including four for its header. Reserve the payload, that framing per string, the header growth above four for floor(mean length) + 1, and one spare digit per string. | The mean of log₁₀(length + 1) cannot exceed the log of the mean of length + 1. The extra digit covers rounding even when one field contains almost all bytes. |
| Hash view bytes | `width` = 21 gives three counts in one atomic 64-bit word. `kUnit` = 16 bytes matches the allocation unit. `live_unit`, `reserve_unit` and `mask_units` select the counts. `kMostBytes` = (2^21 − 1) × 16 per shard bounds their sum. | Failing the grant leaves the ordinary execution path. The cache total in the machine table applies with local reads enabled. |
| LRU turnover | [UseSteps](design/memory-and-eviction.md) has `kNames` = 32 in five bits and reserves `kUnrecorded` = 0. One step takes ceil(keys / samples) uses with samples clamped to 1…8. The cap leaves half the names free after merging pairs of adjacent steps. A walk starts with `kQuarter` = 8 names left. | The time limit is max(1,000 ms, walk ms × 1,000 / 8). One second is the unit of OBJECT IDLETIME. The eight names spread the cost of a walk over eight steps at a budget of one thousandth. A stopped clock still permits turnover. A backwards jump delays a timed close. |
| LRU reports | A local reader can omit a report for the newer half of keys with adequate credit. Each eviction pays for 64 uses or eight reports. A millisecond per shard funds a report while idle. A policy outside LRU has a 256-second reporting horizon. The cost ratios and precision tradeoff are in [memory and eviction](design/memory-and-eviction.md#which-keys-are-old). | With no evictions, steps close by time. If no name is free the open step continues, preserving order at lower precision. |
| String layout | `embed-max` compares the value length in bytes while creating a string, with 1,024 as the documented default crossover. Zero disables embedding of nonempty values. This setting changes allocation and copying. It is independent of the compact collection limit. | All nine machines use the same configured boundary. There is no measured automatic mode. |
| Client memory | [Idle visit](design/reply-memory.md#what-a-silent-client-keeps) trims unused storage after more than two whole seconds. On memory pressure only, a receive block larger than the current per-connection share requests a purge coalesced for one client beat, 1,000 / hz ms. Normal frees follow the allocator's own clock. | A missing memory reading imposes no per-connection share. Decay zero returns dirty pages immediately. Negative decay deliberately retains them. |
| Page decay | `kSteps` = 200 follows jemalloc's decay steps. Two extra steps plus four beats cover first and last looks in a foreign arena, visited at most every second beat when its worker rests. | No timed decay work when the allocator has no positive decay interval or exposes no counters. |
| [Keyspace publications](design/keyspace-events.md) | Each connection can admit one normal command window of publications. At 64, hold new writes until a prefix completes leaving at most half the snapshot window (32) on M1–M9. This reserves the other half for new work. Already accepted commands can exceed a window. | An idle window uses no storage before its first publication. The worker applies the same full and half rule to the configured pub/sub byte limit and requires all outstanding bytes to be covered. A zero limit leaves the credit check, with a held worker released on a full drain. |
| Ended events | With N survivors, scan pending units again at 2N + 1 entries. A shard scans its last unit per key after N further placements, including placements on the same key. This charges each survivor to one new placement even under skew. | An empty scan needs one new placement. A full window can force an earlier check. |
| Released events | After twice the arrivals, check the measured long-step time every 16 attempts. Twice leaves room to drain one old event per new event. Half a gather bounds the gap between clock reads to 16 attempts on every machine. Timing begins at the first eligible check. | With no arrivals the first check is at 16. Without a time threshold the ready list drains until empty or out of memory. A held chain uses the script time limit in ms (1,000,000 ns per ms). A nonpositive limit arms no timer. |
| [Log posting](design/persistence.md) | On M1–M9 each worker needs at most one eligible head per owned shard. In default order, groups ready together share a monotonic timestamp and ties use ticket order. An earlier refusal keeps its age. | With no room for the head vector, scan the lines for the oldest timestamp. Strict order also scans. Its `pass` = 0 asks the producer to date an undated head itself. Zero denotes no recorded time. |
| Live log switch | The barrier waits for the actual count of open groups to reach zero. The wall time in ms uses 1,000 ms per second and 1,000,000 ns per ms. Worker zero checks for an absent writer (`UINT32_MAX`) or unfinished application. | New files use mode 0600 (read and write for the file creator) and exclusive creation. A name collision advances the sequence only to `UINT64_MAX`, never through a wrap. |

For identical observations the following are worked examples, not rates on simulated processors.
The standstill uses a measured 10 µs pass. The LRU example has 40,000 eligible keys, five samples,
sufficient eviction credit and a 20 ms walk. The hash example asks for 8,192 fields.
The column for MGET uses eight keys and a peak of 256 bytes.

| Input or decision | M1 | M2 | M3 | M4 | M5 | M6 | M7 | M8 | M9 |
|---|---|---|---|---|---|---|---|---|---|
| Room per worker in keys and values | 4096 | 512 | 640 | 896 | 2048 | 128 | 64 | 128 | 4096 |
| Standstill in µs | 20 | 20 | 20 | 20 | 20 | 20 | 20 | 20 | 20 |
| Speculative MGET lines | 32 | 32 | 32 | 32 | 32 | 32 | 32 | 32 | 32 |
| Hash index KiB if admitted | 64 | 64 | 64 | 64 | 64 | 0 | 64 | 64 | 64 |
| Uses per LRU step | 8000 | 8000 | 8000 | 8000 | 8000 | 8000 | 8000 | 8000 | 8000 |
| Longest LRU step in ms with free names | 2500 | 2500 | 2500 | 2500 | 2500 | 2500 | 2500 | 2500 | 2500 |
| Default embed-max in bytes | 1024 | 1024 | 1024 | 1024 | 1024 | 1024 | 1024 | 1024 | 1024 |

## (c) Settings

Redis's own settings have Redis's defaults; [configuration.md](configuration.md) lists them all (memory limit and policy, `maxmemory-samples`, compact encodings, log, saves, time limits, slow log, `hz`). These
are the server's own:

| Setting | Default | Automatic | What it weighs |
|---|---|---|---|
| `shards` | `-1`: `per_owner` = 8 for each worker | yes | finer units for the balancer against tables and upkeep for each shard |
| `place`, `no-pin`, `shard-home` | all allowed CPUs, pinned | yes | - |
| `zc-min` | 2,048 bytes | `-1`: measured at boot | copying a value into the reply against lending it to the kernel |
| `embed-max` | `kEmbedMaxDefault` 1,024 bytes, 0: never | - | a string in the block of its key against one of its own: a miss less for a read against a copy of the key for a write ([layout](configuration.md#object-encoding-and-string-layout)) |
| `key-lb`, `client-lb` | 1, 1 | - | whether shards and connections move to workers with less to do |
| `read-local`, `reorder`, `strict-order`, `atomic`, `net-io` | 0, 0, 0, 1, uring | - | what is promised, and by which engine. No thresholds |

## (d) Fixed

### How sure to be, and what a fixed cost may take

Shares and counts of observations. They say nothing about a machine: both sides of such a ratio are work of the same core.

| Number | What it stands for |
|---|---|
| 32: `kTaskGather`, and with it `rounds::width`, `share`, `samples` | a gather of commands spreads its fixed price; 6 to 30 are the measured best and the curve is flat above ([worker scheduling](design/worker-scheduling.md)). A fixed cost takes at most 1/32. So many observations make an average. `kWindow` (`core/slice_target.h`) is 32 averages of 32: so many reads tell how many ordinary commands stand behind one |
| `q` 2/32, `recovery` (`core/cost_table.h`) | follow from 32: how often two long ones come together by chance |
| 2 | a growth step finds any size in log2 steps; one visit is parsed while one arrives; a move must save twice its price, so nobody loses more than twice what could have been; a connection stays at home up to twice the work |
| 4: `kFarHandover` (`core/genthread_pipeline.h`) | how many times as long a cache line takes from another L3 slice or socket as from the same: 3.7 to 4.0 here. Between 2.5 and 4 times the room the rate is flat ([worker scheduling](design/worker-scheduling.md)) |
| `sure` 0.2, `worth` 0.01, `near` 1.2, `far` 4 (`core/time_share.h`) | about trying, not about the machine: [long reads](design/long-reads.md#how-the-time-is-shared) |
| `pairs` 4 (`core/time_share.h`) | after so many comparisons without a clear answer the two ways count as alike: `sure` over 4 is a twentieth, and less than that is worth no trial ([medium reads](design/long-reads.md#medium-reads)) |
| `medium` B / 4, four cheap commands (`core/cost_table.h`) | where the question begins whether a read is set aside, not the answer. The answer is tried on the running server ([medium reads](design/long-reads.md#medium-reads)) |
| `sure` 0.2, `worth` 0.01, `idle_counts` 0.1, `near` 1.2, `far` 4, `batches` 256 (`core/atomic_admission.h`) | about trying, not about the machine: [multi key commands](design/multi-key-commands.md#how-much-may-be-open) |
| 1/8, and twice the usual at most (`AwakeSpell::woken`) | the usual time of a wake-up follows about the last eight, and one that another program delayed moves it by an eighth: [sleeping](design/sleep-and-wakeup.md#awake-for-those-who-wait) |
| a quarter of what was left, after an eighth to all as many versions again, once per MB (`ExLoop::version_room`) | how often to ask what memory is left, so that writers wait within 6% of the half: [versions](design/versions.md#room-for-history) |
| 1/16,384 of the reply memory at hand for each thread (`LocalCredit::step`) | 128 threads together hold back at most 1/64 |
| 70% full, a quarter of that before a table shrinks, 8 slots moved per write, 8, 16 or 64 slots at least: `kLoadPct`, `kSlotsPerWrite`, `kMinCapacity`, `kMinCap`, `kSlotOverheadPerKey` | trips to memory in a search, and room for the writes between two changes: [tables and collections](design/tables-and-collections.md) |
| `noticeable` 10 ms, `hiccup` 30 ms, `whole` 100 ms, `writes` 2, `parts` 8 (`persist/`) | how long a device must take before it counts as slow: [persistence](design/persistence.md) |
| a hundredth of the time to ask for the free memory again (`persist/storage_line.h`) | a share |
| half as much again for a packed collection, 32 bytes first (`Compact::grown_bytes`) | copies for each element stay constant at any size |
| `kPerEviction` 64, `kPerReport` 8, one report per millisecond (`kReportsPerMs`), a quarter of the 32 names (`kQuarter`), `kReportMs` 256 s, `kUnitMs` | what may be spent on the order of the last uses: never more than the writes that need it. Ratios of costs of this code: [memory and eviction](design/memory-and-eviction.md#which-keys-are-old) |
| `most` 4e18, 2^62, 1/65536 | keep sums and fixed-point numbers within their type |

### Capacities: when one is full the work goes on, and before that it costs nothing

| Number | When it is full |
|---|---|
| 1,024 connections, returned loans and transfers from worker to worker (`kChannelSlots`) | the sender keeps the rest and is rung when there is room ([sleep and wakeup](design/sleep-and-wakeup.md)) |
| 1,024 completion bits per worker (`kSlots` in `ReadyMask`), 64 rows of a watch table | further connections stand in a list; the tables double |
| 64 frames on their way to a disk writer (`slots` in `persist/storage_io.h`), `vectors_per_frame` 2, `streams` 2 | the rest waits in the line. It changes how often a worker is woken |
| 4,096 retired objects (`kReadLocalRetireRingCapacity`) in 256 batches (`kBatchCapacity`), 512 read points (`kSlots`), 256 commit slots (`kCommitSlots`) with `kOpenBits` 8 | the ring doubles; a batch or a read point joins its neighbour and waits a little longer; a commit without a slot takes the shared way |
| 4,096 cells for keys that local readers must not touch (`kCellCount`), 1,024 for reads that EXEC keeps and keys that must not expire (`kCells`, `kPinCells`), 16,384 change marks (`kBuckets`), 4,096 counters of waiting keys (`kStrictKeyFilter`) | two keys share a cell, and a read goes to the worker, or is repeated, or a version is kept, although it need not. How often depends on the keys that are open at one time, not on the data |
| `kMaxEvents` 256, `kMaxSendIov` 16, 8 segments, `kInlineArgv` 8, `kInlineReply` 96, `kWbufInline` 512, `kReplyCodeMax` 16 | what lies in the object itself. More goes to the heap |
| room in place for short lists: `kInline`, `kInlineKeys`, `kInlineCells`, `kInlineSlots`, `kInitialBits`, `kFirstBytes`, `kHashViewFirstSlots`, `kBorrowIndexMin`, `slots` (`ReleaseBacklog`) | the same |
| 16 names compared one after the other before an index is built (`kIndexCutover`, `kInline`) | an index costs an allocation, so any number near it does. The answer is the same |
| `kFrameKeys` 64, `kFilterWords` 16, `kLeanMemo` 16 (strict order) | keys are hashed again |
| `kMax` 128 and as many hints in a staged prefetch | the rest is asked for when these have run |
| `kNodes` 51, `kLeafBytes` 1,024 | nodes of 2 KB and leaves of 1 KB: flat from 512 B to 4 KB |
| `probes` 16 (`store/flush.cc`) | a tree takes over |
| 8 rounds of events in a pass (`pubsub_pass_flush`) | the rest in the next pass; the worker stays awake |
| 4 scripts over several shards at a time for each worker (`script_capacity`) | the next ones wait in the order in which they came. 1, 4, 16 and 100 were equally fast, with 2 and with 8 workers, with and without conflicts, and beside scripts that hang behind a busy worker |
| 256 keys of one transaction or script in a shard (`kTxnClaimsPerShard`) | it claims the shard instead of the keys: whoever wants other keys there waits, too |
| 4 attempts of a strict read (`kLeanAttempts`), 2 groups of a connection (`kLeanGroupsPerConnection`) | the read takes claims, and nothing can come between any more; one group runs and one is ready, a third would only wait |
| 8 MB of retired values, and 8,192 of one size, that a worker keeps for the next writes with local reads (`kMaxBytes`, `kMaxNodesPerClass`; below that as much as was retired lately) | the allocator takes and gives them. With 1 MB, 8 MB and 1 GB, SETs of 4 KB and of 64 KB were equally fast |
| what a connection keeps for its next commands while it is active: replies up to 4 KB in each slot (`kShrinkKeep`), 16 KB, 512 arguments and 64 commands of an EXEC, `kExecArenaRetain` 128 KB for their texts, 2 MB in all | the heap is asked again. Were nothing kept, HGETALLs of 1 KB would be 4% slower; with 64 KB kept they are not faster. A silent client drops idle buffers ([reply memory](design/reply-memory.md#what-a-silent-client-keeps)) |
| 64 KB for each direction of a TLS connection (`kBioBytes`) | the rest waits in the socket. Only pages that are used take memory: 28 to 39 KB for a connection in all |
| lines asked for ahead: two of an object (`kObjectHint` 128), 16 of a value (`kValueHint` 1,024), 32 rows of a small hash (`kBlocks` 4) | the rest is loaded when it is used, and the processor's own prefetcher sees a long copy by then. More would push each other out of the first-level cache, which has 32 or 48 KB on every x86-64 |
| 64 slices in a page of HSCAN, SSCAN, ZSCAN (`kPage`) | a short page and a cursor. The worker is held as long as by 2,048 cheap commands, on any core |
| `kAnswers` 16, `kDirectoryShards` 16 | the registry is asked under its lock |

### Redis's own numbers, and formats

Clients and files rely on them, whatever the machine.

- *Limits and periods:* `kProtoInlineMaxSize`, `kProtoMinBulkLen`, `kUncounted`, `kEvalScripts`, `kScriptMaxBytes` and `kLibraryMaxBytes` (a script or library of 1 MB at most), `kFunctionLoadTimeoutMs`, `kDefault` 10 and `kClientsPerTick` 200 with 1 to 500 for `hz`,
  `kClientCronMinVisits`, `delay` (a failed BGSAVE is tried again after 5 s), a failed rewrite after 1 to 60 minutes, `kAofPeriodNs`, `kAofOwedNs`, `kEverysecMs`, `kSlowlogMaxArgs`, `kSlowlogMaxArgBytes`, `kLatencyMaxSamples`, `kSampleWindow`,
  2 s and 5 s for the buffers of a silent client (`net/idle_buffers.h`), 32 file descriptors in reserve, 10 arguments and 16 KB before AUTH, COUNT times ten in scans, three and five times in HRANDFIELD and SPOP, `kFirstFrequency`.
- *Algorithms:* HyperLogLog `kP`, `kQ`, `kRegisterMax`, `kAlphaInf`, `kDenseBytes`, `kHeaderBytes`, `multiplier`, `shift`; geo `kLatitudeMax`, `kEarthRadiusMeters`, `kPi`, `kAxisBits`, `MERCATOR_MAX`; skip list `kZslMaxLevel`; `kFieldExpireMax`, `kListpackFrame`,
  `kDoubleTextMax`, `kLongDoubleChars`, `kInvLog2Of10`, `kIntegralBound`, `framing` (the most that RESP puts around one string).
- *Files:* `kSnapshotFormatVersion`, `kSnapshotChunkBytes`, `kAofChunkBytes`, `kChunkBase`, `kChunkCost`, `kFileHeaderBytes`, `kFrameHeaderBytes`, `kFooterBytes`, `kFooterTag`, `kFrameTag`, `kRecordTag`, `kRecordHeaderBytes`, `kSnapshotRecordTag`, `kSnapshotRecordHeader`,
  `kAofUnitEndType`, `kRdbVersion`, `kDumpTrailerBytes`, `kCrc64Polynomial`, and the sizes of records `id`, `field`, `group`, `consumer`, `pending`, `node`.

### Widths and layouts

The width of a type, a bit field, a state or a cache line. Every machine of this architecture (x86-64) has the same.

- *Two mask words, a byte, a window:* `kMaxThreads` 128, `kThreads`, `kWorkers`, `kLanes`, `kBits`, `kWords`, `bits`, `kListeners`, `kShards` 256, `kNumBuckets` 16,384, `kShardMaskWords`, `kRobWindow` 64, `kChunkOps` 8, `kTagLanes` 16, `kSegments`.
- *Lines of 64 bytes:* `kCacheLine`, `line`, `kLine`, `kWays`, `kLeastSent`, `kUnit`, `kTextPiece`, `long_yield_limit_`, `kInlineLiteralMax`, `kInlineByteEqualMax`, `kInlineByteCopyMax`.
- *Pointers and tags:* `kStoreAddressBits`, `kUrAddressBits`, `kCountBits`, `kFingerprintBits`, `width`, `kMaxBits`, `mask`, `VerbShift`, `kShard`, `kFrom`, `kTo`, `kEpoch`, `kLastEpoch`, `kSizes`, `kClasses`, `kWeights`, `kMaxEntries`,
  `kNoSlice`, `kDetached`, `kMsrNone`, `kNoShard`, `kNoBorrow`, `kBorrowTomb`, `kAclCommandWords`, `kAclFutureCommandBit`, `kAclMaxUsers`, `kReservedCommandId`, `kProtoMaxBulkLenRepresentable`, `kXshardStages`, `kListenerKinds`, `kMaximum` and `kBins` (a histogram up to 1 s within 1%),
  `each`, `kProbeBytes`.
- *States and markers:* `kAclSortOptionDenied`, `kWaited`, `kKept`, `NOTIFY_ALL`, `kScriptFunctionAdmitted`, `kScriptModified`, `signal_publishing`, `signal_policy`, `kImageHolds`, `kForeignTouchLfu`, `kDirty`, `kIndex`, `kSignalShutdown`, `kScheduledBgsave`, `kOfflineRewrite`, `kScatter`,
  `kScatterStateMarker`, `kLocalXshardMarker`, `kBlockingStateMarker`, `kMultiStateMarker`, `kScatterReplyMarker`, `kAll`, `frame_tag`, `kBroken`, `kLeft`, `kHeld`, `kOver`, `kRecvBridgeArmed`, `kRecvBridgeDone`, `kRecvStream`, `kRecvBridgeMore`, `kRecvStreamMore`, `kReadLocalArmFence`, `send_msg_ring`,
  `kNeverRefused`, `kAdmitted`, `owner_last`, `atomic_owner_last`, `kRunNewest`, `kCollapsePrefixMark`, `kCollapseUnique`, `kCollectDropped`, `kLongYieldRule`, `read` (a bit of the window's receipt), `tomb`, `keys` and `write_lines` (places in an INFO line).

### Other bounds and encodings found by the source check

For ordered events, `NotifyPlace` reserves the low state bit for a waiter. The two highest remaining 31-bit codes, `kWaits` and `kEnded`, lie above every worker ID. Doubling the sequence number leaves a low bit for a follower. The all-ones 16- and 32-bit indices mark an absent shard group or coordinator. A first dependency fits inline and more grow on demand.
One 64-byte alignment separates successive shard lines and worker accounts. The list and pass vector reuse the 80-byte loop reservation. The two Redis channel prefixes fit in 32 bytes with three decimal database digits and the three-byte separator. A coverage mask uses four 64-bit words for all byte database IDs. One keyspace mask and 256 event masks cover every byte event ID (8,224 bytes per engine).

These names include one-bit flags because the same expression can also define a capacity.

| Family | Names and reason |
|---|---|
| RESP replies | `kHeader` reserves 24 bytes for a marker, a signed 64-bit number in decimal and CRLF. A stream row reserves three headers for the row, ID and pairs. The ID needs two line-end bytes after its `kId` = 41 bytes for two 20-digit components and a hyphen. A stream pair has two bulk headers and two line ends. The guess of one or two length digits at 100,000,000 is checked against the actual ID and corrected by subtracting from three. A nine-digit time plus a hyphen and any sequence already needs two length digits. `kMessageHead` counts literal bytes. `max_frame` and `max_span` follow the length field. |
| Long replies | `kGather` copies 32 lines, 2,048 bytes, per piece. A partial last piece works. This keeps large copies with near-aligned page offsets out of the slow path described in `cmd/long_reply.h`. Two slots of indices let a stream gather prefetch the next while emitting this one. A nested row has two elements. `long_yield_scan_limit_` starts with one scan unit. |
| Batched bulk strings | A RESP bulk string takes at least six bytes including its header and terminator. On M1–M9, ceil(2,048 / 6) = 342 strings guarantee one full gather. A hash row with both fields and values supplies two strings. Short replies and bounded sinks keep exact reservations. |
| Log and save | `kLanes` = 4 names log sync, log write, save and create. `kAnyGroup` is bit 32 above the frame sequence. `kAofUnitJoined` and `kJoined` are bit 63. `kOrigin` is the last byte of a first single-record frame. `unit` is chunk plus payload. The log and snapshot have distinct `kFrameTag`, `kRecordTag`, `kFrameHeaderBytes` and `kRecordHeaderBytes` (40 bytes in the log and 32 in the snapshot). The snapshot checksum starts at 1469598103934665603 and multiplies by 1099511628211 per byte, including eight low-byte-first steps for a word. The word and buffer forms must agree. A newly created file uses 0600. |
| Log work | The first three lines prefetched are the ones frame placement reads. A full vector reclaims a departed prefix at half its size so each move is paid for by as many departures. Deferred frames are limited to one write. The pass checks time at its first frame and every eighth thereafter. At the measured clock cost of a quarter of a placement this budgets 1/32, with at most seven extra placements. The number of frames is bounded on every machine, their time is not. |
| Version spares | The first pointer array is one 64-byte line, then doubles. Live demand and memory leases limit blocks. Unused blocks go back after the next empty interval. A larger address array may outlive its blocks. |
| Strict order | `kReadCollectAttempts` gives a full-shard or script read one optimistic attempt before taking claims. `kOne` = 2^16 represents probability one. Shifting by five weights a new observation by one gather's reciprocal. At 3/4 failures a repeat would need four attempts on average. |
| Client clock | `kMin` = 1 and `kMax` = 500 bound Redis hz. `kParkNetMs` = 0 disables the diagnostic timeout in release builds. `kReserveSlotDeadline` = 0 is the no-deadline marker. |
| Worker and slot maps | `kMaxShards` = 256 fits one byte of shard IDs. `kChunks` is a window divided into eight-slot chunks. `kMask`, `kBucketMask`, `kAclSlotMask`, `kCellMask`, `kCountMask` and `kFingerprintMask` select packed bits or power-of-two indices. `words`, `bit` and `widths` follow the worker, door and integer widths. `square` = 32² bounds the geometric series of balancing intervals. `last_generation` is what fits above the packed flags. |
| Length and position fields | `kMaxCapacity` = 2^30 leaves a spare mark in a 31-bit table index. `kFull` counts indices fitting a leaf. `kEnd` follows the last 32-bit database index. The cursor uses `tag`, `position_mask`, `max_position` and `last` for the spread bit, 47-bit position, two 32-bit tables and final shard. The other `last` ends a 24-bit sample. `levels` covers the 64-bit clock in six-bit digits. `parked` follows the last wheel slot. |
| Allocation accounting | `cookie` is array overhead for nontrivial destructors. `arena_classes` covers every power of two of a 32-bit size. `kDirect` divides the retire ring's pointer storage among size classes. `local` leaves one event slot, `limit` prevents overflow of epoll result bytes or scatter allocation. `kReplyMaxElements` leaves one Lua stack slot. `kStorePointerMask` and `kUrAddressMask` select address bits. |
| Publication | `databases` covers all byte IDs or one database. `capacity` adds one publication per possible copier and one spare. `shift` follows the key count and slot field. `ticket` is its next bit. `slots` in the server also leaves one extra place. |
| Stored values | `HasTtl`, `KeyExt`, `OwnsExtern`, `kNoTtlDeadline`, `kNone`, `kTombBit` and `kMark` indicate layout or absence. `kDense`, `kSparse`, `kRegisters`, `kRegisterMask` and `kDenseSize` describe the two HLL encodings, with 2^14 registers. `kDeleted` and `kSameFields` label stream entries. `record`, `rdb_pending`, `binary_member` and `legacy_member` sum the widths in a serialized row. |
| Read ownership | `kForeignTouchLru`, `kForeignTouchNone`, `kReadLocalUnarmed`, `kReadLocalParkedBit`, `kReadsKept`, `kReadLocalPendingBit`, `kReadLocalGenerationMask`, `kWildcardBit` and `kOpenWrites` are flags, a mask or a union selector. `kOpenWrites` = 3 distinguishes a write list from the local-read state. `OpState::Waits` = 4 identifies an unfinished command. The two halves of a 64-bit reference count hold the count and a worker ID plus one. The last two holders can be the returning task and its bell. |
| Script keys | In `EVAL_RO`, argument 2 is the key count and keys start at 3 after the verb, script and count. An argument count above four and at least two declared keys are necessary for the multi-key check. The count must fit the remaining arguments. |
| Existing layout | Strict scatter uses eight bytes of the 83-byte reserve for a deadline, leaving 75 before the flush barrier. In `FlatStore` the first four bytes of the 28-byte gap count promised slots. The reclamation pointer starts at byte four. Byte 18 flags spare work. These positions belong to the object layout on every machine. |
| Prefetch operands | The allocator and store walk 64-byte lines up to the hints above. GCC locality 3 requests high reuse. The operation operand is 1 for a write and 0 for a read. Omitting a hint changes no answer. |
| Execution and policy state | `kAclDefaultUser`, `kClimonRefreshPending`, `kDue`, `kMultiTaskTag`, `count_mask`, `fifo_bit`, `claims_built`, `kGroupAttemptRef`, `kDebugHopHold`, `timed`, `brief_flag`, `dropped`, `ordinary`, `kLogHolds`, `strict_work`, `kAtomicEnabledBit`, `kClimonMonitor`, `kClimonPause`, `kClimonReply`, `kClimonTracking`, `kPauseAll`, `kPauseWrite`, `kSaveConfigured`, `kSecurityAcl`, `kSecurityAuth`, `kNotifyWantsRoom`, `kTrackingFlushOwed` and `ns` select a state or initialize an empty counter. |
| Protocol and IO state | `kFailed`, `kAtomicHazard`, `kClientBlocked`, `kNoTouch`, `kPrebuiltSetMarker`, `kReadCut`, `kReadLocal`, `kReplySkip`, `kResp3`, `kAtomicBackpressure`, `kBlocked`, `kBoundaryBackpressure`, `kCapacityWait`, `kFramed`, `kParkedHead`, `kReceiveFailed`, `kStrictOrderParked`, `kSubscriberMode`, `kWbMigrationInstalling`, `kPendingAcceptTls`, `kLimit`, `kCrossed`, `kGroup`, `kRespMultibulkPending`, `kMsrArmed`, `kMsrCancel`, `kMsrEligible`, `kMsrEnded`, `kMsrEof`, `kMsrGroup`, `kMsrParked` and `kMsrSingle` identify an operation, buffer state, group or slot. |
| Command flags | Each bit selects a capability or event in `cmd/command.h`. `AclExempt`, `Admin`, `AllShards`, `AlwaysBroad`, `Blocking`, `BroadRoute`, `ClientCommandName`, `Climon`, `ConfigRoute`, `ConnLocal`, `CursorShard`, `DebugSleep`, `DeferredLocal`, `DenyOom`, `MovesElement`, `MovesKey`, `MultiShard`, `NeverOom`, `NoAsyncLoading`, `NoMulti`, `NoScript`, `NotifySelected`, `OrderedLocal`, `Pausable`, `Plain`, `PlainAlone`, `PreserveCaching`, `PubSub`, `Publish`, `RandomShard`, `ReadLocalEligible`, `ReadLocalHash`, `Readonly`, `ReapsFirst`, `ScriptRoute`, `SnapshotWrite`, `StoreResult`, `StreamRoute`, `SubcmdRoute`, `Transaction`, `Write`, `YieldEligible` |
| Notification flags | Each bit selects a capability or event in `cmd/notify.h`. `NOTIFY_EVICTED`, `NOTIFY_EXPIRED`, `NOTIFY_GENERIC`, `NOTIFY_HASH`, `NOTIFY_KEYEVENT`, `NOTIFY_KEYSPACE`, `NOTIFY_KEY_MISS`, `NOTIFY_LIST`, `NOTIFY_MODULE`, `NOTIFY_NEW`, `NOTIFY_SAVE`, `NOTIFY_SET`, `NOTIFY_STREAM`, `NOTIFY_STRING`, `NOTIFY_TRACKING`, `NOTIFY_TRACKING_SENT`, `NOTIFY_ZSET` |
| Function flags | Each bit selects a capability or event in `cmd/functions.cc`. `kFlagAllowCrossSlot`, `kFlagAllowOom`, `kFlagAllowStale`, `kFlagNoCluster`, `kFlagNoWrites` |

### How long somebody waits for an answer that should have come

| Number | Who | Why it is no tuning |
|---|---|---|
| `kShutdownSaveWaitNs`, `kDatabaseLateMs` 10 s | a save or a swap of databases that makes no progress at all | it is reported or given up; every step of progress starts the time again |
| `kMoveTimeoutNs` 5 s | a connection that is drained for a move | the gate opens again, and the move is tried later |
| 5 s | the kernel's answer to a cancelled request; the end of the log in CONFIG SET and DEBUG LOADAOF | an error for the caller |
| 1 s in steps of 10 ms | the port of a server that was just killed (`core/boot_support.h`) | once, at boot |
| `kTickNs`, `ms` 1 ms | the grain of a timer for who sleeps; the look for the end of another worker's pass | who is awake looks in every pass |
| `kExpirySkewMarginMs` 2 ms | a local read (strict order) of a key that expires in the next 2 ms | the worker reads it. Two workers may see the time one millisecond apart, and it is given in milliseconds |
| `kBusyServiceNs` 1 ms, `kHookInterval` 1,000 | the others, while a script runs over its time | they are let in once a millisecond |
| 1 s in all for `zc-min -1` | whoever starts the server | a slow machine makes fewer rounds |
| `kSteps` 200 | the beat of a worker that has freed memory | the steps in which jemalloc divides its own time |

### For whoever watches the server

They change what INFO, LATENCY, DEBUG and the tests show, and never what a command does: 100 ms between samples of INFO, 100 us between two books of a worker's time, an eighth as smoothing of ages, `kLbAgeSaneMaxUs`, `kRingRows`, `kSlowlogEscalateBatches`,
`kTickMs`, 128 keys and 1.5 in MEMORY DOCTOR, 128 kinds of errors, `kCollectWindow`, `kRendezvousWindow`, `kWaitTimeoutMs`, `kLate`.

## The derived values against fixed ones

These exploratory comparisons predate the latest admission and hash view changes. A build with forced values used 8 workers on loopback by turns with the rule. Other work ran on the machine, so differences below 5%, and below 10% for values of 4 KB and more, say nothing. The
first number is the rule against the best of the fixed values that were tried, the second the worst of them against the rule.

| Rule | Loads | Against the best | The worst fixed value | The best fixed one |
|---|---|---|---|---|
| keys open in writes over several keys | MSET and MGET of 8 keys: 16 B with 1,000 connections, 16 B at depth 128, 4 KB, 64 KB, 256 B with skewed keys | -1 to 0%; 64 KB: -10%; skewed: -19%, with a backlog of old versions at all limits in that build | -32% (8 keys) | differs: 2,048 with 1,000 connections, 128 at depth 128, 8 for 64 KB |
| what counts as long, and the length of a slice | 1 of 100 commands an HGETALL of 1,000 fields of 16 B or of 100 of 4 KB; only those | -5 to 0% | -14 to -33% (200 us) | 10 us here. On a core half as fast it would be 20 |
| how far a connection is read ahead | GET at depth 128; SET of 256 B, 4 KB and 1 MB | -4 to 0%; 1 MB: -13% | -13% (4 KB) | differs: 1 MB for 4 KB values, 64 KB for 1 MB |
| commands of a pass, Q (256 here) | GET with 1,000 connections, GET at depth 128, SET of 4 KB | -2 to +8% | -11% (1,024) | none is ahead: 64 and 1,024 were tried |
| memory for views of hashes | HGETALL of 2,000 and 200,000 hashes, even and skewed | -6 to 0% | -18% (1 MB), -15% (none) | 1 GB if the hashes do not fit into the caches; if they do, none is ahead of the rule |
| prefetch for commands over several keys, in shards of any size | MGET and MSET of 8, 8,000 and 60,000 keys of 256 B | always, 0 to +13% against never | -12% (never) | always |

These fixed ones were tried against others and change nothing within the noise: scripts under way for each worker (1, 4, 16, 100), entries of the io_uring rings (64 to 16,384, 1,000 connections), retired blocks kept with local reads (1 MB to 1 GB), replies kept in a slot (up to 4 KB or 64 KB; none: 4% slower).

## Ordinary command costs after integration

The three builds ran in turn, reversing order on alternate rounds.
Each triple gives **base `5fd3e4497e` / incoming `1e660a6363` / portable `42b8f676c3`**.
The two percentage columns compare portable user instructions with the indicated image,
before rounding. MSET8 and MGET8 each count as one command with eight keys.

| Command | Depth | User instructions | vs base | vs incoming | User cycles | User IPC | k commands/s |
|---|---:|---:|---:|---:|---:|---:|---:|
| GET | 1 | 21059 / 21066 / 21061 | +0.01% | -0.03% | 11524 / 11434 / 11416 | 1.83 / 1.84 / 1.84 | 416 / 417 / 417 |
| SET | 1 | 21416 / 21404 / 21565 | +0.70% | +0.75% | 11690 / 11622 / 11559 | 1.83 / 1.84 / 1.87 | 411 / 410 / 410 |
| MSET8 | 1 | 67608 / 67558 / 67548 | -0.09% | -0.01% | 36775 / 36642 / 36733 | 1.84 / 1.84 / 1.84 | 323 / 322 / 323 |
| MGET8 | 1 | 49520 / 49512 / 49427 | -0.19% | -0.17% | 28135 / 28008 / 28109 | 1.76 / 1.77 / 1.76 | 343 / 346 / 346 |
| GET | 32 | 3263 / 3274 / 3269 | +0.19% | -0.14% | 1713 / 1692 / 1688 | 1.91 / 1.94 / 1.94 | 5349 / 5349 / 5360 |
| SET | 32 | 3619 / 3644 / 3624 | +0.14% | -0.55% | 1828 / 1820 / 1811 | 1.98 / 2.00 / 2.00 | 4712 / 4712 / 4731 |
| MSET8 | 32 | 43753 / 44185 / 44111 | +0.82% | -0.17% | 19690 / 19935 / 20269 | 2.22 / 2.22 / 2.18 | 1062 / 1038 / 1024 |
| MGET8 | 32 | 31214 / 31080 / 31299 | +0.27% | +0.71% | 15254 / 14974 / 15232 | 2.05 / 2.08 / 2.05 | 1092 / 1088 / 1089 |

These are arithmetic means of four loopback runs using the release profiling workload,
one command at a time with `NET=lo SRV=104-111 LOAD=100-103,112-119,228-231,240-247 PORT=29285
MTT=4 MTC=8 KEYS=200000 DATA=64 SEC=3 ROUNDS=4`. The control client used CPU 100.
Divide the user counters by commands served during the counter interval. IPC divides
mean instructions by mean cycles. The rate is memtier's whole-run rate at fixed concurrency.
Other builds shared this host. These runs cannot resolve one instruction per command.
Two instances of the same base executable differed by 45 instructions per GET at depth 1
over six rounds. The four SET pairs at depth 1 ranged from −105 to +469 instructions.

The depth-32 MSET8 cost exceeds the base in all four pairs. The extra instructions
were present in the incoming image. In six earlier rounds before the EXEC merge,
base / incoming / portable took 43,768 / 43,769 / 43,708 instructions at `7916f0defd`.
With the [blind overlap check](design/multi-key-commands.md) in
`af6b29e6e2`, the corresponding means were 43,761 / 44,146 / 44,145. These whole-image
comparisons do not isolate individual changes within a merge.

For a separate check at depth 32, run incoming / portable / the same incoming executable
again in six alternating rounds. Compare portable with the mean of both controls.

| Command | User instructions | User cycles | k commands/s | Change in instructions | Change in cycles | Change in rate |
|---|---:|---:|---:|---:|---:|---:|
| MSET8 | 44192 / 44077 / 44182 | 19967 / 20258 / 20019 | 1037 / 1025 / 1035 | −0.25% | +1.32% | −1.06% |
| MGET8 | 31223 / 31035 / 31212 | 15067 / 15101 / 15058 | 1089 / 1090 / 1090 | −0.58% | +0.25% | −0.01% |

MSET8 used more cycles than either control in every round. Fewer instructions did
not offset the drop in IPC. This is an open performance regression against the
incoming image. The MGET8 instruction difference changed direction on repetition.

At a fixed offer of one million MSET8 commands/s (`RATE=1000`, depth 32, four rounds),
base / incoming / portable delivered 997 / 992 / 980 thousand commands/s. They took
44,015 / 44,458 / 44,333 user instructions and 19,897 / 20,128 / 20,463 user cycles
per command, giving 2.21 / 2.21 / 2.17 IPC. All four portable runs used fewer
instructions than incoming and more than base. None of these results establishes
zero regression for the integrated image.

The default engine's linked GET, SET, prebuilt SET, scatter preparation, execution
and retirement bodies have the same instruction mnemonics in the incoming and portable
images. The early return from `ThreadCtx::sample_depth` executes six instructions
instead of 23. A due sample now measures its full scan. The call is per pass, so its
static count alone gives no estimate of the cost of an entire command.

## Not universal yet

What is left without a reason that holds everywhere, with what is known about it. None of them makes a server fail or starve on another machine; they cost speed or memory.

| Number | What it decides | What ought to decide it | Measured (8 workers, loopback) |
|---|---|---|---|
| `kCollectionEmbedMax` 192 bytes | up to which size a small collection lies in the block of its key | the cost of the two ways, as for strings: `embed-max`, or a setting of its own | hashes of 1 KB: HGETALL 10% faster in one block, HSET the same |
| 8,193 bytes (`cmd/set_prebuild.h`) | from which size on the worker of the connection builds a value, and not the worker | both ways timed at the start: a copy against moving the lines between two cores | 16 KB: no difference. 4 KB: the worker is 13% faster |
| two thresholds (`brief()` in `core/cost_table.h`) | how much longer than a cheap command one may take for which finished replies wait, so that they go out in one send | what a send costs on this machine and network, against the threshold that is measured already | 15 GET with one HGETALL of 30 fields: 13 to 16% more with four or eight. With 150 and 600 fields no difference |
| `kStrictSnapshotWindow` 8, `kLeanWindowMinKeys` 16 | strict order: how many reads of a worker may be under way beside writes, and from how many keys on a read counts | how many reads fail (`LeanOdds` measures it) | The source records an 11% loss at eight keys with the gate enabled and a gain at 32 keys. The 16-key split is their geometric midpoint. No cross-machine optimum was shown. |
| `kKeyFootprint` 4 KB (`core/genthread_pipeline.h`) | with two to seven workers: how many keys may be under way for each byte of own cache | the bytes that a key, its command and its reply touch on their way | two and four workers: 1 to 8% more than with a gather for each worker |
| `per_owner` 8 shards for each worker, 256 at most | how fine the balance between workers can be | how uneven the load is. A setting (`shards`), and saved data keep their number | - |
| 128 workers | two words of a mask | - | the largest machines have 192 cores: 64 of them stay idle |
| x86-64 | the order of memory accesses that the code relies on, layouts, prefetch | - | ARM needs a review of every hand-over between workers |
