#!/usr/bin/env python3
"""One bad case for every guard of `make check-lints` that has no self-test of its own, and for the flags of the
sanitizer and fuzz lanes: each guard must pass a small clean tree and reject the same tree with one thing wrong."""

import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LAYERS = [f'tests/layer_L{n}_test.c' for n in range(5)]
SUITES = {**{suite: 'layers san' for suite in LAYERS}, 'tests/law2_x_test.c': 'law2', 'tests/work_test.c': 'san tsan',
          'fuzz/x_fuzz.c': 'fuzz'}
CLEAN = {
    'src/base/base.h': 'int base_one(void);\n',
    'src/os/os.h': 'int os_one(void);\n',
    'src/os/os.c': '#include "os.h"\nint os_one(void) { return 1; }\n',
    'src/piece/piece.h': 'int piece_one(void);\n',
    'src/x11/x11.h': 'int x11_one(void);\n',
    'src/x11/LDLIBS': '-lxcb\n',
    'src/app/app.c': '#include "../os/os.h"\nint app_one(void);\nint app_one(void) { return os_one(); }\n',
    'src/main.c': '',
    'tests/x.c': '#include "../src/os/os.h"\n',
    'tests/lanes.mk': ''.join(f'{suite} := {lanes}\n' for suite, lanes in sorted(SUITES.items())),
    'fuzz/corpus/x/seed': 'x',
    **{suite: '' for suite in SUITES},
}
OVERFLOW = '''#include <limits.h>
#include <stddef.h>
#include <stdint.h>
static volatile int most = INT_MAX;
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) { (void)data; most = most + (int)(size < 9); return 0; }
#ifndef FUZZ
int main(void) { return LLVMFuzzerTestOneInput(0, 0); }
#endif
'''
# guard: [(what is wrong, file, its text, words of the verdict)]
BAD = {
    'dag': [('an upward include', 'src/os/os.c', '#include "../piece/piece.h"\n', '[inter-layer]'),
            ('an include against the order in a layer', 'src/os/os.c', '#include "../base/base.h"\n', '[intra-layer]'),
            ('a backend header in the app', 'src/app/app.c', '#include "../x11/x11.h"\n', '[forbidden]'),
            ('a directory without a layer', 'src/stray/a.h', '', 'not assigned to a layer')],
    'c-includes': [('a test that includes a .c file', 'tests/x.c', '#include "../src/os/os.c"\n', 'reaches a .c file')],
    'symbols': [('an upward reference', 'src/os/os.c', 'int piece_one(void);\nint os_one(void) { return piece_one(); }\n',
                 '[inter-layer]'),
                ('a backend call in the app', 'src/app/app.c',
                 'int x11_one(void);\nint app_one(void) { return x11_one(); }\n', '[forbidden]'),
                ('an import nobody granted', 'src/os/os.c', 'int system(const char *);\nint os_one(void) { return system(""); }\n',
                 'symbol system '),
                ('a test hook in a shipped object', 'src/os/os.c', 'int os_test_one(void) { return 1; }\n', '[test]')],
    'ldlibs': [('a layer archive among the system libraries', 'src/x11/LDLIBS', '-lcore\n', '[ldlibs]')],
    'suites': [('a suite in no lane', 'tests/lost_test.c', '', 'unlisted suite: tests/lost_test.c')],
    'registry': [('a tool in no row', 'tools/lost.py', '', 'unregistered file: tools/lost.py')],
}


def run(argv, cwd):
    done = subprocess.run([str(word) for word in argv], cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, errors='replace')
    return done.returncode, done.stdout


def compiled(tree, cc, config, source, *flags):
    out = tree / 'build' / config / Path(source).with_suffix('.o')
    out.parent.mkdir(parents=True, exist_ok=True)
    status, said = run([*cc, *flags, '-MMD', '-MP', '-c', source, '-o', out.relative_to(tree)], tree)
    if status:
        sys.exit(f'lint self-test: the case does not compile: {said}')
    return out.relative_to(tree)


