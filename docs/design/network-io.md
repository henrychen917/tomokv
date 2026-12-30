# Receiving requests and sending large replies

Input space follows what the connection can consume. The parser can
accept a partial argument without reserving all the bytes declared by
the client. A full command window stops dispatch. Buffer and ring space
increase with demand. A refused receive must remain eligible when space
returns, including with epoll where no new readiness edge is guaranteed.

## A send turn

The output queue retains the order and offset of every reply, including
borrowed values. Offer only a prefix to the kernel. Advance by the number
of bytes accepted, keep the suffix queued and let another connection
run. On a short write the remaining offset is the next starting point.
After acceptance the kernel can still hold a reference to borrowed
storage. Only the completion releases that reference.

The first large offer uses a gather of pages. The measured cost of a
page and the cost of ordinary sends size subsequent offers. A full offer
can adjust the estimate. An ordinary group that fits stays together.
Otherwise one large value could occupy a worker for the duration of an
entire send. A socket with bytes left must get another turn even if it
stays writable.

## What a subscriber may have unsent

Before a message is posted to the worker of its subscriber it takes room there
(`PubSubInbox` in [`pubsub_event.h`](../../src/core/pubsub_event.h)). The room of a worker is half of the
lowest pubsub limit in `client-output-buffer-limit`, which makes 4 MiB by default. Without room the publisher
waits: PUBLISH is answered when its messages have their place.

A pass sends one turn to a client. A subscriber with more unsent output than that keeps the room of its messages
until its socket has taken the bytes (`PubSubRoom`). So the limit never closes a client that reads as fast as it
can, however much is published, unless one message alone is larger than half of the limit.

A socket that has taken nothing since the last pass is full. Its client then gives up a turn of its room in each
pass, and its output may grow by as much, up to the limit, which closes it as in Redis. So a slow client does not
keep the room from the others. When its socket has room again, this surplus is sent before it gets new messages.

A worker that publishes gets at most half of the room that is free, so the next one finds room too. For the rest it
stands in line. When half of all the room is free it is dealt out to those in line, in equal parts but no less than a
whole message each. One part stays free for who comes. When a message does not fit, the next deal is due and begins with
it: there it goes whatever its size. A deal is also due when as much as half of the room has come back and gone to others
while somebody waited. Until then who comes leaves half of the room free. So everybody in line gets room, also beside a
flood without a pause.

The lines of MONITOR come on top. A worker that has one waits while the room of a monitor's worker is full. After the
next deal it may send one, however full the room is again. So neither the lines nor the messages can keep the other
waiting for ever. The connections of the waiting worker keep their turns ([scheduling](worker-scheduling.md)).

[`v13_room_model.py`](../../tests/v13_room_model.py) goes through every order of these steps,
[`pubsub_room_unit.cc`](../../tests/pubsub_room_unit.cc) checks each rule and then all of them in random steps, and
[`v13_delivery_live.py`](../../tests/v13_delivery_live.py) sends bursts that are larger than the limit.

## A message between replies

A client can have subscriptions, or CLIENT TRACKING, and send other commands on the same connection. A message goes
behind the replies of all commands before it:

- A command in which the client waits (BLPOP, WAIT) has no reply yet and does not hold the message back, as in Redis.
- The reply of a transaction is one frame. Messages that come while it runs its SUBSCRIBE, UNSUBSCRIBE or PUBSUB follow
  that reply. They are not lost with it when the client wants no replies.
- What has come before the end of a subscription stands before the confirmation of the UNSUBSCRIBE or RESET. A RESP2
  client would take a later message for the reply to its next command.

Messages never overtake each other. [`message_order.py`](../../tests/message_order.py) sends the same pipelines in silence
and beside floods of messages, and wants the same replies and every message that a PUBLISH has counted.

## Short replies from large collections

For a small positive ZRANDMEMBER count on an expanded sorted set, try
distinct live slots before paying for a shuffle of ranks. Each live slot
names one node. A hole favors no live node. A collision or exhausted
probe budget discards the whole private sample before any output and
uses the rank shuffle. Every successful ordered sample has the same
probability under uniform draws. Negative counts still allow repeats.

[`v13_b3s_unit.cc`](../../tests/v13_b3s_unit.cc) enumerates partial completions across a loan, refusal
and close. [`v13_netfix_model.py`](../../tests/v13_netfix_model.py) checks buffer lifetimes.
[`netcmd_zset_unit.cc`](../../tests/netcmd_zset_unit.cc) requires all six ordered pairs on three nodes.
In three shared-machine loopback rounds with one worker and eight
connections, median rates for counts 2 and 10 went from 606,000 to
914,000/s and 269,000 to 441,000/s respectively. Those observations
describe sampling. Send-path measurements require the network.
