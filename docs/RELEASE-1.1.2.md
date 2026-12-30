# TomoKV 1.1.2

These notes describe TomoKV 1.1.2 (`1.1.2-cpp`) as released. It turns atomic
mode on by default and fixes three defects. Everything else is as described in
the [1.1.1 release notes](RELEASE-1.1.1.md) and the [1.1 release notes](RELEASE-1.1.md).

## What changes for a user

| Area | 1.1.2 behavior | Option for 1.1.1 behavior |
| --- | --- | --- |
| Atomic mode | On by default (`atomic 1`). Ordinary multi-key writes (MSET, MSETNX, DEL, UNLINK spanning shards) publish one group decision, so a reader sees all of such a write or none of it, and MGET, EXISTS and TOUCH read one committed snapshot. | `atomic 0` restores the 1.1.1 behavior and its documented relaxation: ordinary multi-shard mutations can expose intermediate states, and an MSET racing a claim-first script is not a grouped write. Set it on the command line (`--atomic 0`), in the configuration file (`atomic 0`), or at run time with `CONFIG SET atomic 0`. |
| Multi-key throughput | Grouping costs throughput on multi-key commands, most with pipelined commands of few keys; see [Measurements](#measurements). Single-key commands are unchanged. | `atomic 0` |
| Explicit settings | A server started with an explicit `atomic 0` or `atomic 1` behaves as 1.1.1 did with that setting, apart from the three fixes below. | — |
| EXEC and scripts | Unchanged: EXEC and writing cross-shard scripts use their own group admission at both settings. | — |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.1.2-cpp`. `redis_version` is unchanged. | — |

Why: with the new default, a reader never observes part of an ordinary
multi-key write unless the operator chooses the relaxation. The option grammar
and the three fixes are in
[configuration.md](configuration.md#atomic-mode-on-by-default-in-112).

## Fixed in 1.1.2

- **Stall under local reads with atomic multi-key writes.** With
  `--read-local 1` and atomic multi-key writes, the server could stall: when
  the local lane handed a multi-key read to the key workers while the thread's
  window of read snapshots was full, the read took a place in a wait queue
  that was released only when its connection sent another command, and every
  later request on that thread that needed a snapshot waited behind it. Such a
  hand-over no longer joins that queue.
- **Program order of one connection's reads with local reads on.** A later
  read could be served before an earlier read of the same connection that left
  the local lane (for example a read routed to the key's worker, or a read of a
  key the connection had just written). One connection's reads now take effect
  in program order. See [Known limitations](#known-limitations), item 3, for
  what this costs such pipelines.
- **Single-shard MSET with large values at `atomic 0`.** Local readers could
  observe a single-shard MSET whose values are too large for the IO thread to
  prepare in advance (the size is given in
  [configuration.md](configuration.md#atomic-mode-on-by-default-in-112)) half
  applied. They now see it all or nothing.

## Unchanged

Commands, replies, persistence files, the other defaults and every other
setting are as in 1.1.1. The [known limitations of 1.1](RELEASE-1.1.md#known-limitations)
still apply. Two more that exist since 1.0 are documented below for the first
time, because the new default puts ordinary multi-key writes on the path the
second one concerns.

## Measurements

Measured on the reference machine (AMD EPYC 9754) on the released 1.1.2 binary.

**Single-key commands** are unchanged against 1.1.1: fifteen cells (GET, SET,
GET:SET 9:1 and 1:1; pipelines 1 to 32; local reads off and on; 32 server
cores, fused mode; seven over the network, eight over loopback) are within 2%
of 1.1.1 (from 0.9% lower to 1.8% higher).

**The cost of the new default for multi-key commands.** MGET:MSET mixes, K keys
per command, 256-byte values, uniform keys from 4,194,304, 256 connections, 32
server cores, fused mode, loopback. Thousand commands per second, `atomic 1`
(the new default) against `atomic 0`:

| Mix | K | Pipeline | `atomic 1` | `atomic 0` |
| --- | --- | --- | --- | --- |
| MGET:MSET 9:1 | 2 | 1 | 2,464 | 2,520 |
| MGET:MSET 9:1 | 2 | 8 | 2,560 | 5,215 |
| MGET:MSET 9:1 | 8 | 1 | 1,437 | 1,500 |
| MGET:MSET 9:1 | 8 | 8 | 1,463 | 2,137 |
| MGET:MSET 9:1 | 32 | 1 | 538 | 566 |
| MGET:MSET 9:1 | 32 | 8 | 523 | 471 |
| MGET:MSET 1:1 | 2 | 1 | 2,159 | 2,546 |
| MGET:MSET 1:1 | 2 | 8 | 2,911 | 5,321 |
| MGET:MSET 1:1 | 8 | 1 | 1,329 | 1,478 |
| MGET:MSET 1:1 | 8 | 8 | 1,492 | 2,089 |
| MGET:MSET 1:1 | 32 | 1 | 493 | 559 |
| MGET:MSET 1:1 | 32 | 8 | 425 | 516 |

At pipeline 1 atomicity costs 2 to 15%. With pipelines of 8 it costs up to half
the rate for two-key commands and about 30% for eight-key commands. With 32 keys
the two settings are within 20% of each other in either direction.

Across server cores (two-key commands, MGET:MSET 1:1, pipeline 8, otherwise the
same conditions), thousand commands per second:

| Server cores | 4 | 8 | 16 | 32 | 64 |
| --- | --- | --- | --- | --- | --- |
| `atomic 1` | 563 | 1,124 | 1,680 | 2,911 | 3,931 |
| `atomic 0` | 1,315 | 2,450 | 3,258 | 5,321 | 5,530 |

`atomic 1` keeps scaling to 64 cores; the gap narrows from 2.3 times at 4 cores
to 1.4 times at 64.

**Correctness evidence** on the 1.1.2 binary with `atomic 1`: session and
atomic-visibility checkers ran 54 thirty-second windows over fused mode (local
reads and reorder scheduling in all four combinations), split mode and one epoll
configuration: 6.25 billion checks, no violation. 76.4 million MGET replies were
checked against concurrent MSET and EXEC writers, none mixed. The same checker
at `atomic 0` reports 12 to 17% of MGET replies against MSET writers as mixed,
which is the documented relaxation of that setting.

## Known limitations

The first two limitations exist since 1.0. None of the four loses or corrupts
data, and every accepted request is answered.

1. **Connection starvation under saturation.** When a thread runs out of
   internal capacity under a saturating pipelined load, it retries its
   connections in a fixed order, so connections late in that order can wait for
   seconds, or for as long as the load lasts. Measured cases: one fused thread
   with 64 or more connections sending pipelines of 128 SETs or multi-key
   writes; with local reads on (`read-local 1`, off by default), one or two
   fused threads with 256 or more connections sending pipelines of 16 in a
   GET:SET 1:1 mix, where requests waited more than 10 seconds. With 8 threads
   and SET alone the longest wait measured was under 300 ms up to 2,048
   connections with pipelines of 128 (with 32 threads, under 150 ms up to 4,096
   connections). Advice: give the server more than two threads for hundreds of
   pipelining connections, or keep local reads off on one or two threads.
2. **Split mode with few executors and concentrated atomic multi-key writes.**
   With 6 IO threads and 2 executor threads, MGET and atomic MSET over 16 hot
   groups of 8 keys that span shards, 256 connections with pipelines of 128,
   the server answers about 3,100 commands per second (584 thousand with 4 IO
   and 4 executor threads on the same load; 1.6 million at `atomic 0`). Every
   request is answered; the executors' time goes to bookkeeping of pending
   atomic entries. The default split is even (as many executor threads as IO
   threads); the 3,100 figure needs an explicit `ratio` with few executors.
   Because `atomic 1` is now the default, ordinary multi-key writes take the
   grouped path unless `atomic 0` is set. Advice: more executor threads, fused
   mode, or `atomic 0` for such a load.
3. **Pipelines that mix local and worker reads get no benefit from local reads.**
   With local reads on, a pipeline that contains a read which must go to the
   key's worker (a long command such as LPOS, or a read of a key the same
   connection has just written) now sends that connection's other pending local
   reads to the worker too, in program order: that is the read-order fix above.
   Such pipelines get no benefit from local reads in 1.1.2. Pipelines of plain
   GETs, and connections whose long commands come from other connections, are
   unaffected.
4. **`CLIENT PAUSE WRITE` and PUBLISH in split mode.** A PUBLISH sent on
   another connection while `CLIENT PAUSE WRITE` was in force was observed to
   execute instead of waiting for the pause to end, in 2 of 70 runs of a
   targeted test (split mode, epoll). Another paused command in the same runs
   was held as expected. The behavior predates 1.1.2; its cause has not been
   established.

## Upgrade notes

1. 1.1.2 reads the same snapshot/AOF files and configuration as 1.1.1; replace
   the binary and restart. The upgrade notes of [1.1.1](RELEASE-1.1.1.md#upgrade-notes)
   and [1.1](RELEASE-1.1.md#upgrade-notes) still apply when coming from older
   releases.
2. A configuration that does not set `atomic` now runs with `atomic 1`. To keep
   1.1.1's behavior, add `atomic 0` to the configuration file or start with
   `--atomic 0`; `CONFIG SET atomic 0` also switches a running server.
3. Workloads dominated by pipelined MGET/MSET with few keys per command run
   slower at the new default (see [Measurements](#measurements)). If the
   all-or-nothing guarantee is not needed, `atomic 0` restores the 1.1.1 rate.
4. Split-mode deployments with few executor threads that send concentrated
   multi-key writes should read [Known limitations](#known-limitations), item 2,
   before upgrading.
5. Tools that read INFO see two more local-read counters beside the other
   `read_local_*` fields: `read_local_fallback_order_fence` and
   `read_local_order_fence_opens`.
