# Chaos correctness tool

Black-box Redis RESP2 invariants, Python 3 standard library only. The client
never starts a server. The separate self-test owns a Redis 7.4.10 process.
Use an isolated correctness server without eviction or external writers.
The namespace `chaos11:<seed>:` is reserved for this tool; it is cleaned at
startup. Do not run two tools with the same seed against the same server.

```sh
taskset -c 88-95 python3 tests/chaos11_unit.py
taskset -c 88-95 python3 tests/chaos11.py --host 127.0.0.1 --port 22000 \
  --scenario all --seconds 60 --seed 11011 --workers 4 \
  --conns-per-worker 3 --keys 256 --out build/chaos11/example
CHAOS_ORACLE=/path/to/redis-7.4.10/redis-server taskset -c 80-95 \
  python3 tests/chaos11_selftest.py --seconds 4 --cpus 80-95 --ports 22000-22049
```

The tool implements nine scenarios, with deterministic negative controls
and an oracle self-test. The optional `--without-faults` flag runs only a
partial self-test; full acceptance includes the fault cases.

| Scenario | Invariant | Accepted errors |
| --- | --- | --- |
| bank-exec | K accounts, initially 1,000,000 each; each EXEC transfers between distinct keys; every atomic audit sums to K × 1,000,000 | None |
| bank-script | Same, EVAL/EVALSHA with both keys declared; conditional variant returns 0 or 1 | NOSCRIPT on EVALSHA only: reload and retry |
| bank-watch | WATCH/GET/GET/MULTI/SET/SET/EXEC; retry nil EXEC; same sum | None; a nil EXEC is a normal conflict, not an error |
| counter | Positive INCR/INCRBY; each socket's own per-key replies increase; final acknowledged increments ≤ value ≤ acknowledged + uncertain increment amounts | None |
| order | Private keys and a sequential model; every pipeline reply equals its predicted value and position | Exact integer/range error only where the model predicts that INCR sees a non-integer or overflows |

Bank sets are separate unless `--shared-accounts` is supplied. Each configured
database is initialized and audited; worker sockets SELECT a stable database
by connection slot, evenly spread from database 0 to N−1. The same slot on
different workers shares a database, ensuring concurrent writers. All N
databases are initialized and audited; `active_databases` identifies the
subset with worker traffic. Four slots and 16 databases use 0, 5, 10 and 15. `--keys` is the size of each bank/counter
set; order divides at least that many private keys among the worker sockets.
Default bank audit is one EXEC with all GETs. `--audit script` declares every
key to one read script. `--audit mget` uses one MGET.

All requests have one monotonic absolute `--reply-timeout` deadline (default
20 seconds), including sending, fragmentation and response assembly. A timeout
is `hang`, stops the run, and attempts CLIENT LIST and INFO on the control
connection with a bounded diagnostic timeout. A malformed RESP frame is
`protocol`; unsolicited bytes/replies are `reply-count`. Unexpected errors,
including nested EXEC errors, are `error-reply`. Unexpected disconnects are
`connection-loss`. Tool exceptions are exit 2, never a passing result.

The worker RNG is `Random((seed << 32) ^ worker_index ^ 0xC11)`. Inputs come
from that stream; scheduling and therefore the number of completed inputs
vary. Values of at least 44 bytes include the connection and sequence IDs;
sizes zero and one cannot contain a complete identity tag.

| Injection | Certain failure |
| --- | --- |
| bank-leak | Debit without credit, then immediately audit: bank-sum |
| bank-nonatomic | Debit, hold until the audit completes, credit in finally: bank-sum |
| script-leak | Script debits without credit: bank-sum |
| watch-leak | WATCH transaction debits without credit: bank-sum |
| counter-hidden | Unaccounted DECR before final bounds check: counter-bound |
| order-swap | Swap two deliberately distinct replies before the ordinary checker: order |
| order-foreign | Replace a reply with a foreign connection tag: order |
| hang | Withhold PING's reply inside the transport until its real deadline: hang |

`--inject NAME` requires the associated scenario to be selected. These are
negative controls, never server patches. A self-test only accepts an injection
if the tool exits 1 and the named class is present, with no tool error.

## Output schema (version 1)

