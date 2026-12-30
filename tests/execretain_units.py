import subprocess
for binary in ('execretain-unit', 'execretain-db0-unit', 'execretain-control-unit', 'execretain-control-db0-unit'):
    for case in ('exec', 'pipeline', 'list', 'pipeline-split', 'list-split', 'arena', 'sealed', 'state-limit', 'metadata-limit', 'small', 'steady', 'alternating', 'burst', 'idle', 'silent', 'children', 'r1-steady', 'r1-alternating', 'r1-children'):
        result = subprocess.run(['./build/' + binary, case], capture_output=True, text=True)
        expected_failure = case.startswith('r1-') or ('control' in binary and case in ('exec', 'arena', 'state-limit', 'metadata-limit', 'burst'))
        assert (result.returncode != 0) == expected_failure, (binary, case, result.stdout, result.stderr)
        if expected_failure:
            message = {
                'exec': 'EXEC child retention bound',
                'burst': 'both burst buffers released',
                'r1-steady': 'steady sends zero releases',
                'r1-alternating': 'steady sends zero releases',
                'r1-children': 'child working replies retained',
                'pipeline': 'GETRANGE', 'pipeline-split': 'GETRANGE',
                'list': 'LRANGE', 'list-split': 'LRANGE',
                'arena': 'arena released without invalidating published generation',
                'sealed': 'quiescent segmented fill released',
                'state-limit': 'oversized command cache rejected',
                'metadata-limit': 'aggregate metadata cache rejected',
            }[case]
            assert 'FAIL: ' + message in result.stderr, (binary, case, result.stderr)
        print(binary, case, 'expected FAIL' if expected_failure else 'PASS', flush=True)

counts = []
for binary in ('execretain-unit', 'execretain-db0-unit', 'execretain-control-unit', 'execretain-control-db0-unit'):
    result = subprocess.run(['./build/' + binary, 'allocations'], capture_output=True, text=True)
    assert result.returncode == 0, (binary, result.stdout, result.stderr)
    values = [line for line in result.stdout.splitlines() if line.startswith('allocations ')]
    assert len(values) == 8, result.stdout
    counts.append(values)
    print(binary, *values, sep='\n', flush=True)
assert all(value == counts[0] for value in counts), counts
