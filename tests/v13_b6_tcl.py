"""Run both B6 Tcl suites with the repository's private per-file listener."""
import json
from pathlib import Path
import sys
import redis_tcl


# Like the existing ACL bridge, translate only the outer start_server tag.
# These cases change global config and deliberately disconnect clients. The
# harness owns the listener and uses a different data directory per suite.
redis_tcl.HOOK += r'''
rename start_server b6_start_server
proc start_server {options {code undefined}} {
    if {$options eq {tags {"obuf-limits external:skip logreqres:skip"}}} {
        dict set options tags {obuf-limits logreqres:skip}
    }
    return [uplevel 1 [list b6_start_server $options $code]]
}
'''

if __name__ == '__main__':
    result = redis_tcl.main()
    summary = Path(sys.argv[sys.argv.index('--output') + 1]) / 'summary.json'
    rows = json.loads(summary.read_text())['rows']
    for row in rows:
        if row['error']:
            print(row['error'], file=sys.stderr)
        if not row['passed'] or not row['complete']:
            raise SystemExit(f"{row['file']} did not exercise a complete file")
    raise SystemExit(result)
