# Redis compatibility

TomoKV v1.2.1 targets Redis 7.4 command semantics on a single node and supports
RESP2 and RESP3, including `HELLO 3`. Use Redis client libraries or `redis-cli`
to connect. A supported command name does not imply support for every Redis
subcommand, option, encoding, or operational feature.

## Supported surface

The release registers 245 top-level names, including aliases, standalone error
handlers, and TomoKV's `FLIP`. `COMMAND`, `COMMAND INFO`, and `COMMAND DOCS`
expose the registry and metadata.

| Family | Examples and facilities |
| --- | --- |
| Strings and keys | GET/SET, multi-key operations, counters, bitmaps, expiration, scanning |
| Collections | Hashes and hash-field expiration, lists, sets, sorted sets |
| Streams | Streams, consumer groups, blocking reads |
| Probabilistic and geographic | HyperLogLog and geospatial operations |
| Transactions and scripting | MULTI/EXEC, WATCH, Lua scripts, Lua functions |
| Messaging and clients | Pub/sub, keyspace notifications, tracking, client administration |
| Administration | ACLs, CONFIG, INFO, slowlog, latency tracking, memory limits |
| Persistence | Native snapshots and append-only logs; DUMP/RESTORE value serialization |

## Absent and limited facilities

Cluster management, replication, Sentinel, loadable modules, and cross-server
key migration are outside the single-node scope.

- `CLUSTER`, `MIGRATE`, `MODULE`, `PSYNC`, `REPLCONF`, `SENTINEL`, and `SYNC`
  have no registry entries.
- `REPLICAOF` and `SLAVEOF` reject replication. `ASKING`, `READONLY`, and
  `READWRITE` return the cluster-disabled error.
- `WAIT` cannot obtain replica acknowledgements. `WAITAOF` with a positive
  local-fsync count is unimplemented.

Logical databases **are** supported. `databases` defaults to `16` and accepts
`1` through `256`; `SELECT`, `MOVE`, `COPY ... DB`, and `SWAPDB` preserve database
identity through pipelines and transactions. One executable includes both a
single-keyspace runtime and a namespace-aware runtime, selected at startup.

## Session ordering

Default mode orders commands that conflict on keys and preserves read-your-own-
writes; different-key commands in a pipeline can take effect out of order, as
in Dragonfly. Redis preserves connection order. Whole-keyspace and session
commands keep their place, including PUBLISH, whose consecutive publications
can still deliver to different channels in either order. Replies stay ordered.
Boot-only `--strict-order 1` makes each connection's writes take effect for
every client in the order sent, makes multi-key reads observe one instant and
acknowledges a write only after every client can see it; pipelined reads of
different keys stay unordered. See the README's differences from Redis, the
[1.2 ordering measurements](RELEASE-1.2.md), the
[1.2.1 limitations](RELEASE-1.2.1.md#known-limitations) and the
[session-order reference](configuration.md#session-ordering), including delayed
RESP3 pushes, snapshot visibility, PUBLISH costs and sampled DBSIZE/INFO counts
(`DBSIZE NOW` is exact).

## Atomicity and scripts

`atomic 1` (the default since 1.1.2) enables grouped epoch-MVCC for ordinary
multi-key mutations. With `atomic 0`, ordinary multi-shard mutations can expose
intermediate states. Transactions and
staged cross-shard scripts have their own group admission even at `atomic 0`.
Read cuts select retained MVCC versions; they are not a general snapshot
promise against unversioned plain writes.

Scripts use `busy-reply-threshold` (alias `lua-time-limit`) to become eligible
for BUSY replies; the former VM-instruction limit is removed. Explicit kills
remain subject to write safety. Cross-shard scripts claim declared keys and
use bounded private state; resource limits or crossing writes can still prevent
completion. The [release notes](RELEASE-1.1.md) record remaining BUSY, notification,
and durability differences. See
[ordering and atomicity](ARCHITECTURE.md#ordering-and-atomicity) and
[configuration](configuration.md#threads-placement-and-execution) for details
and limits of the concurrency contract.

## Persistence and memory

Snapshot and AOF files use TomoKV's own formats. Whole Redis RDB/AOF files
cannot be loaded as native persistence. `DUMP`/`RESTORE` provide a Redis RDB
value codec for supported encodings; this does not provide whole-file
interchange. Native recovery preserves logical database mappings.

Eviction accounting, compact representations, and some diagnostic fields differ
from Redis. `maxmemory` divides a data budget among shards and is not a process
RSS cap. INFO values and their accounting boundaries are documented in the
[INFO reference](info.md).

## Configuration round-tripping

Start with [tomokv.conf](../tomokv.conf). The
[Redis configuration inventory](configuration.md#accepted-redis-compatibility-settings)
distinguishes active, stored and inert-only settings.
Unknown boot options cause startup to fail. The runtime CONFIG table is a
subset of boot options; some settings are immutable and must be supplied at
startup. See the [configuration reference](configuration.md) for the accepted
names, values, defaults, and mutability.

`CONFIG REWRITE` requires a startup configuration file. It quotes values and
preserves original directives outside the runtime table, but it does not
export CLI-only placement overrides such as `--ratio`. Encoding aliases share
their canonical setting. Several count and byte thresholds use 32-bit bounds;
acceptance of a Redis spelling does not imply Redis's full numeric range.

## Verification

The [publication gates](gates.md) include differential tests against a pinned
Redis 7.4 source tree and server, along with protocol, persistence, transaction,
and concurrency batteries. Their oracle and fixture files remain in `tests/`.
