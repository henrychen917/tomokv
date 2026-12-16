# INFO monitoring fields

`INFO`, `INFO DEFAULT`, `INFO ALL`, `INFO EVERYTHING`, and any section list
containing `KEYSPACE` include the keyspace section. Section names are insensitive
to ASCII case. Empty databases have no `dbN` line. The requested field grammar is
`dbN:keys=K,expires=E,avg_ttl=T,subexpiry=S`.

| Field | Meaning | Freshness in the published path |
| --- | --- | --- |
| `keys` | Resident keys in logical database N, including elapsed keys pending collection | One owner batch boundary |
| `subexpiry` | Hash-subexpiry compatibility field; the published path currently emits zero, not an exact field-deadline census | Same sampled response |
| `expires` | Keys with a logical key deadline; a persisted object retaining TTL storage is not volatile | One owner batch boundary |
| `avg_ttl` | Nonnegative millisecond TTL estimate; zero with no deadlines or no recorded sample | Published sample from the owner boundary, aged using wall time at INFO; empty samples retain the prior estimate; sampling error has no exactness guarantee |

Counters are independently sampled across shards; INFO is not a global MVCC
snapshot. The bound is an owner progress boundary, not a millisecond deadline.
`DBSIZE NOW` retains the exact owner scatter when callers need a census.

INFO collects each section only when selected. `DEFAULT` expands the default
set; `ALL` and `EVERYTHING` select all supported sections (there are no module
sections). Multiple arguments select their union, case-insensitively, with no
duplicate sections. An unknown section alone returns an empty body.

In `STATS`, `foreign_read_occupied_cells` and `foreign_read_wildcard_cells` are
owner-maintained counts, summed over shards. Sampling them reads two atomic
words per armed shard, without scanning the 4096 filter cells. They are exact
after each owner transition completes, including poison/saturation rebuilds;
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