def guard(tree, name, args):
    """(exit status, output) of one guard of the tree's own tools."""
    tool = [sys.executable, '-B']
    if name == 'dag':
        for source in ('src/os/os.c', 'src/app/app.c', 'src/main.c'):
            compiled(tree, args.cc, 'rel', source)
        return run([*tool, 'tools/check_dag.py', '--layers', *args.layers], tree)
    if name == 'c-includes':
        compiled(tree, args.cc, 'rel', 'tests/x.c')
        return run([*tool, 'tools/check_no_c_includes.py', '--tests', 'tests/x.c', '--fuzz'], tree)
    if name in ('symbols', 'ldlibs'):
        libs = ['--layer-libs', 'libcore.a', 'libapp.a']
        if name == 'ldlibs':
            return run([*tool, 'tools/check_symbols.py', '--ldlibs-only', *libs], tree)
        archives = []
        for layer, module in (('0', 'os'), ('5', 'app')):
            obj = compiled(tree, args.cc, 'rel', f'src/{module}/{module}.c')
            run(['ar', 'rcs', f'{module}.a', obj], tree)
            archives += ['--archive', layer, f'{module}.a', obj.relative_to('build/rel')]
        return run([*tool, 'tools/check_symbols.py', *archives, *libs, '--module-map', *args.layers], tree)
    if name == 'suites':
        lanes = [word for lane in ('layers', 'san', 'law2', 'tsan', 'fuzz')
                 for word in (f'--{lane}', *[suite for suite in SUITES if lane in SUITES[suite].split()])]
        disk = [[str(p.relative_to(tree)) for p in tree.glob(f'{kind}/*_{end}.c')] for kind, end in
                (('tests', 'test'), ('fuzz', 'fuzz'))]
        return run([*tool, 'tools/check_layout.py', 'suites', '--required-layers', *LAYERS, *lanes,
                    '--tests-on-disk', *disk[0], '--fuzz-on-disk', *disk[1]], tree)
    return run([*tool, 'tools/check_layout.py', 'registry'], tree)


def planted(directory, change=None):
    """The clean tree in a new directory, with one file changed or added."""
    tree = Path(tempfile.mkdtemp(dir=directory))
    shutil.copytree(ROOT / 'tools', tree / 'tools', ignore=shutil.ignore_patterns('__pycache__'))
    rows = ''.join(f'| `{p.relative_to(tree)}` | . |\n' for p in sorted(tree.glob('tools/*')) if p.name != 'README.md')
    (tree / 'tools/README.md').write_text('| Tool | Purpose |\n|---|---|\n' + rows)
    for path, text in [*CLEAN.items(), *([change] if change else [])]:
        (tree / path).parent.mkdir(parents=True, exist_ok=True)
        (tree / path).write_text(text)
    return tree


def overflow(directory, name, compiler, link):
    """Signed overflow, built with the flags of a lane: the first one must end the program."""
    (directory / 'ub.c').write_text(OVERFLOW)
    built, said = run([*compiler, *(['-DFUZZ'] if name == 'fuzz' else []), 'ub.c', *link, '-o', name], directory)
    if built:
        return f'does not build: {said}'
    status, said = run([f'./{name}', *(['-runs=1'] if name == 'fuzz' else [])], directory)
    return None if status and 'signed integer overflow' in said else f'status {status}: {said[-300:]}'


def wrong_bake(directory, atlasbake):
    """The atlas check, with one byte of one compiled-in bake changed."""
    text = (ROOT / 'src/font/atlas_ascii_15.h').read_text()
    pixels = max((bytes(int(n, 0) for n in re.findall(r'0x[0-9a-fA-F]+|\d+', body))
                  for body in re.findall(r'uint8_t [^=]*=\s*\{([^}]*)\}', text)), key=len)
    program = atlasbake.read_bytes()
    at = program.index(pixels) + len(pixels) // 2
    changed = directory / 'atlasbake'
    changed.write_bytes(program[:at] + bytes([program[at] ^ 1]) + program[at + 1:])
    changed.chmod(0o700)
    status, said = run([changed], ROOT)
    return None if status == 1 and 'bake mismatch' in said else f'status {status}: {said[-300:]}'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--layers', nargs='+', required=True)
    for name in ('cc', 'san', 'fuzz', 'fuzz-link'):
        parser.add_argument(f'--{name}', type=shlex.split, required=True, help='a command line, as one word')
    args = parser.parse_args()
    wrong, cases = [], 0
    with tempfile.TemporaryDirectory(prefix='lint-', dir=args.build_dir.resolve()) as name:
        directory = Path(name)
        for check, bad in BAD.items():
            status, said = guard(planted(directory), check, args)
            if status:
                wrong.append(f'{check}: rejects the clean tree: {said}')
            for what, path, text, words in bad:
                status, said = guard(planted(directory, (path, text)), check, args)
                if status != 1 or words not in said:
                    wrong.append(f'{check}: {what}: status {status}, not {words!r}: {said}')
                cases += 1
        for what, found in (('undefined behaviour in the sanitizer lane', overflow(directory, 'san', args.san, [])),
                            ('undefined behaviour in the fuzz lanes', overflow(directory, 'fuzz', args.fuzz, args.fuzz_link)),
                            ('a changed font bake', wrong_bake(directory, args.build_dir / 'atlasbake'))):
            if found:
                wrong.append(f'{what} goes unnoticed: {found}')
            cases += 1
    for line in wrong:
        print(f'lint self-test: FAIL {line}')
    if not wrong:
        print(f'lint self-test: ok ({cases} bad cases rejected)')
    return int(bool(wrong))


if __name__ == '__main__':
    sys.exit(main())
