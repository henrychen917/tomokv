#!/usr/bin/env python3
"""Stable-id, non-vacuous abort, parser and source-identity negative controls."""
import argparse
import csv
import io
import json
from pathlib import Path
import re
import resource
import signal
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import assert_map as amap
import source_identity as identity
import source_tokens as cpp

ROOT = Path(__file__).resolve().parents[1]


class AssertionChecks(unittest.TestCase):
    def test_empty_production_inventory_is_not_success(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            self.assertTrue(identity.source_check(root))
            result = subprocess.run([sys.executable, str(ROOT/'tools/assert_map.py'),
                                     '--root', str(root), '--output', str(root/'empty.tsv')],
                                    capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('empty production assertion inventory', result.stderr)

    def site(self, body):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            path = root / 'src/fixture.cc'
            path.write_text(body)
            return amap.scan(root)

    def test_hash_and_function(self):
        sites = amap.scan(ROOT)
        # Representation moved make_word to a hard abort (0x8b36eb41).
        # E8 removed the percentage setter (0xe918e724). The deadline calendar and the flush
        # index each check a link before they use it. The index of the keys of a database checks its
        # size against the exact count wherever it changes or is used.
        # The source inventory also sees the regression-only live count check at install_copy.
        # EXEC packs its writes into units: a group that deletes has a slot for each unit, a slot that
        # waits is never an absent one, a unit without a hold on its key carries no write, and only a
        # whole group finds its intent placed. The row of a key leaves the table empty, and a walk of
        # an index lists as many keys as it counted. An EXEC joins a line for a step only if it stands
        # in none, and the line it joins belongs to its own shard.
        self.assertEqual(len(sites), 51)
        self.assertEqual({s.id for s in sites}, {
            0x892c774f, 0xf3de7f9c, 0x84b38a73, 0x9248e48d, 0xe22cc6bf, 0xbb239bd2, 0x824e77ca,
            0xc19c4e83, 0xfb1fd85f, 0xa7817021, 0xa76723f6, 0xb91ad684,
            0x9f7faaf1, 0xedcd9184, 0xef3dd6f2, 0x919d052f, 0x8235cb69,
            0x9c7472e5, 0xd58617aa, 0xb125b2cb,
            0xe3abdf66, 0x93bbfc19, 0x838fb830, 0xd501e359,
            0xc5fb3ada, 0xb3dbb727, 0x84f90dcf, 0x9fe534b3, 0xf57d1ae7, 0xccc0a600, 0xcd25a2b6, 0xa5040be3, 0x88c4814c,
            0x9ccd9671, 0xea98e9fd,             0xb1ed74bb, 0x87245669,
            0x848b181e, 0xedbf0fe3, 0xc0c400d2,
            0xed48538c, 0xb8d4d9f7, 0x8a2f0491,
            0xf3464b5f, 0xbafa239b, 0xadd3c917, 0xcaf34f6e, 0xd6dce548, 0xcdaf96fd,
            0xbcc4145d, 0xdb8fc262})
        self.assertEqual({cpp.canonical_symbol(s.function) for s in sites}, {
            'tomo::FlatStore::storesize_replace', 'tomo::FlatStore::storesize_deadline',
            'FlatStore::install_copy',
            'tomo::FlatStore::index_key',             'tomo::FlatStore::index_moved', 'tomo::FlatStore::index_source_gone', 'tomo::FlatStore::see_slots',
            'FlatStore::next_detached', 'tomo::FlatStore::flushed_key_gone', 'tomo::FlushMaps::next_detached',
            'tomo::Shard::init',
            'ExpireIndex::detach', 'ExpireIndex::erase', 'FlatStore::begin_flush', 'FlatStore::preserve_post',             'tomo::TxnWaiter::operator=', 'tomo::TxnWaiter::TxnWaiter',
            'tomo::TxnWaiter::~TxnWaiter', 'tomo::MultiOwnerRetryNode::~MultiOwnerRetryNode',
            'tomo::TxnRetryQueues::link', 'tomo::TxnRetryQueues::unlink', 'tomo::TxnRetryQueues::stand',
            '(anonymous)::txn_unlink_waiter', '(anonymous)::txn_link_waiter',
            'tomo::Shard::watch_append_reservation', 'set_number_format',
            'json_next_string_token', 'mp_encode_double', 'mp_decode_to_lua_array',
            'mp_decode_to_lua_hash', 'mp_decode_to_lua_type',
            'IoLoop::r7_parse_and_dispatch', 'tomo::IoLoop::parse_and_dispatch', 'tomo::IoLoop::r7_parse_and_dispatch', 'tomo::order::Iop::configure', 'tomo::order::Prefix::Prefix', 'tomo::order::assert_gate', 'tomo::order::assert_read_context', 'tomo::order::assert_retired',
            'tomo::(anonymous)::txn_group_pack', 'tomo::(anonymous)::txn_group_place', 'Shard::watch_place_unit',
            'tomo::TxnKeyTable::erase', 'atomic_unit_pin', 'list_index_keys'})
        amap.verify(sites, ROOT, 'g++')
        self.assertEqual(amap.fnv(' a\t +\n b '), amap.fnv('a+b'))
        self.assertNotEqual(amap.fnv('a', 0), amap.fnv('a', 1))

    def test_c_helper_pins(self):
        sites = {s.id: s for s in amap.scan(ROOT)}
        pins = json.loads((ROOT / 'tests/fixtures/lua-helper-assert-pins.json').read_text())
        self.assertEqual(len(pins), 7)
        for pin in pins:
            value = int(pin['id'].removesuffix('u'), 16)
            self.assertEqual(value, amap.fnv(pin['condition'], pin['salt']))
            self.assertEqual(sites[value].location.rsplit(':', 1)[0], pin['file'])
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            helpers = root / 'third_party/lua/helpers'
            helpers.mkdir(parents=True)
            (root / 'src/fixture.cc').write_text('void f(){TOMO_ASSERT_ID(1,0x80000001u);}')
            (helpers / 'fixture.c').write_text('void g(){TOMO_ASSERT_ID(1,0x80000001u);}')
            with self.assertRaisesRegex(ValueError, 'duplicate id'):
                amap.scan(root)

    def test_c_macro_semantics_and_abort(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            binary = Path(directory) / 'c-semantics'
            source = '''#include "src/base/tomo_assert_c.h"
int main(void) {
    int calls = 0;
    if (1) TOMO_ASSERT_ID(++calls, 0x9c7472e5u); else return 3;
#ifdef NDEBUG
    return calls != 0;
#else
    return calls != 1;
#endif
}
'''
            for flags in ([], ['-DNDEBUG']):
                subprocess.run(['gcc', '-std=c11', '-O2', '-I', str(ROOT), *flags,
                                '-x', 'c', '-', '-o', str(binary)], input=source, text=True, check=True)
                subprocess.run([str(binary)], check=True)
            source = '#include "src/base/tomo_assert_c.h"\nint main(void){TOMO_ASSERT_ID(0,0x9c7472e5u);}'
            subprocess.run(['gcc', '-std=c11', '-O2', '-I', str(ROOT), '-x', 'c', '-', '-o', str(binary)],
                           input=source, text=True, check=True)
            def no_core():
                resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
            result = subprocess.run([str(binary)], text=True, capture_output=True, preexec_fn=no_core)
            self.assertEqual(result.returncode, -signal.SIGABRT)
            self.assertIn('tomokv:2624877285: site:', result.stderr)
            matches = [s for s in amap.scan(ROOT) if s.id == 2624877285]
            self.assertEqual(len(matches), 1)
            self.assertEqual(matches[0].function, 'set_number_format')

    def test_claim_node_declarators(self):
        sites = self.site('namespace n { struct Node {'
            'Node& operator=(const Node&) { TOMO_ASSERT(a); return *this; }'
            'Node(Node&&) noexcept { TOMO_ASSERT(b); }'
            '~Node() { TOMO_ASSERT(c); } }; }')
        self.assertEqual([s.function for s in sites],
                         ['n::Node::operator=', 'n::Node::Node', 'n::Node::~Node'])

    def test_aligned_class_declarator(self):
        sites = self.site('namespace n { struct alignas(64) Node {'
                          'void check(){TOMO_ASSERT(ok);} }; }')
        self.assertEqual([s.function for s in sites], ['n::Node::check'])

    def test_conditional_class_alignment(self):
        # multi.inc chooses two alignments for one opening class brace. The
        # lexical union of both branches must not leave a phantom enclosing class.
        sites = self.site('''namespace n {
#ifdef PAD_CONTROL
struct alignas(8) Node {
#else
struct alignas(64) Node {
#endif
int value;
};
void after(){TOMO_ASSERT(ok);}
}''')
        self.assertEqual([s.function for s in sites], ['n::after'])

    def test_nested_alignment_and_attribute(self):
        sites = self.site('namespace n { struct [[nodiscard]] alignas(alignof(long)) '
                          'alignas(64) Node { void check(){TOMO_ASSERT(ok);} }; }')
        self.assertEqual([s.function for s in sites], ['n::Node::check'])

    def test_constructor_braced_initializer_keeps_function_scope(self):
        sites = self.site('namespace n { Node::Node(unsigned bits) '
                          ': size_(uint64_t{1} << bits), mask_(size_ - 1) '
                          '{ TOMO_ASSERT(bits < 20); } }')
        self.assertEqual([s.function for s in sites], ['n::Node::Node'])

    def test_conditional_branches_keep_their_own_sites(self):
        sites = self.site('''namespace n {
#if FIRST
void one(){TOMO_ASSERT(a);}
#elif SECOND
void two(){TOMO_ASSERT(b);}
#else
void three(){TOMO_ASSERT(c);}
#endif
void after(){TOMO_ASSERT(d);}
}''')
        self.assertEqual([s.function for s in sites],
                         ['n::one', 'n::two', 'n::three', 'n::after'])

    def test_ambiguous_conditional_scope_is_rejected(self):
        with self.assertRaisesRegex(ValueError, 'ambiguous conditional function scopes'):
            self.site('''
#if FIRST
struct One {
#else
struct Two {
#endif
void check(){TOMO_ASSERT(ok);}
};''')

    def test_lexer_and_physical_lines(self):
        code = '''// TOMO_ASSERT(nope)
const char* unused = R"tag(TOMO_ASSERT(nope))tag";
#define UNUSED(x) (x)
#line 999 "pretend.cc"
namespace renamed { class Changed { void moved() {
    TOMO_ASSERT( a /* ignored */ &&
                 fn("a,b", '\\n') );
} }; }
'''
        sites = self.site(code)
        self.assertEqual(len(sites), 1)
        self.assertEqual(sites[0].location, 'src/fixture.cc:6')
        self.assertEqual(sites[0].function, 'renamed::Changed::moved')
        self.assertEqual(sites[0].id, amap.fnv('a&&fn("a,b",\'\\n\')'))

    def test_duplicate_salt_and_pin(self):
        with self.assertRaisesRegex(ValueError, 'duplicate id'):
            self.site('void one(){TOMO_ASSERT(ok);} void two(){TOMO_ASSERT(ok);}')
        sites = self.site('void one(){TOMO_ASSERT(ok);} void two(){TOMO_ASSERT_SALT(ok, 3u);}')
        self.assertNotEqual(sites[0].id, sites[1].id)
        old = sites[0].id
        pinned = self.site(f'void moved(){{TOMO_ASSERT_ID(renamed, 0x{old:x}u);}}')[0]
        self.assertEqual(pinned.id, old)
        with self.assertRaisesRegex(ValueError, 'duplicate id'):
            self.site('void f(){TOMO_ASSERT_ID(a,0x80000001u); TOMO_ASSERT_ID(b,0x80000001u);}')
        with self.assertRaisesRegex(ValueError, 'wrappers hide source sites'):
            self.site('#define ALIAS(x) TOMO_ASSERT(x)\nvoid f(){ALIAS(ok);}')
        for bad in ('0', '1', '4294967296', 'some_variable'):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.site(f'void f(){{TOMO_ASSERT_ID(ok,{bad});}}')

    def test_macro_semantics(self):
        # Single evaluation, explicit bool conversion, dangling else, salts,
        # pins, and NDEBUG's unevaluated condition all compile and execute.
        source = '''#include "src/base/tomo_assert.h"
struct Bool { explicit operator bool() const { return true; } };
int main() {
    int calls = 0;
    if (true) TOMO_ASSERT(++calls); else return 3;
    TOMO_ASSERT(Bool{});
    TOMO_ASSERT_SALT(true, 9u);
    TOMO_ASSERT_ID(true, 0x80000001u);
#ifdef NDEBUG
    return calls != 0;
#else
    return calls != 1;
#endif
}
'''
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            binary = Path(directory) / 'semantics'
            for flags in ([], ['-DNDEBUG'], ['-DTOMO_SINGLE_DATABASE=1', '-Dtomo=tomo_db0']):
                subprocess.run(['g++', '-std=c++20', '-O2', '-I', str(ROOT), *flags,
                                '-x', 'c++', '-', '-o', str(binary)], input=source, text=True, check=True)
                subprocess.run([str(binary)], check=True)

    def test_lint_negative_controls(self):
        self.assertFalse(identity.lint_source('#include <assert.h>\n', 'src/test.c'))
        self.assertTrue(identity.lint_source('#include __FILE__\n', 'src/test.c'))
        self.assertTrue(identity.lint_source('#include <assert.h>\nvoid f(){assert(1);}', 'src/test.c'))
        for word in identity.FORBIDDEN:
            with self.subTest(word=word):
                self.assertTrue(identity.lint_source(f'auto x = {word};', 'src/test.cc'))
                self.assertTrue(identity.lint_source(f'#define ALIAS {word}\nauto x=ALIAS;', 'src/test.cc'))
        good = '''// __FILE__ assert(x)
const char* text = R"tag(__LINE__ assert(x)
#line 99
#ifdef TOMO_BOGUS_TRACE
)tag";
/*
#line 3
#endif
*/
static_assert(sizeof(int) >= 2);
#ifdef TOMO_EXAMPLE_TRACE
#if ENABLE_OTHER
const char* diagnostic = __FILE__;
#endif
#endif
'''
        self.assertFalse(identity.lint_source(good, 'src/test.cc'))
        for source in ('#ifdef TOMO_EXAMPLE_TRACE\n#else\nauto x=__LINE__;\n#endif',
                       '#ifndef TOMO_EXAMPLE_TRACE\nauto x=__LINE__;\n#endif',
                       'auto x = __FI\\\nLE__;', '#line 17', '%:line 17',
                       '#define NAME(x) #x\nconst char* name=NAME(function);'):
            with self.subTest(source=source):
                self.assertTrue(identity.lint_source(source, 'src/test.cc'))

    def test_expanded_lint(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            root = Path(directory)
            (root / 'src').mkdir()
            path = root / 'src/fixture.cc'
            for spelling in ('CAT(__FI,LE__)', 'CAT(__builtin_,FUNCTION)()',
                             'CAT(__PRETTY_,FUNCTION__)', 'std::CAT(source_,location)::current()'):
                path.write_text('#define CAT(a,b) a##b\nauto x = ' + spelling + ';\n')
                # Proves the second pass adds coverage beyond a lexical grep.
                self.assertFalse(identity.source_check(root))
                self.assertTrue(identity.expanded_check(root, 'src/fixture.cc', 'g++', '-std=c++20', False))

    def test_helper_lint_negative_controls(self):
        with tempfile.TemporaryDirectory(dir=ROOT / 'build') as directory:
            root = Path(directory)
            helpers = root / 'third_party/lua/helpers'
            helpers.mkdir(parents=True)
            path = helpers / 'fixture.c'
            for word in ('assert(0)', '__FILE__', '__LINE__'):
                path.write_text('void f(void){' + word + ';}\n')
                self.assertTrue(identity.source_check(root))
            for spelling in ('CAT(__FI,LE__)', 'CAT(__builtin_,FUNCTION)()'):
                path.write_text('#define CAT(a,b) a##b\nconst char *x = ' + spelling + ';\n')
                self.assertFalse(identity.source_check(root))
                self.assertTrue(identity.expanded_check(root, str(path.relative_to(root)), 'gcc', '-std=c11', False))


def check_failure(binary, map_path):
    def no_core():
        resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    result = subprocess.run([str(binary.resolve())], text=True, capture_output=True,
                            preexec_fn=no_core)
    if result.returncode != -signal.SIGABRT:
        raise AssertionError(f'assertion did not abort: {result.returncode}: {result.stderr}')
    match = re.search(r'tomokv:(\d+): site: Assertion .see tomokv.asserts. failed\.', result.stderr)
    if not match:
        raise AssertionError(f'unrecognized glibc assertion: {result.stderr}')
    rows = list(csv.DictReader(io.StringIO(map_path.read_text()), delimiter='\t'))
    found = [row for row in rows if row['id_decimal'] == match[1]]
    if len(found) != 1:
        raise AssertionError(f'id {match[1]} resolves to {len(found)} sites')
    row = found[0]
    if row['function'] != 'tomo::Shard::init':
        raise AssertionError(f'wrong function: {row}')
    path, line = row['file:line'].rsplit(':', 1)
    if path != 'src/core/shard.h' or 'TOMO_ASSERT' not in (ROOT / path).read_text().splitlines()[int(line) - 1]:
        raise AssertionError(f'wrong physical source location: {row}')
    print(result.stderr.strip())
    print(f"PASS directed abort: {match[1]} -> {row['file:line']} {row['function']}")


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=Path('build/tomo-assert-fail'))
    parser.add_argument('--map', type=Path, default=Path('build/tomokv.asserts.tsv'))
    args = parser.parse_args()
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(AssertionChecks)
    if not unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful():
        sys.exit(1)
    check_failure(args.binary, args.map)
