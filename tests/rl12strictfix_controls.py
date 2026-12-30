#!/usr/bin/env python3
"""Build isolated, consistently compiled negative-control images; never edit the worktree's sources."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CONTROLS = {
    # Both strict paths now call the same Phase2::serve template.
    'f2': [('src/core/wb_rule.h',
            'if (!client->dead() && !client->rob().quiesced() && !client->serve_pending())',
            'if (!Strict && !client->dead() && !client->rob().quiesced() && !client->serve_pending())')],
    'f3': [('src/core/pubsub.inc', '!local.cleanup_done || local.pending', '!local.cleanup_done')],
    # The parser identifies EXEC by its registered verb in each dispatch body.
    'f4-prefix': [('src/core/' + name, 'if (spec->verb() == CommandVerb::Exec && !rob.quiesced() &&',
                  'if (false && spec->verb() == CommandVerb::Exec && !rob.quiesced() &&')
                  for name in ('io_loop.h', 'reorder.cc', 'strict_order_r7.inc')],
    'f4-children': [('src/cmd/multi.inc', 'previous->has_subscription || loop.srv_->cfg().strict_order',
                     'previous->has_subscription')],
    'f4-tracking': [('src/core/strict_order.cc', 'if (!batch || !batch->tracking_stamp || batch->tracking_lost) return {};',
                     'if (true || !batch || !batch->tracking_stamp || batch->tracking_lost) return {};')],
    'f5': [('src/core/script_busy.inc',
            'if (srv_->cfg().strict_order && strict_retire_limit(*c) != rob.dispatch_id()) return false;',
            '/* negative-control: busy script bypasses the strict ack ceiling */')],
    'f6-shutdown': [('src/core/strict_order.cc', 'auto completion = std::make_shared<Completion>',
                    'auto completion = std::make_unique<Completion>'),
                   ('src/core/strict_order.cc', 'const auto* done = static_cast<Completion*>(opaque);',
                    'std::unique_ptr<Completion> done(static_cast<Completion*>(opaque));'),
                   ('src/core/strict_order.cc',
                    'chain->completion = completion.get();\n    chain->completion_owner = std::move(completion);',
                    'chain->completion = completion.release();')],
    'f6-latency': [('src/core/strict_order.cc',
                    'IoLoop::PubSubStartResult IoLoop::pubsub_start_publish_chained(Client* client, Op& op) {\n    LatencyTrackingScope latency(self_->id(), op);',
                    'IoLoop::PubSubStartResult IoLoop::pubsub_start_publish_chained(Client* client, Op& op) {')],
}


def recipes(flavor):
    target = 'build/strictorder-unit' if flavor == 'release' else 'build/core-concurrency-mdbqsbr-asan'
    text = subprocess.check_output(['make', '-C', str(ROOT),
                                     'BUILD_ROOT=build', '-Bn', target], text=True)
    commands = [shlex.split(line) for line in text.splitlines()
                if line.startswith(('g++ ', 'cc ', 'gcc ')) and ' -o ' in line]
    # All nine images retain complete sanitizer/debug information on a bounded
    # filesystem; debug compression does not change their executable sections.
    for command in commands:
        command.insert(1, '-gz=zlib')
    assert commands and commands[-1][commands[-1].index('-o') + 1] == target
    return commands, target


def build(kind, cores='0-111', jobs=32, flavor='release', cached_only=False):
    out = ROOT/'build/rl12strictfix'/('negative-control-' + kind + '-' + flavor)
    source = out/'source'; out.mkdir(parents=True, exist_ok=True)
    # Match the publication controls: never accept an image merely because its
    # path exists. Every source/fixture and the build recipe belong to this key.
    digest = hashlib.sha256(Path(__file__).read_bytes() + (ROOT/'Makefile').read_bytes())
    for directory in ('src', 'tests', 'third_party'):
        for path in sorted((ROOT/directory).rglob('*')):
            if path.is_file() and path.suffix in ('.cc', '.c', '.h', '.inc'):
                digest.update(str(path.relative_to(ROOT)).encode())
                digest.update(path.read_bytes())
    source_sha256 = digest.hexdigest()
    receipt = out/'build.json'
    if receipt.exists():
        cached = json.loads(receipt.read_text())
        binary = Path(cached['binary'])
        if cached.get('source_sha256') == source_sha256 and binary.is_file() and \
                hashlib.sha256(binary.read_bytes()).hexdigest() == cached['sha256']:
            return binary
    if cached_only:
        raise RuntimeError('fresh negative-control build required: ' + kind)
    if shutil.disk_usage(out).free < 4 * 1024**3:  # one writes 0.5 GB, all seven together 3.5 GB
        raise RuntimeError(f'build refused: less than 4 GB free for {out}')
    # Freeze every definition, including fixture copies and generated R7 bodies.
    # The same source snapshot supplies every object; no mixed-inline-definition link.
    for directory in ('src', 'tests'):
        shutil.copytree(ROOT/directory, source/directory, dirs_exist_ok=True,
                        ignore=shutil.ignore_patterns('__pycache__', '*.log', '*.jsonl', '*.gz'))
    third_party = source/'third_party'
    if not third_party.exists(): third_party.symlink_to(ROOT/'third_party', target_is_directory=True)
    changes = []
    for filename, before, after in CONTROLS[kind]:
        path = source/filename; content = path.read_text()
        assert content.count(before) == 1, (kind, filename, content.count(before))
        path.write_text(content.replace(before, after))
        changes.append(dict(file=filename, before=before, after=after))
    commands, target = recipes(flavor)
    def compile_one(index_command):
        index, command = index_command
        output = source/command[command.index('-o') + 1]; output.parent.mkdir(parents=True, exist_ok=True)
        with (out/('compile-%03d.log' % index)).open('w') as log:
            proc = subprocess.run(['taskset', '-c', cores, *command], cwd=source,
                                  env={**os.environ, 'LC_ALL':'C'}, stdout=log, stderr=subprocess.STDOUT)
        if proc.returncode: raise RuntimeError((kind, index, proc.returncode, str(out/('compile-%03d.log' % index))))
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        list(pool.map(compile_one, enumerate(commands[:-1])))
    compile_one((len(commands)-1, commands[-1]))
    binary = source/target
    result = dict(kind='negative-control', defect=kind, flavor=flavor, binary=str(binary),
                  source_sha256=source_sha256,
                  sha256=hashlib.sha256(binary.read_bytes()).hexdigest(), source_changes=changes,
                  commands=commands)
    (out/'build.json').write_text(json.dumps(result, indent=2)+'\n')
    return binary


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--case', choices=CONTROLS, action='append');p.add_argument('--cores', default='0-111')
    p.add_argument('--jobs', type=int, default=32);p.add_argument('--asan-f3', action='store_true')
    a=p.parse_args()
    for kind in a.case or CONTROLS:
        print(build(kind, a.cores, a.jobs), flush=True)
    if a.asan_f3: print(build('f3', a.cores, a.jobs, 'asan'), flush=True)


if __name__ == '__main__': main()
