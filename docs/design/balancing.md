# When a worker should give up work

Moving a shard shifts execution. Moving a connection shifts parsing and
reply work. Measure the two separately. A worker with little execution work
might already spend most of its time on connections.

The server compares consecutive intervals in groups of 32. A proposed move
must reduce the imbalance, fit in the recipient's spare time and leave the
sender useful work. Check the cost during busy passes too. An average alone
can hide long waits on the receiving side.

Estimate how much waiting the move would have saved over the observed
intervals, using the work that could actually move and the queues it would
leave. Require at least twice the cost of moving. Among eligible moves,
prefer the largest saving per unit of cost. A short spike need not justify
even one transfer.

## Shards and connections together

Each kind of move does what the other cannot. A shard takes the work on its
keys along. A key that is hotter than everything else stays, because moving
its shard would only move the problem. A connection takes its parsing and
its replies along, never the work on the keys. One comparison weighs both in
the same measure and picks what saves the most waiting for its price.
Connections leave only for the work that shards cannot take away. Otherwise
they would have to come back once the shards had left.

GET and SET 1:1 with Zipf 1.2, 16 workers, 1,024 connections, 16 in flight,
loopback, each time from a fresh start and after 8 seconds, median of two
runs (30 December 2026):

| `key-lb` | `client-lb` | Commands per second | p99 |
|---|---|---|---|
| 0 | 0 | 8.70 million | 3.21 ms |
| 1 | 0 | 9.71 million | 2.75 ms |
| 0 | 1 | 9.64 million | 3.07 ms |
| 1 | 1 | 11.20 million | 2.67 ms |

Alone, each brings 11 to 12%. Together they bring 29%, so both are on by
default.

## Connections over a network card

The packets of a connection arrive at one core, whoever serves it. If a worker
runs there, that is the connection's home. Served by another worker, a request
takes the time of two cores and waits in two queues. So the listener leaves a
connection at home until that worker has more than twice the work of the one
with the least, and then takes the one with the least.

The balancer keeps to the same limit. As long as both workers are within it, no
connection that has a home moves, wherever it is served now. An even load over a
network card therefore moves nobody, although the card's hash gives one worker
half as many connections again as another. Beyond the limit connections leave
by the rules above, until the worker has about twice the work of the least one.

With an even load even one single move costs something that lasts. 1,024
connections that begin together keep a rhythm: their requests arrive in groups,
and one interrupt serves several. Whatever stops a worker for some hundred
microseconds breaks this for good, be it a move or somebody's script of a few
milliseconds: interrupts rise by 6 to 10%, throughput falls by 1 to 2%. Without
any disturbance the same happens slowly, within about a minute. So this is
the usual state of a server in use, but a short benchmark shows the other one.

## Handoff

Stop dispatch to the old location, transfer responsibility and the state
used to find pending work together, then resume dispatch. A shard and its
pending queues must agree on the worker that can change it. A connection's
waits must follow it too. Leaving a wait at the old worker can strand a
client even if every later command is routed correctly.

[`v13_balance_proof.py`](../../tests/v13_balance_proof.py) checks the decision rules. [`v13_transfer_model.py`](../../tests/v13_transfer_model.py)
checks handoff schedules. The live matrix in [`v13_c1p_live.py`](../../tests/v13_c1p_live.py) checked
replies in 110 cases across fourteen kinds of traffic, both I/O backends
and configurations with local reads.
