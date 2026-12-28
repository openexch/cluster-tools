#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Every shipped ELF finds its own libraries, wherever the directory it ships in is put.

The published set (publish.yml) is one flat directory: aeronmd, libaeron_driver.so, libaeron.so and the ct-* tools.
The host that runs it gives the processes no LD_LIBRARY_PATH, so a library the set ships is found only through the
RUNPATH of the file that needs it. For every FILE given, and every shipped library it reaches:

  - it carries no DT_RPATH (the old tag, searched before LD_LIBRARY_PATH; the set uses DT_RUNPATH);
  - every RUNPATH entry is $ORIGIN or $ORIGIN/<relative path>: never an absolute path (a build tree that does not
    exist on the host), never a path relative to the working directory, never empty;
  - every DT_NEEDED library is either a stock system library (glibc, libstdc++, libgcc_s, the loader) or a file
    found through one of those RUNPATH entries, relative to the file's own directory.

A RUNPATH is not inherited: a library loaded by aeronmd resolves its own DT_NEEDED through its own RUNPATH, so each
shipped library is checked the same way.

Usage: check-elf-runpath.py FILE...
       check-elf-runpath.py --self-test [--cc CC]   (the negative controls: every rule fails on a broken input)
Reads readelf -d (binutils). Exit 0 when clean, 1 with one line per problem.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

# What a stock Ubuntu 24.04 install has; the same set publish.yml's ldd closure allows.
SYSTEM_LIBRARY = re.compile(
    r'^(ld-linux[-a-z0-9_.]*\.so\.\d+|libc\.so\.6|libm\.so\.6|libpthread\.so\.0|libdl\.so\.2|librt\.so\.1'
    r'|libstdc\+\+\.so\.6|libgcc_s\.so\.1)$')
# Aeron links these when the build host has their development package: the build is fine, but not to be published.
LINKED_BY_THE_BUILD_HOST = {
    'libuuid.so.1': '; this build host has uuid-dev installed and Aeron links it then: a fact about the host, not about '
                    'the code. The published build comes from a host without it',
}
DYNAMIC_ENTRY = re.compile(r'^\s*0x[0-9a-fA-F]+\s+\((NEEDED|RUNPATH|RPATH)\)\s+.*?\[(.*)\]\s*$')
ORIGIN = re.compile(r'^\$(ORIGIN|\{ORIGIN\})(/.*)?$')


def dynamic_entries(path):
    """(needed, runpath entries or None, rpath or None) of an ELF file, or a problem string."""
    try:
        out = subprocess.run(['readelf', '-d', '-W', path], capture_output=True, text=True,
                             env={**os.environ, 'LC_ALL': 'C'})
    except FileNotFoundError:
        return 'readelf is not installed (binutils)'
    if out.returncode != 0 or 'Not an ELF file' in out.stderr or 'Error:' in out.stderr:
        return 'is not an ELF file readelf can read: ' + (out.stderr.strip().splitlines() or ['?'])[0]
    needed, runpath, rpath = [], None, None
    for line in out.stdout.splitlines():
        m = DYNAMIC_ENTRY.match(line)
        if not m:
            continue
        tag, value = m.group(1), m.group(2)
        if tag == 'NEEDED':
            needed.append(value)
        elif tag == 'RUNPATH':
            runpath = value.split(':')
        else:
            rpath = value
    return needed, runpath, rpath


def check(files):
    problems = []
    queue = [os.path.abspath(f) for f in files]
    seen = set()
    while queue:
        path = queue.pop(0)
        if path in seen:
            continue
        seen.add(path)
        name = os.path.basename(path)
        if not os.path.isfile(path):
            problems.append(f'{name}: no such file ({path})')
            continue
        entries = dynamic_entries(path)
        if isinstance(entries, str):
            problems.append(f'{name}: {entries}')
            continue
        needed, runpath, rpath = entries
        if rpath is not None:
            problems.append(f'{name}: carries DT_RPATH [{rpath}]; the set uses DT_RUNPATH $ORIGIN '
                            f'(link with --enable-new-dtags)')
        dirs = []
        for entry in runpath or []:
            m = ORIGIN.match(entry)
            if not m:
                kind = 'an absolute path' if entry.startswith('/') else 'not $ORIGIN-relative'
                problems.append(f'{name}: RUNPATH entry [{entry}] is {kind}; only $ORIGIN or $ORIGIN/<dir> '
                                f'resolves on the host')
                continue
            dirs.append(os.path.normpath(os.path.dirname(path) + (m.group(2) or '')))
        for lib in needed:
            if SYSTEM_LIBRARY.match(lib):
                continue
            found = [os.path.join(d, lib) for d in dirs if os.path.isfile(os.path.join(d, lib))]
            if not found:
                where = ', '.join(runpath) if runpath else 'no RUNPATH'
                why = LINKED_BY_THE_BUILD_HOST.get(lib, '')
                problems.append(f'{name}: needs {lib}, which is not a stock system library and is not found '
                                f'through its RUNPATH ({where}){why}')
                continue
            queue.append(found[0])
    return problems


