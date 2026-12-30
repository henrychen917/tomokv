"""Check C2 in locally regenerated copies, including a missing adapter."""
import tempfile
from pathlib import Path

import r7shadow_sync as sync


def verify():
    core = sync.ROOT / 'src/core'
    bodies, declarations = sync.envelopes()
    sync.base.update(core / 'reorder.cc', bodies, False)
    for owner, name in [('IoLoop', 'io_loop.h'), ('ExLoop', 'ex_loop.h')]:
        declaration = ''.join('    ' + line + '\n' for line in declarations[owner].splitlines())
        sync.base.update(core / name, declaration, False)
    strict = sync.strict_envelope(bodies)
    sync.update_strict(core / 'strict_order_r7.inc', strict, False)
    with tempfile.TemporaryDirectory(dir=sync.ROOT / 'build') as folder:
        for name, expected, check, marker in [
            ('reorder.cc', bodies, sync.base.update, 'account_period.audit(idle.start_ns())'),
            ('strict_order_r7.inc', strict, sync.update_strict, 'if (strict_read_dispatch_entry(*this, conn, *op, consumed)) {'),
        ]:
            source = (core / name).read_text()
            assert source.count(marker) == 1
            path = Path(folder) / name
            path.write_text(source.replace(marker, ''))
            try:
                check(path, expected, False)
            except ValueError as error:
                assert 'stale' in str(error), error
                print('ok regenerated', name, 'rejects missing', marker)
            else:
                raise AssertionError(f'{name} accepted missing {marker}')


if __name__ == '__main__':
    verify()
