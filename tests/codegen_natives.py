#!/usr/bin/env python3
"""Native hooks in the translator's output (eerecomp --natives, docs in runtime/include/ps2/native.hpp).

A made-up program (no game data): main calls a function that returns 5.
  * without --natives, and with a list that holds only comments, every generated file is the same, byte for byte;
  * with the function's address in the list its entry asks ps2::native_call() and returns to the caller when that says
    the call was handled; the table lists the address and hands it to the runtime; the output compiles;
  * an address in a delay slot, an address outside the code and a line that is not an address are refused.
"""
from pathlib import Path
import argparse
import shutil
import struct
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--recompiler', type=Path, default=root / 'build/tools/eerecomp')
args = parser.parse_args()
compiler = shutil.which('clang++')
if not compiler:
    raise SystemExit('clang++ required (the runtime headers use clang builtins; GCC cannot compile them)')


def translate(work, name, natives=None, ok=True):
    out = work / name
    command = [str(args.recompiler.resolve()), str(work / 'input.elf'), '--entries', str(work / 'entries.txt'), '--out', str(out)]
    if natives is not None:
        (work / (name + '.txt')).write_text(natives)
        command += ['--natives', str(work / (name + '.txt'))]
    result = subprocess.run(command, capture_output=True, text=True)
    assert (result.returncode == 0) == ok, (name, result.returncode, result.stdout, result.stderr)
    return out, result.stdout + result.stderr


def files(folder):
    return {p.name: p.read_bytes() for p in sorted(folder.iterdir())}


with tempfile.TemporaryDirectory(prefix='ps2-natives-test-') as temp:
    work = Path(temp)
    code = [
        0x0C040004,  # 100000  jal 0x100010
        0x00000000,  # 100004  nop
        0x0000000D,  # 100008  break
        0x00000000,  # 10000C  nop
        0x24020005,  # 100010  addiu v0, zero, 5
        0x03E00008,  # 100014  jr ra
        0x00000000,  # 100018  nop
    ]
    data = bytearray(0x100 + 4 * len(code))
    data[:7] = b'\x7fELF\x01\x01\x01'
    struct.pack_into('<HHIIIIIHHHHHH', data, 16, 2, 8, 1, 0x100000, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    struct.pack_into('<8I', data, 52, 1, 0x100, 0x100000, 0, 4 * len(code), 4 * len(code), 5, 4)
    struct.pack_into('<%dI' % len(code), data, 0x100, *code)
    (work / 'input.elf').write_bytes(data)
    (work / 'entries.txt').write_text('')

    plain, _ = translate(work, 'plain')
    empty, _ = translate(work, 'empty', '# nothing here\n\n   # nor here\n')
    assert files(plain) == files(empty), 'a list without addresses changed the output'
    assert not any(b'native' in text for text in files(plain).values()), 'the output mentions native hooks without a list'

    hooked, said = translate(work, 'hooked', '# the function\n00100010 five() returns 5\n')
    assert '1 native hook' in said, said
    got = files(hooked)
    units = b''.join(text for name, text in got.items() if name.startswith('unit_'))
    line = b'if (native_call(c, 0x00100010u)) { c.pc = c.r[31].w[0]; return; }'
    assert units.count(line) == 1, 'the hook is not in the function once'
    assert units.count(b'native_call') == 1
    assert b'#include "ps2/native.hpp"' in got['units.hpp']
    assert b'kNatives[] = {' in got['table.cpp'] and b'0x00100010u' in got['table.cpp']
    assert b'ps2::native::compiled(gen::kNatives, 1u);' in got['table.cpp']
    without = {name: text.replace(b'    ' + line + b'\n', b'').replace(b'    ' + line + b'\r\n', b'') for name, text in got.items() if name.startswith('unit_')}
    same = {name: text for name, text in files(plain).items() if name.startswith('unit_')}
    assert without == same, 'the hook changed more than its own line'
    subprocess.run([compiler, '-std=c++20', '-fsyntax-only', '-I' + str(root / 'runtime/include'), '-I' + str(hooked),
                    *map(str, hooked.glob('*.cpp'))], check=True)

    for name, text, expect in (('slot', '100004\n', 'cannot be used'), ('outside', '00200000\n', 'cannot be used'), ('word', 'five\n', '')):
        _, said = translate(work, name, text, ok=False)
        assert expect in said, (name, said)
print('Native hooks regression passed')
