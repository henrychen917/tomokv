# When a worker can sleep

A connection blocked in BLPOP or XREAD need not be parsed again until a
key, a timeout or a client action changes its state. Register the wait
before releasing the last opportunity to observe the event. A connection
transfer carries its wait and deadlines with it.

A sender publishes the item before setting the destination's ready bit.
It performs the atomic update even if the bit appears set. A receiver
takes the bit before examining the queue and restores it for work left
over. Before sleeping it announces that it is parked, fences and checks
all sources of work again. A sender that must wake a parked worker rings
its doorbell. The kernel also reports socket and file completions.

## Refusals

A full queue leaves the item with its sender. Register interest in space
and look again before parking. Returning space then either satisfies that
look or wakes a registered waiter. An allocation failure while queuing a
completion leaves a notice on the receiving worker's writeback group.
Its sleep check includes the group even when there is no other work.

## The end of a save

The worker that writes a save sleeps when it has taken every frame. A worker
reports that it is through one pass after its last frame, so the writer can
be asleep by then with only the footer to write. The last worker to report
wakes it, and the writer checks for this case before it sleeps
(`SnapshotManager::owner_left` and `footer_due`). Without the wakeup a save
ended at the next cron beat, up to 100 ms late, and a SWAPDB waiting for it
was answered then. [`save_ends.py`](../../tests/save_ends.py) checks it with one busy worker.

## The beginning of a log rewrite

Only the writer of the log can begin a rewrite, and it is asked for on another
worker: by BGREWRITEAOF, by CONFIG or by the size of the log. Whoever asks rings
the writer (`AofManager::request_rewrite`). It can be too early for the writer as
well: a save, a CONFIG or a move of clients or shards has to end first, and none
of them rings it when it does. So while a request stands, the writer looks again every
millisecond (`rewrite_waits`). Without these two a BGREWRITEAOF on a server
that had rested for ten seconds began only when something else woke the writer.
[`idle_times.py`](../../tests/idle_times.py) checks it.

A log that has failed is repaired by the writer, too, a second later. A worker that
finds no memory for a record lets it fail, and rings the writer (`AofManager::fail`).

A time can also pass between the last look of a worker and its sleep. Whoever gives a
time to the sleep therefore does not drop it because it has gone by, but because a look
has begun after it (`writer_deadline_ms`, `idle_deadline_ns`).

## A flag with nothing behind it

The kernel queues finished work for a ring and raises a flag
(`IORING_SQ_TASKRUN`) after that, if the queue was empty. A worker that enters the
kernel between the two steps takes the work, and the flag stays up with nothing
behind it. Only an enter that finds work lowers it. If the flag counts as
work, the worker goes on computing until something else arrives, which takes
seconds on a quiet server. With one sender this happened once in 200 to 5,000 messages.

So a raised flag is good for one enter. If that brings nothing and leaves the
flag up, the flag is spent (`Ring::note_task_flag`): it no longer keeps a worker
awake or interrupts a long command. Work that comes behind a spent flag cannot
raise it again, and need not. A wait looks at the queue itself before it
sleeps, and the executor's ring, on which nobody waits, gets one enter in
every pass while its flag is up. [`v13_task_flag.cc`](../../tests/v13_task_flag.cc) goes
through every order of the steps of two senders and a worker. With this rule the
worker sleeps after at most three looks; without it there are orders after which it
never does. The test repeats this on a real ring.

## Awake for those who wait

Two kinds of commands wait here for a step of another worker: a transaction that
stands in line at a key of this worker, and a command of one of its own connections
whose parts are with other workers, like MGET, MSET and EXEC. If this worker sleeps,
the step has to wake it, and whoever waits for the step waits for that too. If it
stays awake, it uses CPU time for nothing until the step comes, and nobody knows when
that will be.

So each worker measures what a wake-up takes, from the message to its first look.
With nothing else to do it stays awake for that time once for every command that
waits here, and then it sleeps (`AwakeSpell` in
[`step_wait.h`](../../src/core/step_wait.h)). Time of the worker and time of a
command count the same. In a line everybody waits for the next step, so each of them
counts. The commands of its own connections come back one by one, and a wake-up
delays only the next of them, so together they count as one.

The time is for one wait. It starts anew when a wait has ended here, and not when
other work comes in between: a long script elsewhere does not keep a busy worker
awake for as long as it runs. The time counts as idle, so the balancers see a worker
with room.

**One line.** Let N commands wait in one line, let a wake-up take C, and let the
next step come when the worker has been without work for T. If T is at most N·C,
the worker is awake and has spent T, and nothing costs less. If T is longer, it has
spent N·C, and the wake-up costs the commands another N·C. The best choice, to sleep
at once, costs them N·C. So the rule costs at most twice the best choice, and no
fixed rule that does not know T can promise less.
[`v13_awake.cc`](../../tests/v13_awake.cc) compares every small case with the best
choice. A rule that starts anew after other work fails there.

**Several lines.** If the next step concerns only n of the N commands, because the
others stand in lines of their own, the bound is 1 + N/n times the best choice. The
worker cannot know which line moves next. It gives up idle time for that, never work:
whatever comes in ends the spell.

