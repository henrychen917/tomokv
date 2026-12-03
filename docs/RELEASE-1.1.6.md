# TomoKV 1.1.6

These notes describe TomoKV 1.1.6 (`1.1.6-cpp`) as released. It changes reply
batching and connection placement and reduces work per event-loop pass.
Everything else is as described in the [1.1.5 release notes](RELEASE-1.1.5.md)
and the earlier notes they link.

## What changes for a user

| Area | 1.1.6 behavior | 1.1.5 behavior |
| --- | --- | --- |
| Reply batching | `wb-policy 2` is the default: requests parsed together on a connection form a group. Complete groups are sent together; an unfinished heavy command, a busy owner or a byte threshold can release a partial group. Later input cannot extend an earlier group's hold. | `wb-policy 1`: composite completion/half-prefix batching. |
| NIC-core placement | `net-incoming-cpu 1` is the default: new TCP/TLS connections use the IO thread on the incoming packet CPU, then an IO sharing its L3, then kernel hash fallback. Requires pinning; bypasses accept balancing for TCP. | Plain TCP used least-loaded IO placement; TLS stayed on its accepting thread. |
| Client load balancing | `client-lb 0` by default. Set `1` to allow later connection migration; FLIP can still move clients. Key balancing stays on. | `client-lb 1` by default. |
| Request records | 64-byte-aligned, 384-byte records reduce cache-line sharing between threads. | 336-byte records. |
| Work per event-loop pass | Less empty-queue scanning, notification work and repeated write-back service for unchanged held connections. | More bookkeeping per pass, especially at larger thread counts. |
| Options and monitoring | New boot options `net-incoming-cpu`, `net-busy-poll-us` (default `0`), `net-prefer-busy-poll` (default `0`) and `wb-complete-wait-us` (default `-1`, auto). Policy 1 now uses `wb-small-pipe 64`; `wb-complete-visits` remains a legacy spelling for unbounded/auto waiting. INFO adds NAPI and group-batching counters. | `wb-small-pipe 16` and a visit-count completion bound; no NIC placement/polling options or group counters. |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.1.6-cpp`. `redis_version` remains `7.4.10`. | `1.1.5-cpp`. |

Why: batching replies around a bounded set of parsed requests reduces partial
sends without letting later arrivals prolong an earlier wait. Placing network
connections near incoming packets and reducing cache-line sharing and repeated
loop bookkeeping reduce cross-core work. The network measurements below improve
at every measured size; the read-heavy eight-core loopback cell shows the cost
of group bookkeeping.

See [configuration](configuration.md#reply-batching-in-116) for policies 0/1/2,
completion waiting, placement fallbacks and busy polling, and
[INFO fields](info.md#writeback) for monitoring. Busy polling is optional and off
by default; accepting its kernel configuration does not establish a benefit.

## Measurements

Final comparison on 3 December 2026 on the reference machine (AMD EPYC 9754,
128 cores), 1.1.5 versus this build in fused mode (`thread-mode 1s`): 1,024
connections, 256-byte values, closed loop, GET:SET 1:1 and pipeline 16 unless stated. Three alternated runs per arm.
Throughput is in million requests per second. These are measured cells, not
claims about all workloads.

| Cell | 1.1.5 | 1.1.6 | Change |
| --- | --- | --- | --- |
| Network, 8 cores | 6.05 | 6.97 | +15.3% |
| Network, 32 cores | 11.58 | 13.55 | +17.0% |
| Network, 64 cores | 11.01 | 13.39 | +21.6% |
| Network, 64 cores, pipeline 1 | 4.23 | 4.89 | +15.7%; p99 1,271 → 679 µs |
| Loopback, 32 cores | 15.44 | 15.94 | +3.2% |
| Loopback, 64 cores | 14.51 | 15.59 | +7.5% |
| Loopback, 8 cores, GET:SET 9:1 | 6.23 | 6.00 | −3.6%; median 879 → 1,959 µs, p99 38.7 → 15.3 ms |

A separate open-loop comparison holds offered load at 3 million requests/s:

| Cell | Latency percentile | 1.1.5 | 1.1.6 |
| --- | --- | --- | --- |
| Open loop, 16 cores, offered 3M requests/s | p50 | 1,164 µs | 378 µs |
| Open loop, 16 cores, offered 3M requests/s | p99 | 2,739 µs | 964 µs |

## Known limitations

- Split mode's automatic thread-ratio controller (`FLIP auto`) is a feature in
  progress. Under a BITCOUNT-heavy load ramp it can settle on an edge split
  of 1 IO thread and 7 executor threads. Static splits and fused mode are
  unaffected. Automatic control is off by default (`flip-auto 0`); the source
  still defaults to split mode (`thread-mode 2s`).
- On loopback with 8 cores and GET:SET 9:1, throughput is 3.6% below 1.1.5.
  Policy 2's group bookkeeping raises the median while tightening the latency
  distribution: p99 is about 2.5 times lower. The measured network cells are
  faster; the regression is retained explicitly rather than hidden by them.
- The intermittent [CLIENT PAUSE race in split mode with epoll](KNOWN-ISSUE-client-pause.md)
  remains: a command on another connection can run after PAUSE has replied OK.
- The [known limitations of 1.1.2](RELEASE-1.1.2.md#known-limitations) and the
  earlier limitations those notes link still apply.

## Unchanged

Commands, reply formats, persistence files, atomic mode (`atomic 1`), key load
balancing, the automatic io_uring receive ring and per-pass request budget are
as in 1.1.5. Both split and fused modes remain available. The settings above
change batching and placement, not per-connection reply order or multi-key
atomicity guarantees.
