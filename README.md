# TomoKV

TomoKV is a C++20 in-memory key-value server for Linux. It speaks the Redis
RESP2/RESP3 protocol and implements strings, hashes, lists, sets, sorted sets,
streams, bitmaps, HyperLogLog, and geospatial commands. It is an independent
implementation intended for research into single-node database execution,
thread placement, and memory reclamation.

## Status

TomoKV 1.3 targets Redis 7.4.10 on a single node. Each worker handles both
network traffic and shard execution. Split mode is historical.
`--read-local 1` also serves reads from cached hash views. Pipelined commands on
different keys can take effect out of order, as in Dragonfly, while same-key
order, read-your-own-writes and request-ordered replies hold. Boot-only
`--strict-order 1` selects a strict engine in the same executable that makes a
connection's writes visible to everyone in the order sent. See the [1.3 release notes](docs/RELEASE-1.3.md) for fixes,
upgrade instructions and remaining limitations.

## What's new in 1.3

A busy connection now shares time with other clients during long reads and
large replies. Idle workers sleep until work arrives or a deadline falls due.
The server adapts its worker count to CPU and memory limits. This release
also fixes cases where concurrent commands could stall, a read could miss
an earlier write, or a restart could lose saved data.

## Features

- Strings, hashes, lists, sets, sorted sets, streams and consumer groups,
  bitmaps, HyperLogLog, and geospatial commands.
- Key and hash-field expiration, memory limits and eviction.
- Transactions with `MULTI`/`EXEC` and `WATCH`, Lua scripting and functions.
- Pub/sub, keyspace notifications, client tracking, ACLs, and TLS.
- Logical databases, native snapshots, and append-only persistence.
- Fused threads (every thread does both networking and execution), io_uring or
  epoll networking, optional local reads of strings and hash views, and key
  and client load balancing.
- Atomic multi-key commands by default and an optional strict session order
  (`--strict-order 1`), chosen at startup.

