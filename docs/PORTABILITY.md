# Running TomoKV on a different machine

Start with automatic placement and the default shard count. Check the startup line
beginning with `placement` and the `INFO` fields `fused_threads`, `pin_threads`,
`thread_cpus` and `shards`. On a shared host the list of CPUs describes the plan.
The kernel affinity of each worker shows where it can actually run.

The target is Linux on x86-64. A native build uses the build processor's instruction
set. Build for the CPUs that will run the program. If io_uring is unavailable at
startup the server can use epoll. Check `uring_boot_fallback` and `net_io`.

## How many workers start

The server reads the allowed CPUs, core siblings, cache sharing sets, CPU quotas
and memory ceilings. It considers separate cores before sibling threads. The
worker count is bounded by the eligible CPUs, the quota rounded up, 128 and the
[worker memory budget](../src/core/worker_budget.h). A fresh server chooses eight
shards per worker up to 256. A recovered server keeps the saved count.

The budget estimates the additional cost of workers against 1/32 of available
capacity at boot. The program image is extra. There is always at least one
worker. The estimate includes two touched channel pages per pair of workers, the
two io_uring requests, and an allowance for stacks, arenas and stores. Each worker
needs ring space for messages from every peer and three control entries. Only
the connection ring needs room for a pass of receives and sends. With local
reads, each worker also needs a reclamation queue and each shard a publication
filter. Their sizes come from the build. Each term stays flat or grows as the
worker count increases. The first count over budget therefore rules out all
larger counts, even with a fixed shard count. [Boot tests](../tests/v13_boot_unit.cc)
check every transition at the limit and one byte below it.

When a quota or the memory budget leaves some eligible CPUs without a worker,
automatic placement lets the kernel schedule workers anywhere in the mask.
In a test with four simultaneous servers and a quota of 1.5 CPUs per server,
both workers in each server could run on any of the eight allowed CPUs.
A separate test of the memory limit (C3 below) started 13 workers on a
simulated large host. The test maps those virtual CPUs to the real test mask.
The 128-worker limit alone does not imply sharing.
Other tenants can be invisible to the process. Use `--no-pin` for a shared mask
without such limits, or `--place` to specify the workers and CPUs explicitly.
Missing quota or memory information gives no additional bound.

## What changes with the workload

* The cost of recent commands determines when a long operation yields to short
  ones. The arrival and completion rates and memory headroom limit outstanding
  work. The read-ahead allowance follows what the parser consumes.
* A large socket write yields to other connections after a measured allowance.
  The initial allowance is 32 pages, limited by the kernel. The worker times
  full sends and uses them to adjust later turns. Short sends do not train it.
* With `--read-local 1`, repeated hash reads can earn a cached view. Shards
  share the capacity of distinct outer data caches, at most one per worker.
  Without cache information from either the system or the C library, hash
  reads go to their workers. Check `hash_view_limit` and `hash_view_live_bytes`.