Single-DB keeps its bounded TTL sampler. Multi-DB keeps owner-private key/expiry
counts and deadline sums; publication visits only dirty database rows, at most
256 per shard, and stores the key/expiry pair atomically once per boundary.
Its TTL estimate ages the mean deadline from that boundary and clamps at zero;
it does not compute an exact mean of individually clamped remaining TTLs.
Observer-visible state is separate from owner-private counters and follows the
store on shard migration. See [the configuration reference](configuration.md#dbsize-and-info-keyspace-publication).

| Section | Owner scatter needed by its implementation? | Data read |
| --- | --- | --- |
| SERVER | No | Configuration, topology, clocks |
| CLIENTS | No | Existing connection catalog/counters |
| MEMORY | No | Published sizes/bytes and existing memory gauges |
| PERSISTENCE | No | Persistence manager reports/counters |
| STATS | No | Existing shard/thread/network gauges; `wb_served_complete`, `wb_served_half`, `wb_served_units`, `wb_served_large`, `wb_served_single`, `wb_served_other` and `wb_visits_deferred` count, per write-back visit of a connection, which rule admitted the serve (the first that holds, in the order single, staged or reply units, large, complete or half) or that the visit was deferred; compare with `sends_submitted` |
| COMMANDSTATS | No | Existing command call counters |
| FLIPCTL | No | Controller report; `tomokv` always reports the fused `unavailable` form |
| WRITEBACK | No | Reply-batching configuration and group/send counters |
| NAPI | No | NIC-core placement, busy-poll configuration and per-thread admission counters |
| LB | No | Load-balancing signal snapshots |
| CPU | No | Process/child/main-thread CPU usage |
| LATENCYSTATS | No | Command execution histogram percentiles, when tracking is enabled |
| ERRORSTATS | No | Error accounting |
| REPLICATION / CLUSTER | No | Standalone compatibility status |
| KEYSPACE | No | Published counters, mapped to logical database names |

No INFO section requests a mutating owner operation. This change does not alter
the pre-existing sampling/synchronization of other INFO gauges.

TomoKV emits `subexpiry` but its published path currently supplies zero.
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
stale registrations can remain until the owner's expiry cycle visits them.

**PENDING: per-field definitions for the remaining INFO fields.** This reference
defines the keyspace fields, the fields in the tables below (see
[other fields by section](#other-fields-by-section)) and the strict-order fields.
About 75 internal INFO stats diagnostics emitted by `INFO EVERYTHING` in 1.2 have
no entry yet: most of the `atomic_*` counters, the cross-shard `script_*`
counters, and the `foreign_read_*`, `client_scatter_*` and remaining `pubsub_*`
counters.

## Fused drain statistics in 1.2.1

`INFO STATS` reports lifetime values for the [ordinary fused executor drain](ARCHITECTURE.md#fused-executor-drain).
Each worker publishes its counters at drain exit. The totals can include
samples from different instants and remain zero in split placement.

| Field | Meaning |
| --- | --- |
| `fused_drain_budget_hits` | Calls that reached 1,000 µs at a deadline check, including setup expiry with pending lanes and a final batch that emptied the inbox. |
| `fused_drain_max_us` | Longest sampled call across workers in microseconds, rounded up. Includes notification repair on deadline exits. |
| `fused_drain_batches` | Nonempty batches dispatched across all workers, including partial tails and batches deferred by the executor. |
| `fused_drain_capped_batches` | Batches dispatched with the adaptive cap below 32. A short tail at cap 32 counts only toward total batches. |

## Fields added or removed in 1.2

| Field(s) | Section | Kind | Meaning |
| --- | --- | --- | --- |
| `atomic_window_over` | Stats | counter | Atomic groups admitted above the full atomic window by the full-window waiver (a connection holding no admitted group); see [atomic admission](configuration.md#atomic-admission). Summed over IO threads, cumulative. |
| `io_capacity_waits` | Stats | counter | Connections that joined an IO thread's capacity queue because a frame was refused for a full atomic window or a full owner inbox. Summed over IO threads, cumulative. |
| `tomokv_engine` | Server | text | `strict` when `strict-order 1` selected the strict engine; absent in default mode. |
| `strict_order`, `strict_*` | Server | counters and gauges | Present only in strict mode: the write gate, deferred commands, the committed prefix and multi-key read validation. Every field is defined in the [strict-order INFO table](configuration.md#session-ordering). |
| `read_local_hash_*` | Stats | counters and gauges | Present only with `read-local 1`: local hash reads; see [local hash read counters](#local-hash-read-counters). |
| `read_local_order_key_admits`, `read_local_order_key_kept`, `read_local_order_key_drain_admits` | Stats | counters | Present only with `read-local 1`: key-conflict ordering of local reads; see [idle and pass counters](#idle-and-pass-counters). |

`tomokv` no longer emits the 25 split-mode and FLIP fields of 1.1.7; they remain
in the `tomokv-split` test executable: `flip_clients_transferred`,
`flip_completed`, `flip_conservation_checks`, `flip_conservation_violations`,
`flip_last_transfers`, `flip_late_output`, `flip_output_transferred`,
`flip_refused`, `flip_refused_blocked`, `flip_refused_close`,
`flip_refused_output`, `flip_refused_s2`, `flip_refused_tls`,
`flip_session_clients_transferred`, `flip_skipped_blocked`,
`flip_skipped_output`, `flip_skipped_tls`, the six `lb_flip_*_spread_before` /
`_after` fields, `split_drains_bounded` and `split_drain_max_tasks`. The fused
FLIP witnesses stay (`flip_auto:0`, `flip_fingerprint_window:0`,
`flip_available:0`, `flip_unavailable_reason:threads_are_fused` and the Flipctl
section's `unavailable` form), and so does `flip_stale_stage_refusals`, which
counts stale samples of the stage protocol that database boundaries also use.

### Local hash read counters

With `read-local 1`, INFO stats reports these counters, summed over threads and
shards. Except for the two gauges, they are rebased by CONFIG RESETSTAT.

| Field(s) | Meaning |
| --- | --- |
| `read_local_hash_hits` | Hash reads answered from an immutable hash view on the connection's thread. |
| `read_local_hash_fallback_view`, `_typed`, `_expired`, `_atomic_pending`, `_seq_churn`, `_inflight_write`, `_other` | Hash reads sent to the owner, by reason: no matching view (not built yet, or dropped), a key that does not hold a hash, an expired key, a pending atomic version or local-read hazard on the key, concurrent table change, an unfinished write of the connection to that key, or another reason. |
| `read_local_hash_fallback_order_fence` | Retained; always zero (there is no connection-wide fence). |
| `read_local_hash_fallbacks` | Sum of the fallback counters. |
| `read_local_hash_views_built`, `read_local_hash_views_rebuilt` | Views built by an owner read of a hash already seen once through the same cache slot, and views rebuilt right after a write dropped a recently used view. |
| `read_local_hash_dropped_write`, `_dropped_retire`, `_dropped_atomic`, `read_local_hash_evicted_clock` | Views dropped because a write changed the hash, the hash object was retired, an atomic write touched it, or the cache's CLOCK replacement gave the slot to another hash. |
| `read_local_hash_refused_cap` | View builds refused for more than 128 fields or a cached image over 4 KiB. |
| `read_local_hash_refused_budget` | View builds refused by the per-shard 512 KiB view budget or by `maxmemory`. |
| `read_local_hash_refused_unsafe` | View builds refused while the key had a pending atomic version or a local-read hazard, or when the hash changed during the build. |
| `read_local_hash_refused_ttl` | View builds refused for a hash with field-expiry state. |
| `read_local_hash_refused_oom` | View builds whose allocation failed. |
| `read_local_hash_view_count`, `read_local_hash_view_bytes` | Gauges: views currently published and their allocated bytes. |

## Fields added or clarified for 1.1

Names ending in N below use a decimal shard/thread index; the source format
spelling `%u` in the tables denotes that index. Unless a row says gauge,
maximum, constant or text, a counter is cumulative since process start and
is not reset by CONFIG RESETSTAT. Owner snapshots can lag and fields do not
form one consistent global snapshot. A counter proves that a path was visited,
not that its operation completed successfully or improved performance.

`net_io` and `multiplexing_api` report the effective backend, while CONFIG GET
net-io retains the requested backend. `reorder_retired=1` in split mode (`tomokv-split`) marks
mode unavailability. `exec_onewave_invocations` and
`exec_onewave_blind_restarts` remain zero after restoring EXEC's arrival barrier;
scripts retain one-wave placement. There is no `atomic_txn_yields` field in
this build: that candidate was reverted.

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
| `embed_budget_shard_%u` | percent gauge | Current owner-published embedding budget for shard N; it is not memory pressure or permission to embed under maxmemory. |
| `reorder_held_admissions` | counter | Present only with reorder enabled. Long-read commands admitted to the held scheduler, summed across owners. |
| `reorder_held_peak` | sum of maxima | Present only with reorder enabled. Sum of per-owner held-queue high-water marks; not a simultaneous process peak. |

### Clients

| Field(s) | Kind / unit | Meaning |
| --- | --- | --- |
| `maxclients` | client limit | Current live connection admission ceiling. |

### Memory

| Field(s) | Kind / unit | Meaning |
| --- | --- | --- |
| `used_memory_human`, `used_memory_peak_human` | formatted bytes | Readable forms of used_memory and its observed peak; RESETSTAT resets the peak to current accounted usage. |
| `used_memory_overhead` | bytes gauge | Accounted used_memory minus object bytes; this is the stable per-key slot charge, not all process overhead. |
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
| `word_publish_incr`, `word_publish_ttl` | counters | Successful integer-word / deadline-word updates of existing objects. These can operate with read-local armed; see the reader-contract discussion in ARCHITECTURE.md. |
| `word_publish_unaligned` | counter | Deadline-word publication attempts declined for an unaligned slot. It does not count every unaligned INCR fallback. |
| `external_inplace_overwrites` | counter | External-string overwrites reusing the existing allocation on the eligible unarmed path. |
| `atomic_cancel_walks_skipped`, `atomic_cancel_walks_taken` | counters | Cancellation-walk decisions with atomic pending state: unnecessary walks skipped / required walks entered. |
| `atomic_deferred_examined` | counter | Deferred scatter states examined by reclamation, including repeated examinations of a waiting state. |
| `atomic_deferred_examined_max` | maximum | Largest examined count in a normal-budget reclamation pass, max across IO owners. |
| `atomic_deferred_waiting_hwm` | maximum | Largest deferred-destruction queue seen on any IO owner, not a sum of queue peaks. |
| `atomic_deferred_tasks`, `atomic_deferred_polls` | counters | Tasks enrolled in the owner deferred-wait list / visits that poll those tasks. |
| `atomic_txn_setup_arena_reuses`, `atomic_txn_setup_state_reuses` | counters | Reuse of a transaction argument arena / recycled EXEC state. |
| `atomic_txn_setup_key_probes` | counter | Key probes performed during transaction claim/history setup. |
| `exec_wave_bells`, `exec_wave_bell_skips` | counters | EXEC wake notifications sent / redundant notifications suppressed by the wave bell. |
| `exec_wave_blind_sets` | counter | Eligible plain SET children using the blind-set transaction path. |
| `exec_wave_slots` | counter | Participant slots initialized during EXEC setup. |
| `exec_onewave_invocations`, `exec_onewave_blind_restarts` | counters | Fused one-wave EXEC invocations / crossing-blind-group restarts; both remain zero with the restored production arrival barrier. |
| `exec_onewave_wounds` | counter | Alias of all EXEC wound accounting, including read-only victims; its name does not imply one-wave EXEC is enabled. |
| `script_onewave_place_invocations` | counter | Claim-first PLACE/read handler invocations, including repeated wait visits. |
| `script_onewave_arrival_parks` | counter | Arrival-barrier parks in the restore-barrier study build; zero in production one-wave scripts. |
| `script_onewave_wait_polls` | counter | Repeated PLACE visits that still wait after that participant already recorded a wait. |
| `script_onewave_blind_restarts`, `script_onewave_wounds` | counters | Script placement restarts caused by crossing blind groups / script units wounded by other units. |
| `script_claim_first_starts`, `script_claim_first_commits` | counters | Starts / commits using claim-first script execution. |
| `script_readonly_hint_uses` | counter | Uses of a cached read-only hint to select the optimistic path; a hint is not a guarantee that the next invocation stays read-only. |
| `script_front_runs` | counter | Lua bodies run on their connection IO thread by the split-mode front-RUN path (`tomokv-split`). |
| `script_wave_inline_runs` | counter | Retained diagnostic for the removed inline-RUN experiment; no production increment, so zero. |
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
| `split_drains_bounded` | counter | `tomokv-split` only (absent from `tomokv` since 1.2): split executor drain passes stopped at their task budget. Ordinary drains default to 128 tasks per producer; execution batches and snapshot drains keep separate bounds. |
| `split_drain_max_tasks` | maximum | `tomokv-split` only (absent from `tomokv` since 1.2): largest split executor task-drain pass observed, max across workers. |
| `scan_walks_started`, `scan_spread_walks_started` | counters | New SCAN walks / walks using fused-mode start-shard spreading. |
| `long_yield_commands`, `long_yield_slices`, `long_yield_resumptions` | counters | Suspended BITCOUNT commands / executed BITCOUNT slices / resumed BITCOUNT slices. The first slice can finish without suspension. |
| `long_yield_pins` | gauge | Currently pinned borrowed values for suspended BITCOUNT, decremented on completion/cancellation. |
| `long_yield_scan_commands`, `long_yield_scan_slices`, `long_yield_scan_resumptions` | counters | Suspended SCAN commands / executed SCAN slices / resumed SCAN slices. |
| `long_yield_scan_bounded` | counter | SCAN steps ended by the retained-output bound under churn, with a valid continuation cursor. |
| `long_yield_rule` | policy number | Compiled service rule: 2 in production, min(S,Q) guaranteed then up to max(S,Q) while no short work is ready. |
| `long_yield_rule_%u_slices` | counters | Slices attributed to rule 0, 1 or 2; study-only rules remain zero unless compiled in. |
| `long_yield_quantum_slices` | counter | Slices run by the long-command service, excluding initial command-handler slices. |
| `long_yield_quanta_timed`, `long_yield_quanta_drained` | counters | Service calls ending at the elapsed budget / with no pending long commands. |
| `long_yield_quantum_max_ns` | nanoseconds maximum | Largest observed service duration, max across threads; it can exceed a budget because a slice is cooperative. |
| `long_yield_quantum_ns` | nanoseconds constant | Production quantum Q = 50000; not a latency promise. |
| `idle_thread_%u` | per-thread counters | `parks`, `wakes_sent`, `wakes_recv`, `empty_passes`, `spin_passes`, `shortened` for physical thread N; see [idle and pass counters](#idle-and-pass-counters). |
| `net_io_recv_multishot_threads` | count | Physical threads whose IO loop registered its provided-buffer ring (io_uring engine and the boot probe passed; in the 2s mode of `tomokv-split` every thread provisions a dormant IO loop). 0 means every plain TCP connection uses single-shot recv (epoll engine, or the kernel or ring registration refused multishot) and every `net_io_recv_*` field below stays 0. See [receive policy](configuration.md#receive-ring), automatic by default in 1.1.5. |
| `net_io_recv_multishot_arms`, `net_io_recv_multishot_rearms` | counters | Multishot recv requests armed / of which re-arms after a completion without `IORING_CQE_F_MORE` (a connection's return from single-shot to multishot counts as an arm, not a re-arm). |
| `net_io_recv_multishot_completions`, `net_io_recv_multishot_bytes` | counters | Completions carrying a provided buffer / bytes copied from provided buffers into connection read buffers. |
| `net_io_recv_multishot_ends`, `net_io_recv_multishot_enobufs` | counters | Requests ended (completion without `IORING_CQE_F_MORE`) / of which ENOBUFS because the ring had no buffer. |
| `net_io_recv_multishot_holds`, `net_io_recv_multishot_held`, `net_io_recv_multishot_held_hwm` | counter, gauge, maximum | Buffers parked because a read buffer was full / parked now / most parked at once on one thread (max across threads). |
| `net_io_recv_multishot_cancels` | counter | Request cancellations submitted for backpressure, close or a switch to single-shot recv (migration cancels are not counted). |
| `recv_multishot_thread_%u` | per-thread counters | The fields above for physical thread N, emitted only for threads with a registered ring. |
| `net_io_recv_adaptive_threads` | count | IO threads that switch connections between multishot and single-shot recv with `uring-recv-ring 0`; equals `net_io_recv_multishot_threads` only in that legacy mode. Zero with the 1.1.5 default `uring-recv-ring -1`, which adapts ring capacity instead. |
| `net_io_recv_adaptive_to_single`, `net_io_recv_adaptive_to_multishot` | counters | Connections moved from multishot to single-shot recv (a receive of at least 2048 bytes, or onto unparsed or parked input) / moved back to multishot (after 4 small single-shot receives in a row). |
| `net_io_recv_adaptive_single_recvs` | counter | Single-shot receives with data by connections in their single-shot state. |
| `recv_adaptive_thread_%u` | per-thread counters | `to_single`, `to_multishot` and `single_recvs` for physical thread N, emitted only for threads with a registered ring using the legacy `uring-recv-ring 0` policy. |
| `recv_ring_thread_%u` | per-thread counters and gauge | `size`, `grows`, `shrinks`, `retired`, `failures` for enabled receive-ring policies. The default `uring-recv-ring -1` starts at 64 buffers and grows to 128 under pressure. `retired` counts old groups unregistered after requests and parked slices drain. Absent for setting 0 or unavailable multishot. See [receive counters](configuration.md#receive-ring). |
| `pass_requests_thread_%u` | per-thread counters and gauges | `passes`, `requests`, `capped`, `deferred`, `engages`, `disengages`, `active`, `peak`, `copies`, `copied_bytes`, `owned_bytes`. The default `pass-requests -1` starts uncapped (`active=0`) and engages under deep pipelines. Absent for setting 0 or epoll. Prepared dormant IO roles may have zero activity. See [request-budget counters](configuration.md#request-budget). |
| `rlalloc_alloc_object`, `rlalloc_alloc_external` | counters | Allocator attempts for object / external-value blocks after cache misses, including a retry after cache release on allocation failure. |
| `rlalloc_cache_takes`, `rlalloc_cache_puts`, `rlalloc_put_bound_rejects`, `rlalloc_allocator_frees` | counters | Successful cache takes / puts / puts refused at a bound / frees to the allocator. Published owner snapshots can lag maintenance. |
| `rlwrite_block_hints`, `rlwrite_string_reclaims`, `rlwrite_key_hints` | counters | Cached-block prefetch hints / retired string reclamations / write-path key hints. |
| `ex_weave_object_prefetches`, `ex_weave_value_prefetches`, `ex_weave_write_prefetches` | counters | Object-header hint lines / value hint lines / write hint lines in staged batch prefetch; not unique objects or cache misses. |
| `ex_weave_batches`, `ex_weave_batch_tasks`, `ex_weave_keys` | counters | Prefetch batches / submitted tasks in those batches / collected eligible keys. |
| `ex_weave_tag_misses`, `ex_weave_gate_skips` | counters | Object hint probes with no candidate / tasks skipped below the shard population floor. |
| `ex_weave_fragments`, `ex_weave_fragment_keys`, `ex_weave_unit_tasks`, `ex_weave_unit_keys` | counters | Non-unit scatter fragments / their keys / script or EXEC unit tasks / their keys included in prefetch. |
| `ex_weave_owners_on` | gauge | Owners whose published ordinary-prefetch feedback gate is on; unit-key prefetch has a separate rule. |
| `ex_weave_switches`, `ex_weave_probes` | counters | Feedback gate transitions in either direction / comparison probes. |
| `ex_chain_prefetch_batches`, `ex_chain_prefetch_tasks` | counters | Split-mode executor FIFO batches (`tomokv-split`) with key/table prefetch / eligible tasks swept. |
| `wb_served_complete`, `wb_served_half`, `wb_served_units`, `wb_served_large`, `wb_served_single`, `wb_served_other`, `wb_served_held`, `wb_visits_deferred` | counters | Writeback visits classified by the first matching reason: small-pipeline complete, half prefix, units/staged bytes, large bytes, single, other, ready prefix before a held long command, or deferred. Compare with sends_submitted; a visit is not a syscall. |
| `tornreg_control` | study-build marker | Literal off only in a TOMO_TORNREG_OFF protection-disabled control build; absent in production. |

The SERVER per-thread read-local inventory, emitted only with read-local enabled,
is unchanged: `read_local_thread_N`
reports role, owned shards, active-reader state, GET hits and MGET hits;
`read_local_active_threads` counts active readers. These lifetime samples are
separate from the RESETSTAT-rebased aggregate read-local counters.

LATENCYSTATS uses `latency_percentiles_usec_<command>` with configured
`p<percentile>=<microseconds>` entries. Tracking defaults off and the percentile
list defaults to `50 99 99.9`; an empty list emits no percentile values. The
script latency-tracking repair reported by h3fix11 is absent from this base;
see [release limitations](RELEASE-1.1.md#known-limitations).

## Writeback

`INFO WRITEBACK` is also included in the default/all reports. These settings are
reported for every policy; completion-wait settings only affect policy 1.

| Field | Meaning |
| --- | --- |
| `wb_policy` | `0`: flush ready replies; `1`: composite completion/half-prefix rule; `2` (default): parse-group reply batching. |
| `wb_small_pipe` | Policy-1 small-pipeline threshold, now `64`; `0` selects the half-prefix rule. |
| `wb_complete_visits` | Legacy configured value, default `3`; `0` requests unbounded waiting and positive values request auto, unless overridden by the new age setting. It no longer counts visits. |
| `wb_complete_wait_us` | Effective configured age setting: `-1` automatic (default), `0` unbounded, positive microseconds. |
| `wb_complete_wait_auto_floor_us`, `wb_complete_wait_auto_cap_us` | Automatic age bounds: `1000` and `4000` microseconds. The learned estimate is per IO thread and is not emitted here. |
| `wb_complete_wait_basis` | Literal `oldest_incomplete_op_age`: age since dispatch of the first unfinished request. |

Policy 2 additionally emits `wb_rule:ifid_groups`. Each counter below has both
an aggregate `wb_` prefix and a physical-thread `wb_thread_N_` prefix. Counters
are cumulative and sampled independently; CONFIG RESETSTAT does not rebase
them. They are not a simultaneous process-wide snapshot.

| Suffix | Meaning |
| --- | --- |
| `groups_formed`, `group_requests` | Groups sealed after parsing and requests included in those groups. |
| `sends`, `partial_sends` | Kernel send attempts, and attempts carrying an incomplete group's prefix. These are not completed-send or request counts. |
| `partial_slow_command`, `partial_owner_busy`, `partial_byte_escape` | Partial-send reasons: heavy/blocked command or admission needing earlier reply retirement, relevant busy owner, or byte escape. Reasons can overlap. |
| `holds_started` | Transitions into holding a ready reply prefix for the rest of its group. |
| `visits`, `held_visits` | Group-policy evaluations and evaluations holding ready replies. |
| `prefix_ops_scanned` | Completed requests inspected while extending the cached ready prefix. |
| `replies_held_pass_sum`, `passes` | Sum of held-reply samples across published IO passes and number of those passes. |
| `held_reply_ns`, `elapsed_ns` | Held replies weighted by elapsed pass time, and elapsed time used for the weighting, in nanoseconds. |
| `completion_news`, `input_news`, `owner_news`, `other_news` | Relevant completion, input, owner-state and other events (including rerouting, close and transport work). Events can coalesce; out-of-order completions need not cause a visit. |
| `owner_checks`, `owner_changes` | Checks of owners referenced by held groups, and observed changes. |
| `dormant_visits`, `dormant_starts` | Evaluations after a held connection is reactivated, and entries into dormancy. Unchanged dormant connections need no per-pass visit. |
| `mean_group_size` | `group_requests / groups_formed`. |
| `sends_per_group` | `sends / groups_formed`; a send may contain several groups. |
| `replies_held_per_pass` | `replies_held_pass_sum / passes`. |
| `replies_held_time_weighted` | `held_reply_ns / elapsed_ns`. |

Ratios are printed to six decimal places, or zero when the denominator is zero.
`wb_thread_N_running_slow` is `1` while that owner is executing a heavy
command and `0` otherwise. Nested execution is represented by the same flag;
it is not a count of commands or a total across threads.
See [reply batching](configuration.md#reply-batching-in-116) for the rules.

## NAPI

`INFO NAPI` (case-insensitive) is included in INFO/default/all reports. NAPI is
the Linux network packet polling facility. Placement and polling are separate:
NIC-core placement defaults on; busy polling defaults off.

| Field | Meaning |
| --- | --- |
| `net_incoming_cpu` | Configured CPU-directed admission switch (`1` by default). |
| `net_busy_poll_us`, `net_prefer_busy_poll` | Requested polling budget in microseconds and preference switch (both default `0`). |
| `net_incoming_cpu_selector_updates` | Successful reuseport selector installations, including temporary hash fallback during listener changes. |
| `net_incoming_cpu_selector_failures` | Selector installation/allocation failures. |
| `net_incoming_cpu_selector_errno` | Last selector error as a positive errno; cleared by a successful installation. |
| `placed_same_cpu`, `placed_same_l3`, `placed_other` | Aggregate admission samples placed on the incoming CPU, on another CPU sharing its L3, or elsewhere/unknown. |
| `net_napi_thread_N` | Comma-separated configuration and admission samples for physical thread N, including dormant IO roles. |

Each `net_napi_thread_N` row contains:

| Subfield | Meaning |
| --- | --- |
| `cpu`, `active` | Pinned worker CPU and whether this physical thread currently serves clients. |
| `registered`, `errno` | Kernel polling setup accepted (`1`) or inactive/failed (`0`), and its positive error number (`0` on success or when polling was not requested). |
| `busy_poll_us`, `prefer_busy_poll` | Requested per-thread budget and preference. |
| `placed_same_cpu`, `placed_same_l3`, `placed_other` | The three mutually exclusive placement categories above, attributed to the selected serving thread. |
| `incoming_cpu_errors`, `incoming_napi_errors` | Failed socket queries for the incoming CPU and NAPI ID. |
| `with_napi` | TCP/TLS admission samples with a successfully read, nonzero NAPI ID. |
| `last_incoming_cpu`, `last_napi_id` | Most recently sampled CPU (`-1` if unknown) and NAPI ID (`0` if absent). |

Placement samples include refused TCP/TLS admissions; they are not a count of
currently connected clients. Unix sockets do not contribute. Counts accumulate
across role changes and are not RESETSTAT-rebased. Loopback has NAPI ID 0.
`registered=1` verifies configuration, not actual NIC polling effectiveness or
permanent connection affinity. See [network options](configuration.md#incoming-cpu-placement-and-busy-polling).

## Idle and pass counters

`INFO STATS` retains the per-thread `idle_thread_N` row. `parks` counts waits
entered; `wakes_sent`/`wakes_recv` count wake signals, not commands. `empty_passes`
counts loop passes with no work; `spin_passes` counts executor empty passes that
continue spinning; `shortened` counts spin episodes ending at the production
64-pass limit (the older limit was 2048). A park still requires the normal work
recheck. These fields predate 1.1.6; their names have not changed.

`recv_ring_thread_N` and `pass_requests_thread_N` also retain their 1.1.5 fields,
including `passes`, `requests`, `capped`, `deferred`, `engages`, `disengages`,
`active`, `peak`, `copies`, `copied_bytes` and `owned_bytes` in the latter.
A deferred visit can count the same buffered request more than once.
The new policy-2 `wb_*passes`, event and dormant-service counters are documented
above. All these diagnostics are independently sampled, so compare intervals
rather than expecting all fields to describe one instant.

With `read-local 1`, `read_local_hash_*` reports immutable hash-view hits, fallback
reasons, cache admission/invalidation counters, and current view count/bytes.
These fields are absent with `read-local 0`. The `read_local_order_key_admits`,
`read_local_order_key_kept` and `read_local_order_key_drain_admits` lifetime counters
report disjoint reads admitted past owner reads, retained in the lane during a
demotion plan, or admitted at drain, respectively; they are also absent when off.
The legacy `read_local_fallback_order_fence`, `read_local_order_fence_opens` and
hash order-fence fallback fields remain zero: there is no connection-wide fence.

## Other fields by section

These definitions come from the code that emits each field (mainly
`src/cmd/t_server.cc` and `src/cmd/info_stats.cc`). Fields already defined above
are not repeated.

### Server

| Field(s) | Meaning |
| --- | --- |
| `redis_version`, `tomokv_version` | Redis compatibility version (`7.4.10`) and the TomoKV version (`1.2.1-cpp`). |
| `redis_mode` | Always `standalone`. |
| `redis_git_sha1`, `redis_git_dirty`, `redis_build_id` | This executable's source commit (eight hex digits) and dirty flag, recorded at build time (`00000000` and `0` when the build did not record them), and the first eight bytes of its GNU build ID in hexadecimal (`0` when absent). They never describe a Redis build. |
| `arch_bits` | Pointer width in bits. |
| `process_id`, `run_id` | The server's process ID, and a random 40-hex-digit identifier chosen once at startup (CONFIG RESETSTAT does not change it). |
| `tcp_port` | Configured plain TCP port (`0` when disabled). |
| `uptime_in_seconds`, `uptime_in_days` | Time since startup; days are whole days. |
| `executable`, `config_file` | Resolved path of the running executable, and of the startup configuration file (empty without one). |
| `io_threads_active` | Always `1` (a Redis compatibility field). |
| `hz`, `configured_hz` | Effective and configured client cron frequency (see `hz` and `dynamic-hz` in [configuration.md](configuration.md)). |
| `thread_mode`, `shards`, `reorder`, `read_local`, `atomic`, `key_lb`, `client_lb`, `net_io`, `hash`, `zc_min`, `pin_threads` | Effective values of the options of the same names: `thread_mode` is `1s`; `atomic` and `zc_min` follow live CONFIG SET changes; `net_io` is the engine actually in use. |
| `shard_home`, `shard_owners`, `thread_cpus` | Comma-separated `shard:thread` boot homes, current `shard:thread` owners (they change when key balancing moves shards), and `thread:cpu` placement. |
| `fused_threads`, `client_threads`, `owner_threads` | Threads, threads serving clients, and distinct threads currently owning at least one shard. |
| `flip_auto`, `flip_fingerprint_window`, `flip_available`, `flip_unavailable_reason` | Fused FLIP witnesses: always `0`, `0`, `0` and `threads_are_fused` in `tomokv`. |

### Flipctl

`tomokv` always reports `flipctl_state:unavailable`, `flipctl_phase:fused`,
`flipctl_available:0`, `flipctl_thread_mode:1s` and
`flipctl_reason:threads_are_fused`, followed by `flipctl_fused_threads`,
`flipctl_client_threads` and `flipctl_owner_threads`, which equal the Server
section's `fused_threads`, `client_threads` and `owner_threads`.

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
| `used_memory` | Accounted data bytes: object allocations plus a fixed per-key slot charge. The same basis drives `maxmemory` admission and eviction and MEMORY STATS; it is not the process RSS. |
| `used_memory_dataset` | The object-allocation part of `used_memory`. |
| `used_memory_peak` | Highest `used_memory` seen by the 100 ms statistics sampler or by INFO; CONFIG RESETSTAT resets it to the current value. |
| `used_memory_rss`, `allocator_allocated`, `allocator_resident` | jemalloc's process-wide `stats.resident` (reported twice) and `stats.allocated`; `0` in a build without jemalloc. |
| `mem_fragmentation_ratio` | `allocator_resident / allocator_allocated`, or `1.00` when either is unavailable. |
| `mem_allocator` | The allocator backend name. |
| `mem_block_cache` | Bytes held in the per-owner caches through which writes recycle retired blocks while local reads are armed; allocated but holding no key, and excluded from `used_memory` and the `maxmemory` budget. |
| `maxmemory`, `maxmemory_policy` | Current `maxmemory` and `maxmemory-policy` settings. |
| `number_of_cached_scripts`, `number_of_functions`, `number_of_libraries` | Cached EVAL scripts, loaded functions and function libraries. |

### Persistence

| Field(s) | Meaning |
| --- | --- |
| `loading` | `1` while startup recovery is loading data. |
| `rdb_changes_since_last_save` | Key changes since the last successful snapshot save. |
| `rdb_bgsave_in_progress` | `1` while a snapshot save (not an AOF rewrite) is running. |
| `rdb_last_save_time` | Unix time in seconds of the last successful snapshot save, or of startup before the first one; an AOF rewrite's base does not count. |
| `rdb_last_bgsave_status` | `ok` or `err` for the last snapshot save. |
| `rdb_saves` | Completed snapshot saves. |
| `rdb_scheduled_saves`, `rdb_save_cron_checks` | Saves started by the `save` schedule, and checks of that schedule made while no save was running. |
| `snapshot_preimages` | Pre-images saved because a write reached a key before the snapshot traversal did, summed over shards. |
| `snapshot_cuts_armed`, `snapshot_cuts_waited`, `snapshot_groups_drained` | Snapshot or rewrite starts that armed the atomic-group drain, those that had open groups to wait for, and the groups they waited for. |
| `snapshot_cut_ticket` | Commit ticket that defined the most recent snapshot cut (kept after the save ends). |
| `aof_rewrite_in_progress`, `aof_rewrite_scheduled`, `aof_pending_rewrite` | `1` while an AOF rewrite runs; `1` while a rewrite is requested but not started (the last two report the same state). |
| `aof_last_bgrewrite_status`, `aof_last_write_status` | `ok` or `err` for the last rewrite, and `err` once the AOF writer has failed. |
| `aof_rewrites`, `aof_rewrite_failures`, `aof_rewrites_consecutive_failures` | Completed rewrites, failed rewrites, and failures since the last success. |
| `aof_rewrite_requests` | Accepted rewrite requests, manual or automatic; repeated requests while one is pending count once. |
| `aof_auto_rewrite_backoff_skips` | Backoff periods during which automatic rewrites were skipped after three or more consecutive failures (counted once per period). |
| `aof_current_size`, `aof_base_size`, `aof_rewrite_base_size` | Current AOF bytes (base plus increments), the base file's bytes, and the size after the last rewrite that `auto-aof-rewrite-percentage` grows from. |
| `aof_records_written` | Records written to the AOF since startup (a group commit record counts once). |
| `aof_groups_committed` | Atomic groups whose commit record is in the AOF: those found by the boot replay plus those written since. |
| `aof_replayed_records`, `aof_groups_skipped_on_replay` | Records replayed at boot, and atomic groups skipped at boot because their commit record was missing. |
| `aof_history_unlinks` | Superseded AOF files removed after rewrites. |
| `aof_send_gate_waits` | Times an IO thread began waiting for the AOF before sending replies (the reply gate of `appendfsync always` and `everysec`). |
| `aof_control_frames_deferred` | Writer passes that held a ready group commit record back because a large record was still open on the stream. |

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
| `total_connections_received`, `rejected_connections` | Connections accepted (counted at accept, before a handed-off connection is adopted), and connections refused at accept by `maxclients` or protected mode. |
| `plain_connections_received`, `tls_connections_received`, `tls_current_connections` | Accepted plain and TLS connections, and TLS connections accepted and not yet freed. |
| `total_commands_processed` | Commands counted by the per-thread command-call counters. |
| `total_error_replies` | Error replies sent (see the Errorstats section). |
| `instantaneous_ops_per_sec`, `instantaneous_input_kbps`, `instantaneous_output_kbps` | Mean of the last 16 samples, taken every 100 ms, of commands per second and of network input and output in KiB per second. |
| `total_net_input_bytes`, `total_net_output_bytes` | Bytes received from and sent to clients. |
| `keyspace_hits`, `keyspace_misses` | Key lookups that found or missed a key, on owners and in the local-read lane. |
| `expired_keys`, `evicted_keys` | Keys removed because their TTL elapsed, and keys evicted for `maxmemory`. |
| `active_expire_reap_lag_ms_max` | Largest active-expiry reaping lag published by any shard, in milliseconds; a lifetime maximum that RESETSTAT does not reset. |
| `keyspace_rehashes` | Keyspace table rehashes, summed over shards. |
| `latest_fork_usec` | Always `0`. |
| `sends_submitted`, `short_writes`, `bytes_sent` | Send operations submitted by the reply writers, sends that wrote less than requested, and bytes sent. |
| `peer_aborts`, `send_errors` | Sends that failed because the peer closed the connection, and other send errors. |
| `zc_sends`, `zc_releases` | Sends whose data included borrowed values (`zc-min`), and borrowed segments returned on completion or teardown. |
| `auth_failures` | Failed AUTH or HELLO authentication attempts. |
| `acl_access_denied_auth`, `acl_access_denied_cmd`, `acl_access_denied_key`, `acl_access_denied_channel` | ACL denials of authentication, commands, keys and channels. |
| `client_query_buffer_limit_disconnections`, `client_output_buffer_limit_disconnections` | Connections closed for exceeding `client-query-buffer-limit` or `client-output-buffer-limit`. |
| `pubsub_channels`, `pubsub_subscriptions`, `pubsub_patterns`, `pubsubshard_channels`, `pubsubshard_subscriptions` | Active channels, channel subscriptions, pattern subscriptions, active shard channels and shard-channel subscriptions. |
| `tls_handshakes_started`, `tls_handshakes_completed`, `tls_handshakes_failed` | TLS handshakes begun, completed and failed. |
| `tls_want_read`, `tls_want_write` | TLS operations that had to wait for the socket to become readable or writable. |
| `tls_ciphertext_input_bytes`, `tls_plaintext_input_bytes`, `tls_ciphertext_output_bytes`, `tls_plaintext_output_bytes` | TLS bytes received and sent, before and after decryption or encryption. |
| `tls_zc_suppressed` | Replies that would have borrowed a value but copied it because the connection uses TLS. |
| `net_io_epoll_events`, `net_io_epoll_recvs` | Readiness events and receive calls of the epoll engine; zero on io_uring. |
| `blocking_waiters` | Blocked-command waiters registered on shards. |

Notification, tracking, MONITOR and push-delivery counters:

| Field(s) | Meaning |
| --- | --- |
| `notify_events_fired`, `notify_events_dropped` | Events recorded for keyspace notifications or client tracking, and keyspace notifications dropped at a bound: for example once a command's notification batch holds 1,024 events, or when the batch cannot be allocated. Tracking invalidations are never dropped; an overflow of tracking records becomes a pending invalidation of the whole tracking cache. |
| `tracking_total_keys`, `tracking_total_items`, `tracking_total_prefixes` | Keys remembered in the tracking tables (summed over IO threads), key and client pairs, and registered broadcast prefixes. |
| `tracking_invalidations` | Invalidation messages pushed to tracking clients. |
| `monitor_feed_lines` | Lines fed to MONITOR clients. |
| `tracking_forwarded_stale`, `monitor_forwarded_stale`, `pubsub_forwarded_stale` | Invalidations, MONITOR lines and pub/sub deliveries that reached a thread no longer serving the target connection (it had migrated) and were forwarded to its current thread. |
| `oob_frames_segmented`, `oob_frames_deferred` | Push frames delivered at once through a connection's segment channel, and push frames parked behind earlier command replies. |
| `client_pause_holds` | Times CLIENT PAUSE held a connection's next command; each retry on a later pass counts again. |
| `client_no_touch_ops` | Commands that reached an owner with CLIENT NO-TOUCH in effect while `maxmemory` was enabled (counted only then). |
| `acl_pubsub_clients_killed` | Subscribed clients disconnected because an ACL change removed their channel permission. |
| `barrier_owner_overlaps`, `barrier_releases_held` | Diagnostics: overlapping owners of a connection's blocking barrier (zero in correct operation), and barrier releases held by `DEBUG BARRIER-HOLD`. |

Invariant and transaction-ordering diagnostics (from the counter comments in
`src/core/shard.h`, `src/cmd/multi.h` and `src/core/atomic_tripwire.h`):

| Field(s) | Meaning |
| --- | --- |
| `atomic_gauge_underflows` | Version-byte accounting decrements that exceeded the charged bytes; an accounting fault that must stay zero. |
| `atomic_exec_order_holds` | Times a transaction fragment was parked on an owner behind an older, still undecided atomic unit of the same connection. |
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
| `script_readonly_rejections` | Write commands refused inside a read-only script activation. |
| `script_effect_writes`, `script_failed_after_effects` | Write commands inside scripts that succeeded, and script activations that failed after at least one such write had taken effect. |
| `function_generation` | FUNCTION LOAD, DELETE, FLUSH and RESTORE count. |
| `function_calls` | FCALL and FCALL_RO activations that reached a function. |
| `function_thread_rebuilds` | Per-thread synchronizations of the function library index. |
| `function_readonly_rejections` | FCALL_RO calls refused because the function lacks the `no-writes` flag. |
| `sort_deref_lookups`, `sort_deref_refusals` | Keys read by SORT BY/GET dereferences, and BY/GET patterns refused by the single-owner admission rule. |
| `sort_scatter_general` | SORT commands with BY/GET that ran through the cross-shard engine. |
| `sort_deref_escapes` | Dereferences that would have read a shard the executing owner does not own; must stay zero. |

The string local-read lane reports these INFO stats counters in every
configuration (all zero with `read-local 0`); CONFIG RESETSTAT rebases them.

| Field(s) | Meaning |
| --- | --- |
| `read_local_hits` | Commands completed by the local-read lane (an MGET counts once). |
| `read_local_keyspace_hits`, `read_local_keyspace_misses` | Keys found and not found by local reads; they are also included in `keyspace_hits` and `keyspace_misses`. |
| `read_local_fallbacks` | Sum of the `read_local_fallback_*` reasons below. |
| `read_local_fallback_multi`, `read_local_fallback_watch` | Reads sent to the owner because the connection was inside MULTI or was watching keys. |
| `read_local_fallback_context` | Reads sent to the owner for a context reason; the sum of the four sub-reasons below. |
| `read_local_fallback_context_owner_key` | An unfinished owner-routed command of the connection could touch the same key. |
| `read_local_fallback_context_connection_state` | The connection was blocked or in subscriber mode. |
| `read_local_fallback_context_route` | The command needed a scatter, script, all-shard or broad owner route. |
| `read_local_fallback_context_keymiss_notify` | An MGET miss had to keep the owner's keyspace-miss notification behavior. |
| `read_local_fallback_inflight_write` | An unfinished write of the connection to the key. |
| `read_local_fallback_arm_transient` | Writes the connection published before the lane was armed for it were still unfinished (lasts at most one reply drain). |
| `read_local_fallback_atomic_pending` | A pending atomic version or local-read hazard on the key. |
| `read_local_fallback_missing` | A GET of a missing key (an MGET serves a missing key locally as nil). |
| `read_local_fallback_typed`, `read_local_fallback_expired` | The key held another type, or was expired or near its deadline. |
| `read_local_fallback_seq_churn`, `read_local_fallback_generation` | A concurrent table change, or a failed table-generation check, during the local read. |
| `read_local_defer_lane_full`, `read_local_defer_quota` | Frames left unparsed for a later pass because the lane was full or the connection already held its fair share of it; the read still completes locally, so these are not fallbacks. |
| `read_local_arms`, `read_local_write_ring_sidecars`, `read_local_write_ring_records` | Connections armed by a local read, read-your-writes sidecars allocated for them, and writes recorded in those rings; write-only traffic leaves all three at zero. |
| `read_local_mget_local_hits`, `read_local_mget_fallbacks`, `read_local_mget_fallback_*` | The MGET part of the counters above: MGETs completed locally (once per command), their fallbacks, and the fallbacks by the same reasons (there is no `missing` reason for MGET). |

The remaining INFO stats fields (the other `atomic_*` and `script_*` counters,
the `foreign_read_*` and `client_scatter_*` counters, `acl_perm_retired`,
`slowlog_escalations` and the other `pubsub_*` diagnostics) do not yet have
entries; see the PENDING note before
[fields added or removed in 1.2](#fields-added-or-removed-in-12).

### CPU

`used_cpu_sys` and `used_cpu_user` are the process's system and user CPU seconds,
`used_cpu_sys_children` and `used_cpu_user_children` those of waited-for child
processes, and `used_cpu_sys_main_thread` and `used_cpu_user_main_thread` those of
the process's main thread (read from `/proc/self/task/<pid>/stat`), not of the
worker thread that answered INFO.

### Replication and Cluster

TomoKV is a standalone server. INFO replication reports fixed values: `role:master`,
`connected_slaves:0`, `master_failover_state:no-failover`, `master_replid` equal
to `run_id`, `master_replid2` of 40 zeros, `master_repl_offset:0`,
`second_repl_offset:-1`, `repl_backlog_active:0`, `repl_backlog_size:1048576`,
`repl_backlog_first_byte_offset:0` and `repl_backlog_histlen:0`. INFO cluster
reports `cluster_enabled:0`.

### LB

`INFO LB` reports the load-balancing signals that the key and client balancers
read (`src/cmd/lbsignals.cc`, `src/core/lbplanner.cc`, `src/core/lbstall.cc`).
Counters are cumulative since startup and sampled without a common instant.

| Field(s) | Meaning |
| --- | --- |
| `lb_thread_mode` | Always `1s` in `tomokv`. |
| `lb_fused_threads`, `lb_total_threads`, `lb_client_threads`, `lb_owner_threads` | Fused threads (equal to the total), threads serving clients, and distinct threads owning shards. |
| `lb_fused_busy_frac` | Busy time divided by busy plus idle time, summed over the fused threads. |
| `lb_fused_ns_per_op` | Busy nanoseconds per unit of completed loop work (parsed and dispatched, executed, or sent). |
| `lb_fused_avg_depth` | Mean sampled depth of the threads' inbound queues, in entries. |
| `lb_fused_full_events` | Pushes refused because the destination queue was full (backpressure). |
| `lb_fused_masked_lane_high_water`, `lb_fused_masked_lane_full_events`, `lb_fused_masked_arena_occupancy_at_lane_full` | Task-inbox diagnostics: the highest lane fill, the times a lane was full, and the mean fraction of the inbox arena in use at those times. |
| `lb_fused_queue_delay_samples`, `lb_fused_queue_delay_ewma_us` | Sampled queueing delays of tasks and their moving average in microseconds, weighted by each thread's sample count. |
| `lb_fused_oldest_age_samples`, `lb_fused_oldest_age_min_us`, `lb_fused_oldest_age_max_us`, `lb_fused_oldest_age_ewma_us` | Samples of the age of each thread's oldest waiting item, taken at the 100 µs signal beat: count, minimum, maximum and moving average. |
| `lb_fused_occupancy_min`, `lb_fused_occupancy_max` | Lowest and highest per-thread occupancy: a moving average (weight 0.25 per interval) of busy time over busy plus idle time between the balancer's signal folds. |
| `lb_foreign_op_frac` | Fraction of shard operations executed by a thread outside the shard's home L3 domain. |
| `tomokv_keylb_enabled`, `tomokv_clientlb_enabled` | `1` when key balancing (`key-lb`) or client migration (`client-lb`) is on. |
| `tomokv_keylb_stage` | Current balancer stage: `0` idle, `1` executor drain, `2` client drain, `3` client moving, `4` IO drain, `5` plan ready. |
| `tomokv_keylb_ticks` | Balancer planning ticks. |
| `tomokv_keylb_bucket_moves`, `tomokv_keylb_bucket_cross_domain_moves` | Shard moves, and those between L3 domains. |
| `tomokv_clientlb_moves`, `tomokv_clientlb_cross_domain_moves` | Client migrations, and those between L3 domains. |
| `tomokv_keylb_hysteresis_refused` | Key or client balancing decisions not admitted because the imbalance had not stayed above the trigger band long enough (or the damping rule did not admit a plan). |
| `tomokv_keylb_cooldown_refused` | Searches that found no move because the candidates were in their cooldown after a recent move. |
| `tomokv_keylb_transition_refused` | Plans or moves given up because another transition, a snapshot, loading or a configuration change was in progress, or because a shard drain was refused or timed out. Includes shard moves deferred when any worker reports held commands with `reorder 1`. |
| `tomokv_keylb_capacity_refused` | Plans or shard moves refused for lack of memory or shard capacity at the destination. |
| `tomokv_keylb_hot_bucket_refused` | Ticks where one hot shard dominated the imbalance, which moving whole shards cannot fix. |
| `tomokv_keylb_no_candidate` | Ticks or searches that ended without a useful move. |
| `tomokv_keylb_bucket_gathers` | Detailed per-shard evidence collections for admitted plans. |
| `tomokv_keylb_bucket_weight_spread_current`, `_before`, `_after`; `tomokv_keylb_bucket_bytes_spread_current`, `_before`, `_after` | Difference between the most and least loaded executor in demand weight and in stored bytes: at the last tick, and before and after the last shard plan started. |
| `tomokv_clientlb_weight_spread_current`, `_before`, `_after` | The same spread for client demand across client-serving threads, at the last tick and around the last client plan. |
| `tomokv_clientlb_refused` | Client migrations given up during their drain (refused or timed out). |
| `tomokv_lbstall_pass_limit`, `_pipeline`, `_protocol`, `_deferred_output`, `_client_state`, `_executor`, `_invalid_client`, `_destination` | Balancer moves refused during their drain, by reason: the drain exceeded its pass limit; the connection was held by a pipeline batch; its reply, borrow or protocol state was busy; it had a deferred out-of-band frame; it had transient CLIENT, MONITOR, TRACKING or TLS state; it had an unfinished executor completion; it was invalid; or the destination had not acknowledged. |
| `tomokv_lbstall_shard_timeouts`, `tomokv_lbstall_shard_timeout_ns_max`, `tomokv_lbstall_pending_ns_max` | Shard drains that timed out, the longest such drain, and the longest time a refused or timed-out move had been pending, in nanoseconds. |
| `tomokv_lbstall_parked_passes`, `tomokv_lbstall_parked_bytes_max`, `tomokv_lbstall_parked_ns_max` | Counted only in a build with the stall debug option (zero otherwise): passes in which a migrating connection's input was parked, the largest parked input in bytes, and the longest park in nanoseconds. |
| `tomokv_lbstall_debug` | `1` only in a build with the stall debug option. |
