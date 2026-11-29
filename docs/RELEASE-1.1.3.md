# TomoKV 1.1.3

These notes describe TomoKV 1.1.3 (`1.1.3-cpp`) as released. It changes how the
io_uring network engine receives requests. Everything else is as described in
the [1.1.2 release notes](RELEASE-1.1.2.md), the
[1.1.1 release notes](RELEASE-1.1.1.md) and the [1.1 release notes](RELEASE-1.1.md).

## What changes for a user

| Area | 1.1.3 behavior | 1.1.2 behavior |
| --- | --- | --- |
| Receiving requests with `net-io uring` (the default) | Each plain TCP connection keeps one multishot receive armed for its lifetime. The kernel places incoming bytes in a per-thread ring of provided buffers (512 buffers of 4 KiB per IO thread) and the server copies them into the connection's buffer. A connection whose receives carry 2 KiB or more (deep pipelines of writes, large values) switches to a receive straight into its own buffer, as in 1.1.2, and returns to multishot after four small receives in a row. | One single-shot receive per connection, re-armed after every completion. |
| Kernels without multishot receive or provided buffer rings | Detected at boot: the IO threads keep the 1.1.2 receive path and log one warning. | — |
| TLS and unix-socket connections, `net-io epoll` | Unchanged. | — |
| Memory | 2 MiB of receive buffers per IO thread. | — |
| Options | No new options. | — |
| Counters | INFO `stats` adds `net_io_recv_multishot_*` and `net_io_recv_adaptive_*` totals and per-thread rows; the shutdown report adds the same per thread. | — |
| Version | INFO `tomokv_version`, `--version` and the LOLWUT footer report `1.1.3-cpp`. `redis_version` is unchanged. | — |

Why: with a single-shot receive, a closed-loop client's next request has
usually not arrived when the receive is re-armed, so io_uring tries it, gets
`EAGAIN`, arms an internal poll and runs the receive again from task work when
the request arrives. That made the io_uring engine slower than the epoll engine
at shallow pipelines although it needs about 40 times fewer system calls. A
multishot receive stays armed, so a request costs one completion.

## Measurements

Measured on the reference machine (AMD EPYC 9754, 128 cores) with the
whole-pipeline load generator: 1,024 connections, 256-byte values, fused mode
unless stated, closed loop; one run per cell, the 1.1.2 binary and the 1.1.3
configuration measured back to back. Million requests per second. The 1.1.3
column was measured on a development build that selected the same receive
behavior through test options (since removed); the release build hard-codes it.

**Over the network** (25 GbE between two network namespaces):

| Cell | 1.1.2 | 1.1.3 | Change |
| --- | --- | --- | --- |
| GET, pipeline 1, 8 server cores | 1.40 | 1.58 | +13.3% |
| SET, pipeline 1, 8 server cores | 1.34 | 1.53 | +14.1% |
| GET, pipeline 32, 8 server cores | 6.44 | 6.61 | +2.7% |
| SET, pipeline 16, 8 server cores | 6.07 | 6.05 | -0.4% |
| GET, pipeline 1, 32 server cores | 3.14 | 3.58 | +14.0% |
| GET, pipeline 4, 32 server cores | 8.70 | 9.34 | +7.3% |
| GET:SET 1:1, pipeline 16, 32 server cores | 12.83 | 12.79 | -0.4% |
| GET, pipeline 1, 8 server cores, `net-io epoll` (unchanged path) | 1.47 | 1.47 | -0.4% |

**Over loopback** (32 server cores):

| Cell | 1.1.2 | 1.1.3 | Change |
| --- | --- | --- | --- |
| GET, pipeline 1 | 3.50 | 3.62 | +3.2% |
| GET, pipeline 16 | 15.28 | 15.66 | +2.5% |
| GET, pipeline 32 | 15.18 | 15.52 | +2.3% |
| SET, pipeline 16 | 15.51 | 15.74 | +1.5% |
| SET, pipeline 32 | 15.64 | 15.71 | +0.4% |
| GET:SET 1:1, pipeline 1 | 3.55 | 3.66 | +3.1% |
| GET:SET 1:1, pipeline 32 | 15.84 | 15.92 | +0.5% |
| GET, pipeline 32, `read-local 1` | 24.55 | 24.59 | +0.1% |
| GET:SET 1:1, pipeline 32, split mode 18:14 | 15.88 | 16.04 | +1.0% |

Kernel instructions per request fall by 9 to 11% at pipeline 1 (GET over the
network, 8 cores: 22,009 to 19,767). Differences under about 2% are within
run-to-run noise. A multishot receive in every connection, without the switch
back to direct receives, lost 10% on SET at pipeline 32 over loopback (the extra
copy out of the buffer ring); the switch for receives of 2 KiB or more removes
that loss. Four other io_uring features were measured and left out because none
gained more than about 1%: huge pages for the buffer ring, incremental buffer
consumption, registered files for connections and NAPI busy polling.

## Unchanged

Commands, replies, persistence files, defaults and every setting are as in
1.1.2. The [known limitations of 1.1.2](RELEASE-1.1.2.md#known-limitations)
still apply.
