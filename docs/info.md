# INFO monitoring fields

`INFO`, `INFO DEFAULT`, `INFO ALL`, `INFO EVERYTHING`, and any section list
containing `KEYSPACE` include the keyspace section. Section names are insensitive
to ASCII case. Empty databases have no `dbN` line. The requested field grammar is
`dbN:keys=K,expires=E,avg_ttl=T,subexpiry=S`.

| Field | Meaning | Freshness in the published path |
| --- | --- | --- |
| `keys` | Resident keys in logical database N, including elapsed keys pending collection | One worker batch boundary |
| `subexpiry` | Number of hashes with at least one field deadline | Zero on the published path. A field-expiry indication requests a worker census. |
| `expires` | Keys with a logical key deadline; a persisted object retaining TTL storage is not volatile | One worker batch boundary |
| `avg_ttl` | Mean absolute key deadline rounded down to milliseconds, minus the current time, clamped at zero. Zero without volatile keys. | Exact for the published rows, aged at INFO time without a sampling interval |

Each shard publishes the key count, expiry count and deadline sum together.
Different shards can reflect different worker batch boundaries. There is no
global snapshot or fixed wall-clock staleness bound for the published path.
`DBSIZE NOW` retains the exact worker scatter when callers need a census.

INFO collects each section only when selected. `DEFAULT` expands the default
set; `ALL` and `EVERYTHING` select all supported sections (there are no module
sections). Multiple arguments select their union, case-insensitively, with no
duplicate sections. An unknown section alone returns an empty body.

In `STATS`, `foreign_read_occupied_cells` and `foreign_read_wildcard_cells` are
worker-maintained counts, summed over shards. Sampling them reads two atomic
words per armed shard, without scanning the 4096 filter cells. They are exact
after each worker transition completes, including poison/saturation rebuilds;
concurrent INFO can sample the update in progress, just as with the other
independent counters. There is no timed cache or millisecond staleness bound.
Both counts are zero when read-local is disabled and retain their gauge values
through RESETSTAT. These counters consume the filter's existing tail padding;
the disabled lane creates no filter allocation.

The published path is enabled in both database images. Multi-DB counters are
indexed by **physical namespace** within each shard. DBSIZE uses the operation's
stamped namespace; INFO captures one immutable logical-to-physical map, so SWAPDB
relabels counts without walking or moving keys. MOVE accounts for both source and
destination; FLUSHDB changes only its namespace, and FLUSHALL clears every row.

Single-DB gets the sum from the expiry calendar. Multi-DB publishes the
worker's totals for dirty database rows only. Both include elapsed resident
keys until collection. INFO combines deadlines across shards before rounding
and clamping once per database. A field-expiry or transaction census uses
the command's pinned time and the same arithmetic. Field deadlines do not
contribute to `expires` or `avg_ttl`. The counters follow the store on migration.

| Section | Worker scatter needed by its implementation? | Data read |
| --- | --- | --- |
| SERVER | No | Configuration, topology, clocks |
| CLIENTS | No | Existing connection catalog/counters |
| MEMORY | No | Published sizes/bytes and existing memory gauges |
| PERSISTENCE | No | Persistence manager reports/counters |
| STATS | No | Shard, thread, connection and network counters |
| COMMANDSTATS | No | Existing command call counters |
| WRITEBACK | No | Arrival groups, reply holds and send attempts |
| NAPI | No | Incoming CPU and per-thread admission counters |
| LB | No | Load-balancing signal snapshots |
| CPU | No | Process/child/main-thread CPU usage |
| LATENCYSTATS | No | Command execution histogram percentiles, when tracking is enabled |
| ERRORSTATS | No | Error accounting |
| REPLICATION / CLUSTER | No | Standalone compatibility status |
| KEYSPACE | For a field-expiry or transaction census | Otherwise uses published rows mapped to logical database names |

No INFO section requests a mutating worker operation. This change does not alter
the pre-existing sampling/synchronization of other INFO gauges.

`DBSIZE NOW` is a TomoKV extension, not Redis grammar.

### Hash-field expiry counters

`expired_subkeys` is the number of hash fields physically removed because their
field deadline elapsed, including active expiry, lazy expiry and an immediately
elapsed HEXPIRE-family deadline. Explicit HDEL/key deletion is not subkey expiry.
CONFIG RESETSTAT resets this counter, as in Redis 7.4.

TomoKV also retains two diagnostic fields used by the expiry batteries:
`expired_hash_fields` is the lifetime (not RESETSTAT-rebased) version of that
removal counter; `hash_field_expires` counts hashes registered for field-expiry
attention. The latter is an attention gauge, not a count of volatile fields:
stale registrations can remain until the worker's expiry cycle visits them.

COMMANDSTATS groups calls by top-level command. For example,
`cmdstat_client` includes CLIENT ID. The fields `calls` and `rejected_calls`
are integer counts. There is no separate `cmdstat_client|id` series.

## Worker service

The `fused_drain_*` counters described a timed drain in 1.2.1.
Start a new series for 1.3.