`summary.json` contains `schema_version`, normalized `options`, `seed`,
`started_at`/`ended_at` (Unix wall seconds), `server_info_start` and
`server_info_end` (raw INFO text, or an unavailable object), `scenarios`
(scenario name → `{operations, audits, unknown_outcomes}`), `active_databases`,
`violations_by_class` (class → count), `faults_done` (kind → count),
`faults_skipped` (capability → reason), `watch_aborts`, `injection`,
`diagnostics` (command → response/unavailable), `tool_errors` (strings),
`completed` (all final audits finished), `exit_code`, and `uncertainty_bounds`
(`counter_acknowledged_amount`, `counter_unknown_amount`,
`blocking_unknown_pops`, `blocking_unknown_pushes`, `ledgers_complete`).
Bounds are final only when `ledgers_complete` is true. Early stopped runs can
have incomplete ledgers; this never yields exit 0.

`violations.jsonl` contains one JSON witness per detected violation: `class`,
`scenario`, `connection`, `database`, `client_id`, `commands_in_flight`,
`replies_observed`, `replies_expected`, `wall_time`, `last_operations`,
`bytes_sent`, and optional check-specific fields such as `command`, `index`
and `key`. The ring holds eight request batches. Bytes up to 256 bytes are
UTF-8 or base64; larger bytes are length, SHA-256 and a base64 prefix. Large
arrays retain count, first/last entries and a digest. A failing indexed check
also records its exact command independently of that array truncation.

Exit 0 means no detected violation and completed final audits; 1 means a
violation, 2 means usage/tool error, 3 means unreachable at startup. Output
directories must be new or empty. The client writes only those two files.

## Guarantee boundaries

