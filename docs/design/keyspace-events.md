# Ordering notifications for a key

With notifications enabled, each change takes a place in the sequence for
its key when its order relative to other changes becomes known. Running a
script is too early. An expiry between the script's read and its installation
must still be able to come first.

The server remembers the previous change when it reserves a place. Different
workers can send events in the opposite order. The worker delivering a
channel therefore holds a later event until its predecessor has passed.
Events for one destination can travel together. Matching patterns and
direct subscriptions must still give the same order for a key.

This is a partial order. A client cannot infer the order of changes on
unrelated keys from the order in which their messages arrive.

## Who decides that there is an event

The setting can change after a command has been read and before it runs. Each shard has its own copy of it,
and the worker that runs a transaction or a script decides with that copy, once for all of its commands.
Their events hang on the transaction or the script itself, because that is what retires and sends
them. So it reports exactly if its commands do. Before, a nested command could report although its root did not:
the events then hung on something that never retires, and every reply behind it waited for
`busy-reply-threshold`, 5 s by default.

## The end of a lifetime

A command that writes over a key whose lifetime is over sends `expired` before its own event, as Redis does.
A key can have several versions at once here, so the command asks them for the state of the key, which is the
newest decided one. The table cannot answer that. It may still hold the value of a command that was refused,
such as a `RENAME` whose value reached the end of its lifetime on the way.

The end is told once. A single write and a transaction are decided when they install their version, and a
command that holds claims keeps others away until it is decided. An `MSET` does neither. Its record therefore
notes until when it has told the ends of lifetimes, and a later command that finds the same state does not tell
it again. The `MSET` also asks a second time when its event has its place, because another one can have been
decided in between.

## Exceptions

* A command that is under way while `notify-keyspace-events` is switched on or off may send its events,
  some of them, or none.
* With `--atomic 0`, a cross-shard command can change a key before its
  notifications take their places. Single-key commands retain their order.
* The server keeps no sequence while nobody listens. A change in flight
  when the first subscription takes effect can miss its place.
* Lack of memory can drop notifications. Delivery counters record the drops.
  Notifications cannot serve as a durable log. An `MSET` that fails for lack of memory on one shard may have
  sent `expired` on another. That event can come again.

## Checks

[`switch_events.py`](../../tests/switch_events.py) switches them on and off beside transactions and scripts.
[`message_order.py`](../../tests/message_order.py) checks the events of one key while other connections are closed.
[`event_order_model.py`](../../tests/event_order_model.py) checks that delivery preserves predecessors.
[`state_over_model.py`](../../tests/state_over_model.py) goes through every order in which up to four commands meet
a key whose lifetime ends, and shows that each rule about it is needed.
[`keyspace_event_order.py`](../../tests/keyspace_event_order.py) compares notifications with changes observed
through keys, channels, patterns and counters. The five server checks
also compare the final state of a mirror built from events with the
database. [`v13_srvperf_model.py`](../../tests/v13_srvperf_model.py) checks the supporting service paths.
