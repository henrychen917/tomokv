# What a recovered file can contain

A restart can see a prefix of the append-only log. A transaction, a script
or a write on several shards counts only when its final marker is present.
Every frame built on that change must follow the marker. Otherwise a power
loss could keep an increment and discard the value it incremented.

A worker records the dependency even when a command only **reads** the shard.
COPY and the STORE forms can read in one place and log somewhere else.
The log writer holds later frames in order and writes a group's marker with
its last part. Cutting the file before the marker then also cuts the work
that needed the group. A complete prefix can still lose recent replies
according to the configured sync policy.

In the strict engine a single command can also span frames on one shard.
An incomplete sequence at a crash is discarded. The boundary written on
restart must end that partial sequence for the next restart too.

## Room to finish

Producers reserve room for work in progress, including data waiting behind
an undecided group. The writer returns that room when it finishes. Keep a
way for the work at the front to finish or the queue could fill with work
that depends on it. The available queue time follows how quickly the writer
drains it. In a comparison with 40 MSET clients, reducing queue time from
half a second to 5 ms reduced the backlog from 90 MB to 10 MB.

A worker whose frame is refused says that it waits, looks once more and goes
to sleep. Whoever makes room wakes it. There are two ways to make room. The
writer takes a frame, or a write has returned and shows that the device is
fast enough for a worker to have more frames under way.

## The cut of a rewrite

The old log must remain usable until the base, increments and manifest that
replace it are ready. Arrange the file and directory syncs outside the
interval in which workers stop to establish the cut. A slow sync during that
interval would stop every client.

Changing `appendonly` at run time also has a boundary. Resolve the replies
waiting for the old log before closing it. Work that waits for the switch
must release anything the switch needs. Otherwise a FLUSH and a command
on several keys could wait for each other indefinitely.

## Checks

[`persist13_model.py`](../../tests/persist13_model.py) checks dependencies and waits. [`persist13_order.py`](../../tests/persist13_order.py) and
[`persist13_recovery.py`](../../tests/persist13_recovery.py) check recovered histories. [`persist13_room.py`](../../tests/persist13_room.py)
exercises pressure and [`persist13_logon.py`](../../tests/persist13_logon.py) switches logging under writes.
For file inspection see [checking a log](check-aof.md).