`INFO STATS` reports lifetime totals for [worker service](ARCHITECTURE.md#fused-executor-drain).
Workers publish separately. A cut can leave part of a producer queue for
later service. It does not imply a particular wall time or a trip to IO.

| Field | Meaning |
| --- | --- |
| `fused_drain_budget_hits`, `fused_drain_capped_batches` | Both count cuts when a visit spends its allowance and other work waits. Do not add them. |
| `fused_drain_max_us` | Largest measured drain interval across workers, rounded up to microseconds. A sweep can span intervals. |
| `fused_drain_batches` | Units run in the drain, including partial batches. |

`INFO SERVER` reports `task_lane_slots` per producer, `task_lane_mask`,
`task_lane_stride_bytes` and `read_local_lane_slots`. Capacity differs
from actual queue depth. For the strict engine, `strict_stall_age_us`,
`strict_stall_client`, `strict_stall_op`, `strict_stall_owner` and
`strict_stall_cmd` identify the oldest observed gated operation.
The watchdog logs to stderr at ages of at least 100 ms, at most once
per second per worker. It neither times out commands nor watches all queues.

## Delivery and memory

A command, script or entire EXEC samples the pubsub hard limit once.
The default is 32 MiB. Zero removes the byte caps. Events count encoded
frames before subscriber fan-out. Tracking uses a separate allowance for
encoded invalidations. The last exactly fitting item survives. See the
[one-byte overflow examples](../README.md#differences-from-redis).

| Field | Section | What to check |
| --- | --- | --- |
| `notify_events_dropped` | Stats | Lost keyspace events, including the suffix after the first excess. A deferred event is not a loss. |
| `notify_events_dropped_bytes` | Server | Encoded bytes of lost events. |
| `tracking_flush_fallbacks` | Server | Whole-cache fallbacks under pressure. These can discard extra keys. |
| `mem_clients_normal` | Memory | Client memory charged by the client budget. Compare with `maxmemory_clients_limit` in Server. |
| `atomic_cached_bytes`, `atomic_metadata_and_loan_bytes` | Server | Spare atomic storage and retained metadata plus outstanding loans, in bytes. The latter does not isolate loans. Each shard keeps up to 4 MiB of value blocks and 4 MiB of records for reuse and gives back what nobody took between two visits of its timer. Under a `maxmemory` they take at most the shard's part of what is free, do not count against the limit, and go when the server is full. |
| `reclaim_pending_objects` | Server | Objects still awaiting destruction. A successful UNLINK need not reduce resident bytes immediately. |

The old boundaries of 1,024 per event batch, 4,096 keyless entries per
shard and 65,536 shared in flight no longer describe the drop policy.
Draining 32 items in a maintenance turn was a service quota. Keyless
events can wait for room. IO inbox pressure can delay new writes.
For source order, compare the actual pushes for each writer and publishing
home. A count cannot establish the order of EXEC children, Lua calls or
arguments. A PUBLISH reply can precede subscriber receipt. A tracking
redirect failure requires the client to discard stale state.

With local reads enabled, `INFO SERVER` separates these byte gauges.

- `hash_view_limit` is the most that one shard's hash views and directories
  may take: the shard's share of the processor's outermost caches, or of the
  memory limit if that is less. Zero means that no cache size is known; hash
  reads then run at the workers. Independently, a view holds up to 8,192
  fields and one local read can copy at most 64 KiB. A larger copy runs
  on the worker holding the key and can pause there.
- `hash_view_directory_bytes` covers the cache directories, which grow with
  the views, and the workers' notes, which grow with the hashes that are read.
  Both keep their size.
  `hash_view_physical_bytes` includes directories and allocated arrays.
  Subtract directories and `hash_view_live_bytes` to obtain
  `hash_view_retired_bytes`, still charged until grace. Add outstanding
  `hash_view_reserved_bytes` when testing a new allocation.
- `hash_view_boot_ceiling` and `hash_view_ceiling` give the initial and
  current limits. `hash_view_headroom` and `hash_view_debt` describe room
  and excess. `hash_view_refusals` counts refusals. `hash_view_shed_bytes`
  counts bytes shed.
- `rl_capture_N_<result>` reports commands and private reply bytes per
  worker, including copies discarded on validation failure.
  `rl_capture_N_scratch_bytes` gives live and peak overflow allocations.
  `rl_retire_N` reports entry capacity, pending, resize and cache bytes,
  the current nonempty interval in ns and denied growth attempts.

`INFO MEMORY` reports channel payloads in `mesh_reserved_bytes` (virtual)
and `mesh_touched_bytes` (resident). Add one system page per mapping
with a private teardown header when accounting for that header. Count
actual mappings. Client transfer storage depends on client balancing.
Allocator and page-table costs are separate.

`INFO SERVER` also exposes `expiry_calendar_bytes`, `expiry_maintenance_actions`,
`expiry_key_overdue_ms_max`, `expiry_field_overdue_ms_max`,
`expiry_action_ns_max` and `expiry_service_ns_max`. Separate lateness
in milliseconds from service time in nanoseconds. `eviction_examined_slots`
counts slots and `eviction_deficit_bytes_max` records the largest shortfall
that the memory budget could not cover.
An overdue item can still be pinned.

## Fields added in 1.2

| Field(s) | Section | Kind | Meaning |
| --- | --- | --- | --- |
| `io_capacity_waits` | Stats | counter | Joins of the capacity queue for [multi-key work](configuration.md#atomic-admission), a group barrier or a full worker inbox. Summed over workers, cumulative. |
| `tomokv_engine` | Server | text | `strict` when `strict-order 1` selected the strict engine; absent in default mode. |
| `strict_order`, `strict_*` | Server | counters and gauges | Present only in strict mode: the write gate, deferred commands, the committed prefix and multi-key read validation. Every field is defined in the [strict-order INFO table](configuration.md#session-ordering). |
| `read_local_hash_*` | Stats | counters and gauges | Present only with `read-local 1`: local hash reads; see [local hash read counters](#local-hash-read-counters). |
| `read_local_order_key_admits`, `read_local_order_key_kept`, `read_local_order_key_drain_admits` | Stats | counters | Present only with `read-local 1`: key-conflict ordering of local reads; see [idle and pass counters](#idle-and-pass-counters). |

## Fields removed in 1.3

See the [monitoring changes](RELEASE-1.3.md#monitoring-changes) for a table
of retired counters, including individual fields of per-worker rows.

- `atomic_window_over`, `atomic_credit_pool`, `atomic_credit_debt` and, with
  strict order, `strict_lean_window_over`. The shared window they described is
  gone: each worker has a share of its own.
- All fields of split mode and automatic role changes, including the FLIPCTL
  section.
- `tomokv_keylb_hysteresis_refused`, `tomokv_keylb_cooldown_refused`,
  `tomokv_keylb_hot_bucket_refused`, the `tomokv_keylb_damping_*` fields and
  the nine `*_spread_*` fields of the LB section. They described the central
  planner. Threads now settle moves between each other, and the LB section
  counts that instead.
- `ex_weave_gate_skips`, `ex_weave_owners_on`, `ex_weave_probes`, `ex_weave_switches`,
  `ex_chain_prefetch_batches` and `ex_chain_prefetch_tasks`. The prefetching
  that they switched is always on.
- `wb_policy`, `wb_small_pipe`, `wb_complete_visits` and `wb_complete_wait_*`,
  `net_busy_poll_us`, `net_prefer_busy_poll` and `net_incoming_cpu`, with the
  options of these names.
- `embed_budget_shardN`, `script_front_runs` and `read_local_hash_views_rebuilt`.

### Local hash read counters

With `read-local 1`, INFO stats reports these counters, summed over threads and
shards. Except for the two gauges, they are rebased by CONFIG RESETSTAT.

| Field(s) | Meaning |
| --- | --- |
| `read_local_hash_hits` | Hash reads answered from an immutable hash view on the connection's thread. |
| `read_local_hash_fallback_view`, `_typed`, `_expired`, `_atomic_pending`, `_seq_churn`, `_inflight_write`, `_other` | Hash reads sent to the worker, by reason: no matching view (not built yet, or dropped), a key that does not hold a hash, an expired key, a pending atomic version or local-read hazard on the key, concurrent table change, an unfinished write of the connection to that key, or another reason. |
| `read_local_hash_fallbacks` | Sum of the fallback counters. |
| `read_local_hash_views_built` | Views built by a worker read of a hash that was read before, once the worker has sent at least as many bytes for it as the view takes to copy. A write drops the view. |
| `read_local_hash_dropped_write`, `_dropped_retire`, `_dropped_atomic`, `read_local_hash_evicted_clock` | Views dropped because a write changed the hash, the hash object was retired, an atomic write touched it, or the cache's CLOCK replacement gave the slot to another hash. |
| `read_local_hash_refused_cap` | View builds refused because the image alone is over `hash_view_limit`. The next attempt waits until twice as many bytes were sent for that hash. |
| `read_local_hash_refused_budget` | View builds refused because the views in use, or those waiting for their readers, fill `hash_view_limit`, or by `maxmemory`. |
| `read_local_hash_refused_unsafe` | View builds refused while the key had a pending atomic version or a local-read hazard, or when the hash changed during the build. |
| `read_local_hash_refused_ttl` | View builds refused for a hash with field-expiry state. |
| `read_local_hash_refused_oom` | View builds whose allocation failed. |
| `read_local_hash_view_count`, `read_local_hash_view_bytes` | Gauges: views currently published and their allocated bytes. |

## Fields added or clarified for 1.1

Names ending in N below use a decimal shard/thread index; the source format
spelling `%u` in the tables denotes that index. Unless a row says gauge,
maximum, constant or text, a counter is cumulative since process start and
is not reset by CONFIG RESETSTAT. Worker snapshots can lag and fields do not
form one consistent global snapshot. A counter proves that a path was visited,
not that its operation completed successfully or improved performance.

`net_io` and `multiplexing_api` report the effective backend, while CONFIG GET
net-io retains the requested backend. The `reorder` field gives the effective setting.

### Server

| Field(s) | Kind / unit | Meaning |
| --- | --- | --- |
| `uring_boot_fallback` | flag | 1 when requested io_uring fell back to epoll during boot; 0 otherwise. CONFIG retains the requested engine. |
| `uring_boot_errno` | errno | Saved io_uring boot failure errno; zero without a recorded failure. |
| `uring_boot_reduced_rings` | count | Boot ring reservations that needed a reduced size; there can be two reservations per worker. |
| `config_rewrite_normalized_values` | counter | Multi-token values whose serialized quoting/spacing CONFIG REWRITE normalized; cumulative, not a count of rewrite calls or all quoted values. |
| `lazy_mapping_advice_refused` | flag | 1 after MADV_NOHUGEPAGE returns EINVAL/ENOSYS and the mapping is retained; 0 otherwise. Other advice failures can still fail allocation. |
| `os` | text | uname system, release and machine, emitted when uname succeeds. |
| `server_time_usec` | microseconds | Current Unix wall-clock time, emitted when gettimeofday succeeds. |
| `redis_ignored_config_options` | counter | Accepted non-default stored compatibility settings at boot or CONFIG SET; counts occurrences, not distinct names. |
| `bind_ipv6_addresses_skipped` | counter | IPv6 bind addresses skipped by the boot parser. |
| `reorder_held_admissions` | counter | Present only with reorder enabled. Long-read commands admitted to the held scheduler, summed across workers. |
| `reorder_held_peak` | sum of maxima | Present only with reorder enabled. Sum of per-worker held-queue high-water marks; not a simultaneous process peak. |
| `reorder_time_share` | ratio | Present only with reorder enabled. [Time of all other commands](design/long-reads.md#how-the-time-is-shared) for one unit of time of long work while both wait. 1 means equal turns. |
| `reorder_medium_aside` | 0 or 1 | Present only with reorder enabled. Whether [medium reads](design/long-reads.md#medium-reads) are set aside at present (1) or run with the other commands (0). |
| `reorder_time_share_steps` | counter | Present only with reorder enabled. How often the search changed that share. |

### Clients

| Field(s) | Kind / unit | Meaning |
| --- | --- | --- |
| `maxclients` | client limit | Current live connection admission ceiling. |

### Memory

| Field(s) | Kind / unit | Meaning |
| --- | --- | --- |
| `used_memory_human`, `used_memory_peak_human` | formatted bytes | Readable forms of used_memory and its observed peak; RESETSTAT resets the peak to current accounted usage. |
| `used_memory_overhead` | bytes gauge | Accounted used_memory minus object bytes; includes slot, retained and cache charges. Process overhead is separate. |
| `used_memory_rss_human`, `used_memory_scripts_human`, `total_system_memory_human` | formatted bytes | Readable forms of the fields without `_human`. |
| `used_memory_peak_perc`, `used_memory_dataset_perc` | percent | used_memory in percent of its peak, and the dataset in percent of used_memory. |
| `mem_fragmentation_bytes` | bytes gauge | allocator_resident minus allocator_allocated. |
| `used_memory_scripts_eval` | bytes gauge | Sources of the scripts cached by EVAL and SCRIPT LOAD, with their table entries. |
| `used_memory_functions` | bytes gauge | The same number as function_library_bytes. |
| `used_memory_scripts` | bytes gauge | Both together. They are outside used_memory. SCRIPT LOAD, EVAL, FUNCTION LOAD and transactions that would exceed `maxmemory` with them are refused; a plain write goes by the dataset alone. |
| `used_memory_pubsub` | bytes gauge | Names of channels and patterns that connections are subscribed to, with their table entries. They are outside used_memory. SUBSCRIBE, PSUBSCRIBE and SSUBSCRIBE that would exceed `maxmemory` with them, the scripts and the libraries are refused. |
| `maxmemory_human` | formatted bytes | Readable current maxmemory limit. |
| `total_system_memory` | bytes gauge | Physical page count times page size from sysconf, if both succeed; not a container memory limit. |
| `mesh_reserved_bytes` | bytes gauge | Virtual mapping bytes reserved for client, release, transfer and task channels, summed across threads. |
| `mesh_touched_bytes` | bytes gauge | Resident pages in those channel mappings, queried by the mapping helpers; distinct from used_memory. |

### Persistence

| Field(s) | Kind / unit | Meaning |
| --- | --- | --- |
| `rdb_last_bgsave_time_sec` | seconds | Duration of the last successful non-AOF-rewrite snapshot, including synchronous saves; -1 before a successful save. |
| `shutdown_unlimited_saves` | counter | Final saves started with shutdown-timeout 0, not successful completions. |

### Stats

| Field(s) | Kind / unit | Meaning |
| --- | --- | --- |
| `word_publish_incr`, `word_publish_ttl` | counters | Integer and deadline word publications. Armed readers require replacement. |
| `word_publish_unaligned` | counter | Deadline-word publication attempts declined for an unaligned slot. It does not count every unaligned INCR fallback. |
| `external_inplace_overwrites` | counter | External-string overwrites reusing the existing allocation on the eligible unarmed path. |
| `atomic_cancel_walks_skipped`, `atomic_cancel_walks_taken` | counters | Cancellation-walk decisions with atomic pending state: unnecessary walks skipped / required walks entered. |
| `atomic_deferred_examined` | counter | Deferred scatter states examined by reclamation, including repeated examinations of a waiting state. |
| `atomic_deferred_examined_max` | maximum | Largest examined count in a normal-budget reclamation pass, max across IO workers. |
| `atomic_deferred_waiting_hwm` | maximum | Largest deferred-destruction queue seen on any IO worker, not a sum of queue peaks. |
| `atomic_deferred_tasks`, `atomic_deferred_polls` | counters | Tasks enrolled in the worker deferred-wait list / visits that poll those tasks. |
| `atomic_txn_setup_arena_reuses`, `atomic_txn_setup_state_reuses` | counters | Reuse of a transaction argument arena / recycled EXEC state. |
| `atomic_txn_setup_key_probes` | counter | Key probes performed during transaction claim/history setup. |
| `atomic_group_claimed_writes` | counter | MSET groups that took claims because an EXEC, script or claimed multi-key command, refused by a blind group, was still waiting for one of their keys. MSETNX, DEL and UNLINK groups always take claims and are not counted. |
| `exec_wave_bells`, `exec_wave_bell_skips` | counters | EXEC wake notifications sent / redundant notifications suppressed by the wave bell. |
| `exec_wave_blind_sets` | counter | Eligible plain SET children using the blind-set transaction path. |
| `exec_in_place` | counter | EXECs that edited their values in place, without a private version of each key (see ARCHITECTURE.md, Transactions). |
| `exec_in_place_refused` | counter | Commands of such an EXEC that did not run and answered an error, while the others ran. Each is a bug; the log names the command. Always `0` otherwise. |
| `exec_wave_slots` | counter | Participant slots initialized during EXEC setup. |
| `exec_onewave_invocations`, `exec_onewave_blind_restarts` | counters | Fused one-wave EXEC invocations / crossing-blind-group restarts; both remain zero with the restored production arrival barrier. |
| `exec_onewave_wounds` | counter | Alias of all EXEC wound accounting, including read-only victims; its name does not imply one-wave EXEC is enabled. |
| `script_onewave_place_invocations` | counter | Claim-first PLACE/read handler invocations, including repeated wait visits. |
| `script_onewave_wait_polls` | counter | Repeated PLACE visits that still wait after that participant already recorded a wait. |
| `script_onewave_blind_restarts`, `script_onewave_wounds` | counters | Script placement restarts caused by crossing blind groups / script units wounded by other units. |
| `script_claim_first_starts`, `script_claim_first_commits` | counters | Starts / commits using claim-first script execution. |
| `script_readonly_hint_uses` | counter | Uses of a cached read-only hint to select the optimistic path; a hint is not a guarantee that the next invocation stays read-only. |
| `script_wave_claim_arenas` | counter | Claim arenas created for script placement. |
| `script_source_cache_hits`, `script_source_cache_misses` | counters | Hits / misses in the per-thread script source cache, separate from compiled Lua chunk-cache counters. |
| `script_extended_calls` | counter | Non-TIME nested calls tagged as the expanded 1.1 script command set. |
| `script_frozen_time_calls` | counter | TIME calls answered from the activation-frozen time. |
| `script_unlimited_admissions` | counter | Script memory-admission fast paths with maxmemory disabled; unrelated to elapsed-time limits. |
| `script_busy_passes`, `script_busy_replies` | counters | Restricted busy IO passes / BUSY replies emitted, summed across workers. |
| `script_kills` | counter | Activations that observe an accepted kill request, not just KILL commands returning OK. |
| `script_kill_refused_written` | counter | Eligible written activations encountered and refused by kill scans; one command can encounter more than one. |
| `script_shutdown_unwinds` | counter | Runtime activations unwound after observing server shutdown. |
| `retained_exec_bytes`, `retained_reply_bytes` | bytes gauges | Client-cron samples of recycled EXEC storage / reusable reply storage; summed only over threads currently serving clients. |
| `exec_retention_releases`, `reply_retention_releases` | counters | Reclamation events for retained EXEC / reply storage. |
| `client_close_fence_waits` | counter | Connections whose close first waits for outstanding work; repeated visits do not count another connection. |
| `client_close_fence_wait_max_us` | microseconds maximum | Longest observed close-fence wait, sampled while waiting and when the wait finishes. |
| `tls_input_drains` | counter | TLS connections entering input-ended draining, once per connection. |
| `tls_shutdown_drains` | counter | TLS closes deferred so admitted input/replies can drain before TLS shutdown. |
| `tls_forced_closes` | counter | Hard close paths reached while TLS input draining was still pending. |
| `tls_empty_drain_guards` | counter | Drain probes that skip empty RESP frames and still find a complete command. |
| `s1a_xread_cuts` | counter | Nonblocking XREAD/XREADGROUP forms stamped with the parse-pass cut used for same-connection read ordering. |
| `scan_walks_started`, `scan_spread_walks_started` | counters | New SCAN walks / walks using fused-mode start-shard spreading. |
| `long_yield_commands`, `long_yield_slices`, `long_yield_resumptions` | counters | Commands and parts of multi-key commands that paused / slices they ran / slices after the first, SCAN apart. A command whose first slice is its last counts a slice and no command. |
| `long_yield_pins` | gauge | Paused commands that hold a version of what they read; 0 when none is paused. |
| `long_yield_scan_commands`, `long_yield_scan_slices`, `long_yield_scan_resumptions` | counters | Suspended SCAN commands / executed SCAN slices / resumed SCAN slices. |
| `long_yield_scan_bounded` | counter | SCAN steps ended by the retained-output bound under churn, with a valid continuation cursor. |
| `long_yield_rule_2_slices` | counter | Slices served under the [current rule](design/long-reads.md). |
| `long_yield_quantum_slices` | counter | Slices run by the long-command service, excluding initial command-handler slices. |
| `long_yield_quanta_timed`, `long_yield_quanta_drained` | counters | Service calls ending at the elapsed budget / with no pending long commands. |
| `long_yield_quantum_max_ns` | nanoseconds maximum | Largest observed service duration, max across threads; it can exceed a budget because a slice is cooperative. |
| `atomic_window_stalls` | counter | Sum of per-worker `stalls`. A frame may be refused more than once. |
| `multikey_window` | list | Each worker compares its running charge with the same `limit_keys` for a new batch. An EXEC waiting for an older key claim gives its charge back until it places its last claim. `batches` is the search position, `raised` and `lowered` count steps, `trying` is 1 during a search and `search_us` sums the elapsed microseconds of completed searches. See [atomic admission](configuration.md#atomic-admission). |
| `multikey_window_thread_%u` | per-thread list | Worker N reports `limit_keys`, `open_groups` and `open_reads` (default scatter reads only), refusals for room or order (`stalls`), extra grants after a delay (`hung`) and measured round trip in microseconds (`took_us`). `open_groups` includes waiting EXECs because they still have receipts. |
| `idle_thread_%u` | per-thread counters | `parks`, `wakes_sent`, `wakes_recv`, `empty_passes`, `awake_passes` and `wake_ns` for physical thread N; see [idle and pass counters](#idle-and-pass-counters). |
| `net_io_recv_multishot_threads` | count | Workers with a registered provided-buffer ring. Zero with epoll or if multishot is unavailable. |
| `net_io_recv_multishot_arms`, `net_io_recv_multishot_rearms` | counters | Multishot recv requests armed / of which re-arms after a completion without `IORING_CQE_F_MORE` (a connection's return from single-shot to multishot counts as an arm, not a re-arm). |
| `net_io_recv_multishot_completions`, `net_io_recv_multishot_bytes` | counters | Completions carrying a provided buffer / bytes copied from provided buffers into connection read buffers. |
| `net_io_recv_multishot_ends`, `net_io_recv_multishot_enobufs` | counters | Requests ended (completion without `IORING_CQE_F_MORE`) / of which ENOBUFS because the ring had no buffer. |
| `net_io_recv_multishot_holds`, `net_io_recv_multishot_held`, `net_io_recv_multishot_held_hwm` | counter, gauge, maximum | Buffers parked because a read buffer was full / parked now / most parked at once on one thread (max across threads). |
| `net_io_recv_multishot_cancels` | counter | Request cancellations submitted for backpressure, close or a switch to single-shot recv (migration cancels are not counted). |
| `recv_multishot_thread_%u` | per-thread counters | The fields above for physical thread N, emitted only for threads with a registered ring. |
| `recv_ring_thread_%u` | per-worker | Registered ring size in pages, growth, shrinkage, returns, shortages and direct receive bridges when available. |
| `recv_blocks_thread_%u` | per-worker | Current and retained payload capacity in `allocated_bytes`, distinct pinned capacity in `pinned_bytes`, blocks that came free and lie at hand for the next receive in `spare_bytes` (a part of the first figure, never more than is pinned when they come; unused for a beat of `hz`, or when memory is short, they go back), switches, copied suffix bytes, growth and trims. |
| `pass_requests_thread_%u` | per-worker | Passes, requests, tasks, current allowance `q`, arena bytes, ratios, capped passes, `deferred` (connections that were refused a turn and went into the line), peak, `under_way` and its bound `most_under_way` ([how they count](design/worker-scheduling.md)), waiter and fresh visits, `looks` (connections looked at), copies, copied and owned bytes. |
| `rlalloc_alloc_object`, `rlalloc_alloc_external` | counters | Allocator attempts for object / external-value blocks after cache misses, including a retry after cache release on allocation failure. |
| `rlalloc_cache_takes`, `rlalloc_cache_puts`, `rlalloc_put_bound_rejects`, `rlalloc_allocator_frees` | counters | Successful cache takes / puts / puts refused at a bound / frees to the allocator. Published worker snapshots can lag maintenance. |
| `rlwrite_block_hints`, `rlwrite_string_reclaims`, `rlwrite_key_hints` | counters | Cached-block prefetch hints / retired string reclamations / write-path key hints. |
| `ex_weave_object_prefetches`, `ex_weave_value_prefetches`, `ex_weave_write_prefetches` | counters | Object-header hint lines / value hint lines / write hint lines in the staged prefetch for scripts, EXEC and commands over several keys; not unique objects or cache misses. Plain commands are fetched ahead without a counter. |
| `ex_weave_batches`, `ex_weave_batch_tasks`, `ex_weave_keys` | counters | Prefetch batches / submitted tasks in those batches / collected eligible keys. |
| `ex_weave_tag_misses` | counter | Object hint probes with no candidate. |
| `ex_weave_fragments`, `ex_weave_fragment_keys`, `ex_weave_unit_tasks`, `ex_weave_unit_keys` | counters | Non-unit scatter fragments / their keys / script or EXEC unit tasks / their keys included in prefetch. |

The SERVER per-thread read-local inventory, emitted only with read-local enabled,
is unchanged: `read_local_thread_N`
reports role, owned shards, active-reader state, GET hits and MGET hits;
`read_local_active_threads` counts active readers. These lifetime samples are
separate from the RESETSTAT-rebased aggregate read-local counters.

LATENCYSTATS uses `latency_percentiles_usec_<command>` with configured
`p<percentile>=<microseconds>` entries. Tracking defaults off and the percentile
list defaults to `50 99 99.9`; an empty list emits no percentile values. Samples
are clamped to 1 ns through 1 s before indexing 3,072 bins. The top
occupied bin can include arbitrarily longer calls. Its upper edge is
neither an exact maximum nor an end-to-end latency measurement.

SLOWLOG starts at 10,000 µs and keeps 128 entries per recording worker.
A mixed batch that crosses the threshold can trigger individual timing for
the next 64 batches without attributing the original delay to a command.
The client address directory has 16 partitions. The latency monitor is
separate. A zero threshold disables it. It retains up to 160 samples per
event and coalesces each second to its maximum.

## Writeback

`INFO WRITEBACK` tracks replies grouped on arrival. Each counter below has both
an aggregate `wb_` prefix and a physical-thread `wb_thread_N_` prefix. Counters
are cumulative and sampled independently; CONFIG RESETSTAT does not rebase
them. They are not a simultaneous process-wide snapshot.

| Suffix | Meaning |
| --- | --- |
| `groups_formed`, `group_requests` | Groups sealed after parsing and requests included in those groups. |
| `sends`, `partial_sends` | Kernel send attempts, and attempts carrying an incomplete group's prefix. These are not completed-send or request counts. |
| `partial_slow_command`, `partial_owner_busy` | Partial sends while a command blocks, an admission needs earlier replies retired or the worker handling the key is busy. Reasons can overlap. |
| `holds_started` | Ready prefixes held for one final slot during an eligible worker visit. |
| `room_releases`, `deadline_late_ns`, `early_submits` | Room releases, cumulative lateness at release or cancellation in ns, and early submissions. |
| `visits`, `held_visits` | Group-policy evaluations and evaluations holding ready replies. |
| `prefix_ops_scanned` | Completed requests inspected while extending the cached ready prefix. |
| `replies_held_pass_sum`, `passes` | Sum of held-reply samples across published IO passes and number of those passes. |
| `held_reply_ns`, `elapsed_ns` | Held replies weighted by elapsed pass time, and elapsed time used for the weighting, in nanoseconds. |
| `completion_news`, `input_news`, `owner_news`, `other_news` | Relevant completion, input, worker-state and other events (including rerouting, close and transport work). Events can coalesce; out-of-order completions need not cause a visit. |
| `owner_checks`, `owner_changes` | Checks of workers referenced by held groups, and observed changes. |
| `dormant_visits`, `dormant_starts` | Evaluations after a held connection is reactivated, and entries into dormancy. Unchanged dormant connections need no per-pass visit. |
| `mean_group_size` | `group_requests / groups_formed`. |
| `sends_per_group` | `sends / groups_formed`; a send may contain several groups. |
| `replies_held_per_pass` | `replies_held_pass_sum / passes`. |
| `replies_held_time_weighted` | `held_reply_ns / elapsed_ns`. |

Ratios are printed to six decimal places, or zero when the denominator is zero.
`wb_thread_N_running_slow` is `1` while that worker is executing a heavy
command and `0` otherwise. Nested execution is represented by the same flag;
it is not a count of commands or a total across threads.
See [reply batching](ARCHITECTURE.md#command-and-reply-path) for the rules.

## NAPI

`INFO NAPI` (case-insensitive) is included in INFO/default/all reports. NAPI is
the Linux network packet polling facility. Pinned listeners use CPU locality in admission.
TomoKV does not register for busy polling.

| Field | Meaning |
| --- | --- |
| `net_incoming_cpu_selector_updates` | Successful reuseport selector installations, including temporary hash fallback during listener changes. |
| `net_incoming_cpu_selector_failures` | Selector installation/allocation failures. |
| `net_incoming_cpu_selector_errno` | Last selector error as a positive errno; cleared by a successful installation. |
| `placed_same_cpu`, `placed_same_l3`, `placed_other` | Aggregate admission samples placed on the incoming CPU, on another CPU sharing its L3, or elsewhere/unknown. |
| `net_napi_thread_N` | Comma-separated configuration and admission samples for fused worker N. |

Each `net_napi_thread_N` row contains:

| Subfield | Meaning |
| --- | --- |
| `cpu`, `active` | Pinned worker CPU and whether this physical thread currently serves clients. |
| `placed_same_cpu`, `placed_same_l3`, `placed_other` | The three mutually exclusive placement categories above, attributed to the selected serving thread. |
| `incoming_cpu_errors`, `incoming_napi_errors` | Failed socket queries for the incoming CPU and NAPI ID. |
| `with_napi` | TCP/TLS admission samples with a successfully read, nonzero NAPI ID. |
| `last_incoming_cpu`, `last_napi_id` | Most recently sampled CPU (`-1` if unknown) and NAPI ID (`0` if absent). |

Placement samples include refused TCP/TLS admissions; they are not a count of
currently connected clients. Unix sockets do not contribute. Counts accumulate
across role changes and are not RESETSTAT-rebased. Loopback has NAPI ID 0.
## Idle and pass counters

`INFO STATS` reports `idle_thread_N`. Parks count waits entered. Wakes
count signals sent and received. Empty passes count passes without work.
`awake_passes` are those of them in which the worker stayed awake for commands
that waited here for another worker, and `wake_ns` is what a wake-up takes as
measured ([when a worker can sleep](design/sleep-and-wakeup.md#awake-for-those-who-wait)).
A deferred visit can see the same buffered input more than once.

`INFO SERVER` sums three counts over workers. `park_timer_returns` counts
sleeps that ended by a timer, which is normal. The other two should read zero.
`park_wakes_missing`: work was waiting and no other worker had sent a message.
`park_work_unannounced`: nothing was waiting and no timer was due, yet the
next pass found work. The audit also checks fragments waiting at key
claims, even if no release or cancellation was announced. Both can count one by
mistake, mostly with strict order: a timer can end a sleep just between a step of
another worker and its message. This worker then sees the step itself and leaves the
line, and so no message is sent. Or a receipt for a message of its own is still on the way.
That is once in some million random histories, and no reply was late then.
Please report a server where one of them grows again and again. `atomic_txn_poll_skips` counts looks
that find an older claim still live. A fragment left untouched in its
line adds nothing to this counter.
A sleep has no limit of its own, so an idle server counts no returns at all.
`atomic_version_waits` counts how often new writes over several keys had to wait
for a slow read because the memory left had halved while old versions were kept.

With `read-local 1`, `read_local_hash_*` reports immutable hash-view hits, fallback
reasons, cache admission/invalidation counters, and current view count/bytes.
These fields are absent with `read-local 0`. The `read_local_order_key_admits`,
`read_local_order_key_kept` and `read_local_order_key_drain_admits` lifetime counters
report disjoint reads admitted past worker reads, retained in the lane during a
demotion plan, or admitted at drain, respectively; they are also absent when off.

## Other fields by section

These definitions come from the code that emits each field (mainly
`src/cmd/t_server.cc` and `src/cmd/info_stats.cc`). Fields already defined above
are not repeated.

### Server

| Field(s) | Meaning |
| --- | --- |
| `redis_version`, `tomokv_version` | Protocol compatibility baseline (`7.4.10`) and the running build’s product version. |
| `redis_mode` | Always `standalone`. |
| `redis_git_sha1`, `redis_git_dirty`, `redis_build_id` | This executable's source commit (eight hex digits) and dirty flag, recorded at build time (`00000000` and `0` when the build did not record them), and the first eight bytes of its GNU build ID in hexadecimal (`0` when absent). They never describe a Redis build. |
| `arch_bits` | Pointer width in bits. |
| `process_id`, `run_id` | The server's process ID, and a random 40-hex-digit identifier chosen once at startup (CONFIG RESETSTAT does not change it). |
| `tcp_port` | Configured plain TCP port (`0` when disabled). |
| `uptime_in_seconds`, `uptime_in_days` | Time since startup; days are whole days. |
| `executable`, `config_file` | Resolved path of the running executable, and of the startup configuration file (empty without one). |
| `hz`, `configured_hz` | Client cron frequency that Redis would have with as many clients, and the configured one. Each worker of TomoKV goes by its own clients, so it can beat more slowly than `hz` (see `hz` and `dynamic-hz` in [configuration.md](configuration.md)). |
| `thread_mode`, `shards`, `reorder`, `read_local`, `atomic`, `key_lb`, `client_lb`, `net_io`, `hash`, `zc_min`, `pin_threads` | Effective values of the options of the same names: `thread_mode` is `1s`; `atomic` and `zc_min` follow live CONFIG SET changes; `net_io` is the engine actually in use. |
| `shard_home`, `shard_owners`, `thread_cpus` | Comma-separated `shard:thread` boot homes, current `shard:thread` workers (they change when key balancing moves shards), and the planned `thread:cpu` placement. With `pin_threads:0`, workers can run on any CPU in the allowed mask. See [worker placement](PORTABILITY.md#how-many-workers-start). |
| `fused_threads`, `client_threads`, `owner_threads` | Threads, threads serving clients, and distinct threads currently owning at least one shard. |

### Clients

| Field(s) | Meaning |
| --- | --- |
| `connected_clients` | Connected clients (a handed-off connection counts once its thread adopts it). |
| `blocked_clients` | Clients blocked in a blocking command. |
| `tracking_clients` | Clients with CLIENT TRACKING on. |
| `monitor_clients` | Clients in MONITOR mode. |
| `total_blocking_keys`, `total_blocking_keys_on_nokey` | Distinct keys (per database) that blocked clients wait on, and how many of those are waited on by a blocked XREADGROUP. |

### Memory

| Field(s) | Meaning |
| --- | --- |
| `used_memory` | Published object bytes plus slot charges, atomic pools, retained metadata and loans, and physical hash views. With `read-local 1` and a `maxmemory`, also the objects that wait for their readers. This is a logical charge. RSS and outstanding reservations can differ. |
| `used_memory_dataset` | The object-allocation part of `used_memory`. |
| `used_memory_peak` | Highest `used_memory` seen by the 100 ms statistics sampler or by INFO; CONFIG RESETSTAT resets it to the current value. |
| `used_memory_rss`, `allocator_allocated`, `allocator_resident` | jemalloc's process-wide `stats.resident` (reported twice) and `stats.allocated`; `0` in a build without jemalloc. |
| `mem_fragmentation_ratio` | `allocator_resident / allocator_allocated`, or `1.00` when either is unavailable. |
| `mem_allocator` | The allocator backend name. |
| `mem_block_cache` | Bytes held in the per-worker caches through which writes recycle retired blocks while local reads are armed; allocated but holding no key, and excluded from `used_memory` and the `maxmemory` budget. Under a `maxmemory` each cache keeps at most what the budget has free. |
| `mem_client_replies`, `mem_client_replies_limit` | Bytes that replies on their way to clients hold in blocks of their own, and how far they may grow: those bytes plus what the system can still give (available memory, and what every enclosing control group has left, file caches included), read ten times a second and again before a reply is refused. Values on loan to replies (`zc-min`) take no such block; they count in the `tot-mem` of the client that has not read them. |
| `maxmemory`, `maxmemory_policy` | Current `maxmemory` and `maxmemory-policy` settings. |
| `maxmemory_leased` | Bytes of `maxmemory` that the shards hold as leases. `maxmemory` is [one budget](design/memory-and-eviction.md): a shard takes more when a write does not fit its lease and gives back what it does not use. |
| `maxmemory_free` | `maxmemory - maxmemory_leased`: what any shard can still take. `0` while in debt and without a limit. |
| `maxmemory_debt` | What the server holds above `maxmemory`: leases above the limit (after CONFIG SET of a lower one, or a loan) and bytes that shards still hold above their leases. The workers evict for it. `0` otherwise. |
| `maxmemory_lease_grants` | Times the budget gave a shard more. A write that fits its shard's lease never counts. |
| `maxmemory_loans` | Writes at the limit that were lent room: other shards held it unused and give it back, or they evict for it. |
| `number_of_cached_scripts`, `number_of_functions`, `number_of_libraries` | Cached EVAL scripts, loaded functions and function libraries. |

### Persistence

| Field(s) | Meaning |
| --- | --- |
| `loading` | `1` while startup recovery is loading data. |
| `rdb_changes_since_last_save` | Key changes since the last successful snapshot save. Without a save schedule nothing is counted and it stays 0; it counts from the moment `save` is set. A command counts once per key it changes, where Redis counts elements; XREADGROUP is not counted. |
| `rdb_bgsave_in_progress` | `1` while a snapshot save (not an AOF rewrite) is running. |
| `rdb_last_save_time` | Unix time in seconds of the last successful snapshot save, or of startup before the first one; an AOF rewrite's base does not count. |
| `rdb_last_bgsave_status` | `ok` or `err` for the last snapshot save. |
| `rdb_saves` | Completed snapshot saves. |
| `rdb_scheduled_saves`, `rdb_save_cron_checks` | Saves started by the `save` schedule, and looks at that schedule while no save was running. One worker looks when keys have changed since its last look, at most once a second, and when the time of a clause comes. |
| `snapshot_preimages` | Pre-images saved because a write reached a key before the snapshot traversal did, summed over shards. |
| `snapshot_cuts_armed`, `snapshot_cuts_waited`, `snapshot_groups_drained` | Snapshot or rewrite starts that armed the atomic-group drain, those that had open groups to wait for, and the groups they waited for. |
| `snapshot_cut_ticket` | Commit ticket that defined the most recent snapshot cut (kept after the save ends). |
| `aof_rewrite_in_progress`, `aof_rewrite_scheduled`, `aof_pending_rewrite` | `1` while an AOF rewrite runs; `1` while a rewrite is requested but not started (the last two report the same state). |
| `aof_last_bgrewrite_status`, `aof_last_write_status` | Last rewrite and writer status (`ok` or `err`). Check both after repair. A successful write alone does not prove publication of a recoverable generation. |
| `aof_rewrites`, `aof_rewrite_failures`, `aof_rewrites_consecutive_failures` | Completed rewrites, failed rewrites, and failures since the last success. |
| `aof_rewrite_requests` | Accepted rewrite requests, manual or automatic; repeated requests while one is pending count once. |
| `aof_auto_rewrite_backoff_skips` | Backoff periods during which automatic rewrites were skipped after three or more consecutive failures (counted once per period). |
| `aof_current_size`, `aof_base_size`, `aof_rewrite_base_size` | Current AOF bytes (base plus increments), the base file's bytes, and the size after the last rewrite that `auto-aof-rewrite-percentage` grows from. |
| `aof_records_written` | Records written to the AOF since startup (a group commit record counts once). |
| `aof_groups_committed` | Atomic groups whose commit record is in the AOF: those found by the boot replay plus those written since. |
| `aof_replayed_records`, `aof_groups_skipped_on_replay` | Records replayed at boot, and atomic groups skipped at boot because their commit record was missing. |
| `aof_history_unlinks` | Superseded AOF files removed after rewrites. |
| `aof_send_gate_waits` | IO waits for reply eligibility. See [policy and recovery](../README.md#aof-replies-and-recovery). WAITAOF with AOF on and `appendfsync no` returns an immediate error even at timeout zero. |
| `aof_control_frames_deferred` | Writer passes that held a ready group commit record back because a large record was still open on the stream. |
| `aof_holds_memory` | How often a worker began to take no new command because its log records had no room: a third of the memory that is free was waiting to be written. |
| `aof_holds_late` | The same because of time: its oldest record waited for longer than two seconds, for its sync under `everysec` and for its write under `no`, or more was waiting than the log writes in time. It grows when the disk is slower than the writers. Redis counts such events in `aof_delayed_fsync`. See [how late the log can be](../README.md#aof-replies-and-recovery). |

### Stats

The fields below are the Redis-compatible and connection-level ones. CONFIG
RESETSTAT rebases `total_connections_received`, `rejected_connections`,
`total_commands_processed`, `total_net_input_bytes`, `total_net_output_bytes`,
`keyspace_hits`, `keyspace_misses`, `expired_keys`, `evicted_keys`,
`auth_failures` and the `acl_access_denied_*` counters, resets
`total_error_replies` and `client_query_buffer_limit_disconnections`, and
restarts the instantaneous rates; the other counters in this table count from
startup.

| Field(s) | Meaning |
| --- | --- |
| `total_connections_received`, `rejected_connections` | Connections admitted (counted at accept, before a handed-off connection is adopted; refused ones are not in it), and connections refused at accept by `maxclients` or protected mode. |
| `plain_connections_received`, `tls_connections_received`, `tls_current_connections` | Accepted plain and TLS connections, and TLS connections accepted and not yet freed. |
| `total_commands_processed` | Commands counted by the per-thread command-call counters. |
| `total_error_replies` | Error replies sent (see the Errorstats section). |
| `instantaneous_ops_per_sec`, `instantaneous_input_kbps`, `instantaneous_output_kbps` | Mean of the last 16 elapsed-time samples, nominally 100 ms apart, of commands per second and of network input and output in KiB per second. |
| `total_net_input_bytes`, `total_net_output_bytes` | Bytes received from and sent to clients. |
| `keyspace_hits`, `keyspace_misses` | Key lookups that found or missed a key, on workers and in the local-read lane. A transaction that starts over looks its keys up again, and that counts too. |
| `expired_keys`, `evicted_keys` | Keys removed because their TTL elapsed, and keys evicted for `maxmemory`. |
| `active_expire_reap_lag_ms_max` | Largest published active-expiry lag in ms. The counter saturates at UINT32_MAX, meaning at least 4,294,967,295 ms. RESETSTAT preserves it. |
| `keyspace_rehashes` | Keyspace table rehashes, summed over shards. |
| `sends_submitted`, `short_writes`, `bytes_sent` | Send operations submitted by the reply writers, sends that wrote less than requested, and bytes sent. |
| `peer_aborts`, `send_errors` | Sends that failed because the peer closed the connection, and other send errors. |
| `zc_sends`, `zc_releases` | Sends whose data included borrowed values (`zc-min`), and borrowed segments returned on completion or teardown. |
| `auth_failures` | Failed AUTH or HELLO authentication attempts. |
| `acl_access_denied_auth`, `acl_access_denied_cmd`, `acl_access_denied_key`, `acl_access_denied_channel` | ACL denials of authentication, commands, keys and channels. |
| `client_query_buffer_limit_disconnections`, `client_output_buffer_limit_disconnections` | Connections closed for exceeding `client-query-buffer-limit` or `client-output-buffer-limit`. |
| `client_reply_memory_disconnections` | Connections closed because the system had no memory for more unsent replies (`mem_client_replies_limit`): the client that held the most, or the one that asked if no other could go. The log names each with the figures. |
| `accounting_errors` | Counts that would have gone below zero since startup. These include memory, connections, command sampling and service intervals. The server logs the count and prevents wraparound. A connection with a broken account closes. For a batch, the server marks its first connection. Any increase indicates a bug. |
| `pubsub_channels`, `pubsub_subscriptions`, `pubsub_patterns`, `pubsubshard_channels`, `pubsubshard_subscriptions` | Active channels, channel subscriptions, pattern subscriptions, active shard channels and shard-channel subscriptions. |
| `tls_handshakes_started`, `tls_handshakes_completed`, `tls_handshakes_failed` | TLS handshakes begun, completed and failed. |
| `tls_want_read`, `tls_want_write` | TLS operations that had to wait for the socket to become readable or writable. |
| `tls_ciphertext_input_bytes`, `tls_plaintext_input_bytes`, `tls_ciphertext_output_bytes`, `tls_plaintext_output_bytes` | TLS bytes received and sent, before and after decryption or encryption. |
| `tls_zc_suppressed` | Replies of one value that would have borrowed it but copied it because the connection uses TLS. A multi-key read copies on such a connection and is not counted. |
| `net_io_epoll_events`, `net_io_epoll_recvs` | Readiness events and receive calls of the epoll engine; zero on io_uring. |
| `blocking_waiters` | Blocked-command waiters registered on shards. |

Notification, tracking, MONITOR and push-delivery counters:

| Field(s) | Meaning |
| --- | --- |
| `notify_events_fired`, `notify_events_dropped` | Recorded notifications or tracking events, and lost keyspace events. See [delivery and memory](#delivery-and-memory) for byte and fallback counters. |
| `tracking_total_keys`, `tracking_total_items`, `tracking_total_prefixes` | Keys remembered in the tracking tables (summed over IO threads), key and client pairs, and registered broadcast prefixes. |
| `tracking_invalidations` | Invalidation messages pushed to tracking clients. |
| `monitor_feed_lines` | Lines fed to MONITOR clients. |
| `tracking_forwarded_stale`, `monitor_forwarded_stale`, `pubsub_forwarded_stale` | Invalidations, MONITOR lines and pub/sub deliveries that reached a thread no longer serving the target connection (it had migrated) and were forwarded to its current thread. |
| `oob_frames_segmented`, `oob_frames_deferred` | Push frames delivered at once through a connection's segment channel, and push frames parked behind earlier command replies. |
| `client_pause_holds` | Times CLIENT PAUSE held a connection's next command; each retry on a later pass counts again. |
| `client_no_touch_ops` | Commands that a worker ran, and keys that a worker read itself, with CLIENT NO-TOUCH in effect while `maxmemory` was enabled (counted only then). |
| `acl_pubsub_clients_killed` | Subscribed clients disconnected because an ACL change removed their channel permission. |
| `barrier_owner_overlaps`, `barrier_releases_held` | Diagnostics: overlapping workers of a connection's blocking barrier (zero in correct operation), and barrier releases held by `DEBUG BARRIER-HOLD`. |

Invariant and transaction-ordering diagnostics (from the counter comments in
`src/core/shard.h`, `src/cmd/multi.h` and `src/core/atomic_tripwire.h`):

| Field(s) | Meaning |
| --- | --- |
| `atomic_gauge_underflows` | Version-byte accounting decrements that exceeded the charged bytes; an accounting fault that must stay zero. |
| `atomic_exec_order_holds` | Times a transaction fragment was parked on a worker behind an older, still undecided atomic unit of the same connection. |
| `atomic_exec_order_late` | Times that order check found, at install time, that the park came too late; a defect counter that must read zero. |
| `watch_reservation_waits` | Times a unit had to retry because a WATCH reservation was still undecided. |
| `watch_reservation_coexist` | Atomic-group reservations added to keys that already carried another group's undecided reservation. |
| `watch_reservation_precommit_aborts` | Transactions whose WATCH validation ordered an overlapping atomic-group write first and therefore aborted instead of waiting for that group's decision. |
| `atomic_tripwire_*` | MVCC read diagnostics that count only after `DEBUG TRIPWIRE ARM` (debug commands enabled); zero otherwise. |

Scripting, function and SORT counters (from `src/cmd/scripting.h` and
`src/core/server.h`):

| Field(s) | Meaning |
| --- | --- |
| `script_flush_generation` | SCRIPT FLUSH count; compiled chunks are invalidated when it changes. |
| `script_interpreter_builds` | Lua interpreter states built, lazily, on the threads that run scripts. |
| `script_chunk_cache_hits`, `script_chunk_cache_misses` | Per-thread compiled-chunk cache hits, and scripts compiled into a thread's state for the first time. |
| `evicted_scripts` | Scripts evicted because EVAL entered more than 500, the number Redis 7.4 keeps. A script that SCRIPT LOAD has named is never evicted; in Redis it is, if EVAL entered it first. CONFIG RESETSTAT resets it. |
| `script_readonly_rejections` | Write commands refused inside a read-only script activation. |
| `script_effect_writes`, `script_failed_after_effects` | Write commands inside scripts that succeeded, and script activations that failed after at least one such write had taken effect. |
| `function_generation` | FUNCTION LOAD, DELETE, FLUSH and RESTORE count. |
| `function_library_bytes` | Memory reserved for function libraries: their source and metadata, and their callbacks in the interpreter of every worker. `FUNCTION LOAD` and `FUNCTION RESTORE` answer `-OOM` when it would not fit under `maxmemory`, or in physical memory without one, beside the dataset. |
| `function_calls` | FCALL and FCALL_RO activations that reached a function. |
| `function_thread_rebuilds` | Per-thread synchronizations of the function library index. |
| `function_readonly_rejections` | FCALL_RO calls refused because the function lacks the `no-writes` flag. |
| `sort_deref_lookups` | Keys read by SORT BY/GET dereferences. |
| `sort_scatter_general` | SORT commands with BY/GET that ran through the cross-shard engine. |

The string local-read lane reports these INFO stats counters in every
configuration (all zero with `read-local 0`); CONFIG RESETSTAT rebases them.

| Field(s) | Meaning |
| --- | --- |
| `read_local_hits` | Commands completed by the local-read lane (an MGET counts once). |
| `read_local_keyspace_hits`, `read_local_keyspace_misses` | Keys found and not found by local reads; they are also included in `keyspace_hits` and `keyspace_misses`. |
| `read_local_fallbacks` | Sum of the `read_local_fallback_*` reasons below. |
| `read_local_fallback_multi`, `read_local_fallback_watch` | Reads sent to the worker because the connection was inside MULTI or was watching keys. |
| `read_local_fallback_context` | Reads sent to the worker for a context reason; the sum of the four sub-reasons below. |
| `read_local_fallback_context_owner_key` | An unfinished worker-routed command of the connection could touch the same key. |
| `read_local_fallback_context_connection_state` | The connection was blocked or in subscriber mode. |
| `read_local_fallback_context_route` | The command needed a scatter, script, all-shard or broad worker route. |
| `read_local_fallback_context_keymiss_notify` | An MGET miss had to keep the worker's keyspace-miss notification behavior. |
| `read_local_fallback_inflight_write` | An unfinished write of the connection to the key. |
| `read_local_fallback_arm_transient` | Writes the connection published before the lane was armed for it were still unfinished (lasts at most one reply drain). |
| `read_local_fallback_atomic_pending` | A pending atomic version or local-read hazard on the key. |
| `read_local_fallback_missing` | A GET of a missing key (an MGET serves a missing key locally as nil). |
| `read_local_fallback_typed`, `read_local_fallback_expired` | The key held another type, or was expired or near its deadline. |
| `read_local_fallback_seq_churn`, `read_local_fallback_generation` | A concurrent table change, or a failed table-generation check, during the local read. |
| `read_local_defer_lane_full` | Frames left unparsed for a later pass because the lane was full; the read then completes locally. |
| `read_local_arms`, `read_local_write_ring_sidecars`, `read_local_write_ring_records` | Connections armed by a local read, read-your-writes sidecars allocated for them, and writes recorded in those rings; write-only traffic leaves all three at zero. |
| `read_local_mget_local_hits`, `read_local_mget_fallbacks`, `read_local_mget_fallback_*` | The MGET part of the counters above: MGETs completed locally (once per command), their fallbacks, and the fallbacks by the same reasons (there is no `missing` reason for MGET). |

The remaining INFO stats fields (the other `atomic_*` and `script_*` counters,
the `foreign_read_*` and `client_scatter_*` counters, `acl_perm_retired`,
`slowlog_escalations` and the other `pubsub_*` diagnostics) do not yet have
entries; see the PENDING note before
[fields added in 1.2](#fields-added-in-12).

### CPU

`used_cpu_sys` and `used_cpu_user` are the process's system and user CPU seconds,
`used_cpu_sys_children` and `used_cpu_user_children` those of waited-for child
processes, and `used_cpu_sys_main_thread` and `used_cpu_user_main_thread` those of
the process's main thread (read from `/proc/self/task/<pid>/stat`), not of the
worker thread that answered INFO.

### Replication and Cluster

TomoKV runs as a standalone server. INFO replication reports `role:master`
and `master_replid` equal to `run_id`. INFO cluster
reports `cluster_enabled:0`.

### LB

`INFO LB` reports the load-balancing signals that the key and client balancers
read (`src/cmd/lbsignals.cc`, `src/core/lbplanner.cc`, `src/core/lbstall.cc`).
Counters are cumulative since startup and sampled without a common instant.

| Field(s) | Meaning |
| --- | --- |
| `lb_fused_threads`, `lb_total_threads`, `lb_client_threads`, `lb_owner_threads` | Fused threads (equal to the total), threads serving clients, and distinct threads owning shards. |
| `lb_fused_busy_frac` | Busy time divided by busy plus idle time, summed over the fused threads. |
| `lb_fused_ns_per_op` | Busy nanoseconds per unit of completed loop work (parsed and dispatched, executed, or sent). |
| `lb_fused_avg_depth` | Mean sampled depth of the threads' inbound queues, in entries. |
| `lb_fused_full_events` | Pushes refused because the destination queue was full (backpressure). |
| `lb_fused_masked_lane_high_water`, `lb_fused_masked_lane_full_events`, `lb_fused_masked_arena_occupancy_at_lane_full` | Task-inbox diagnostics: the highest lane fill, the times a lane was full, and the mean fraction of the inbox arena in use at those times. |
| `lb_fused_queue_delay_samples`, `lb_fused_queue_delay_ewma_us` | Sampled queueing delays of tasks and their moving average in microseconds, weighted by each thread's sample count. |
| `lb_fused_oldest_age_samples`, `lb_fused_oldest_age_min_us`, `lb_fused_oldest_age_max_us`, `lb_fused_oldest_age_ewma_us` | Samples of the age of each thread's oldest waiting item, taken at the 100 µs signal beat: count, minimum, maximum and moving average. |
| `lb_fused_occupancy_min`, `lb_fused_occupancy_max` | Busy time divided by busy plus idle time of the least and of the most occupied thread, since the start. |
| `tomokv_keylb_enabled`, `tomokv_clientlb_enabled` | `1` when key balancing (`key-lb`) or client migration (`client-lb`) is on. |
| `tomokv_keylb_stage` | Current balancer stage: `0` idle, `1` executor drain, `2` client drain, `3` client moving, `4` IO drain, `5` plan ready, `6` a shard is changing threads. |
| `tomokv_keylb_ticks` | Times a thread read another thread's published totals, to choose or to compare. |
| `tomokv_keylb_levelling_offers` | Comparisons begun: a thread compares its work with that of one other thread, for shards and connections alike. |
| `tomokv_keylb_bucket_moves`, `tomokv_keylb_bucket_cross_domain_moves` | Shard moves, and those between L3 domains. |
| `tomokv_clientlb_moves`, `tomokv_clientlb_cross_domain_moves` | Client migrations, and those between L3 domains. |
| `tomokv_keylb_bucket_gathers` | Comparisons that ended with a move worth its cost. |
| `tomokv_keylb_no_candidate` | Comparisons that ended without one: the sum of the next two. |
| `tomokv_keylb_unsure` | ... because nothing could leave: the other thread was no better off, or the intervals did not agree. An even load ends here. |
| `tomokv_keylb_unpaid` | ... because a move would have helped, but not enough for what it costs. |
| `tomokv_keylb_moves_to_busy`, `tomokv_keylb_moves_to_idle` | Shard moves to a thread that was at work meanwhile, and to one that was not. |
| `tomokv_keylb_moves_given_up` | Moves that began and were given up (their cost is part of the next price). |
| `tomokv_keylb_moves_undone` | Moves that took back an earlier one before it had paid for itself. |
| `tomokv_clientlb_decided`, `tomokv_clientlb_not_begun` | Moves of connections that a thread decided, and those that the receiving thread could not begin. |
| `tomokv_clientlb_connections` | Connections moved by the balancer. |
| `tomokv_clientlb_refused` | Client migrations given up during their drain (refused or timed out). |

`INFO SERVER` has a line `shard_pull_N` for each thread N, in this order: looks at another thread
(`probes`), decided connection moves sent (`notices`, with `wakes`), taken (`visits`) and not begun
(`empty`), comparisons that paid (`candidates`), moves begun to this thread (`attempts`), given up
(`refusals`) and completed (`moves`), the time its looks took (`control_ns`), the waiting that moves to
it cost (`cost_ns`), how often the cost of a moved shard was measured here (`matches`), price and gain
of the last move to it, comparisons begun (`levels`), ended `unsure` and `unpaid`, shard moves to it
while it was at work (`to_busy`) or not (`to_idle`), connections received (`clients`), moves that took
an earlier one back (`undone`), and the parts of the last price it computed: what such a move costs, the
attempt before it, and what an earlier move in the other direction has not earned yet
(`price_cost_ns`, `price_failed_ns`, `price_unearned_ns`). `timers` and `remote_writes` are kept for
readers of older versions.

After a shard transfer attempt, `INFO SERVER` reports `handoff_started`,
`handoff_refused` and `handoff_moved`. Compare with `handoff_lifted_deadline`,
`handoff_lifted_withdrawn`, `handoff_lifted_log` and `handoff_lifted_room`
for cancellations before claim. `handoff_allowance_ns` and the last and
maximum latch and claim times use nanoseconds. `handoff_debts_held`
counts deferred obligations. `handoff_held_ns` adds up what refused frames and
starts waited, one pass of the refusing thread each. These fields do not count
connection moves.

## Fields of Redis 7.4 that are absent

INFO does not report these. They are left out instead of shown as a zero that
would not be true. Most belong to parts of Redis that do not exist here (fork,
replication, active defragmentation, cluster links, one event loop).

`active_defrag_hits`, `active_defrag_key_hits`, `active_defrag_key_misses`,
`active_defrag_misses`, `active_defrag_running`, `allocator_active`,
`allocator_frag_bytes`, `allocator_frag_ratio`, `allocator_muzzy`,
`allocator_rss_bytes`, `allocator_rss_ratio`, `aof_current_rewrite_time_sec`,
`aof_last_cow_size`, `aof_last_rewrite_time_sec`, `async_loading`,
`atomicvar_api`, `client_recent_max_input_buffer`,
`client_recent_max_output_buffer`, `clients_in_timeout_table`,
`cluster_connections`, `connected_slaves`, `current_active_defrag_time`, `current_cow_peak`,
`current_cow_size`, `current_cow_size_age`, `current_eviction_exceeded_time`,
`current_fork_perc`, `current_save_keys_processed`, `current_save_keys_total`,
`dump_payload_sanitizations`, `eventloop_cycles`,
`eventloop_duration_cmd_sum`, `eventloop_duration_sum`,
`expire_cycle_cpu_milliseconds`, `expired_stale_perc`,
`expired_time_cap_reached_count`, `gcc_version`,
`instantaneous_eventloop_cycles_per_sec`,
`instantaneous_eventloop_duration_usec`, `instantaneous_input_repl_kbps`,
`instantaneous_output_repl_kbps`, `io_threaded_reads_processed`,
`io_threaded_writes_processed`, `io_threads_active`, `latest_fork_usec`,
`lazyfree_pending_objects`,
`lazyfreed_objects`, `listener0`, `lru_clock`, `mem_aof_buffer`,
`master_failover_state`, `master_replid2`, `master_repl_offset`,
`mem_clients_slaves`, `mem_cluster_links`, `mem_not_counted_for_evict`,
`mem_overhead_db_hashtable_rehashing`, `mem_replication_backlog`,
`mem_total_replication_buffers`, `migrate_cached_sockets`,
`module_fork_in_progress`, `module_fork_last_cow_size`, `monotonic_clock`,
`process_supervised`, `pubsub_clients`, `rdb_current_bgsave_time_sec`,
`rdb_last_cow_size`, `rdb_last_load_keys_expired`,
`rdb_last_load_keys_loaded`, `reply_buffer_expands`, `reply_buffer_shrinks`,
`repl_backlog_active`, `repl_backlog_first_byte_offset`, `repl_backlog_histlen`,
`repl_backlog_size`, `rss_overhead_bytes`, `rss_overhead_ratio`,
`second_repl_offset`, `slave_expires_tracked_keys`,
`sync_full`, `sync_partial_err`, `sync_partial_ok`,
`total_active_defrag_time`, `total_eviction_exceeded_time`, `total_forks`,
`total_net_repl_input_bytes`, `total_net_repl_output_bytes`,
`total_reads_processed`, `total_watched_keys`, `total_writes_processed`,
`unexpected_error_replies`, `used_memory_lua`, `used_memory_lua_human`,
`used_memory_startup`, `used_memory_vm_eval`, `used_memory_vm_functions`,
`used_memory_vm_total`, `used_memory_vm_total_human`, `watching_clients`.
