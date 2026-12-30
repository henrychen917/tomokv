# Memory held by slow clients

A reply can keep both output buffers and values borrowed from the store
alive. Counting just the buffers makes the largest slow reader invisible.
Closing the next connection to request memory could punish a client with
a single small reply.

When room runs out, the server accounts for the pending reply as a loan
and asks every worker for current holdings. Once all have reported, it
returns unused memory to the allocator and checks available space again.
If space is still short, it selects the largest eligible holder. A client
with CLIENT NO-EVICT is protected from this selection. Output limits for
an individual connection still apply.

Each worker reports its connections once for the round. A transfer must
respect the round to avoid counting a connection twice or missing it.
Closing a connection removes the debt only as its storage is released.
This matters for zero-copy sends, whose last completion can follow close.
A flush detaches data without waiting for the peer to drain its socket.

[`v13_clientmem_model.py`](../../tests/v13_clientmem_model.py) explores the reporting and selection order.
[`v13_clientmem_live.py`](../../tests/v13_clientmem_live.py), [`reply_memory.py`](../../tests/reply_memory.py) and [`flush_slow_reader.py`](../../tests/flush_slow_reader.py)
exercise actual connections. The motivating case left a client holding
1 GB of unread replies while clients asking for a page were closed.
The live check identifies which client went away and checks the log.

## What a silent client keeps

A timer visit can free spare buffers after more than two whole seconds of
silence. It first checks that no output is pinned and that all dispatched
requests have retired. The visit runs on the connection thread outside a
move. A late completion can still own a buffer even when the socket has
stopped sending data. The completion wakes the worker so it can check
again.

A connection that had read 64 replies of 1,500 bytes and run a transaction
could retain about 220 KB indefinitely. Releasing the reply storage and
transaction buffers removes that idle cost. Some slot storage stays
available for reuse. [The retirement fixture](../../tests/execretain_unit.cc)
checks 120 orders of events. [The live check](../../tests/netfix_idle_buffers.py)
compares a used connection after silence with a fresh connection.
