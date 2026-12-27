#!/usr/bin/env python3
"""scripts/vu0_timing.py on made-up code (no game data): what it finds and what it leaves alone."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'scripts'))
from vu0_timing import check  # noqa: E402

CLIP, WAITQ, DIV, NOP2 = 0x4BC419FF, 0x4A0003BF, 0x4A0403BC | 1 << 11, 0x4A0002FF
MUL, MULQ, ADDAQ = 0x4BE4186A, 0x4BE0189C, 0x4BE0183C | 8 << 6
CLIPREAD, MACREAD, STATUSREAD, QREAD, BEQ, NOP = 0x484E9000, 0x484E8800, 0x484E8000, 0x484EB000, 0x10000003, 0

cases = [
    ([CLIP, CLIPREAD], 1), ([CLIP, NOP, NOP, CLIPREAD], 1), ([CLIP, NOP, NOP, NOP, CLIPREAD], 0),
    ([CLIP, NOP, NOP, NOP, CLIP, CLIPREAD], 1),
    ([MUL, MACREAD], 1), ([MUL, NOP2, STATUSREAD], 1), ([MUL, CLIPREAD], 0), ([CLIP, MACREAD], 0), ([MUL, NOP, NOP, NOP, MACREAD], 0),
    ([DIV, MULQ], 1), ([DIV, WAITQ, MULQ], 0), ([DIV, NOP, NOP, QREAD], 1), ([DIV, WAITQ, QREAD], 0), ([DIV, WAITQ, NOP, MULQ, MULQ], 0),
    ([DIV, NOP, STATUSREAD], 1), ([DIV, MUL], 0), ([DIV, ADDAQ], 1),
    ([BEQ, CLIP], 1), ([BEQ, NOP, CLIP], 0), ([BEQ, CLIPREAD], 1), ([BEQ, MULQ], 0),
    ([CLIP, CLIPREAD, 0xF0000000], 0),  # data
]
bad = 0
for words, expected in cases:
    found = check(words, 0x1000)
    if len(found) != expected:
        bad += 1
        print('expected', expected, 'got', found, 'for', ' '.join(f'{w:08X}' for w in words))
print(f'vu0 timing: {len(cases)} cases, {bad} wrong')
sys.exit(1 if bad else 0)
