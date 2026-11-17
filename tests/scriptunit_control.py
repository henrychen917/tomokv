"""Copy owner source and disable history expansion, never alter release inputs."""
import pathlib
import shutil
root = pathlib.Path('build/scriptunit-control')
shutil.copytree('src', root / 'src', dirs_exist_ok=True)
p = root / 'src/cmd/atomics_glue.inc'
s = p.read_text()
old = '{ // Complete history for every declared key in a recorded unit.'
new = 'if (false) { // Negative control omits history expansion.'
assert s.count(old) == 1
p.write_text(s.replace(old, new))
(root / 'stamp').touch()
