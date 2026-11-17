"""Emit finite negative controls restoring eager slot construction, never production switches."""
from pathlib import Path
import shutil
import sys
root = Path(__file__).resolve().parent.parent
out = Path(sys.argv[1])
arm = sys.argv[2]
if out.exists():
    shutil.rmtree(out)
shutil.copytree(root / 'src', out / 'src')
if arm == 'tasks':
    path = out / 'src/exec/masked_queue.h'
    old = '::new (raw) std::byte[bytes];'
    new = 'std::uninitialized_default_construct_n(reinterpret_cast<T*>(raw), count);'
else:
    assert arm == 'channels'
    path = out / 'src/exec/exqueue.h'
    old = '::new (static_cast<void*>(slots_)) std::byte[sizeof(slots_)];'
    new = 'std::uninitialized_default_construct_n(slots_, Capacity);'
    helper = out / 'src/base/lazy_mapping.h'
    helper.write_text(helper.read_text().replace('T[count];', 'T[count]();'))
text = path.read_text()
assert text.count(old) == 1
path.write_text(text.replace(old, new))
(out / 'stamp').touch()
