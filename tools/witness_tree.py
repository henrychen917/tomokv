"""Stage the Makefile inputs shared by isolated correctness builds."""
import io
from pathlib import Path
import re
import shutil
import subprocess
import tarfile


# The executable target and its strict-engine link and assertion sidecars.
TOOLS = ('tools/assert_map.py', 'tools/strictorder_tools.mk',
         'tools/strict_engine_ldscript.py', 'tools/strict_engine_layout.py',
         'tools/strict_boot_link.py', 'tools/lbstall_artifacts.py',
         'tools/source_tokens.py', 'tools/source_anchors.json')


def packages(makefile):
    # Take even empty slots from this arm. K0's slot also contributes hw_facts.o.
    return re.findall(r'^include (tests/[\w/]+\.mk)$', makefile, re.M)


def build_inputs(root):
    return ('Makefile', *TOOLS, *packages((root / 'Makefile').read_text()))


def stage(root: Path, source: Path, ref=None):
    if ref:
        # Historical arms can predate the package slots or some link helpers.
        def git(*args):
            return subprocess.check_output(['git', *args], cwd=root)
        helpers = git('ls-tree', '--name-only', ref, '--', *TOOLS).decode().splitlines()
        slots = packages(git('show', f'{ref}:Makefile').decode())
        archive = git('archive', ref, 'src', 'third_party', 'Makefile', *helpers, *slots)
        with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
            tar.extractall(source, filter='data')
        return

    for name in ('src', 'third_party'):
        shutil.copytree(root / name, source / name, dirs_exist_ok=True)
    for name in build_inputs(root):
        (source / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(root / name, source / name)