One worker at a time executes commands for each shard. Cross-shard commands use scatter/gather, with
epoch-MVCC for grouped execution. Shards and connections can move between threads
while the server runs. During a [worker sweep](docs/ARCHITECTURE.md#fused-executor-drain)
each producer gets a turn on work already queued. New arrivals wait for
another sweep. A running command can delay the next turn. There is no
wall-clock latency guarantee.

Workers share their time between long reads and new requests. A large
reply can span several turns. With [`--reorder 1`](docs/ARCHITECTURE.md#long-commands)
short commands can pass independent long reads with local reads off or with
a mix of GETs and SETs under `--read-local 1`, where GETs alone already
bypass the long read. The short commands then get more than half of the time
wherever they gain more by it than the long reads lose. Replies leave in
request order. An idle server with no deadlines sleeps until new work
arrives. Keys and connections move to less loaded workers by default.

The scope is deliberately **single node**, with multiple logical databases.
Cluster management, replication, Sentinel, modules, and cross-server key
migration are absent. Some related command names exist only to return a
standalone response or an explicit unsupported error.

## Build

Use little-endian x86-64 Linux with the LP64 ELF ABI. The code relies on
x86 total store order and compiler support for 128-bit integer arithmetic.
Build from the repository root with GNU Make and a GCC compiler supporting C++20.
The Makefile uses a GCC-specific optimization parameter, so substituting Clang is
not a supported copy-and-paste build instruction.

Required development headers and libraries are:

| Dependency | What the build uses |
| --- | --- |
| liburing | `liburing.h`, `-luring`, including the newer ring setup and message-ring APIs |
| OpenSSL | SSL/crypto headers, `-lssl -lcrypto`, including TLS 1.3 and kTLS interfaces |
| POSIX threads | `-pthread` |
| jemalloc, by default | `jemalloc/jemalloc.h`, `-ljemalloc` |

Lua 5.1 is bundled in [third_party/lua](third_party/lua) and compiled through the
scripting translation unit; no separate Lua installation is used.

```sh
make -j2
```

The output is `build/tomokv`, one executable holding both the default engine and
the strict engine (`--strict-order 1`); the strict engine's objects are compiled
under `build/strict-engine/`, so a full build compiles the sources twice. With the
system jemalloc header installed at `/usr/include/jemalloc/jemalloc.h`, Make links
the system library. Otherwise it expects an installation under `JEDIR`; its
default is `/usr/local`. To build without jemalloc, use:

```sh
make clean
make -j2 JE=0
```

Changing allocator or compiler flags requires a clean rebuild: Make does not
track command-line variable changes as dependencies. The default flags include
`-march=native`; build on the target machine or choose appropriate compiler flags
before distributing the binary. `make install PREFIX=/path` installs `build/tomokv`.

## Run

The example fixes the shard count. For repeatable runs also fix the CPU
mask and record the effective worker count and `thread_cpus` in INFO.

```sh
./build/tomokv --shards 16 --atomic 1
```

The default listener is `127.0.0.1:6379`. In another terminal, using an installed
Redis CLI:

```text
$ redis-cli
127.0.0.1:6379> PING
PONG
127.0.0.1:6379> SET greeting hello
OK
127.0.0.1:6379> GET greeting
"hello"
```

For the local-read lane, stop the first server and use:

```sh
./build/tomokv --read-local 1 --shards 16 --atomic 1
```

`--read-local 1` includes local `HGET`, `HMGET`, `HGETALL`, `HKEYS`, `HVALS`,
`HEXISTS`, `HLEN` and `HSTRLEN` from immutable hash views. A view can hold
up to 8,192 fields and must fit the shard's shared byte budget. A read
that would copy more than 64 KiB, a hash with field expiry or a missing
view sends the command to the worker holding the key. See
[local reads](docs/ARCHITECTURE.md#local-reads). With `read-local 0` no local
read queue or view cache is allocated. Read-your-writes and per-key order hold. Separate reads of different keys
are not an atomic observation. Use MULTI/EXEC or a script when several keys
must be read as of one moment. With atomic writes enabled, MGET sees a multi-key
write such as MSET or a transaction whole or not at all. Two separate writes
from another client can appear in either order. Under heavy load, MGET can
briefly miss another client's just-completed write. Your own writes remain visible.

For strict session order, stop the server and use:

```sh
./build/tomokv --strict-order 1 --shards 16 --atomic 1
```

`--strict-order 1` is boot-only and requires `--atomic 1` (the default) and a
mounted `/proc`: the executable reads its own command line from
`/proc/self/cmdline` to start the strict engine. Each connection's writes then
take effect for every client in the order they were sent, a write's reply means
the write is visible to every client, causality carries across connections and
clients, and multi-key reads such as MGET observe one instant. Reads stay
relaxed: pipelined reads of different keys may still take effect out of order,
so wait for a reply where order matters. The cost falls on pipelined writes to
several shards, which run as a chain, and on multi-key reads, which are
validated. Details, the litmus table and limits:
[strict order](docs/ARCHITECTURE.md#strict-order) and
[session ordering](docs/configuration.md#session-ordering).

Omit `--thread-mode` or choose `1s` or `fused`. Startup rejects `2s`, `split`,
`--ratio` and both settings of `--flip-auto`. Automatic placement uses separate cores before sibling threads. The
[worker count](docs/PORTABILITY.md#how-many-workers-start) depends on the
allowed CPUs, the CPU quota rounded up, the memory budget and a limit of
128 workers. When a quota or memory leaves eligible CPUs without a worker,
the kernel can schedule workers across the allowed mask. Use `--no-pin`
to request this on any machine. Use `--place` to choose CPUs and their order.
Duplicate CPUs or a failed pin check can prevent startup.
The worker count stays fixed until restart.
Keep at least one TCP, TLS or Unix listener at boot.
See [placement rules](docs/configuration.md#threads-placement-and-execution).

The default network backend is io_uring. Boot retries smaller rings after an
`ENOMEM` allocation failure and falls back to epoll if boot ring reservation
still fails; INFO reports the effective backend and fallback reason.
To select epoll explicitly:

```sh
./build/tomokv --shards 16 --atomic 1 --net-io epoll
```

Epoll also selects persistence by system calls: the worker that writes a file
writes it itself, into the page cache. Threads of their own (`tomo-sync`,
`tomo-save`) make the syncs, and `tomo-write` and `tomo-save` the writes too
while the device is so slow that the kernel holds them back. Epoll still needs liburing and
OpenSSL at build/link time. Startup checks that allocated object pointers fit
the store's low-48-bit pointer encoding. The repository does not specify a
verified minimum kernel or dependency release.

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
- **Push order.** A writer orders changes within its command, including
  script calls and EXEC children. Each publishing worker preserves its own
  stream. Different workers have no global delivery order. A later reply can
  arrive before an earlier push. In strict mode PUBLISH and SPUBLISH wait
  for the sender's earlier writes to become visible. A publish reply does
  not confirm receipt by a subscriber or durable storage.
- **A lost AOF manifest refuses the boot.** With `appendonly yes` Redis starts
  empty when the manifest of its append-only directory is missing, whatever
  else is in there. TomoKV does not start while the directory holds data files
  that no manifest names: a base, or an increment with records in it. The
  message names the directory and the files. Put the manifest back, or move the
  files away to start from the snapshot, or empty. A first increment that
  stands alone needs no manifest. A log that was being enabled at run time when
  the process died leaves such files as well. A directory without data files
  starts empty, as in Redis.
- **Tracking overflow.** A command, whole EXEC or script gets one budget for
  encoded invalidations. It uses the pubsub hard limit at entry (32 MiB by
  default, zero for unlimited). Exact fit keeps individual keys. One extra
  byte can replace them with an ordered whole-cache invalidation. Discard
  the entire cache on that message. Allocation or delivery pressure can
  also trigger this fallback. See `tracking_flush_fallbacks` in INFO.
  NOLOOP filters self-writes. A fallback can evict extra keys. Tracking
  covers pending reads, lazy expiry and moves. A database swap or reload
  can invalidate a whole cache. If a redirect breaks or a connection closes,
  clear the cache and re-establish tracking before using it.
- **Keyspace notifications.** A separate budget uses the same limit and
  snapshot time. It counts encoded event frames across all fragments,
  including both keyspace and keyevent forms if requested. If two events
  fit exactly, both survive. Lower the limit by one byte and the second
  event and all later events in that command are dropped. INFO counts
  `notify_events_dropped` and `notify_events_dropped_bytes`. Zero removes
  this cap. Receiver output limits still apply to both kinds of push.
  Both channels follow the order in which one key changes. The first
  subscription can race with an MSET, and with `--atomic 0` cross-shard
  commands can interleave. See [event order](docs/design/keyspace-events.md).
- **OBJECT IDLETIME.** With no memory limit the answer is 0 for a live key.
  With one it is the idle time in seconds, never more than the true one and
  as a rule at most a second or two less. LRU groups uses into steps that shorten as turnover increases.
  With a non-LRU policy and `read-local 1`, a key used only by other
  workers can appear up to 256 seconds younger.
  Under LFU the command errors. Use OBJECT FREQ instead. OBJECT FREQ goes
  from 0 to 31, in Redis to 255, and so does the FREQ of RESTORE; what is
  above becomes 31.
- **SCAN pages.** One SCAN call serves one shard. It returns when it has
  examined COUNT keys or the shard is done, so a full iteration takes at
  least one call for every shard, an empty database included, where Redis
  needs one call. With `--databases 1`, inside EXEC and in strict mode, a
  call also returns after ten table slots for every key asked for, as in
  Redis.
- **Which error comes first.** A command over keys of several shards reads
  its options before a shard looks at a key. With a malformed option and a
  key of another type ZUNION, ZINTER, ZDIFF, ZINTERCARD and XREAD name
  the option where Redis names the type.
- **XREAD that waits on several streams** answers with every stream that has
  entries by then, where Redis names the one that woke it, and tracking can
  send one more invalidation.
- **BITFIELD SAT.** An increment that falls below the range is stored as the
  lowest value also near the end of 64 bits. Redis overflows there:
  `BITFIELD k OVERFLOW SAT SET i8 0 -9223372036854775800` stores 127, here
  -128.
- **LSET index.** An index beyond 32 bits is out of range. Redis cuts it to 32
  bits, so `LSET l 4294967296 x` writes element 0.
- **DUMP.** Payloads are never compressed. Redis reads them, but they can be
  much longer than its own. A string of digits is `embstr` after RESTORE, in
  Redis `int`; the value is the same.
- **WAITAOF without sync.** With AOF on and `appendfsync no`, both
  `WAITAOF 1 0 0` and `WAITAOF 0 0 0` return
  `ERR WAITAOF cannot be used when appendfsync is no: local sync is disabled.`
  after argument checks. Neither starts a timer. Reply order still applies.
- **Persistence.** See the [reply and recovery rules](#aof-replies-and-recovery)
  for native file formats and the risk of losing acknowledged writes.
- **Scope.** Single node only: no cluster, replication, Sentinel or modules.
- **INFO.** TomoKV reports its own fields beside the Redis ones; see
  [INFO fields](docs/info.md).
- **Strict mode** needs `/proc`, requires `--atomic 1` and is chosen at startup.

See [known limitations](docs/RELEASE-1.3.md#known-limitations).

## Configuration and persistence

Options use separate arguments: `--port 7000`, not `--port=7000`. A configuration
file uses the same names without `--`. The supplied [tomokv.conf](tomokv.conf)
has commented examples. Either invocation reads it, then applies CLI overrides:

```sh
./build/tomokv tomokv.conf --shards 16 --atomic 1
./build/tomokv tomokv.conf --shards 16 --atomic 1 --port 7000
```

Important defaults, before any overrides:

| Setting | Default |
| --- | --- |
| `shards` | `-1`: recorded count on recovery, otherwise `min(8 × worker count, 256)` |
| `read-local`, `reorder` | `0` |
| `strict-order` | `0`: default session order; `1` selects the strict engine (boot-only; requires `atomic 1` and `/proc`) |
| `atomic` | `1`: grouped multi-key writes |
| `key-lb`, `client-lb` | `1`, `1`: shards and connections move to workers with less to do |
| `net-io` | `uring` |
| `bind`, `port` | `127.0.0.1`, `6379` |
| `tls-port`, `unixsocket` | `0` (TLS off), unset |
| `requirepass`, `protected-mode` | unset, `yes` |
| `maxclients`, `maxmemory` | `10000`, `0` (no eviction limit) |
| `zc-min` | `2048` value bytes (v1.1.6: `8192`; v1.0: `16384`) |
| `embed-max` | `1024` value bytes stored in one block with the key |
| `databases` | `16` |
| `busy-reply-threshold`, alias `lua-time-limit` | `5000` milliseconds |
| `shutdown-timeout` | `0`: no total deadline, see [shutdown](#aof-replies-and-recovery) |
| `latency-tracking` | `no` |
| `save` | `3600 1 300 100 60 10000` |
| `dir`, `dbfilename` | `.`, `dump.tomo` |
| `appendonly`, `appendfsync` | `no`, `everysec` |
| `slowlog-log-slower-than`, `slowlog-max-len` | `10000` microseconds (armed), `128` per recording thread |

The runtime reports `thread-mode` as `1s`. Remove [retired settings](docs/configuration.md#upgrading-to-13)
from old files and command lines, even if set to zero.
[configuration.md](docs/configuration.md) lists every boot
option, accepted value, default, and runtime mutability. `CONFIG GET *` reports
the runtime configuration table, which is a subset of the boot options.
`CONFIG REWRITE` quotes values and preserves original directives outside that
table; it does not export CLI-only placement overrides.

Periodic snapshots are enabled by default. Use `--save ""` to disable the
schedule; explicit `SAVE` and `BGSAVE` remain available. Startup automatically
loads `<dir>/<dbfilename>` when no AOF base or increment recovery plan exists. After a successful save and after stopping the old process,
recover its 16-shard snapshot with:

```sh
./build/tomokv --shards 16 --atomic 1 --dir . --dbfilename dump.tomo
```

### AOF replies and recovery

With `--appendonly yes`, a recovery plan for the append-only file (AOF)
takes precedence over the snapshot. Keep the entire AOF directory, manifest
and segments together. Both formats are native to TomoKV. Keep the same
routing hash, shard count, database configuration and file names. Automatic
placement can use different CPUs. An explicit shard count must match the
writer. See [upgrade and rollback](docs/RELEASE-1.3.md#upgrade-and-rollback).

If a damaged log refuses to load, stop the server and run
`tomokv --check-aof <directory> [--fix]`. It says what is damaged and what a
cut would lose. See [checking a log](docs/design/check-aof.md).

A write can become visible in memory before its log record is safe. In the
default engine a snapshot can also lag a reply. Strict mode preserves each
connection's write order and waits for visibility. With a healthy, published
AOF, ordinary writes and dependent reads have these additional reply gates.

| Order | appendfsync | Write reply waits for | Read showing the change waits for |
| --- | --- | --- | --- |
| Default | always | Sync | Sync |
| Default | everysec | No log wait | No log wait |
| Default | no | No log wait | No log wait |
| Strict | always | Sync of the ordered prefix | Sync |
| Strict | everysec | Write of the ordered prefix | Write |
| Strict | no | Write of the ordered prefix | Write |

A reply waits for the log of the workers whose data it shows, and for nothing
else. PING never waits, and a read waits only while the worker that owns its
key has records outstanding, which can be those of another key. A shard that
changes its worker, SWAPDB and FUNCTION make later replies of all workers wait
once for what is outstanding at that moment.

Write means the kernel accepted the bytes. Sync means the server also
completed the filesystem sync. A process crash can lose acknowledged
writes in either no-wait row. A machine crash can lose unsynced data even after a
write. `everysec` requests periodic sync. `no` leaves flushing to the OS.
Both bound what a crash takes, also on a disk that is slower than its writers.
A worker takes no new command while its oldest record waits for longer than
two seconds, for its sync under `everysec` and for its write under `no`, or
while more is waiting than the log writes in that time. Its clients wait then.
PING, and workers that write nothing, go on. INFO
counts these holds in `aof_holds_late`.
After a crash default recovery can have a later write without an earlier one of
another shard. What one transaction, script or command over several keys has
written is there whole or not at all, and whatever was written on top of it, or
copied from it, is there only with it. (With `--atomic 0` each shard's part
counts by itself.) Strict recovery stops at the first gap in each session's
commit order.

EXEC with PUBLISH waits for its log obligation, but a push can escape
before sync. FUNCTION changes have their own records. A FUNCTION reply can
stand after a log failure. During the initial rewrite after live enable,
FUNCTION LOAD can acknowledge a synced record before the base is published.
Ordinary `always` writes wait for publication then. Reads can still return.
Do not treat a push, a read or an enable reply as a recovery check.

`WAIT` has no replicas to count. With sync enabled, `WAITAOF 1 0 1000`
waits up to one second for local durability of earlier writes on that
connection. Check the first element of the two-count reply. No local success
is credited until the base is recoverable. With AOF off, requesting local
sync is an error. A normal shutdown is refused during initial publication.
Forcing exit can lose changes.

With `appendfsync always`, a log write error ends the process, even during
the initial rewrite. If the process survives a log failure, reads can
still see data. New writes can return
`MISCONF`. A waiting write can return `UNCERTAIN` after execution.
Preserve the files and the live process. Restore storage and let automatic
repair run or request `BGREWRITEAOF`. Check INFO persistence for successful
publication of the replacement. It needs the base, increment, manifest and
directory synced. Reconcile uncertain effects before retrying. Do not
disable logging to clear a failure. A failed rewrite need not invalidate
the previous published generation.

With save rules enabled, even `FLUSHALL ASYNC` must persist an empty
snapshot. `ERR FLUSHALL applied but could not persist the empty snapshot`
means the deletion took effect. An interrupted capture is no substitute
for a successful save. DEBUG RELOAD and LOADAOF exclude other clients.
A damaged log leaves the current image intact, but LOADAOF with no log
can empty it before returning an error. During shutdown a stalled device
can keep the server waiting after a warning. A positive `shutdown-timeout`
bounds the wait. Check the exit status and logs before restarting.

## Compatibility

All four combinations of ordering and database engine register **244
top-level names**, including aliases and standalone error handlers.
`COMMAND COUNT` reports 244. The previous registry had 245 including FLIP.
That name is now unknown. Remove its ACL grants and denials before restart.
The 96 child rows in the command metadata do not add to the count.
`COMMAND INFO` and `COMMAND DOCS` describe metadata. They cannot establish
that every option or combination runs. See the [version comparison and
test coverage](docs/RELEASE-1.3.md#redis-compatibility) for Redis 7.4.10
and 8.8.1.

Supported facilities include RESP3 negotiation with `HELLO 3`, key and hash-field
expiration, blocking list/sorted-set/stream operations, `MULTI`/`EXEC` and
`WATCH`, Lua scripts and functions, ACLs, TLS, pub/sub, keyspace notifications,
client tracking, snapshots, and append-only persistence. The behavioral
differences are listed under [Differences from Redis](#differences-from-redis).

The main boundaries are:

- `databases` defaults to `16` and accepts `1` through `256`. Setting it to `1`
  selects a separately compiled single-keyspace runtime at boot; larger counts,
  including the default, select the namespace-aware runtime. Both are included
  in the same executable.
  The maximum logical index is `255`. `SELECT`, `MOVE`, `COPY ... DB`, and
  `SWAPDB` preserve database identity through pipelines and `MULTI`/`EXEC`.
  `SWAPDB` drains dispatched work before publishing its namespace boundary.
  Native snapshots and AOF preserve the database mapping and swap history;
  these formats do not provide Redis RDB/AOF interchange.
- `CLUSTER`, `MIGRATE`, `MODULE`, `PSYNC`, `REPLCONF`, `SENTINEL`, and `SYNC`
  have no registry entries.
- `REPLICAOF`/`SLAVEOF` explicitly reject replication. `ASKING`, `READONLY`, and
  `READWRITE` return the cluster-disabled error. `WAIT` cannot obtain replica
  acknowledgements. [WAITAOF](#aof-replies-and-recovery) counts local sync.
- `atomic 1` (the default since 1.1.2) enables the grouped MVCC path for
  ordinary multi-key mutations. With `atomic 0`, ordinary multi-shard mutations
  can expose intermediate states. `EXEC` and
  writing cross-shard scripts use their own group admission even at `atomic 0`;
  disabling the knob does not disable transactions. At `atomic 0`, an ordinary
  MSET racing a claim-first script is still not a grouped write: use `atomic 1`
  when that writer needs cross-shard atomic visibility. Strict mode requires
  `atomic 1` and refuses `CONFIG SET atomic 0`.
- Lua bodies have no instruction-count ceiling. After `busy-reply-threshold`,
  every IO thread answers eligible new commands with `BUSY` while the body
  continues. `SCRIPT KILL` targets EVAL, `FUNCTION KILL` targets functions;
  a body that has written returns `UNKILLABLE`. A command already dispatched
  to the busy worker before the threshold can wait silently until the script
  ends or is killed. `SHUTDOWN NOSAVE` remains available while busy.
  FUNCTION LOAD has a separate 500 ms deadline; TomoKV also applies it to
  FUNCTION RESTORE. A worker runs the body of a library when one of its
  functions is first called there, without a deadline of its own.
- Ordinary writing cross-shard scripts claim their declared keys before Lua,
  read into a bounded private workbench, then apply through the workers responsible for those shards.
  Read-only calls and calls with a read-only hint retain an optimistic path;
  a hint that later writes may retry and escalate to claims. EXEC waits for all
  workers to arrive and place claims. Staging/allocation limits remain.
  See [script and transaction limits](docs/RELEASE-1.3.md#scripts-and-transactions).
- XREAD accepts several streams. XREADGROUP accepts one stream per call.
- `DUMP`/`RESTORE` implement a Redis RDB **value** codec for supported encodings.
  They do not make whole Redis persistence files loadable. `FUNCTION DUMP` has
  its own format: `FUNCTION RESTORE` takes the payload of a TomoKV server only.
  To move libraries between the two, use `FUNCTION LIST WITHCODE` and
  `FUNCTION LOAD`.
- ACL selectors `(...)` and the key permissions `%R~`, `%W~` and `%RW~` are
  refused with an error, so a rule never grants more than it says. `ACL SETUSER`
  also refuses an empty user name.
- The Lua debugger (`SCRIPT DEBUG`, `redis.breakpoint`, `redis.debug`),
  `redis.set_repl` and the `redis.REPL_*` constants do not exist. A script's
  writes are always logged. Inside EXEC the keys of one script have to
  be on one shard; otherwise its element of the reply is a `CROSSSLOT` error
  and the other commands run. Outside EXEC they can be anywhere.
- DEBUG has subcommands of its own. Those of Redis that are missing answer
  its text for an unknown subcommand.
- Eviction accounting, diagnostic fields, and some
  configuration semantics differ from Redis. `maxmemory` is one logical
  budget for the whole server. Process RSS can exceed it. See [encoding differences](docs/configuration.md#object-encoding-and-string-layout).

[Local reads](docs/ARCHITECTURE.md#local-reads) use immutable values and
defer reclamation until readers have left. An ineligible read goes to the worker responsible for its shard. Capacity pressure can delay dispatch.

## Test

Run the serverless checks from the repository root.

```sh
make test
```

The [testing guide](docs/gates.md) explains the larger unit suite, protocol
tests and publication gates. The gates need a quiet machine and reference tools.

## Documentation

- [Architecture](docs/ARCHITECTURE.md) and [design guides](docs/ARCHITECTURE.md#design-guides)
- [Correctness guarantees and tests](docs/CORRECTNESS.md)
- [Portability](docs/PORTABILITY.md) and [constants](docs/CONSTANTS.md)
- [Configuration](docs/configuration.md) and [INFO fields](docs/info.md)
- [Redis compatibility](docs/redis-compatibility.md)
- [1.3 release notes](docs/RELEASE-1.3.md),
  [1.2.1 release notes](docs/RELEASE-1.2.1.md), [1.2 release notes](docs/RELEASE-1.2.md),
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

See the [measurements and their limits](docs/RELEASE-1.3.md#measurements).

## License

The project license is to be decided. Bundled third-party code retains its own
license notices in [third_party](third_party).
