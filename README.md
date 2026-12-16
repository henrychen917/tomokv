# TomoKV

TomoKV is a C++20 in-memory key-value server for Linux, built for research into
single-node database execution. It speaks the Redis RESP2/RESP3 protocol and
works with Redis clients. Each worker handles networking and execution and owns a share of the
shards. Local reads and runtime rebalancing are optional.

## Status

**v1.2.1 — Redis 7.4 compatible within the supported surface.** TomoKV is a
research system. Compatibility does not include every Redis command, option,
configuration directive, or persistence format. See the
[compatibility guide](docs/redis-compatibility.md) for the boundaries. The
[1.2.1 release notes](docs/RELEASE-1.2.1.md) cover the [four fixes](CHANGES),
measurements and known limitations. The
[1.2 release notes](docs/RELEASE-1.2.md) cover the single fused executable,
strict session order, correctness and durability fixes, measurements and
limitations; the
[1.1.7 release notes](docs/RELEASE-1.1.7.md) cover fair service under the
io_uring request cap, the 2 KiB GET borrow default, measurements and known
limitations; the [1.1.6 release notes](docs/RELEASE-1.1.6.md) cover group reply batching,
NIC-core placement, lower per-pass costs, measurements and known limitations; the
[1.1.5 release notes](docs/RELEASE-1.1.5.md) cover the automatic io_uring receive
ring and loop pass budget and their measurements; the
[1.1.4 release notes](docs/RELEASE-1.1.4.md) cover a fix for SCRIPT KILL during
busy scripts; the
[1.1.3 release notes](docs/RELEASE-1.1.3.md) cover the new io_uring receive
options and their measurements; the
[1.1.2 release notes](docs/RELEASE-1.1.2.md) cover the new atomic default, its
cost, three fixes and the known limitations; the
[1.1.1 release notes](docs/RELEASE-1.1.1.md) cover the new connection placement
and its upgrade notes; the [1.1 release notes](docs/RELEASE-1.1.md) cover behavior
changes, upgrade steps, fixed defects, and known limitations.

## Features

- Strings, hashes, lists, sets, sorted sets, streams and consumer groups,
  bitmaps, HyperLogLog, and geospatial commands.
- Key and hash-field expiration, memory limits and eviction.
- Transactions with `MULTI`/`EXEC` and `WATCH`, Lua scripting and functions.
- Pub/sub, keyspace notifications, client tracking, ACLs, and TLS.
- Logical databases, native snapshots, and append-only persistence.
- Fused threads that serve connections and own shards, io_uring or epoll
  networking, optional local reads (GET/MGET and small hashes), key/client
  load balancing, and an optional strict session order (`--strict-order 1`).
  The split thread mode and automatic ratio control are no longer in
  `tomokv`; they remain in the test executable `tomokv-split`.

