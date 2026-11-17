#!/usr/bin/env python3
"""Small source-removal controls; production code has no test switches."""
from pathlib import Path
import shutil
import sys
arm = sys.argv[1]
root = Path('build/s2a-controls') / arm
shutil.copytree('src', root / 'src', dirs_exist_ok=True)
p = root / 'src/core/config.h'
s = p.read_text()
if arm == 'config':
    s = s.replace('#include "redis_config_compat.inc"', '')
elif arm == 'bind':
    begin = s.index('            const char* selected = nullptr;')
    end = s.index('        } else if (!std::strcmp(a, "--unixsocket"))', begin)
    s = s[:begin] + '            cfg.bind_addr = next("127.0.0.1");\n' + s[end:]
elif arm == 'shutdown':
    s = s.replace('return seconds ? now + uint64_t(seconds)', 'return (seconds ? seconds : 10) ? now + uint64_t(seconds ? seconds : 10)')
elif arm == 'info':
    p = root / 'src/cmd/info_compat.h'
    s = p.read_text().replace('    unsigned unit = 0;', '    return std::to_string(bytes);\n    unsigned unit = 0;')
else:
    raise ValueError(arm)
p.write_text(s)