def self_test(cc):
    """Each rule fails on an input built to break it; the clean layouts pass."""
    if shutil.which('readelf') is None:
        print('self-test: readelf is not installed (binutils)')
        return 1
    failures = []
    with tempfile.TemporaryDirectory(prefix='ct-runpath-') as tmp:
        def run(*args):
            subprocess.run(list(args), check=True, cwd=tmp, capture_output=True)

        def src(name, body):
            with open(os.path.join(tmp, name), 'w') as f:
                f.write(body)

        def shared(out_dir, name, source, *link):
            os.makedirs(os.path.join(tmp, out_dir), exist_ok=True)
            run(cc, '-shared', '-fPIC', '-o', os.path.join(out_dir, name), source, f'-Wl,-soname,{name}', *link)

        def program(out, *link):
            os.makedirs(os.path.dirname(os.path.join(tmp, out)), exist_ok=True)
            run(cc, '-o', out, 'main.c', *link)

        src('b.c', 'int b(void) { return 2; }\n')
        src('a.c', 'int b(void);\nint a(void) { return b() + 1; }\n')
        src('main.c', 'int a(void);\nint main(void) { return a() == 3 ? 0 : 1; }\n')
        new = '-Wl,--enable-new-dtags'
        # flat: libb, liba (needs libb, RUNPATH $ORIGIN) and programs beside them
        shared('flat', 'libb.so', 'b.c', new)
        shared('flat', 'liba.so', 'a.c', '-Lflat', '-lb', new, '-Wl,-rpath,$ORIGIN')
        lk = ['-Lflat', '-la', '-Wl,-rpath-link,flat', new]
        program('flat/good', *lk, '-Wl,-rpath,$ORIGIN')
        program('flat/absolute', *lk, '-Wl,-rpath,$ORIGIN:' + os.path.join(tmp, 'flat'))
        program('flat/none', *lk)
        program('flat/relative', *lk, '-Wl,-rpath,flat')
        program('flat/rpath', '-Lflat', '-la', '-Wl,-rpath-link,flat', '-Wl,--disable-new-dtags',
                '-Wl,-rpath,$ORIGIN')
        # the rehearsal failure one level down: the program is right, the library it loads has no RUNPATH
        shared('inherit', 'libb.so', 'b.c', new)
        shared('inherit', 'liba.so', 'a.c', '-Linherit', '-lb', new)
        program('inherit/prog', '-Linherit', '-la', '-Wl,-rpath-link,inherit', new, '-Wl,-rpath,$ORIGIN')
        # a library the set does not ship
        shared('elsewhere', 'libb.so', 'b.c', new)
        shared('missing', 'liba.so', 'a.c', '-Lelsewhere', '-lb', new, '-Wl,-rpath,$ORIGIN')
        program('missing/prog', '-Lmissing', '-la', '-Wl,-rpath-link,elsewhere', new, '-Wl,-rpath,$ORIGIN')
        # a layout with the libraries one directory down: $ORIGIN/lib
        shared('nested/lib', 'libb.so', 'b.c', new)
        shared('nested/lib', 'liba.so', 'a.c', '-Lnested/lib', '-lb', new, '-Wl,-rpath,$ORIGIN')
        program('nested/prog', '-Lnested/lib', '-la', '-Wl,-rpath-link,nested/lib', new, '-Wl,-rpath,$ORIGIN/lib')
        src('flat/script', '#!/bin/sh\n')

        cases = [
            ('flat layout, RUNPATH $ORIGIN', ['flat/good'], None),
            ('the libraries themselves', ['flat/liba.so', 'flat/libb.so'], None),
            ('nested layout, RUNPATH $ORIGIN/lib', ['nested/prog'], None),
            ('absolute RUNPATH entry', ['flat/absolute'], 'is an absolute path'),
            ('no RUNPATH', ['flat/none'], 'needs liba.so, which is not a stock system library'),
            ('RUNPATH relative to the working directory', ['flat/relative'], 'is not $ORIGIN-relative'),
            ('DT_RPATH instead of DT_RUNPATH', ['flat/rpath'], 'carries DT_RPATH'),
            ('a loaded library without RUNPATH', ['inherit/prog'], 'liba.so: needs libb.so'),
            ('a library the set does not ship', ['missing/prog'], 'liba.so: needs libb.so'),
            ('not an ELF file', ['flat/script'], 'is not an ELF file'),
            ('a missing file', ['flat/gone'], 'no such file'),
        ]
        for label, files, expect in cases:
            problems = check([os.path.join(tmp, f) for f in files])
            if expect is None and problems:
                failures.append(f'{label}: expected clean, got {problems}')
            elif expect is not None and not any(expect in p for p in problems):
                failures.append(f'{label}: expected a problem containing {expect!r}, got {problems}')
            else:
                print(f'ok   {label}' + (f': {problems[0]}' if problems else ''))
        # and the clean flat layout runs with no environment at all: the loader really takes $ORIGIN
        rc = subprocess.run([os.path.join(tmp, 'flat/good')], env={}, cwd='/').returncode
        if rc != 0:
            failures.append(f'flat/good with an empty environment exited {rc}')
        else:
            print('ok   flat/good runs with an empty environment')
        rc = subprocess.run([os.path.join(tmp, 'flat/none')], env={}, cwd='/', capture_output=True).returncode
        if rc != 127:
            failures.append(f'flat/none with an empty environment exited {rc}, expected 127 (library not found)')
        else:
            print('ok   flat/none fails to load with an empty environment (127)')
    for f in failures:
        print('FAIL ' + f)
    return 1 if failures else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--self-test', action='store_true')
    ap.add_argument('--cc', default=os.environ.get('CC', 'cc'))
    ap.add_argument('files', nargs='*')
    args = ap.parse_args()
    if args.self_test:
        return self_test(args.cc)
    if not args.files:
        ap.error('name at least one file')
    problems = check(args.files)
    for p in problems:
        print(p)
    if not problems:
        print(f'RUNPATH ok: {" ".join(os.path.basename(f) for f in args.files)}')
    return 1 if problems else 0


if __name__ == '__main__':
    sys.exit(main())