During an [ordinary inbox drain](docs/ARCHITECTURE.md#fused-executor-drain),
a fused worker checks a 1 ms budget between batches so it can return to its own
connections even under continuous load. One batch can run past the deadline.

With [`--reorder 1`](docs/ARCHITECTURE.md#long-commands), workers can hold
long reads to let short commands through. The key balancer defers shard moves
while any worker reports held commands. Idle io_uring workers can use spare
time to catch up. Under pressure, the default engine gives a buffered atomic
MSET [up to 4 ms](docs/configuration.md#atomic-admission) to obtain a normal
credit. This improves reply batching but can raise tail latency.

The scope is single node. Cluster management, replication, Sentinel, modules,
and cross-server migration are absent. Some related command names return a
standalone response or an explicit unsupported error.

## Build

Use GNU Make and GCC with C++20 support. The build uses GCC-specific optimization
parameters. Install development packages for **liburing**, **OpenSSL**, and
**jemalloc**, plus Python 3 for the assertion source map. POSIX threads are
required; Lua 5.1 is bundled under `third_party/lua`.

```sh
make -j16
```

The executable is `build/tomokv`. The default flags are
`-std=c++20 -O2 -g -Wall -Wextra -march=native -pthread`, with per-object
optimization settings in the [Makefile](Makefile). Build on the target CPU or
supply suitable flags before distributing a binary.

The build uses system jemalloc when its headers are installed. For a custom
installation, set `JEDIR=/path/to/jemalloc`; to use the system allocator, rebuild
with `JE=0`. Use `make clean` before changing compiler or allocator flags.
`make asan` and `make tsan` build sanitizer variants. There is no install target.

## Run

Start a server with the supplied configuration file:

```sh
./build/tomokv tomokv.conf --shards 16 --atomic 1
redis-cli PING
```

The default listener is `127.0.0.1:6379`. Configuration-file directives use the
CLI option names without `--`; CLI arguments override the file. Options take
separate arguments, such as `--port 7000`.

| Option | Purpose |
| --- | --- |
| `--shards 16` | Shard count; `-1` derives it from executor count |
| `--atomic 0` | Leave ordinary multi-shard commands ungrouped (default `1` since 1.1.2: grouped MVCC) |
| `--read-local 1` | Enable local GET/MGET and eight small-hash reads |
| `--strict-order 1` | Strict session order (boot-only; needs `/proc` and `--atomic 1`); default `0` |
| `--net-io uring` / `epoll` | Network backend |
| `--zc-min 2048` | Default owner GET borrow threshold in bytes; `0` disables, TLS and read-local replies copy |
| `--wb-policy 2` | Default group reply batching; `0` flushes ready replies, `1` uses the composite completion/half-prefix rule |
| `--wb-small-pipe 64` | Policy-1 completion threshold (default `64`; `0` uses the half-prefix rule) |
| `--wb-complete-wait-us -1` | Policy-1 completion age: auto 1000..4000 µs (default), `0` unbounded, positive fixed; replaces visit counting |
| `--net-incoming-cpu 1` | Default TCP/TLS placement on the incoming packet CPU, then same-L3 IO, then kernel hash fallback; requires pinning |
| `--net-busy-poll-us 0` / `--net-prefer-busy-poll 0` | Optional kernel NAPI polling budget and preference; both off by default; inspect INFO NAPI |
| `--reorder 1` | Hold long reads to let short commands through (default `0`) |
| `--client-lb 0` | Client migration off by default; `1` enables it. Key load balancing remains on |
| `--uring-recv-ring -1` | io_uring receive buffer ring per IO thread: `-1` automatic (default since 1.1.5), `0` the 1.1.4 adaptive receive, `N` fixed buffers |
| `--pass-requests -1` | io_uring loop: requests parsed per pass: `-1` automatic (default since 1.1.5), `0` unbounded, `N` fixed |
| `--bind 127.0.0.1 --port 6379` | TCP listener |
| `--accept-balance 0` | Disable least-loaded accept placement (default `1`); applies to Unix sockets and, with `net-incoming-cpu 0`, plain TCP |
| `--maxmemory 1gb` | Data budget for eviction; not a process RSS limit |
| `--appendonly yes` | Enable native append-only persistence |

The process affinity mask must contain enough CPUs for the requested placement.
Fused mode uses all allowed CPUs unless `--place` selects a subset; at most 128
threads are supported. `--thread-mode 2s` and `--flip-auto 1` are refused with
a message since 1.2. With no explicit `--net-io`, an
unavailable io_uring backend falls back to epoll with a warning. Use
`--net-incoming-cpu 0` when disabling worker pinning with `--no-pin`.
Snapshots are scheduled by default; `--save ""` disables the periodic schedule.
TomoKV snapshots and AOF files are not interchangeable with Redis persistence
files. See [tomokv.conf](tomokv.conf) and the
[configuration reference](docs/configuration.md) for defaults, placement,
authentication, TLS, persistence, and runtime mutability.

## Differences from Redis

TomoKV follows Redis 7.4 command semantics within its supported surface. These
are the intended differences in behavior:

- **Order of a connection's commands.** By default, commands on the same key
  keep their order, a connection reads its own writes, and replies keep request
  order, but pipelined commands on different keys can take effect out of order,
  as in Dragonfly; Redis executes a connection's commands in order.
  `--strict-order 1` makes a connection's writes take effect for every client in
  the order sent, makes multi-key reads observe one instant, and replies to a
  write only when every client can see it. Even then, pipelined reads of
  different keys are not ordered among themselves or against the connection's
  writes to other keys.
- **Acknowledged before visible.** In default mode a write can be acknowledged
  while other clients' snapshot reads cannot see it yet, for as long as another
  atomic commit is in flight.
- **Key counts.** In default mode, plain DBSIZE and INFO keyspace counts are
  published per batch, so pipelined `SET newkey; DBSIZE` can return the old
  count, and with `atomic 1` a count can briefly include keys of a multi-key
  write still in flight or of an MSETNX about to be refused. `DBSIZE NOW` (a
  TomoKV extension) is exact. In strict mode DBSIZE and INFO keyspace count at
  one instant.
- **Push messages.** RESP3 tracking invalidations, keyspace events and pub/sub
  messages are delivered when the receiving connection's thread drains its
  inbox, so a reply reflecting a later write can arrive before an earlier
  write's push; Redis appends pushes synchronously. Tracking can send an extra
  invalidation during a multi-key write; it never misses one.
- **Keyspace notifications.** A command batch publishes at most 1,024 keyspace
  events; the rest are dropped and counted in INFO `notify_events_dropped`, for
  example for a DEL or MSET of more keys. Redis publishes every event.
  Client-tracking invalidations are never dropped.
- **Persistence.** Snapshot and AOF files use TomoKV's own formats, not Redis RDB
  or AOF; `DUMP`/`RESTORE` use the Redis RDB value encoding for supported
  encodings. In default mode with `appendfsync everysec` or `no`, a write can be
  acknowledged before its AOF record is written, so a process crash can lose
  acknowledged writes; Redis, and TomoKV in strict mode, write the record before
  replying. After a crash, a default-mode AOF can also restore a connection's
  later write without an earlier one. A strict-mode AOF restores a prefix of the
  commit order and can lose slightly more of the newest unacknowledged writes.
- **Scope.** Single node only: no cluster, replication, Sentinel or modules.
- **INFO.** TomoKV reports its own fields beside the Redis ones; see
  [INFO fields](docs/info.md).
- **Strict mode** needs `/proc`, requires `--atomic 1` and is chosen at startup.

The [1.2.1 known limitations](docs/RELEASE-1.2.1.md#known-limitations) list the
remaining defects and costs, including the inherited epoll and CLIENT PAUSE
limitations.

## Test

Run the serverless unit suite from the repository root:

```sh
make -j16 unit
python3 tests/docs_drift.py --self-test
```

Additional correctness batteries and publication gates are in [tests](tests).
The publication gate builds and starts servers and runs performance comparisons;
it requires a quiet, suitably provisioned machine and reference tools. Read the
[gate guide](docs/gates.md) before running it. Its documented `--dry-run` mode
prints the network test plan without starting workloads.

## Documentation

- [Architecture](docs/ARCHITECTURE.md), [data plane](docs/architecture/data-plane.md),
  and [control plane](docs/architecture/control-plane.md)
- [Configuration](docs/configuration.md) and [INFO fields](docs/info.md)
- [Redis compatibility](docs/redis-compatibility.md)
- [1.2.1 release notes](docs/RELEASE-1.2.1.md), [1.2 release notes](docs/RELEASE-1.2.md),
  [1.1.7 release notes](docs/RELEASE-1.1.7.md),
  [1.1.6 release notes](docs/RELEASE-1.1.6.md),
  [1.1.5 release notes](docs/RELEASE-1.1.5.md),
  [1.1.4 release notes](docs/RELEASE-1.1.4.md),
  [1.1.3 release notes](docs/RELEASE-1.1.3.md),
  [1.1.2 release notes](docs/RELEASE-1.1.2.md),
  [1.1.1 release notes](docs/RELEASE-1.1.1.md),
  [1.1 release notes](docs/RELEASE-1.1.md)
  and [chaos correctness tool](docs/chaos.md)
- [Testing and publication gates](docs/gates.md)
- [Source directory map](src/README.md)

## Benchmarks

Results and methodology will be published in the forthcoming TomoKV paper.

## License

The project license is to be decided. Bundled third-party code retains its own
license notices in [third_party](third_party).
