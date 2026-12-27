"""TXS and TCS keep S in page 1 in emulation mode and copy 16 bits in native."""
import os
from pathlib import Path
import shutil
import subprocess

import pytest
from v2 import codegen
from v2.ir import Reg, Transfer

ROOT = Path(__file__).resolve().parents[2]


def test_stack_transfer_page(tmp_path):
    compiler = os.environ.get('CC') or shutil.which('gcc') or shutil.which('cc')
    if not compiler:
        pytest.skip('C compiler required')
    body = {name: "\n".join(codegen.emit_op(Transfer(src=src, dst=Reg.S)))
            for name, src in (('txs', Reg.X), ('tcs', Reg.A))}
    source = tmp_path / 'stack_transfer.c'
    source.write_text(f'''
#include <stdio.h>
#include "cpu_state.h"
#include "cpu_trace.h"
#undef cpu_trace_event
#define cpu_trace_event(...) ((void)0)
static void txs(CpuState *cpu) {{ {body['txs']} }}
static void tcs(CpuState *cpu) {{ {body['tcs']} }}
int main(void) {{
    CpuState c = {{0}};
    unsigned s[4];
    c.emulation = 1; c.X = 0xFF; c.A = 0x1234;
    txs(&c); s[0] = c.S; tcs(&c); s[1] = c.S;
    c.emulation = 0; c.X = 0x1FFF; c.A = 0x02FF;
    txs(&c); s[2] = c.S; tcs(&c); s[3] = c.S;
    printf("%04X %04X %04X %04X", s[0], s[1], s[2], s[3]);
    return 0;
}}
''', encoding='utf-8')
    exe = tmp_path / 'stack_transfer.exe'
    build = subprocess.run([compiler, '-std=c11', '-I', str(ROOT / 'runner/src'),
                            '-I', str(ROOT / 'runner/src/snes'), str(source), '-o', str(exe)],
                           capture_output=True, text=True)
    assert build.returncode == 0, build.stderr
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.stdout == '01FF 0134 1FFF 02FF'
