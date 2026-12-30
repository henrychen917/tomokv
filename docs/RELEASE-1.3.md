# TomoKV 1.3

**We recommend upgrading from 1.2.1** because concurrent commands could stall or lose a write, and a save or a restart after power loss could leave data missing or inconsistent.

## What changes for users

- Pipelined writes to several keys can make progress even when many clients
  want the same keys. A multi-key pop chooses the first eligible key and its
  result at one instant. This includes a pop that had to wait.
- An idle server with no work or deadlines sleeps without periodic wakeups.
  Expiry, timeouts and scheduled saves still run when due. Long reads and
  large replies take turns with work for other clients.
- With `--reorder 1`, short commands can pass an independent long read with
  local reads off or with a mix of GETs and SETs under `--read-local 1`,
  where GETs alone never have to wait behind the long read.
- With `--reorder 1`, the server also decides how much time each side gets
  while both wait. It tries shares in turn and keeps the one at which short
  commands gain more, in percent, than long reads lose. Beside BITCOUNT of
  64 KB on other connections it gives GETs about twice the time of the long
  reads. Where nothing is gained, both get the same time. Reads of a few
  microseconds, such as an LRANGE of 100 elements, stay with the short commands
  where setting them aside would slow those down. The server tries that as well.
  [`reorder_time_share`](info.md) shows the share.
- `client-lb` is on by default. A worker that lastingly has more to do than
  the others gives away connections as well as shards. This helps where one
  very popular key keeps its worker busy, because that shard cannot leave.
  Over a network card a connection stays with the worker on whose core its
  packets arrive until that worker has more than twice the work of another.
