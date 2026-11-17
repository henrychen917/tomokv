"""Live probe/push/claim conservation for the atomic-off lottery mover row."""
from collections import Counter
import threading

from _lib import Conn


def exercise(port, windows):
    def connect():
        return Conn('127.0.0.1', port)

    admin = connect()
    try:
        assert admin.must('CONFIG', 'GET', 'atomic') == [b'atomic', b'0']
        keys = [f'lottery:move:{i}' for i in range(128)]
        placements = admin.must('DEBUG', 'SHARDS', *keys)
        source = keys[0]
        destination = next(key for key, place in zip(keys, placements)
                           if place[1] != placements[0][1])
        for edge in ('LEFT', 'RIGHT'):
            admin.must('DEL', source, destination)
            initial = [f'{edge}:initial:{i}' for i in range(512)]
            pushes = {side: [f'{edge}:{side}:{i}' for i in range(2000)]
                      for side in ('LPUSH', 'RPUSH')}
            admin.must('RPUSH', source, *initial)
            errors, replies = [], []
            barrier = threading.Barrier(3, timeout=10)

            def push(side):
                client = connect()
                try:
                    barrier.wait()
                    for value in pushes[side]:
                        assert isinstance(client.must(side, source, value), int)
                except BaseException as error:
                    errors.append(repr(error))
                finally:
                    client.close()

            def move():
                client = connect()
                try:
                    barrier.wait()
                    for _ in range(2000):
                        value = client.must('LMOVE', source, destination, edge, 'RIGHT')
                        if value is not None:
                            replies.append(value)
                except BaseException as error:
                    errors.append(repr(error))
                finally:
                    client.close()

            with windows.interval('move_' + edge.lower()):
                workers = [threading.Thread(target=push, args=(side,)) for side in pushes]
                workers.append(threading.Thread(target=move))
                for worker in workers:
                    worker.start()
                for worker in workers:
                    worker.join(30)
                assert not any(worker.is_alive() for worker in workers), 'mover worker did not finish'
            assert not errors, errors
            remaining = admin.must('LRANGE', source, 0, -1)
            moved = admin.must('LRANGE', destination, 0, -1)
            expected = [v.encode() for v in initial + pushes['LPUSH'] + pushes['RPUSH']]
            assert Counter(remaining + moved) == Counter(expected), 'mover lost or duplicated a value'
            assert moved == replies, 'destination differs from the returned claimed values'
            assert replies, 'no move completed'
            print(f'LOTTERY mover {edge}: {len(replies)} exact claims; all {len(expected)} values conserved',
                  flush=True)
    finally:
        admin.close()
