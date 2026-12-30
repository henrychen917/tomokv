"""Count distinct-shard probes in a private copy of the actual prepare path."""
from pathlib import Path
import sys

src = Path("src/cmd")
dst = Path(sys.argv[1]) / "src/cmd"
dst.mkdir(parents=True, exist_ok=True)
for name in ("xshard.cc", "scatter_engine.inc", "scatter_engine.inc"):
    code = (src / name).read_text()
    if name == "scatter_engine.inc":
        old = "routes[prior].shard == routes[i].shard"
        new = "grouping.add(sid)"
        probe = old if old in code else new
        if code.count(probe) != 1:
            raise SystemExit("no unique distinct-shard discovery site")
        code = code.replace(probe, "(++::f3_probes, " + probe + ")")
    (dst / name).write_text(code)
