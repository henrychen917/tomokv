# TomoKV 1.2

## What changes for a user

| Area | 1.2 | 1.1.7 |
| --- | --- | --- |
| Thread mode and executables | `tomokv` runs fused threads only: every thread handles both networking and execution (`1s`). Split mode (`2s`) and the FLIP role controller moved to the test executable `tomokv-split` (`make tomokv-split`; never installed). `tomokv` refuses `--thread-mode 2s`, `--flip-auto 1` and `--ratio` at boot with a message, and accepts `--thread-mode 1s` and `--flip-auto 0` as no-ops. The `FLIP` command replies `ERR FLIP is unavailable: ...`. | Split mode was the default; fused mode, `--ratio` and FLIP were available. |
| Local hash reads | `--read-local 1` also serves HGET, HMGET, HGETALL, HKEYS, HVALS, HEXISTS, HLEN and HSTRLEN from immutable views of small hashes: up to 128 fields and a 4 KiB cached image, including metadata and encoding. Hashes with field-expiry state and other ineligible reads use the owner. 256 cache slots per shard. | Local GET/MGET; hash reads use their owner. |
| Default session order | Across the whole server, commands on the same key keep their order and a connection always reads its own writes unless another client changes that key. Pipelined commands on different keys may take effect out of order, as in Dragonfly; Redis preserves connection order. Replies stay in request order. | Different-key writes could already become visible out of order; local reads had a connection-wide fence. |
| Whole-keyspace and session commands | DBSIZE, KEYS, SCAN, FLUSH*, SWAPDB, SELECT, MULTI/EXEC, PUBLISH, WAIT, zero-key scripts and other broad commands keep their place. PUBLISH waits for earlier commands and holds later non-publication commands; consecutive publications can still deliver to different channels in either order. | PUBLISH did not guarantee delivery after the connection's preceding writes. |
| Strict session order | Boot-only `--strict-order 1` selects the strict engine, which is linked into `tomokv` and chosen once at startup; it needs `/proc` mounted and `--atomic 1`. Each connection's writes take effect for every client in the order sent, and a write's reply means every client can see the write. Multi-key reads such as MGET observe one instant: they validate optimistically and, after repeated failed checks, read under read claims. Pipelined reads of different keys stay unordered. Default `0`. | No corresponding option. |
| Strict-mode AOF | Each AOF write records its place in the commit order. After a crash, recovery restores a prefix of that order. Under `appendfsync everysec` and `no` a strict-mode write replies only after its AOF record is written. 1.1.7 refuses such a file: see the downgrade note below. Default-mode AOF files are written, and default-mode writes acknowledged, as before. | — |
| Atomicity | With `--atomic 1` (the default), multi-key commands are atomic. Separate commands remain separate observations. | Same atomicity contract. |
| INFO | New INFO stats fields `atomic_window_over` and `io_capacity_waits`. With `read-local 1`, INFO stats adds the `read_local_hash_*` and `read_local_order_key_*` counters. In strict mode INFO server adds `tomokv_engine:strict`, `strict_order:1` and the `strict_*` counters. The 25 split-mode and FLIP fields (the FLIP maneuver counters, the `lb_flip_*` spreads and the split-drain fields) are gone from `tomokv`; the fused FLIP witnesses (`flip_auto:0`, `flip_available:0`, `flip_unavailable_reason:threads_are_fused`) remain. See [info.md](info.md). | — |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.2-cpp`. `redis_version` remains `7.4.10`. | `1.1.7-cpp`. |

Upgrading from 1.1.7: 1.2 does not start with `thread-mode 2s`, `ratio` or
`flip-auto 1`, so remove them from command lines and configuration files. A
server started without `thread-mode` ran split mode in 1.1.7 and runs fused mode
in 1.2, with every CPU of the process affinity mask as a fused thread (restrict
it with `taskset` or `--place`). With the default `shards -1`, the derived shard
count (eight per executor, at most 256) can therefore change, and snapshot and
AOF files load only with the shard count they were written with (`snapshot shard
count does not match --shards`). Pass that count explicitly, for example the
`shards` value from the 1.1.7 server's INFO.

Why: small hash reads can use the same immutable local-read mechanism as strings,
avoiding an owner hand-off. Key-conflict ordering allows independent commands
to proceed while retaining read-your-own-writes and per-command atomicity.
Applications that need a connection's writes to become visible in the order
they were sent can opt into strict mode; it orders writes by visibility and
leaves reads relaxed.

See [session ordering](configuration.md#session-ordering),
[strict order](ARCHITECTURE.md#strict-order) and
[local reads](ARCHITECTURE.md#local-reads). `read-local 0` allocates no lane or
hash-view state. Neither `read-local` nor `strict-order` can be changed at runtime.

### Fixed in 1.2

These defects were found and reproduced during 1.2 validation; each fix ships
with a test that fails without it. The receive and admission code the first two
fixes change is the same in 1.1.7, where they were not measured.

| Defect | Affected | Fix |
| --- | --- | --- |
| An io_uring connection with input waiting could go unread for seconds. After its multishot receive ended for lack of a provided buffer (ENOBUFS), each re-arm could lose the shared buffer ring to other connections, pass after pass. | Both engines, `net-io uring` | After such an end, one plain receive into the connection's own read buffer, then multishot again (see [receive ring](configuration.md#receive-ring)). |
| Whole-pipeline multi-key bursts (for example pipelines of 32 MSET frames) could stall a connection for 1 to 10 s. A frame refused for a full atomic window or a full owner inbox was retried only at the connection's next visit, after other connections' fresh frames had taken the freed capacity. | Both engines, io_uring and epoll, `atomic 0` and `1` | Refused connections wait in an oldest-first queue per IO thread that is retried before new input. A connection with no admitted atomic group is admitted above a full window; the overshoot is at most the window size. INFO `io_capacity_waits` and `atomic_window_over` count both paths (see [atomic admission](configuration.md#atomic-admission)). |
| SCAN and MEMORY USAGE could show a key of an atomic write that GET could not see yet, or hide a pending delete. | Both engines, `atomic 1` | Both read the version visible at the command's cut. |
| Client tracking could miss an invalidation after an EXEC. | Both engines | A read near a pending version is never certified for tracking: an extra invalidation is possible, a missed one is not. |
| FLUSHALL and FLUSHDB could wait for seconds under a sustained multi-key write load (up to 18.6 s with 256 connections pipelining MGET:MSET): undecided atomic groups kept refusing them while new groups were admitted. | Both engines, `atomic 1` | A refused flush holds new atomic groups back until it completes; admitted groups decide, then the flush runs. Under the same load the flushes replied within 60 ms. |
| A read cut whose instant moved up after it was registered (for example the read cut of a RANDOMKEY attempt or of a single-shard read-only EXEC) left its IO thread's cleanup floor pinned until an unrelated recount. Measured in strict mode: the floor stayed 25–50 ms behind for most of a run, owners accumulated pending atomic records and cleaned them up together in 2–8 ms bursts, and reads behind such a burst waited (strict RANDOMKEY replies of 5–13 ms). | Both engines (in default mode only in rarer cases, for example a non-atomic pop's retry; targeted reproductions showed no measurable delay there) | Each registered cut is removed under the floor it was counted with. |
| In default mode, a standalone RANDOMKEY on a shard holding version records walked the shard 256 slots per owner pass: about 20 ms per RANDOMKEY, and two RANDOMKEY connections cut a multi-key load from 277K to about 50K requests per second. | Default engine, `atomic 1` | RANDOMKEY first probes up to 64 random slots of the drawn shard at its read cut in one owner pass; only a miss falls back to the walk. Under the same load its replies took 0.8 ms at the median and 1.8 ms at the 99th percentile. |
| In strict mode, an EXEC containing RANDOMKEY or PFCOUNT kept those commands' read cuts in its own pool, whose minimum overwrote the IO thread's published cleanup floor (last writer wins). That could lift the floor above the cut of a read running under read claims on the same IO thread, and owner cleanup could then remove a version that read still needed: a torn multi-key read. Found by code review and reproduced with forced owner schedules; not observed in the live tests. | Strict engine | The IO thread publishes the minimum over all its pools; an EXEC that registers its own read cut releases its children's earlier cuts. |

## Measurements

Supplied by the maintainer on the reference AMD EPYC 9754 machine: loopback,
medians of interleaved runs. Rates are million requests per second (M/s); in
multi-key cells a request is one MGET or MSET command. `d` means pipeline depth
and `K` the number of keys per multi-key command. These loopback results do not
measure the NIC send path. A dagger (†) marks a median whose repeated runs
differ by 5% or more; a run spread is (fastest − slowest) / median.

The first two checks below compared intermediate builds and are final for what
they compare. The other measurements used the release build: the 1.2 source
built as `make` builds it, with both engines linked. That build differs from
this release's source only at nine strict-engine assertion sites, which this
release converts to the stable-id assertion macro (same checks, same failure
behavior). In those runs, and in the Dragonfly runs below, the server was
pinned to the first 8, 16, 32 or 64 cores (CPUs 0–7, 0–15, 0–31 or 0–63) and
memtier_benchmark clients ran on 128 other logical CPUs, over 4,194,304 keys
with 256-byte values: 5 seconds of warm-up, then 15 seconds measured.
Single-key cells used 1,024 connections; multi-key cells used 256 connections
and `--atomic 1`. All other settings were defaults (`read-local 0`).

### One executable: strict-off parity

Measured on 10 December 2026, 16 and 64 server cores, 4 runs per arm, comparing
a default build without the strict engine linked in (two separate executables)
with the single executable in default mode:

| Cell | Separate executables, M/s | One executable, M/s | Change | Instructions per request |
| --- | ---: | ---: | ---: | ---: |
| 16 cores, GET d1 | 1.706 | 1.701 | −0.25% | 23,477 → 23,477 |
| 16 cores, MGET:MSET 1:1, K=8, d8 | 0.795 | 0.769 | −0.41% (confirmation; see below) | 47,922 → 46,239 |
| 16 cores, SET d32 | 11.885 | 11.895 | +0.08% | 3,147 → 3,231 |
| 16 cores, GET:SET 1:1 d32 | 9.630 | 9.594 | −0.38% | 4,389 → 4,352 |
| 16 cores, GET:SET 9:1 d16 | 10.067 | 10.090 | +0.23% | 3,335 → 3,335 |
| 64 cores, GET d1 | 3.747 | 3.756 | +0.24% | 24,171 → 24,307 |
| 64 cores, MGET:MSET 1:1, K=8, d8 | 1.589 | 1.600 | +0.70% | 49,967 → 49,715 |
| 64 cores, SET d32 | 15.620 | 15.895 | +1.76% | 4,707 → 4,475 |
| 64 cores, GET:SET 1:1 d32 | 16.253 | 16.302 | +0.30% | 4,795 → 4,665 |
| 64 cores, GET:SET 9:1 d16 | 15.279 | 15.526 | +1.62% | 4,311 → 4,143 |

The 16-core MGET:MSET rates are from the first pass, which drifted upward
through the session whichever executable ran (−3.26%); a confirmation with 8
runs per arm gave −0.41% on the median, inside the cell's 2–3% run spread.
Where the server is saturated, instructions per request match exactly; the
64-core and multi-key cells differ only through idle polling, which also counts
as instructions. In default mode the strict engine starts no thread and
allocates nothing.

### Split mode moved out: default server against 1.1.7

Measured on 11 December 2026, 256 connections, 4 runs each, public 1.1.7 against
the build with split mode and FLIP moved to `tomokv-split`. The bar was that no
cell may be slower than 1.1.7 by more than its own run spread (the allowed band).

| Cell | 1.1.7, M/s | After the move, M/s | Change (allowed band) | Instructions per request, 1.1.7 / after |
| --- | ---: | ---: | ---: | ---: |
| 16 cores, GET d1 | 1.716 | 1.713 | −0.18% (−1.0%) | 23,437 / 23,454 |
| 16 cores, MGET:MSET 1:1, K=8, d8 | 0.824 † | 0.835 † | +1.26% (−8.8%) | 48,571 / 48,188 |
| 16 cores, SET d32 | 11.676 | 11.689 | +0.11% (−1.6%) | 3,244 / 3,144 |
| 16 cores, GET:SET 1:1 d32 | 9.566 | 9.517 | −0.51% (−1.0%) | 4,376 / 4,298 |
| 16 cores, GET:SET 9:1 d16 | 10.078 | 10.095 | +0.16% (−1.0%) | 3,303 / 3,311 |
| 64 cores, GET d1 | 3.799 | 3.815 | +0.43% (−2.3%) | 24,218 / 24,239 |
| 64 cores, MGET:MSET 1:1, K=8, d8 | 1.593 | 1.604 | +0.71% (−1.3%) | 49,840 / 49,048 |
| 64 cores, SET d32 | 15.709 | 15.877 | +1.07% (−1.0%) | 4,667 / 4,674 |
| 64 cores, GET:SET 1:1 d32 | 16.218 | 16.303 | +0.53% (−1.7%) | 4,662 / 4,623 |
| 64 cores, GET:SET 9:1 d16 | 15.493 | 15.326 | −1.08% (−1.4%) | 3,930 / 4,120 |

All ten cells pass. This check predates the fixes listed above, which also
change default-engine code; the comparison on the release build follows.

### Default mode against 1.1.7 on the release build

Measured on 11 and 12 December 2026: public 1.1.7 against the 1.2 release build
in default mode, 4 runs per arm in mirrored order unless stated. The bar was the
same as above: no cell slower than 1.1.7 beyond its allowed band, the larger of
1.0% and half the larger run spread of the two arms.

| Cell | 1.1.7, M/s | 1.2, M/s | Change (allowed band) | Run spread, 1.1.7 / 1.2 | Instructions per request, 1.1.7 / 1.2 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 16 cores, GET d1 | 1.691 | 1.695 | +0.26% (−1.6%) | 3.2% / 1.8% | 23,449 / 23,451 |
| 16 cores, SET d32 | 11.770 | 11.671 | −0.84% (−1.3%) | 1.7% / 2.6% | 3,142 / 3,223 |
| 16 cores, GET:SET 1:1 d32 | 9.619 | 9.688 | +0.72% (−1.0%) | 1.5% / 1.2% | 4,348 / 4,495 |
| 16 cores, GET:SET 9:1 d16 | 10.116 | 10.132 | +0.15% (−1.0%) | 0.3% / 0.3% | 3,303 / 3,309 |
| 16 cores, MGET:MSET 1:1, K=8, d8 | 0.818 † | 0.819 † | +0.11% (−7.7%) | 15.4% / 11.0% | 47,835 / 48,100 |
| 16 cores, MGET:MSET 1:1, K=32, d32 | 0.190 † | 0.190 † | −0.33% (−3.0%) | 6.0% / 5.0% | 145,604 / 145,671 |
| 64 cores, GET d1 | 3.840 | 3.798 | −1.10% (−2.0%) | 4.0% / 4.0% | 24,102 / 24,153 |
| 64 cores, SET d32 | 15.731 | 15.647 | −0.54% (−1.6%) | 3.2% / 2.4% | 4,699 / 4,293 |
| 64 cores, GET:SET 1:1 d32 | 16.416 | 16.178 | −1.45% (−1.6%) | 2.9% / 3.2% | 4,634 / 4,736 |
| 64 cores, GET:SET 9:1 d16 | 15.412 | 15.467 | +0.36% (−1.7%) | 3.4% / 1.5% | 4,136 / 3,963 |
| 64 cores, MGET:MSET 1:1, K=8, d8 (8 runs per arm) | 1.588 | 1.577 | −0.71% (−1.7%) | 2.8% / 3.3% | 49,393 / 49,617 |
| 64 cores, MGET:MSET 1:1, K=32, d8 | 0.389 | 0.395 | +1.44% (−1.1%) | 2.3% / 1.8% | 176,191 / 175,530 |

All twelve cells pass. In the first pass, with 4 runs per arm, the 64-core
MGET:MSET cell with K=8 measured 1.543 M/s on 1.2 against 1.593 M/s on 1.1.7
(−3.14%, band −1.8%); the confirmation with 8 runs per arm on 12 December, shown
in the table, measured −0.71% inside its −1.7% band.

Keyless commands and PUBLISH were not measured again on the release build. On
an earlier 1.2 development build (8 December, 16 cores, depth 16), a pipeline
alternating SET and PUBLISH with a subscriber connected fell from 8.15 M/s on
1.1.7 to 1.74 M/s, because PUBLISH now waits for the connection's earlier
writes; PING, unmixed PUBLISH and MULTI; SET; EXEC were unchanged there.

### Strict mode

Single-key workloads, measured on 12 December 2026 on the release build: strict
mode (`--strict-order 1`) against default mode, 4 runs per arm in mirrored order
(strict, default, default, strict), depth 16, 1,024 connections.

| Cell | Default mode, M/s | Strict mode, M/s | Strict vs default | Run spread, default / strict |
| --- | ---: | ---: | ---: | ---: |
| 16 cores, GET d16 | 7.198 | 6.848 | −4.86% | 1.0% / 1.4% |
| 16 cores, SET d16 | 10.746 | 4.861 | −54.77% | 1.4% / 0.1% |
| 16 cores, GET:SET 1:1 d16 | 10.368 | 7.430 | −28.33% | 1.0% / 0.1% |
| 16 cores, GET:SET 9:1 d16 | 10.137 | 8.997 | −11.25% | 0.0% / 0.1% |
| 64 cores, GET d16 | 15.404 | 14.523 | −5.72% | 0.2% / 1.1% |
| 64 cores, SET d16 | 14.934 | 11.438 | −23.41% | 1.2% / 2.7% |
| 64 cores, GET:SET 1:1 d16 | 15.193 | 13.167 | −13.34% | 0.0% / 1.2% |
| 64 cores, GET:SET 9:1 d16 | 15.363 | 14.049 | −8.56% | 1.4% / 2.2% |

Pipelined GETs cost strict mode 5–6%. The cost grows with the share of writes,
to 55% for SET at 16 cores and 23% at 64 cores: in strict mode a connection's
pipelined writes take effect one after another (see the known limitations).

Multi-key workloads against Dragonfly, measured on 11 December 2026 on the
release build: strict mode on the paper's multi-key matrix (8, 16, 32 and 64
server cores; depth 1, 8 and 32; K=8 and K=32; MGET:MSET 1:1 and 9:1), 3 runs
per cell, against Dragonfly 2.1 on the same cells with the same clients,
measured on 6 December 2026 (3 runs per cell, not interleaved with these runs).

| Server cores | Depth | K | 1:1 strict, M/s | 1:1 Dragonfly, M/s | 1:1 strict vs Dragonfly | 9:1 strict, M/s | 9:1 Dragonfly, M/s | 9:1 strict vs Dragonfly |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 8 | 1 | 8 | 0.513 † | 0.364 | +40.86% | 0.561 † | 0.388 | +44.52% |
| 8 | 1 | 32 | 0.220 † | 0.148 | +48.16% | 0.230 | 0.164 | +40.68% |
| 8 | 8 | 8 | 0.540 † | 0.467 | +15.65% | 0.739 | 0.503 | +46.83% |
| 8 | 8 | 32 | 0.187 | 0.141 | +32.64% | 0.218 | 0.135 | +61.72% |
| 8 | 32 | 8 | 0.531 | 0.454 | +16.88% | 0.623 | 0.476 | +30.88% |
| 8 | 32 | 32 | 0.144 | 0.122 | +18.14% | 0.191 | 0.122 | +55.87% |
| 16 | 1 | 8 | 0.712 | 0.536 | +33.00% | 0.765 | 0.548 | +39.70% |
| 16 | 1 | 32 | 0.300 | 0.223 | +34.42% | 0.308 | 0.232 | +32.52% |
| 16 | 8 | 8 | 0.786 | 0.657 | +19.57% | 1.073 | 0.674 | +59.16% |
| 16 | 8 | 32 | 0.254 | 0.204 | +24.40% | 0.299 | 0.204 | +46.46% |
| 16 | 32 | 8 | 0.765 † | 0.647 | +18.29% | 0.926 | 0.669 | +38.43% |
| 16 | 32 | 32 | 0.168 | 0.170 | −1.13% | 0.273 | 0.173 | +58.22% |
| 32 | 1 | 8 | 1.169 | 0.883 | +32.34% | 1.259 | 0.932 | +35.04% |
| 32 | 1 | 32 | 0.436 † | 0.350 | +24.54% | 0.493 | 0.365 | +34.98% |
| 32 | 8 | 8 | 1.217 | 1.092 | +11.41% | 1.644 | 1.137 | +44.64% |
| 32 | 8 | 32 | 0.349 | 0.301 | +15.63% | 0.450 | 0.336 | +34.04% |
| 32 | 32 | 8 | 1.174 | 0.979 | +19.88% | 1.311 | 1.059 | +23.81% |
| 32 | 32 | 32 | 0.278 | 0.251 | +10.59% | 0.426 | 0.254 | +67.50% |
| 64 | 1 | 8 | 1.308 | 1.302 | +0.46% | 1.397 | 1.422 | −1.74% |
| 64 | 1 | 32 | 0.420 | 0.452 | −7.05% | 0.461 | 0.490 | −5.96% |
| 64 | 8 | 8 | 1.372 | 1.459 | −5.94% | 1.673 | 1.574 | +6.31% |
| 64 | 8 | 32 | 0.319 | 0.365 | −12.47% | 0.419 | 0.394 | +6.36% |
| 64 | 32 | 8 | 1.292 | 1.305 | −0.99% | 1.393 | 1.459 | −4.50% |
| 64 | 32 | 32 | 0.278 | 0.351 | −20.84% | 0.407 † | 0.365 | +11.66% |

Strict mode is at or above Dragonfly in 39 of the 48 cells. It is below in
eight of the twelve 64-core cells (−0.99% to −20.84%; the largest gaps are with
32 keys and MGET:MSET 1:1) and in one 16-core cell (depth 32, K=32, 1:1:
−1.13%). Dragonfly's run spreads were at most 2.7%; the seven strict cells
marked † spread 5% or more, at most 14.8%.

Order probes (how often a reader sees a pipelined writer's later write before
its earlier one) and YCSB with local hash reads were not measured on the release
build; the paper's later benchmark campaign covers them.

## Known limitations

- RESP3 tracking invalidations, keyspace events and pub/sub pushes are delivered
  when the observer's thread drains its inbox. In both modes, a reply reflecting
  a later write can arrive before an earlier write's push. Redis appends pushes
  synchronously. Tracking can send an extra invalidation while a multi-key
  write is in flight; it does not miss one.
- In default mode, an acknowledged write can remain invisible to other clients'
  snapshot reads for as long as another atomic commit is in flight.
- In default mode, plain DBSIZE and INFO keyspace counts are published per
  batch. Pipelined `SET newkey; DBSIZE` can return the old count even though
  DBSIZE keeps its place, and with `atomic 1` a count can briefly include keys
  of a multi-key write still in flight or of an MSETNX about to be refused.
  `DBSIZE NOW` is exact. In strict mode DBSIZE and INFO keyspace count at one
  instant.
- PUBLISH waits for the connection's earlier commands, and later non-publication
  commands wait for it. Pipelines mixing writes and PUBLISH run slower while
  subscribers exist. Consecutive PUBLISH commands can deliver to different
  channels in either order in default mode, as in 1.1.7.
- In strict mode a connection's writes take effect one after another: a write
  pipelined behind an unfinished write of its connection waits until that write
  is performed, so pipelined writes to different shards, and MSET pipelines,
  lose much of their overlap. A write that creates versions (an atomic group, or
  a write to a key that holds versions) replies only once every older atomic
  commit is decided. See the strict-mode measurements above.
- In strict mode KEYS walks the whole keyspace while holding each walked shard's
  writers, as Redis's KEYS holds its server. With 4.2 million keys on 16 server
  cores under a 32-key MGET:MSET load (256 connections, depth 8), its replies
  took about 190 ms at the median and at most 256 ms; DBSIZE, INFO and INFO
  keyspace took 19 to 25 ms at the median and at most 38 ms. While such a reader
  waits for its shards, new atomic multi-key writes wait.
- In strict mode RANDOMKEY probes 64 random slots of one drawn shard at its read
  instant; after two misses (a sparse keyspace) or on an empty database it walks
  the keyspace as KEYS does. Under the load above its replies took 0.5–0.9 ms at
  the median, 0.8–2.2 ms at the 99th percentile and at most 3.8 ms, at pipeline
  depths 1 and 8 (default mode: 0.7 ms, 1.8 ms and 3.3 ms).
- In strict mode an MGET, EXISTS or TOUCH validates its read on its
  connection's IO thread, and one of 16 or more keys that spans shards (or runs
  under client tracking) holds one of its IO thread's eight read-cut places,
  shared with EXEC and the other snapshot reads, until it completes: with all
  eight taken, the next such read waits, oldest first. Narrower reads take no
  place.
- Recording the commit order costs strict mode throughput when AOF is on. In an
  orientation measurement (16 server cores, loopback, GET:SET 1:1 d16,
  `appendfsync everysec`), throughput was 6–8% lower than without those records.
- In default mode with `appendfsync everysec` or `no`, a write's reply can leave
  before its AOF record is written (write(2)), so a process crash, not only an
  OS crash or power loss, can lose acknowledged writes; Redis writes the record
  before replying. Strict mode replies only after the record is written, so a
  process crash loses no acknowledged write there under any policy;
  `appendfsync always` waits for the fsync in both modes.
- After a crash, a default-mode AOF can restore a connection's later write
  without an earlier one. A strict-mode AOF restores a prefix of the commit
  order (no write without every write it followed on its connection or
  observed) and can discard slightly more of the newest unacknowledged writes
  (see
  [AOF after a crash in strict mode](configuration.md#persistence-databases-and-memory)).
- Snapshot and AOF files load only with the shard count they were written with;
  1.2 does not reshard them on load. A 1.1.7 server that ran split mode by
  default derives a different default shard count in 1.2: pass the old count
  with `--shards` (see the upgrade note above).
- Keyspace notifications: a command batch publishes at most 1,024 keyspace
  events; the rest are dropped and counted in INFO `notify_events_dropped`.
  Tracking invalidations are never dropped.
- A strict-mode (`strict-order 1`) AOF holds commit-order records that 1.1.7
  refuses (`invalid AOF GCMT record`). To downgrade, restart 1.2 with
  `--strict-order 0`, run `BGREWRITEAOF`, then start 1.1.7. Default-mode files
  and 1.1.7 files load in both modes.
- WATCH with FLUSHALL, FLUSHDB or SWAPDB, in both modes with `atomic 1` (found by
  code analysis, not reproduced): the flush or swap checks a watched key's stored slot, not its
  visible version. While an atomic write that creates the key is applied but
  not yet decided, it can abort the watching transaction although the key had
  no visible value; if a pending atomic delete of the key is later cancelled, it
  can miss the key and let the transaction commit.
- The atomic window (the limit on atomic groups in flight) can now be exceeded
  by up to its own size: a connection with no admitted group is admitted above a
  full window while that overshoot has room. INFO `atomic_window_over` counts
  those admissions.
- The 1.1.6 loopback comparison with eight cores and GET:SET 9:1 was 3.6% below
  1.1.5 because of policy 2's group bookkeeping. Its median rose while p99 fell
  by about 2.5 times. The measurements above do not replace that same-cell
  comparison against 1.1.5.
- With epoll, **one worker thread**, and very deep pipelines (128) on keys owned
  by that worker, some connections can remain unserved for seconds. This also
  occurs in 1.1.6 and 1.1.7, is separate from the capped-pass issue, and remains
  under investigation.
- The intermittent [CLIENT PAUSE race](KNOWN-ISSUE-client-pause.md), in which
  another connection's command can run after PAUSE replies OK, was observed in
  split mode with epoll. Split mode now exists only in the `tomokv-split` test
  executable; other configurations have not been shown to be immune.
- The [known limitations of 1.1.2](RELEASE-1.1.2.md#known-limitations) and the
  earlier limitations linked there still apply.

## Unchanged

Command names and ordinary reply formats, default-mode persistence files,
multi-key atomicity, per-connection reply order, group reply batching, NIC-core
placement and load-balancing defaults remain as in 1.1.7. `COMMAND COUNT` still
reports 245 names; `FLIP` remains registered and now replies with an error. Both
network engines remain available. Read-local remains off by default and fused
only; atomic multi-key execution remains on by default. The request cap retains
its automatic setting and fair capped traversal. `zc-min` remains 2,048 bytes
for owner-served GETs, with the 1,024-byte default multi-key gather threshold;
TLS and read-local replies copy. Redis protocol compatibility remains 7.4.10.
