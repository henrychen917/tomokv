# TomoKV 1.1.5

These notes describe TomoKV 1.1.5 (`1.1.5-cpp`) as released. It changes how the
io_uring network engine sizes its receive buffers and how much work one event-loop
pass takes on. Everything else is as described in the
[1.1.4 release notes](RELEASE-1.1.4.md) and the earlier notes they link.

## What changes for a user

| Area | 1.1.5 behavior | 1.1.4 behavior |
| --- | --- | --- |
| Receive buffers with `net-io uring` (the default) | Every plain TCP connection keeps a multishot receive for all request sizes. Each IO thread starts with a ring of 64 provided buffers of 4 KiB (256 KiB, small enough to stay in the core's L2 cache) and grows it to 128 buffers while its connections exhaust it, shrinking back when they no longer do. | A ring of 512 buffers of 4 KiB per IO thread (2 MiB, larger than L2); connections switched to single-shot receives after a receive of 2 KiB or more. |
| Work per event-loop pass | Receive completions are always drained in full, but while passes are large (more than 512 parsed requests) a pass parses and dispatches at most 256 requests; the rest stays buffered for the next pass, in order. The cap disengages after 32 smaller passes. | Every pass parsed every buffered request. |
| Options | `--uring-recv-ring N` (`-1` automatic, the default; `0` the 1.1.4 receive; `N` a fixed ring of N buffers) and `--pass-requests N` (`-1` automatic, the default; `0` no cap; `N` a fixed cap). Both are boot-only. | — |
| Counters | INFO `stats` reports ring grows and shrinks, current ring size, capped passes, deferred requests and cap engagements per IO thread; the shutdown report adds the same. | — |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.1.5-cpp`. `redis_version` is unchanged. | — |

Why: at deep pipelines the io_uring loop handled many connections' requests in one
pass, and the working set of a large pass (parse buffers, hash-table entries,
values, reply buffers) no longer fit in the core's caches. A ring that stays in L2
cuts the DRAM fills of a SET request from 7.7 to 4.6, and bounded passes keep the
pass's working set in cache: about 11% more instructions per request but 16 to
25% fewer cycles.

## Measurements

Measured on the reference machine (AMD EPYC 9754, 128 cores) with the whole-pipeline
load generator: 1,024 connections, 256-byte values, fused mode, closed loop; 1.1.4
and 1.1.5 run twice each in mirrored order (A B B A) in every cell. Million requests
per second, mean of the two runs.

| Cell | 1.1.4 | 1.1.5 | Change |
| --- | --- | --- | --- |
| Loopback, 32 cores, GET, pipeline 32 | 15.60 | 18.56 | +19.0% |
| Loopback, 32 cores, GET:SET 1:1, pipeline 32 | 15.97 | 18.15 | +13.7% |
| Loopback, 32 cores, SET, pipeline 32 | 15.72 | 16.83 | +7.1% |
| Network, 8 cores, GET, pipeline 32 | 6.64 | 8.87 | +33.6% |
| Network, 32 cores, GET:SET 1:1, pipeline 16 | 12.89 | 13.49 | +4.7% |
| Network, 64 cores, GET:SET 1:1, pipeline 16 | 13.22 | 13.53 | +2.3% |
| Loopback, 64 cores, GET:SET 1:1, pipeline 16 | 15.26 | 15.42 | +1.1% |
| Network, 32 cores, GET, pipeline 1 | 3.54 | 3.59 | +1.4% |
| Network, 8 cores, GET, pipeline 1 | 1.61 | 1.62 | +0.4% |
| Loopback, 32 cores, GET, pipeline 1 | 3.47 | 3.58 | +3.1% |

No measured cell is slower than 1.1.4. Differences under about 2% are within
run-to-run noise (one 1.1.4 run of the last row read low). The epoll engine
(`net-io epoll`) does not use either mechanism and is unchanged.

## Unchanged

Commands, replies, persistence files and every other setting are as in 1.1.4.
The [known limitations of 1.1.2](RELEASE-1.1.2.md#known-limitations) still apply.