The [configuration contract](configuration.md#threads-placement-and-execution)
specifies EXEC and cross-shard scripts at either atomic setting. A read-only
EXEC uses one retained-version cut, including separate GETs; this is not a
general snapshot against unversioned plain writes. Bank writers are
transactions/scripts. Plain MGET audits require atomic 1 for TomoKV acceptance.
The [architecture guide](ARCHITECTURE.md#local-reads) describes the fused-only
GET/MGET lane and its separate connection-ordering contract.

The tool observes replies and state, not internal ownership, reclamation,
memory races, durability after restart or progress beyond the chosen timeout.
SHA-256 state fingerprints make interrupted order-pipeline state checking
compact; collision freedom is an explicit practical assumption. Counter
uncertainty can conceal errors no larger than the genuinely unacknowledged
increment budget. This is a randomized falsifier, not a proof that a server
is correct. The Redis oracle and deterministic injections prove the tested
checker cases, not every possible Python execution.

Protocol and transaction definitions: [RESP2 specification](https://redis.io/docs/latest/develop/reference/protocol-spec/)
and [Redis transactions](https://redis.io/docs/latest/develop/using-commands/transactions/).
The fixed Redis 7.4.10 executable, rather than the changing online docs, is the
behavioral oracle used by this tool.

## Move and expiry (stage 2)

`move` initializes K list tokens and K set tokens per database. LMOVE,
RPOPLPUSH and SMOVE use distinct source/destination keys. Each connection
also owns a rename token and four names; RENAME always targets a currently
absent name, never an existing token. A fresh name can be reused after its
previous token has moved away. Each mover is wrapped in EXEC, including at
atomic 0. Every EXEC audit gathers all lists, sets and rename names together
and compares the exact multiset, including multiplicity. Interrupted movers
have zero conservation tolerance: either complete outcome preserves tokens.
Rename recovery reads all four possible locations before choosing the next
absent destination. No error replies are accepted. `move-dup` pushes a second
copy; `move-loss` pops a token. Both must produce `move-token`.

`expire-mix` uses private slots with PX 50–2,000 ms. A SET sent at a and
acknowledged at b establishes expiry in [a+TTL−q, b+TTL+q], q=1 ms for
Redis integer-clock quantization. A GET sent at c and received at d is
early-missing only if d < a+TTL−q−tolerance; it is late-present only if
c > b+TTL+q+tolerance. The quantization bound is separate from the selected
tolerance, including tolerance zero. Tolerance defaults to 100 ms
(`--expire-tolerance-ms`). Observed absence is sticky until the next write.
No errors are accepted. An uncertain SET retires its private key generation;
a final GET must match either the prior value/TTL or the uncertain write.
An unacknowledged SET has no finite latest execution time until its value is
observed; that observation bounds its deadline. These uncertain generations
are counted, not silently reset. `expire-early` deletes a freshly armed key;
`expire-late` moves the checker's read clock beyond the latest legal deadline.
Both re-arm on fresh state at most ten times and fail as a tool error if a
window never opens; neither skips a failed arming.

## Faults

`--faults kill,drop,partial,bigpipe,pause,persist,slowcmd` (or `all`) starts
a separate process. Its RNG is `Random((seed << 32) ^ 0xFA017)`. It shuffles
the enabled kinds, then cycles through them with seeded delays. It only kills
IDs published by worker sockets, never the control socket or other clients.
Workers retain their observed reply prefixes when a socket dies. A kill intent
is published before CLIENT KILL so a fast EOF is attributable. Workers wait
for the fault process to finish before final audits.

| Fault | Action and accounting |
|---|---|
| kill | CLIENT KILL ID on a seeded worker connection; reconnect, retain uncertain sent operations |
| drop | Worker closes after a complete send or inside an incomplete frame, before reading; reconnect |
| partial | Split request bytes at seeded offsets, pause 1–50 ms; read the exact number of replies, then ECHO fence to expose duplicates |
| bigpipe | 1,000–10,000 commands; delay reading 30 ms, check every reply and ECHO fence. Uses the order model when available, otherwise an isolated SET/GET tagged-value pipeline |
| pause | Probe CLIENT PAUSE 50 WRITE once; refused command is recorded and skipped. Subsequent pauses are 50–200 ms |
| persist | Probe BGSAVE, BGREWRITEAOF and SAVE individually; record and skip refusals. Wait for previous background persistence before another request; scenario traffic remains concurrent |
| slowcmd | Built-at-start private fixtures: KEYS *, complete SCAN, SORT of 2,000 numbers, SUNIONSTORE/ZUNIONSTORE of overlapping 2,000-member inputs, LRANGE of 2,000 elements, and a declared-key script with 4,000 GET calls |

Probe refusals are the only broadly accepted fault errors. Normal scenario
commands retain their documented strict error rules even during faults.
Counters weight uncertainty by increment amount, and a frame known to be
incomplete cannot contribute. A reply read before a later disconnect is
acknowledged, including when the ECHO fence is interrupted. Unknown order
pipelines retain all full-command prefixes consistent with sent bytes and
observed replies; their private generations are retired and checked by an
atomic final read, not rebased to arbitrary observed state. Unknown banks
and movers have zero conservation slack: either outcome preserves the sum
or multiset. Expiry uncertainty is described above.

The self-test requires positive operations and audits in every selected
scenario, positive counts for every enabled supported fault, zero violations
on Redis, and the expected class for every injection. It checks Redis's
reported executable version is exactly 7.4.10 before booting. Every boot has
an `ss` free-port guard; every shutdown targets the owned Popen PID and
checks the port is free. All server/tool processes are taskset-pinned.

## Mode expectations

All rows below apply to split, fused and fused/read-local, with either one or
16 configured databases. Read-local itself is refused in split mode.

| Check | Redis | TomoKV atomic 1 | TomoKV atomic 0 | Contract reference |
|---|---|---|---|---|
| Bank sum, EXEC audit | Yes | Yes | Yes | [configuration contract](configuration.md#threads-placement-and-execution) |
| Bank sum, declared-key script audit | Yes | Yes | Yes | [configuration contract](configuration.md#threads-placement-and-execution) |
| Bank sum, plain MGET audit | Yes | Yes | Not an acceptance claim | [configuration contract](configuration.md#threads-placement-and-execution) |
| Counter replies and final bounds | Yes | Yes | Yes | [data plane](architecture/data-plane.md#three-completion-boundaries) |
| Private string reply/model order | Yes | Yes | Yes; no concurrent multi-key visibility assertion | [data plane](architecture/data-plane.md#three-completion-boundaries) |
| Move multiset, EXEC-wrapped movers | Yes | Yes | Yes | [configuration contract](configuration.md#threads-placement-and-execution) |
| Private TTL intervals | Yes | Yes | Yes | Local GET scope in [data plane](architecture/data-plane.md) |

These are acceptance expectations, not a statement that every observed binary
passes. The docs separately describe resource/conflict failures for cross-shard
scripts ([configuration contract](configuration.md#threads-placement-and-execution)). For this tool's
Redis invariant rule, such an unexpected error is still recorded as
`error-reply`; the tool does not silently accept a TomoKV-specific error.
The smoke wrapper passes all boot settings explicitly, following
`tests/differ_gate.sh:24–28,357–360`, with no gate invocation.

## Long runs

Choose assigned CPUs and ports before running. These examples use server
CPUs 80–87, client CPUs 88–95 and ports 22000–22149; replace them with your
allocation. Start the desired binary separately with `LC_ALL=C`, an empty `--dir` below `build/chaos11/`, `--save ''`,
`--appendonly no`, and the chosen mode/atomic/database flags. Before every
boot run `ss -H -ltn 'sport = :22000'` and require empty output. Retain the
exact child PID; terminate that PID after the client exits, wait for it, and
repeat the port-free check. `tests/_chaos11_runner.py` implements this lifecycle
for the self-test and smoke matrix. It never kills a process found by name.

Release, one hour per mode/atomic/database/fault cell, with a fresh seed per run:

```sh
LC_ALL=C taskset -c 88-95 python3 tests/chaos11.py \
  --host 127.0.0.1 --port 22000 --scenario all --seconds 3600 \
  --seed 220011 --workers 4 --conns-per-worker 4 --keys 512 \
  --databases 16 --audit exec --faults all --reply-timeout 20 \
  --out build/chaos11/release-long-220011
```

ASan and TSan, separately: one hour for ASan and 90 minutes for TSan per selected cell (the maintainer
supplies and starts the sanitizer binaries):

```sh
LC_ALL=C taskset -c 88-95 python3 tests/chaos11.py \
  --host 127.0.0.1 --port 22000 --scenario all --seconds 5400 \
  --seed 220012 --workers 2 --conns-per-worker 2 --keys 256 \
  --databases 16 --audit exec --faults all --reply-timeout 180 \
  --out build/chaos11/sanitizer-long-220012
```

Set `--databases 1` for single-database boots. Also run shared banks with
`--scenario bank-exec,bank-script,bank-watch --shared-accounts`; use script
audits in either atomic setting and MGET audits only at atomic 1. Run a clean
cell before the fault cell. This tool's counts are correctness coverage, not
throughput measurements. Preserve summary/witness files and remove unneeded
server persistence files so the combined run directories remain below 2 GB.

## Pub/sub and blocking

`pubsub-order` gives each connection its own publisher/subscriber pair and
a share of at least K channels. Each channel has one publisher and consecutive
integer payloads starting at 1. The subscriber requires exactly its next
number for that channel: cross-channel interleaving is unrestricted. The
SUBSCRIBE acknowledgements complete before publishing. PUBLISH must report
one subscriber. Every burst is drained and a final subscribed PING fences
surplus messages. No error replies are accepted.

The stream pair is deliberately healthy and excluded from kill/drop; those
faults still break the worker's ordinary socket, which sends a checked PING
before each publication burst. Pause, persistence and slow commands overlap
the stream pair. This checks the requested healthy-connection guarantee, not
replay or delivery across subscriber reconnection. `pubsub-gap` replaces the
first number with 2; `pubsub-dup` repeats 1 where 2 is required. Both use the
ordinary per-channel judge and must report `pubsub-order`.

`blocking` produces uniquely named tokens with RPUSH, consumes with BLPOP,
and uses BLMOVE to move from the first to the second list of a queue pair,
then BLPOP to deliver from the second list. BLMOVE itself is **not** delivery:
its returned token remains in a list. Nil blocking timeouts are normal, not
errors. No error replies are accepted. Each token's identity names its
database, producer and sequence; sequence modulo K fixes its queue pair.
Only that pair can contain or consume that token. Producer and delivery
ledgers use byte arrays rather than one Python object per completed token.
The tool has an explicit 100-million received-sequence allocation limit;
exceeding it is a tool error, never a passing result.

At the end, after workers and faults finish, one EXEC per database collects
all lists. Every acknowledged token must occur exactly once across observed
deliveries and remaining lists. An uncertain push permits zero or one copy,
never two. A complete BLPOP request without a reply adds at most one missing
token allowance to **that database and queue pair**. A received reply, even
if a later fence loses its connection, is accounted exactly. An uncertain
BLMOVE adds no loss allowance because it only moves tokens. Foreign tokens,
duplicates, unsent tokens and missing tokens outside the matching queue-pair
budget always fail. `blocking-dup` creates a second copy and `blocking-loss`
removes an acknowledged token without an uncertain consumer; each must
report `blocking-token`.

Both checks are expected in split/fused/read-local and either atomic setting
(the blocking check is a final conservation check, not a concurrent atomic
snapshot of a bare BLMOVE at atomic 0). The [data plane](architecture/data-plane.md)
describes blocking and pub/sub ownership, including close-time cancellation
of blocking state. There is no stronger reconnect/durability claim here.

Operation counts mean completed logical transfer attempts, increments, string
commands, mover attempts, TTL writes/reads, publications, or blocking
producer/consumer attempts. A conditional transfer returning 0, SMOVE returning
0 and a nil blocking timeout are valid completed attempts. WATCH aborts are
reported separately. Counts measure coverage, not performance.

## Resource and uncertainty limits

Valid RESP beyond the client's resource limits is a tool error (exit 2),
not a server protocol violation: 64 MiB reply buffering/declared length,
one million array elements, 64 levels of nesting, and 64 KiB headers.
The unit suite explicitly distinguishes these limits from malformed RESP.
The final suite has 36 serverless tests. Multiprocessing's temporary Unix
sockets are confined to `build/chaos11/tmp`, including library-owned files.

Blocking uncertainty is a conservative per-database, per-queue-pair **count**
budget. It does not reconstruct the identities or timing of tokens that an
unknown consumer may have received. A loss inside that budget can be hidden;
a duplicate or a loss outside it cannot. Counter uncertainty has the analogous
explicit amount budget. Server/resource limits, external writers, eviction,
wall-clock steps and client interruption fall outside a successful isolated
correctness run. Interruptions and insufficient coverage produce tool errors.

## Complete owned release launch

This optional wrapper starts the named release binary, checks readiness and
stops its exact PID even if the client fails. The client itself still never
starts a server. Run from the worktree root with a new directory name:

```sh
LC_ALL=C taskset -c 80-95 python3 - <<'PYTHON'
import sys
sys.path.insert(0, 'tests')
from _chaos11_runner import RUNS, V11, Server, cpu_list, run_tool
cpus = cpu_list('80-95')
root = RUNS / 'release-long-220011-owned'
flags = ['--ratio', '6:2', '--shards', '16', '--atomic', '1',
         '--databases', '16', '--enable-debug-command', 'yes']
with Server(V11, 22000, root / 'server', cpus, flags):
    command, result = run_tool(22000, root / 'client', cpus, [
        '--scenario', 'all', '--seconds', '3600', '--seed', '220011',
        '--workers', '4', '--conns-per-worker', '4', '--keys', '512',
        '--databases', '16', '--faults', 'all', '--reply-timeout', '20'],
        timeout=3900)
    print(result.stdout, end='')
    raise SystemExit(result.returncode)
PYTHON
```

`V11` defaults to `build/tomokv`; `CHAOS_CANDIDATE` selects another executable.
`CHAOS_V10` names the previous-version executable for cross-version repetitions.
`CHAOS_ORACLE` selects Redis; the oracle self-test still requires version 7.4.10. For a sanitizer run,
replace V11 with the maintainer's sanitizer executable path, use two workers
and two connections, reply timeout 180, and a new root/seed. Use 3,600 seconds
for ASan or 5,400 for TSan and set the wrapper timeout to at least duration +
960 seconds. For fused mode replace `--ratio 6:2` with `--thread-mode fused`;
add `--read-local 1` for the local lane. Match client --databases to the boot
and change atomic explicitly for each full-matrix cell.
