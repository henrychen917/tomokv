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
| FLIPCTL | No | Controller report |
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

## Fields added or clarified for 1.1

Names ending in N below use a decimal shard/thread index; the source format
spelling `%u` in the tables denotes that index. Unless a row says gauge,
maximum, constant or text, a counter is cumulative since process start and
is not reset by CONFIG RESETSTAT. Owner snapshots can lag and fields do not
form one consistent global snapshot. A counter proves that a path was visited,
not that its operation completed successfully or improved performance.

`net_io` and `multiplexing_api` report the effective backend, while CONFIG GET
net-io retains the requested backend. `reorder_retired=1` in split mode marks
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
| `script_front_runs` | counter | Lua bodies run on their connection IO thread by the split-mode front-RUN path. |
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
| `split_drains_bounded` | counter | Split executor drain passes stopped at their task budget. Ordinary drains default to 128 tasks per producer; execution batches and snapshot drains keep separate bounds. |
| `split_drain_max_tasks` | maximum | Largest split executor task-drain pass observed, max across workers. |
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
| `net_io_recv_multishot_threads` | count | Physical threads whose IO loop registered its provided-buffer ring (io_uring engine and the boot probe passed; in 2s every thread provisions a dormant IO loop). 0 means every plain TCP connection uses single-shot recv (epoll engine, or the kernel or ring registration refused multishot) and every `net_io_recv_*` field below stays 0. See [receive policy](configuration.md#receive-ring), automatic by default in 1.1.5. |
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
| `ex_chain_prefetch_batches`, `ex_chain_prefetch_tasks` | counters | Split FIFO batches with key/table prefetch / eligible tasks swept. |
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
