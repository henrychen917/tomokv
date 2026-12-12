# Known issue: CLIENT PAUSE in split mode with epoll

An intermittent race can let a command on another connection run after
`CLIENT PAUSE` has replied `OK`, during the requested pause interval. It was
observed with split mode (`thread-mode 2s`) and the epoll network engine
(`net-io epoll`), including `PAUSE WRITE` and `PAUSE ALL`. Reproductions also
failed on 1.1.4; this predates 1.1.5 and remains unresolved in 1.1.6.

The observed test sends `CLIENT PAUSE 180` on one connection, waits for `OK`,
then sends a command on another connection and checks that it does not reply
within 35 ms. On 30 November 2026, split-epoll release checks failed in both
single- and multi-database configurations. At eight-core split geometry
(6 IO threads and 2 executors), a separate three-run reproduction failed once
on 1.1.4 and once on 1.1.5. These observations do not establish a failure rate
for other workloads or prove that other configurations are immune.

The suspected cause is a per-pass pause-state snapshot combined with epoll's
late-in-pass socket receive: input arriving after another IO thread sets the
pause can be parsed using an earlier snapshot. This diagnosis has not been
proven by a targeted test. No fix or stronger pause guarantee is included in
1.1.6. Since 1.2, split mode exists only in the `tomokv-split` test executable.
