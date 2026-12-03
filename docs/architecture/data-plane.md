# Data plane

The [architecture overview](../ARCHITECTURE.md) describes storage, execution,
and concurrency in detail. This guide follows a request through the server
and identifies the lifetimes that must remain distinct.

## Routing and ownership

TomoKV hashes the whole key, including braces, and routes it through a fixed
bucket-to-shard mapping. This is not Redis Cluster hash-tag routing. Shard
identity is stable; the executor owning a shard can change at runtime.

The connection thread parses commands from its receive buffer, resolves
command metadata and keys, and dispatches work to the shard owner. Tasks name
an operation in the connection's reorder buffer rather than copying the full
request. Ordinary requests use task lanes in both thread modes, including
self-owned work in fused mode. Eligible local reads are an explicit bypass.

Executors check ownership before accessing a store. Work carrying a stale
route is forwarded to the current owner. Shard migration quiesces affected
execution, adopts owner-local retirement and notification state, then publishes
the new route. See [shard.h](../../src/core/shard.h),
[server.h](../../src/core/server.h), and [ex_loop.h](../../src/core/ex_loop.h).

## Records and reads

[FlatStore](../../src/store/flatstore.h) uses an open-addressed table with
compact slot words, tags, and object pointers. A hash/tag match is a filter;
key length and bytes establish identity. Strings and collections have distinct
representations and command handlers.

With read-local armed, string replacement publishes immutable objects and
retains their predecessors through QSBR. Ordinary armed byte overwrite is refused, but aligned integer/deadline word
updates remain a reader-contract concern.
Eligible GET/MGET commands run on the fused connection thread; unsafe or conflicting
reads use owner execution. Capacity admission defers work when the local lane
is full. Production takes one local attempt and demotes on failed safety
validation. Topology and multi-key sequence validation remain on the operation
path; see [local reads](../ARCHITECTURE.md#local-reads) for the remaining
contract concern.

Cross-shard execution uses scatter/gather. Grouped MVCC controls logical
visibility separately from physical installation of candidate records. A
registered read cut selects visible versions; commit and abort cleanup retain
objects until no relevant reader can use them. See
[ordering and atomicity](../ARCHITECTURE.md#ordering-and-atomicity).

## Request records

Each request record is 64-byte aligned with a 384-byte stride in 1.1.6. A
connection's 64-slot reorder buffer allocates eight-record chunks as needed:
3,072 bytes per chunk, up to 24,576 bytes of records before allocator overhead.
Slots are reused in sequence, so even a depth-one connection can eventually
allocate all eight chunks. Buffered reply bytes have a separate lifetime and
are subject to the configured output limits.

## Three completion boundaries

1. **Execution completes.** An owner publishes an operation's result. Operations
   for a connection can complete out of order.
2. **The reply retires.** The connection's reorder buffer exposes only the
   contiguous completed prefix. Reply bytes enter connection-owned writeback
   state; the operation slot can then be reused.
3. **The send completes.** Transport completion advances a separate byte
   frontier. Borrowed value storage must remain alive until its send lifetime
   ends, even after the original operation has retired.

Receive arguments also have a lifetime: buffer compaction and growth must wait
until no outstanding operation or kernel receive refers to the old storage.
See [conn.h](../../src/net/conn.h), [rob.h](../../src/net/rob.h),
[wb.h](../../src/net/wb.h), and [io_loop.h](../../src/core/io_loop.h).

## Transport and persistence

io_uring is the default network backend; epoll is explicitly selectable. The
connection thread parses and sends in both split and fused modes. TLS state
belongs to that connection, with kernel TLS attempted where supported.

Snapshots and append-only persistence coordinate with owner execution. AOF
ordering and durability receipts can affect reply eligibility; native file
formats remain separate from the Redis value codec used by DUMP/RESTORE. See
[persistence](../ARCHITECTURE.md#persistence-and-side-effects) and the
[configuration reference](../configuration.md#persistence-databases-and-memory).
