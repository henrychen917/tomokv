#!/usr/bin/env python3
"""Emit removed-fix controls without changing production files."""
from pathlib import Path
import re

def absolute_includes(source):
    text = source.read_text()
    return re.sub(r'#include "([^"]+)"',
                  lambda m: '#include "' + str((source.parent / m[1]).resolve()) + '"', text)

source = absolute_includes(Path('src/cmd/scripting.cc'))
anchor = 'g_script_server->script_requested(context->worker)'
assert source.count(anchor) == 1
Path('build/scriptlimit-noclock.cc').write_text(source.replace(anchor, 'false'))
header = absolute_includes(Path('src/core/server.h'))
anchor = 'if (state & 2) {'
assert header.count(anchor) == 1
# The kill entry takes the SCRIPT/FUNCTION KILL kind; rename it so the mutated inline body is a
# distinct symbol (weak inline selection must not hide the mutation).
kill_decl = 'int script_kill(ScriptKillKind kind'
assert header.count(kill_decl) == 1 and source.count('->script_kill(') == 1
path = Path('build/scriptkill-written-server.h')
path.write_text(header.replace(anchor, 'if (false) {').replace(kill_decl, 'int script_kill_control(ScriptKillKind kind'))
Path('build/scriptlimit-old.cc').write_text(source.replace(
    str(Path('src/core/server.h').resolve()), str(path.resolve())).replace('->script_kill(', '->script_kill_control('))
Path('build/scriptlimit-controls.stamp').touch()

# Restore revision 1's command-name inference, including its uppercase-literal bug.
anchor = '            lua_sethook(state, instruction_hook, LUA_MASKCOUNT | LUA_MASKRET, kHookInterval);'
assert source.count(anchor) == 1
old_root = """            context->hook_root = context->parent
                ? (context->parent->cmd_name().eq_icase("FCALL") ||
                   context->parent->cmd_name().eq_icase("FCALL_RO")
                       ? t_function_engine.state : t_lua_engine.state)
                : state;
"""
Path('build/scriptkill-root.cc').write_text(source.replace(anchor, old_root + anchor))
