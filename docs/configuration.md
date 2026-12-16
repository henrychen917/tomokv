# Configuration

The native option tables follow `src/core/config.h`, the runtime CONFIG table
in `src/cmd/t_server.cc`, and [tomokv.conf](../tomokv.conf). The compatibility
inventory below also covers `src/core/redis_config_compat.inc`: accepting a
Redis name does not imply that its feature exists. Each direct parser spelling
has its own row. `tests/docs_drift.py` checks those names and the generated
encoding/writeback rows; the included compatibility metadata is audited
separately. INFO definitions are in [info.md](info.md).

Pass the config file as the **first positional argument**, then CLI overrides:
`./build/tomokv local.conf --port 7000`. File lines use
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

**Split mode and FLIP live in the `tomokv-split` test build.** `tomokv` is fused (`1s`)
only: it refuses `--thread-mode 2s` (or `split`) and `--flip-auto 1` at boot, from the
command line or a configuration file, with a message naming `tomokv-split`, for example
`--thread-mode 2s is unavailable: tomokv is fused (1s) only; split mode (2s) and FLIP live
in the tomokv-split test build (make tomokv-split)`. `--thread-mode 1s` (`fused`) and
`--flip-auto 0` are accepted as no-ops, so existing configurations and harness flags keep
working; `--ratio` is refused as in any fused boot. The `FLIP` command stays registered and
replies `ERR FLIP is unavailable: tomokv is fused (1s) only; split mode (2s) and FLIP live
in the tomokv-split test build`. `INFO` keeps the fused boot's FLIP witnesses unchanged
(`flip_auto:0`, `flip_fingerprint_window:0`, `flip_available:0`,
`flip_unavailable_reason:threads_are_fused` and the Flipctl section's `unavailable` form, which
tools read to establish that no FLIP can be in progress) and drops the FLIP maneuver counters
(`flip_completed` … `flip_refused_close`), the `lb_flip_*` spreads and the split-drain fields
(`split_drains_bounded`, `split_drain_max_tasks`); `CONFIG GET flip-auto` reports `0`.
`make tomokv-split` builds `build/split/tomokv-split`: the same sources with split mode and
the FLIP controller compiled in (default `thread-mode 2s`), default engine only (it refuses
`--strict-order 1`: the strict engine is fused-only and lives in `tomokv`). It is a test
executable, not part of `make` and never installed; the rows below that mention `2s`, `ratio`
or `flip-auto 1` describe it.

| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `thread-mode` | T | `1s` (alias `fused`); `2s`/`split` only in `tomokv-split` | `1s` (`tomokv-split`: `2s`) | Boot/GET | `thread_mode` | Separate IO/executor roles or both on each thread Source: `src/core/config.h:1464`. |
| `ratio` | T | Positive `io:ex` counts | Unset; even split in 2s | Boot | `io_threads`, `ex_threads` (current; `tomokv-split` only) | Whole-server role counts (`tomokv-split` split mode); rejected in 1s and by `tomokv` Source: `src/core/config.h:1483`. |
| `place` | T | Comma-separated `ifid@CPU` / `ex@CPU` | Derived from allowed CPUs | Boot | `thread_cpus` | Explicit placement; mutually exclusive with ratio within a source, CLI replaces file choice Source: `src/core/config.h:1800`. |
| `shards` | T | `-1` or integer 1..256 | `-1` → min(8 × executors, 256) | Boot | `shards` | Initial migration units; resolved before recovery Source: `src/core/config.h:1504`. |
| `shard-home` | T | Complete comma-separated `shard:executor_tid` map | Round-robin | Boot | `shard_home`; `shard_owners` (current) | Dense placement thread IDs, not CPU IDs; empty owners allowed Source: `src/core/config.h:1786`. |
| `no-pin` | T | Valueless CLI switch | Absent: pinning on | Boot | `pin_threads` | Disable worker CPU pinning; requires `net-incoming-cpu 0`. Source: `src/core/config.h:1788`. |
| `read-local` | T | u32, 0 or 1 | `0` | Boot/GET | `read_local` | Eligible GET/MGET and eight hash reads on the parsing thread (up to 128 fields, 4 KiB image; 256 cache slots per shard), `1s` only: with `2s` the server refuses to boot (`--read-local 1 requires --thread-mode 1s`) Source: `src/core/config.h:1475`. |
| `strict-order` | T | u32, 0 or 1 | `0` | Boot/GET | `strict_order` (only at 1); `tomokv_engine` and `strict_*` from the strict engine | `1` selects the strict engine linked into `tomokv` (in-process, at boot) and requires `atomic 1`, `thread-mode 1s` and a mounted `/proc`: each connection's writes take effect for every client in the order sent, a write reply means the write is visible to every client, pipelined reads of different keys stay unordered, and multi-key reads observe one instant. `0` orders key conflicts; acknowledged writes can remain invisible to snapshot readers while another atomic commit is in flight. Boot-only, not runtime mutable. See [session ordering](#session-ordering) and [strict order](ARCHITECTURE.md#strict-order). In both modes RESP3 pushes arrive when the observer drains its inbox: a later-write reply may precede an earlier-write push (Redis appends pushes synchronously). Source: `src/core/config.h:1539`. |
| `reorder` | T | u32, 0 or 1 | `0` | Boot/GET | `reorder`, `reorder_retired` | Fused workers can hold [long reads](ARCHITECTURE.md#long-commands) to serve short commands. Idle io_uring workers can use spare time for held work. Split mode refuses `reorder 1` at boot. See `src/core/config.h:1573`. |
| `wb-policy` | T | Literal `0`, `1` or `2` | `2` | Boot/GET | `wb_policy` (Writeback) | 0 flushes all; 1 retains the composite rule; 2 batches replies by the requests parsed together on each connection, with slow-command, busy-owner and byte escapes; see [reply batching](#reply-batching-in-116). Source: `src/core/config.h:1519`. |
| `wb-small-pipe` | T | Canonical decimal 0..64 | `64` | Boot/GET | `wb_small_pipe` (Writeback) | 0 = half rule; default completes the whole ROB window; `src/core/config.h:845`. |
| `wb-complete-wait-us` | T | Canonical decimal -1..2147483647 | `-1` | Boot/GET | `wb_complete_wait_us` (Writeback) | -1 = learned dispatch-to-Done latency, 1000..4000 us; 0 = unbounded; positive = incomplete-Op age in microseconds; `src/core/config.h:834`. |
| `wb-complete-visits` | T | Canonical decimal 0..255 | `3` | Boot/GET | `wb_complete_visits` (Writeback) | Superseded: 0 = unbounded, positive = auto; explicit complete-wait-us in the same or higher-priority source wins; `src/core/config.h:848`. |
| `key-lb` | T | u32, 0 or 1 | `1` | Boot/GET | `key_lb` | Sample key demand and [rebalance shard ownership](ARCHITECTURE.md#runtime-rebalancing). With `reorder 1`, shard moves wait while any worker reports held commands. The two drain stages share a 200 µs deadline. See `src/core/config.h:1610`. |
| `key-lb-damping` | T | canonical signed decimal, -1..2147483647 | `-1` | Boot/GET | `tomokv_keylb_damping_band_pct`, `tomokv_keylb_damping_fire_pct`, `tomokv_keylb_damping_ticks` | 0 keeps the original key planner and allocates no damping sidecar; -1 derives damping from the decision window; positive N sets the level. Residual-band objective and bounded recent-move damping; `src/core/lbplanner.cc`. Source: `src/core/config.h:1543`. |
| `client-lb` | T | u32, 0 or 1 | `0` | Boot/GET | `client_lb` | Disabled by default in 1.1.6; 1 samples client demand and permits later moves between IO threads. Source: `src/core/config.h:1548`. |
| `accept-balance` | T | u32, 0..255 | `1` (1.1: `0`) | Boot/GET | — | Connection-count margin for placing a new plain TCP connection (only with `net-incoming-cpu 0`) or AF_UNIX connection on the least-loaded IO thread (in-flight handoffs counted); TLS stays on the accepting thread. 0 = the kernel's SO_REUSEPORT spread with no reservation array; see [Connection balancing in 1.1.1](#connection-balancing-in-111) Source: `src/core/config.h:1559`. |
| `flip-auto` | T | u32, 0 or 1 | `0` | Boot/GET | `flip_auto`, `flip_fingerprint_window` (derived; always `0` in `tomokv`) | Automatic IO/executor split controller, `tomokv-split` only; `tomokv` accepts `0` as a no-op and refuses `1` naming `tomokv-split`; 1s rejects 1 Source: `src/core/config.h:1553`. |
| `hash` | T | `mix64` or `siphash` | `mix64` | Boot | `hash` | Select key hash implementation Source: `src/core/config.h:1790`. |
| `zc-min` | T | u32 bytes | `2048` | Live | `zc_min` | Owner-served GET borrow threshold (0 disables). Lane-served GET/MGET replies always copy, and TLS connections never borrow; see the lifetime constraint below. Borrowed bytes count toward `client-output-buffer-limit` like copied ones. It does not move the write-back rule's 16,384-byte escape, which is a constant. Source: `src/core/config.h:1773`. |
| `embed-budget` | T | u32 percent, 0..100 | `25` | Live | `embed_budget_shard_N` (Server); DEBUG EMBED-FIT STATE | Allocator-rounded extra allowance for newly built strings of 193..1024 bytes without maxmemory. Zero permits free embedding. Any memory limit forces new strings over 192 bytes external, including recovery. Existing objects retain layout until rebuilt; see string layout below. Source: `src/core/config.h:1765`. |
| `atomic` | T | u32, 0 or 1 | `1` (1.1.1 and earlier: `0`) | Live | `atomic` | Enable grouping for ordinary multi-key mutations. EXEC and cross-shard scripts use the shared admission window at either setting; see `Server::atomic_try_admit` and `src/cmd/scatter_engine.inc`. Source: `src/core/config.h:1781`. |

### Reply batching in 1.1.6

Write-back controls when completed replies are sent, in connection order. It does
not change command execution, atomicity or persistence guarantees. All three
policies work in split and fused mode and are boot-only:

| Policy | Behavior |
| --- | --- |
| `--wb-policy 0` | Flush every available in-order reply on each service visit, without a batching hold. Transport and persistence backpressure still apply. |
| `--wb-policy 1` | Complete small pipelines before sending; otherwise send a contiguous prefix of at least half the outstanding requests, rounded up. The completion age limit and byte escapes below can permit an earlier partial send. |
| `--wb-policy 2` (default) | Group the requests parsed together on one connection. Send complete groups; within an incomplete group, hold ready replies unless a slow command, busy owner or byte threshold permits a partial send. Later input never extends an earlier group's wait. |

Policy 1 uses `wb-small-pipe` (now `64`, formerly `16`) as its small-pipeline
threshold. `0` selects the half-prefix rule at all depths. A single outstanding
request is served immediately when ready. At depths 2 through the threshold,
completion waiting uses the age of the first unfinished request, measured from
dispatch. `wb-complete-wait-us -1` (default) learns observed completion latency
per IO thread and chooses a bound from 1,000 to 4,000 microseconds, initially
4,000. `0` waits without an age bound; a positive value sets a fixed bound in
microseconds, up to 2,147,483,647. Once the bound is exceeded, the half-prefix
rule applies. Expiry does not guarantee a send if fewer than half are ready.

Already staged output of at least 512 bytes or a ready prefix of at least
16,384 bytes can release replies earlier. Outside completion waiting, the
half-prefix rule also permits service at 512 reply units, with each reply
contributing at most 71 bytes. The IO thread can sleep during a bounded wait;
completion wakes it, and its timeout respects the remaining age bound and
ordinary maintenance deadlines. These are batching bounds, not end-to-end
latency guarantees.

`wb-complete-visits` remains accepted for older configurations, but no longer
counts loop passes: `0` requests unbounded completion waiting and `1..255`
request automatic waiting. An explicit `wb-complete-wait-us` wins within the
same source in either order; CLI settings override file settings. `CONFIG GET`
and `INFO WRITEBACK` retain the legacy value and report the effective age
setting separately. All three completion settings apply only to policy 1.
See [group reply batching](#group-reply-batching-wb-policy-2) and
[INFO fields](info.md#writeback) for policy 2 and its counters.

### Atomic admission

`INFO stats`'s `atomic_window_stalls` counts failed **attempts** at
`Server::atomic_try_admit` whose credit result is `Full`. It is neither elapsed
wait time nor a count of distinct stalled commands. EXEC first calls
`atomic_can_admit`; a full-window rejection there applies parse backpressure
without incrementing this counter. Snapshot-barrier refusals also do not count.
An EXEC racing for the last credit can increment it after its pre-check passes,
so zero does not establish absence of EXEC throttling and a nonzero value does
not identify a particular command family. Observe `atomic_credit_pool` and
`atomic_inflight` alongside it when diagnosing saturation. This definition
retains the pre-check and existing fast polling behaviour; it does not claim to
measure all admission backpressure (AT4.11).

A frame refused for shared capacity (a full atomic window, or a full owner inbox)
stays in its connection's read buffer, and the connection joins an oldest-first
capacity queue on its IO thread. Before parsing new input, the IO thread
retries the queue in order until a connection remains blocked. That
connection keeps its place. When only the full window prevents admission, a connection with
no admitted atomic group can borrow one credit. The server allows at most
one window's worth of borrowed credits, so groups in flight never exceed
twice the window. The snapshot barrier still refuses new groups. This waiver
applies to scatter groups, scripts, resumed blocking moves, EXEC and FLUSH
in both engines on io_uring and epoll.

Before taking the waiver, a default-engine atomic MSET with more bytes
buffered after its frame tries normal credits first for up to 4 ms from
the IO pass in which it joined the queue. This lets several commands
share a writeback group when credits return.
Losing a race for a credit keeps the original deadline. At the first pass
at or after the deadline the usual waiver applies, including on an active
visit behind a blocked queue head. The IO can wake on a credit return or
the deadline without further network input. The deadline limits batching
delay only. A snapshot barrier, an outstanding group or the hard ceiling
can still prevent admission. The strict engine and an MSET with no bytes
following its frame remain eligible for the immediate waiver.
A lost reservation race that still leaves room at queue entry does not
increment `io_capacity_waits`.

`INFO stats` reports two cumulative counters summed over IO threads.

| Field | Meaning |
|---|---|
| `atomic_window_over` | Atomic groups the full-window waiver admitted above the window limit (an admission that took the waiver path after losing a race for a credit within the limit is not counted) |
| `io_capacity_waits` | Connections that joined an IO thread's capacity queue because a frame was refused for a full atomic window or a full owner inbox (a connection already queued is not counted again) |

Write EXEC and ordinary writing cross-shard scripts claim their declared key
sets before running commands. EXEC retains an arrival barrier in both modes,
then waits for all placements and WATCH validations. Cross-shard scripts keep
the one-wave PLACE path; their split-mode Lua body runs on the connection's
IO thread. Read-only/hinted script calls can use optimistic validation. A
crossing blind group can force placement to restart, so continuous contention
has no completion-time bound. See [Ordering and atomicity](ARCHITECTURE.md#ordering-and-atomicity).

The default is `atomic 1` since 1.1.2: ordinary multi-key mutations are
grouped. At `atomic 0`, ordinary multi-shard mutations still lack group-wide atomic
visibility, even when an MSET races a claim-first script. Use `atomic 1` for
that guarantee. EXEC and scripts retain their own admission machinery at
both settings. During a background save, a connection's later multi-key tasks
wait behind its earlier held writes on each owner.

### Pinning and local reads

The file-only spelling `pin yes` leaves the default alone; `pin no` translates
to the valueless `--no-pin`. A later `pin yes` does not undo an earlier `pin no`. `--help` prints usage and exits; it is not a knob.

Read-local works in fused mode only; `--read-local 1` with `--thread-mode 2s` is
refused at boot. A quota refusal or full lane **defers the frame,
never demotes it**: bytes remain unconsumed until lane work drains. Safety/ordering failures can still require owner
execution. RYOW uses the connection's live write-ring predicate, including its
arming fence, precise hashes/keysets and conservative overflow generation. See [Local reads](ARCHITECTURE.md#local-reads).
`read-local 1` also serves `HGET`, `HMGET`, `HGETALL`, `HKEYS`, `HVALS`,
`HEXISTS`, `HLEN` and `HSTRLEN` from immutable hash views. Eligible hashes have
at most 128 fields and a cached image no larger than 4 KiB, including metadata,
RESP encoding and allocation rounding. Hashes with field-expiry state and reads
without a safe cached view use the owner. There are 256 cache slots per shard;
no separate hash option is needed. Read-local 0 allocates no lane or hash-view state.

### Session ordering

The default `strict-order 0` applies to the whole server, with read-local either
off or on (and in the split mode of `tomokv-split`). Commands on the same key keep their order,
and a connection always reads its own writes unless another client changes that
key. Commands on different keys may take effect out of order in a pipeline,
as in Dragonfly; Redis preserves connection order. Replies retain request order.
Whole-keyspace and session commands keep their place, including DBSIZE, KEYS,
SCAN, FLUSH*, SWAPDB, SELECT, MULTI/EXEC, PUBLISH, WAIT and zero-key scripts.
PUBLISH waits for earlier commands and later non-publication commands wait for it;
consecutive publications can deliver to different channels in either order.
Pipelines mixing writes and PUBLISH are slower while subscribers exist.

With `--atomic 1` (the default), multi-key commands are atomic. Use one MGET,
MULTI/EXEC or script for a coherent multi-key observation. Separate GETs are
separate observations, and disabling atomic cross-shard writes removes the
guarantee for ordinary cross-shard mutations such as MSET. Ordering DBSIZE does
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
keyspace event or pub/sub push. Redis appends pushes synchronously. See all
[known limitations](RELEASE-1.2.1.md#known-limitations).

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
`strict-order 1` with `atomic 0` (`--strict-order 1 requires --atomic 1`), and
`tomokv` has no split mode at all: `--thread-mode 2s` is refused while the arguments
are parsed (`--thread-mode 2s is unavailable: tomokv is fused (1s) only; ...`), with or
without strict order. `tomokv-split` has no strict engine and refuses `--strict-order 1`
(`--strict-order 1 is unavailable in tomokv-split: the strict engine is fused-only and
lives in tomokv`). `strict-order` is boot-only: it is readable with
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
| `strict_gate_checks` | Writes checked against their connection's previous write, once per write and owner |
| `strict_gate_parks` | Commands deferred on an owner: writes whose predecessor was not yet performed, and later same-key commands of that connection waiting behind them |
| `strict_gate_polls` | Deferred commands examined by the owners' per-pass polls (an owner re-checks its deferred commands on every pass; busy owners receive no wake-up messages) |
| `strict_sleep_registrations` | Registrations of an owner, before it sleeps, on a connection whose deferred commands it holds |
| `strict_wakes_completer`, `strict_wakes_io`, `strict_wakes_m` | Wake-ups of a registered sleeping owner by the predecessor's completion, by its IO thread after retirement, and by the committed prefix advancing |
| `strict_gated_tasks`, `strict_peak_gated_tasks` | Commands deferred now; sum of the per-owner peaks |
| `strict_gate_wait_us_bucket_0` … `strict_gate_wait_us_bucket_31` | Park durations: bucket 0 counts waits under 1 µs, bucket b ≥ 1 counts waits from 2^(b−1) µs up to 2^b µs, bucket 31 everything longer |
| `strict_stall_age_us`, `strict_stall_client`, `strict_stall_op`, `strict_stall_owner`, `strict_stall_cmd` | The oldest parked command: age, client id, operation id, owner thread and command name (`0` and `none` when nothing is parked) |
| `strict_m_hold_ticket` | Non-zero while `DEBUG STRICT-M-HOLD` holds the committed prefix |
| `strict_mkread_attempts` | Multi-key read attempts (one per collection, optimistic or claimed) |
| `strict_mkread_retries` | Optimistic attempts whose check found a returned key changed |
| `strict_mkread_fallbacks` | Attempts that read under read claims after the optimistic attempts failed (two attempts; four for MGET, EXISTS and TOUCH) |
| `strict_mkread_lean_single`, `strict_mkread_lean_remote`, `strict_mkread_lean_owner`, `strict_mkread_lean_vremote`, `strict_lean_window_over` | The optimistic MGET/EXISTS/TOUCH reader: accepted attempts on one shard, accepted by the remote check alone, and accepted after an owner validation round; remote acceptances that validated a versioned key; and admissions through the full-window waiver (see [atomic admission](#atomic-admission)) |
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
[strict order](ARCHITECTURE.md#strict-order)). An owner
whose oldest parked command is at least 100 ms old logs
`strict IOP stall: age_us=... client=... op=... command=... owner=...` at most
once per second. With debug commands enabled, `DEBUG ORDER` prints the gate,
stall and committed-prefix fields, `DEBUG STRICT-HOLD <client-id> <shard> on|off` parks
that client's commands for one shard, and `DEBUG STRICT-M-HOLD on|off` holds the
committed prefix; these are test commands.

`reorder_retired=1` in 2s describes mode restriction, not removal of the 1s
mechanism. Split mode accepts only `reorder 0`; it
refuses `reorder 1` at boot, before the offline-twin normalization. Neither writeback deferrals nor reorder's
service budget is a wall-time latency guarantee; see `src/core/wb_rule.h:75` and
the header comment of `src/core/reorder_held.h`.

## Network and TLS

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
Unterminated inline requests have Redis's fixed 64 KiB `PROTO_INLINE_MAX_SIZE` bound and close with `ERR Protocol error: too big inline request`. Redis 7.4 does not expose a `proto-max-inline` CONFIG option. TomoKV's receive cursors remain 32-bit even when `client-query-buffer-limit` is set above that representation limit.
| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `port` | R | Integer 0..65535 | `6379` | Boot/GET/SET | `tcp_port` | Plain TCP listener; 0 disables it Source: `src/core/config.h:1187`. |
| `bind` | R | Whitespace-separated address list at boot; one distinct IPv4 address | `127.0.0.1` | Boot/GET/SET | `bind_ipv6_addresses_skipped` | Boot skips IPv6 addresses with a warning; multiple distinct IPv4 addresses, or no supported IPv4 address, fail. Live rebind uses the supported IPv4 listener. Source: `src/core/config.h:1237`. |
| `unixsocket` | R | Path string | Unset | Boot/GET | — | Optional Unix listener Source: `src/core/config.h:1265`. |
| `unixsocketperm` | R | Octal mode 0..777 | `0` | Boot/GET | — | 0 preserves umask; otherwise chmod the socket Source: `src/core/config.h:1267`. |
| `net-io` | T | `uring` or `epoll` (case-insensitive) | `uring` | Boot/GET | `net_io`, `multiplexing_api` | Network engine also selects uring/syscall persistence. CONFIG GET and CONFIG REWRITE report the configured engine; when an io_uring boot reservation failed and selected epoll, INFO's `net_io` and `uring_boot_fallback` show the effective one. Plain TCP uses multishot recv with an adaptive buffer ring by default; see [1.1.5 receive controls](#adaptive-receive-and-pass-budget-defaults-in-115). Source: `src/core/config.h:1690`. |
| `net-incoming-cpu` | T | `0` or `1` | `1` | Boot/GET | `net_incoming_cpu` (NAPI) | CPU-directed reuseport admission; exact IO CPU, then an IO in the same L3, then kernel hash fallback. Requires pinning. Source: `src/core/config.h`. |
| `net-busy-poll-us` | T | Integer `0..2147483647` | `0` | Boot/GET | `net_busy_poll_us` (NAPI) | NAPI polling budget in microseconds; zero performs no registration or dynamic NAPI allocation. Source: `src/core/config.h`. |
| `net-prefer-busy-poll` | T | `0` or `1` | `0` | Boot/GET | `net_prefer_busy_poll` (NAPI) | Kernel polling preference; effective only with a nonzero polling budget. Source: `src/core/config.h`. |
| `uring-recv-ring` | T | Canonical decimal -1, 0, or powers of two from 16 to 1024 | `-1` | Boot/GET | `recv_ring_thread_%u` (counters) | Auto starts with 64 buffers and grows to 128 under pressure; 0 preserves 1.1.4 receive policy, positive values fix the ring size. See [receive policy](#receive-ring). Source: `src/core/config.h:88`. |
| `pass-requests` | T | Canonical decimal -1..2147483647 | `-1` | Boot/GET | `pass_requests_thread_%u` (counters) | Auto engages a 256-request cap after a pass exceeds 512 requests; 0 disables the cap, positive values fix it. See [request budget](#request-budget). Source: `src/core/config.h:87`. |
| `maxclients` | R | Integer 1..4294967295 | `10000` | Live | — | Accept admission ceiling; concurrent acceptors reserve a shared slot atomically before adopting a client. Source: `src/core/config.h:1273`. |
| `timeout` | R | Integer 0..2147483647 seconds | `0` | Live | — | Idle normal-client timeout, 0 off; blocked/pubsub exempt, Source: `src/core/config.h:1278`. |
| `hz` | R | Integer 0..2147483647, clamped to 1..500 | `10` | Live | — | Client cron beats per second and per-beat client share; Redis 7.4 grammar and clamp; `src/core/client_hz.h`. Source: `src/core/config.h:1283`. |
| `dynamic-hz` | R | yes/no | `yes` | Live | — | Double effective hz while clients/hz exceeds 200, capped at 500; CONFIG reports the configured hz; `src/core/client_hz.h`. Source: `src/core/config.h:1290`. |
| `tcp-keepalive` | R | Integer 0..2147483647 seconds | `300` | Live | — | TCP keepalive for newly accepted clients; 0 off Source: `src/core/config.h:1300`. |
| `tcp-backlog` | R | Integer 0..2147483647 | `511` | Boot/GET | — | listen backlog, kernel may cap it Source: `src/core/config.h:1306`. |
| `client-output-buffer-limit` | R | Repeated `class hard soft seconds`; memory bytes, seconds 0..2147483647 | `normal 0 0 0`; `replica 256mb 64mb 60`; `pubsub 32mb 8mb 60` | Live | — | Classes normal, replica/slave, pubsub; replica round-trips as slave but is inert Source: `src/core/config.h:1312`. |
| `tls-port` | R | Integer 0..65535 | `0` | Boot/GET | — | Independent TLS listener; 0 allocates no TLS context Source: `src/core/config.h:1194`. |
| `tls-cert-file` | R | PEM path | Unset | Boot/GET | — | Server certificate chain Source: `src/core/config.h:1201`. |
| `tls-key-file` | R | PEM path | Unset | Boot/GET | — | Server private key Source: `src/core/config.h:1203`. |
| `tls-ca-cert-file` | R | PEM path | Unset | Boot/GET | — | Trusted client CA file Source: `src/core/config.h:1205`. |
| `tls-ca-cert-dir` | R | CA directory path | Unset | Boot/GET | — | Trusted client CA directory Source: `src/core/config.h:1207`. |
| `tls-auth-clients` | R | `yes`, `no`, `optional` (case-insensitive) | `yes` | Boot/GET/SET | — | Require, omit, or optionally verify client certificates Source: `src/core/config.h:1209`. |
| `tls-protocols` | R | Quoted space-separated TLSv1/TLSv1.1/TLSv1.2/TLSv1.3, case-insensitive | Empty → TLSv1.2 + TLSv1.3 | Boot/GET | — | Allowed protocol versions Source: `src/core/config.h:1221`. |
| `tls-ciphers` | R | OpenSSL cipher-list string | Empty → OpenSSL defaults, AES-GCM first | Boot/GET | — | TLS ≤1.2 cipher list Source: `src/core/config.h:1223`. |
| `tls-ciphersuites` | R | OpenSSL TLS 1.3 suite-list string | Empty → OpenSSL defaults, AES-GCM first | Boot/GET | — | TLS 1.3 suites Source: `src/core/config.h:1225`. |
| `tls-prefer-server-ciphers` | R | `yes` or `no` (case-insensitive) | `no` | Boot/GET | — | Prefer server cipher order Source: `src/core/config.h:1227`. |

Output limits count TomoKV's growable buffers and retained borrow segments;
hard closes at `>=`, soft closes after a continuous interval `> seconds`,
and zero disables each threshold (`tomokv.conf:94`, `src/core/io_loop.h:5306`).

## Persistence, databases, and memory

The Redis-compatible default is `databases 16`. Paper and benchmark launches set
`databases 1` explicitly to select the single-database image.

| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `dir` | R | Nonempty directory path | `.` | Boot/GET | — | Persistence directory Source: `src/core/config.h:1648`. |
| `dbfilename` | R | Nonempty filename without `/` | `dump.tomo` | Boot/GET | — | Snapshot filename; `<dir>/<dbfilename>` auto-loads at boot when AOF recovery supplied no base or increment plan Source: `src/core/config.h:1650`. |
| `save` | R | Repeatable positive seconds / u64 changes pairs; empty string disables | `3600 1 300 100 60 10000` | Live | Related: `rdb_changes_since_last_save`, `rdb_scheduled_saves` | Periodic snapshot clauses; first clause in a new source replaces prior source's schedule Source: `src/core/config.h:1590`. |
| `shutdown-on-sigint` | R | Space-separated `default`, `save`, `nosave`, `now`, `force` (case-insensitive); `save` and `nosave` conflict | `default` | Live | — | SIGINT shutdown policy; default follows the configured persistence policy, force permits exit after a failed final save Source: `src/core/config.h:1652`. |
| `shutdown-on-sigterm` | R | Space-separated `default`, `save`, `nosave`, `now`, `force` (case-insensitive); `save` and `nosave` conflict | `default` | Live | — | SIGTERM shutdown policy, with the same modifier grammar as SIGINT. Runtime Lua checks shutdown at its VM hook; a native handler must return before cooperative shutdown proceeds Source: `src/core/config.h:1653`. |
| `appendonly` | R | `yes` or `no` (case-insensitive) | `no` | Live | `aof_enabled` | ON starts an initial background rewrite; OFF drains, fsyncs and closes. Active atomic/persistence/topology transitions currently refuse the switch; see the persistence restrictions above. Source: `src/core/config.h:1668`. |
| `appendfsync` | R | `always`, `everysec`, `no` (case-insensitive) | `everysec` | Live | Related: `aof_fsyncs` | AOF batch sync policy, Known limitation with `always`: an EXEC that contains PUBLISH, SPUBLISH or SUBSCRIBE, and FUNCTION LOAD, DELETE, FLUSH and RESTORE, reply (and publish) before their record is synced, so a crash in that window can undo an acknowledged change. Ordinary write completion observes the durable frontier under `always` in both engines. Under `everysec` and `no` the engines differ: the strict engine (`strict-order 1`) completes a write at the written frontier (its record was handed to the kernel with write(2) before the reply, so a process crash cannot undo an acknowledged write; an OS crash or power loss can, up to about a second under `everysec`), while the default engine does not hold the completion (its reply can leave before the record's write(2), so a process crash can undo an acknowledged write; Redis writes the record before replying); the EXEC/FUNCTION exceptions above apply to every policy; see the release limitations before relying on mixed EXEC effects. Source: `src/core/config.h:1678`. |
| `appendfilename` | R | Nonempty name without `/` | `appendonly.aof` | Boot/GET | — | AOF name prefix Source: `src/core/config.h:1700`. |
| `appenddirname` | R | Nonempty name without `/` | `appendonlydir` | Boot/GET | — | Multipart AOF subdirectory under dir Source: `src/core/config.h:1702`. |
| `auto-aof-rewrite-percentage` | R | u32 percent | `100` | Live | Related: `aof_auto_rewrite_triggers` | Growth trigger, 0 disables automatic rewrite Source: `src/core/config.h:1704`. |
| `auto-aof-rewrite-min-size` | R | Memory, u64 bytes | `64mb` (67108864) | Live | Related: `aof_current_size` | Minimum size for automatic rewrite Source: `src/core/config.h:1711`. |
| `aof-use-rdb-preamble` | R | Only `yes` (case-insensitive) | `yes` | Live, fixed value | — | Base is a TomoKV snapshot, not a Redis RDB; `no` refused Source: `src/core/config.h:1717`. |
| `aof-timestamp-enabled` | R | `yes` or `no` (case-insensitive) | `no` | Live | — | Write AOF timestamp annotations Source: `src/core/config.h:1725`. |
| `aof-load-truncated` | R | `yes` or `no` (case-insensitive) | `yes` | Live, next AOF load | — | Discard only an incomplete final increment tail, or refuse recovery; older increments remain strict. CONFIG SET stores the next-load policy and CONFIG REWRITE persists it, Source: `src/core/config.h:1735`. |
| `locale-collate` | R | Locale name (empty selects environment) | `""` | Boot/GET/SET | `locale_collate` | SORT ALPHA without STORE; a locale snapshot per comparison context. Source: `src/core/config.h:1634`. |
| `databases` | R | Integer 1..256 | `16` | Boot/GET | Related: `dbN` (Keyspace) | Logical namespaces in the shared store; SELECT 0..N−1 Source: `src/core/config.h:1619`. |
| `proto-max-bulk-len` | R | Memory, 1048576..9223372036854775807 bytes | `512mb` (536870912) | Live | — | Redis configuration range; individual frames remain bounded by TomoKV's 32-bit Slice ABI Source: `src/core/config.h:1637`. |
| `client-query-buffer-limit` | R | Memory syntax, 1048576..9223372036854775807; zero is rejected | `1gb` (1073741824) | Live | — | Bound on pending input plus queued MULTI arguments; overflow closes the connection without a reply, before AUTH too, Source: `src/core/config.h:1626`. |
| `maxmemory` | R | Memory, u64 bytes | `0` | Live | — | Per-shard store budget, not a process RSS cap. Nonzero values force newly built strings over 192 bytes external. Idle-clock creation can fail without aborting the update; an unavailable clock reads zero. Existing larger embedded objects are excluded from clock population, but a shared page can still supply a timestamp. Source: `src/core/config.h:1558`. |
| `maxmemory-policy` | R | `noeviction`, `allkeys-lru`, `allkeys-lfu`, `allkeys-random`, `volatile-lru`, `volatile-lfu`, `volatile-random`, `volatile-ttl` | `noeviction` | Live | — | Eviction policy Source: `src/core/config.h:1563`. |
| `maxmemory-samples` | R | Integer 1..64 | `5` | Live | — | Eviction sample width Source: `src/core/config.h:1569`. |

Recovery uses AOF first when enabled; when no AOF base or increment recovery
plan exists, startup tries `<dir>/<dbfilename>`. Missing snapshot means empty startup; unreadable or invalid
snapshot fails startup. Choose a fresh directory for
an empty example. The save schedule describes periodic saves; it alone does not
establish shutdown durability (see `src/cmd/server_tail.cc:249`, `src/main.cc:65`).

**AOF after a crash in strict mode.** With `strict-order 1` every AOF write
takes a commit-order slot while it is not yet visible to anyone else: a plain
write when its command records it (one slot for all records of a multi-key
command on one shard), an atomic group (MSET, EXEC, script) before its decision
is published. An aborted group's reserved slot is filled by an abort record.
Recovery replays, per writer session, only the writes whose slots form the
contiguous run from the session's start; writes recorded past the first missing
slot are not replayed (`AOF warning: ... commit-order cut: N records ...` at
boot). The restored data is therefore a prefix of the commit order: no write is
restored without every write it followed on its connection or observed, and every
acknowledged write is restored: with `appendfsync always` the reply gate waits for
the same order frontier, and with `everysec` and `no` a write replies only after
its record was written, so a process crash loses no acknowledged write (an OS
crash or power loss can, as `appendfsync` describes). A crash can discard slightly
more of the newest, unacknowledged writes than without these records. The default
engine's AOF writer is unchanged: after a crash, a default-mode AOF can restore a
connection's later write without an earlier one, and with `everysec` or `no` a
process crash can lose acknowledged writes (see `appendfsync`). Both engines load files
of either engine and of 1.1.7. **Downgrade:** 1.1.7 refuses a strict-mode AOF
(`invalid AOF GCMT record`); restart with `--strict-order 0` and run
`BGREWRITEAOF` first, then the directory loads in 1.1.7.

### DBSIZE and INFO keyspace publication

In both database images, plain `DBSIZE` and INFO's keyspace section read
per-shard published counters. Each owner publishes at an executor batch boundary:
the count can lag its owner's mutations by **one batch boundary**, with no fixed
wall-clock bound while an owner is busy. A pipeline can observe the preceding
batch's count. With `atomic 1` the published counters also include the keys of
an atomic multi-key write that its owners have applied but whose group is not yet
decided, so a count can briefly include keys that are not yet visible, or keys of
an MSETNX that is about to be refused. `DBSIZE NOW` is TomoKV's exact-on-demand
extension; it scatters to all owners and counts the selected logical database
after earlier dispatched work, counting only the versions visible at its cut.
Neither mode reaps expired-but-resident keys merely to count them. In strict mode
(`strict-order 1`), DBSIZE and INFO keyspace instead count at one instant (see
[strict order](ARCHITECTURE.md#strict-order)).

INFO emits `dbN:keys=K,expires=E,avg_ttl=T,subexpiry=S` for each nonempty logical database. `keys` and
`expires` have the same one-boundary publication lag. `avg_ttl` is a nonnegative
millisecond estimate: with `databases 1`, the owner's existing millisecond beat
inspects at most eight owned shards and samples at most one volatile shard
(16 expiry-index slots), rotating independently of active expiry. Sampling also
runs when active expiry is disabled. A parked owner's beat resumes on its existing
wake or idle timeout; it does not add a timer or keep the owner awake. INFO subtracts the current
wall clock from that sample's mean deadline. It is zero when no keys have an
expiry or no sample has been recorded; an empty sample retains the preceding
estimate. Ordinary batches still publish key/byte/expiry/eviction counts and
hash-field TTL attention, without advancing the monitoring sample. It is an estimate, not an exact average
over every deadline; polling INFO visits no objects. All existing structure-size
locks remain unchanged; each store has a 16-byte cold sampling sidecar.
The regression fixture averages 128 successive sample windows and requires that
average to be within 10% of its known exact TTL mean; this is a fixture tolerance,
not an accuracy guarantee for an individual 16-slot estimate.

With `databases > 1`, each shard has 256 owner-private physical-namespace rows
and separate published key/expiry pairs and mean deadlines. Key and deadline
mutations update only owner-private rows; the batch boundary publishes dirty
rows. DBSIZE sums the selected physical row over the shards. INFO reads the
configured logical-to-physical map once, then the corresponding published rows.
This costs O(shards × configured databases), independent of the key population.
The multi-DB TTL estimate subtracts wall time from the published mean deadline,
clamping at zero. SWAPDB relabels the same physical counters; MOVE and FLUSHDB
account only for their affected namespaces. See the accounting tests in `tests/storesize.py`.

The published path currently emits `subexpiry=0`; it is not a hash-field TTL census.
The INFO field definitions and section routing are in [info.md](info.md).

## Collection encodings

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
| `hll-sparse-max-bytes` | R | Memory, 0..4294967295 bytes | `3000` | Boot/GET | — | Sparse HLL promotion cutoff; 0 forces dense on sparse growth, Source: `src/core/config.h:1745`. |
| `stream-node-max-bytes` | R | Memory, 0..4294967295; empty/bare unit = 0 | `4096` | Live | — | Stream macro-node byte rollover, 0 disables this axis Source: `src/core/config.h:1754`. |
| `stream-node-max-entries` | R | Canonical decimal 0..4294967295 | `100` | Live | — | Stream macro-node entry rollover, 0 disables this axis Source: `src/core/config.h:1755`. |

Aliases share canonical CONFIG storage. Integer sets have an independent
`set-max-intset-entries` limit. Fresh sets prefer intset, then listpack, then
hashtable according to the first member and size hint. An existing intset
exceeding its integer ceiling goes directly to hashtable; a non-integer
insertion can instead select listpack when both listpack limits fit. Removal
does not demote hashes, sets or sorted sets. Lists can return to listpack
after shrinking; see the measured cases below. All eight defaults match the
pinned Redis 7.4.10 oracle; its hash entry default is **512**, not 128.

## OBJECT ENCODING and string layout

TomoKV 1.1 reports the object's **current physical layout**: `int` holds a
canonical signed 64-bit integer, `raw` has a separate value allocation, and
`embstr` stores bytes inside the object allocation. Redis 7.4.10 also exposes
its representation, but retains the `raw` form selected by a previous modifying
write when a later command changes only its TTL. Thus its answer also reflects
how the value was written. Neither answer is a portable classification of the
value's bytes.

The recorded no-memory-limit release battery, [tests/rel11_encoding.py](../tests/rel11_encoding.py), compares
both thread modes and atomic settings against Redis 7.4.10. The complete case
table, exact binary digest, commands and limits of the checks are in
the release report kept in the development archive. Fused and split agreed at
each atomic setting. **The report separately flags an unresolved atomic-setting
difference for 1,024-byte cross-shard COPY/RENAME.** It remains a limitation: with no memory limit and budget 25, the grouped
COPY/RENAME clone can remain raw while the ungrouped form embeds. The original
report predates the memory-limit rule below; its pressure-switch observations
are not the stabilized behavior.

For newly built noninteger strings, values through 192 bytes fit inside the
object. With `maxmemory 0`, from 193 through 1,024 bytes, the allocator-rounded single-block cost
is compared with the rounded header-plus-payload cost. `embed-budget` permits
the stated percentage of extra bytes; zero permits only a free embedding. Key
length, namespace and reserved TTL space are part of the object, so there is no
universal length-only boundary in that interval. Above 1,024 bytes the value
has a separate allocation. With the battery's keys and default budget 25, the
tested lengths 0, 1, 44, 45, 192, 193, 512, 513 and 1,024 report `embstr`;
1,025, 8,191, 8,192, 8,193 and 1 MiB report `raw`. Redis changes from `embstr`
to `raw` between 44 and 45 bytes. Both servers report `int` for the tested
canonical integer forms, including both signed 64-bit limits; they report
`embstr` for the tested overflow and noncanonical forms (` 5`, `05`, `-0`,
`+5`, `5 `, `5.0`, `5e0` and the 20-digit unsigned maximum).

At boot budgets 0, 25 and 100, 192 bytes stays embedded and 1,025 stays external.
At budget 0, the tested 193- and 513-byte allocations embed for free, while
256, 512 and 1,024 bytes are external; budgets 25 and 100 embed all five.
CONFIG SET changes the rule for subsequent construction. In the measured live
transitions existing objects retained their representation, including a second
SET of the same value when its allocation was reusable; deleting and setting
the key exercised the new budget.

With **any nonzero `maxmemory`**, newly constructed strings above 192 bytes
are external regardless of budget, key length or current usage. This rule is
installed before snapshot/AOF loading. Changing the limit does not recode
existing objects; rebuilding them applies the current rule. Larger embedded
objects created before enabling the limit are excluded from idle-clock
population, but shared clock pages can still yield a nonzero OBJECT IDLETIME.
There is no memory-pressure hysteresis and DEBUG EMBED-FIT no longer exposes
`memory_short` or `memory_changes`. The length examples and generated table
below describe the recorded unlimited-memory setup, not a memory-limited boot.

Construction and mutation matter as well as length. SET variants, SETEX,
PSETEX, SETNX, MSET, GETSET, GETDEL followed by SET, a script's SET, EXEC's SET,
RESTORE and the tested snapshot/AOF reloads can build embedded values larger
than Redis's 44-byte limit. APPEND on a missing key follows fresh construction;
APPEND on an existing key, nonempty SETRANGE, SETBIT and writing BITFIELD
materialize `raw` at the default budget, including the tested writes which
change no bit. Empty SETRANGE and read-only BITFIELD retain the existing form.
A TTL update that reuses an aligned reserved deadline word can retain the
encoding. In the explicitly raw-seeded reconstruction cases, EXPIRE, PEXPIRE, EXPIREAT and GETEX with
EX/PX/EXAT/PXAT rebuilt eligible values into `embstr` without changing the
bytes. GETEX without options retained `raw`. PERSIST and GETEX PERSIST on a
raw object already carrying TTL storage retained `raw`; in CD4.15, PEXPIRE
first rebuilt the object and PERSIST retained that new `embstr` form. A second
SET changed a one-byte raw value to `embstr`, but retained a reusable raw
513-byte allocation. An encoding name therefore cannot prove that a specific
execution path ran.

The principal differences outside the detailed gate table are:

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
| CD4.9 successful SET, 513 bytes | raw | embstr | Owner builds inside the object block; below the prebuild boundary. |
| CD4.9 successful SET, 1024 bytes | raw | embstr | Owner builds inside the object block; below the prebuild boundary. |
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

The larger embedding range avoids a separate value allocation when the
allocator-rounded cost fits the configured budget. Performance: measured on
the reference machine: see the paper benchmark.

## Security, notifications, and observability

| Name | Kind | Type / grammar | Default | Change | INFO field | Semantics / parser anchor |
| --- | --- | --- | --- | --- | --- | --- |
| `requirepass` | R | String | Empty | Live | — | Default-user password; existing connections keep their authentication latch until RESET, Source: `src/core/config.h:1337`. |
| `protected-mode` | R | `yes`, `no` (case insensitive) | `yes` | Live | — | Refuse non-loopback clients without a configured password; GET emits yes/no Source: `src/core/config.h:1442`. |
| `enable-debug-command` | R | `no`, `yes`, `local` (boot literals) | `no` | Boot/GET | — | DEBUG access policy; local allows loopback/Unix clients Source: `src/core/config.h:1452`. |
| `aclfile` | R | Path string | Unset | Boot/GET | — | ACL LOAD/SAVE path; mutually exclusive with inline users Source: `src/core/config.h:1345`. |
| `user` | R | Repeatable `name rule...` | No inline definitions | Boot | — | Redis root ACL rules; selectors are unsupported; use ACL SETUSER live. CONFIG REWRITE writes the live ACL registry in ACL LIST form, or no user lines when `aclfile` owns the users, Source: `src/core/config.h:1347`. |
| `acl-pubsub-default` | R | `allchannels` or `resetchannels` (case-insensitive) | `resetchannels` | Live | — | Channel permission of new/reset users Source: `src/core/config.h:1366`. |
| `acllog-max-len` | R | u64 | `128` | Live | — | ACL LOG capacity per IO thread; 0 disables storage Source: `src/core/config.h:1377`. |
| `notify-keyspace-events` | R | Flag string: `K E g $ l s h z x e t d m n A`; empty off | Empty | Live | — | K/E channel kinds, event classes; A expands to g$lshzxetd and excludes m/n Source: `src/core/config.h:1575`. |
| `tracking-table-max-keys` | R | u64 | `1000000` | Boot/GET | — | Remembered-key bound per IO owner, 0 unlimited; allocated on CLIENT TRACKING use Source: `src/core/config.h:1584`. |
| `slowlog-log-slower-than` | R | i64 microseconds ≥-1 | `10000` | Live | Related: `slowlog_batches_timed`, `slowlog_entries_recorded` | -1 disables log, 0 logs all; default arms batch timing Source: `src/core/config.h:1382`. |
| `slowlog-max-len` | R | u64 | `128` | Live | — | Entries per recording thread; SLOWLOG LEN may exceed this number; 0 retains none, Source: `src/core/config.h:1389`. |
| `latency-monitor-threshold` | R | Canonical decimal 0..4294967295 milliseconds | `0` | Live | Related: `latency_events_recorded` | Command latency samples, 0 off; shares timing arming with slowlog Source: `src/core/config.h:1434`. |
| `latency-tracking` | R | `yes` / `no` | `no` | Live; file; REWRITE | Command execution histograms | Deliberate default deviation from Redis 7.4 (`yes`). Disabled tracking allocates no histograms. A tracking off/on switch during a script can leave its parent sample without nested-command samples in this checkout; see the release limitations. Source: `src/core/config.h:1394`. |
| `latency-tracking-info-percentiles` | R | Space-separated percentiles in [0,100]; empty string allowed | `50 99 99.9` | Live; file; REWRITE | INFO latencystats | Redis 7.4 grammar, ordering, duplicates and decimal formatting; empty list omits percentile values. Source: `src/core/config.h:1404`. |

## CONFIG and limits of this reference

CONFIG GET/SET use the table in `src/cmd/t_server.cc:308`. REWRITE requires a
startup file, preserves its directives outside
that table (`:681`) except inline `user` lines, which it replaces with the live
ACL registry as Redis's rewriteConfigUserOption does (none when `aclfile` is
set), canonicalizes encoding aliases (`:694`), and quotes/escapes
values (`:653`, `:723`). It writes save clauses separately and skips the fixed
AOF preamble declaration (`:643`, `:707`). This is not an export of CLI-only
placement overrides. See [configuration round-tripping](redis-compatibility.md#configuration-round-tripping).

`CONFIG GET zc-min*` reports the live owner threshold (`zc-min`, default `2048` bytes) and the
read-only lane capability (`zc-min-read-local`, always `0`). Owner-served GETs,
including fallbacks from an armed lane, borrow at value length >= `zc-min`;
0 disables borrowing. Scatter gather uses `min(zc-min, ValueSlot::kInline)`
when enabled and also copies when disabled. `ValueSlot::kInline` is 1,024 bytes,
so the default gather threshold remains at 1,024 bytes in 1.2. Owner-served GETs
of 1,024 bytes still copy; values of 2,048 bytes or more can borrow. Userspace TLS
copies replies.

Lane-served GET/MGET replies always copy the value before completing the read.
Their immutable capture is protected by QSBR only through the current reader
rotation. A blocked socket can retain a reply through later rotations, after
the owner may reclaim that value. The owner's borrow registry is an
unsynchronized, owner-only vector/index; a foreign lane cannot register there.
Consequently a lane borrow would need a new lifetime protocol. Merely assigning
`Op::zc_ptr`, or calling the owner's `FlatStore::borrow` on the lane, is unsafe.
The existing lane design keeps no store pointer in a completed reply.

## Worked example

Save the following as `build/docs-example.conf` (create `build/` first). It
uses real directives and leaves the shipped save/slowlog defaults armed. It is a
split-mode example, so it runs on the `tomokv-split` test build (`make tomokv-split`);
for `tomokv`, drop `thread-mode 2s` and `--ratio 6:2` (the reply then reports
`thread_mode=1s`):

```conf
bind 127.0.0.1
port 6399
thread-mode 2s
shards 16
read-local 0
key-lb 1
key-lb-damping -1
client-lb 0
reorder 0
save 3600 1
save 300 100
save 60 10000
slowlog-log-slower-than 10000
```

Mainline verification command, from the repository root, with a fresh data
directory and the gate's eight-core 6 IO + 2 executor geometry:

```bash
DOCS_DATA_DIR=$(mktemp -d /tmp/tomokv-docsregen.XXXXXX)
taskset -c 0-7 ./build/split/tomokv-split build/docs-example.conf --ratio 6:2 --dir "$DOCS_DATA_DIR"
```

From another terminal: `redis-cli -p 6399 PING`,
`redis-cli -p 6399 CONFIG GET databases`, and `redis-cli -p 6399 INFO server`.
Expect PONG, databases=16, thread_mode=2s, shards=16, read_local=0,
key_lb=1, client_lb=0, reorder=0. Stop with `redis-cli -p 6399 SHUTDOWN NOSAVE`.
The parser and serverless geometry check can validate this example without a
listener; live boot and these replies are maintainer-run checks.

`locale-collate` (default `""`, the environment) selects the collation for SORT/SORT_RO
ALPHA without STORE. It is accepted at boot and by CONFIG GET/SET/REWRITE. Runtime
updates publish a locale object; each sort retains its own comparison context.
STORE continues to compare binary strings, as in Redis 7.4.

## Script controls and shutdown

`busy-reply-threshold` and `lua-time-limit` are live aliases, in milliseconds,
canonical integer 0..LONG_MAX, default `5000`. Zero disables busy eligibility;
negative values are rejected. Runtime Lua has no instruction-count cap and is
not aborted merely for crossing this threshold. Every IO thread then answers
eligible new requests with BUSY. Requests already dispatched to the busy owner,
or behind unfinished connection work, may wait until the script ends or is
killed. The hook checks every 1,000 VM instructions; it cannot interrupt a
native command before that command returns.

SCRIPT KILL targets EVAL; FUNCTION KILL targets functions. A written body
returns UNKILLABLE even if the kill command names the wrong kind. An eligible
read-only body returns OK to its matching kill command; the wrong kind returns
BUSY naming the correct command. No eligible activation returns NOTBUSY.
SHUTDOWN NOSAVE remains available while busy. FUNCTION STATS reports
`running_script` name/command/duration_ms for a busy function and returns BUSY
for a busy EVAL. FUNCTION LOAD has a separate fixed 500 ms deadline. TomoKV
also uses it for FUNCTION RESTORE and first-use library materialization on a
thread; snapshot/AOF boot compilation uses no deadline. There is no option
restoring v1.0's instruction ceiling.

`shutdown-timeout` is live, seconds, canonical integer 0..2147483647, default
`0`. It bounds a final shutdown save; zero has no total deadline while progress
continues. At zero, cooperative waits fail after 10 seconds without progress,
including cancellation/drain waits. Positive values select a configured
coordination deadline instead; cancellation of an existing save and starting
the final save establish their own deadlines. Checks are cooperative, not a
wall-time interrupt of a native handler. A failed unforced shutdown leaves the
server running; logs explain whether it timed out, stalled or failed IO.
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
  the corresponding TomoKV mechanisms. `maxmemory-clients` does not implement
  aggregate client eviction; `list-compress-depth` does not compress quicklists.
- Loader cadence and per-cycle connection limits do not change scheduling.
  `io-threads`/`io-threads-do-reads` do not select thread count or mode: use
  process affinity or `place` (`thread-mode` and `ratio` select split mode only
  in `tomokv-split`).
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
| Stored | `maxmemory-clients` | `0` | Memory 0..INT64_MAX or 0..100% | Live |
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
| `include` | R | Path | — | Refused at boot | — | Not implemented: Redis expands included files in order and recursively, and TomoKV's reader takes one file. Put the settings in the one file or on the command line. Source: `src/core/config.h:1881`. |
| `rename-command` | R | `name newname` | — | Refused at boot | — | Not implemented: it would need the command registry and the ACL command lists remapped. Use ACL rules to hide a command. Source: `src/core/config.h:1881`. |
| `loadmodule` | R | Path and arguments | — | Refused at boot | — | TomoKV has no module support. Source: `src/core/config.h:1882`. |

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

## Adaptive receive and pass budget defaults in 1.1.5

TomoKV 1.1.5 defaults both `uring-recv-ring` and `pass-requests` to `-1`
(automatic). The receive ring starts at 64 buffers of 4 KiB, grows to 128 under
sustained ENOBUFS pressure, and shrinks after four low-connection sampling windows.
Eligible TCP sockets stay on multishot. The pass budget starts uncapped, engages
a 256-request limit after a pass dispatches more than 512 requests, and disengages
after 32 consecutive passes below 256. Both fused and split IO loops use it.

Both settings are boot-only and visible through CONFIG GET. INFO Stats reports
their per-thread counters. Explicit zero preserves the corresponding 1.1.4 path
without allocating that policy's sidecar; use both zero settings to restore both
old paths. Positive values fix the ring size or pass cap. See
[receive and loop configuration](#receive-and-loop-configuration) for grammar, lifetime rules,
fallbacks, transport exceptions and counter meanings.

## io_uring receive in 1.1.3

TomoKV 1.1.3 (`1.1.3-cpp`) changes how the io_uring engine receives on plain TCP connections.
In 1.1.3 and 1.1.4 this behavior followed from `net-io uring` and the kernel,
without a separate option. In 1.1.5, `uring-recv-ring 0` selects this legacy policy.

Each IO thread registers a ring of provided buffers (512 buffers of 4 KiB, 2 MiB per IO
thread) at boot. A connection starts with one multishot receive (`IORING_RECV_MULTISHOT` with
buffer selection) that stays armed across completions, so a reply-then-request exchange no
longer costs a re-arm and an empty receive. Each completion's bytes are copied into the
connection's read buffer through the same commit path as before; when the read buffer is full
the buffer is parked and the request is cancelled until the backlog drains, so TCP flow control
holds the rest, as before.

A completion of at least 2048 bytes, or one that lands on unparsed or parked input, switches
that connection to the single-shot receive straight into its read buffer (the 1.1.2 path),
which avoids the extra copy for large requests and pipelines: the multishot request is
cancelled, bytes that arrived before the cancellation are delivered first, in order, and only
then is the single-shot receive armed. After 4 single-shot receives in a row below 2048 bytes,
each onto an empty read buffer, the connection's next receive is multishot again. A connection
never has two receives armed.

| Area | 1.1.3 behavior | 1.1.2 |
| --- | --- | --- |
| Plain TCP on io_uring | Adaptive multishot receive per connection, as above | One single-shot receive per arm |
| Kernel without buffer-select multishot recv (once-per-process boot probe), or a ring that refuses the buffer registration | That IO thread (all threads, for the probe) keeps single-shot receive; one boot warning names the reason | — |
| A socket that refuses the multishot request (EINVAL/EOPNOTSUPP) | That connection is demoted to single-shot receive instead of being closed | — |
| TLS (including kTLS), AF_UNIX, `net-io epoll` | Unchanged | — |
| Memory | 2 MiB of provided buffers per IO thread, plus an 8 KiB descriptor ring | — |
| Observability | INFO Stats `net_io_recv_multishot_*`, `recv_multishot_thread_N`, `net_io_recv_adaptive_*`, `recv_adaptive_thread_N` ([info.md](info.md)); the shutdown report adds `recv_multishot` and `recv_adaptive` rows | — |

Close, QUIT, CLIENT KILL, protocol errors, end of stream behind parked bytes, query-buffer
limits and client migration between IO threads keep their 1.1.2 behavior: a connection's
receive request is cancelled and its final completion is the same lifetime fence that the
single-shot receive was.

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

## Connection balancing in 1.1.1

TomoKV 1.1.1 (`1.1.1-cpp`) turns on `accept-balance` by default. Each IO thread
still accepts on its own SO_REUSEPORT listener, but a new plain TCP or AF_UNIX
connection is then handed to the IO thread with the fewest connections
(connections already handed off and not yet adopted count), unless the
accepting thread holds fewer than `accept-balance` more than that thread. The
receiving thread adopts it before it serves the first command. In 1.1 the
kernel's flow hash decided, so a fixed set of connections could leave one IO
thread with several more connections than another, and that thread's latency
dominated the server's at high load.

| Area | 1.1.1 behavior | Option for 1.1 behavior |
| --- | --- | --- |
| Plain TCP | Least-loaded IO thread at accept; existing connections never move because of this setting (the client balancer is unchanged). | `accept-balance 0` (boot-only: restart needed). |
| AF_UNIX | Least-loaded IO thread instead of round-robin from the listener's owner. | `accept-balance 0` restores round-robin. |
| TLS | Unchanged: stays on the thread whose listener accepted it. | — |
| Simultaneous connects | Approximate. Exact (spread at most `max(accept-balance, 1)`) only when each connection is adopted before the next arrives; concurrent accepts on several threads can exceed that by a few connections. | — |
| Visibility | A handed-off connection appears in CLIENT LIST and `connected_clients` after its thread adopts it; `total_connections_received` counts at accept. DEBUG LBSIGNALS ends every thread row with `accept_inflight=<n>`, the handoffs reserved for that thread (always 0 with `accept-balance 0`). | — |
| FLIP | Fixed: a FLIP that ran while connections were being accepted could refuse with `ERR FLIP connection ownership count is not conserved`; the coordinator now waits for in-flight handoffs before planning. | — |

maxclients, protected mode and AUTH are decided on the accepting thread before
the handoff, exactly as before.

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
| EXEC refused by the restricted busy path, with no WATCH cleanup pending | `EXECABORT Transaction discarded because of: <BUSY reason>` |
| MULTI argument/queue allocation fails | `ERR out of memory`; this is distinct from queue-time maxmemory admission, which is missing in this checkout. |
| Expiry-index allocation fails while adding a TTL | `ERR out of memory` on expiry updates; insertion can use `OOM command not allowed when used memory > 'maxmemory'.` even when an allocation, rather than the configured limit, failed. Existing value/deadline remains unchanged. |
| Disallowed script command | `ERR command '<name>' is not allowed from scripts`; MGET, MSET, PUBLISH and multi-key DEL remain unsupported. |
| Undeclared key / write in read-only script | `ERR Script attempted to access an undeclared key` / `ERR Write commands are not allowed from read-only scripts.` |
| Final shutdown save fails, exceeds its budget or stalls | `ERR Errors trying to SHUTDOWN. Check logs.`; server remains alive unless FORCE was used. |
| Suspended long command abandoned on shutdown | `ERR server shutting down` |
| Busy parser sees an invalid frame, unknown command or wrong arity | Existing protocol/unknown-command/arity error is returned before BUSY where that check applies. |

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
| Diagnostic without a bound server context | `ERR no server context` |

DEBUG EMBED-FIT STATE reports per-shard `budget_percent`, `external`,
`embedded_free` and `embedded_budget`; it has no pressure-switch fields.

## Receive and loop configuration

These product options are boot-only integers. They work as command-line options or
as configuration-file directives without the leading `--`. `CONFIG GET` reports
them; `CONFIG SET` rejects changes. Both default to `-1` (auto) in 1.1.5.
Setting both to `0` preserves the 1.1.4 receive and scheduling policy.
Disabled controls allocate no policy sidecars or owned parked-input copies.
The legacy receive ring still exists when `uring-recv-ring` is zero.

| Option | Accepted values | Default | Meaning |
| --- | --- | --- | --- |
| `--uring-recv-ring N` | `-1`, `0`, powers of two from `16` to `1024` | `-1` (auto) | Provided buffers per IO thread, each 4 KiB |
| `--pass-requests N` | `-1`, `0`, positive integers through `2147483647` | `-1` (auto) | Requests parsed and dispatched per ordinary IO loop pass |

### Receive ring

`--uring-recv-ring 0` keeps 1.1.4's adaptive switching between multishot and
single-shot receives over 512 buffers. A positive value uses that many buffers
and keeps eligible TCP connections on multishot. Unsupported kernels, failed
initial buffer registration, and sockets refusing multishot retain the ordinary
single-shot fallback. TLS, Unix sockets and epoll do not use provided buffers.

In every multishot mode, a request that ends with ENOBUFS (no provided buffer was
free) is followed by exactly one plain single-shot receive into that connection's
read buffer, and the arm after it is multishot again; an arm that would find every
buffer pinned by parked bytes does the same. The kernel serves a pass's re-arms in
submission order and one request may take up to 32 buffers while its socket stays
non-empty, so re-arming multishot alone could lose that race on every pass while
the connection's input waited in its socket. Parked bytes are still delivered
first. `net_io_recv_multishot_enobufs` counts these terminations (each is followed
by one such receive); the `net_io_recv_adaptive_*` counters are unaffected.

Because of that receive, the ring size sets multishot capacity, not liveness. A
larger ring keeps more large receives on multishot, which copies each byte once
more (provided buffer to read buffer) than the plain receive. With 256 connections
sending 32-key MSET/MGET pipelines on 8 IO threads, 256 or 1024 buffers measured
10% slower on the strict engine and up to 15% faster on the default engine; small
requests saw no ENOBUFS at any size. The default therefore stays automatic; raise
it only after measuring the deployment's own traffic.

`--uring-recv-ring -1` starts with 64 buffers (256 KiB). Every 100 ms, a window
with at least 256 buffer-bearing completions, ENOBUFS terminations above 1% of
those completions, and more clients on the thread than buffers grows the ring to
the next power of two. The maximum is 128 buffers (512 KiB). Four consecutive
sampling windows with at most 64 clients shrink it to 64. Sampling uses the
thread's client population, including inactive clients. A sleeping thread samples
when its loop next runs; this is not a separate timer.

A resize registers another buffer group before moving new receive arms to it.
Existing requests are cancelled and retain their old group identity through the
original terminal CQE. Their parked FIFO slices also retain that identity. The
old group is unregistered and unmapped only after both counts reach zero. Failed
registration keeps the current group; failed unregistration retains old storage.
Only one group can be retiring. During a successful transition, up to 192 buffers
(768 KiB) coexist; steady-state capacity remains at most 128. Client migration
settles the FIFO before handoff and selects the destination's group when rearmed.

`INFO stats` and the human shutdown report contain one row per enabled thread:

```
recv_ring_thread_0:size=64,grows=0,shrinks=0,retired=0,failures=0
```

Prepared but dormant IO roles can also appear with zero activity.
`size` is the current arming group's buffer count. `retired` counts successful old
group unregistrations; `failures` counts failed resize registration/unregistration
attempts. The shutdown JSON contains the same fields in each thread's `recv_ring`
object. Existing `net_io_recv_multishot_*` counters report completions, ENOBUFS and
parking, and `net_io_recv_adaptive_*` identifies the legacy switching path
selected by `--uring-recv-ring 0`.

### Request budget

`--pass-requests 0` leaves parsing unchanged. A positive value limits the requests
published into the ROB in each ordinary IO loop pass, across all its connections
and parser visits. Published error replies count; partial input, empty inline
lines and refused dispatches do not. Each queued MULTI command and EXEC frame
counts separately. Transaction execution retains its existing atomic semantics.

`--pass-requests -1` starts uncapped. A pass dispatching more than 512 requests
engages a 256-request limit for subsequent passes. Thirty-two consecutive passes
with fewer than 256 requests disengage it. A pass with 256 resets the low-load
streak. This is a pass-count policy, not a wall-clock timeout.

Receive completions are always drained by the ordinary loop. While a cap is
engaged, receive handlers copy input and mark clients active; parsing runs in the
active-client walk. Unparsed input and reply order stay with each connection, and
the active set retries it on the next pass. Starting in 1.1.7, each capped pass
starts after the last connection it served, wrapping around to the beginning.
This applies to the automatic cap as well as a fixed positive cap. Every busy
connection that is eligible to dispatch receives service within a bounded
number of passes, instead of the same few connections repeatedly going first.
Connections held by backpressure or an ordering barrier still wait for that
condition to clear. The cap and its engage/disengage thresholds are unchanged.

If parsed arguments still pin the read buffer, input that cannot fit is copied
into owned FIFO storage and its provided buffer is immediately returned. Owned
bytes count against the client query-buffer limit and are freed on delivery or
close. A parked FIFO still cancels its receive for TCP backpressure. This applies
whenever the option is nonzero, including auto's uncapped state, so a cap never
retains provided buffers and composes with automatic ring resizing.

In split (`2s`) mode (`tomokv-split`), the budget belongs to each IO thread's parse/dispatch pass;
executor scheduling is unchanged. In fused (`1s`) mode it bounds the same input
work before the existing owner and reply work. It applies to non-TLS connections
on io_uring, including single-shot fallback and Unix sockets. Epoll and TLS keep
their existing path. Restricted busy-script service is outside the ordinary pass
budget, preserving BUSY replies and SCRIPT/FUNCTION KILL progress.

`INFO stats` and the human shutdown report expose:

```
pass_requests_thread_0:passes=0,requests=0,capped=0,deferred=0,engages=0,disengages=0,active=0,peak=0,copies=0,copied_bytes=0,owned_bytes=0
```

- `passes`, `requests`: completed ordinary passes and frames dispatched in them.
- `capped`: passes that refused parsing because the budget was exhausted.
- `deferred`: head-request deferrals at parser visits. Repeated visits can count
  the same deferred request again; this is **not** a count of all buffered frames.
- `engages`, `disengages`, `active`: automatic transitions and current engagement
  (positive fixed settings report active throughout).
- `peak`: largest completed pass, including uncapped auto passes.
- `copies`, `copied_bytes`, `owned_bytes`: parked-input copies, cumulative copied
  bytes and currently pending owned bytes. Delivery/close releases this storage.

The shutdown JSON uses the same fields in each thread's `pass_requests` object.
Counters are sampled independently with relaxed loads. They are diagnostics,
not a simultaneous snapshot of the whole process.

### Examples

```
tomokv --uring-recv-ring 64 --pass-requests 256
tomokv
tomokv --uring-recv-ring 0 --pass-requests 0
```

The flagless command uses both automatic controls. The last command restores
1.1.4 receive and scheduling behavior.

### Group reply batching (`wb-policy 2`)

Policy 2, the default in 1.1.6, groups each connection's requests that are parsed
and dispatched in one parser visit. Incomplete input, refused dispatches and a
per-pass request cap leave remaining requests for a later group. Each service
visit sends the ready, in-order prefix through its last complete group.

Ready replies within the first incomplete group can be released early when an
unfinished command in that group is classified as heavy, when an unfinished
request is waiting on an owner running a heavy command, when at least 512 bytes
are already staged, or when the ready reply prefix reaches 16,384 bytes. Heavy
commands include variable-work commands, scripts/functions, transactions,
blocking commands, scans and control commands. Ordinary GET/SET/MGET/MSET do
not become heavy simply because local reads are enabled. A blocked command or
admission barrier that needs earlier reply retirement also permits progress.
Finished fragments of a multi-owner request do not trigger the busy-owner escape.

A later group cannot extend the earlier group's hold. There is no policy-2
batching timer, estimated delay or completion-wait setting. Held connections are
revisited on relevant completion, input, owner-state or transport events. Idle
IO threads can sleep until those events arrive; normal maintenance continues.
Reply order, persistence fences, output limits and socket backpressure still
apply, and already staged output and pub/sub retain normal transport progress.

`INFO WRITEBACK` reports group sizes, send attempts, partial-send reasons,
held replies and event-driven service counters. A send can include several
groups, and partial output that joins its group's remainder before submission
counts as a whole send. See the [field reference](info.md#writeback).

### Incoming CPU placement and busy polling

`--net-incoming-cpu 1` is the default in 1.1.6. A new TCP or TLS connection is
served by the IO thread pinned to the core where the NIC delivers its packets.
If that CPU has no IO thread (for example, it runs an executor in split mode),
an IO thread in the same L3 cache domain is used when available. Otherwise
placement falls back to the kernel's connection hash. Selector setup failures
are logged and visible in `INFO NAPI`; inspect the placement counters to check
the result on your machine.

CPU placement bypasses `accept-balance` for TCP. Unix sockets still use
`accept-balance`; with `net-incoming-cpu 0`, plain TCP also returns to that
setting. `client-lb` now defaults to `0`; enabling it permits later connection
migration. In `tomokv-split`, FLIP can also move established connections. Placement therefore
applies at admission and is not a permanent affinity guarantee. CPU placement
requires worker pinning: use `--net-incoming-cpu 0` with `--no-pin` (or `pin no`).

`--net-busy-poll-us N` sets the per-IO network engine's NAPI busy-poll budget in
microseconds (`0..2147483647`, default `0`). `--net-prefer-busy-poll 1` requests
the kernel's busy-poll preference when the budget is nonzero (default `0`).
Both io_uring and epoll attempt to configure the kernel facility; unsupported
kernels or rejected settings log an error and continue with ordinary network
service. Check `registered` and `errno` in `INFO NAPI` before assuming polling
is active. Busy polling may consume CPU while waiting for packets; a successful
registration alone does not establish a performance benefit.

A zero budget performs no NAPI registration and allocates no dynamic polling
state. With CPU placement also disabled, no selector vectors are allocated.
Admission telemetry remains available with polling off. Loopback reports NAPI
ID 0 and cannot demonstrate real NIC polling effectiveness; epoll tracks one
current NAPI ID per instance. All three options are boot-only, appear in
`CONFIG GET`/`CONFIG REWRITE`, and reject live `CONFIG SET` changes.
