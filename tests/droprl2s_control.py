#!/usr/bin/env python3
"""Serverless guard-removal control. Run through lk-build (builds a small unit)."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GUARD = '''    if (cfg.thread_mode == ThreadMode::Split && cfg.read_local) {
        std::fprintf(stderr, "--read-local 1 requires --thread-mode 1s\\n");
        return kConfigError;
    }
'''


def check_guard(guard, label, target):
    with tempfile.TemporaryDirectory(prefix='droprl2s-control-') as directory:
        overlay = Path(directory)
        # Mirror paths with symlinks, replacing only the validator in a private copy.
        for path in ROOT.iterdir():
            if path.name not in ('src', 'build', '.git'):
                (overlay / path.name).symlink_to(path, target_is_directory=path.is_dir())
        subprocess.run(['cp', '-as', str(ROOT / 'src'), str(overlay / 'src')], check=True)
        header = overlay / 'src/core/config.h'
        source = header.read_text()
        assert source.count(guard) == 1, 'guard inventory changed'
        positive_build = subprocess.run(['make', '-j8', target], cwd=overlay,
                                        text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert positive_build.returncode == 0, positive_build.stdout
        positive = subprocess.run([str(overlay / target)], cwd=ROOT,
                                  text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert positive.returncode == 0, positive.stdout
        print('PASS ' + label + ' positive config parser unit')
        header.unlink()
        header.write_text(source.replace(guard, ''))
        build = subprocess.run(['make', '-j8', target], cwd=overlay,
                               text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert build.returncode == 0, build.stdout
        result = subprocess.run([str(overlay / target)], cwd=ROOT,
                                text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        assert result.returncode == 1 and 'rejection-text probe was not rejected' in result.stdout, result.stdout
        print('PASS ' + label + ' negative control: removing the guard fails the exact-refusal test')


if __name__ == '__main__':
    for target in ('build/config-parser-test', 'build/config-parser-test-db0'):
        check_guard(GUARD, 'droprl2s ' + target, target)
        check_guard(GUARD.replace('cfg.read_local', 'cfg.reorder == 1').replace('--read-local', '--reorder'),
                    'reordersplit ' + target, target)
