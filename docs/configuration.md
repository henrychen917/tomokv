# Configuration

The native option tables follow `src/core/config.h`, the runtime CONFIG table
in `src/cmd/t_server.cc`, and [tomokv.conf](../tomokv.conf). The compatibility
inventory below also covers `src/core/redis_config_compat.inc`. The parser
(`parse_config_args`), CONFIG registry and named consumers determine behavior.
See [INFO](info.md) for telemetry.

Pass the config file as the **first positional argument**, then CLI overrides:
`./build/tomokv tomokv.conf --port 7000`. File lines use
`name value...`; only a trimmed line beginning with `#` is a comment. Single and
double quotes follow the loader's Redis-style token grammar; double quotes
recognize escapes including `\xHH`. Physical lines have no length cap and no
backslash continuation. An entire comment line is ignored, including bytes beyond
a read-buffer boundary. Generic Redis integer settings require canonical decimal;
memory settings accept an empty value or bare unit as zero. CONFIG SET rejects
repeated parameter names and validates the complete update before changing values.

**R** marks a Redis-compatible name/grammar; the row explicitly records TomoKV
limits or differences in behavior, defaults, and mutability. It is not a claim
of complete Redis equivalence. **T** marks a TomoKV-only directive/alias.
**Live** means CONFIG SET is supported; **Boot/GET** means CONFIG GET reports it
but SET refuses it; **Boot** means absent from the CONFIG table. INFO `—` means
no direct setting field; where useful, a row explicitly labels a related counter.
Use CONFIG GET for values without an INFO setting field.

Grammar shorthand: **u32** = unsigned decimal 0..4294967295; **u64** = unsigned
decimal 0..18446744073709551615; **i64** = signed decimal -9223372036854775808..
9223372036854775807. **Memory** = decimal bytes (optional `b`), decimal `k/m/g`,
or binary `kb/mb/gb`, case-insensitive. It accepts no signs or surrounding
whitespace; overflow follows the parser's unsigned saturation/multiply behavior. Encoding and stream exceptions
are specified below. Use Redis's yes/no spellings for shared boolean settings;
CONFIG SET also requires yes/no for these boolean settings.

## Threads, placement, and execution

Each worker handles both connections and shard ownership. Omit `thread-mode` or use `1s` or `fused`. Both `ifid@CPU` and `ex@CPU` select a worker. Retired partition and controller directives are rejected, including zero-valued settings.

Automatic placement prefers separate cores to sibling threads. The worker
count stays fixed after boot. It is bounded by the allowed CPUs, the CPU
quota rounded up, 128 and the number of workers whose estimated startup
cost fits 1/32 of available memory. At least one worker starts. The estimate
excludes the program image and includes the read-local queues and shard
filters when enabled. In [the machine tests](PORTABILITY.md), the default
configuration started 13 workers under a 512 MiB limit on C3 and 63 under
a 4 GiB limit on C4.

When the CPU quota or memory budget leaves eligible CPUs unused, workers float
within the mask so that the kernel can place them alongside other processes.
The 128-worker ceiling alone does not disable pinning. An explicit `--place`
list sets the worker count, order and CPUs. With `--no-pin` workers can use
the mask on any machine. Check `fused_threads`, `pin_threads`, `thread_cpus`
and each worker's kernel affinity. There is no IO/executor ratio or role switch.

| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `thread-mode` | T | `1s` or `fused` | `1s` | Boot/GET | `thread_mode` | Every selected worker runs IO and worker logic. |
| `place` | T | Comma-separated `ifid@CPU` or `ex@CPU` | Derived from allowed CPUs | Boot | `thread_cpus` | Both spellings select fused workers. |
| `TOMOKV_L3_DOMAINS` (environment) | T | Groups separated by `,`; in a group CPUs or ranges `a-b` joined by `+` | Unset: read from the system | Boot | `thread_cpus` | Declares which CPUs share a cache, for machines that do not report it. Only the listed CPUs get workers. Each CPU once, all inside the allowed set; anything else stops the boot. |
| `shards` | T | `-1` or integer 1..256 | `-1` | Boot | `shards` | Restore the recorded count on recovery. Fresh data uses min(8 × workers, 256). |
| `shard-home` | T | Complete comma-separated `shard:executor_tid` map | Round-robin | Boot | `shard_home`; `shard_owners` (current) | Dense placement thread IDs, not CPU IDs; empty workers allowed |
| `no-pin` | T | Valueless CLI switch | Absent: pinned, unless a quota or the memory leaves CPUs without a worker | Boot | `pin_threads` | Disable worker pinning and CPU-directed listener placement. |
| `read-local` | T | u32, 0 or 1 | `0` | Boot/GET | `read_local` | Eligible GET, MGET and eight hash reads run on the parsing worker. Shards share a server-wide cache budget for hash images (`hash_view_limit`). A hash gets an image when its replies have paid for it. A view covers up to 8,192 fields and a local copy up to 64 KiB. |
| `strict-order` | T | u32, 0 or 1 | `0` | Boot/GET | `strict_order` (only at 1); `tomokv_engine` and `strict_*` from the strict engine | `1` selects the strict engine linked into `tomokv` (in-process, at boot) and requires `atomic 1`, `thread-mode 1s` and a mounted `/proc`: each connection's writes take effect for every client in the order sent, a write reply means the write is visible to every client, pipelined reads of different keys stay unordered, and multi-key reads observe one instant. `0` orders key conflicts; acknowledged writes can remain invisible to snapshot readers while another atomic commit is in flight. Boot-only, not runtime mutable. See [session ordering](#session-ordering) and [strict order](ARCHITECTURE.md#strict-order). In both modes RESP3 pushes arrive when the observer drains its inbox: a later-write reply may precede an earlier-write push (Redis appends pushes synchronously). |
| `reorder` | T | u32, 0 or 1 | `0` | Boot/GET | `reorder` | Workers set [long reads](ARCHITECTURE.md#long-commands) aside while they serve short commands, and take turns between the two. The turns begin equal. The server then [gives short commands more time](design/long-reads.md#how-the-time-is-shared) as long as they gain more by it, in percent, than long reads lose. A read whose work grows with its key counts as long from the time of four cheap commands on. If it takes less than 32 of them, it is set aside only [while the short commands get more done](design/long-reads.md#medium-reads) that way. |
| `key-lb` | T | u32, 0 or 1 | `1` | Boot/GET | `key_lb` | A worker with lastingly more to do than another one [gives a shard away](ARCHITECTURE.md#runtime-rebalancing) when that saves more waiting than the move costs. Work on unrelated shards continues. |
| `client-lb` | T | u32, 0 or 1 | `1` (1.1.6 to 1.2.1: `0`) | Boot/GET | `client_lb` | The same rule also moves connections off a worker that has more to do than others and that shards alone cannot relieve. Over a network card a connection [stays at home](design/balancing.md#connections-over-a-network-card) up to twice the work of another worker. With 0 every connection stays on the worker that took it in. |
| `hash` | T | `mix64` or `siphash` | `mix64` | Boot | `hash` | Select key hash implementation |
| `zc-min` | T | `0` or 1..4294967295 bytes, `-1` at boot only | `2048` | Live | `zc_min`, `zc_effective` | Off, a fixed minimum for worker GET and MGET loans, or a minimum measured at boot. |
| `embed-max` | T | Memory, 0..4294967295 bytes | `1024` | Live | — | The longest string that is stored in one block with its key; 0 never. A change holds for values written afterwards. See [string layout](#object-encoding-and-string-layout). |
| `atomic` | T | u32, 0 or 1 | `1` (1.1.1 and earlier: `0`) | Live | `atomic` | Enable grouping for ordinary multi-key mutations. EXEC, cross-shard scripts and default-engine scatter reads share the [admission window](#atomic-admission) at either setting. |

### Upgrading to 1.3

Keep earlier runs and their argument lists with the earlier executable.
Remove the following directives from 1.3 files and CLI plans. Each fails at
startup, including explicit zero. CONFIG GET omits these names, CONFIG SET
reports an unknown option and REWRITE emits none of them.

| Retired setting | Release behavior |
|---|---|
| CLI `--pass-requests` | Parser credit follows task queue capacity and is the same in every pass of every worker. A resumed connection keeps its position. |
| CLI `--uring-recv-ring` | Eligible plain TCP on io_uring starts with one provided page and grows with circulation. A direct receive bridges shortages. Unsupported rings fall back to single-shot. Legacy zero used a 512 × 4 KiB pool. |
| CLI `--wb-policy`, `--wb-small-pipe`, `--wb-complete-wait-us`, `--wb-complete-visits` | Both engines send the replies of commands that arrived together in one send. A batch with a late member (blocked, long, behind a long command, or the reply window is full) releases what is ready. A gap, persistence fence or insufficient output room can delay progress. No timer and no threshold of bytes or visits decides. See [the reply path](ARCHITECTURE.md#command-and-reply-path). |
| CLI `--accept-balance` | All listeners count installed clients and pending reservations. TCP, TLS and Unix clients can be handed off before installation. |
| CLI `--net-incoming-cpu` | Pinned listeners use CPU placement. A new connection goes to the worker on whose core its packets arrive, unless that worker has more than twice the work of the one with the least. Then, and without such a worker, the one with the least work gets it, the nearest first. Work is the number of connections, and what a worker with busier shards has [more to do](ARCHITECTURE.md#runtime-rebalancing). |
| CLI `--net-busy-poll-us`, `--net-prefer-busy-poll` | Workers use the network engine's ordinary wake path without registering busy polling. |
| CLI `--key-lb-damping` | The key planner derives movement from observed costs. `key-lb` still enables it. |
| `embed-budget` | Refused at boot. The setting for this is `embed-max`, a length instead of a percentage. |

Keep `shards`, `shard-home`, `place`, `no-pin` and `hash` for explicit topology
and routing. A requested count or routing scheme incompatible with persisted
data fails validation. Recovery can redistribute workers across a different
worker count while retaining the stored shard identities. To reproduce a particular layout, specify the shard count explicitly.

### Atomic admission

A write group keeps [versions](design/versions.md). A scatter read keeps
space for answers until the worker can assemble them. Too little work in
flight leaves workers idle. Too much can push the answers and versions out
of cache. The server [tries two limits](design/multi-key-commands.md#how-much-may-be-open)
on running work and measures the work done with each. There is no setting.

The limit applies separately to each parsing worker. Groups count their
keys, scripts their declared keys, EXEC its queued commands and FLUSH one.
An EXEC waiting in line behind an older key claim returns its charge
until its last claim is placed. It takes the charge back even above the
limit. The transaction remains in `open_groups` throughout the wait.
In the default engine a key-directed scatter read such as MGET counts its
keys even with `atomic 0`. Strict readers keep their separate cut slots.

An empty worker admits a whole parse visit even if it exceeds the limit.
A frame refused for room stays in the input buffer and joins the worker's
line. The oldest eligible frame gets the next turn. A barrier such as
a save can hold groups back while reads use available room. If nothing
returns for twice the last measured round trip, another batch can enter.

`INFO stats` reports the following fields.

| Field | Meaning |
|---|---|
| `atomic_inflight` | Open groups. A read receipt adds no group activity. |
| `multikey_window` | Search position in `batches`, current probe or resting `limit_keys`, steps `raised` and `lowered`, search active (`trying`), total time in completed searches (`search_us`) |
| `multikey_window_thread_N` | Worker N's `limit_keys`, `open_groups`, `open_reads`, `stalls`, extra turns granted by patience (`hung`) and measured round trip (`took_us`) |
| `atomic_window_stalls` | Sum of per-worker `stalls`. Counts attempts refused for room or an older eligible frame. A barrier alone adds none. |
| `io_capacity_waits` | Joins of the worker's capacity queue, including a barrier or a full worker inbox. A connection already queued adds no join. |

Write EXEC and ordinary writing cross-shard scripts claim their declared key
sets before running commands. EXEC coordinates placement and WATCH validation.
Cross-shard scripts keep one-wave PLACE and run Lua on the coordinator worker.
Script calls that only read run without claims, and so do those of a script that did not
write the last time; if one of these writes, it runs once more, with claims. A
crossing blind group can force placement to restart. The refused command keeps
its turn: later multi-key writes on its keys wait behind it, so a continuous
write load cannot hold it back for good. There is still no bound in seconds.
With `atomic 1`, multi-shard MSETNX, DEL and UNLINK claim their keys in the same
way, so a pipeline's next command waits for each of them.
See [Ordering and atomicity](ARCHITECTURE.md#ordering-and-atomicity).

The default is `atomic 1` since 1.1.2: ordinary multi-key mutations are
grouped. At `atomic 0`, ordinary multi-shard mutations still lack group-wide atomic
visibility, even when an MSET races a claim-first script. Use `atomic 1` for
that guarantee. EXEC and scripts retain their own admission machinery at
both settings. During a background save, a connection's later multi-key tasks
wait behind its earlier held writes on each worker.

### Pinning and local reads

The file-only spelling `pin yes` leaves the default alone; `pin no` translates
to the valueless `--no-pin`. A later `pin yes` does not undo an earlier `pin no`. `--help` prints usage and exits; it is not a knob.

Read-local requires `--read-local 1`. A quota refusal or full lane **defers the frame,
never demotes it**: bytes remain unconsumed until lane work drains. Safety/ordering failures can still require worker
execution. RYOW uses the connection's live write-ring predicate, including its
arming fence, precise hashes/keysets and conservative overflow generation. See [Local reads](ARCHITECTURE.md#local-reads).
`read-local 1` also serves `HGET`, `HMGET`, `HGETALL`, `HKEYS`, `HVALS`,
`HEXISTS`, `HLEN` and `HSTRLEN` from immutable hash views. A view can
contain at most 8,192 fields. The directory and views share the per-shard
`hash_view_limit` byte budget reported by INFO. The worker responsible for
the key handles hashes with field expiry, reads without a current view and
reads that would copy more than 64 KiB. See [how views are built](ARCHITECTURE.md#local-reads).
With `read-local 0` the server allocates no local queue or view cache.

With `reorder 1` short commands can pass an unrelated long read with local
reads off or when the short commands include both GETs and SETs with local
reads on. In the latter mode GETs alone already bypass the long read.

### Session ordering

The default `strict-order 0` applies to the whole server, with read-local either
off or on. Commands on the same key keep their order,
and a connection always reads its own writes unless another client changes that
key. Commands on different keys may take effect out of order in a pipeline,
as in Dragonfly; Redis preserves connection order. Replies retain request order.
Whole-keyspace and session commands keep their place, including DBSIZE, KEYS,
SCAN, FLUSH*, SWAPDB, SELECT, MULTI/EXEC, PUBLISH, WAIT and zero-key scripts.
PUBLISH waits for earlier commands and later non-publication commands wait for it;
consecutive publications can deliver to different channels in either order.
Pipelines mixing writes and PUBLISH are slower while subscribers exist.

For a coherent multi-key observation use MULTI/EXEC or a script. With
`atomic 1`, MGET sees an atomic write whole, but independent writes from
another client can appear in either order. Disabling atomic cross-shard writes
removes the grouping guarantee for ordinary mutations such as MSET. Ordering DBSIZE does
not make its plain count exact: DBSIZE and INFO keyspace counts are published
per batch, so `SET newkey; DBSIZE` can return the old count, and with `atomic 1`
a count can briefly include keys of a multi-key write that is applied but not yet
decided (or of an MSETNX about to be refused). `DBSIZE NOW` is exact: it counts
the versions visible at its cut. In strict mode DBSIZE and INFO keyspace count
at one instant.

Default mode can acknowledge a write while other clients' snapshot reads still
cannot see it, for as long as another atomic commit is in flight. In both modes
RESP3 pushes arrive when the observer's thread drains its inbox, so a reply
reflecting a later write can precede an earlier write's tracking invalidation,
keyspace event or pub/sub push. Strict PUBLISH also waits behind earlier
events from the sender. See [delivery limits and examples](../README.md#differences-from-redis).

**Strict order.** `strict-order 1`, given as a flag or in the configuration
file, selects strict session order for the whole server. The rules, the litmus
table and the expected costs are in [ARCHITECTURE.md](ARCHITECTURE.md#strict-order).
In short, strict order guarantees that:

- a connection's writes take effect for every client in the order they were
  sent, including pipelined writes to different shards, multi-key MSET, DEL and
  UNLINK, MULTI/EXEC and scripts, and a write's reply means that the write is
  visible to every client;
- order established by waiting for a reply carries across connections and
  clients, including hand-offs outside the server; every key is sequentially
  consistent, and overwriting a value orders like reading it;
- multi-key reads observe one instant: MGET, EXISTS and TOUCH, SUNION, SINTER,
  SDIFF, SINTERCARD, ZUNION, ZINTER, ZDIFF and ZINTERCARD without STORE, LCS,
  PFCOUNT, SORT without STORE and SORT_RO, XREAD, read-only MULTI/EXEC, EVAL_RO,
  EVALSHA_RO, FCALL_RO, KEYS, DBSIZE, RANDOMKEY and INFO keyspace. They never
  return part of an atomic command, nor a connection's later write together with
  an older value of a key it wrote earlier;
- PUBLISH and SPUBLISH start only after the connection's earlier writes are
  visible to every client, and an EXEC aborted by WATCH replies only after the
  aborting write is visible to every client.

Strict order does not:

- order pipelined reads: reads of different keys in one pipeline, a read
  pipelined after a write to another key and a write pipelined after a read of
  another key may take effect in any order (wait for the reply where order
  matters);
- change the RESP3 push timing described above;
- make a SCAN traversal a snapshot (each SCAN call is one instant);
- place expiry or eviction in any connection's order: they are deletions made by
  the server (once a read has observed a key as expired, later reads do not
  return it);
- cover server state or diagnostics: CONFIG, SCRIPT, FUNCTION, ACL, CLIENT,
  DEBUG, and MONITOR, which shows commands when they are parsed.

Strict order requires `atomic 1` and `thread-mode 1s`. `tomokv` refuses
`strict-order 1` with `atomic 0`. Both ordering engines reject `2s` and `split`.
Remove `ratio` and `flip-auto` directives, even when the latter is zero.
`strict-order` is boot-only. It is readable with
`CONFIG GET strict-order`, and `CONFIG SET` refuses it as immutable. While
strict, `CONFIG SET atomic 0` is refused (`ERR strict order requires atomic 1;
cannot CONFIG SET atomic 0`).

There is one executable. `tomokv` holds both engines: the default engine and the
strict engine (the same sources built with strict ordering, in their own
namespaces). After resolving the configuration file and command line,
`tomokv --strict-order 1` selects the strict engine in the same process, before
any thread, listener or table exists: it reads its original argv from
`/proc/self/cmdline` (so `/proc` must be mounted), runs the strict engine's
static initializers and enters its `main`, which parses the configuration again
with the strict engine's parser and keeps every strict refusal above. Nothing is
executed or installed beside `tomokv`: there is no `tomokv-strict` executable,
no re-exec and no `TOMOKV_STRICT_REEXEC` marker (a caller-set value is ignored).
The version banner is the same in both modes (it is printed before the
configuration is read). INFO server reports `tomokv_engine:strict` in strict mode
(the replacement for the former `tomokv_executable:tomokv-strict`; absent in
default mode), and `executable` is the `tomokv` path in both modes. With strict
order off, `atomic` retains its existing boot and runtime behavior, and the
default engine is the same code as the former default executable (see
[one executable, two engines](ARCHITECTURE.md#strict-order)). `make` builds the
one release executable; `make asan` and `make tsan` build sanitizer executables
that also hold both engines. A `tomokv` linked from another build root without
`TOMO_STRICT_ENGINE_LINK=1` holds only the default engine and refuses
`strict-order 1` at boot (`this image was linked without the strict engine`).
`make install PREFIX=/path` installs `tomokv`.

The strict engine adds these INFO server fields. Counters are totals since
boot, summed over threads.

| Field | Meaning |
|---|---|
| `strict_order` | `1` |
| `strict_gate_checks` | Writes checked against their connection's previous write, once per write and worker |
| `strict_gate_parks` | Commands deferred on a worker: writes whose predecessor was not yet performed, and later same-key commands of that connection waiting behind them |
| `strict_gate_polls` | Deferred commands examined by the workers' per-pass polls (a worker re-checks its deferred commands on every pass; busy workers receive no wake-up messages) |
| `strict_sleep_registrations` | Registrations of a worker, before it sleeps, on a connection whose deferred commands it holds |
| `strict_wakes_completer`, `strict_wakes_io`, `strict_wakes_m` | Wake-ups of a registered sleeping worker by the predecessor's completion, by its IO thread after retirement, and by the committed prefix advancing |
| `strict_gated_tasks`, `strict_peak_gated_tasks` | Commands deferred now; sum of the per-worker peaks |
| `strict_gate_wait_us_bucket_0` … `strict_gate_wait_us_bucket_31` | Park durations: bucket 0 counts waits under 1 µs, bucket b ≥ 1 counts waits from 2^(b−1) µs up to 2^b µs, bucket 31 everything longer |
| `strict_stall_age_us`, `strict_stall_client`, `strict_stall_op`, `strict_stall_owner`, `strict_stall_cmd` | The oldest parked command: age, client id, operation id, worker thread and command name (`0` and `none` when nothing is parked) |
| `strict_m_hold_ticket` | Non-zero while `DEBUG STRICT-M-HOLD` holds the committed prefix |
| `strict_mkread_attempts` | Multi-key read attempts (one per collection, optimistic or claimed) |
| `strict_mkread_retries` | Optimistic attempts whose check found a returned key changed |
| `strict_mkread_fallbacks` | Attempts that read under read claims after one failed optimistic collection. [Keyed reads](ARCHITECTURE.md#strict-order) can start with claims |
| `strict_mkread_lean_single`, `strict_mkread_lean_remote`, `strict_mkread_lean_owner`, `strict_mkread_lean_vremote` | The optimistic MGET/EXISTS/TOUCH reader: accepted attempts on one shard, accepted by the remote check alone, and accepted after a worker validation round; and remote acceptances that validated a versioned key |
| `strict_order_m`, `strict_order_m_drawn` | Committed prefix of atomic tickets; tickets drawn |
| `strict_order_m_ring_overflows` | Commit-ring overflows |
| `strict_order_waits_ack_watermark` | Reply-retirement passes that stopped at a write not yet covered by the committed prefix |
| `strict_order_waits_publish` | EXEC or PUBLISH admissions held until the connection was quiescent while keyspace notifications or client tracking were armed |
| `tomokv_engine` | `strict` (replaces the former `tomokv_executable:tomokv-strict`) |
| `strict_order_waits_unfinished`, `strict_order_waits_watermark`, `strict_order_local_inline_hits`, `strict_order_local_inline_fallbacks` | Retained for compatibility; always `0` in the strict engine |

Multi-key read attempts, failed checks and claimed fallbacks are counted by
the three `strict_mkread_*` fields; they are also included in the INFO stats
fields `atomic_txn_attempts`, `atomic_txn_retries` and `atomic_txn_readonly`.
A multi-key read is checked only against changes to the keys it returned (see
[strict order](ARCHITECTURE.md#strict-order)). A worker
whose oldest parked command is at least 100 ms old logs
`strict IOP stall: age_us=... client=... op=... command=... …` at most
once per second. With debug commands enabled, `DEBUG ORDER` prints the gate,
stall and committed-prefix fields, `DEBUG STRICT-HOLD <client-id> <shard> on|off` parks
that client's commands for one shard, and `DEBUG STRICT-M-HOLD on|off` holds the
committed prefix; these are test commands.

Output service and reordering provide no wall-time latency guarantee.

## Network and TLS

Userspace TLS uses a 64 KiB BIO in each direction (`TlsConn::kBioBytes`).
`SSL_CTX_set_session_cache_mode`, `SSL_CTX_sess_set_cache_size` and
`SSL_CTX_set_timeout` establish the effective cache at boot.
The default cipher lists retain the complete OpenSSL/system default set, with AES-GCM
first. TLS session caching follows Redis 7.4 defaults (enabled, 20480 sessions,
300 seconds). TLS authentication policy is mutable; the context settings remain boot-only; Redis TLS key/password,
client identity, DH-file and session-cache compatibility knobs are stored only.
Changing those compatibility values does not reconfigure the TLS context.
TomoKV attempts kernel TLS offload automatically and falls back to OpenSSL; there is no `tls-ktls` switch. TLS 1.2
can offload both TX and RX. TLS 1.3 retains OpenSSL's receive record layer so
KeyUpdate and other post-handshake messages cannot enter the RESP parser. TomoKV
does **not** install a TLS 1.3 RX key from the initial client traffic secret or
promote TLS 1.3 to its raw receive path. With OpenSSL 3.0 this means userspace RX;
if a newer OpenSSL installs RX itself, its record layer remains responsible for
control records and re-keying.

TLS 1.3 TX offload is retained when OpenSSL and the kernel support it. On OpenSSL
3.0/3.1, TomoKV reinstalls the TX key on requested KeyUpdates using the updated
server traffic secret; this requires a kernel that supports replacing `TLS_TX`
keys on an established socket. AES-128-GCM, AES-256-GCM, ChaCha20-Poly1305 and
AES-128-CCM are covered. A failed reinstall closes the connection before further
application writes and reports `kTLS TX re-key failed`; kernels without TX re-key
support cannot claim TLS 1.3 KeyUpdate compatibility with TX offload. OpenSSL
3.2+ owns TX re-keying in its record layer. Software TLS needs no kernel TLS
support and keeps the same RESP behavior.
`INFO STATS` exposes cumulative `tls_ktls_rx_declined_13` (successful socket-BIO
TLS 1.3 handshakes retained by OpenSSL) and `tls_ktls_tx_rekeys` (successful TX
reinstalls by TomoKV's OpenSSL 3.0/3.1 compatibility path). Neither counts failed
handshakes. `tls_ktls_active` still means **bidirectional raw offload**, so a TLS
1.3 TX-only connection contributes to `tls_ktls_fallback`, not that gauge.
Paper wording for the OpenSSL 3.0 build, after the directed kernel checks pass:
“TLS 1.2/1.3 with kernel TLS TX offload on kernels supporting TX re-keying; RX
offload for TLS 1.2, with TLS 1.3 RX and KeyUpdate handled by OpenSSL.” Do not
claim TomoKV implements TLS 1.3 RX offload with re-key handling. See
[tls.cc](../src/net/tls.cc) and the directed [KeyUpdate witness](../tests/ktls_keyupdate.cc).
Inline requests have Redis's fixed 64 KiB `PROTO_INLINE_MAX_SIZE` bound and close with `ERR Protocol error: too big inline request`. A longer line is refused also when its end has arrived already; Redis then runs it. Redis 7.4 does not expose a `proto-max-inline` CONFIG option. TomoKV's receive cursors remain 32-bit even when `client-query-buffer-limit` is set above that representation limit.
| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `port` | R | Integer 0..65535 | `6379` | Boot/GET/SET | `tcp_port` | Plain TCP listener; 0 disables it |
| `bind` | R | Whitespace-separated address list at boot; one distinct IPv4 address | `127.0.0.1` | Boot/GET/SET | `bind_ipv6_addresses_skipped` | Boot skips IPv6 addresses with a warning; multiple distinct IPv4 addresses, or no supported IPv4 address, fail. Live rebind uses the supported IPv4 listener. |
| `unixsocket` | R | Path string | Unset | Boot/GET | — | Optional Unix listener |
| `unixsocketperm` | R | Octal mode 0..777 | `0` | Boot/GET | — | 0 preserves umask; otherwise chmod the socket |
| `net-io` | T | `uring` or `epoll` (case-insensitive) | `uring` | Boot/GET | `net_io`, `multiplexing_api` | Network engine also selects uring/syscall persistence. CONFIG GET and CONFIG REWRITE report the configured engine; when an io_uring boot reservation failed and selected epoll, INFO's `net_io` and `uring_boot_fallback` show the effective one. Plain TCP uses multishot recv with an adaptive buffer ring by default; see [receive changes](#upgrading-to-13). |
| `maxclients` | R | Integer 1..4294967295 | `10000` | Live | — | Accept admission ceiling; concurrent acceptors reserve a shared slot atomically before adopting a client. |
| `timeout` | R | Integer 0..2147483647 seconds | `0` | Live | — | Idle normal-client timeout, 0 off; blocked/pubsub exempt |
| `hz` | R | Integer 0..2147483647, clamped to 1..500 | `10` | Live | — | Client cron beats per second and per-beat client share; Redis 7.4 grammar and clamp; `src/core/client_hz.h`. |
| `dynamic-hz` | R | yes/no | `yes` | Live | — | Double effective hz while clients/hz exceeds 200, capped at 500. Each worker goes by its own clients, INFO `hz` by all of them, as in Redis; CONFIG reports the configured hz; `src/core/client_hz.h`. |
| `tcp-keepalive` | R | Integer 0..2147483647 seconds | `300` | Live | — | TCP keepalive for newly accepted clients; 0 off |
| `tcp-backlog` | R | Integer 0..2147483647 | `511` | Boot/GET | — | listen backlog, kernel may cap it |
| `client-output-buffer-limit` | R | Repeated `class hard soft seconds`; memory bytes, seconds 0..2147483647 | `normal 0 0 0`; `replica 256mb 64mb 60`; `pubsub 32mb 8mb 60` | Live | — | Classes normal, replica/slave, pubsub; replica round-trips as slave but is inert |
| `tls-port` | R | Integer 0..65535 | `0` | Boot/GET | — | Independent TLS listener; 0 allocates no TLS context |
| `tls-cert-file` | R | PEM path | Unset | Boot/GET | — | Server certificate chain |
| `tls-key-file` | R | PEM path | Unset | Boot/GET | — | Server private key |
| `tls-ca-cert-file` | R | PEM path | Unset | Boot/GET | — | Trusted client CA file |
| `tls-ca-cert-dir` | R | CA directory path | Unset | Boot/GET | — | Trusted client CA directory |
| `tls-auth-clients` | R | `yes`, `no`, `optional` (case-insensitive) | `yes` | Boot/GET/SET | — | Require, omit, or optionally verify client certificates |
| `tls-protocols` | R | Quoted space-separated TLSv1/TLSv1.1/TLSv1.2/TLSv1.3, case-insensitive | Empty → TLSv1.2 + TLSv1.3 | Boot/GET | — | Allowed protocol versions |
| `tls-ciphers` | R | OpenSSL cipher-list string | Empty → OpenSSL defaults, AES-GCM first | Boot/GET | — | TLS ≤1.2 cipher list |
| `tls-ciphersuites` | R | OpenSSL TLS 1.3 suite-list string | Empty → OpenSSL defaults, AES-GCM first | Boot/GET | — | TLS 1.3 suites |
| `tls-prefer-server-ciphers` | R | `yes` or `no` (case-insensitive) | `no` | Boot/GET | — | Prefer server cipher order |

All acceptors reserve against one `maxclients` ceiling before allocation.
Pending handoffs count. The descriptor limit also has to cover the server's
own reserve. The kernel's table for that many descriptors is there from the
start, at 8 bytes each. `client_cron_pass` visits floor(local clients / effective hz),
with a minimum of five or all remaining clients when fewer. Dynamic frequency
changes service cadence while CONFIG GET continues to show configured hz.
Each worker has a cron of its own. After its last work it goes once round its
clients and rests until something happens or the time of a client runs out
(`timeout`, a soft output limit), so an idle server does not wake for it.

Output limits apply separately to normal and pubsub clients. The replica
clause round-trips without a replica transport. Staged output and retained
loans count, all but the first 16 KiB of a client: Redis does not count the
fixed reply buffer of that size either, so a tiny limit leaves a client that
reads its replies usable. Hard closes at or above the limit. Soft closes after continuous
excess longer than the interval. Zero disables the corresponding threshold.

Without a limit the unread replies of all clients may still not take more than
the machine has. The server reads what the system can give at every beat of the
client cron, and once more before it refuses a reply: the available memory of
the host, and what every enclosing control group has left under its limit, both
with the file cache that can be taken back. Replies may grow by that much and
no further. When a reply finds no room, the client that holds the most is
disconnected, by the rule of `maxmemory-clients` below, and the reply is served
from its memory. Values on loan (`zc-min`) do not count for this choice, for
they stay in the keyspace when the client goes. `CLIENT NO-EVICT ON` exempts a
connection. If the clients that may go hold less than is missing, nobody goes for
it, and the connection that asked is closed: its command may have run, and an
error cannot take the place of the reply. The log names each connection with
the figures, and INFO counts both in `client_reply_memory_disconnections`.
Small replies are always served. INFO shows what is held and
how far it may grow as `mem_client_replies` and `mem_client_replies_limit`. A
value on loan (`zc-min`) takes no memory for its reply and counts only against
its client.

`maxmemory-clients` limits aggregate client allocations. It accepts a byte
count with optional memory suffix or a percentage of the current `maxmemory`.
Zero disables client eviction. A percentage has no effect while `maxmemory`
is zero. Changing either setting updates the effective limit shown by
`INFO SERVER` as `maxmemory_clients_limit`.

Above the limit the server closes the largest eligible client by its last
published allocation, rechecking its charge on its own IO thread. Closing
storage remains charged until teardown. `CLIENT NO-EVICT ON` exempts a
connection from this choice. The per-class output limits still apply.
A client's allocation includes the values that its unread replies have on loan,
as Redis counts its copies of them.
`CLIENT LIST` shows the allocation as `tot-mem` and pending output as `omem`.
The arguments of commands in progress are part of `tot-mem`, and `argv-mem`
names them: TomoKV parses ahead, so it is the sum over all commands of the
connection that are parsed and not answered, where Redis has one at a time.
While the setting is zero, `tot-mem` leaves out what an EXEC, WATCH or UNWATCH
holds between its dispatch to the shard workers and its reply.
The IO workers refresh `mem_clients_normal` and `MEMORY STATS clients.normal`
on client cron and during active passes with a finite limit. `INFO STATS`
reports `evicted_clients` since startup or the last `CONFIG RESETSTAT`.

## Persistence, databases, and memory

The Redis-compatible default is `databases 16`. Paper and benchmark launches set
`databases 1` explicitly to select the single-database image.

| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `dir` | R | Nonempty directory path | `.` | Boot/GET | — | Persistence directory |
| `dbfilename` | R | Nonempty filename without `/` | `dump.tomo` | Boot/GET | — | Snapshot filename; `<dir>/<dbfilename>` auto-loads at boot when AOF recovery supplied no base or increment plan |
| `save` | R | Repeatable positive seconds / u64 changes pairs; empty string disables | `3600 1 300 100 60 10000` | Live | Related: `rdb_changes_since_last_save`, `rdb_scheduled_saves` | Periodic snapshot clauses; first clause in a new source replaces prior source's schedule |
| `shutdown-on-sigint` | R | Space-separated `default`, `save`, `nosave`, `now`, `force` (case-insensitive); `save` and `nosave` conflict | `default` | Live | — | SIGINT shutdown policy; default follows the configured persistence policy, force permits exit after a failed final save |
| `shutdown-on-sigterm` | R | Space-separated `default`, `save`, `nosave`, `now`, `force` (case-insensitive); `save` and `nosave` conflict | `default` | Live | — | SIGTERM shutdown policy, with the same modifier grammar as SIGINT. Runtime Lua checks shutdown at its VM hook; a native handler must return before cooperative shutdown proceeds |
| `appendonly` | R | `yes` or `no` (case-insensitive) | `no` | Live | `aof_enabled` | ON starts an initial background rewrite; OFF drains, fsyncs and closes. Active atomic/persistence/topology transitions currently refuse the switch; see `docs/configuration.md`. |
| `appendfsync` | R | `always`, `everysec`, `no` (case-insensitive) | `everysec` | Live | Related: `aof_fsyncs`, `aof_holds_late` | Both engines hold ordinary writes and dependent reads until sync under `always`. For `everysec` and `no`, strict waits for kernel write and no reply of the default order waits for the log. Under both a worker takes no new command while its records are more than about two seconds late. With AOF enabled and `no`, WAITAOF returns `ERR WAITAOF cannot be used when appendfsync is no: local sync is disabled.` See [recovery and exceptions](../README.md#aof-replies-and-recovery). |
| `appendfilename` | R | Nonempty name without `/` | `appendonly.aof` | Boot/GET | — | AOF name prefix |
| `appenddirname` | R | Nonempty name without `/` | `appendonlydir` | Boot/GET | — | Multipart AOF subdirectory under dir |
| `auto-aof-rewrite-percentage` | R | u32 percent | `100` | Live | Related: `aof_auto_rewrite_triggers` | Growth trigger, 0 disables automatic rewrite |
| `auto-aof-rewrite-min-size` | R | Memory, u64 bytes | `64mb` (67108864) | Live | Related: `aof_current_size` | Minimum size for automatic rewrite |
| `aof-use-rdb-preamble` | R | Only `yes` (case-insensitive) | `yes` | Live, fixed value | — | Base is a TomoKV snapshot, not a Redis RDB; `no` refused |
| `aof-timestamp-enabled` | R | `yes` or `no` (case-insensitive) | `no` | Live | — | Write AOF timestamp annotations |
| `aof-load-truncated` | R | `yes` or `no` (case-insensitive) | `yes` | Live, next AOF load | — | Discard only an incomplete final increment tail, or refuse recovery; older increments remain strict. CONFIG SET stores the next-load policy and CONFIG REWRITE persists it |
| `locale-collate` | R | Locale name (empty selects environment) | `""` | Boot/GET/SET | `locale_collate` | SORT ALPHA without STORE; a locale snapshot per comparison context. |
| `databases` | R | Integer 1..256 | `16` | Boot/GET | Related: `dbN` (Keyspace) | Logical namespaces in the shared store; SELECT 0..N−1 |
| `proto-max-bulk-len` | R | Memory, 1048576..9223372036854775807 bytes | `512mb` (536870912) | Live | — | Redis configuration range; individual frames remain bounded by TomoKV's 32-bit Slice ABI |
| `client-query-buffer-limit` | R | Memory syntax, 1048576..9223372036854775807; zero is rejected | `1gb` (1073741824) | Live | — | Bound on one pending command plus queued MULTI arguments; a command above it closes the connection without a reply, before AUTH too. Complete commands that wait for the parser stay in the socket and close nothing |
| `maxmemory` | R | Memory, u64 bytes | `0` | Live | — | One logical budget for the whole server, from which shards hold leases ([design](design/memory-and-eviction.md)). The idle score occupies five existing header bits. Changing this limit leaves the boot string layout table intact. |
| `maxmemory-policy` | R | `noeviction`, `allkeys-lru`, `allkeys-lfu`, `allkeys-random`, `volatile-lru`, `volatile-lfu`, `volatile-random`, `volatile-ttl` | `noeviction` | Live | — | Eviction policy |
| `maxmemory-samples` | R | Integer 1..64 | `5` | Live | — | Eviction sample width. LRU keeps its order of last uses that fine, up to 8 ([when a key was last used](#object-encoding-and-string-layout)) |

Boot validates the selected AOF plan or snapshot before replay. With no
AOF recovery source it tries the snapshot under `dir`. An absent dataset
allows a fresh start. Invalid or contradictory recovery metadata fails boot.

`maxmemory` is one logical ceiling for the whole server. No shard has a
fixed part of it: each holds a lease, takes more when a write does not fit
and gives back what it does not use ([design](design/memory-and-eviction.md)). A single value
can be as large as the limit. A write is refused only when the server is at
the limit and neither reclamation nor eviction makes room. A write counts
for what it adds; versions that wait for cleanup do not count. Commands that
Redis never refuses for memory, such as DEL and EXPIRE, are never refused.
Zero disables the ceiling. Physical admission still accounts for allocator
demand, retained versions, cloning and process or cgroup headroom.
Expiry combines deadline checks on access with worker maintenance. LFU ages
when sampled. `active-expire-effort`, `lfu-log-factor` and `lfu-decay-time`
are stored compatibility values.

MULTI adds queued payload bytes plus one pointer per argument to query
accounting. CLIENT's `multi-mem` instead reports queued payload and watch
storage. `multi_queue_oom` checks deny-OOM commands before copying and
`multi_exec_oom` checks again when EXEC begins: is the server above
`maxmemory`, and would it be after evicting all that may go? A command without
keys also counts the function libraries, cached scripts and names of
subscriptions. An EXEC that is let in is not asked again. A queue refusal dirties the transaction.
Later clone and physical allocation checks remain independent. BGSAVE
inside EXEC schedules work for persistence cron.

**AOF after a crash in strict mode.** With `strict-order 1` every AOF write
takes a commit-order slot while it is not yet visible to anyone else: a plain
write when its command records it (one slot for all records of a multi-key
command on one shard), an atomic group (MSET, EXEC, script) before its decision
is published. An aborted group's reserved slot is filled by an abort record.
Recovery replays, per writer session, only the writes whose slots form the
contiguous run from the session's start; writes recorded past the first missing
slot are not replayed (`AOF warning: ... commit-order cut: N records ...` at
boot). The restored data is therefore a prefix of the commit order: no write is
restored without every write it followed on its connection or observed.
Publication and sync matter separately.
See [reply gates and recovery](../README.md#aof-replies-and-recovery)
for process crashes, machine crashes and live enable. Default recovery
can restore a later write without an earlier one. After a SWAPDB that
means: a write that followed it can be there while the swap is not, and
is then in the other database. Keep a backup in the old version's format
for downgrade.

## DBSIZE and INFO keyspace publication

In both database images, plain `DBSIZE` and INFO's keyspace section read
per-shard published counters. Each worker publishes at an executor batch boundary:
the count can lag its worker's mutations by **one batch boundary**, with no fixed
wall-clock bound while a worker is busy. A pipeline can observe the preceding
batch's count. With `atomic 1` the published counters also include the keys of
an atomic multi-key write that its workers have applied but whose group is not yet
decided, so a count can briefly include keys that are not yet visible, or keys of
an MSETNX that is about to be refused. `DBSIZE NOW` is TomoKV's exact-on-demand
extension; it scatters to all workers and counts the selected logical database
after earlier dispatched work, counting only the versions visible at its cut.
Neither mode reaps expired-but-resident keys merely to count them. In strict mode
(`strict-order 1`), DBSIZE and INFO keyspace instead count at one instant (see
[strict order](ARCHITECTURE.md#strict-order)).

INFO emits `dbN:keys=K,expires=E,avg_ttl=T,subexpiry=S` for each nonempty logical database. `keys` and
`expires` have the same one-boundary publication lag. `avg_ttl` is a nonnegative
number of milliseconds. Combine the published deadline sums and volatile
key counts across shards, divide once and round down. Subtract the current
time and clamp at zero. A database without volatile keys reports zero.
Elapsed resident keys count until removal. Field deadlines do not enter
this average. A field-expiry indication requests a worker census for
`subexpiry`. A transaction census uses the command's pinned time.

In multi-DB mode each worker publishes dirty physical database rows. INFO
reads one logical-to-physical map, so SWAPDB can relabel published rows
without moving data. See [INFO](info.md) for section and field definitions.

## Collection encodings

Redis encoding settings govern visible representation transitions and
stream trimming behavior. Private growth, index and scan work sizes remain
implementation details. Approximate trimming may retain additional entries.
The encoding rows, aliases, defaults, and source anchors below are generated from
`EncodingConfig` by `python3 tests/docs_drift.py --write`. The drift guard checks
their exact agreement with the source.
**Count64** means canonical decimal 0..9223372036854775807 (no leading `+` or
redundant zeroes). Hash/zset memory limits accept empty strings and bare units
as zero, with a 9223372036854775807 ceiling. Legacy compact aliases instead take
bare u32 decimal, including leading zeroes. Internal collection limits saturate
at u32; a CONFIG update does not eagerly rebuild existing collections.

| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `hash-max-listpack-entries` | R | Count64 | `512` | Live | — | Compact hash entry ceiling; `src/core/config.h:527`. |
| `hash-max-listpack-value` | R | Memory ≤9223372036854775807 | `64` | Live | — | Compact hash field/value byte ceiling; `src/core/config.h:529`. |
| `list-max-listpack-size` | R | Canonical signed 32-bit decimal | `-2` | Live | — | -1..-5: 4/8/16/32/64 KiB; smaller negatives clamp to 64 KiB; nonnegative count with 8 KiB ceiling, 0 allows one element; `src/core/config.h:530`. |
| `set-max-listpack-entries` | R | Count64 | `128` | Live | — | Compact string-set entry ceiling; `src/core/config.h:531`. |
| `set-max-listpack-value` | R | Count64, no memory suffix | `64` | Live | — | Compact string-set element byte ceiling; `src/core/config.h:532`. |
| `zset-max-listpack-entries` | R | Count64 | `128` | Live | — | Compact sorted-set entry ceiling; `src/core/config.h:533`. |
| `zset-max-listpack-value` | R | Memory ≤9223372036854775807 | `64` | Live | — | Compact sorted-set member byte ceiling; `src/core/config.h:535`. |
| `set-max-intset-entries` | R | Count64 | `512` | Live | — | Integer-set entry ceiling; 0 disables intsets; internal cap 1073741824; `src/core/config.h:536`. |
| `hash-max-ziplist-entries` | R | Count64 | `512` | Live | — | Alias of hash-max-listpack-entries; `src/core/config.h:527`. |
| `hash-max-ziplist-value` | R | Memory ≤9223372036854775807 | `64` | Live | — | Alias of hash-max-listpack-value; `src/core/config.h:529`. |
| `list-max-ziplist-size` | R | Canonical signed 32-bit decimal | `-2` | Live | — | Alias of list-max-listpack-size; `src/core/config.h:530`. |
| `zset-max-ziplist-entries` | R | Count64 | `128` | Live | — | Alias of zset-max-listpack-entries; `src/core/config.h:533`. |
| `zset-max-ziplist-value` | R | Memory ≤9223372036854775807 | `64` | Live | — | Alias of zset-max-listpack-value; `src/core/config.h:535`. |
| `hash-max-compact-entries` | T | u32 decimal | `512` | Live | — | Legacy alias of hash-max-listpack-entries; `src/core/config.h:527`. |
| `hash-max-compact-value` | T | u32 decimal bytes | `64` | Live | — | Legacy alias of hash-max-listpack-value; `src/core/config.h:529`. |
| `zset-max-compact-entries` | T | u32 decimal | `128` | Live | — | Legacy alias of zset-max-listpack-entries; `src/core/config.h:533`. |
| `zset-max-compact-value` | T | u32 decimal bytes | `64` | Live | — | Legacy alias of zset-max-listpack-value; `src/core/config.h:535`. |
| `hll-sparse-max-bytes` | R | Memory, 0..4294967295 bytes | `3000` | Boot/GET | — | Sparse HLL promotion cutoff; 0 forces dense on sparse growth |
| `stream-node-max-bytes` | R | Memory, 0..4294967295; empty/bare unit = 0 | `4096` | Live | — | Stream macro-node byte rollover, 0 disables this axis |
| `stream-node-max-entries` | R | Canonical decimal 0..4294967295 | `100` | Live | — | Stream macro-node entry rollover, 0 disables this axis |

Aliases share canonical CONFIG storage. Integer sets have an independent
`set-max-intset-entries` limit. Fresh sets prefer intset, then listpack, then
hashtable according to the first member and size hint. An existing intset
exceeding its integer ceiling goes directly to hashtable; a non-integer
insertion can instead select listpack when both listpack limits fit. Removal
does not demote hashes, sets or sorted sets: they stay `hashtable` or
`skiplist`, but their tables shrink with them. Lists can return to listpack
after shrinking; see the measured cases below. All eight defaults match the
pinned Redis 7.4.10 oracle; its hash entry default is **512**, not 128.

## OBJECT ENCODING and string layout

TomoKV reports the current physical layout. `int` holds a canonical signed
64-bit integer. `raw` uses a separate value allocation and `embstr` stores
the bytes inside the object allocation. A small hash is `listpackex` once a
field of it has had a deadline. HEXPIRE of a field that does not exist changes
the name in Redis and not here.

A noninteger string of at most `embed-max` bytes (default 1,024) is stored in
one block with its key, a longer one in a block of its own. With one block a SET
allocates once and a read follows one pointer less, usually a cache miss less.
With a block of its own a value is replaced without copying the key. For any key
and length one block takes at most a quarter more memory than two, because the
allocator's classes are a quarter apart, and mostly it takes less: a key of 16
bytes with a value of up to 1,024 bytes takes less for 664 of these lengths and
more for 224. The header has eight bytes plus the key length, four more for a
nonzero database or a key of at least 255 bytes, and eight for a reserved
deadline.

`CONFIG SET embed-max` decides for the values written from then on. Those that
are there keep their place until they are written again, and every place can be
read at any setting. Snapshots and logs do not depend on it: what is loaded is
stored as the setting says at that start. `maxmemory` plays no part. `embed-max 0`
stores no value with its key, except empty ones. `DEBUG EMBED-FIT STATE` counts
worker constructions under `external` and `embedded_free`.

A list changes between `listpack` and `quicklist` at the sizes of Redis. How a
long list is cut into nodes is TomoKV's own, so one that shrinks or loses a
large element can be a single node, and then `listpack`, some elements earlier
or later.

New SET objects, APPEND replacements, TTL reheaders and recovery follow this
rule. Reuse can preserve an existing layout. PERSIST can
leave deadline space reserved. Nonempty SETRANGE, SETBIT and writing
BITFIELD explicitly request external storage.

**When a key was last used.** With a memory limit and any policy but LFU, the
header of a key names the step in which it was last used. A step is over when a
share of the shard's keys has been used in it, one part in `maxmemory-samples`,
or after a second. So an LRU policy tells keys apart by how many others were used
since, in a busy cache as in a quiet one, and evicts from the oldest step that its
sample meets. OBJECT IDLETIME answers in seconds from the time when that step was
over: never more than the true idle time, and as a rule at most a second or two
less. With `read-local 1` under a non-LRU, non-LFU policy, a key used
only by other workers can appear up to 256 seconds younger. With
no limit nothing is recorded and the answer is 0; keys that are there when a limit
is set count as unused since then. LFU policies use the same bits for the
frequency and reject IDLETIME on present keys; a change between the two kinds
gives every key a new score, in slices beside the commands. Missing keys return
null.

### Historical 1.1 encoding observations

The tables below describe release 1.1 beside Redis 7.4.10, with one
difference by the atomic setting for cross-shard COPY and RENAME of 1,024
bytes. The [current battery](../tests/rel11_encoding.py) checks each boot's
header limits for the layout and pressure cases.

Other compatibility differences include the following.

| Case (measured lengths) | Redis 7.4.10 | TomoKV 1.1 | Reason |
| --- | --- | --- | --- |
| Fresh SET and the constructing commands above, 45/193/513/1,024 bytes | raw | embstr | Larger single-block allocation range. |
| Fresh SET, 192/512 bytes; also the tested snapshot/AOF reloads | raw | embstr | Same allocation rule on reconstruction. |
| BITOP OR producing 1/45/193/513/1,024 bytes | raw | embstr | The result is constructed using TomoKV's layout rule. |
| Raw seed, EXPIRE/PEXPIRE/EXPIREAT or GETEX EX/PX/EXAT/PXAT, 1/45/193/513/1,024 bytes | raw | embstr | TTL reconstruction selects the current layout. |
| AOF reload of the tested shrunken hash or noninteger set | hashtable | listpack | TomoKV reconstructs the retained value compactly; Redis replays the expansion. |
| AOF reload of the tested shrunken integer set | hashtable | intset | Same reconstruction/replay distinction. |
| AOF reload of the tested shrunken sorted set | skiplist | listpack | Same reconstruction/replay distinction. |
| AOF reload of the tested list created with size setting -3, then shrunk | quicklist | listpack | The replayed construction and the retained value select different forms under the new boot's default -2. |

The following table is generated from the **same literal measured expectations**
used by CD4.15 and CD4.9. CD4.15's seeds are missing, empty, `a`, integer `5`,
and 200 `x` bytes. It lists every differing probe, with the three sequential
encoding observations; the remaining probes retain exact oracle comparison.
`python3 tests/docs_drift.py --self-test` rejects a changed table cell.

<!-- rel11-encoding-contract -->
| Case | Redis 7.4.10 | TomoKV 1.1 | Reason |
| --- | --- | --- | --- |
| CD4.15 missing: `SETRANGE 0 a` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 missing: `SETBIT 0 0` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 missing: `SETBIT 0 1` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 missing: `BITFIELD SET u8 0 97` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 missing: `BITFIELD OVERFLOW FAIL INCRBY u8 0 999` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 empty: `APPEND ` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 empty: `APPEND z` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 empty: `SETRANGE 0 a` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 empty: `SETBIT 0 0` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 empty: `SETBIT 0 1` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 empty: `BITFIELD SET u8 0 97` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 empty: `BITFIELD OVERFLOW FAIL INCRBY u8 0 999` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 a: `APPEND ` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 a: `APPEND z` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 a: `SETRANGE 0 a` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 a: `SETBIT 0 0` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 a: `SETBIT 0 1` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 a: `BITFIELD SET u8 0 97` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 a: `BITFIELD OVERFLOW FAIL INCRBY u8 0 999` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 int5: `APPEND ` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 int5: `APPEND z` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 int5: `SETRANGE 0 a` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 int5: `SETBIT 0 0` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 int5: `SETBIT 0 1` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 int5: `BITFIELD SET u8 0 97` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 int5: `BITFIELD OVERFLOW FAIL INCRBY u8 0 999` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 200: `APPEND ` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 200: `APPEND z` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 200: `SETRANGE 0 ` (write / PEXPIRE / PERSIST) | raw / raw / raw | embstr / embstr / embstr | Wider initial embedding; this command does not materialize a raw value. |
| CD4.15 200: `SETRANGE 0 a` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 200: `SETBIT 0 0` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 200: `SETBIT 0 1` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 200: `BITFIELD GET u8 0` (write / PEXPIRE / PERSIST) | raw / raw / raw | embstr / embstr / embstr | Wider initial embedding; this command does not materialize a raw value. |
| CD4.15 200: `BITFIELD SET u8 0 97` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.15 200: `BITFIELD OVERFLOW FAIL INCRBY u8 0 999` (write / PEXPIRE / PERSIST) | raw / raw / raw | raw / embstr / embstr | TTL reheader rebuilds the external value into its object block. |
| CD4.9 successful SET, 513 bytes | raw | embstr | Worker builds inside the object block; below the prebuild boundary. |
| CD4.9 successful SET, 1024 bytes | raw | embstr | Worker builds inside the object block; below the prebuild boundary. |
<!-- /rel11-encoding-contract -->

Clients must not infer a string's length, memory usage, past modifications or
prebuilt execution path from `embstr` versus `raw`, nor assume an encoding name
survives a TTL operation, configuration change followed by reconstruction, or
restart. The release battery checks values, lengths/cardinalities, types,
command replies and TTL observations against Redis for its enumerated cases.
CD4.15 additionally compares every probe's value and command reply and checks
expiry assignment/removal; CD4.9 compares write/WATCH effects and independently
checks the written values. These checks do not claim universal equality for
every other command or option.

For collections, both servers agreed at every tested count/value boundary and
after removal. Hashes, sets and sorted sets retained their expanded form after
shrinking. Both compacted them after a snapshot restart, but only TomoKV did so
after the tested AOF restart; the differing names are listed above. Lists
returned to listpack after the tested shrinks at byte settings -1 through -5
and count setting 3; setting 0 retained quicklist. Snapshot reloads agreed for
all tested lists; AOF reloads agreed except for the -3 case above. Reloads use
the configuration at the new boot: the large retained list elements from
settings -4/-5 remained quicklists under the default -2 in both servers and
both restart forms. Streams agreed throughout, reporting `stream` on both
sides of the 100-entry and 4,096-byte node limits, after removal and after
both restarts. The byte-rollover check disables the independent entry-count
limit and requires XINFO to report one node before growth and two afterwards;
payload lengths alone are not its boundary witness. These observations are in
the collection and restart report rows.

The larger embedding range avoids a separate value allocation. Performance: measured on
the reference machine: see the paper benchmark.

## Security, notifications, and observability

The pubsub hard limit in `client-output-buffer-limit` also sets two
independent byte budgets per command, script or EXEC. An exact fit keeps
the last record. Beyond that, tracking can invalidate the whole cache and
keyspace events lose the rest of the sequence. Zero disables those caps.
A live change applies to new commands. See [examples](../README.md#differences-from-redis)
and [loss counters](info.md#delivery-and-memory).


| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `requirepass` | R | String | Empty | Live | — | Default-user password; existing connections keep their authentication latch until RESET |
| `protected-mode` | R | `yes`, `no` (case insensitive) | `yes` | Live | — | Refuse non-loopback clients without a configured password; GET emits yes/no |
| `enable-debug-command` | R | `no`, `yes`, `local` (boot literals) | `no` | Boot/GET | — | DEBUG access policy; local allows loopback/Unix clients |
| `aclfile` | R | Path string | Unset | Boot/GET | — | ACL LOAD/SAVE path; mutually exclusive with inline users |
| `user` | R | Repeatable `name rule...` | No inline definitions | Boot | — | Redis root ACL rules; selectors `(...)` and the key permissions `%R~`, `%W~` and `%RW~` are refused, here, in an ACL file and by ACL SETUSER. CONFIG REWRITE writes the live ACL registry in ACL LIST form, or no user lines when `aclfile` owns the users |
| `acl-pubsub-default` | R | `allchannels` or `resetchannels` (case-insensitive) | `resetchannels` | Live | — | Channel permission of new/reset users |
| `acllog-max-len` | R | 0..9223372036854775807 | `128` | Live | — | ACL LOG capacity per IO thread; 0 disables storage |
| `notify-keyspace-events` | R | Flag string: `K E g $ l s h z x e t d m n A`; empty off | Empty | Live | — | K/E channel kinds, event classes; A expands to g$lshzxetd and excludes m/n |
| `tracking-table-max-keys` | R | 0..9223372036854775807 | `1000000` | Boot/GET | — | Remembered-key bound per IO worker, 0 unlimited; allocated on CLIENT TRACKING use |
| `slowlog-log-slower-than` | R | i64 microseconds ≥-1 | `10000` | Live | Related: `slowlog_batches_timed`, `slowlog_entries_recorded` | -1 disables log, 0 logs all; default arms batch timing |
| `slowlog-max-len` | R | 0..9223372036854775807 | `128` | Live | — | Entries per recording thread; SLOWLOG LEN may exceed this number; 0 retains none |
| `latency-monitor-threshold` | R | Canonical decimal 0..4294967295 milliseconds | `0` | Live | Related: `latency_events_recorded` | Command latency samples, 0 off; shares timing arming with slowlog |
| `latency-tracking` | R | `yes` / `no` | `no` | Live; file; REWRITE | Command execution histograms | Deliberate default deviation from Redis 7.4 (`yes`). Disabled tracking allocates no histograms. A tracking off/on switch during a script can leave its parent sample without nested-command samples in this checkout; see the release limitations. |
| `latency-tracking-info-percentiles` | R | Space-separated percentiles in [0,100]; empty string allowed | `50 99 99.9` | Live; file; REWRITE | INFO latencystats | Redis 7.4 grammar, ordering, duplicates and decimal formatting; empty list omits percentile values. |

## CONFIG and limits of this reference

CONFIG GET and SET use the runtime registry. REWRITE requires a startup
file and preserves directives outside that registry. It serializes live
ACL users unless an ACL file is configured and canonicalizes encoding
aliases. CLI-only placement overrides must be supplied again at restart.

`CONFIG GET zc-min` reports the requested value. Zero disables loans without
a probe or loan storage. Set while replies with loans are still being sent, it
answers at once: no new loan is made, those that are out return as their replies
are sent or their connections close, and the storage for their return is freed
by the next `CONFIG SET zc-min 0` that finds none out (INFO `zc_draining` is 1
until then). A positive byte count fixes the threshold.

`--zc-min -1` measures the threshold at boot, in at most a second before the
server listens: from which size on is a loan cheaper than a copy? It sends
whole replies through the production queue over a pair of local sockets, alone
and in pipelines, with values that lie in the caches of the core and values
that come from memory, each time at another place in a page. All these
situations count the same, since nobody knows at boot which of them the clients
will cause. The answer is known to a quarter of its size and holds above the
largest value tried, the one that fills a socket buffer by itself. If not even
that one wins, loans are off. A loan saves most for values that are not in the
cache and costs a little for those that are, so a server whose clients read few
values often may do better with a higher number. A running server refuses
`CONFIG SET zc-min -1`: its clients would wait for the measurement. INFO SERVER
reports the request, effective minimum, measured endpoint (`zc_tested`) and
legal upper bound (`zc_upper`) separately.
Worker GET and MGET share the threshold. TLS copies. With local reads the
worker that parsed the command copies a value below the threshold and sends
the read of a larger one to its worker, who lends it.
`zc-min-read-local` is read-only and always zero.

A GET or MGET that is served locally copies the value before completing the read.
Their immutable capture is protected by QSBR only through the current reader
rotation. A blocked socket can retain a reply through later rotations, after
the worker may reclaim that value. The worker's borrow registry is an
unsynchronized, worker-only vector/index; a foreign lane cannot register there.
Consequently a lane borrow would need a new lifetime protocol. Merely assigning
`Op::zc_ptr`, or calling the worker's `FlatStore::borrow` on the lane, is unsafe.
The existing lane design keeps no store pointer in a completed reply.

## Worked example

Save the following as `build/docs-example.conf` (create `build/` first). It
uses real directives and leaves the shipped save/slowlog defaults armed.

```conf
bind 127.0.0.1
port 6399
thread-mode 1s
shards 16
read-local 0
key-lb 1
client-lb 1
reorder 0
save 3600 1
save 300 100
save 60 10000
slowlog-log-slower-than 10000
```

For example, on a host with CPUs 0–7 available, start with a fresh data
directory and 16 shards.

```bash
DOCS_DATA_DIR=$(mktemp -d /tmp/tomokv-docsregen.XXXXXX)
taskset -c 0-7 ./build/tomokv build/docs-example.conf --dir "$DOCS_DATA_DIR"
```

From another terminal: `redis-cli -p 6399 PING`,
`redis-cli -p 6399 CONFIG GET databases`, and `redis-cli -p 6399 INFO server`.
Expect PONG, databases=16, thread_mode=1s, shards=16, read_local=0,
key_lb=1, client_lb=1, reorder=0. Stop with `redis-cli -p 6399 SHUTDOWN NOSAVE`.

`locale-collate` (default `""`, the environment) selects the collation for SORT/SORT_RO
ALPHA without STORE. It is accepted at boot and by CONFIG GET/SET/REWRITE. Runtime
updates publish a locale object; each sort retains its own comparison context.
STORE continues to compare binary strings, as in Redis 7.4.

## Script controls and shutdown

Each EVAL/SCRIPT source and each function library is limited to 1 MiB
inclusive. A cross-worker conflict can restart collection or require claims.
That retry is distinct from a workbench refusal while staging a private copy.
Tracking remembers at most `tracking-table-max-keys` keys per IO worker
(default 1,000,000, zero unlimited). BCAST maintains separate prefix state.
ACL log size, tracking count and slowlog length use canonical nonnegative
signed 64-bit integers. ACL log and slowlog zero retain no entries.

`busy-reply-threshold` and `lua-time-limit` are live aliases, in milliseconds,
canonical integer 0..LONG_MAX, default `5000`. Zero disables busy eligibility;
negative values are rejected. Runtime Lua has no instruction-count cap and is
not aborted merely for crossing this threshold. Every IO thread then answers
eligible new requests with BUSY. Requests already dispatched to the busy worker,
or behind unfinished connection work, may wait until the script ends or is
killed. The hook checks after at most 1,000 VM instructions, sooner when they
include slow native calls; it cannot interrupt a native command before that
command returns.

SCRIPT KILL targets EVAL; FUNCTION KILL targets functions. A written body
returns UNKILLABLE even if the kill command names the wrong kind. An eligible
read-only body returns OK to its matching kill command; the wrong kind returns
BUSY naming the correct command. No eligible activation returns NOTBUSY.
SHUTDOWN NOSAVE remains available while busy. FUNCTION STATS reports
`running_script` name/command/duration_ms for a busy function and returns BUSY
for a busy EVAL. FUNCTION LOAD and FUNCTION RESTORE each have a 500 ms
deadline. Boot replay is exempt, and so is the first use of a library on a
worker, which runs a body that has ended once already.

`shutdown-timeout` is live, seconds, canonical integer 0..2147483647, default
`0`. It bounds a final shutdown save; zero has no total deadline while progress
continues. A coordination wait with no device request outstanding can fail
after 10 seconds without progress. A stalled device triggers a warning and
can leave the wait open. A positive value bounds coordination and final log
drain. Native handlers must return before cooperative checks run. A failed
save normally leaves the process running. A failed log drain can exit
with status 1.
Redis defaults to 10 and uses this name for replica catch-up, not a final-save
budget. TomoKV has no replication. NOW permits SHUTDOWN from a deny-blocking context such as EXEC; it does not
remove the final-save work. FORCE permits exit after a save failure. NOSAVE
omits the final snapshot.

## Accepted Redis compatibility settings

A stock Redis 7.4 configuration is the supported migration starting point,
not a promise that every deployment's redis.conf will boot. Of the included
metadata names, 59 accept only their normalized inert defaults; `replicaof`
and `slaveof` accept `no one` as that empty state. Non-default replication
backlogs, credentials, priorities or cluster/module settings can refuse boot.

Policy **Active** has behavior described above. **Stored** validates and
round-trips the value but does not implement its Redis mechanism. **Inert**
accepts only the listed default after normalization. **Caution** is stored
without its apparent safety guarantee: `stop-writes-on-bgsave-error yes` does
not put writes into Redis's MISCONF state after a failed BGSAVE. Inspect
`rdb_last_bgsave_status`; this default is not a write-admission guarantee.

A non-default Stored/Caution value warns and increments
`redis_ignored_config_options`; an accepted default is normally silent.
Boot/GET entries refuse CONFIG SET before value validation. Hidden entries
need an exact CONFIG GET name and are excluded from wildcard lookup. Integer
grammar is canonical decimal; enum matching ignores case. Memory suffixes
follow the grammar above. The OOM-score triple accepts three tokens, quoted
or separate at boot, without validating each element as an integer. On the
CLI, the next `--option` ends a multiword argument. At CONFIG SET, send the
multiword value as one argument. Hyphen/underscore CPU-list aliases share
storage, but none of them changes affinity.

Stored controls have these operational limits:

- `client-default-resp` and `req-res-logfile` do not change the initial RESP
  version or enable request/reply logging; they are hidden boot settings.
- Replication, cluster and module controls cannot enable those features.
- Defragmentation, expiry effort, LFU factors and eviction tenacity do not tune
  the corresponding TomoKV mechanisms. `list-compress-depth` does not
  compress quicklists.
- Loader cadence and per-cycle connection limits do not change scheduling.
  `io-threads`/`io-threads-do-reads` do not select thread count or mode: use
  process affinity or `place`.
- TLS session-cache controls leave the native enabled/20480-session/300-second
  cache unchanged. TLS password, client identity and DH-file entries are stored.
- Socket marks, THP/OOM policy, CPU lists, logos, process-title controls,
  watchdog/save-delay and Redis lazy-free/fsync/rehash controls are stored.
- `rdbchecksum` does not disable native snapshot checksums.
  `lua-enable-deprecated-api` does not add deprecated globals.
  `enable-protected-configs` does not make dir/dbfilename mutable.

The following inventory includes every entry in the compatibility metadata.
INT_MAX = 2147483647, UINT_MAX = 4294967295, INT_MIN = -2147483648;
LONG_MAX/LLONG_MAX = 9223372036854775807 on the supported 64-bit build.

<!-- docs11-compatibility-inventory -->
| Policy | Name | Default | Accepted grammar before inert restriction | Change |
| --- | --- | --- | --- | --- |
| Stored | `rdbchecksum` | `yes` | yes, no | Boot/GET |
| Stored | `io-threads-do-reads` | `no` | yes, no | Boot/GET |
| Stored | `always-show-logo` | `no` | yes, no | Boot/GET |
| Stored | `rdbcompression` | `yes` | yes, no | Live |
| Stored | `rdb-del-sync-files` | `no` | yes, no | Live |
| Stored | `activerehashing` | `yes` | yes, no | Live |
| Caution | `stop-writes-on-bgsave-error` | `yes` | yes, no | Live |
| Stored | `set-proc-title` | `yes` | yes, no | Boot/GET |
| Stored | `lazyfree-lazy-eviction` | `no` | yes, no | Live |
| Stored | `lazyfree-lazy-expire` | `no` | yes, no | Live |
| Stored | `lazyfree-lazy-server-del` | `no` | yes, no | Live |
| Stored | `lazyfree-lazy-user-del` | `no` | yes, no | Live |
| Stored | `lazyfree-lazy-user-flush` | `no` | yes, no | Live |
| Inert | `repl-disable-tcp-nodelay` | `no` | yes, no | Live |
| Inert | `repl-diskless-sync` | `yes` | yes, no | Live |
| Stored | `aof-rewrite-incremental-fsync` | `yes` | yes, no | Live |
| Stored | `no-appendfsync-on-rewrite` | `no` | yes, no | Live |
| Inert | `cluster-require-full-coverage` | `yes` | yes, no | Live |
| Stored | `rdb-save-incremental-fsync` | `yes` | yes, no | Live |
| Inert | `cluster-replica-no-failover` | `no` | yes, no | Live |
| Inert | `cluster-slave-no-failover` | `no` | yes, no | Live |
| Inert | `replica-lazy-flush` | `no` | yes, no | Live |
| Inert | `slave-lazy-flush` | `no` | yes, no | Live |
| Inert | `replica-serve-stale-data` | `yes` | yes, no | Live |
| Inert | `slave-serve-stale-data` | `yes` | yes, no | Live |
| Inert | `replica-read-only` | `yes` | yes, no | Live |
| Inert | `slave-read-only` | `yes` | yes, no | Live |
| Inert | `replica-ignore-maxmemory` | `yes` | yes, no | Live |
| Inert | `slave-ignore-maxmemory` | `yes` | yes, no | Live |
| Stored | `jemalloc-bg-thread` | `yes` | yes, no | Live |
| Stored | `activedefrag` | `no` | yes, no | Live |
| Inert | `cluster-enabled` | `no` | yes, no | Boot/GET |
| Inert | `cluster-allow-reads-when-down` | `no` | yes, no | Live |
| Inert | `cluster-allow-pubsubshard-when-down` | `yes` | yes, no | Live |
| Stored | `crash-log-enabled` | `yes` | yes, no | Live |
| Stored | `crash-memcheck-enabled` | `yes` | yes, no | Live |
| Stored | `use-exit-on-panic` | `no` | yes, no | Live; hidden |
| Stored | `disable-thp` | `yes` | yes, no | Boot/GET |
| Inert | `cluster-allow-replica-migration` | `yes` | yes, no | Live |
| Inert | `replica-announced` | `yes` | yes, no | Live |
| Stored | `aof-disable-auto-gc` | `no` | yes, no | Live; hidden |
| Inert | `replica-ignore-disk-write-errors` | `no` | yes, no | Live |
| Stored | `hide-user-data-from-log` | `no` | yes, no | Live |
| Stored | `lua-enable-deprecated-api` | `no` | yes, no | Boot/GET; hidden |
| Inert | `replica-announce-ip` | `""` | String | Live |
| Inert | `slave-announce-ip` | `""` | String | Live |
| Inert | `masteruser` | `""` | String | Live |
| Inert | `cluster-announce-ip` | `""` | String | Live |
| Inert | `cluster-config-file` | `nodes.conf` | String | Boot/GET |
| Inert | `cluster-announce-hostname` | `""` | String | Live |
| Inert | `cluster-announce-human-nodename` | `""` | String | Live |
| Stored | `server-cpulist` | `""` | String | Boot/GET |
| Stored | `server_cpulist` | `""` | String | Boot/GET |
| Stored | `bio-cpulist` | `""` | String | Boot/GET |
| Stored | `bio_cpulist` | `""` | String | Boot/GET |
| Stored | `aof-rewrite-cpulist` | `""` | String | Boot/GET |
| Stored | `aof_rewrite_cpulist` | `""` | String | Boot/GET |
| Stored | `bgsave-cpulist` | `""` | String | Boot/GET |
| Stored | `bgsave_cpulist` | `""` | String | Boot/GET |
| Stored | `ignore-warnings` | `""` | String | Live |
| Stored | `proc-title-template` | `{title} {listen-addr} {server-mode}` | String | Live |
| Stored | `bind-source-addr` | `""` | String | Live |
| Stored | `req-res-logfile` | `""` | String | Boot/GET; hidden |
| Inert | `masterauth` | `""` | String | Live |
| Inert | `repl-diskless-load` | `disabled` | disabled, on-empty-db, swapdb | Live |
| Stored | `oom-score-adj` | `no` | no, yes, relative, absolute | Live |
| Stored | `sanitize-dump-payload` | `no` | no, yes, clients | Live |
| Stored | `enable-protected-configs` | `no` | no, yes, local | Boot/GET |
| Inert | `enable-module-command` | `no` | no, yes, local | Boot/GET |
| Inert | `cluster-preferred-endpoint-type` | `ip` | ip, hostname, unknown-endpoint | Live |
| Stored | `propagation-error-behavior` | `ignore` | ignore, panic, panic-on-replicas | Live |
| Stored | `io-threads` | `1` | Integer 1..128 | Boot/GET |
| Inert | `cluster-replica-validity-factor` | `10` | Integer 0..INT_MAX | Live |
| Inert | `cluster-slave-validity-factor` | `10` | Integer 0..INT_MAX | Live |
| Inert | `cluster-migration-barrier` | `1` | Integer 0..INT_MAX | Live |
| Stored | `active-defrag-cycle-min` | `1` | Integer 1..99 | Live |
| Stored | `active-defrag-cycle-max` | `25` | Integer 1..99 | Live |
| Stored | `active-defrag-threshold-lower` | `10` | Integer 0..1000 | Live |
| Stored | `active-defrag-threshold-upper` | `100` | Integer 0..1000 | Live |
| Stored | `lfu-log-factor` | `10` | Integer 0..INT_MAX | Live |
| Stored | `lfu-decay-time` | `1` | Integer 0..INT_MAX | Live |
| Inert | `replica-priority` | `100` | Integer 0..INT_MAX | Live |
| Inert | `slave-priority` | `100` | Integer 0..INT_MAX | Live |
| Inert | `repl-diskless-sync-delay` | `5` | Integer 0..INT_MAX | Live |
| Stored | `maxmemory-eviction-tenacity` | `10` | Integer 0..100 | Live |
| Inert | `replica-announce-port` | `0` | Integer 0..65535 | Live |
| Inert | `slave-announce-port` | `0` | Integer 0..65535 | Live |
| Inert | `cluster-port` | `0` | Integer 0..65535 | Boot/GET |
| Inert | `cluster-announce-bus-port` | `0` | Integer 0..65535 | Live |
| Inert | `cluster-announce-port` | `0` | Integer 0..65535 | Live |
| Inert | `cluster-announce-tls-port` | `0` | Integer 0..65535 | Live |
| Inert | `repl-timeout` | `60` | Integer 1..INT_MAX | Live |
| Inert | `repl-ping-replica-period` | `10` | Integer 1..INT_MAX | Live |
| Inert | `repl-ping-slave-period` | `10` | Integer 1..INT_MAX | Live |
| Stored | `list-compress-depth` | `0` | Integer 0..INT_MAX | Live |
| Stored | `rdb-key-save-delay` | `0` | Integer INT_MIN..INT_MAX | Live; hidden |
| Stored | `active-expire-effort` | `1` | Integer 1..10 | Live |
| Inert | `min-replicas-to-write` | `0` | Integer 0..INT_MAX | Live |
| Inert | `min-slaves-to-write` | `0` | Integer 0..INT_MAX | Live |
| Inert | `min-replicas-max-lag` | `10` | Integer 0..INT_MAX | Live |
| Inert | `min-slaves-max-lag` | `10` | Integer 0..INT_MAX | Live |
| Stored | `watchdog-period` | `0` | Integer 0..INT_MAX | Live; hidden |
| Active | `shutdown-timeout` | `0` | Integer 0..INT_MAX | Live |
| Inert | `repl-diskless-sync-max-replicas` | `0` | Integer 0..INT_MAX | Live |
| Stored | `socket-mark-id` | `0` | Integer 0..UINT_MAX | Boot/GET |
| Stored | `max-new-connections-per-cycle` | `10` | Integer 1..1000 | Live |
| Stored | `max-new-tls-connections-per-cycle` | `1` | Integer 1..1000 | Live |
| Stored | `client-default-resp` | `2` | Integer 2..3 | Boot/GET; hidden |
| Stored | `active-defrag-max-scan-fields` | `1000` | Integer 1..LONG_MAX | Live |
| Active | `busy-reply-threshold` | `5000` | Integer 0..LONG_MAX | Live |
| Active | `lua-time-limit` | `5000` | Integer 0..LONG_MAX | Live |
| Inert | `cluster-node-timeout` | `15000` | Integer 0..LLONG_MAX | Live |
| Inert | `cluster-ping-interval` | `0` | Integer 0..LLONG_MAX | Live; hidden |
| Inert | `repl-backlog-size` | `1048576` | Memory 1..LLONG_MAX | Live |
| Inert | `cluster-link-sendbuf-limit` | `0` | Memory 0..ULLONG_MAX | Live |
| Stored | `active-defrag-ignore-bytes` | `104857600` | Memory 1..LLONG_MAX | Live |
| Active | `maxmemory-clients` | `0` | Memory 0..INT64_MAX or 0..100% | Live |
| Inert | `repl-backlog-ttl` | `3600` | Integer 0..LONG_MAX | Live |
| Stored | `loading-process-events-interval-bytes` | `2097152` | Integer 1024..INT_MAX | Live; hidden |
| Stored | `tls-session-cache-size` | `20480` | Integer 0..INT_MAX | Live |
| Stored | `tls-session-cache-timeout` | `300` | Integer 0..INT_MAX | Live |
| Inert | `tls-cluster` | `no` | yes, no | Live |
| Inert | `tls-replication` | `no` | yes, no | Live |
| Stored | `tls-session-caching` | `yes` | yes, no | Live |
| Stored | `tls-key-file-pass` | `""` | String | Live |
| Stored | `tls-client-cert-file` | `""` | String | Live |
| Stored | `tls-client-key-file` | `""` | String | Live |
| Stored | `tls-client-key-file-pass` | `""` | String | Live |
| Stored | `tls-dh-params-file` | `""` | String | Live |
| Stored | `oom-score-adj-values` | `0 200 800` | 3 tokens | Live |
| Inert | `replicaof` | `""` (`no one`) | 2 tokens | Boot/GET |
| Inert | `slaveof` | `""` (`no one`) | 2 tokens | Boot/GET |
<!-- /docs11-compatibility-inventory -->

## Redis directives that are recognized and refused

These directives are commented out in the supported stock Redis configuration.
When one of them is present, in a file or on the command line, the server names it and exits
instead of ignoring it: starting without the included file's settings, with a command that
was meant to be renamed away still callable, or without a module the deployment depends on
would be worse than not starting. The parser is in `src/core/config.h`.

| Knob | Origin | Grammar | Default | Lifetime | Field | Notes |
|---|---|---|---|---|---|---|
| `include` | R | Path | — | Refused at boot | — | Not implemented: Redis expands included files in order and recursively, and TomoKV's reader takes one file. Put the settings in the one file or on the command line. |
| `rename-command` | R | `name newname` | — | Refused at boot | — | Not implemented: it would need the command registry and the ACL command lists remapped. Use ACL rules to hide a command. |
| `loadmodule` | R | Path and arguments | — | Refused at boot | — | TomoKV has no module support. |

## Process and logging

Logging and daemon setup run before worker creation. `loglevel` changes the existing
stdout (notice) and stderr (warning) diagnostics; TomoKV's diagnostic text is its own.
Pidfiles are removed on orderly exit. Hidden settings require an exact CONFIG GET name.

| Knob | Origin | Grammar | Default | Lifetime | Field | Notes |
|---|---|---|---|---|---|---|
| `daemonize` | R | yes/no | `no` | Boot/GET | Process sidecar | Detach into a session and redirect standard descriptors. |
| `logfile` | R | String | Empty | Boot/GET | Process sidecar | Append diagnostics to a file; empty uses stdout/stderr. |
| `syslog-enabled` | R | yes/no | `no` | Boot/GET | Process sidecar | Also emit diagnostics to syslog. |
| `syslog-ident` | R | String | `redis` | Boot/GET | Process sidecar | Syslog identity. |
| `syslog-facility` | R | user, local0..local7 | `local0` | Boot/GET | Process sidecar | Syslog facility. |
| `loglevel` | R | debug, verbose, notice, warning, nothing | `notice` | Boot/GET/SET | Process sidecar | Minimum diagnostic level. |
| `pidfile` | R | String | Empty | Boot/GET | Process sidecar | PID file; daemon default `/var/run/redis.pid`. |
| `supervised` | R | upstart, systemd, auto, no | `no` | Boot/GET | Process sidecar | Supervisor readiness; successful supervision suppresses daemonization. |
| `key-load-delay` | R | Integer INT_MIN..INT_MAX | `0` | Boot/GET/SET, hidden | Process sidecar | Positive values delay each loaded key/command by that many microseconds. Negative values sample a one-microsecond delay with probability 1/abs(value); zero disables. |

## Atomic mode on by default in 1.1.2

TomoKV 1.1.2 (`1.1.2-cpp`) changes one default: `atomic` is now `1`. Ordinary
multi-key writes (MSET, MSETNX, DEL, UNLINK spanning shards) publish one group
decision, so each read command sees all of such a write or none of it, and MGET, EXISTS
and TOUCH read one committed snapshot. No behaviour changes at an explicit
setting: a server started with `--atomic 0` (or `atomic 0` in the
configuration file, or switched with `CONFIG SET atomic 0`) behaves as 1.1.1
did, with its documented relaxation: ordinary multi-shard mutations can expose
intermediate states, and an MSET racing a claim-first script is not a grouped
write. EXEC and writing cross-shard scripts use their own group admission at
both settings, as before.

The fixes introduced in 1.1.2 and the current read-order contract are:

| Area | Current behavior | Earlier behavior |
|---|---|---|
| Local reads with atomic multi-key writes | No stall | Under `--read-local 1` with atomic multi-key writes, the server could stall |
| Read ordering | Same-key order, read-your-writes and per-operation atomicity; cross-key reads may execute out of order | 1.1.2 applied a connection-wide local-read fence |
| Single-shard MSET with values over 8 KiB at `atomic 0` | Local readers see it all or nothing | Local readers could observe it half applied |

## Changed control replies and diagnostics in 1.1

BUSY is a reply to another command, not an automatic timeout of the running
body. Kill acceptance replies OK; the original script request then returns an
error. These strings describe the wire replies; boot configuration failures
print a diagnostic and exit instead of sending a RESP error.

| Trigger | Reply / observable result |
| --- | --- |
| Busy EVAL; also FUNCTION KILL against that read-only EVAL | `BUSY Redis is busy running a script. You can only call SCRIPT KILL or SHUTDOWN NOSAVE.` |
| Busy function; also SCRIPT KILL against that read-only function | `BUSY Redis is busy running a script. You can only call FUNCTION KILL or SHUTDOWN NOSAVE.` |
| Kill after a body has written | `UNKILLABLE Sorry the script already executed write commands against the dataset. You can either wait the script termination or kill the server in a hard way using the SHUTDOWN NOSAVE command.` |
| No activation eligible for kill | `NOTBUSY No scripts in execution right now.` |
| Killed activation | `ERR Script killed by user with SCRIPT KILL... script: <tag>, on @<chunk>:<line>.` The text retains SCRIPT KILL for function activations too. |
| Library-load deadline | `ERR Error registering functions: ERR FUNCTION LOAD timeout` |
| EXEC while a script is busy | `EXECABORT Transaction discarded because of: <BUSY reason>`. The transaction ends and its watches are dropped. |
| MULTI argument/queue allocation fails | `ERR out of memory`; a queued command that the memory limit refuses answers `OOM command not allowed when used memory > 'maxmemory'.` instead. |
| EXEC with a queued command that may need memory, when the server is above `maxmemory` and eviction cannot help | `EXECABORT Transaction discarded because of: OOM command not allowed when used memory > 'maxmemory'.` This is asked once, when EXEC begins. An EXEC that is let in runs to its end, above the limit if it has to, as in Redis. |
| Expiry-index allocation fails while adding a TTL | `ERR out of memory` on expiry updates, `ERR keyspace insert failed` on insertion. The `maxmemory` error means the configured limit only. Existing value/deadline remains unchanged. |
| Disallowed script command | `ERR This Redis command is not allowed from script` for the commands that Redis refuses too; `ERR command '<name>' is not allowed from scripts` for the others. MGET, MSET, PUBLISH and multi-key DEL remain unsupported. |
| Undeclared key / write in read-only script | `ERR Script attempted to access an undeclared key` / `ERR Write commands are not allowed from read-only scripts.` |
| A script's result is nested too deep, for instance a table that contains itself | `ERR reached lua stack limit` in place of the innermost table, as in Redis. The limit is what the Lua stack (about 8,000 levels) and the worker's native stack hold. |
| A pattern in a script has more optional or repeated items than the worker's native stack holds, about 174,000 with the usual 8 MiB | `ERR user_script:<line>: pattern too complex`. Redis 7.4 has no limit and crashes. |
| The keys of a cross-shard script are too large to copy | `ERR cross-shard script staging limit exceeded`: their values do not fit in the physical memory that the dataset, the function libraries and other running scripts leave. The script has not run. |
| A cross-shard script outgrows its private keyspace | `ERR cross-shard script workbench limit exceeded`: its values and results do not fit in that memory either, or they exceed the live `maxmemory` (the size of the dataset, if that is larger). None of its writes takes effect. Without `maxmemory` only physical memory limits it. |
| Final shutdown save fails, exceeds its budget or stalls | `ERR Errors trying to SHUTDOWN. Check logs.`; server remains alive unless FORCE was used. |
| Suspended long command abandoned on shutdown | `ERR server shutting down` |
| Busy parser sees an invalid frame, unknown command or wrong arity | The ordinary error for it is returned instead of BUSY, also for an unknown subcommand or one with a wrong number of arguments. |

CONFIG SET failures use
`ERR CONFIG SET failed (possibly related to argument '<name>') - <reason>`.
The compatibility validator's reasons are listed below. Immutable rejection
precedes parsing, so an immutable setting with an invalid value still reports
`can't set immutable config`. Multi-parameter SET validates before applying.

| Condition | Reason |
| --- | --- |
| Noncanonical or unparseable integer | `argument couldn't be parsed into an integer` |
| Integer/memory out of the setting's bounds | `argument must be between <minimum> and <maximum> inclusive` |
| Invalid boolean | `argument must be 'yes' or 'no'` |
| Invalid enumerated word | `argument(s) must be one of the following: <choices>` |
| Invalid memory or memory/percent value | `argument must be a memory value` / `argument must be a memory or percent value` |
| Percent above 100 | `percentage argument must be less or equal to 100` |
| Invalid multiword arity | `wrong number of arguments` |
| Non-inert replication, cluster or module setting | `TomoKV is single-node: replication, cluster and modules are unsupported; only the inert Redis default is accepted` |

Protected DEBUG diagnostics also gained these argument errors. They remain
subject to `enable-debug-command` and are not application commands.

| Diagnostic | Reply for invalid input |
| --- | --- |
| DEBUG LONG-YIELD-DIAGNOSTICS [shard] | `ERR invalid diagnostic shard` |
| DEBUG EXEC-POLL [0 or 1] | `ERR expected 0 or 1` |
| DEBUG RL-DRAIN | `ERR RL-DRAIN takes no arguments` |
| DEBUG REORDER-LEARN TABLE/STATS | `ERR REORDER-LEARN expects TABLE` followed by the literal separator `\|` and `STATS` |
| DEBUG EMBED-FIT STATE | `ERR EMBED-FIT expects STATE` |