- LRU tracks the order of use as the rate of turnover changes. The live
  [`embed-max`](configuration.md#object-encoding-and-string-layout) setting
  controls how many bytes of a string can share its key's allocation
  (default 1,024, zero disables it).
- A small memory limit can reduce the number of workers. If a CPU quota
  or memory budget leaves eligible CPUs unused, the kernel schedules
  workers across the allowed CPU mask.
- The two releases can read each other's native snapshots and append-only
  files. See [upgrade and rollback](#upgrade-and-rollback) before switching.

## Measurements

30 December 2026, one quiet machine with an AMD EPYC 9754 (128 cores). 1.2.1 and 1.3 ran by turns, each with its
defaults. Rates are completed commands.

**Over the network**: the server and its clients on one host, each behind a port of its own of a 25 Gbit/s network
card, 4 million keys, values of 256 bytes, closed loop, 1.2.1 and 1.3 by turns, two rounds each. Rates in thousand commands a second,
latencies 1.2.1 → 1.3. Above about 11 million GET a second the network card is the limit, not the server.

8 cores, 1,024 connections

| Load | Depth | 1.2.1 | 1.3 | Change | p50 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GET | 1 | 1,711k | 1,804k | +5% | 0.59 → 0.56 | 1.03 → 0.99 |
| SET | 1 | 1,663k | 1,775k | +7% | 0.60 → 0.56 | 1.05 → 1.00 |
| GET | 32 | 6,547k | 7,494k | +14% | 5.23 → 4.33 | 8.32 → 5.28 |
| SET | 32 | 7,371k | 7,551k | +2% | 4.80 → 4.32 | 6.37 → 4.93 |
| GET and SET 9:1 | 8 | 4,829k | 5,430k | +12% | 1.61 → 1.51 | 2.36 → 2.04 |
| MGET and MSET 1:1, 8 keys | 1 | 454k | 527k | +16% | 2.37 → 1.94 | 5.41 → 2.36 |
| MGET and MSET 1:1, 8 keys | 8 | 502k | 661k | +32% | 16.19 → 12.73 | 19.97 → 14.88 |
| MGET and MSET 9:1, 8 keys | 8 | 487k | 903k | +85% | 16.83 → 8.26 | 21.31 → 17.28 |
| GET and SET 9:1, strict order | 32 | 5,878k | 6,132k | +4% | 5.84 → 5.29 | 9.47 → 6.17 |
| GET, local reads and reordering | 32 | 7,667k | 7,807k | +2% | 4.27 → 4.22 | 6.77 → 4.97 |
| GET, 1 KB values | 8 | 2,695k | 2,807k | +4% | 2.93 → 2.83 | 4.48 → 4.85 |
| MGET and MSET 1:1, 8 keys of 1 KB | 8 | 296k | 465k | +57% | 27.33 → 17.98 | 34.56 → 21.82 |
| HGETALL, 10 fields | 8 | 1,073k | 1,075k | 0% | 7.49 → 7.38 | 13.38 → 15.01 |
| MSET, 8 keys | 1 | 456k | 529k | +16% | 2.13 → 1.95 | 3.61 → 2.24 |
| Transaction of 3 commands | 5 | 1,595k | 1,478k | −7% | 3.15 → 3.40 | 5.55 → 6.75 |
| Transaction of 3 commands | 20 | 1,574k | 1,542k | −2% | 12.86 → 12.51 | 19.07 → 25.79 |
| EVAL with one GET | 16 | 2,329k | 2,273k | −2% | 7.12 → 7.07 | 11.81 → 8.93 |
| GET, epoll | 32 | 6,012k | 7,314k | +22% | 5.46 → 4.42 | 8.73 → 5.65 |

16 cores, 1,280 connections

| Load | Depth | 1.2.1 | 1.3 | Change | p50 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GET | 1 | 3,119k | 3,087k | −1% | 0.32 → 0.33 | 2.57 → 2.39 |
| SET | 1 | 3,058k | 3,104k | +2% | 0.34 → 0.33 | 2.24 → 2.23 |
| GET | 32 | 10,268k | 10,981k | +7% | 3.86 → 3.64 | 6.94 → 5.58 |
| SET | 32 | 10,066k | 10,061k | 0% | 3.19 → 1.97 | 29.76 → 35.33 |
| GET and SET 9:1 | 8 | 8,380k | 9,485k | +13% | 1.16 → 1.03 | 1.94 → 1.76 |
| MGET and MSET 1:1, 8 keys | 1 | 639k | 812k | +27% | 2.00 → 1.58 | 4.62 → 2.27 |
| MGET and MSET 1:1, 8 keys | 8 | 673k | 1,006k | +49% | 14.94 → 10.18 | 18.81 → 13.47 |
| MGET and MSET 9:1, 8 keys | 8 | 660k | 1,172k | +78% | 15.17 → 7.62 | 21.18 → 17.34 |
| GET and SET 9:1, strict order | 32 | 9,094k | 9,991k | +10% | 4.37 → 3.97 | 8.08 → 6.09 |
| GET, local reads and reordering | 32 | 11,001k | 11,012k | 0% | 3.59 → 3.70 | 6.94 → 6.24 |

32 cores, 1,280 connections

| Load | Depth | 1.2.1 | 1.3 | Change | p50 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GET | 1 | 3,727k | 3,714k | 0% | 0.33 → 0.33 | 0.56 → 0.57 |
| SET | 1 | 3,842k | 3,851k | 0% | 0.32 → 0.32 | 0.56 → 0.56 |
| GET | 32 | 11,004k | 11,024k | 0% | 3.67 → 3.65 | 5.84 → 5.76 |
| SET | 32 | 10,059k | 10,063k | 0% | 3.48 → 2.09 | 17.66 → 21.44 |
| GET and SET 9:1 | 8 | 11,901k | 11,947k | 0% | 0.81 → 0.82 | 1.98 → 1.89 |
| MGET and MSET 1:1, 8 keys | 1 | 1,089k | 1,157k | +6% | 0.98 → 1.02 | 2.77 → 2.41 |
| MGET and MSET 1:1, 8 keys | 8 | 1,131k | 1,434k | +27% | 9.02 → 7.17 | 12.83 → 9.98 |
| MGET and MSET 9:1, 8 keys | 8 | 1,116k | 1,430k | +28% | 9.02 → 6.40 | 13.63 → 15.23 |
| GET and SET 9:1, strict order | 32 | 12,156k | 12,195k | 0% | 3.29 → 3.30 | 5.70 → 5.15 |
| GET, local reads and reordering | 32 | 11,041k | 11,035k | 0% | 3.61 → 3.66 | 5.86 → 5.82 |

64 cores, 1,536 connections

| Load | Depth | 1.2.1 | 1.3 | Change | p50 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GET | 1 | 4,411k | 4,394k | 0% | 0.30 → 0.30 | 2.02 → 2.13 |
| SET | 1 | 4,534k | 4,541k | 0% | 0.29 → 0.29 | 1.57 → 1.32 |
| GET | 32 | 11,029k | 11,051k | 0% | 4.42 → 4.43 | 7.42 → 6.99 |
| SET | 32 | 10,063k | 10,069k | 0% | 1.22 → 2.70 | 31.55 → 24.00 |
| GET and SET 9:1 | 8 | 11,875k | 11,954k | +1% | 0.91 → 0.95 | 2.86 → 2.48 |
| MGET and MSET 1:1, 8 keys | 1 | 1,225k | 1,155k | −6% | 1.03 → 1.24 | 3.69 → 3.05 |
| MGET and MSET 1:1, 8 keys | 8 | 1,259k | 1,425k | +13% | 8.45 → 8.64 | 20.73 → 12.96 |
| MGET and MSET 9:1, 8 keys | 8 | 1,350k | 1,355k | 0% | 8.57 → 8.48 | 17.34 → 20.93 |
| GET and SET 9:1, strict order | 32 | 12,078k | 12,203k | +1% | 3.74 → 3.93 | 8.99 → 7.04 |
| GET, local reads and reordering | 32 | 11,045k | 11,040k | 0% | 4.38 → 4.42 | 7.09 → 6.67 |

p99 is more than 10% lower in 26 of these 48 rows and more than 10% higher in seven.

**Even and skewed keys**, over loopback: eight workers on four cores, 160 connections, 200,000 keys, strings of 256 bytes, hashes
and sorted sets of ten elements. The table shows how much faster 1.3 is than 1.2.1 with 1 / 16 / 32 commands in flight on each
connection. Each number is the mean of two or three rounds.

| Commands | Even keys | Zipf 0.99 | Zipf 1.2 |
|---|---|---|---|
| GET | +2 / +6 / +22 % | −2 / +5 / +14 % | −1 / −1 / +5 % |
| SET | −1 / +33 / +14 % | −2 / +25 / +15 % | −2 / +25 / +17 % |
| GET and SET, 9:1 | ±0 / +26 / +27 % | ±0 / +21 / +20 % | −3 / +9 / +10 % |
| MGET of eight keys | +13 / +42 / +61 % | +6 / +34 / +58 % | +2 / +17 / +51 % |
| MSET of eight keys | +16 / +121 / +124 % | +12 / +3,308 / +2,239 % | ±0 / +3,180 / +2,227 % |
| MSET and MGET of eight keys, 1:1 | +15 / +47 / +41 % | −5 / −2 / +6 % | −9 / +4 / +7 % |
| EXEC of SET, GET, INCR | −2 / ±0 / +5 % | −3 / −2 / +2 % | +4 / −4 / −7 % |
| HSET, HGETALL of ten fields | +2 / +74 / +31 % | ±0 / +30 / +29 % | −2 / +24 / +17 % |
| HGET | −1 / +18 / +17 % | −5 / +16 / +4 % | −2 / +3 / −8 % |
| ZINCRBY, ZRANGE of ten | +7 / +65 / +57 % | +4 / +42 / +36 % | −2 / +26 / +16 % |

The slower cells of this table, measured again for 12 seconds in three rounds:

| Commands | Keys | In flight | 1.2.1 | 1.3 | Change | p50 ms | p99 ms |
|---|---|---:|---:|---:|---:|---:|---:|
| MSET and MGET of eight keys, 1:1 | Zipf 1.2 | 1 | 250k | 231k | −8% | 0.53 → 0.70 | 3.60 → 1.36 |
| HGET | Zipf 1.2 | 32 | 8,454k | 8,057k | −5% | 0.54 → 0.60 | 1.60 → 1.20 |
| EXEC of SET, GET, INCR | Zipf 1.2 | 32 | 560k | 536k | −4% | 9.24 → 9.71 | 12.27 → 12.33 |
| HGET | Zipf 0.99 | 1 | 806k | 795k | −1% | 0.20 → 0.21 | 0.40 → 0.35 |
| MSET and MGET of eight keys, 1:1 | Zipf 0.99 | 1 | 363k | 370k | +2% | 0.36 → 0.43 | 1.12 → 0.72 |

In these runs two workers share a core. With a core of its own for each worker the load of the first row is 19% faster than
with 1.2.1 (356k → 423k, p99 2.3 → 0.5 ms). HGET costs the server's own code as much as before, but the kernel 18% more per
command, and the 32 replies of a pipeline leave in slightly more pieces (30.4 replies per send).

**Short commands beside long reads**, over loopback: 128 connections send GET of 256 bytes and 128 others BITCOUNT of
64 KB, both with 16 in flight. Two rounds, million commands a second, `--reorder 0` → `--reorder 1`:

| Workers | GET | p99 ms | BITCOUNT | p99 ms |
|---:|---:|---:|---:|---:|
| 8 | 0.33 → 1.64 | 9.7 → 2.7 | 0.59 → 0.38 | 6.2 → 12.0 |
| 16 | 0.38 → 2.99 | 9.2 → 2.2 | 0.59 → 0.43 | 6.9 → 13.5 |
| 32 | 1.74 → 3.31 | 2.8 → 1.2 | 0.80 → 0.68 | 7.6 → 9.3 |

**Every command by itself**, over loopback, eight workers: 319 forms of commands with 16 connections and one command in flight.
176 forms are more than 10% faster and nine more than 10% slower. Five of the nine are SCAN and ZSCAN. Their COUNT now
counts keys or members, not slots of a table, so a call does and returns more, and a whole walk takes fewer calls and less time:

| Whole walk by one client | 1.2.1 | 1.3 |
|---|---:|---:|
| SCAN over 1,000,000 keys, COUNT 10 | 209,728 calls, 6.2 s | 97,708 calls, 3.4 s |
| COUNT 100 | 20,992 calls, 1.73 s | 10,011 calls, 1.42 s |
| COUNT 1000 | 2,112 calls, 1.32 s | 1,024 calls, 1.20 s |
| ZSCAN over 200,000 members, COUNT 100 | 7,711 calls, 0.68 s | 1,997 calls, 0.49 s |

When both versions return the same number of keys per call, they are equally fast, with 16 clients and with 128.

Two of the nine are a push by turns with a blocking pop: RPUSH with BRPOP, and ZADD with BZMPOP. Both choose their key at
random, so keys run empty, and a pop then waits for up to its second. That rate counts empty keys: it falls in both versions
as soon as some are empty. On lists of 5,000 and sorted sets of 3,000 elements, which never run empty, the four pairs with
BLPOP, BRPOP, BLMPOP and BZMPOP are 10% to 15% faster with 16 connections and as fast as before with 128. BLMOVE and BRPOPLPUSH
complete more than 20 times as many moves in such lists.

The last two are BITPOS of a long string and ACL LIST, both −11%. Measured again by themselves, BITPOS is as fast as before and
ACL LIST 7% slower, as much as two starts of 1.2.1 differ.

With values of hundreds of kilobytes seven of 23 commands are faster by 25% to 320%, and none is slower.

**Memory and the append-only file**, over loopback, eight workers:

| | 1.2.1 | 1.3 |
|---|---:|---:|
| Memory per key, strings of 16 / 64 / 256 / 1,024 bytes | 44 / 92 / 332 / 1,292 bytes | the same |
| Memory per key, hashes of five fields of 16 bytes | 204 bytes | the same |
| MSET of eight keys, 1,024 connections, 8 in flight | 58k/s, p99 1,696 ms | 940k/s, p99 13 ms |
| SET, 256 connections, 16 in flight, `appendfsync everysec` | 1,834k/s, p99 8.8 ms | 3,655k/s, p99 3.6 ms |
| SET, 256 connections, 16 in flight, `appendfsync always`, two rounds | 585k and 648k/s, p99 82 and 84 ms | 1,317k and 1,176k/s, p99 33 and 34 ms |
| The same without automatic rewrites of the log | 876k and 844k/s, p99 36 and 38 ms | 1,468k and 1,476k/s, p99 33 and 32 ms |
| SET, 256 connections, 1 in flight, `appendfsync always` | 188k/s, p99 13 ms | 319k/s, p99 11 ms |

### Slower than 1.2.1

What we found slower by 2.5% or more, beside the skewed keys over loopback above:

| Load | Change | Where the time goes |
|---|---:|---|
| Transaction of three commands, one at a time on each of 1,024 connections, 8 cores | −7%, p99 5.6 → 6.8 ms | The server's own code runs 12% more instructions per command. The largest part looks up keys that transactions under way have written: 2% of its time in 1.2.1, 7% now. With four transactions in flight the rate is 2% lower and p99 19 → 26 ms. |
| MGET and MSET of eight keys 1:1, one at a time, 64 cores | −6%, p99 3.7 → 3.1 ms | With 64 workers a turn finds little work, and its fixed costs weigh more: gathering the work of other workers, fetching keys ahead, removing old versions. |
| GET and SET 1:1 on very popular keys (Zipf 1.2), 16 in flight, 16 cores | −8%, p99 5.3 → 2.9 ms | The worker that holds the most popular key is the limit. It now serves its own connections as often as other workers serve theirs, and that takes time from its keys. Over loopback it gives connections away within some seconds, and 1.3 is 6% faster there (10% with GET and SET 9:1). Over a network card they stay on the core where their packets arrive. |
| One command in flight: SET on 32 cores; GET with `--net-io epoll` on 16 cores | −2.5%; −4% | The server's own code runs 26% and 30% more instructions per command. Most of them take turns between connections and gather the work of other workers. |
| One worker, 64 connections: GET; SET, 32 in flight | −3%; −5% | The kernel takes 6% and 11% more time per command. |
| DEL of four keys by turns with MSET of four keys, 128 connections | −12% one at a time, −37% with 16 in flight | DEL of several keys claims them first, so that its reply counts exactly the keys that it has removed. |
| `--reorder 1`, 32 workers, loopback: GET beside BITCOUNT of 64 KB on other connections | −12% GETs, +105% BITCOUNTs | The server looks for the share of the time at which short commands gain more, in percent, than long reads lose. In 1.2.1 the long reads got less. |

With `--atomic 0` MGET and MSET of eight keys 1:1, one at a time on 16 workers, were 6% slower in one test and 2% faster in
another.

## Repairs since 1.2.1

| What users could see | What changed | Regression check |
| --- | --- | --- |
| With default settings, many connections pipelining MSET on several keys could grow memory by about 7 KB per command. The process could gain several GB in seconds. FLUSHALL did not give that memory back. | Completed writes release retained state as readers and workers finish. | Retained memory after pipelined MSET, drain and FLUSHALL |
| **Strict order: the server could stop at an assertion** when a client read a key that another client waited for (LLEN beside BLPOP and a transaction that pushes; XLEN beside a waiting XREADGROUP). | A command that serves a blocked client on its way keeps its own read context. | [Random histories](../tests/history) |
| **A saved file could lack keys that were only read:** the sources of COPY, SUNIONSTORE and the like, when their command ran on one shard beside transactions while BGSAVE was under way (263 of 4,000 in a test with 1.2.1). | A command gives a new version only to the keys that it writes. It no longer copies the values that it reads. | [Sources beside a save](../tests/save_beside_sources.py) |
| **A read could miss what the command before it on the same connection had shown.** `INCRBY k0 1` answered 2, so it had found the value of another client's MSET, and `MGET k0 k1` behind it in the pipeline saw the 2 but not the other half of that MSET (a third of all tries in a test). Behind a COPY, BITOP or script that had read a key, GET could answer an older value or nothing; MGET could show a key whose lifetime had just ended for a PEXPIRE before it. | Every read covers what its connection has made or found of its keys. MGET, EXISTS, TOUCH, PFCOUNT, LCS and KEYS wait for the commands of their own connection that name one of their keys. | [Reads behind their own commands](../tests/own_reads.py), [every order of steps](../tests/v13_owncut_model.py) |
| **MGET, EXISTS, SINTER and other reads of several keys on one shard could find half of a transaction or script,** in the default order. One that had written two of the keys in two steps took effect while the read was on its way, and another command over several keys was still open. | Such a read looks at all its keys at one point that covers every version that has left the shard. | [Every order of the steps](../tests/v13_d8_model.py), [random histories](../tests/history), `exec-half-seen-alone` |
| **Replies that were ready waited for a command behind them**: when an EXEC in the middle of a pipeline had to wait for another client's transaction, everything in front of it stayed in the server, up to 400 ms in a test. | What is ready is sent once the worker of the next command says that it waits. | [Replies in front of a waiting command](../tests/ready_replies.py) |
| **SAVE sent while a rewrite of the append-only file began could stop the server for good.** SAVE that waited for a rewrite beside a FLUSH or long reads held up every transaction, script and MSET for 10 s, and then the rewrite failed. | A command that waits for all workers does the share of its own worker meanwhile. | [All such commands at once](../tests/admin_storm.py) |
| **CONFIG SET of `appendonly`, `port` or `bind` beside another CONFIG command stopped all clients for up to 10 s,** and then failed. | Nobody holds the lock on the settings while it waits for other workers. | [All such commands at once](../tests/admin_storm.py) |
| **The first client that switched CLIENT TRACKING on could keep old values for good:** nearly a third of what it read right after its OK, in a test with writes over two keys under way. | It gets its OK when no write is left that began before all workers reported their changes. | [The first client](../tests/first_tracker.py), [every order of the steps](../tests/first_tracker_model.py) |
| **Messages of one connection could reach a subscriber in another order,** and so could the keyspace events of one key, when CLIENT KILL or ACL DELUSER closed other subscribers at that moment (up to 3% of the messages in a test that does so all the time). | A worker finishes the older messages first. | [Order while others are closed](../tests/message_order.py) |
| BGSAVE could wait for ever, and with it every write over several keys, when a command of the same worker had ended early: a LMPOP of empty lists, a RENAME of nothing. | Whoever ends a command ends its read point there, whichever way it ends. | [Saves beside early ends](../tests/save_beside_ends.py) |
| **LMPOP, ZMPOP, BLPOP, BRPOP, BLMPOP, BZPOPMIN, BZPOPMAX and BZMPOP could take from a later key although an earlier one had an element by then,** beside a COPY, a transaction, a script or another write that filled it, when the keys live on different workers. A client that waited could get any of several keys that were filled together. | What such a command finds empty stays empty until it has popped, and a client that waits is served from a later key only if no worker of an earlier one owes it a look: the answer is right for one instant, as in Redis. Waiting clients are served as fast as before, a pop whose first key is full a little faster. | [Every order of the steps](../tests/v13_pop_model.py), [no element lost or popped twice](../tests/pop_count.py), [swaps under waiting clients](../tests/v13_waiters_live.py), [random histories](../tests/history), `pops-*` |
| **Two transactions that watched the same key could both run,** although the first had changed the key: by RENAME, COPY, SMOVE, LMOVE, BITOP, PFMERGE, a STORE command or a script over keys of two workers, while the second one checked its key in the very moment of the decision. The first update was then lost. | One word decides a transaction with all its commands. Whoever finds it over finds everything decided that it has written, and its own watched key changed. | [Transactions sent into the moment of a decision](../tests/watch_decided.py), [random histories](../tests/history) |
| A transaction could run although a key that it watched had ended. The WATCH had come while a command over several keys was being taken back that had been refused in the middle, for example at the memory limit. It noted the lifetime of the value that went. | WATCH notes the lifetime of the key as it is decided. | [Unit test](../tests/atomic_survivors_unit.cc) |
| With strict order, a connection that wrote a key and read it together with others in one command (MGET, EXISTS, SINTER, PFCOUNT, XREAD, a transaction or script that only reads) could find half of another client's command: at the key it had written with that command, at the others without. | A read hands in only what everybody can see. What a connection finds of its own beyond that is waited for first. | [A read behind a write of its own](../tests/strict_seen.py), [random histories](../tests/history), `strict-own-write-over-script` |
| With strict order, MGET, EXISTS or TOUCH over keys on two workers could show the later of two commands without the earlier one. An MSET over several keys of one shard took its place before an MSET of another client that was not over yet. For a moment others could know of that place, but not that these keys were about to change. | A worker marks the keys as changed before it takes the place. | [A command that goes before an open one](../tests/units_live.py) |
| With strict order, a client that sent COPY, BITOP, PFMERGE or a STORE command and, without waiting for the answer, a read of the source could get an older value of the source than the one just copied. | A connection remembers at which point such a command has found its keys, and its next read of them looks there at least. The default order did this already. | [Every such command before every read](../tests/strict_seen.py), [every order of the steps](../tests/strict_seen_model.py), [random histories](../tests/history), `strict-copy-then-read` |
| With strict order, a transaction that only reads and has KEYS could show two moments. KEYS did not name a key whose time was up, somebody set it again, and the next command of the transaction found it. | Such a key comes when it is set again, and it goes when its time is up. A reader asks about both before it answers. | [Random histories](../tests/history) |
| With strict order, SCAN with TYPE, OBJECT and MEMORY USAGE in a transaction that only reads could show a key as it was at another moment than the rest of the transaction did. | Their looks at a key are noted like those of every other command, and checked before the answer. | [One moment](../tests/strict_seen.py) |
| **A command that waits with a time limit (BLPOP, BRPOP, BLMOVE, BRPOPLPUSH, BLMPOP, BZPOPMIN, BZPOPMAX, BZMPOP, XREAD, XREADGROUP) could answer nil although an element for it was there:** behind a client in front of it whose own move was still under way, or while SWAPDB had just brought the element. The element was not lost. | nil says that nothing was there for this client after its time was over. When the time ends, the worker of its keys looks first. If several workers have them, the command looks once more at all of them at one instant, and takes what it finds. | [The end of a wait](../tests/wait_end.py), [random histories](../tests/history) |
| XREAD BLOCK that names a stream twice waited at the later of the two positions only. It answered nil although an entry was there for the earlier one. | The position that is reached first counts, as in Redis. | [The end of a wait](../tests/wait_end.py) |
| **With strict order, XREAD BLOCK of several streams from their ends (`$`) took each end at a moment of its own.** When another client added to both streams in one transaction, again and again, 11% of the answers showed one half of it. | One read finds all ends at one instant, and only then the client is put down. The default order did this already. | [The end of a wait](../tests/wait_end.py) |
| **XREAD BLOCK could show one half of a transaction or a RENAME over its streams,** and entries of one stream that never stood in it together, when a transaction trimmed the stream. | It looks at all its streams at one instant, at its start and after every wake, and takes the end and the content of a stream from one version. | [Random histories](../tests/history), `xread-block-*` |
| A client that waited at a key could take its element between the moment when a COPY or a transaction had read it and that command's decision. | A command that is woken waits for whoever holds its key, like every other write. | [Random histories](../tests/history), `pops-bzmpop` |
| Pipelines of several connections on the same keys could stop for good when three or more parts of one command met on one worker. | Parked parts take turns in a full circle. | [Queue of parked parts](../tests/atomfix6_queue_unit.cc) |
| **BGSAVE beside a transaction that renames a long list to another shard could crash the server.** | Every write of a transaction asks the save whether the old value is in the file, also the second half of a RENAME, and asks for all of its keys again after it has waited. | [Random histories](../tests/history), `save-exec-rename` |
| A script and a transaction could each miss the other's write: with x and y at 0, a script that read y and wrote x and an EXEC that read x and wrote y both answered 0. It needed a script that had not written the last time it ran. | A script that is about to write starts again under claims, like any other that writes. | [Random histories](../tests/history), `skew-script-and-exec` |
| DEL of several keys inside EXEC could answer too low a number while a BGSAVE was under way and the values were long: 2 for four keys. The keys were gone. MSET there sent its `set` events up to 27 times. | A command that has to wait at one of its keys goes on there, and does not begin again. | [Commands in EXEC beside a save](../tests/exec_beside_save.py) |
| `SORT` with `BY` or `GET` could answer with the list of one moment and the values of another: half of an MSET, a script or a transaction that changed several keys on one shard between its steps. | It keeps what it has read on a shard until its last step there, as a transaction that only reads does. Such a write then leaves the old values behind. | [Random histories](../tests/history), programs `sort-get-torn` and `sort-by-torn` |
| A client with CLIENT TRACKING could keep an old reply for good. After two different reads of a key (GET k, then MGET k j) a change between them was taken for older than the last read and not announced. A read that waited for an earlier command of its connection could stay unregistered, also when another client's FLUSHALL or FLUSHDB came meanwhile. In the default order a client could be told too early: a write is acknowledged a moment before other clients can read it, and a client that was told in that moment read the old value again and kept it. | A registration has the age of the oldest reply that the client can still hold, a read counts the invalidations sent since it was dispatched, not since it was parsed, and it registers again if a flush took its registration away while it waited. A client is told of a change once the next read finds it, and a read is registered before the state is chosen that it reads. Keyspace notifications wait for the same moment. | [Every order of steps](../tests/tracking_loss_model.py), [20 kinds of change behind an open commit](../tests/v13_tracking_shown.py), [random histories](../tests/history) with caching clients |
| **A key could come back after it had expired.** One client was told that it is gone, and a transaction of another client that also writes, a script, or a RENAME, COPY, DEL or STORE command, sent a moment before and still waiting, found it alive afterwards: 38 of 80 such units in a test. So did a script with a field of a hash that has a lifetime of its own. | When a unit is decided, no key and no field that it has found alive may have ended since. Else it starts over. | [Lifetimes that end while a unit waits](../tests/history/held.py), [units that start over](../tests/history/startover.py), program `expired-for-one` |
| A lifetime set by a transaction that had to wait was too short. A lock with `PX 1000` from an EXEC that had waited 370 ms for another client's transaction lived for another 630 ms, and one with `PX 300` would have been over at once. | Lifetimes that a transaction sets begin when it runs. | [Units that start over](../tests/history/startover.py) |
| Strict order: a key could expire between two commands of one transaction that also writes. | The transaction's instant is kept in strict order as it was in the default order. | [Random histories](../tests/history) |
| A server started right after a `kill -9` could refuse with "Address already in use". | It waits up to a second for its port. | - |
| With maxmemory and an eviction policy, one very large MSET could abort the server. | A table cannot shrink away slots reserved for an install. | [8,960-key eviction case](../tests/v13_d9_live.py) |
| A read-only transaction could see another client's write halfway through EXEC. | Workers preserve the values needed at the transaction's common read point. | [Concurrent EXEC reads](../tests/v13_execcut_unit.cc) |
| Under sustained load, connections on one worker could starve while others made progress. Long passes left that worker fewer chances to admit requests. With 128 connections pipelining MSETs on 4 workers, those of one worker got a third of the turns of all others in ten of ten runs. | Each worker has its own share of the open writes. Waiting connections get a turn before fresh input. Worker queues cannot refill during a turn. A pass admits the same amount on every worker, so one that has fallen behind catches up. In the same load all connections now get the same number of turns, within 7%. | [Admission walk](../tests/v13_b1_walk.cc) and [worker turns](../tests/v13_s1_native.cc), [many pipelined writes](../tests/v13_x0_unit.cc) |
| Strict order: a client could see a later write without the command that came before it. A script, a transaction, COPY or a STORE command read `k1` and wrote `k0`. Another client then changed `k1`, and a reader found the new `k1` beside the old `k0`, which no order of the commands explains. It needed a third command over several keys that was being committed at that moment. 1.2.1 had this for every such command and every kind of write. | A write to a key that such a command has read is shown only when the command is. | [Every such command against every kind of write](../tests/strict_seen.py), [every order of the steps](../tests/strict_seen_model.py) |
| Strict order: a client could be told that a key had ended and then miss a command that had still found it alive. A transaction, a script, COPY, RENAME or DEL read `k` and wrote `k1`. The lifetime of `k` ended after that command was decided and before others could see it, usually less than a microsecond. A reader then found `k` gone beside the old `k1`. | The strict engine has one clock for all commands. It goes on only when every command is visible that was decided by an earlier time. | [Lifetimes that end behind such a command](../tests/strict_hidden_lifetimes.py), [every order of the steps](../tests/strict_clock_model.py) |
| With strict order, a connection could read the old value of a key it had just written. It needed a neighbouring key claimed by another client's WATCH, EXEC or script. The default order was not affected. | A write leaves the gate only when no earlier task waits to run. | [Retry before a gated write](../tests/strict5poll_checks.inc) |
| With `maxmemory`, writes were refused and keys evicted while the server was nearly empty. The limit was cut into one quota per shard. A 3 MiB SET was refused at 2% of a 64 MB limit with 32 shards, a write that was then refused evicted keys first, and a shard with one 8 MiB key refused writes or evicted that key at 13% use. With `read-local 1`, replacing writes of 100 KB values were refused at 12% use. | `maxmemory` is one budget for the server. Shards take from it what they need and give back what they do not use. A write is refused only when the server is at its limit, and a write that is refused evicts nothing. See [the design](design/memory-and-eviction.md). | [Large values, skew and replacing writes against Redis 7.4](../tests/memory_budget.py), [leases](../tests/memory_budget_unit.cc) |
| With `maxmemory` and an eviction policy, a cache of lists, hashes, sets or sorted sets refused 47 to 98% of its writes with OOM. An evicted or deleted collection is destroyed row by row, and its memory counted as used until the last row. The writes right behind a DEL of a large hash were refused as well. | Every destroyed row gives its memory back at once. A write that needs room destroys what was already evicted or deleted first, before it evicts a key or is refused. | [All types at the limit against Redis 7.4](../tests/memory_full.py), [rows](../tests/memory_budget_unit.cc) |
| A cache at its `maxmemory` refused 95 to 98% of its writes for as long as a snapshot was being captured, with the default save rules again and again. Keys whose deadline had passed stayed until the capture ended. | Eviction and expiry go on during a capture with the keys that it has read already. A write that comes before it has read any waits for a moment. | [Writes at the limit during BGSAVE](../tests/memory_full.py), [image](../tests/memory_budget_unit.cc) |
| At the memory limit `MULTI`, `DEL`, `EXEC` was refused, and so was every other command inside EXEC, also one that frees memory. EXPIRE and PEXPIRE could answer OOM. DEL of eight keys and then MSET of the same eight was refused 275 times in 300, although eight DEL and eight SET were not. | A write is charged what it adds: the new values less those they replace. Old versions that wait for cleanup do not count. A command that Redis never refuses for memory is never refused. | [At the limit, alone and inside EXEC](../tests/memory_full.py), [passes](../tests/memory_budget_unit.cc) |
| With a volatile policy and few keys with a deadline, every refused write searched the whole table for a victim: 53 ms per write with 2 million slots. After a peak of keys with deadlines the table and the calendar kept their size for good: 8 MB for one key after one million. | The search looks only at keys that may be evicted. The table and the calendar shrink with their keys, however these leave. | [Search and sizes](../tests/memory_full.py), [slots](../tests/memory_budget_unit.cc) |
| `DEBUG RELOAD` and `DEBUG LOADAOF` with more data than `maxmemory` answered an error and had lost the data, or never ended while the whole server stood still. | Whatever installs saved data installs all of it, as at start and in Redis. The writes after it evict or are refused. | [Loading above the limit](../tests/memory_full.py), [Group reload-oom](../tests/redis_same.py) |
| `CONFIG SET maxmemory` on a server without a limit, and a change between an LRU and an LFU policy, stopped every worker for about 0.1 microseconds per key: 243 to 375 ms with 3 million keys on one shard. | A limit that is switched on takes nothing. Between LRU and LFU every key still gets a new score, but in slices beside the commands. | [Scores](../tests/memory_budget_unit.cc) |
| LRU recorded when a key was last used in steps of 256 seconds, and among the keys of one step chance decided. On a cache that turns over faster, `allkeys-lru` evicted like `allkeys-random`: of the keys that were read again two seconds before the pressure 71.8% survived, of the others 71.4%. | A step ends when a share of the keys has been used in it, however long that takes. In the same test 71.1% against 36.4% (Redis 7.4: 60.2% against 20.4%). | [LRU beside Redis](../tests/use_steps.py), [store](../tests/use_steps_unit.cc), [rule, proof and model](design/memory-and-eviction.md) |
| OBJECT IDLETIME told multiples of 256 seconds, up to 256 too many, and began anew at 8,192. After `DEBUG RELOAD` and `DEBUG LOADAOF` all keys had an idle time of up to 7,936 seconds and were evicted before others. | Whole seconds, never more than the true idle time. Loaded keys count as used then. | [Idle times](../tests/use_steps.py) |
| What the workers had freed last stayed resident on an idle server: after 200,000 keys of 500 bytes had expired, 20 of 46 MB for as long as no command came. | It goes back within some ten seconds also when nobody asks for anything. | [Idle memory](../tests/idle_memory.py), [one worker](../tests/arena_decay_unit.cc) |
| While a snapshot was captured, a shard whose table had to grow rebuilt it inside one write: 423 ms with a million keys, and 160 ms at the doubling before, during which every command of the shard waited. | The larger table is built beside it by the writes that need it, 16 slots each at most. The slowest write takes 5.5 ms, to give the old table back. | [Every order of a few changes, and random work](../tests/table_copy_unit.cc), [rule and proof](design/tables-and-collections.md) |
| When the machine had no memory for a larger table, new keys, deadlines and members of collections were refused although three slots of ten were free. Deadlines had gone on in 1.2. | They go on into the free slots, all but the last one, and the table grows when there is memory again. | [All tables without memory](../tests/table_growth_unit.cc), [deadlines](../tests/stall11_ttlindex.py) |
| Without any `maxmemory`, a SET with a deadline could answer `OOM command not allowed when used memory > 'maxmemory'` when the machine had no memory for the deadline's entry. | Only the configured limit answers with that error. A failed allocation answers `ERR keyspace insert failed`, as for a table that cannot grow. | [Failed allocations](../tests/store_regression.cc) |
| Each shard kept up to 8 MiB of blocks that MSET and EXEC have freed, for the next ones. They counted against `maxmemory` like data: on 32 shards up to 256 MB of a limit could belong to nobody's keys, also after FLUSHALL. | They take at most what nobody needs, do not count against the limit, and go when the server is full. `INFO` shows them as `atomic_cached_bytes`. | [Spare blocks](../tests/memory_budget_unit.cc) |
| Inside a transaction a script or function call ignored what the commands queued before it had done. `FUNCTION DELETE` followed by FCALL ran the deleted function, and wrote. `FUNCTION LOAD` followed by FCALL answered `Function not found`, and LOAD REPLACE ran the old body. `SCRIPT LOAD` followed by EVALSHA answered NOSCRIPT, and `SCRIPT FLUSH` followed by EVALSHA ran the flushed script. | FUNCTION commands of a transaction run at their place among its commands. EVALSHA is resolved against the scripts that the commands before it enter and remove. | [Script and function calls in EXEC](../tests/exec_script_order.py) |
| A function library that FUNCTION LOAD had accepted could answer `Error materializing library ... FUNCTION LOAD timeout` when one of its functions was first called on a worker, and went on answering it for a pause that doubled from 500 ms. Each worker runs the body of a library once, and that run had LOAD's deadline of 500 ms again: a body that had loaded in most of that time failed wherever the worker was slower than the thread that loaded it. | A worker runs the body of a loaded library without a deadline: it ended at LOAD and does the same work here. After a run that fails all the same (killed, or out of memory) the worker waits as long as that run took before the next. | [First use on a busy machine](../tests/function_first_use.py) |
| An EXEC that was refused left its transaction open: with a wrong number of arguments, without permission for EXEC, or while a script was busy and the connection watched keys. The next commands were answered QUEUED, MULTI was "nested", and the watched keys stayed watched, so a later transaction could fail on them. | A refused EXEC ends the transaction and drops the watches, as Redis does. | [What ends a transaction](../tests/multi_ends.py) |
| A script over keys of two shards inside EXEC, beside a command that writes, could stop the server. EXEC answered CROSSSLOT for it, as documented, but went on to use its keys. This needed no special option. | A command of EXEC that is refused before it starts names no key of the transaction. | [Refused commands in EXEC](../tests/exec_children.py) |
| With strict order, PFCOUNT over several keys in an EXEC that also writes counted an older state than the commands beside it read. After such an EXEC the next FLUSHDB or FLUSHALL never returned, and old values of changed keys stayed in memory. RANDOMKEY did the same on a server with one shard. | A command in EXEC reads at the read point of its transaction and holds none of its own. | [Reads of several keys in EXEC](../tests/exec_children.py) and [every order of steps](../tests/exec_childcut_model.py) |
| With strict order, two connections that ran EXEC with PFCOUNT over keys of two shards at the same time could wait for each other for ever, and every later write to those keys with them. | A command in EXEC runs in the role, reader or writer, that its claims were taken for. | [EXECs at once](../tests/exec_children.py) and [every order of steps](../tests/exec_childrole_model.py) |
| A client with CLIENT TRACKING that read a key through a script or function inside EXEC got no invalidation when the key changed later, and kept the old value. | Every read that a command of EXEC makes for a tracking client is registered at the read, whichever way the command runs. | [Reads in EXEC against Redis 7.4](../tests/v13_d_w1_exec.py) |
| With CLIENT TRACKING ON NOLOOP, a read sent behind the client's own write of the same key could stay unregistered, so later writes of others were never announced. A pipelined MSET and GET lost it every time. Without NOLOOP the same could happen, rarely, to overlapping reads of a key that changed at that moment. | A reply that may be out of date is registered or followed by an invalidation. The client's own write takes a registration away only if the read is surely older. | [Replies in flight](../tests/v13_d_w1_exec.py) and [every order of steps](../tests/tracking_loss_model.py) |
| With strict order, a client with CLIENT TRACKING that was cut off while an MGET of it waited for its turn stayed in `tracking_clients` for good (63 of 300 in a test). So did one that had switched tracking off again, when an XREAD BLOCK of it had looked at streams that were already gone. The server went on noting changes for them. | What a command has registered ends with it, also when it never ran or goes back to waiting. | [Clients cut off, and looks in vain](../tests/first_tracker.py) |
| QUIT inside MULTI was queued and ran only with EXEC. | QUIT runs at once, and the connection closes behind its reply. | the same |
| Inside MULTI a command with an unknown subcommand, or a subcommand with a wrong number of arguments, was queued (`CONFIG NOSUCH`, `CLIENT SETNAME` without a name). It failed inside EXEC while the commands beside it ran. | It is refused when it is sent, and EXEC answers EXECABORT. | the same |
| While a script was busy, DISCARD, UNWATCH and RESET answered BUSY on a connection that watched keys, and RESET on every connection that had ever run a transaction. | All three run while a script is busy. | the same |
| A client that sent a long pipeline without waiting for its replies (`redis-cli --pipe`, a bulk loader) could lose its connection after part of it had run. Commands were read far ahead of their execution, 119 MB of a stream of 128 MB, and at `client-query-buffer-limit` the connection was closed although no command was large. | The server reads ahead only as far as the connection is parsed, a few KB of the same stream. Commands that wait never close a connection. The limit bounds one command, as in Redis. | [Streams compared with Redis](../tests/query_stream.py) |
| An EXEC over many keys kept every worker's counters and wake bells busy: with 64 commands each unit rang about 330 bells that told nobody anything new. The more workers, the more each of them paid. | A visit that changed nothing rings nobody. Counters that only their worker writes are no longer locked additions. | [Bells per EXEC](../tests/v13_txncost.py) (`ring`) |
| After its first MULTI or WATCH a connection paid about 20% more instructions for every later GET and SET, for as long as it lived. | What counts is whether a transaction or a watch is open, not whether there ever was one. | [Instructions per command](../tests/v13_txncost.py) (`gate`) |
| All scripts and function calls without keys ran on the worker of the first shard. With 8 workers it did 1,800 of 3,200 units of work and the others 200 each, however the connections were spread. | Such a call runs on the worker of its connection, inside EXEC on a shard the transaction uses already. | [Work per worker](../tests/v13_txncost.py) (`spread`) |
| Blocks that writes inside EXEC and cross-shard scripts kept for reuse never went back without `maxmemory`: up to 4 MiB per shard stayed in `used_memory` for good, whatever was deleted. | A block that nobody took between two visits of the shard's timer goes back to the allocator, in the measured share of time that maintenance has. | [Memory at rest](../tests/v13_txncost.py) (`spares`) |
| Every write inside EXEC copied the whole value first, whatever its type. Two HSETs on a hash of 20,000 fields took 61 million instructions, two SETBITs on a string of 32 MB 63 ms. | An EXEC on keys of one shard edits them in place when nobody needs the old value: 72,000 instructions for the same two HSETs. The limits below name the cases that still copy. | [Replies, events and WATCH beside Redis](../tests/v13_txncost.py) (`place`); [every order of steps](../tests/v13_inplace_model.py) |
| SETBIT, SETRANGE and BITFIELD built a new or longer string in a buffer and then copied it: twice its memory for a moment, and twice the work. | The value is written once, in the block that it stays in. | [Peak memory](../tests/v13_txncost.py) (`once`) |
| Loading a hash took time with the square of its fields, up to `hash-max-listpack-entries`: 2 ms for a hash of 500 fields, at restart, on RESTORE, on COPY and in a transaction that writes to it. With the append-only file on, every logged write to such a hash cost that again at restart: 3,000 writes to one hash of 600 fields took 5.5 s to replay. | A hash is loaded in two passes over its image. The first settles its form from the number and length of the fields, the second builds it, and no field is searched for in the hash being built. The same restart takes 0.4 s, and RESTORE of a hash of 500 fields 0.12 ms. One HSET with several fields is built the same way, and a write to one field of a compact hash walks it once. | [Hash load and write shapes](../tests/collfix.py), [units](../tests/v13collfix_unit.cc) |
| A hash with a field deadline was read by a second copy of the hash readers while writes were paused, while a snapshot was captured, and while another client's transaction on it was undecided. There HRANDFIELD with a negative count ran as one step, and with a count near −2^63 it never ended: the worker served nobody and memory grew by half a gigabyte a second. Every such read first walked all field deadlines of the hash: an HGET beside 100,000 deadlines took 0.12 ms. | The ordinary readers answer these reads too, hiding the lapsed fields instead of removing them. They pause between slices, refuse a count no reply can hold, and look at the deadlines that are due, not at all of them: the same HGET takes what any HGET takes. | [Reads during a write pause](../tests/collfix.py), [units](../tests/v13collfix_unit.cc) |
| When the table behind a set, or behind the deadlines of a hash's fields, was full, one write moved all of it: 110 ms and 80 ms at 734,000 members, during which the worker served nobody. And a set, hash or sorted set kept the table of its largest size: a set that had 800,000 members and has ten held 107 MB, and SSCAN took 18,000 calls to go through it. | These tables follow the rule that the keyspace has: the writes that follow move the members, 16 slots each at most, and a collection that lost its members gives the table back. The slowest 64 SADDs of the same run take 4 ms, ten members left hold 2 KB, and SSCAN takes two calls. A hash of 800,000 fields takes 82 MB instead of 184. | [Tables of all collections](../tests/collfix.py), [every order of writes](../tests/v13_tables_model.py), [units](../tests/v13collfix_unit.cc) |
| A push to a list looked at every client that waited at its key, and each client that gave up, and each new key, made the worker look at all waiting clients of the shard. With 4,000 clients in BLPOP on one list each push kept its worker busy for 0.13 ms, and serving all of them took time with the square of their number. | A push serves whoever it has something for and asks one client more. A client that leaves is taken out by name. The same push takes 0.004 ms. The order in which clients are served is the same. | [Waiting clients against Redis](../tests/collfix.py), [every order of steps](../tests/v13_lines_model.py), [cost](../tests/blockfix_cost.cc) |
| With `--reorder 1`, an MGET, MSET, DEL, EXISTS or a script with keys waited in the parser until every earlier read of its connection had finished, also reads that nobody held back. A pipeline that mixed them with GETs was served in pieces. And the option cost a third of the instructions of a pipelined GET or SET although no long command ever came. | The worker that holds a read keeps the order: only a command that names the same key, or may touch any key, runs behind it. With nothing to hold, the parser, the gathers and the write back are those of a server without the option: 14 to 27 instructions more per pipelined command instead of 700, 90 to 180 instead of 530 to 700 without a pipeline. | [Who waits for a held read](../tests/reorder_order.py), [every order of steps](../tests/v13_reorder_model.py) |
| With `--reorder 1` a worker gave the long reads that it held back 50 µs per pass, whatever a pass took: a hundredth of its time when passes take 5 ms. They could wait for as long as the load lasted. From 32 held reads on another rule took over in steps of 100 ms, and then short commands waited. | Long reads and all other work take turns of equal length, however long a pass is and however many reads are held. What one side does not use the other gets. See [long commands](ARCHITECTURE.md#long-commands). | [Every sequence of turns](../tests/v13_reorder_turns.cc) |
| With the append-only file on, a crash in the first moments of the very first boot could leave the first increment without its whole 80-byte header: a name with no byte behind it after a kill, any part of the header after a power loss. Every later boot refused with `invalid AOF header`, also with `aof-load-truncated yes`. | Such a file holds no record. With `aof-load-truncated yes` it is an empty increment that the writer begins anew; `no` still refuses it. A new first increment is synced together with its directory entry before the first record. | [Header cuts](../tests/persist13_header.py) |
| One RESTORE of 19 bytes could stop a shard for 0.3 s and take 800 MB: the payload said how long its compressed string was, and the server made room for that before it looked at the bytes. Up to 4 GB were possible. Every string inside a collection was open to the same. | The bytes are asked first what they unpack to. A length that they do not keep is `ERR Bad data format`, at once and without memory. | [Declared lengths](../tests/persist13_restore.py) |
| SIGHUP ended the server at once, without a final save and without the end of the log. A terminal that hangs up sends it, and so do some supervisors and log rotation scripts. | It is ignored, as in Redis. | [Two hundred signals](../tests/persist13_hup.py) |
| A boot held whole files in memory, twice: 640 MB for a log of 300 MB over 20 MB of data, 533 MB for a dump of 242 MB. In a container a server could run for weeks and then not start again. | A boot reads a file once to check it and once more to load it, frame by frame. Beyond the data it needs room for the largest value. The same log takes 62 MB, and boots take a quarter to a half less time. | [Memory of a boot](../tests/persist13_recovery.py) |
| With the append-only file on, commands that changed nothing logged the whole value of their key: SADD of a member that is there, SETNX on a key that exists, a refused EXPIRE, errors, GETEX, every PFCOUNT. One SADD wrote 220 KB on a set of 20,000 members. Under `appendfsync always` each needed a sync as well. | What has changed nothing is not logged and has no sync of its own. That includes an empty result of the STORE forms where no key was. | [113 silent commands, and a log that equals the memory](../tests/persist13_noop.py) |
| A save or a rewrite that was killed left its unfinished file for good, as large as the data. In the append-only directory each boot moved it into a new quarantine directory, together with files that a rewrite had already replaced. | A boot that has loaded everything deletes unfinished files of processes that are gone, and older generations. Files that a restored older manifest does not know stay in quarantine; each boot says how much that is. | [What a killed process leaves](../tests/persist13_leftovers.py) |
| With `--net-io epoll`, also where io_uring is refused and the server falls back to it, a sync of the append-only file or of a dump stopped the worker that wrote the file, and all of its connections and keys: 80 replies in 96 s on a device whose syncs take 12 s. So did a write that the kernel held back on a slow disk. | Threads of their own make the syncs of this engine, and its writes while the disk is slow. No worker waits for them. | [Slow syncs](../tests/persist13_sync.py) |
| A rewrite of the append-only file, the automatic one too, stopped every worker for four syncs on every engine: of the old increment, the new one, the manifest and the directory. With syncs of 0.6 s no client had an answer for 2 s, with 3 s for 11 s. | The workers stop until what they have logged is written, and no longer. The syncs come before and after that, on a thread of their own. What a crash finds at each step is [listed](design/persistence.md#the-cut-of-a-rewrite). | [A crash at every step](../tests/persist13_cut.py) |
| In strict order a server could refuse its append-only file at the second start after a crash ("interleaved AOF commit-order units"), also in 1.2.1. That happened when the crash came while one command wrote more than 64 KB for several keys of one shard, such as COPY of a long value within a shard. The first start dropped that beginning, as it should, and went on behind it in the same file. The second one took what followed for a part of it. | Recovery now separates a completed prefix from the next process’s records. | [Three starts on such a file](../tests/persist13_order.py) (`--arms torn`) |
| A key whose name is the empty string was never returned by SCAN, with or without `MATCH *` or TYPE, nor by `KEYS *`. GET, EXISTS, DBSIZE and RANDOMKEY saw it, so a copy or a count made with SCAN missed one key without notice. | SCAN and KEYS take a lone `*`, and SCAN an absent MATCH, as every name before they ask the pattern matcher, as Redis does and as HSCAN, SSCAN and ZSCAN already did. Patterns of PSUBSCRIBE and of ACL users keep the rule of Redis, where `*` does not match an empty name. | [Empty names against Redis 7.4](../tests/emptyname.py) |
| On a consumer group with many consumers and many pending entries, `XINFO CONSUMERS` and `XINFO STREAM FULL` stopped their worker, and with it every key that worker owns: 1.7 s and 2.3 s for 500 consumers that hold 200,000 pending entries, where Redis 7.4 needs under a millisecond. XREADGROUP with an ID, XPENDING with a consumer or without arguments, and XGROUP DELCONSUMER took time in proportion to the pending entries of the whole group (4 to 15 ms in that case). | Each consumer has a count and an ordered index of its own pending entries. Those commands cost what the one consumer holds: 0.1 ms and 0.3 ms in the same case, and 0.01 to 0.1 ms for the others. A pending entry takes 96 bytes instead of 80 (Redis 7.4: 124). Replies and saved files are unchanged; a file of either version loads in the other. | [Replies and cost against Redis 7.4](../tests/consumer_pending.py), [index and commands](../tests/consumer_pending_unit.cc) |
| HSCAN, SSCAN and ZSCAN could end a page after 64 worker slices. The same COUNT on the same data could give hundreds of members or thousands depending on cache state. | The default engine shares the worker while it walks one version of the collection and writes the reply. Each page stops at COUNT members examined before filtering, the end of the walk, or ten hash homes per requested member. A cursor step finishes its group of homes. Compact collections still take one page. EXEC children, scripts and strict reads finish the page in one step, so a large COUNT there can delay other commands. | [Whole pages and concurrent changes](../tests/scan_pages.py), [cursor model](../tests/scan_pages_model.cc) |
| A full SCAN took far more calls than its COUNT suggests. COUNT bounded the table slots of a call, not its keys, and the tables of the shards start with room for a thousand keys and keep their capacity through a flush: three keys on 256 fresh shards took 26,368 calls, a database of 32 shards that a flush had emptied of a million keys 209,728 (Redis: 1 each), and a full table gave 3.8 keys per call of COUNT 10 (Redis: 10.4). ZSCAN did the same: 26 members per call of COUNT 100. | COUNT is a number of keys, as in Redis. A call ends when it has examined COUNT keys of its database or its shard is done, and a shard that holds nothing of the database is passed at once: 256 calls for the three keys, 32 for the flushed database, 10.2 keys per call. A call serves one shard, so an iteration still takes one call for every shard. ZSCAN counts members, as SSCAN and HSCAN did already. | [Calls of a full iteration](../tests/scan_count.py) |
| SCAN, KEYS and RANDOMKEY cost the keys of every database, because all share one table per shard. In a database of 10 keys beside one of a million a full SCAN took 53 ms, `KEYS *` 91 ms and one RANDOMKEY 5.9 ms (Redis 7.4: 0.03 ms or less); ten keys that were left after a flush of a million took 2.1 ms per RANDOMKEY. `DBSIZE NOW` walked the whole table. | A shard keeps the places of the keys of each database that is sparse in its table, and these commands go by them: 0.8 ms for the 32 calls of the SCAN, 0.10 ms, 0.017 ms, and 0.019 ms after the flush. `DBSIZE NOW` takes the exact counts. A server with `--databases 1` has none of this; with several databases GET and SET of an existing key cost what they did, and creating or deleting a key of a sparse database enters or removes one place. See [keys indexed per database](design/tables-and-collections.md). | [Against Redis 7.4 with 1, 2 and 16 databases](../tests/db_index.py), [index and store](../tests/db_index_unit.cc) |
| A stream held at a size by `XADD ... MAXLEN ~ n` or `MINID ~ id` read and copied its whole first node on every XADD to learn that the node cannot go yet: 20,000 XADDs at the cap took 298 ms against 57 ms without the option (Redis 7.4: 74 against 56), and the cost grew with the size of a node. An exact XTRIM read every node that it dropped. | A trim decides about a whole node from the node's counters and its last ID. It reads the records of one node at most, the one an exact trim cuts inside. The same 20,000 XADDs take 63 ms. Lengths and replies after every trim are those of Redis, as before. | [Replies and cost against Redis 7.4](../tests/stream_cap.py), [what a trim reads](../tests/stream_cut_unit.cc) |
| A stream held at a large size paid for its whole directory of nodes whenever it dropped a head node: the directory was moved and renumbered. At a cap of ten million entries every hundredth XADD took 0.1 ms longer, and an XADD cost a quarter more than at a cap of a hundred thousand. | The directory retires head nodes in place and clears them out when they are as many as the live ones. An XADD costs the same at both caps. | [Cost against the number of nodes](../tests/stream_cap.py), [directory](../tests/stream_cut_unit.cc) |
| Stream commands had ideas of their own about their arguments, and some of them changed state. XACK and XDEL answered a malformed ID with an error where Redis answers 0 because the key or the group is missing. XCLAIM without an ID was a syntax error; in Redis it still creates the consumer and applies LASTID. IDs with a blank or a plus sign in front, negative times and counts, repeated options and LIMIT before MAXLEN were refused. XREADGROUP with an ID counted a delivery for a pending entry whose record had been deleted. | One reader of stream IDs and one reader of the options of XADD and XTRIM serve all stream commands, with the grammar of Redis 7.4 and its order of checks. An entry that is gone keeps its delivery count and time. | [Every argument of every stream command against Redis 7.4](../tests/stream_compat.py) |
| A client blocked in BLPOP, BLMOVE, XREAD BLOCK or WAIT cost its worker time in every pass. With 10,000 of them an idle server used 0.8 of a CPU, and 5,000 GETs one after the other took 3.6 s instead of 0.14 s. | A blocked client is looked at when data, its deadline or another client ends the wait. The idle server uses 0.02 of a CPU, and the GETs take 0.13 s. | [Blocked clients](../tests/conn_wait.py) (`blocked`, `wake`) |
| A pipelined command that has to wait for the one before it (DBSIZE, EXEC, PUBLISH, BLPOP, a command on several keys and others, behind a slow script) kept the worker of its connection at 100% CPU until then. | The worker sleeps until the command before it is finished. | [Pipelined commands behind a script](../tests/conn_wait.py) (`prefix`) |
| Many connections with deep pipelines slowed a worker down, because every pass looked at all of them, also at those whose turn could not come. One worker with 1,024 connections at depth 32 answered 0.65 million GETs per second, with 32 connections 2.5 million. | A connection whose turn has not come waits in line and costs the passes nothing. First come, first served, as before. The same 1,024 connections get 1.7 million, and 32 get 3.0 million. | [Connections that wait for their turn](../tests/walk_line.py) (`cost`, `order`, `storm`) |
| During CLIENT PAUSE with many held connections other work of the same worker waited, although the pause did not concern it: with 400 held writers under `PAUSE WRITE` a GET took up to 300 ms. | A held connection leaves the round until the pause ends. The GET takes 0.2 ms. | [The same](../tests/walk_line.py) (`paused`) |
| With `dynamic-hz` every worker doubled its timer rate as soon as the whole server had 200 clients per beat, however few of them were its own. | Each worker goes by its own clients. INFO `hz` still shows what Redis shows. | [Timer rate](../tests/conn_wait.py) (`beat`) |
| While one worker was too busy to take new connections from the others, connections meant for all other workers waited too. | Only its own wait. | [Full inbox](../tests/acceptbalance_unit.cc) |
| After a burst of thousands of unix socket connections, while one worker was held by a long script, the accepted connections could stand still for 7 to 21 ms although the workers were idle. | A worker that finds the channel to another worker full now asks for room and is told when there is some. Before, it looked again only when a timer woke it. The same holds for returned replies, completion notices and key-event notices. `park_work_unannounced` in INFO counts such cases. | [Full channels](../tests/v13_s4_wake.cc) |
| The connection that needed file descriptor 65, 129, 257, 513 and so on waited 9 to 37 ms, and the other clients of its worker waited with it. At these numbers the kernel enlarges the table of descriptors, and a process with several threads has to wait for that. | The server takes the table that `maxclients` needs, 8 bytes for each client, before it starts its workers. `CONFIG SET maxclients` enlarges it on a separate thread. See [waits inside the kernel](design/sleep-and-wakeup.md#waits-inside-the-kernel). | [Size of the table](../tests/descriptor_table.py) |
| An idle server was never quite idle: every worker woke 30 times a second, with 64 workers 1,920 times and 3% of a CPU. | A worker sleeps until something arrives or until the next time that it has to keep: a key expires, a blocked client's timeout, a save is due. An idle server does not wake at all. See [times](design/sleep-and-wakeup.md#times). | [Idle server, and every time it keeps](../tests/idle_times.py) and [all orders of steps](../tests/v13_cronrest_model.py) |
| A transaction, a script, FLUSHALL, or DEL and MSETNX over several keys that had to wait for an unfinished command of another client kept each worker that took part at 100% CPU until then. | These workers sleep, and whoever ends the wait wakes them. See [refusals](design/sleep-and-wakeup.md#refusals). | [Refused commands](../tests/refusal_sleep.py) and [all orders of steps](../tests/v13_refusal_model.py) |
| With a second ACL user, even a disabled one, every command of every connection wrote twice to a counter that all workers share. A user limited to a key pattern paid about as much for the check as for a GET. | A worker keeps the permissions it checks with until they change, and a check writes nothing. For a GET with a key pattern the check takes about half of the instructions it took. | [Price of a feature](../tests/feature_cost.py) `acl` |
| Each login made all other logins wait while the server computed the digest of its password. One AUTH with a very long password stopped the logins on all workers for as long, more than a second for 256 MB. | The digest is computed before the user registry is touched, and the registry is held only to look the user up. | [Price of a feature](../tests/feature_cost.py) `auth` |
| Each read of a client with CLIENT TRACKING allocated and filled memory for every shard of the server, whatever it read, and stored the names of its keys several times. | A tracked read keeps one small receipt that grows with its own keys. Tracking adds 25% fewer instructions to a GET than before, and 37% fewer to an MGET of 8 keys. |
| Each write was compared with every prefix of every client in broadcast tracking (CLIENT TRACKING ON BCAST). With 500 such clients a SET took 23 times the instructions of a plain one, also when no prefix matched. | A written key looks up the prefixes it has. The cost no longer follows the number of clients or prefixes: with the same 500 clients a SET takes an eighth of what it took. |
| With `notify-keyspace-events` on, one subscriber of any channel made every write dear, also if it listened to something else. Every event was recorded and sent, one at a time per worker. A SET took 17 times the instructions of a plain one. | An event is recorded only if a subscriber or a pattern matches its channel. Events for one worker travel together. In the same load a SET takes 1.4 times the instructions of a plain one if nobody listens to its events, and 4 times if one client listens to all `set` events. | [Price of a feature](../tests/feature_cost.py) `notify` |
| When a subscriber closed its connection or sent RESET, every worker searched all channels and patterns of all clients. With 20,000 channels of others this took 6 times the instructions. | The connection's own channels and patterns are removed by name. | [Price of a feature](../tests/feature_cost.py) `leave` |
| With `read-local 1`, GET, MGET and hash reads that were served locally never appeared in the slow log. `latency-tracking yes` switched local reads off. | They are timed and logged as at the worker, and stay local with both on. | [Local reads](../tests/readlocal_cost.py) |
| With `read-local 1`, every unread reply to a GET of a large value held its own copy: 12 unread replies of 32 MB took 451 MB. | A value from `zc-min` on goes to its worker, who lends it. | the same |
| A read-local hash cache full of unused views could exclude later reads. | Unused views give way. The [size and build rules](#known-limitations) bound work on the reading worker. | [Hash reads](../tests/readlocal_cost.py) |
| With `read-local 1` and `maxmemory`, every local read wrote a record for the key's worker and woke it. | A read is reported when it changes the age of the key, and nobody is woken for it. LFU still counts every read. | the same |
| With `read-local 1`, one MGET of many thousand keys was read in one piece. The other connections of that worker waited, and no memory could be freed anywhere meanwhile. | An MGET with more keys than the workers take in one turn each is divided among the workers. | the same |
| The reply of a long read (with `--reorder 1`, or of a command that pauses, like BITCOUNT or SCAN) could be ready while the worker of its connection slept, and the message that wakes it stayed with the computing worker until its next pass was over. | The message leaves when the turn of long work ends. | [Two real rings](../tests/reorder_held_unit.cc), [rule and model](design/sleep-and-wakeup.md) |
| SPOP with too many arguments answered `wrong number of arguments`, where Redis answers `syntax error`. In MULTI it refused the EXEC, which Redis runs. | As Redis. | [Differences from Redis](../tests/compat1.py) |
| LCS took a MINMATCHLEN of 19 digits and a sign for no number, and named a wrong option also when a key had another type. | A signed 64-bit integer, and the type of the keys comes first, as in Redis. | [Differences from Redis](../tests/compat1.py) |
| SINTERCARD and ZINTERCARD refused a repeated LIMIT. | Any number of LIMIT pairs, each checked, the last one counts, as in Redis. | [Differences from Redis](../tests/compat1.py) |
| OBJECT ENCODING said `listpack` for a small hash with field deadlines. | `listpackex`, as in Redis, also after the last deadline is gone. | [Differences from Redis](../tests/compat1.py) |
| LSET, LINSERT, LMOVE and RESTORE turned a list into a `quicklist` at other sizes than Redis, and with a positive `list-max-listpack-size` a shrinking list became a `listpack` later. | One rule for every way in: the listpack as it is plus the new bytes, as in Redis. | [Differences from Redis](../tests/compat1.py) |
| ZINTER and ZINTERSTORE with a weight that turns a score into NaN (0 times infinity) stored another result than Redis. | As Redis: a zero from the first input, from later ones the aggregate decides. | [Differences from Redis](../tests/compat1.py) |
| A score of -0 lost its sign in a ZADD of many pairs, in Z*STORE and in RESTORE, although the set was stored in the form where Redis keeps the sign. | The form is chosen by the number of pairs before the first is stored, as in Redis. | [Differences from Redis](../tests/compat1.py) |
| RESTORE checked IDLETIME and FREQ and then forgot them. | The key starts with that idle time or frequency. FREQ goes up to 31, what TomoKV keeps. | [Differences from Redis](../tests/compat1.py) |
| The error for an unknown command repeated the whole name, however long. While a script was busy it named nothing, and an unknown subcommand, or one with a wrong number of arguments, answered BUSY. | The name is cut to 128 bytes, and a busy server gives the ordinary errors, as Redis. | [Differences from Redis](../tests/compat1.py) |
| An HTTP request to the port was answered line by line, and the commands in its body ran. | `POST` and `Host:` close the connection without a reply, with a line in the log at most once a minute, as in Redis. | [Differences from Redis](../tests/compat1.py) |
| `total_connections_received` counted connections that `maxclients` or protected mode refused. `client_output_buffer_limit_disconnections` missed the ones closed for unread replies before AUTH. A close by `client-query-buffer-limit` left no line in the log. | As Redis. | [Differences from Redis](../tests/compat1.py) |
| Lua scripts saw other values than in Redis: `redis.pcall` returned the error of a wrong call as a table with other fields, a null after `redis.setresp(3)` was false instead of nil, and many error texts differed. | Values, types and texts are those of Redis 7.4. | [Group script-values](../tests/redis_same.py) |
| A user whose ACL did not allow every command could not run any script. | Such a user can run scripts. Each command of the script is checked against the live rules of the caller, a refusal is counted and logged, and `redis.acl_check_cmd` exists. | [Group acl-scripts](../tests/redis_same.py) |
| ACL LOG named neither the address nor the name of the refused client, and the object and context of a row could be wrong. | Rows carry the client's line, and Redis's object and context. | [Group acl-log](../tests/redis_same.py) |
| SELECT, CONFIG SET, ACL, DEBUG and unknown subcommands answered with other error texts than Redis. `CLIENT REPLY` worked differently inside EXEC. | The texts are those of Redis 7.4. | [Group small-texts](../tests/redis_same.py) |
| PUBSUB inside MULTI answered `ERR internal pubsub routing error`. A RESP2 connection with subscriptions could open a transaction. | PUBSUB works inside MULTI. A subscribed RESP2 connection gets the refusal of Redis. | [Group pubsub-multi](../tests/redis_same.py) |
| Two clients changing one key could leave a subscriber with the wrong final event. | Keyspace and keyevent notifications follow the order of changes to the key. See [exceptions](#known-limitations). | [Event order](../tests/keyspace_event_order.py) |
| A key could be reported as `expired` although it was there. Its value with a short life had been written while an MSET of the same key was being decided, and the MSET came after it. The next write found the old value lapsed. | A lapsed value ends its key only if nothing had replaced it. | [Section covered](../tests/keyspace_event_order.py) |
| Commands that wrote over a key whose lifetime had just ended sent other events than Redis. RENAME, COPY, SMOVE, LMOVE and the STORE commands did not say that the old key had expired. Inside EXEC, or with `atomic 0` while some client watched a key, a STORE command without a result deleted the key and told nobody. FLUSHALL counted such keys as expired if they were watched. | The events and the count of expired keys are those of Redis, but for [two cases](#known-limitations). | [Case expiredstore](../tests/notifycompat.py) |
| RENAME, COPY, LMOVE, RPOPLPUSH, SORT and PFMERGE sent their keyspace events in another order than Redis, or left some out. | The order and the set of events are those of Redis. | [Group event-order](../tests/redis_same.py) |
| With `strict-order 1` a PFCOUNT that stored a new count in a watched key did not abort the EXEC that followed. | It aborts it, as in the default engine and in Redis. | [Group pfcount-watch](../tests/redis_same.py) |
| After AUTH inside MULTI the commands behind it were checked against the old user, and scripts behind it ran with the old user's permissions. ACL LOAD, or ACL SETUSER and DELUSER for another user, changed nothing for the commands behind them in the same transaction. | Every command of an EXEC, and every command that its scripts run, is checked with the permissions that its user has when it runs. That includes users that the transaction itself creates, changes, deletes or loads. | [Groups auth-multi and exec-users](../tests/redis_same.py) |
| CONFIG SET of `requirepass` or `acl-pubsub-default` inside EXEC took effect before every AUTH and ACL command of the transaction, also those that stand in front of it. An AUTH with the old password failed. | It takes effect in its turn. | [Group exec-users](../tests/redis_same.py) |
| A small `client-output-buffer-limit` closed every connection at its first reply, also the one that could have raised it. | The first 16 KiB of a client's replies are not counted, as in Redis. | [Group output-limit](../tests/redis_same.py) |
| A subscriber that read as fast as it could was closed by a burst larger than its `client-output-buffer-limit`. | Publishers wait until its socket has taken the messages. A client that does not read is closed at the limit, as in Redis. | [Bursts](../tests/v13_delivery_live.py), [rule](design/network-io.md#what-a-subscriber-may-have-unsent) |
| Cached scripts were in no memory figure and no limit. INFO lacked nine memory fields that monitoring reads. | The sources count when a script, a library or a transaction asks for room under `maxmemory`. INFO reports them. | [Group script-memory](../tests/redis_same.py) |
| An EXEC that began below `maxmemory` could be refused in its middle. If all keys of the command that found no room were on one shard, that command alone answered OOM; if not, the whole EXEC was discarded `because of an execution error`. | As in Redis it is asked once, when it begins, and then runs to its end. If there is no room then, the reply names memory as the cause. | [Group exec-oom](../tests/redis_same.py) |
| A client that sent `CLIENT CACHING YES` and then a command while a script was busy kept its choice for a later command. | The command answered with BUSY ends it, as in Redis. | [Group busy-caching](../tests/redis_same.py) |
| A client that took its own user or channels away with ACL SETUSER, DELUSER or LOAD lost the connection without a reply. It could not tell whether the command had run. | The reply is sent, then the connection is closed, as in Redis. Commands behind it in the pipeline do not run. | [Group acl-self-kill](../tests/redis_same.py) |
| Subscriptions were in no memory figure and no limit. A client could subscribe to names of any total size over `maxmemory`. | SUBSCRIBE, PSUBSCRIBE and SSUBSCRIBE answer the OOM error of Redis when the names do not fit. INFO reports `used_memory_pubsub`. | [Group subscribe-oom](../tests/redis_same.py) |
| SLOWLOG showed the value of `masterauth`, `masteruser`, `tls-key-file-pass` and `tls-client-key-file-pass` when CONFIG SET was slow. Only `requirepass` was hidden. | All five are `(redacted)`, as in Redis, whether or not this server uses the setting. | [Group sensitive-settings](../tests/redis_same.py) |
| On an empty server whose `maxmemory` is too small for any key, a script or function could still write. SET was refused. | The first write of the script is refused with the OOM error, and so is a script with a shebang, as in Redis. | [Group script-oom](../tests/redis_same.py) |
| While a save or a rewrite ran, `CONFIG SET appendonly no` answered "Unable to turn on AOF", and `port` and `bind` blamed the address. | The answer says that a save, a rewrite or another change is under way, and to try again. | [CONFIG against Redis](../tests/cfgfix.py) |
| CONFIG SET `slowlog-log-slower-than` -1, or a higher threshold, could still be logged itself, depending on the worker of its connection. | A command is judged by the setting in force at its end, as in Redis. In EXEC each command goes by the setting at its own end, as before. | [Group slowlog-off](../tests/redis_same.py) |
| A client whose SUBSCRIBE was under way while ACL SETUSER took the channel away could stay subscribed. | SETUSER sees the subscription and closes the client. | [Racing SUBSCRIBE](../tests/acl_subscribe_kill.py) |
| During a save, repeated writes could keep obsolete copies alive and cause unnecessary eviction or refusal. | The server retains versions only as long as a reader or the save can need them. | [Version lifetimes](../tests/versions_kept.py) |
| After DEL, UNLINK or an overwriting MSET of keys on several shards, `used_memory` kept the old bytes on a server without traffic: 128 MiB for more than 20 s after one DEL of eight 16 MiB values. After a refused MSETNX, DBSIZE and INFO keyspace counted its keys. Both lasted until some command ran on each shard. | A worker publishes its counts after every cleanup that freed or undid something, also when no command runs. | [Counts after cleanup](../tests/cleanup_published.py) |
| DEL, UNLINK and MSETNX of several keys, RENAME, COPY and the STORE commands were prepared again on every pass of their worker while earlier commands of the same pipeline were in flight, up to 270 times for one command. `atomic_groups` counted each time. | Such a command waits before it is prepared and is prepared once. | [Prepared once](../tests/barrier_prepare.py) |
| A snapshot or log rewrite taken while a slow read was open could hold keys of a refused MSETNX, which never existed, or seven of the eight values of an MSET whose eighth key got a plain SET at the same moment. A restart then loaded them. 1.2.1 does both. Strict order was not affected. | A save starts only when every table shows what the newest read finds. | [Restart from the save](../tests/save_settled.py) |
| While one worker ran a long command, every other worker that took part in an EXEC, MSETNX, DEL, UNLINK, RENAME, LMOVE, STORE command or script with it used a full CPU to wait, one FLUSHALL all of them. So did a worker with a read behind its own connection's open MSET. | A worker that only waits for another one sleeps, and is woken by the step it waits for. | [Waiting without a CPU](../tests/step_sleep.py) |
| `argv-mem` in CLIENT LIST and CLIENT INFO was always 0. Only `tot-mem` showed what the arguments of a command in progress held. | As Redis, for all commands of the connection that are in progress. | [Arguments in progress](../tests/client_arguments.py) |
| Pipelines of several connections that wrote the same few keys could stop for good, with commands over several keys (scripts, MSET, DEL, RENAME) among them: some commands were never answered, and later ones on those keys waited with them. It took workers that were stopped in between, by another load on their CPUs. A command over several keys waits for a write that came first at one of them. That write could not go on: either it stood behind an older command of its own connection, on another key, that waited for the command over several keys; or it followed a MSET of its connection on the same key, and that MSET waited for the same command elsewhere. | A write takes a place in the line of its key only when nothing of its own connection holds it up. A command that waits may be passed by a younger one of its connection if they share no key, as a fresh one always could. | [Every pair of such commands](../tests/pipeline_deadlock.py); [both circles, step by step, and what happens without the rule](../tests/v13_claims_unit.cc); [every order of small pipelines](../tests/claimlive_claims.py) |
| An MSET could lose a value to a write that builds on the old one (APPEND, INCR, HSET, a script) at the same moment: both answered, and the key ended without the MSET. The write read the old value just before the MSET was decided and took its place in the order just after. | The write takes its place first and then reads what comes before it. | [Values and replies in every mode](../tests/mset_rmw.py) |
| SUNIONSTORE and other commands that build a set, hash or sorted set of some thousand members spent up to a third of their time in the kernel, which took back and gave out the memory of every table on the way. | A table that fits the own cache of a core is zeroed there. | rate only |
| An append-only file with a damaged tail refused the boot, unless it only ended early, and had to be cut by hand. | `tomokv --check-aof <directory or manifest>` checks a log with the reader of a boot and says what is damaged and what a cut would lose. `--fix` cuts a damaged end where whole transactions and MSETs end and keeps what it cuts beside the file. Damage with readable data behind it is cut only with `--from-damage`. A base file is never changed. See [checking a log](design/check-aof.md). | [Damaged logs, repaired and booted](../tests/persist13_checkaof.py) |
| A power loss could leave a write in the log without the multi-key write it depended on. | The writer records the earlier decision before any dependent write. | [Check](../tests/persist13_order.py) |
| Enabling the append-only file while writes to several keys were in progress could be refused. | The first rewrite coordinates with writes already in progress. | [Check](../tests/persist13_logon.py) |
| An ACL change could be undone when a client broadcast finished. | Finishing a broadcast preserves subsequent policy changes. | [Check](../tests/v13_f1_unit.cc) |
| A client moving between workers could escape ACL deletion or CLIENT KILL. | A move observes pending changes on both workers. | [Check](../tests/v13_c4_unit.cc) |
| A TLS client using CBC could reset after QUIT or a malformed command and stop the server. | Closing the connection releases its pending TLS operations safely. | [Check](../tests/tls_close_reset.py) |
| A client that did not read a large reply could hold up FLUSHALL, FLUSHDB and disabling zero-copy sends. | A flush can detach data while an outstanding reply retains its storage. | [Check](../tests/flush_slow_reader.py) |
| An incorrect memory or service count could stop the process. | The server reports the error, increments `accounting_errors` and isolates the affected connection. | [Memory](../tests/accounting_error.py), [service](../tests/v13_s3_forced.cc) |
| A crash between records could restore only part of a DEL, RENAME or MSET. | Recovery accepts only complete groups of records. | [Check](../tests/v13_grouplog_unit.cc) |
| Enabling logging at run time could report local sync before restart could find the data. | Local sync requires a recoverable generation. | [Check](../tests/v13_receipts_live.py) |
| A log failure could strand replies or make an unsuccessful exit look clean. | Outstanding replies and exit status reflect the failure. | [Check](../tests/v13_writer_unit.cc) |
| A paused log writer could exhaust its memory allowance and refuse writes. | Frames are charged for the data they hold. Workers pause admission when staging uses its share of available memory. | [Check](../tests/persist13_room.py) |
| A slow disk could leave minutes of acknowledged writes waiting for the log. | Workers slow down when the backlog outgrows what the disk can write or their oldest record is more than two seconds late. INFO reports `aof_holds_late`. | [Check](../tests/persist13_late.py) |
| A record over 64 KiB could occupy a worker while it waited for the log writer. | The worker queues the serialized record whole. | [Check](../tests/persist13_large.py) |
| All replies could wait for unrelated log writes, even PING under the default policy. | The wait depends on the sync policy and on which data a reply reveals. See [reply rules](../README.md#aof-replies-and-recovery). | [Check](../tests/persist13_gate.py) |
| An older save could bring back keys removed by FLUSHALL. | With save rules enabled, even ASYNC saves the empty database before reporting success. The deletion stands if that save fails. | [Check](../tests/v13_image_live.py) |
| The first change to a key could wait for a snapshot or rewrite to reach it. | The server retains the old value within the memory available to the save. | [Check](../tests/persist13_save.py) |
| Client tracking could leave a cached key stale after lazy expiry. | Expiry invalidates the tracked key. | [Check](../tests/v13_d_w1_reap.py) |
| A busy script could leave a connection without invalidations after DISCARD or EXEC. | Later reads check the current transaction state. | [Check](../tests/srvfix.py) |
| Messages could arrive after the last UNSUBSCRIBE or RESET acknowledgement, displacing later RESP2 replies. So could invalidations that CLIENT TRACKING sends to a RESP2 client by REDIRECT. | The acknowledgement follows the messages already queued for delivery. | [Check](../tests/srvfix.py), [beside a flood](../tests/message_order.py) |
| A client with CLIENT TRACKING that waited in XREAD BLOCK could miss every later change of its streams. What changed while it waited was announced before the reply, and nothing followed it. After a FLUSHALL in that time this was always so. | Whatever the result may lack is announced again behind the reply. | [Kept results](../tests/message_order.py), [every order of the steps](../tests/tracking_loss_model.py) |
| The server could use freed memory and crash: an XREAD BLOCK of a tracking client was waiting for its turn, a script made its worker answer BUSY to it, and the client left. | The answer gives back what the read had claimed. | [Refused reads](../tests/first_tracker.py) |
| On a RESP3 connection with subscriptions, a message could stand inside the reply of an EXEC that contains SUBSCRIBE, UNSUBSCRIBE or PUBSUB, in the place of the next command's reply. Messages that came during such an EXEC could be lost. | Messages follow the reply of the EXEC. | [Replies beside a flood](../tests/message_order.py) |
| On hosts with many CPUs, worker allocation alone could exhaust a small container's memory before the first write. | Startup estimates the added cost of workers against 1/32 of the available memory. With a simulated 512 MiB limit on C3, the default worker count fell from 128 to 13 and mean empty RSS from 636 to 32 MiB. | [Machine tests](../tests/machines.py), [conditions](PORTABILITY.md#what-the-fixtures-establish) |
| Several servers with CPU quotas could pin all their workers to the same first CPUs on a shared host. | Automatic placement leaves the allowed CPU mask intact when quota or memory limits the worker count. | [Worker affinity](../tests/machines.py), [placement](PORTABILITY.md#how-many-workers-start) |
| A connection could retain 220 KB after reading 64 replies of 1,500 bytes and running a transaction. | Once a [silent client](design/reply-memory.md#what-a-silent-client-keeps) has been idle for more than two whole seconds, the worker can release spare storage as soon as pending work and buffer pins permit. | [Silent clients](../tests/netfix_idle_buffers.py) |
| Each shard kept at most 4 MB of reusable blocks from old versions, even when writes repeatedly needed more. | Recent demand determines how much storage the shard keeps for reuse. | [Kept blocks](../tests/v13_inplace_unit.cc) |
| With `read-local 1`, a connection's pipelined MGETs were taken from its input one per pass, each with a pass and a reply packet of its own. | The local reads behind an MGET are taken with it and answered together. With eight keys and 32 commands in flight per connection, one server took 4.4 million MGETs a second in place of 1.05 million. | [Local reads](design/session-reads.md), [pipelines](../tests/own_reads.py) |
| Workers skipped prefetching keys for MGET, MSET, scripts and transactions when the shard held fewer than 1,024 keys. | Workers prefetch the data for those keys regardless of shard size. | [Staged prefetch](../tests/ex_weave_unit.cc), [measurements](CONSTANTS.md#the-derived-values-against-fixed-ones) |

### How multi-key commands use time and memory

A worker counts the keys of outstanding groups and, in the default engine,
scatter reads such as MGET. It tries two amounts of work and keeps room
for a whole batch. Reads can use that room while a save or FLUSH bars
groups. Strict readers keep their own limit on snapshot slots. See
[multi-key commands](design/multi-key-commands.md#how-much-may-be-open)
and `multikey_window` in [INFO](info.md).

A worker groups the keys of a multi-key command by destination worker.
DEL, UNLINK and MSETNX can claim, check and change their keys in one visit.
These operations still have to wait for conflicting commands.

### Cost of writes to large collections

SMOVE, LMOVE, LSET, LTRIM, LINSERT, multi-member GEOADD and BITFIELD SET
can avoid making a full working copy of an existing value. That does not
make them constant-time. LINSERT may search the whole list, LSET may have
to walk to the index, LTRIM removes the discarded elements and GEOADD
updates the sorted index for each member. Growing or repacking a value can
copy data. A reader or save may still need the old value and the append-only
log can record the whole result. See [copying cases](#known-limitations),
[command checks](../tests/v13lin_unit.cc) and [repeated moves](../tests/collfix.py).

## Upgrade and rollback

1. Stop new writes. Record the old version, database count, shard count,
   routing hash and persistence settings. Verify the last save or rewrite
   and stop cleanly. Keep a separate backup of the configuration, ACLs,
   snapshot and entire AOF directory. Never run two writers on those files.
2. Remove split mode, ratio and automatic role changes. Remove FLIP from
   ACLs. The registry went from 245 names to 244, including aliases.
   Remove the [retired tuning options](configuration.md#upgrading-to-13),
   even when set to zero. `embed-budget` is one of them; how long a string may
   be to be stored with its key is now the live setting
   [`embed-max`](configuration.md#object-encoding-and-string-layout), in bytes. Each worker now serves clients and owns data.
   Key balancing stays on by default. Client balancing is on now too, and
   `client-lb 0` turns it off. Local reads, strict order and long-read
   reordering default off.
3. Start with the same native files. Keep the writer's shard count for
   older data. Automatic recovery reads the stored layout before assigning
   workers, even if the CPU count changed. A conflicting explicit layout
   fails. Check `thread_cpus`, `fused_threads`, `shards`, `shard_owners`
   and `net_io` in [INFO](info.md). Check data and persistence status
   before reopening traffic. Monitoring must not expect the
   [removed fields](info.md#fields-removed-in-13).
4. To roll back to 1.2.1, stop 1.3 cleanly and use the 1.2.1 configuration
   with the complete native files. Either version can load the other's files.
   The [file compatibility test](../tests/old_files.py) loads the four
   1.2.1 fixtures in 1.3. We also wrote fresh fixtures with 1.3 using
   `--write` and loaded them in 1.2.1 using `--files`. In both directions
   all keys matched on first load and after further writes and a restart.
   Keep the backup for recovery. Restoring it discards later
   changes unless they are reconciled separately. These files are specific
   to TomoKV.

After a dirty exit, preserve the original files before attempting recovery.
Use the published manifest and all the segments it names. With
`aof-load-truncated yes` only an incomplete final increment tail can be
discarded. An older damaged segment, missing required file or inconsistent
generation needs investigation: [`--check-aof`](design/check-aof.md) says what is
damaged and what a cut would lose. Do not splice segments or use an interrupted
save as a new base. A new increment on disk alone proves no publication.

With `appendfsync always`, a log write error terminates the server. This
also applies during the first rewrite. If the server stays up after a write
or sync failure, preserve the live database if possible.
Restore storage, allow automatic repair or request BGREWRITEAOF and check
both writer and rewrite status. A replacement must publish its manifest
and sync the directory. A failed repair leaves the write refusal in force.
A forced stop can lose data. A nonzero exit or an `UNCERTAIN` reply needs
reconciliation before resubmission. See the [six AOF reply rules](../README.md#aof-replies-and-recovery)
for dependent reads, PUBLISH and FUNCTION exceptions.

### Monitoring changes

Remove these names from dashboards and alerts. They reported a fixed value
or described a path the server no longer takes. Here `N` is a worker number.

| Area | Removed from INFO | What to use now |
| --- | --- | --- |
| Process | `io_threads_active`, `latest_fork_usec` | Check `thread_cpus` and `pin_threads` for placement and INFO persistence for save status. |
| Key prefetch | `ex_weave_gate_skips` | Prefetch no longer depends on shard size. `ex_weave_object_prefetches` counts hints for object headers. |
| Replication | `connected_slaves`, `master_failover_state`, `master_replid2`, `master_repl_offset`, `second_repl_offset`, `repl_backlog_active`, `repl_backlog_size`, `repl_backlog_first_byte_offset`, `repl_backlog_histlen` | TomoKV has no replicas or replication backlog. `role` and `master_replid` remain available. |
| Strict order | `strict_order_waits_unfinished`, `strict_order_waits_watermark`, `strict_order_local_inline_hits`, `strict_order_local_inline_fallbacks` | `strict_gate_checks` and `strict_gate_parks` count checks and waits at execution. |
| Reordering | `reorder_retired`, `reorder_shadow` | Check `reorder` and the change in `reorder_permuted_runs`. |
| Long reads | `long_yield_rule`, `long_yield_rule_0_slices`, `long_yield_rule_1_slices` | `long_yield_rule_2_slices` counts slices under the current rule. |
| Replies | `wb_rule`, `wb_partial_byte_escape`, `wb_thread_N_partial_byte_escape` | `wb_groups_formed` counts arrival groups. `wb_partial_sends` counts partial sends. |
| Receiving | `net_io_recv_adaptive_threads`, `net_io_recv_adaptive_to_single`, `net_io_recv_adaptive_to_multishot`, `net_io_recv_adaptive_single_recvs`, `recv_adaptive_thread_N` | The server no longer switches receive modes this way. |
| Receive ring | `stalled` and `pinned_bytes` in `recv_ring_thread_N` | `pinned_bytes` in `recv_blocks_thread_N` still counts pinned capacity. |
| Idle workers | `spin_passes` and `shortened` in `idle_thread_N` | Check parks and wakeups in the same row. New there: `awake_passes` and `wake_ns`, see [idle and pass counters](info.md#idle-and-pass-counters). |
| Local reads | `read_local_defer_quota`, `read_local_fallback_order_fence`, `read_local_order_fence_opens`, `read_local_hash_fallback_order_fence` | `read_local_defer_lane_full` counts deferrals for lack of room. Ordering is per key. |
| Scripts and SORT | `script_onewave_arrival_parks`, `script_wave_inline_runs`, `sort_deref_refusals`, `sort_deref_escapes` | `script_wave_claim_arenas` counts claim arenas. `sort_deref_lookups` counts keys read. |
| Balancing | `lb_thread_mode`, `lb_foreign_op_frac`, `tomokv_keylb_transition_refused`, `tomokv_keylb_capacity_refused` | Read `thread_mode` in INFO server. See the shard and client movement counters in [INFO](info.md). |

## Changes in behavior

A client with large unread replies can retain borrowed storage. That storage
counts toward `maxmemory-clients`. When the server must make room it closes
the eligible connection holding the most memory and logs the decision.
`CLIENT NO-EVICT ON` protects a connection from this eviction. See the
[reply memory checks](../tests/reply_memory.py).

| Surface | Boundary and observable result |
| --- | --- |
| CLIENT TRACKING | Each command, script or EXEC gets the pubsub hard limit in encoded invalidation bytes. Exact fit keeps individual keys. One byte over can flush the entire cache. Check `tracking_flush_fallbacks`. |
| Keyspace notifications | A separate limit of the same size covers encoded event frames across all fragments. Keep the complete prefix. Count the first excess event and the rest in `notify_events_dropped` and `notify_events_dropped_bytes`. |
| OBJECT IDLETIME | With maxmemory enabled and a non-LFU policy, the idle time in seconds. With `read-local 1` other workers do not report every use; the answer can then be up to 256 seconds too small. With no limit a live key reports zero. LFU rejects the command. |
| DEL and UNLINK of several keys | The reply counts exactly the keys that this command removed, also while other clients write or remove the same keys. Earlier versions could count one key for two clients. The command now claims its keys first, as a transaction does. That takes time: DEL of four keys by turns with MSET of four keys completes 12% fewer commands a second than in 1.2.1 one at a time, and 37% fewer with 16 in flight. DEL of one key is as fast as before. |
| CLIENT KILL, CLIENT PAUSE, ACL SETUSER, ACL DELUSER, ACL LOAD | The reply comes after the commands that other connections had under way: for KILL those of the connections it closes, for the others those of all. What the caller reads next can no longer change through them, and no command admitted under the old rights is still to run. Earlier versions answered PAUSE and the ACL changes at once. A blocked command is not waited for; it is checked again when it is served. Queued in MULTI these commands answer with their EXEC, and the time of a pause still runs from its arrival. See [what the reply covers](KNOWN-ISSUE-client-pause.md). |
| AOF without its manifest | With `appendonly yes` the server refuses to start when its append-only directory holds a base, or an increment with records, and no manifest. The message names the directory and the files. Earlier versions started empty, or from an older dump, and moved the files aside. Redis starts empty. A first increment standing alone still needs no manifest, and a directory without data files starts empty. See [the check](../tests/persist13_manifest.py). |
| WAITAOF | With AOF on and `appendfsync no`, even `WAITAOF 1 0 0` returns `ERR WAITAOF cannot be used when appendfsync is no: local sync is disabled.` |

The two byte limits default to 32 MiB. Zero removes the limit. Both use
the setting at command entry. Receiver limits apply independently.
See [examples](../README.md#differences-from-redis).

## Redis compatibility

The target is Redis 7.4.10 within the supported command set. The following
comparison distinguishes command metadata, accepted syntax and results.

### Differences from Redis 8.8.1

| Feature | TomoKV 1.3 behavior |
| --- | --- |
| SET | NX, XX, GET, EX, PX, EXAT, PXAT and KEEPTTL are available in valid combinations. IFEQ, IFNE, IFDEQ and IFDNE are unsupported. Without GET the ordinary key flags are OW and update. Redis 8 comparison predicates read the old value. |
| Elapsed SET deadline | `SET k v PXAT 1` can report set and expire, then expired on collection. The plain erase path can omit the expired-key increment. Redis 8 counts an expiry and emits only del for a previous key, nothing for a missing key. |
| BITOP | AND, OR, XOR and NOT are supported. DIFF, DIFF1, ANDOR and ONE are absent. |
| Hash deadlines | HEXPIRE, HPEXPIRE, HEXPIREAT and HPEXPIREAT retain denyoom. Place one optional NX, XX, GT or LT before the final FIELDS count and names. Do not append the condition. HTTL and HPTTL lack the newer nondeterministic_output metadata tip. |
| Sorted sets | ZUNION, ZINTER and their STORE forms accept SUM, MIN and MAX aggregation. COUNT aggregation is absent. |
| Streams | XADD supports NOMKSTREAM and trimming by MAXLEN or MINID. KEEPREF, DELREF, ACKED, IDMP and IDMPAUTO are absent. XINFO STREAM omits producer and duplicate counters. XREADGROUP does not support CLAIM. |
| GEO | The stored endpoint score and the text of the decoded coordinates are separate. Longitude 180 at minimum latitude scores 2⁵³. Latitude at its upper endpoint with longitude −180 scores 2⁵². GEOPOS and WITHCOORD trim a fixed 17-place fraction. Redis 8 uses its general double formatter. |

### Command results and diagnostics

- XREAD accepts several streams. XREADGROUP takes exactly one stream and
  one ID or `>`. Even `XREADGROUP GROUP g c STREAMS a b > >` returns
  `ERR Unbalanced 'xreadgroup' list of streams: for each stream key an ID or '>' must be specified.`
  before delivery. BLOCK and NOACK do not lift this restriction. A group or
  consumer named STREAMS is data. Key extraction follows the parsed options.
  For an odd XREAD tail the error lists `ID, '+', or '$'` as in 8.8.1.
  Redis 7.4.10 says `ID or '$'`.
- Numeric SORT rejects empty, leading-space and embedded-NUL weights before
  STORE changes the destination. A missing BY weight counts as zero.
  Nonzero subnormals are valid. A constant BY disables sorting even with a
  later BY. Binary pattern token search stops at the first NUL. A recognized
  suffix or hash field keeps its bytes. `SCAN 0 TYPE ""` matches no keys.
  Omitting TYPE removes that filter.
- ZSCAN can return `0.10000000000000001` for an expanded set where compact
  storage and ZSCORE return `0.1`. A failed LSET can leave a compact encoding
  where Redis promoted the object. The sign of a score of -0 is lost in the
  compact form, as in Redis. ZRANGESTORE with BYSCORE or BYLEX of a result
  above the compact limits keeps it for every member, Redis only for the later ones.
  Compare values and replies separately from OBJECT ENCODING.
- BITFIELD with OVERFLOW FAIL uses the negotiated null for each failed
  increment. RESP2 uses a null bulk string and RESP3 uses its null type.
  XRANGE and XREVRANGE validate bounds and key type even for a nonpositive
  COUNT. A null and an empty array are different results.
- COMMAND GETKEYS and GETKEYSANDFLAGS use argument positions. Counts,
  option names and stream IDs are not keys. COMMANDSTATS aggregates by
  parent, with integer `calls` and `rejected_calls`. It omits child rows.
- MEMORY STATS returns a flat RESP2 sequence or RESP3 map. Counts and byte
  fields are integers. It has `shard.N` totals, no nested `db.N` maps,
  `peak.allocated` or `startup.allocated`. The optional allocator ratio is
  a RESP2 bulk number or RESP3 double. MEMORY DOCTOR treats fewer than
  128 keys as little data and active/allocated above 1.5 as high. Without
  allocator data it assumes 1.0. These heuristics cannot diagnose actual
  memory pressure.

### Scripts and transactions

A script can call reviewed direct commands on one key. Only the one-key
forms of DEL, UNLINK, EXISTS, TOUCH and PFCOUNT pass the multi-key check.
MGET, MSET, COPY, PUBLISH, blocking calls, nested scripts and transaction
control are excluded. So are database selection and swaps, whole-database
enumeration, random-key routing, configuration and general administration.
The connection-local exceptions are PING, ECHO, TIME, LOLWUT, ROLE, LASTSAVE,
COMMAND and PFSELFTEST. OBJECT and PFDEBUG have direct handlers. The script
workbench cannot supply OBJECT IDLETIME or FREQ.
See the [allow list](../src/cmd/script_allow.h).

EVAL caches up to 500 evictable scripts. SCRIPT LOAD keeps a script,
including one already cached by EVAL. A worker runs the body of a function
library when one of its functions is first called there. A failing library
need not stop unrelated functions. Library load and restore have a 500 ms
deadline; the first use on a worker has none. A native call
can delay a timeout or kill. Before applying cross-shard changes, the server
can return `ERR cross-shard script staging limit exceeded` for copying
inputs or `ERR cross-shard script workbench limit exceeded` for the private
execution. Neither is a successful write.

While a script is busy, WATCH answers BUSY: it has to reach the workers of
its keys. Redis accepts it.

A changed WATCH key aborts EXEC with a null reply. An ACL refusal is a
permission error. The permission of a waiting command such as BLPOP is
checked again when data for it arrives: a client that has lost it meanwhile
gets the permission error and takes nothing. If its wait ends by a timeout
or by CLIENT UNBLOCK, the reply is the usual one.
A queue-time error can lead to EXECABORT. An execution error can occupy
one element of the EXEC reply while siblings succeed. Valid FLUSHDB,
FLUSHALL, DEBUG RELOAD and DEBUG LOADAOF are excluded from transactions.
A malformed FLUSH can queue a syntax error instead.

### Scope of the compatibility tests

The [Redis 7.4.10 selection](../tests/redis_tcl_passing.json) covers 50 of
135 Tcl files. The other 85 test replication, cluster mode, modules, TLS,
Redis's own files on disk, or its logs, buffers and process. In the 50 files
the selection takes every test that always passes here and names 261 exclusions,
each with its reason: 139 need a missing feature, 100 meet a documented difference,
14 look inside Redis, and 8 depend on timing, on the test setup or on an
excluded test. Per mode it expects 2,196 OK events across 2,067 distinct file
and test name pairs. In 11 files the runner takes the `external:skip` tag off
29 named lines whose tests need only an empty server. It allows four setup
errors: two for an unsupported scripting DEBUG operation, one for disabling the
AOF snapshot preamble in stream group setup, and one FLUSHALL before the login
in the authentication tests.

In the multiple-section INFO test, TomoKV uses `master_replid` to check
whether the replication section is present. The fixed `master_repl_offset`
field was removed. The Redis run keeps the upstream assertions.

Two replication-buffer wrappers report OK after skipping their inner
server blocks. Neither executed an assertion body. No count of executed
assertions follows by subtracting two. Repeated cases retain their
multiplicity. Isolated pub/sub and slowlog checks still have to run.
The slowlog EXEC check needs a fresh setup. The WATCH and SMOVE case needs
both keys on one shard. Failure to obtain that placement within 128 fresh
starts fails the armed check. See the [test controls](../tests/redis_tcl_test.py).

Only eleven selected files are byte-identical in Redis 8.8.1. A separate
[wire comparison](../tests/v13_wire_live.py) covers both releases.
It checks error timing, nulls, stream parsing and exact bytes. The reference
runs omit TomoKV-specific checks. The Tcl selection does not certify Redis 8.

## Known limitations

- Some loads are slower than in 1.2.1. They are listed [above](#slower-than-121) with what we know about the reasons.
- When an EXEC contains the UNSUBSCRIBE of a channel (RESP3), messages that
  were already on their way can follow its reply. Redis sends them before.
- Default MGET sees an atomic MSET whole. It can still mix separate writes
  or briefly miss another client's completed write. Use EXEC or a script
  for a common read point. Strict MGET can require further collections,
  the last one with claims. A claim can make a write that needs eviction
  fail with OOM.
- At the memory limit a write that its own shard's keys cannot make room for
  is lent the room, and other shards then evict for it. Until they have, for a
  few turns, the server holds that much more than `maxmemory`.
- With `noeviction`, a write whose size is known in advance can be refused
  before it would exceed the shared `maxmemory` budget. Redis refuses only when it is above already, and then serves the
  write that crosses the limit.
- A deadline costs about 65 bytes beside a key whose name is longer than seven
  bytes: its entry in the calendar, a place in the registry, and a copy of the
  name. `INFO` shows the sum as `expiry_calendar_bytes`. One million keys of 16
  bytes with values of 32 take 92 bytes each, and 159 with a deadline (Redis 7.4:
  115 and 151).
- A command that does not say how much it adds (a push, HSET, APPEND) can bring
  its shard above the limit once, as in Redis; the next one is refused or evicts.
- With the append-only file on, a command that changes a key logs the key's whole
  value, whatever its type: one HSET on a hash of 100,000 fields writes 2 MB and
  takes 5 ms, and so do APPEND, SETRANGE and EXPIRE on a large value, XACK and
  XREADGROUP on a long stream, and RENAME. A small value costs little. Earlier
  versions do the same. Prefer many small collections to a few large ones when
  the log is on. A logged value above 64 KiB is in memory a second time,
  serialized, until the writer has written it. A command that changes nothing
  logs nothing. MULTI logs every key that one of its write commands names, and a
  script that writes logs all of its KEYS.
- With `read-local 1` a hash view can contain at most 8,192 fields. The
  reader copies at most 64 KiB at a time. Larger replies go to the worker
  holding the hash, where the read can pause. That worker builds views as
  reads pay for them. A write can discard an unfinished view.
- While a slow read waits, a write over several keys leaves an old version of
  each key. When they have used up half of the free memory, further writes over
  several keys wait for the read (`atomic_version_waits` in INFO).
- With `read-local 1` a write replaces the published value so that another
  worker cannot see part of a change.
- Some writes still copy the object first, 9 to 59 ms with 100,000 elements or a
  string of 10 MB. Inside EXEC these are transactions whose keys are on several
  shards, that hold a script call or a command with several keys, or that write
  a key which another client watches or a script or transaction still works on,
  and every EXEC with `maxmemory`, `appendonly`, `read-local` or `strict-order`
  on or while a save is running. Outside EXEC it is a write that changes a part
  of an object, other than a move between shards, if a transaction, an MSET or
  such a move has just written to the key and a read of several keys that began
  before that is still going on. The first write to an object while a save is
  running copies too, and so does changing bits of a large bitmap with
  `read-local 1`. A script whose keys are on several shards copies the value of
  every key it names, 60 to 80 ms with two lists of 10 MB. The worker answers
  nobody in this time.
- Each worker has its own Lua interpreters. It runs the body of a function
  library once, when one of its functions is first called there: that call
  takes as long as the body, on every worker. What a library keeps between
  calls it keeps per worker, so a counter in a library counts each worker's
  calls. Redis runs the body once, at FUNCTION LOAD, and has one state.
- Small differences from Redis stay: SLOWLOG and ACL LOG keep their length per
  worker, and SLOWLOG has an entry for EXEC but none for MULTI or for what a
  script calls. MONITOR shows SELECT with the database before the change, and a
  command of a transaction only if MONITOR began before that command was queued.
  `SLOWLOG GET` with too many arguments is refused when MULTI queues it. An ACL
  LOG row that a script causes has no client line, and `cmd=` in the others can
  name the command before. Commands that move keys between shards (RENAME,
  LMOVE and others), MGET and MSET cannot be called from a script.
- A key whose lifetime has ended stays until somebody looks at it, for some milliseconds at most. For a command that
  writes over such a key two events differ from Redis: a STORE command without a result, in a transaction whose keys are
  all on one shard, sends `expired` and not `del`, and PFMERGE sends its `keymiss` before `expired`, not after it.
- When the source of a RENAME between shards reaches the end of its lifetime while the command runs, the server starts
  the command again. An MSET or MSETNX that writes the same key in that moment can send its `expired` event twice or not
  at all, and `expired_keys` in INFO can count it twice.
- Notifications describe changes in order **per key**. Events on different
  keys can arrive in a different order from the commands. With `--atomic 0`,
  the parts of a command spanning several shards take effect separately and
  their events may arrive out of order. An MSET being decided as the first
  subscription takes effect can also race with another change to its key.
  Delivery is best effort under memory pressure. A command under way while
  `notify-keyspace-events` changes sends all of its events, some or none. Both channels of one
  database share a worker. See [event ordering](design/keyspace-events.md).
- Redis's own tests show these differences too:
  - A transaction or push can make several blocked clients ready, or one client
    on several keys. Across shards they are served in any order. A blocked
    BLMOVE or BRPOPLPUSH can still be moving the element after the push was
    answered.
  - An expired hash field is gone at once: HLEN, HDEL and HSCAN no longer see
    it. Redis 7.4 counts it until its expiry cycle has removed it.
  - An incomplete large argument can reserve several times its length in
    receive storage. With one byte missing from a 1 MiB argument, CLIENT LIST
    showed 4 MiB of combined `qbuf` and `qbuf-free` in both engines. Allow for
    that capacity when setting `maxmemory-clients`.
  - FLUSHALL with a save schedule does not reset `rdb_changes_since_last_save`.
    Redis saves at once and sets it to 0.
  - BGREWRITEAOF inside EXEC starts at once and says `started`. Redis starts it
    after the transaction and says `scheduled`.
  - LATENCY records the event `command` only, not `expire-cycle` or `fork`.
- UNLINK and every flush detach data before physical reclamation. Readers
  and replies that are still being sent can retain old storage, and that
  storage stays charged until they are done. No flush waits for a client
  to read. But FLUSHALL and FLUSHDB without ASYNC answer when their memory is
  free. During a save or a log rewrite that is when it has read what they
  removed: 1.0 to 1.3 s for 2 million keys of 100 bytes. ASYNC answers at
  once, and only the next flush waits. Redis ends its save at a FLUSHALL.
  Exact XTRIM, XADD MAXLEN without LIMIT, XSETID and
  XINFO STREAM can take linear time. A scan cursor is no snapshot.
- A SCAN call serves one shard. A full iteration takes at least one call
  for every shard, also of an empty database; Redis needs one call there.
  With `--databases 1`, in strict mode and inside EXEC, a call also returns
  after ten table slots for every key asked for: few keys in large tables,
  as after a flush, then take many calls.
- RANDOMKEY with `--databases 1` and strict order favours shards that hold
  several keys while their tables are almost empty: 3,000 draws over ten
  keys gave between 237 and 388 of each. The code of 1.2.1 draws in the
  same way.
- Connections held back by CLIENT PAUSE cost their workers a little in every
  pass: 3,000 of them 4% of one CPU.
- A slow native call or a long unsliced command can delay other work.
  A load that shifts back and forth faster than a transfer pays for
  itself stays where it is. A worker all of whose shards have dearer
  commands than those of its peers, on equal cores, gets no relief.
- The [earlier save refusal](RELEASE-1.1.md#known-limitations) was once
  reported as unreproduced. A busy balancer could cause it. Saves can now
  withdraw a pending shard transfer. A competing client move can still
  cause a short refusal. Check save status before assuming a new backup.
- [Earlier limits](RELEASE-1.2.1.md#known-limitations) include epoll. The
  CLIENT PAUSE race named there is closed; [its page](KNOWN-ISSUE-client-pause.md)
  lists what the reply still does not cover. A command already issued
  before a close may still take effect. Push delivery across workers has
  no global order. The current [configuration inventory](configuration.md)
  distinguishes active settings from stored compatibility values.
