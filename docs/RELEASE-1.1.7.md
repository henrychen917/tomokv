# TomoKV 1.1.7

## What changes for a user

| Area | 1.1.7 | 1.1.6 |
| --- | --- | --- |
| Busy connections under the io_uring request cap | Each capped pass starts after the last connection it served. Busy connections eligible to dispatch receive service in turn within a bounded number of passes. The automatic cap and fixed positive caps use the same rule. | The same few connections could repeatedly go first while others waited much longer. |
| Zero-copy GET replies | `zc-min` defaults to `2048` bytes. Owner-served GETs of 2 KiB or more can borrow their values; 1 KiB GETs still copy. | Default `8192` bytes. |
| Multi-key, TLS and read-local replies | The default scatter-gather threshold remains 1,024 bytes. TLS and read-local replies continue to copy. | Same behavior. |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.1.7-cpp`. `redis_version` remains `7.4.10`. | `1.1.6-cpp`. |

Why: under overload, 1.1.6 served the same few connections first. Their data
stayed in cache, raising throughput while other connections could wait seconds.
1.1.7 serves every eligible busy connection in turn, bringing the measured tail
latency into line with epoll at a throughput cost. Backpressure and ordering
barriers still have to clear before a connection can dispatch. Lowering the GET
borrow threshold avoids copying larger values where the measurements support
it; the 1 KiB GET result keeps that size below the new threshold.

See [configuration](configuration.md#request-budget) for the request cap and
[zero-copy behavior](configuration.md#config-and-limits-of-this-reference) for `zc-min`.
The option remains live, and `0` disables borrowing.

## Measurements

Fairness comparison supplied by the maintainer on 5 December 2026, on the
reference AMD EPYC 9754 machine: network traffic, GET:SET 1:1, 1,024
connections and 256-byte values unless stated, closed loop, three runs.
Throughput is in million requests per second; latency is in milliseconds.
These compare 1.1.6 with the fairness fix and do not measure the new default
borrow threshold: 256-byte values never borrow at either GET threshold.

| Cell | Throughput, 1.1.6 → fixed | Change | p99, 1.1.6 → fixed | Worst request, 1.1.6 → fixed |
| --- | --- | --- | --- | --- |
| 16 cores, pipeline 16, 1,024 connections | 10.60 → 10.19 | −3.9% | 16.9 → 2.9 | 238 → 5.8 |
| 16 cores, pipeline 16, 4,096 connections | 9.75 → 8.16 | −16% | 173 → 14.0 | 1,335 → 40 |
| 8 cores, GET, pipeline 32 | 7.40 → 6.77 | −8.5% | 74 → 8.0 | 502 → 17 |
| 16 cores, pipeline 16, 256 connections; cap never engages | 10.16 → 10.13 | Unchanged within the comparison | — | — |

Epoll was unchanged in the maintainer's comparison. These are measured cells,
not a claim that every uncapped workload has identical performance.

The zero-copy comparison was measured separately on **1.1.6**, using explicit
`--zc-min 1024` versus `--zc-min 0`: loopback, 16 server cores, pipeline 16,
1,024 connections, one million keys, three runs. The percentages are throughput
changes with borrowing enabled. They explain the default choice; they are not
an end-to-end 1.1.7 comparison.

| Value size | GET | GET:SET 1:1 |
| --- | --- | --- |
| 1 KiB | −18% | +13% |
| 2 KiB | +51% | +30% |
| 4 KiB | +141% | +46% |
| 8 KiB | +157% | +48% |
| 16 KiB | +138% | +53% |

The new 2 KiB default leaves 1 KiB GETs on the copy path. Scatter gather uses
`min(zc-min, ValueSlot::kInline)`, where the inline size is 1,024 bytes, so its
default threshold is unchanged.

## Known limitations

- Split mode's automatic thread-ratio controller (`FLIP auto`) remains a
  feature in progress. A BITCOUNT-heavy ramp can settle at 1 IO thread and
  7 executor threads. Static splits and fused mode are unaffected. Automatic
  control is off by default (`flip-auto 0`); split (`thread-mode 2s`) remains
  the default mode.
- The 1.1.6 loopback comparison with 8 cores and GET:SET 9:1 was 3.6% below
  1.1.5 because of policy 2's group bookkeeping. Its median rose while p99
  fell by about 2.5 times. That comparison has not been replaced by a 1.1.7
  measurement of the same cell.
- The intermittent [CLIENT PAUSE race in split mode with epoll](KNOWN-ISSUE-client-pause.md)
  remains: another connection's command can run after PAUSE replies OK.
- With epoll, **one worker thread**, and very deep pipelines (128) on keys
  owned by that worker, some connections can remain unserved for seconds.
  This also occurs in 1.1.6, is separate from the capped-pass issue, and is
  under investigation.
- The [known limitations of 1.1.2](RELEASE-1.1.2.md#known-limitations) and the
  earlier limitations linked there still apply.

## Unchanged

Commands, reply formats, persistence files, multi-key atomicity, per-connection
reply order, group reply batching, NIC-core placement and load-balancing defaults
remain as in 1.1.6. Both fused and split modes and both network engines remain
available. The request cap still defaults to automatic: it engages at 256
requests per pass after a pass exceeds 512 and disengages after 32 low passes.
`zc-min` keeps its existing semantics; borrowed bytes count toward client output
limits, TLS never borrows, and read-local replies always copy.
