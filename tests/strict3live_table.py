#!/usr/bin/env python3
"""Markdown tables from a strict3live_litmus.py campaign directory (rows.jsonl per cell)."""
import argparse
import json
from pathlib import Path

CONFIGS = [f'rl{rl}-ro{ro}-{net}' for rl in (0, 1) for ro in (0, 1) for net in ('uring', 'epoll')]


def short(n):
    if n >= 1e6: return f'{n / 1e6:.2f}M'
    if n >= 1e3: return f'{n / 1e3:.0f}k'
    return str(n)


def load(root):
    rows = {}
    for cfg in CONFIGS:
        # A cell's own rows first, then supplementary subdirectories (added rows, reruns),
        # which replace the same (row, mode) entry.
        files = [root / cfg / 'rows.jsonl'] + sorted((root / cfg).glob('*/rows.jsonl'))
        for f in files:
            if not f.exists(): continue
            for line in f.read_text().splitlines():
                r = json.loads(line); r['source'] = str(f); rows[(r['row'], cfg, r['mode'])] = r
    return rows


def cell(rows, name, cfg):
    s = rows.get((name, cfg, 'strict')); d = rows.get((name, cfg, 'default'))
    if not s and not d: return 'NOT RUN'
    def part(r, strict):
        if not r: return '—'
        if r['kind'] == 'FORBID' and strict:
            mark = '' if r['iterations'] >= 1_000_000 else ' (short)'
            return f"**{r['hits']}**/{short(r['iterations'])}{mark}"
        return f"{short(r['hits'])}/{short(r['iterations'])}"
    return f"{part(s, True)} · {part(d, False)}"


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('campaign', nargs='+', help='campaign directories; later ones add rows'); a = p.parse_args()
    rows = {}
    for d in a.campaign:
        if d.endswith(('.jsonl', '.jsonl.gz')):     # merged receipt: later lines replace earlier ones
            import gzip
            text = (gzip.open(d, 'rt') if d.endswith('.gz') else open(d)).read()
            for line in text.splitlines():
                r = json.loads(line); rows[(r['row'], r['config'], r['mode'])] = r
        else:
            rows.update(load(Path(d)))
    names = []
    for (name, _, _), r in rows.items():
        if name not in names: names.append(name)
    from strict3live_litmus import ROWS      # registry order
    order = {n: i for i, n in enumerate(ROWS)}
    names.sort(key=lambda n: order.get(n, 999))
    print('| Row | Kind | Default expectation | ' + ' | '.join(CONFIGS) + ' |')
    print('|---|---|---|' + '---|' * len(CONFIGS))
    for n in names:
        any_r = next(r for (name, _, _), r in rows.items() if name == n)
        exp = {'control': 'outcome possible', 'forbid': 'also forbidden', 'allow': 'allowed'}[any_r['default']]
        print(f"| {n} | {any_r['kind']} | {exp} | " + ' | '.join(cell(rows, n, c) for c in CONFIGS) + ' |')
    # Summary counters
    strict_forbid = [r for r in rows.values() if r['mode'] == 'strict' and r['kind'] == 'FORBID']
    print()
    print(f"Strict FORBID cells: {len(strict_forbid)}; forbidden outcomes observed: "
          f"{sum(r['hits'] for r in strict_forbid)}; iterations: {sum(r['iterations'] for r in strict_forbid):,}; "
          f"cells below 10^6: {sum(r['iterations'] < 1_000_000 for r in strict_forbid)}; "
          f"cells not armed: {sum(r['armed'] <= 0 for r in strict_forbid)}")
    ctrl = [r for r in rows.values() if r['mode'] == 'default' and r['kind'] == 'FORBID' and r['default'] == 'control']
    print(f"Default controls: {sum(bool(r['hits']) for r in ctrl)}/{len(ctrl)} observed")
    nc = [r for r in rows.values() if r['mode'] == 'default' and r['kind'] == 'FORBID' and r['default'] == 'forbid']
    print(f"Rows also forbidden in default: {sum(not r['hits'] for r in nc)}/{len(nc)} at zero")
    al = [r for r in rows.values() if r['mode'] == 'strict' and r['kind'] == 'ALLOW']
    print(f"ALLOW cells reached in strict: {sum(bool(r['hits']) for r in al)}/{len(al)}")


if __name__ == '__main__':
    main()
