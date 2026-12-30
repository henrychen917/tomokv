#!/usr/bin/env python3
"""Replay both BW12 CPU assertion failures and demand progress on the same boot."""
import argparse
from contextlib import closing, redirect_stdout
import io
import json
import os
from pathlib import Path
import sys
from unittest.mock import patch

import _lib
from rlhash_lane import boot
from strictplumb_live import counters
import strict_order_live


def check(port, pid):
    # Change only the idle witnesses' two pairs of process tick readings.
    # The blocking command, M reservation, gates and subsequent write are real.
    stat = Path(f'/proc/{pid}/stat')
    read = Path.read_text
    hz = os.sysconf('SC_CLK_TCK')
    ticks = iter([0, round(.3 * hz), 0, hz])

    def sample(path, *args, **kwargs):
        text = read(path, *args, **kwargs)
        if path != stat:
            return text
        head, tail = text.rsplit(')', 1)
        fields = tail.split()
        fields[11:13] = [str(next(ticks)), '0']
        return head + ') ' + ' '.join(fields)

    argv = ['strict_order_live.py', '--port', str(port), '--case', 'waiting-frame-does-not-spin',
            '--case', 'unfinished-frame-io-does-not-spin']
    log = io.StringIO()
    with patch.object(Path, 'read_text', sample), patch.object(sys, 'argv', argv), redirect_stdout(log):
        rc = strict_order_live.main()
    print(log.getvalue(), end='')
    failures = [json.loads(line) for line in log.getvalue().splitlines()]
    assert rc == 1 and len(failures) == 2 and next(ticks, None) is None, failures
    for row, cause in zip(failures, ('waiting IO consumed a busy CPU', 'owner/IO spun during M hold')):
        assert row['status'] == 'FAIL' and cause in row['error'], row

    with closing(_lib.Conn('127.0.0.1', port, timeout=3)) as ctl:
        try:
            keys = [f'cleanup:{i}' for i in range(256)]
            owners = {}
            for key, (_, owner) in zip(keys, _lib.shards_of(ctl, keys)):
                owners.setdefault(owner, key)
            assert len(owners) >= 2
            x, y = list(owners.values())[:2]
            before = counters(ctl)
            print('after failed idle check', before['strict_order_m'], before['strict_order_m_drawn'])
            assert ctl.must('MSET', x, 'x', y, 'y') == b'OK'
            assert ctl.must('MGET', x, y) == [b'x', b'y']
            after = counters(ctl)
            assert after['strict_order_m'] == after['strict_order_m_drawn'] > before['strict_order_m_drawn']
            assert int(_lib.info(ctl, 'clients')['blocked_clients']) == 0
            assert all('ticks_by_tid_cpu' in row['error'] for row in failures), failures
            print('PASS both alarms retained, no blocked client, fresh cross-owner write retired')
        finally:
            # A timed-out buffered reader cannot be reused to release the hold.
            with closing(_lib.Conn('127.0.0.1', port, timeout=3)) as cleanup:
                cleanup.must('DEBUG', 'STRICT-M-HOLD', 'off')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', required=True)
    parser.add_argument('--port', type=int, required=True)
    parser.add_argument('--cores', default='0-7')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    with boot(args.binary, args.port, args.cores, args.output, engine='uring',
              extra=('--strict-order', '1', '--databases', '1')) as process:
        check(args.port, process.pid)
