"""Complete, separately armed observation intervals around existing battery work.

Assertions and workloads run unchanged. A witness must be wholly contained in
one interval: reducers never join events across a stop/re-arm boundary. This
keeps unrelated stress sections from overflowing the finite trace buffer.
"""
from contextlib import contextmanager
from functools import wraps
import json
from pathlib import Path
import time


class Windows:
    def __init__(self, observe, directory, mask, pid):
        self.observe = observe
        self.directory = Path(directory)
        self.directory.mkdir(parents=True, exist_ok=True)
        self.mask, self.pid = mask, pid
        self.current = None
        self.index = 0

    def start(self, name):
        if self.current is not None:
            raise ValueError('nested lottery observation interval')
        self.index += 1
        base = self.directory / f'{self.index:04d}-{name}'
        record = dict(pid=self.pid, trace=str(base.with_suffix('.trace')), name=name,
                      stopped=False)
        self.observe('DEBUG', 'LOTTERY', 'ARM', self.mask, record['trace'])
        self.current = base, record

    def stop(self):
        if self.current is None:
            return
        base, record = self.current
        self.current = None
        try:
            record['stopped'] = self.observe('DEBUG', 'LOTTERY', 'STOP') == b'OK'
            if not record['stopped']:
                raise ValueError('lottery interval did not stop cleanly')
        finally:
            base.with_suffix('.json').write_text(json.dumps(record, indent=2) + '\n')

    @contextmanager
    def interval(self, name):
        self.start(name)
        try:
            yield
        finally:
            self.stop()

    def decorate(self, function):
        @wraps(function)
        def wrapped(*args, **kwargs):
            with self.interval(function.__name__):
                return function(*args, **kwargs)
        return wrapped

    def snapshot_sleep(self, seconds):
        # Use the battery's existing quiet delay; observe its final 10 ms and
        # the following SAVE. No extra delay, server hold, or relaxed assertion.
        lead = min(seconds, .01)
        time.sleep(seconds - lead)
        self.start('save')
        time.sleep(lead)

    def save(self, command):
        if self.current is None:
            raise ValueError('SAVE without the preceding observation interval')
        try:
            return command('SAVE')
        finally:
            self.stop()
