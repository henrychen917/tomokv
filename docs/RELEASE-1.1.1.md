# TomoKV 1.1.1

These notes describe TomoKV 1.1.1 (`1.1.1-cpp`) as released. It changes how new
connections are placed on IO threads and fixes one FLIP defect. Everything else
is as described in the [1.1 release notes](RELEASE-1.1.md).

## What changes for a user

| Area | 1.1.1 behavior | Option for 1.1 behavior |
| --- | --- | --- |
| Connection placement | On by default (`accept-balance 1`). Each IO thread still accepts on its own SO_REUSEPORT listener, but a new plain TCP connection is handed to the IO thread with the fewest connections, instead of staying where the kernel's flow hash put it. Handoffs not yet adopted count toward a thread's load. Existing connections are never moved by this setting; the client balancer is unchanged. | `accept-balance 0` restores the kernel's spread exactly. The setting is boot-only: set it on the command line or in the configuration file and restart. |
| AF_UNIX connections | Placed on the least-loaded IO thread instead of round-robin from the listener's owner. | `accept-balance 0` restores round-robin. |
| TLS connections | Unchanged: a TLS connection stays on the thread whose listener accepted it. | — |
| Simultaneous connects | Placement is approximate. The spread is exact only when each connection is adopted before the next one arrives; a burst of concurrent connects on several threads can leave a difference of a few connections. | — |
| Visibility | A handed-off connection appears in CLIENT LIST and `connected_clients` once its thread has adopted it; `total_connections_received` counts it at accept. maxclients, protected mode and AUTH are still decided on the accepting thread. DEBUG LBSIGNALS ends each thread row with `accept_inflight=<n>`, the handoffs reserved for that thread (always 0 with `accept-balance 0`). | — |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.1.1-cpp`. `redis_version` is unchanged. | — |

Why: with the kernel's hash, a fixed set of connections could leave one IO
thread with several more connections than another, and at high load that
thread's latency dominated the server's. The full option grammar is in
[configuration.md](configuration.md#connection-balancing-in-111).

## Fixed in 1.1.1

- A FLIP that ran while connections were being accepted could refuse with
  `ERR FLIP connection ownership count is not conserved`. The FLIP now waits for
  connection handoffs in flight before it plans the new ownership.

## Unchanged

Commands, replies, persistence files, the other defaults and every other
setting are as in 1.1. The [known limitations of 1.1](RELEASE-1.1.md#known-limitations)
still apply.

## Measurements

Measured on the reference machine on 21 November 2026, with connection
balancing on and off (reorder scheduling on and off in both groups):

| Workload | With balancing | Without |
| --- | --- | --- |
| Reorder latency workload at 90% load, connections placed as they arrive: 60-second windows with a GET p99 above 3 ms | 0 of 48 | 7 of 60 |
| The same, on a deliberately uneven connection draw | 0 of 8 | 11 of 16 |

Closed-loop throughput was level at pipeline 1 and 1 to 4% higher on pipelined
cells in loopback spot checks.

## Upgrade notes

1. 1.1.1 reads the same snapshot/AOF files and configuration as 1.1; replace the
   binary and restart. The upgrade notes of [1.1](RELEASE-1.1.md#upgrade-notes)
   still apply when coming from v1.0.
2. To keep 1.1's placement, add `accept-balance 0` to the configuration file or
   start with `--accept-balance 0`. CONFIG SET cannot change the setting.
3. A client or test that reconnects until it lands on a particular IO thread
   (checked with DEBUG IO-THREAD) may never get there with balancing on, because
   a new connection goes to the least-loaded thread. Run such setups with
   `accept-balance 0`.
4. Tools that read DEBUG LBSIGNALS thread rows see one more field,
   `accept_inflight=<n>`, at the end of each row.
