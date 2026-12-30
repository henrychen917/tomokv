#!/usr/bin/env python3
"""Place successive connects on distinct allowed CPUs for the existing REDIRECT witness."""
from itertools import cycle
import os

import tracking_redirect


class PlacedConnection(tracking_redirect.Conn):
    cpus = cycle(sorted(os.sched_getaffinity(0)))

    def __init__(self, *args, **kwargs):
        prior = os.sched_getaffinity(0)
        try:
            os.sched_setaffinity(0, {next(self.cpus)})
            super().__init__(*args, **kwargs)
        finally:
            os.sched_setaffinity(0, prior)


if __name__ == '__main__':
    tracking_redirect.Conn = PlacedConnection
    tracking_redirect.main()
