"""Source reversion controls; production inputs are never edited."""
import pathlib
import shutil
import sys
kind = sys.argv[1]
root = pathlib.Path('build/scriptwave-' + kind)
shutil.copytree('src', root / 'src', dirs_exist_ok=True)
if kind == 'slots':
    p = root / 'src/cmd/scatter_engine.inc'
    s = p.read_text()
    s = s.replace('struct alignas(64) TxnGroupSlot', 'struct alignas(8) TxnGroupSlot')
    s = s.replace('static_assert(alignof(TxnGroupSlot) == 64 && sizeof(TxnGroupSlot) % 64 == 0);', '')
elif kind == 'arena':
    p = root / 'src/cmd/script_escalation.inc'
    s = p.read_text()
    old = 'attempt->claim_keys.emplace_back(dest, key.n, key.ns);'
    assert s.count(old) == 1
    s = s.replace(old, 'attempt->claim_keys.push_back(key);')
else:
    raise ValueError(kind)
p.write_text(s)
(root / 'stamp').touch()
