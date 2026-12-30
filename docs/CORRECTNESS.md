# Correctness: what is promised, and how it is checked

This page collects what TomoKV promises about the order and the atomicity of commands, and
describes the search that looks for histories that break it. The search lives in
[tests/history](../tests/history). A part of about a minute runs in the gate; the numbers
below come from long runs.

## What is promised

The full text is in [ARCHITECTURE.md](ARCHITECTURE.md#ordering-and-atomicity), the settings are in
[configuration.md](configuration.md#session-ordering). In one place, and in the words that the
checker implements:

**Always**

1. *Real time.* A command that was answered before another was sent comes before it, across all
   connections.
2. *One moment.* A command that writes, a transaction and a script take effect at one moment
   between their call and their reply, or not at all (`-OOM`, `EXECABORT`, a refused script).
   Nobody sees half of one.
3. *The replies are those of Redis* for the state at that moment.
4. *WATCH.* An EXEC whose watched key was changed after the WATCH does nothing and answers nil. An
   EXEC may also answer nil when a write to a watched key was still under way when WATCH was sent.
   A change is never missed.
5. *A lifetime ends once.* When one command has found a key's time up, no later one finds the key. What a transaction that
   writes, a script or a command over several keys that writes has found alive lives until that unit takes effect. If one of its
   keys ends before, or a field of a hash that it has looked at, it starts over. A transaction fails if a key that it watches
   has ended by the moment at which it judges the others. In the default order one kind of command can still find a key of which another connection has been
   told that it is gone: a read that was under way by then. The two disagree for as long as that read takes.
   In strict order whoever is told that a key has ended sees everything that found it alive
   ([one clock](design/versions.md#one-clock-in-strict-order)).
   These units judge by one earlier moment, in both orders: one that claims whole shards (FLUSHALL, a transaction that writes and
   has KEYS), a transaction with CONFIG, FUNCTION or DEBUG SLEEP, SORT with BY or GET and STORE, a unit with more than 256
   keys, and one that has started over once for each of its keys, because others renew them all the time or fields of a hash
   end one after another.
6. *A saved file is one moment.* What a BGSAVE writes is the state of all keys at one moment between its call and its reply.
7. *No cache stays old.* A client with CLIENT TRACKING may keep a reply until it is told that one of its keys has changed. When a
   reply that it holds is out of date, the word comes ([how](design/client-tracking.md)).

Messages that one connection sends to one channel reach each subscriber in the order of its PUBLISH commands.

**Default order** (`--strict-order 0`)

8. Commands of one connection keep their order if they name the same key, or if one of them takes the
   whole keyspace or is a transaction. Others may take effect in any order.
9. "In default mode a write can be acknowledged while other clients' snapshot reads cannot see it yet,
   for as long as another atomic commit is in flight." So a write has two moments. It takes effect
   for every writer between its call and its reply. It is *shown* to the reads of other connections at
   the same moment, or later than its reply while other commits follow each other without a gap. A commit
   is a transaction or a script, also one that only reads, or a command that writes several keys. What
   is shown is shown to everybody, on each key in the order of the writes.
10. A connection reads its own writes, and never finds an older version of a key than it has found before.
11. A read of several keys outside of a transaction or script may look at each key at a moment of its own.
   It still sees all of an atomic command or nothing of it.

**Strict order** (`--strict-order 1`)

8. Commands of one connection keep their order if they name the same key, if both may write, or if one
   of them takes the whole keyspace, blocks, or is a transaction.
9. A reply means that the write is visible to everybody.
10. A read of several keys sees one moment.
11. Whoever sees a write sees everything that came before it, also a command over several keys that only read the key.

**Reads that take more than one step.** Nearly every command reads what it needs from a shard in one step, and nothing
else runs on that shard meanwhile. These come back to a shard, or go to several, and other commands run between their steps:

| Commands | What holds their steps together in the default order |
|---|---|
| MULTI/EXEC and scripts that only read, over several shards | Every shard keeps the keys that they name before the moment is drawn at which all of them read: a write leaves the old value behind |
| SORT and SORT_RO with BY or GET (the source, then the weights, then the values) | One read point for all steps. A shard keeps what was read there until the last step that comes to it: a write over several keys leaves the old values behind |
| Whatever writes after it has read: STORE forms, RENAME, COPY, MOVE, SMOVE, LMOVE, PFMERGE, BITOP, MSETNX, DEL and pops over several keys, transactions and scripts that write | Claims on their keys: others that write them wait, others that read them see the older version. (With `--atomic 0` only transactions and scripts.) |
| KEYS and RANDOMKEY on a large shard | The worker does nothing else until its steps on the shard are over; over several shards one read point |
| SINTER, SUNION, SDIFF, ZINTER, ZUNION, ZDIFF, LCS, SORT, and long replies of one key (LRANGE, SMEMBERS, HGETALL ...) | All values are taken in one step and copied in slices. Meanwhile a write to one of them makes a copy |

SCAN, HSCAN, SSCAN and ZSCAN promise no common moment for a whole pass. With strict order the reads above run as a
transaction that only reads: they collect, and then check that no key has changed, or they hold claims.

**After a crash** with `appendonly yes` ([reply and recovery rules](../README.md#aof-replies-and-recovery))

- Strict order: everything whose reply waited for the log is there (`appendfsync always`: whatever was
  answered, also after a power loss; `everysec` and `no`: whatever was answered, after the end of the
  process alone). What is there is the beginning of one legal order: no write without the writes that it
  followed or saw.
- Default order with `appendfsync always`: whatever was answered is there. Of the writes without a reply
  each may be there or not, whole.

## How it is checked

A *history* is what a few clients saw: for each command when it was sent, when its reply came, and the
reply. The question to a history is: is there an order of its commands that keeps the rules above and in
which every reply is right? If there is none, the server has broken a promise.

- **Programs.** A generator ([program.h](../tests/history/program.h)) writes small programs: 2 to 6 clients,
  3 to 6 keys on chosen workers and shards, 20 to 60 commands in pipelines, two or three kinds of commands
  in the middle of each. Values are told apart, so that a lost or doubled write shows. The driver
  ([hunt.cc](../tests/history/hunt.cc)) runs a program on one clock, reads every key at the end and asks the
  checker. A program that fails is made smaller until nothing can be left out.
- **The model** ([model.h](../tests/history/model.h)) is a small Redis for six keys: strings, lists, sets,
  hashes with lifetimes of fields, sorted sets, streams with groups, HyperLogLogs, scripts (also by EVALSHA and FCALL), MULTI
  and WATCH, blocking pops, messages, two databases and lifetimes. It knows every command that names more than one key.
- **The checker** ([checker.h](../tests/history/checker.h)) searches as Wing and Gong (1993) with the memory of
  Lowe (2017): take a command whose predecessors are all taken, let it act on the model, go back when a reply does not
  fit, never try the same set of commands with the same state twice. The search is exact: it ends with an order, or with the
  proof that there is none. Beyond a limit of steps a history counts as undecided, never as passed.
  [lag.h](../tests/history/lag.h) does the same for the default order with all that rules 9 to 11 leave open.
- **Commands without a reply** (their connection was closed, or the server was killed) may have happened or not.
- **The clock.** The checker gives a lifetime 6 ms of play, because each worker reads its clock once in a pass.

Rare orders are made common: several servers share a few CPUs, so that a worker is stopped in the middle of
something; the DEBUG hooks delay steps between workers; shards move, BGSAVE and BGREWRITEAOF run, connections are
killed or go to another worker, the memory limit and the append-only file go on and off beside the histories; the tables grow and
shrink with keys that nobody else names; values of 50 KB and collections of thousands of elements make one command take many
steps; collections change their encoding at two elements. A long run is given every mode of the server and their combinations, since each
has paths of its own; without a list `run.py` takes the six plain ones.

Moments that chance rarely meets have a program of their own that waits in the right place: [sorts.py](../tests/history/sorts.py) for
the steps of SORT, [held.py](../tests/history/held.py) for lifetimes that end while a unit waits for its claims,
[startover.py](../tests/history/startover.py) for units that start over because of that (once done, once told, and they end),
[logswitch.py](../tests/history/logswitch.py) for the append-only file that goes on and off beside writes,
[strict_seen.py](../tests/strict_seen.py) for writes behind a command that is decided and that nobody can see yet (strict order),
[strict_hidden_lifetimes.py](../tests/strict_hidden_lifetimes.py) for lifetimes that end behind one.

Three things are checked besides the replies:

- *Saved files.* A second server starts on the file of a BGSAVE, and what it holds enters the history as one look at all keys.
- *Caches.* Every second client uses CLIENT TRACKING and keeps what it has read. At the end each reply that it was not told to
  forget has to be what the server answers.
- *Rest.* When all is over, a SET makes no version of its key. So nobody has forgotten to let go of what it had reserved.

[crash.py](../tests/history/crash.py) kills the server with SIGKILL about twice a second under eight such drivers, starts it
on its log, and lets each judge the history that was under way together with what the keys hold now.

## Does the checker see what it should?

- *Redis has to pass.* Redis 7.4 behind the same driver, judged as fully ordered: 226,000 histories with 7.5 million
  commands over all kinds of commands, blocking pops, streams, lifetimes, killed connections and the memory limit: none
  without an order.
- *The checker against itself.* [selftest.cc](../tests/history/selftest.cc) judges 69 histories by hand (the litmus table of
  [strict order](ARCHITECTURE.md#strict-order) and every fault found so far), compares the search with trying every order on
  thousands of small histories, right and wrong ones, and puts faults into right ones.
- *Old faults.* On images from before a repair it finds the lost MSET (v1.2.1), the half seen FLUSHDB, the skew of a script
  and a transaction and the crash of a save again, most of them in seconds.
- *A wrong expectation fails.* The server with `appendfsync everysec`, judged as if replies waited for the log, breaks the
  rule in 46 of 112 histories over a kill.

## What was run

The server of this release, 30 December 2026: 15,275,437 random histories with 529,889,098 commands. Every history
fits a legal order, except for 3,725 in which the search was given up after its limit of steps, and every command got
its reply, none of them late. In the second half connections went from one worker to another beside the histories,
3,254,019 times. 1,741,770 replies held by clients with CLIENT TRACKING were compared as well. A further 4,688,772
histories with 1,963,144 such moves ran in the seven modes with strict order, with the same result.

| Server | Histories | Commands | Histories while connections move | Commands | No legal order | Given up | No reply |
|---|---:|---:|---:|---:|---:|---:|---:|
| default | 383,839 | 13,437,160 | 443,643 | 15,367,201 | 0 | 311 | 0 |
| `--strict-order 1` | 557,649 | 19,229,516 | 654,430 | 22,679,624 | 0 | 137 | 0 |
| `--read-local 1` | 416,588 | 14,514,281 | 438,926 | 15,265,376 | 0 | 299 | 0 |
| `--reorder 1` | 403,328 | 14,083,418 | 465,436 | 16,183,509 | 0 | 325 | 0 |
| `--databases 1` | 473,357 | 16,269,383 | 509,948 | 17,597,976 | 0 | 320 | 0 |
| strict order, epoll, read-local, reorder, one database | 606,453 | 20,800,503 | 659,811 | 22,514,450 | 0 | 163 | 0 |
| `--net-io epoll` | 440,909 | 15,272,669 | 452,309 | 15,849,363 | 0 | 307 | 0 |
| `--read-local 1`, `--reorder 1` | 446,408 | 15,656,893 | 459,746 | 15,874,759 | 0 | 317 | 0 |
| strict order, `--read-local 1` | 542,674 | 18,781,361 | 569,520 | 19,637,092 | 0 | 138 | 0 |
| strict order, `--reorder 1` | 501,873 | 17,564,996 | 577,086 | 19,930,423 | 0 | 151 | 0 |
| strict order, `--databases 1` | 576,430 | 19,484,169 | 641,249 | 21,842,567 | 0 | 159 | 0 |
| strict order, `--net-io epoll` | 551,041 | 18,994,623 | 626,013 | 21,594,878 | 0 | 141 | 0 |
| `--atomic 0` | 598,230 | 22,028,266 | 692,459 | 25,229,502 | 0 | 499 | 0 |
| `--appendonly yes` | 384,134 | 13,185,223 | 419,112 | 14,351,882 | 0 | 299 | 0 |
| strict order, `--appendonly yes` | 377,434 | 12,846,550 | 405,402 | 13,821,485 | 0 | 159 | 0 |
| **together** | 7,260,347 | 252,149,011 | 8,015,090 | 277,740,087 | 0 | 3,725 | 0 |

The program of the morning of the same day (`92f3218efd`) had passed 13,264,459 histories without moving connections.
Two replies came late there, after 24 and 67 ms: one thread of the server was busy in the kernel for that time, and
compilers ran on the same machine. A profiler has caught such waits. The kernel waits for the lock of its page
allocator, while other programs give back much memory. Without these programs none was seen.

## What it found

Each of these faults left a small program in [programs](../tests/history/programs), which the gate replays. Many were in
released versions; the [release notes](RELEASE-1.3.md#repairs-since-121) name those. Others arose and ended in the work on 1.3.

| What went wrong | Programs |
|---|---|
| An update lost: an APPEND beside MSETs on its key | `append-in-mset`, `append-in-mset-strict` |
| Two scripts, or a script and a transaction, each missed what the other had written | `skew-script-and-exec`, `skew-two-scripts` |
| Half of a command seen: by SORT with BY or GET, by XREAD BLOCK, by a DEL beside FLUSHDB, by an MGET that came alone, by a read behind a write of its own connection | `sort-get-torn`, `exec-half-seen-alone`, `sort-by-torn`, `xread-block-exec`, `xread-block-rename`, `xread-block-trim`, `flushdb-in-part`, `own-on-group`, `own-on-group-del`, `own-on-group-exec`, `own-on-group-xread`, `own-other-key-mget`, `own-one-shard-mget`, `strict-own-write-over-script` |
| Pops from several keys, waiting or not, looked at the keys at different moments | `pops-lmpop`, `pops-lmpop-four`, `pops-zmpop`, `pops-blpop`, `pops-brpop`, `pops-blmpop`, `pops-bzmpop`, `pops-bzpopmin`, `pops-woken`, `pops-woken-two`, `pops-woken-move`, `pops-put-down-again`, `watch-pop-several`, `pops-swapdb`, `pops-swapdb-parted`, `pop-first-key-claim-taken-out` |
| A client that waited at several keys went back to an empty one for ever, first in line at the others | `wait-called-in-vain`, and [those steps by hand](../tests/v13_waiters_unit.cc) |
| nil at the end of a wait, though an element lay there | [the end of a wait](../tests/wait_end.py) |
| WATCH: an EXEC that ran although its key was gone, by a FLUSHALL beside a DEL, or had changed, by an EXEC that was just being decided | `watch-flush-beside-del`, `watch-swap-behind-own-write`, and [transactions sent into that moment](../tests/watch_decided.py) |
| A read found an older value than the command before it on its connection | `script-then-read`, `source-then-read`, `strict-copy-then-read`, and [every such command before every read](../tests/strict_seen.py) |
| Lifetimes: a key was there, gone, and there again | `exec-one-instant`, `expired-and-back`, `expired-for-one` |
| Strict order: two moments in one transaction that only reads, when KEYS stood beside a key whose time was up and which somebody set again | `keys-while-set-again` |
| Strict order: a write seen before a command that it had come behind; a command that nobody answered; a server that ended itself | `strict-behind-unit`, `strict-behind-unit-incr`, `del-beside-waiting-read`, `exec-beside-waiting-pop` |
| CLIENT TRACKING: a client that was not told of a change, or was told before it could read the new value | `cache-two-reads`, `cache-read-that-waits`, `cache-flush-while-waiting`, and [a test that holds a commit open](../tests/v13_tracking_shown.py), and [the first client that comes](../tests/first_tracker.py) |
| Saves: a crash, a circle of waits, a key missing in the file, a wrong count beside a save, a late reply | `save-exec-rename`, `save-long-list`, `save-write-before-read`, `save-pfcount`, `save-waiting-pops`, `exec-del-beside-save`, `late-save-beside-exec`, `save-beside-long-reads`, [Saves beside early ends](../tests/save_beside_ends.py), [commands that wait for all workers](../tests/admin_storm.py) |
| A connection that did not find its own write: an INCRBY in place, then a FLUSHDB of somebody else, then a GET | [every reader at every read point](../tests/versions_unit.cc) |
| Messages of one connection in another order, when CLIENT KILL closed a different one | [messages while others are closed](../tests/message_order.py) |
| Events switched on under a transaction or script: replies 5 s late | [switched on and off](../tests/switch_events.py) |
| Single replies: a key named twice by KEYS, RANDOMKEY without a legal key, PFCOUNT refused at the memory limit | `keys-names-twice`, `randomkey-in-exec`, `pfcount-at-limit` |

## What it does not cover

- With `--atomic 0` only what is promised there: commands on one key, and reads that may look at each key by itself.
- A whole pass of SCAN, the order of pushes of different kinds among each other, TLS.
- More than six keys or seven connections in one history. Wider commands (MSET of hundreds of keys) have their own tests.
- Power loss: the kill takes the process, not the kernel. What `fsync` promises is checked by the tests of the log.
- Machines with another memory model than x86, and more than one NUMA node.
- The search shows the presence of faults, not their absence. The argument that waits cannot form a circle is in
  [key claims](design/key-claims.md), with a model that tries every order of steps.

## How to run it

```
tests/history/run.py --binary build/tomokv --minutes 10 --jobs 4 --cpus 0-15      # the plain modes in turn
tests/history/run.py --binary build/tomokv --minutes 10 --cpus 0-15 --saves       # and each saved file is read back
tests/history/run.py --redis /path/to/redis-server --minutes 1                    # Redis itself
tests/history/crash.py --binary build/tomokv --minutes 5 --cpus 0-7               # kills
tests/history/gate.py --binary build/tomokv --cores 0-3                           # the part in the gate
tests/history/sorts.py 6379 10                                                    # SORT with BY and GET alone
build/history-hunt 127.0.0.1 6379 --replay tests/history/programs/skew-script-and-exec.txt --tries 1000
build/history-hunt check default FILE                                             # judge a recorded history again
```

A report holds the program, what each client saw with its times, how far an order goes, and the commands that contradict each
other. `--hooks`, `--side handoff,bgsave,rewrite,oom,pause,log,kill,grow,shrink`, `--cache` and `--mix` choose what happens in and
beside the histories; `run.py` goes through them by turns. With `--clients` it moves connections between workers, which needs a
server built with `-DTOMO_TEST_CLIENT_MOVE`. A defect that is known and open has a name in `run.py` (`OPEN`) and is described in the checker as narrowly as possible, so that it
hides nothing else; its small program in [programs](../tests/history/programs) carries a line `# open:` until it is repaired.
