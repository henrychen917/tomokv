"""Remove the point-read RYOW check only in a disposable unit translation unit."""
import pathlib
import shutil
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(dir="build") as workspace:
    tree = pathlib.Path(workspace)
    shutil.copytree("src", tree / "src")
    body = tree / "src/core/read_local_parse.inc"
    source = body.read_text()
    check = "write_conflict = rob.read_local_write_conflicts(op->hash);"
    if source.count(check) != 1:
        sys.exit("missing unique point RYOW site")
    body.write_text(source.replace(check, "write_conflict = false;"))
    driver = tree / "ryow"
    subprocess.run([sys.argv[1], "-I" + workspace, *sys.argv[2:], "-o", driver], check=True)
    result = subprocess.run([driver, "ryow"], text=True, stdout=subprocess.PIPE)
    print(result.stdout, end="")
    if result.returncode != 1 or "FAIL RYOW stale SET/GET at batch 0" not in result.stdout:
        sys.exit("fault did not yield the required stale reply")
    print("ok RYOW control rejected on reply bytes")
