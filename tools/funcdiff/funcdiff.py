#!/usr/bin/env python3
"""Per-function differential tester: compiled C vs the interpreter, seeded.

    python tools/funcdiff/funcdiff.py --exe PORT.exe --rom GAME.sfc \\
        (--state STATE | --input-script INPUT --frame N) \\
        ADDR [ADDR...] [--trials N] [--seed S] [--trial K] [--ram 7E0010:7E0020] ...

Starts the built port headless and unpaced, stops at one frame boundary (the
first after --state, or frame N of a scripted run), and for every ADDR runs N
trials: random A/X/Y (respecting M/X), flags and WRAM ranges, then the
function interpreted and compiled from identical copies of the machine, with
the exits compared. One process per ADDR, --jobs at a time. See
docs/FUNC_DIFF.md.

Exit status: 0 no failure, 1 a failing trial (or a target that cannot be
tested), 2 a setup error.
"""
from __future__ import annotations

import argparse
import concurrent.futures as cf
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time


def physical_cores():
    return max(1, (os.cpu_count() or 2) // 2)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('addrs', nargs='+', help='24-bit function addresses (hex), each a compiled entry')
    ap.add_argument('--exe', required=True, help='the built port')
    ap.add_argument('--rom', help='ROM path (passed as --rom)')
    ap.add_argument('--state', help='save state to start from (--load-state)')
    ap.add_argument('--input-script', help='frame-indexed input played before the test frame')
    ap.add_argument('--frame', type=int, default=1,
                    help='frame boundary of this run to test at (1 = first; default 1)')
    ap.add_argument('--data-dir', help='template data dir (config.ini, keybinds.ini) copied per run')
    ap.add_argument('--wram', help='128 KiB WRAM dump laid over the machine before the trials')
    ap.add_argument('--trials', type=int, default=100)
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--trial', type=int, help='rerun only this trial')
    ap.add_argument('--ram', action='append', default=[],
                    help='WRAM range to randomise, LO:HI inclusive (e.g. 7E0010:7E0020); repeatable')
    ap.add_argument('--mx', help='variants to test, e.g. M1X1,M0X0 (default: every compiled one)')
    ap.add_argument('--db', help='DB: keep (default), pb (the target bank), random, or a hex bank')
    ap.add_argument('--dp', help='D: keep (default), random, or a hex value')
    ap.add_argument('--flags', help='P bits to randomise (default NVZC; "" for none)')
    ap.add_argument('--call', choices=['auto', 'jsr', 'jsl'], help='return frame (default auto)')
    ap.add_argument('--ret', help='return address pushed (hex 24-bit; default target bank:$8000)')
    ap.add_argument('--sp', help='S at the call, hex (default: the machine\'s, if it is in low WRAM)')
    ap.add_argument('--lead', choices=['interp', 'native'], help='how the frames before the test run (default interp)')
    ap.add_argument('--localise', help='failing trials per target to localise to a compiled body (default 1, 0 = off)')
    ap.add_argument('--budget', type=int, help='guest-scope checkpoints per run (default 50,000,000)')
    ap.add_argument('--frames-budget', type=int, help='compiled run deadline in frames of clocks (default 60)')
    ap.add_argument('--max-print', type=int, help='differing trials printed per target (default 10)')
    ap.add_argument('--jobs', type=int, default=physical_cores())
    ap.add_argument('--out', help='keep per-target logs and CSVs here')
    ap.add_argument('--timeout', type=int, default=900, help='seconds per process (default 900)')
    args = ap.parse_args()

    exe = pathlib.Path(args.exe).resolve()
    if not exe.is_file():
        sys.exit(f'funcdiff: no executable {exe}')
    addrs = []
    for a in args.addrs:
        a = a.replace('$', '').replace(':', '')
        if not re.fullmatch(r'[0-9A-Fa-f]{1,6}', a):
            sys.exit(f'funcdiff: bad address {a}')
        addrs.append(a.upper().rjust(6, '0'))

    base = dict(os.environ, SDL_VIDEODRIVER='dummy', SDL_AUDIODRIVER='dummy', SNESRECOMP_RUNAHEAD='0')
    for k in list(base):
        if k.startswith('SNESRECOMP_FUNCDIFF') or k.startswith('SNESRECOMP_ORACLE'):
            base.pop(k)
    opt = {
        'SNESRECOMP_FUNCDIFF_TRIALS': args.trials,
        'SNESRECOMP_FUNCDIFF_SEED': args.seed,
        'SNESRECOMP_FUNCDIFF_TRIAL': args.trial,
        'SNESRECOMP_FUNCDIFF_FRAME': args.frame,
        'SNESRECOMP_FUNCDIFF_RAM': ','.join(args.ram) or None,
        'SNESRECOMP_FUNCDIFF_MX': args.mx,
        'SNESRECOMP_FUNCDIFF_DB': args.db,
        'SNESRECOMP_FUNCDIFF_DP': args.dp,
        'SNESRECOMP_FUNCDIFF_FLAGS': args.flags,
        'SNESRECOMP_FUNCDIFF_CALL': args.call,
        'SNESRECOMP_FUNCDIFF_RET': args.ret,
        'SNESRECOMP_FUNCDIFF_S': args.sp,
        'SNESRECOMP_FUNCDIFF_LEAD': args.lead,
        'SNESRECOMP_FUNCDIFF_LOCALISE': args.localise,
        'SNESRECOMP_FUNCDIFF_BUDGET': args.budget,
        'SNESRECOMP_FUNCDIFF_FRAMES': args.frames_budget,
        'SNESRECOMP_FUNCDIFF_MAX_PRINT': args.max_print,
        'SNESRECOMP_FUNCDIFF_WRAM': str(pathlib.Path(args.wram).resolve()) if args.wram else None,
    }
    for k, v in opt.items():
        if v is not None:
            base[k] = str(v)

    keep = pathlib.Path(args.out).resolve() if args.out else None
    work = keep or pathlib.Path(tempfile.mkdtemp(prefix='funcdiff-'))
    work.mkdir(parents=True, exist_ok=True)

    def one(addr):
        d = work / addr
        if d.exists():
            shutil.rmtree(d)
        d.mkdir(parents=True)
        data = d / 'data'
        if args.data_dir:
            shutil.copytree(args.data_dir, data)
        else:
            data.mkdir()
        cmd = [str(exe), '--no-launcher', '--unpaced', '--data-dir', str(data),
               '--exit-at-frame', str(args.frame + 2)]
        if args.rom:
            cmd += ['--rom', str(pathlib.Path(args.rom).resolve())]
        if args.state:
            cmd += ['--load-state', str(pathlib.Path(args.state).resolve())]
        if args.input_script:
            cmd += ['--input-script', str(pathlib.Path(args.input_script).resolve())]
        env = dict(base, SNESRECOMP_FUNCDIFF=addr, SNESRECOMP_FUNCDIFF_OUT=str(d / 'trials.csv'))
        t0 = time.time()
        try:
            p = subprocess.run(cmd, cwd=d, env=env, capture_output=True, text=True, errors='replace',
                               timeout=args.timeout)
            rc, out, err = p.returncode, p.stdout, p.stderr
        except subprocess.TimeoutExpired as e:
            rc, out, err = 'timeout', (e.stdout or b'').decode(errors='replace') if isinstance(e.stdout, bytes) \
                else (e.stdout or ''), ''
        (d / 'log.txt').write_text(out + '\n--- stderr ---\n' + err, encoding='utf-8')
        return addr, rc, out, err, time.time() - t0

    worst = 0
    with cf.ThreadPoolExecutor(max(1, args.jobs)) as ex:
        for addr, rc, out, err, secs in ex.map(one, addrs):
            lines = [l for l in out.splitlines() if l.startswith('[funcdiff]')]
            print('\n'.join(lines) if lines else f'[funcdiff] ${addr}: no result (exit {rc})')
            if not lines or rc not in (0, 1):
                tail = '\n'.join((err or '').splitlines()[-12:])
                print(f'[funcdiff] ${addr}: process exit {rc} after {secs:.0f}s; stderr tail:\n{tail}')
                worst = max(worst, 2)
            else:
                worst = max(worst, rc)
            sys.stdout.flush()
    if keep:
        print(f'[funcdiff] logs and trial CSVs in {work}')
    else:
        shutil.rmtree(work, ignore_errors=True)
    return worst


if __name__ == '__main__':
    sys.exit(main())