A command on one key that belongs to another worker does not count. That would need
one more number for every such command, and it would gain little: the answer is a
single step, and if the other worker sleeps, its own wake-up comes first.

So a worker sleeps at once on an idle server, and with commands on one key each. The
rule matters for transactions that want the same few keys, where the next step comes
microseconds after the last, and for commands over several keys while the other
workers are awake but this one has nothing else to do.
`INFO STATS` shows the short looks (`awake_passes`) and the measured time (`wake_ns`)
in `idle_thread_N`.

## Waits inside a command

Some commands wait for all workers before they answer: a save that begins, SAVE and a shutdown until the
file is written, CONFIG SET of `appendonly`, `port` or `bind`, and DEBUG SLEEP. Their worker makes no passes
meanwhile. What the others need from it would lie there until the command is over, and two such
commands could wait for each other. Three rules exclude that:

* **Whoever waits takes part.** Between two looks the waiting worker runs the parts of commands in its
  shards, moves the read points of its connections, the rest of a FLUSH that it admitted, the messages of a
  save and the records of the log (`take_part` in [`snapshot.cc`](../../src/snapshot/snapshot.cc)), whatever it waits
  for itself. The read points need a look at every connection, so they get a sixteenth of the worker's own time.
  Time in which the kernel ran somebody else is not counted: an interruption of 3 ms during a look would put off
  the next one by 45 ms, and everybody who waits for a read point of this worker with it.
* **Nobody holds a lock while it waits for others.** `ConfigLock` protects the table of settings and is held
  for moments. The turns of the CONFIG SETs that change something for all workers are a lock of their own
  (`ConfigChange`), which nobody needs in order to answer something else.
* **One loop works a line off, and each item leaves the line before it is handled.** Handling one can lead
  back to the same line: a message of a save starts the next step of the save; CLIENT KILL and a change of
  permissions close connections, and a closed subscriber writes to the homes of its channels. For messages between
  workers' rings ([`uring.h`](../../src/net/uring.h)) the inner call goes on with the next one. For pub/sub
  (`pubsub_drain_events`) it leaves everything to the loop that is at work, because that one still has older
  messages in hand, and messages of one connection must not overtake each other.

[`admin_storm.py`](../../tests/admin_storm.py) sends such commands from all workers at once, beside
transactions, scripts and reads, and wants an answer to each. [`v13_ring_line.cc`](../../tests/v13_ring_line.cc) and
[`message_order.py`](../../tests/message_order.py) check the third rule.
[`features_live.py`](../../tests/features_live.py) runs all features at once, in every mode: 40 clients send commands of every kind, others
listen to channels, events, MONITOR and invalidations, and somebody pauses and closes clients, changes settings, moves shards, saves and
flushes. Every command must be answered. At the end nothing may be counted any more for the clients that have gone, and no wake-up may be
missing.

## Waits inside the kernel

No doorbell ends a wait inside a system call. All threads share the table of
descriptors, which the kernel doubles when it is full. The thread that asked
then waits until every CPU has left the old table, which took 8 to 57 ms in
a server without other work. A process with one thread does not wait. So the
server takes a table for `maxclients` and its own descriptors before it starts its workers,
and `CONFIG SET maxclients` enlarges it on a thread that serves nobody
([`descriptor_table.h`](../../src/core/descriptor_table.h)). Before, this wait met the first FLUSHALL, which
opens small files on every worker to learn how much memory is left, and the
accept that needed descriptor 65, 129, 257 and so on. [`descriptor_table.py`](../../tests/descriptor_table.py) checks
the size of the table.

## Times

Sleep lasts until the earliest real deadline, including expiry, a blocked
command's timeout and scheduled persistence. Moving that deadline earlier
wakes the sleeper. Client maintenance rests after it has finished the work
that requires periodic visits. With no deadlines or events there is no
timer wakeup.

A key whose time has come can still have to stay: a transaction or script in strict
order keeps the keys it has read until its record is cleared away, and nobody
announces that. So the worker looks when the time has come and then every
millisecond, for one key (`calendar_step`) and for a whole shard
(`kept_expiry_ms`) alike.

## Proof and checks

In the atomic order, either the ready update precedes the last check or
the parked announcement precedes the update. In the former case the
receiver sees work. In the latter the sender can wake it. Skipping a
publication on the strength of an earlier observation loses that order.

[`v13_wakerule_model.py`](../../tests/v13_wakerule_model.py) follows the publications and checks 20 kinds of
deadlines. [`v13_refusal_model.py`](../../tests/v13_refusal_model.py), [`v13_cronrest_model.py`](../../tests/v13_cronrest_model.py) and
[`v13_connwait_model.py`](../../tests/v13_connwait_model.py) cover the other transitions. In the blocked-client
experiment, 5,000 sequential GETs beside 10,000 blocked clients consumed
0.09 CPU seconds, down from 7.56. Without blocked clients they took 0.10
CPU seconds. A worker that finds work nobody announced counts it. A look at
blocked clients that serves nobody is not counted. [`idle_times.py`](../../tests/idle_times.py) checks deadlines on both network backends.
