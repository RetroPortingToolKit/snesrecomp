#!/usr/bin/env python3
"""Single-instruction differential fuzzer: recompiled C vs interp816.

    python fuzz/insnfuzz/run.py --quick            # 400 cases, ~1 minute
    python fuzz/insnfuzz/run.py --full             # 8000 cases
    python fuzz/insnfuzz/run.py --seed 7 --count 2000
    python fuzz/insnfuzz/run.py --seed 7 --case 1234   # rerun one case

No ROM is needed. See docs/INSN_FUZZ.md.
"""
from __future__ import annotations

import argparse
import concurrent.futures as cf
import multiprocessing as mp
import os
import pathlib
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))

import gen  # noqa: E402

DEFAULT_TOOLCHAIN = pathlib.Path(
    os.path.expanduser('~/.local/share/retcomm/toolchains/cmake-clang-v1/latest/bin'))


def find_cc():
    cc = os.environ.get('CC')
    if cc:
        return cc
    for name in ('clang', 'gcc', 'cc'):
        cand = DEFAULT_TOOLCHAIN / (name + ('.exe' if os.name == 'nt' else ''))
        if cand.is_file():
            return str(cand)
    for name in ('clang', 'gcc', 'cc'):
        if shutil.which(name):
            return shutil.which(name)
    sys.exit('insnfuzz: no C compiler (set CC)')


def physical_cores():
    n = os.cpu_count() or 2
    return max(1, n // 2)


def build(out, seed, ids, jobs, cc, opt):
    out.mkdir(parents=True, exist_ok=True)
    per = max(1, (len(ids) + jobs - 1) // jobs)
    chunks = [ids[k:k + per] for k in range(0, len(ids), per)]
    work = [(seed, ch, str(out / f'cases_{n:03d}.c')) for n, ch in enumerate(chunks)]
    t0 = time.time()
    rows, errors = [], []
    if jobs > 1 and len(work) > 1:
        with mp.get_context('spawn').Pool(jobs) as pool:
            for r, e in pool.imap_unordered(gen.write_chunk, work):
                rows += r
                errors += e
    else:
        for w in work:
            r, e = gen.write_chunk(w)
            rows += r
            errors += e
    gen.write_table(out / 'cases_table.c', seed, rows)
    t1 = time.time()
    print(f'insnfuzz: generated {len(rows)} cases in {len(work)} units ({t1 - t0:.1f}s)', flush=True)
    for i, mnem, mode, msg in errors:
        print(f'EMIT-ERROR case {i} {mnem} {mode}: {msg}')

    inc = ['-I', str(ROOT / 'runner/src'), '-I', str(ROOT / 'runner/src/snes'), '-I', str(HERE)]
    flags = ['-std=c11', opt, '-w', '-c'] + inc
    srcs = [HERE / 'harness.c', ROOT / 'runner/src/snes/interp816.c', out / 'cases_table.c']
    srcs += [pathlib.Path(w[2]) for w in work]

    def compile_one(src):
        obj = out / (src.stem + '.o')
        p = subprocess.run([cc] + flags + [str(src), '-o', str(obj)],
                           capture_output=True, text=True)
        return src, obj, p

    objs = []
    with cf.ThreadPoolExecutor(jobs) as ex:
        for src, obj, p in ex.map(compile_one, srcs):
            if p.returncode:
                print(p.stdout + p.stderr[-6000:])
                sys.exit(f'insnfuzz: compile failed: {src}')
            objs.append(str(obj))
    exe = out / ('insnfuzz.exe' if os.name == 'nt' else 'insnfuzz')
    p = subprocess.run([cc] + [str(o) for o in objs] + ['-o', str(exe)],
                       capture_output=True, text=True)
    if p.returncode:
        print(p.stdout + p.stderr[-6000:])
        sys.exit('insnfuzz: link failed')
    print(f'insnfuzz: built in {time.time() - t1:.1f}s', flush=True)
    return exe, len(errors)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--count', type=int)
    ap.add_argument('--quick', action='store_true', help='400 cases')
    ap.add_argument('--full', action='store_true', help='8000 cases')
    ap.add_argument('--case', type=int, help='build and run only this case index')
    ap.add_argument('--jobs', type=int, default=physical_cores())
    ap.add_argument('--max-print', type=int, default=3,
                    help='repros printed per mismatch group')
    ap.add_argument('--cycles', action='store_true',
                    help='treat cycle mismatches as failures and print them')
    ap.add_argument('--opt', default='-O1')
    ap.add_argument('--out', help='build directory (default build/insnfuzz/s<seed>)')
    args = ap.parse_args()

    count = args.count or (8000 if args.full else 400)
    import regressions
    pinned = regressions.cases()
    if args.case is not None:
        ids = [c for c in pinned if c['id'] == args.case] or [args.case]
    else:
        ids = list(range(count)) + pinned
    out = pathlib.Path(args.out) if args.out else ROOT / 'build' / 'insnfuzz' / (
        f's{args.seed}' + (f'_c{args.case}' if args.case is not None else f'_n{count}'))
    cc = find_cc()
    exe, emit_errors = build(out, args.seed, ids, args.jobs, cc, args.opt)
    cmd = [str(exe), '--max-print', str(args.max_print)]
    if args.cycles:
        cmd.append('--cycles')
    rc = subprocess.run(cmd).returncode
    if rc or emit_errors:
        print(f'rerun one case: python fuzz/insnfuzz/run.py --seed {args.seed} --case <N>')
    return 1 if (rc or emit_errors) else 0


if __name__ == '__main__':
    sys.exit(main())
