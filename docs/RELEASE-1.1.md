# TomoKV 1.1

These notes describe TomoKV 1.1 (`1.1-cpp`) as released. The section
"Performance against v1.0" gives the release measurements on the reference
machine; comparisons with other servers are in the paper benchmark.

## What changes for a user

| Area | 1.1 behavior | Option for earlier behavior |
| --- | --- | --- |
| Lua runtime | The v1.0 100,000-instruction ceiling is gone. Runtime bodies continue until completion, kill or shutdown. Eligible requests on every IO thread receive BUSY after the threshold. | No option restores the instruction ceiling. `busy-reply-threshold 0` disables busy eligibility, including KILL eligibility; it does not bound runtime. |
| Script commands | More direct single-key and reviewed keyless handlers are callable, including expiry/TTL operations and TIME. TIME is frozen for one activation. Declared keys remain mandatory. | No switch restores the old allowlist. |
| Functions | FUNCTION LOAD has a fixed 500 ms deadline. RESTORE and first-use library materialization on a thread share that bound in TomoKV; snapshot/AOF boot library loading does not. | No runtime deadline option. |
| Script placement | Writing cross-shard scripts claim keys before running Lua and retain one-wave placement. Read-only/hinted calls retain an optimistic path. In split mode Lua runs on the connection's IO thread. | Built in; no study switch. |
| Transactions and reads | EXEC waits for arrival and placement/WATCH validation in both modes. One-worker multi-key write units retain all-or-nothing history for readers holding a cut. | No unit-history switch. `atomic 0` still relaxes ordinary multi-shard writes, including MSET racing a claim-first script; use `atomic 1` to group them. |
| Strings | Newly built noninteger strings through 192 bytes embed. Without maxmemory, 193..1024 bytes can embed under the new live `embed-budget` percentage, default 25. Under any memory limit, new strings over 192 bytes are external. OBJECT ENCODING can therefore change after reconstruction or a TTL update. | `embed-budget 0` spends no extra allocation bytes but still allows free embedding; it does not restore the strict unlimited-memory v1.0 cutoff. Existing objects are not eagerly recoded. |
| Borrowed replies | `zc-min` defaults to 8192 value bytes, formerly 16384. Eligible worker replies borrow; read-local and TLS replies copy. | `zc-min 16384` restores the old threshold; `0` disables these borrows. |
| Long reads | BITCOUNT yields in slices in both modes; fused SCAN also slices and spreads new walks. `reorder 1` now learns and holds long reads while preserving connection order. Ready sends/wakeups are submitted before long service. | `reorder 0` disables held admission, not the built-in sliced-command service. The former scheduler is gone. |
| Local reads / reorder | Both options require fused mode. Split boot refuses `read-local 1` or `reorder 1`. | Set both to 0 in split mode, or select `thread-mode 1s`. |
| Writeback | The ready-output rule uses 512 reply units, each reply capped at 71 bytes, plus a separate 16384-byte escape. | `wb-policy 0` selects flush-all; it does not recreate the former policy-1 byte accounting. |
| Shutdown | Default `shutdown-timeout 0` allows a final save to continue while progressing; cooperative waits fail after 10 seconds with no progress. | A positive value selects a coordination deadline instead of the stall timer; 10 selects ten seconds, not Redis's replica-wait meaning. |
| Redis configuration | Stock Redis settings have explicit active, stored or inert-only policies. Reusing an arbitrary deployment config can fail or store a setting without implementing it. | Review the complete [compatibility inventory](configuration.md#accepted-redis-compatibility-settings). |
| Observability | New INFO fields expose busy handling, script placement, long-command service, idle activity, retention, prefetch, embedding budgets and boot fallback. | See [info.md](info.md); diagnostic counters are not performance results. |

Other built-in changes include worker batch prefetch, post-QSBR block reuse,
lazy channel mappings, transaction setup reuse, a remote SET/MSET prebuild
boundary above 8192 bytes, and a split executor spin limit of 64 empty passes.
These do not add configuration switches. The shipped defaults remain `2s`,
`atomic 0`, `databases 16`, automatic shard count, local reads/reorder off,
both balancing controls on, and periodic snapshots enabled. They are not the
paper's frozen `1s`, `atomic 1`, `databases 1`, explicit-shard, snapshots-off
configuration.

## Defects of v1.0 fixed in 1.1

Each line describes what a user could observe. The regression batteries live
in [tests](../tests).

- TLS commands decrypted in the same pass as a peer's close could be lost.
- A pipelined GET followed by XREAD beside an atomic EXEC could observe a torn state.
- Common expiry-based rate-limit and lock scripts were refused by the old command allowlist.
- A stock Redis 7.4 configuration could fail boot on recognized-but-unsupported syntax.
- An io_uring allocation failure could prevent startup instead of selecting epoll.
- A closed connection could retain a maxclients slot until its IO worker woke again.
- A transaction or script could read state after handing its lifetime to another thread.
- A finite script could be aborted solely for reaching the instruction ceiling.
- A connection could retain the storage of its largest EXEC or reply until close.
- An idle split server could leave expired keys resident across a long sparse expiry scan.
- BLMOVE/BRPOPLPUSH could wait indefinitely behind stale cut-window membership after being woken.
- Later multi-key commands could overtake the same connection's snapshot-held write, returning stale reads or letting an older SET overwrite a later MSET.
- Failed expiry-index allocation could acknowledge a deadline that idle expiry would never collect.
- Woken BLPOP operations after EXEC or a cross-worker script could omit their pop/delete keyspace notifications.
- When one EXEC or script readied several keys on one shard, blocked clients could wake in a different ready-key order from Redis.
- In atomic mode, two consecutive bare MSET or DEL commands of one connection could deadlock behind a transaction on the same keys and hang both connections permanently (pipelines of four or more commands on a small key set).
- A save (SAVE, BGSAVE, BGREWRITEAOF or the save schedule) that started while an EXEC was admitted but not yet published could stall, and commands sent during a background save could receive a wrong reply.
- Inside MULTI, a command that Redis refuses for memory at queue time was queued, and the transaction ran or failed only at EXEC.
- Toggling latency tracking while a script ran could record the script without its nested commands.
- Moving a shard between workers could race with pending atomic records and leak 16 KiB per move.

## Stabilization fixes

These fixes address the 1.1 integration and its regressions; they are separate
from the v1.0 defect list.

- Fused EXEC again waits at the arrival barrier, avoiding a deadlock behind its own connection's earlier write.
- Every IO thread uses the global script-busy state; kill commands distinguish EVAL from functions, and library loading has a deadline.
- BUSY replies clear reused reply slots so an old coded reply cannot prefix and shift the connection's responses.
- With reorder enabled, a SAVE waiting for an AOF rewrite services held reads instead of holding those reads for the whole wait.
- Snapshot drains service pending split-script Lua work; no-write/error-before-write scripts no longer wait forever under `appendfsync always`.
- Shutdown cancellation/drain waits are bounded by progress, and worker teardown waits for all thread-local exit scopes before joining threads.
- Any memory limit keeps new strings over 192 bytes external, avoiding the earlier enlarged idle-clock charge; the limit applies before recovery.
- Large SADD growth and declared-key lookup avoid the earlier repeated linear work.
- TLS drain/close paths preserve buffered commands and graceful close handling; ignored memory advice and CONFIG REWRITE normalization no longer turn a recoverable condition into a boot failure.

## Known limitations

- A command sent before the busy threshold and already waiting on a busy worker can wait silently until the script ends or is killed. Redis answers BUSY at the threshold.
- Keyspace-notification order between a waiting rival writer and a script can differ from Redis. Ready-key order across shards is not globally serialized.
- SLOWLOG order around a woken BLPOP remains unresolved: it can be recorded before an EXEC's queued SLOWLOG RESET and then disappear. fix3a's ordering patch was a candidate, not merged production code.
- `appendfsync always` does not hold back replies of EXEC with PUBLISH/SPUBLISH/SUBSCRIBE or FUNCTION changes until the corresponding effects are synced; a crash can lose an acknowledged change in that window.
- Scripts still refuse MGET, MSET, PUBLISH and multi-key DEL. Their private store does not evict. Native calls delay hook-based kill/deadline handling until they return. FUNCTION RESTORE's deadline is stricter than Redis's unbounded library restore.
- One-wave scripts can repeatedly restart against crossing blind writes; no bounded completion time is promised. A throughput collapse of about a second under heavy contention on a small atomic key set was seen on a development machine in v1.0 and 1.1 and has not been reproduced on the reference machine; the permanent hang in that scenario is fixed.
- A transaction already sent by a connection that is then closed or killed can take effect after the client saw the close, as in v1.0. Redis does not apply it.
- A BGSAVE was once refused with "Background save already in progress" while no save was running, under heavy load in testing; it was not reproduced.
- The default values of `client-default-resp`, `req-res-logfile` and `shutdown-timeout` differ from Redis 7.4; see [configuration.md](configuration.md).
- Under no memory limit and default embed budget, cross-shard COPY/RENAME can report raw at `atomic 1` where `atomic 0` reports embstr. An encoding name is not a portable value property.
- Stored Redis CONFIG names do not activate their features. This includes active-defrag/expiry/LFU tuning, aggregate client-memory limits, quicklist compression, TLS cache controls, Redis IO/CPU placement, and the other class b names in the compatibility inventory. `stop-writes-on-bgsave-error yes` does not enforce Redis's MISCONF write refusal. `shutdown-timeout` defaults to 0, versus Redis's 10, and means a final-save budget here.
- The implementation still contains armed aligned-word updates and per-operation sequence validation that conflict with the project's stated reader laws. See [reader contract](ARCHITECTURE.md#local-reads).

## Performance against v1.0

Measured on the reference machine (128-core EPYC 9754, GCC 13.3) during
release qualification, with v1.0 as the reference; loopback, `atomic 1`, one
database, 512 connections unless stated. Comparisons with other servers are in
the paper benchmark.

| Workload | 1.1 against v1.0 |
| --- | --- |
| EVALSHA, 8 server threads, 64 connections | about 5 times the rate in fused mode, about 13 times in split mode |
| EXEC of 8 commands, 8 server threads, 64 connections | 21–27% faster in fused mode, about 48% faster in split mode |
| SET of 256-byte values, 32 threads, pipeline 32 | 5% faster in fused mode, 10% faster in split mode |
| GET of 256-byte values, 32 threads, pipeline 32 | 5% faster in fused mode, 2.5% slower in split mode |
| GET and SET of 64-byte values, 32 threads, pipeline 32 | fused mode within 3% of v1.0 either way; split mode about 3% slower |
| MGET of 8 keys, 32 threads, pipeline 8, split mode | 1–4% slower, with more run-to-run variation |

The split-mode losses are known and not resolved in this release. Without a
memory limit, embedded strings use more accounted memory at some sizes: 332
bytes per key for 256-byte values (v1.0: 300) and 1,292 for 1,024-byte values
(v1.0: 1,068).

## Upgrade notes

1. Preserve the native snapshot/AOF files and the previous configuration before
   replacing a binary. 1.1 keeps the native file framing and accepts snapshot/AOF
   routing versions 1 and 2; there is no new file conversion step. Keep the
   recorded shard count and database configuration, and the same `dir`,
   `dbfilename`, `appenddirname` and `appendfilename`. AOF recovery takes
   precedence when a base/increment plan exists. These are TomoKV files, not
   whole Redis RDB/AOF files. DUMP/RESTORE's value codec is a separate facility.
2. Expect in-memory encodings to be selected again during load. Values and
   deadlines are recovered through the current constructors; embedding follows
   the current budget and memory limit. Do not assert the old OBJECT ENCODING
   answer after a restart. These notes do not establish cross-version restart
   or downgrade compatibility.
3. Keep explicit boot geometry. In particular a bare `--read-local 1` now fails
   because the default mode is split. `reorder 1` also fails there. Fused mode
   rejects a ratio or automatic role flipping.
4. Review settings whose meaning changed: the active busy threshold and alias,
   removed Lua cap, `reorder`, `zc-min`, embedding budget, and shutdown save
   budget. `busy-reply-threshold`/`lua-time-limit` now reject negatives; zero
   means no busy eligibility. CONFIG GET may show stored compatibility values
   without operational effect. Immutable settings reject SET before parsing.
5. `include`, `rename-command` and `loadmodule` are recognized but refused.
   IPv6 bind addresses are skipped with a warning; only one distinct IPv4
   listener address is supported. CONFIG REWRITE keeps the configured network
   backend even after an automatic epoll fallback and preserves quoted values.
6. Study switches were removed: SCRIPT-CLAIM-FIRST, SCRIPT-FRONT-RUN,
   UNIT-HISTORY, WORD-PUBLISH, EX-CHAIN-PREFETCH, IDLE-SPIN, SCRIPT-WAVE,
   EXEC-WAVE, SCAN-SPREAD, EX-WEAVE, LONG-YIELD, LONG-YIELD-SCAN,
   LONG-YIELD-QUANTUM and LONG-YIELD-RULE. Read-only diagnostics remain;
   scripts that try to toggle those study mechanisms must be updated.

[configuration.md](configuration.md) gives full option grammar and changed
control errors; [ARCHITECTURE.md](ARCHITECTURE.md) explains ownership and ordering.
