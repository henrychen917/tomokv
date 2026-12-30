#!/usr/bin/env python3
"""Check all lottery insertion sites and reject a missing or duplicate seam."""
from pathlib import Path
import re
import shutil
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import lottery_build
import assert_map


def main():
    (ROOT / 'build').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='lottery-source-check-', dir=ROOT / 'build') as directory:
        root = Path(directory)
        # Let prepare() select its own build helpers from the isolated tree.
        for name in ('src', 'third_party', 'tools'):
            shutil.copytree(ROOT / name, root / name)
        for path in (ROOT/'Makefile', ROOT/'tests/lottery_hooks.h', ROOT/'tests/history/history.mk',
                     *ROOT.glob('tests/v13_*.mk')):
            target = root / path.relative_to(ROOT)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, target)
        saved = lottery_build.ROOT
        lottery_build.ROOT = root
        try:
            changes, _ = lottery_build.prepare(root / 'build/positive')
            # R0 retired the W11 depth helper and both FLIP boundary probes.
            inventory = len(changes), sum(change['count'] for change in changes)
            assert inventory == (61, 64), ('lottery insertion inventory changed', inventory)
            positive = root / 'build/positive'
            # Two different extracted sites in this parent must both survive.
            # Flattening a parent duplicates assertions in the map even if
            # compiling that translation unit alone still works.
            assert sorted(s.id for s in assert_map.scan(positive)) == sorted(s.id for s in assert_map.scan(root))
            io = str(lottery_build.cpp.read(positive / 'src/core/io_loop.h'))
            assert io.count('"config_io"') == 1 and io.count('"tls_input"') == 1
            # Claims and ORD2 are independent drivers. Only Makefile's
            # package includes belong in the copied production build tree.
            packages = re.findall(r'^include tests/(v13_\w+\.mk)$',
                                  (root/'Makefile').read_text(), re.M)
            assert packages and len(packages) == len(set(packages)), packages
            available = {p.name for p in (root/'tests').glob('v13_*.mk')}
            assert available - set(packages) == {'v13_claims_fixture.mk', 'v13_ord2.mk',
                'v13_const.mk', 'v13_execlin.mk', 'v13_b1_controls.mk', 'v13_f2_controls.mk'}
            assert {p.name for p in (positive/'tests').glob('v13_*.mk')} == set(packages)
            for name in packages:
                assert (root/'tests'/name).read_bytes() == (positive/'tests'/name).read_bytes()
            path = root / 'src/cmd/scatter_engine.inc'
            original = path.read_text()
            anchor = '/* TOMO_TOOL_ANCHOR lottery-read-fragment */'
            assert original.count(anchor) == 1
            for replacement in ('/* absent lottery anchor */', anchor + anchor):
                path.write_text(original.replace(anchor, replacement))
                try:
                    lottery_build.prepare(root / 'build/negative')
                except ValueError as error:
                    assert 'anchor' in str(error).lower(), error
                else:
                    raise AssertionError('broken lottery source anchor passed')
            print('PASS lottery: 61 anchors, 64 insertions, missing and duplicate seam rejected')
        finally:
            lottery_build.ROOT = saved


if __name__ == '__main__':
    main()
