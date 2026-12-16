# TomoKV 1.2.1

## What changes for a user

| Area | 1.2.1 | 1.2 |
| --- | --- | --- |
| Fused workers | Both engines check a 1 ms budget between ordinary executor batches. Workers can resume an interrupted scan in smaller batches. Fresh scans keep the producer order and batching of 1.2. | A continuously refilled inbox could keep a worker away from its own connections for seconds. |
| Long reads with `--reorder 1` | The key balancer defers shard moves while any worker reports held commands. The two drain stages share a 200 µs deadline. Idle io_uring workers can spend spare time serving held commands. | A move could pause dispatch while workers finished queued long reads. Workers could stop serving them even with time to spare. |
| BITCOUNT | The word loop fits in one instruction cache line in both release engines. | The loop could straddle two cache lines. |
| Pipelined MSET | When the atomic window fills, the default engine gives an MSET with more input buffered up to 4 ms to get a normal credit before borrowing one. More replies can share a send. | A connection with no admitted group could borrow immediately and end up sending just one reply at a time. |
| INFO stats | Four new [fused drain counters](info.md#fused-drain-statistics-in-121) report budget hits, maximum elapsed time, batches and batches with a reduced cap. | No corresponding counters. |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.2.1-cpp`. | `1.2-cpp`. |

No configuration changes are needed when upgrading from 1.2. For an upgrade
from 1.1.7, see the [1.2 upgrade instructions](RELEASE-1.2.md#what-changes-for-a-user)
on thread mode and the shard count of existing snapshots and AOF files.

## Why

Each fused worker serves its own connections and executes requests from other
workers. A stream of slow requests from elsewhere could starve local clients.
The [ordinary drain](ARCHITECTURE.md#fused-executor-drain) now returns to the
worker loop between batches when its budget expires. With
[reorder enabled](ARCHITECTURE.md#long-commands), the balancer checks for held
work before it pauses dispatch. The other two fixes recover the BITCOUNT
loop speed and [MSET reply batching](configuration.md#atomic-admission) seen
in 1.1.7.

## Measurements

The maintainer interleaved runs of the 1.2.1 release candidate and published
1.2 in one session on 16–17 December 2026. That candidate predates the
correction to producer order and batching after a completed scan. Results
below compare those builds unless a historical 1.1.7 value is identified.
Rates count requests per second.
The p50, p99 and p99.9 figures are latency percentiles.

### Service under continuous load

At full speed, 90% of requests were GETs and 10% were LPOS searches on
separate connections.

| Threads | Elements per list | GET p99 in 1.2 | GET p99 in 1.2.1 |
| ---: | ---: | ---: | ---: |
| 8 | 100,000 | 7.9 s in the one valid run | 0.73 s |
| 8 | 10,000 | 366 ms | 77 ms |
| 16 | 100,000 | 1.26 s, with runs up to 6.0 s | 0.63 s |

At 8 threads and 100,000 elements, 1.2 dropped 239 connections. In two of
three runs, requests were still waiting after 10 s. With 1.2.1 no connection
dropped and the least-served thread sent 16 times as many replies.

Ordinary GET:SET traffic at mixes of 1:1 and 9:1, pipeline depths 1 and 16
and 8 and 16 threads showed throughput changes from −1.4% to +0.9%. With
skewed keys at 64 cores (YCSB B, Zipf 1.2, eight runs each), the two changes
were +1.5% and −1.0%. Both sets of results were within measurement noise.

### Long reads with reorder enabled

With 16 threads and LPOS on separate connections searching 100,000-element
lists, the client offered a fixed rate in an open loop. Each rate had eight
runs per version.

| Offered requests/s | Runs with GET p99 ≥ 100 ms in 1.2 | Runs with GET p99 ≥ 100 ms in 1.2.1 |
| ---: | ---: | ---: |
| 80,000 | 1 of 8 | 0 of 8 |
| 100,000 | 6 of 8 | 0 of 8 |
| 130,000 | 2 of 8 | 0 of 8 |

GET p99 was 3 ms in all 24 runs on 1.2.1. On 1.2 a shard move paused
dispatch for about 250 ms while workers processed held LPOS commands in
13 of 24 runs. A pause during a run need not affect its 99th percentile.
At 80,000 requests/s, LPOS kept up in six of eight runs on 1.2.1 and four
of eight on 1.2.

At full speed with mixed pipelines, GET p99 fell 3% for 10,000 elements
and 8% for 100,000. Throughput rose 7–8% and GET p50 rose 10–15%.
With ordinary traffic and reorder enabled, throughput changed by −1.2%
to +0.1%.

### BITCOUNT

| Data | 1.2 | 1.2.1 |
| --- | ---: | ---: |
| One 256 KiB value | 40–41 µs | 31 µs |
| 16 GiB of 256 KiB values | 44 µs | 35 µs |

The single-value result matches 1.1.7 at 31 µs. In the release check with
BITCOUNT running on the owner thread and local reads disabled, the three
GET p99.9 changes against 1.2 were −3.6%, −3.4% and −16.5%.

### Pipelined MSET

Each MSET wrote eight keys at pipeline depth eight, with 32 threads,
`--read-local 1` and `--reorder 1`. One request is one MSET.

| Metric | 1.1.7 | 1.2 | 1.2.1 |
| --- | ---: | ---: | ---: |
| Million requests/s | 1.34 | 1.29–1.30 | 1.32–1.35 |
| Sends per command | 0.377 | 0.51 | 0.377 |
| MSET p99 | 11.9 ms | 7.7–7.9 ms | 8.8–9.6 ms |

Waiting for normal credits restored the 1.1.7 batching rate and raised
p99 relative to 1.2. The strict engine and an MSET at the end of the input
buffer remain eligible to borrow immediately.

## Known limitations

- The 1 ms drain budget is checked between batches. A single batch of slow
  commands can run past it, and one rotation can make several drain calls.
  There is no 1 ms bound on reply latency.
- With reorder enabled, held commands can still fall behind when long reads
  exceed capacity, even while short commands on other connections stay fast.
  A command that cannot yield runs to completion.
- The key balancer defers shard moves while any worker reports held reorder
  work. Sustained demand can delay rebalancing. Work arriving after the check
  can still prevent a move, and a running command can outlast the shared
  200 µs deadline.
- The extra wait for MSET batching raised p99 from 7.7–7.9 ms to 8.8–9.6 ms
  in the eight-key test. The 4 ms limit covers the wait before borrowing.
  An outstanding group, the hard credit limit or a snapshot barrier can
  still delay admission.

### Limitations carried over from 1.2

- In both engines, the observer's thread delivers RESP3 tracking invalidations,
  keyspace events and pub/sub pushes when it drains its inbox. A reply
  reflecting a later write can precede an earlier write's push. Redis appends
  pushes synchronously. An in-flight multi-key write can cause an extra
  tracking invalidation. Tracking invalidations are never dropped.
- In default mode, snapshot reads by other clients can miss an acknowledged
  write while another atomic commit is in flight.
- Default-mode DBSIZE and INFO keyspace counts are published per batch.
  Pipelining SET followed by DBSIZE can return the old count. With `atomic 1`
  a count can briefly include keys from an undecided write or a refused
  MSETNX. `DBSIZE NOW` is exact. Strict-mode DBSIZE and INFO keyspace counts
  describe one instant.
- PUBLISH waits for earlier commands on the connection. Later commands other
  than PUBLISH wait for it. Mixing writes and PUBLISH slows pipelines while
  subscribers exist. Consecutive publications to different channels can
  arrive in either order in default mode.
- Strict mode serializes writes on each connection, reducing overlap for
  writes to different shards and MSET pipelines. A write that creates
  versions waits for every older atomic commit to be decided before replying.
- Strict-mode KEYS walks the entire keyspace and holds writers on each shard
  it visits. While a reader waits for its shards, new atomic multi-key writes
  wait. In the [1.2 measurements](RELEASE-1.2.md#known-limitations) with
  4.2 million keys and 16 cores under a 32-key MGET:MSET load, KEYS took
  about 190 ms at the median and up to 256 ms. DBSIZE, INFO and INFO keyspace
  took 19–25 ms at the median and up to 38 ms.
- Strict-mode RANDOMKEY probes 64 random slots on a drawn shard at its read
  instant. After two misses or on an empty database it falls back to a
  keyspace walk like KEYS. See the [1.2 timings](RELEASE-1.2.md#known-limitations).
- Strict-mode MGET, EXISTS and TOUCH validate on the connection's IO thread.
  Reads of 16 or more keys spanning shards or running under client tracking
  hold one of eight read-cut slots shared with EXEC and other snapshot reads.
  When all eight are occupied, the next such read waits in arrival order.
- Recording commit order costs throughput with strict-mode AOF. The 1.2
  comparison at 16 cores, GET:SET 1:1, depth 16 and `appendfsync everysec`
  measured a 6–8% drop relative to omitting those records.
- With `appendfsync everysec` or `no`, default mode can acknowledge a write
  before writing its AOF record. A process crash alone can lose acknowledged
  writes. Strict mode writes the record before replying. Both engines wait
  for fsync under `appendfsync always`.
- After a crash, a default-mode AOF can restore a connection's later write
  without an earlier one. A strict-mode AOF restores a prefix of the commit
  order and can discard slightly more recent unacknowledged writes. See
  [persistence](configuration.md#persistence-databases-and-memory).
- Snapshot and AOF files require the original shard count. When upgrading
  from the default split placement in 1.1.7, pass the original count with
  `--shards` because fused placement can derive a different count.
- A batch publishes at most 1,024 keyspace events. INFO
  `notify_events_dropped` counts the excess.
- A 1.1.7 server refuses strict-mode AOF commit-order records. To downgrade,
  restart 1.2.1 with `--strict-order 0`, run `BGREWRITEAOF`, then start
  1.1.7. Both engines load default-mode and 1.1.7 files.
- With `atomic 1` in either engine, FLUSHALL, FLUSHDB and SWAPDB check a
  watched key's stored slot instead of its visible version. A pending
  creation can spuriously abort a transaction. A pending delete that is
  later cancelled can let it commit. This issue was identified by code
  review and has yet to be reproduced.
- A connection with no admitted group can borrow above a full atomic window.
  The total can reach twice the window size. INFO `atomic_window_over` counts
  excess admissions.
- The eight-core GET:SET 9:1 loopback result in 1.1.6 was 3.6% below 1.1.5
  because of group bookkeeping under writeback policy 2. Median latency rose
  and p99 fell about 2.5-fold. That historical comparison still stands.
- With epoll, one worker and depth-128 pipelines on locally owned keys, some
  connections can still go unserved for seconds. This also occurred in 1.1.6
  and 1.1.7 and is separate from capped pass traversal.
- The intermittent [CLIENT PAUSE race](KNOWN-ISSUE-client-pause.md) allows
  another connection's command to run after PAUSE replies OK. It was observed
  with epoll in the split test executable. Other configurations may also be
  affected.
- The [known limitations of 1.1.2](RELEASE-1.1.2.md#known-limitations) and
  the earlier limitations linked there still apply.

## Unchanged

The command set (`COMMAND COUNT` reports 245 names), ordinary replies,
session ordering, multi-key atomicity, persistence formats and configuration
defaults remain as in 1.2. `tomokv` runs fused workers with io_uring or
epoll. Split mode and FLIP remain in the `tomokv-split` test executable.
Atomic groups, key balancing and group reply batching remain enabled by
default. Strict order, local reads, reorder and client migration remain
off by default. Redis compatibility remains 7.4.10.