* After a burst, workers trim spare blocks as demand falls. On a client timer
  visit after more than two seconds of silence, a drained connection can
  release reply buffers, unused EXEC storage and covered write records.
  Active transactions, unfinished input, replies in flight and unapplied
  writes retain what they need. Materialized command slots remain reusable.
  [The lifetime rules](design/reply-memory.md#what-a-silent-client-keeps) explain late completions.
* The allocator can return free pages while the server is idle. Its decay
  settings, pages shared by live objects and scheduling affect RSS. Set
  `maxmemory` with room for clients, worker state and persistence. An unset
  dataset limit still allows data to grow to the container's memory limit.

[Configuration](configuration.md) describes the cost choices. `zc-min` defaults
to 2,048 bytes, accepts `-1` for startup measurement and `0` to disable lending.
`embed-max` defaults to 1,024 bytes and accepts `0` to disable string embedding.
[The numeric inventory](CONSTANTS.md) lists the inputs, fallback rules and the
crossovers that still lack measurements on other hardware.

## What the fixtures establish

[The machine test](../tests/machines.py) runs the release image on loopback.
[A shim](../tests/machine_shim.c) supplies CPU, cache, memory and cgroup facts.
It maps virtual CPU IDs onto the test mask. The test checks worker affinity
through the kernel outside the shim. All rows run on the same EPYC 9754.
These measurements establish boot decisions and memory use on that host.
They cannot predict another processor's throughput or simulate kernel throttling.

The test checks values from one byte to 1 MiB, pipelined reads and writes,
500-key MSET and MGET, transactions, scripts, collections, blocking, expiry,
scans and flush. It watches for scheduler wakes and running ticks after
settling. [The idle test](../tests/idle_memory.py) checks expiry, deletion,
silent clients and reuse with both network engines, both ordering modes and
both database builds, plus local reads.

With the default network backend and a fresh data directory, the build
at `42b8f676c3` including the log changes from `1e660a6363` produced these counts.
RSS is one observation in MiB just after PING, rounded
to the nearest MiB. The view limit with local reads is a budget, separate from
the bytes actually held. The last two columns use `--read-local 1`.

| Fixture and available resources | Workers / shards | Empty RSS | Workers / shards with local reads | Empty RSS with local reads |
|---|---:|---:|---:|---:|
| M1 · 128 cores, 256 CPUs, 125 GiB | 128 / 256 | 434 | 128 / 256 | 507 |
| M2 · 8 cores, 16 CPUs, 32 GiB | 16 / 128 | 37 | 16 / 128 | 52 |
| M3 · 6 fast and 8 slower cores, 16 GiB | 20 / 160 | 42 | 20 / 160 | 61 |
| M4 · 2 sockets of 14 cores, 128 GiB | 28 / 224 | 54 | 28 / 224 | 81 |
| M5 · 64 cores, 64 CPUs, 128 GiB | 64 / 256 | 146 | 64 / 256 | 190 |
| M6 · 4 CPUs, no cache information, 8 GiB | 4 / 32 | 22 | 4 / 32 | 25 |
| M7 · M1 with 1.5 CPUs and 512 MiB | 2 / 16 | 20 | 2 / 16 | 22 |
| M8 · 4 cores sharing L2, 4 GiB | 4 / 32 | 22 | 4 / 32 | 25 |
| M9 · 192 cores, 384 CPUs, 768 GiB | 128 / 256 | 439 | 128 / 256 | 510 |
| C1 · 1 CPU, 256 MiB | 1 / 8 | 19 | 1 / 8 | 20 |
| C2 · 0.1 CPU, 64 MiB | 1 / 8 | 19 | 1 / 8 | 20 |
| C3 · M1 with 512 MiB and no quota | 13 / 104 | 31 | 8 / 64 | 34 |
| C4 · M5 with 4 GiB and no quota | 63 / 256 | 117 | 52 / 256 | 135 |
| N1 · 4 CPUs, no procfs or sysfs facts | 4 / 32 | 21 | 4 / 32 | 26 |
| V1 · 1 CPU, no cache information, 1 GiB | 1 / 8 | 19 | 1 / 8 | 20 |

Across four alternating boots per image, mean empty RSS for 1, 64 and 128
workers was 19.11, 196.17 and 635.99 MiB at `5fd3e4497e`. With smaller worker
rings the corresponding means were 19.15, 147.59 and 440.79 MiB. In C3 the
worker count also fell from 128 to 13, taking mean RSS from 635.61 to 31.50 MiB.
The shim does not enforce the memory limit. That is why the older image could
start in this experiment.

With four real CPUs, 16 shards and the default allocator settings, 400,000
strings of 1,000 bytes raised RSS from 21.2 to 435.7 MiB. After deleting every
key, the test read RSS through procfs without another command. RSS reached
36.1 MiB after 7 seconds. Subsequent one-second samples held there until
measurement ended at 14 seconds. The next two seconds showed zero worker
wakes or running ticks.
The base reached 34.7 MiB after 1 second in this run. Without pressure the
new image lets ordinary decay return pages, avoiding a purge of every arena
when a single receive pool empties. The separate idle test sets one-second
decay to exercise more engine and database combinations.
