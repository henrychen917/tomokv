# When a cached reply is out of date

A client with CLIENT TRACKING keeps what it has read until it is told that the key has changed. Whatever
order the steps come in, a value that it still holds must be current, or the word must be on its way.

A read leaves a claim when it is dispatched and settles it when its reply is final. A change takes a number,
and the entry of a reply has a number that is never too high. If a change has a higher one, the client is
told. The word leaves after the change can be read. Told earlier, a client would drop its copy, read
the old value again and keep that. [`tracking_loss_model.py`](../../tests/tracking_loss_model.py) has the proof, goes through every
order of the steps, and shows for each rule what is lost without it.

## A client that waits

A command can have made its claim and still wait for its turn. If it is answered without being run then, because a script
keeps its worker busy, the answer gives the claim back.

In `XREAD BLOCK` a client waits for minutes. What changes meanwhile is told at once, in front of the reply that is still to come.
So this word says nothing about the result: that can be fixed on the workers of its streams already, and the
next change is told before the reply goes out. A word to a client that is blocked therefore does not count for its read,
and whatever the result may lack is told again behind the reply. The same holds for a FLUSHALL in this time. A BCAST client
hears of every change by its prefixes and makes no claims, except for a read in which it is blocked. It can hear of a change
once too often, but not once too rarely. [`message_order.py`](../../tests/message_order.py) has clients wait while their streams change
in eight ways.

## The first client

While nobody uses tracking, no worker reports what it changes. When the first client switches it on, each
worker learns that at a moment of its own. A write over two keys can have changed one of them without a report
by then and show itself later. A client that has read that key in between is never told. So its OK has to wait
until no such write is left:

1. The workers take over the new setting. From then on each reports what it changes.
2. When all of them have done so, the **fence** is raised for this period of tracking.
3. Each worker looks at its connections once and notes the writes that are posted and not over. Those that come
   later are reported by all workers.
4. When the noted writes are over **and can be read**, the worker says that none is left in this period.
5. When all workers have said so, the client gets its OK.

The end of a write wakes the worker of its connection anyway. A `BLPOP` that finds nothing does not end: it can write no more
once it waits in the lists of its workers. So the last worker that puts it there wakes the worker, if that one still has to give its word.

A period has the number of the configuration that began it. The last client can go and another one come
before a worker has looked, and what it has said about the earlier period counts for nothing then.
Only writes that have been posted are noted. They end without any further command being read, so somebody who stops
all connections and waits for them, as SWAPDB does, cannot wait for this in a circle. The next clients find
all workers reporting and wait for nobody.

[`first_tracker_model.py`](../../tests/first_tracker_model.py) goes through every order of these steps with three writes, two workers
and two periods: 16,411 states. No value stays old, and everybody comes to an end. Without the wait, the fence, the
period or the look at what can be read, it finds a value that stays old. [`first_tracker.py`](../../tests/first_tracker.py) does the same to a
server: slow scripts keep its workers busy, and MSET, DEL, transactions and scripts over two keys are half done when the
client comes. In 1.2.1 nearly a third of the values that it kept stayed old. Then it cuts off clients in the middle of their
reads, and none of them may still be counted. At last a `BLPOP` is the write that is under way: the OK has to come as soon as it waits.
