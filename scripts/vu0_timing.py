#!/usr/bin/env python3
"""Places where a program reads a result of the first vector unit (macro mode, COP2) before the console has it.

    python scripts/vu0_timing.py <game ELF>

The flags of an instruction reach the clip, MAC and status registers four cycles after it, a quotient or root reaches Q after seven
(VRSQRT: thirteen) or with VWAITQ. The translator and the interpreter apply them at once, except for a CFC2 of the clip register as the very
next instruction (clip_read_first in recomp/codegen.cpp). A game that relies on an old value shows up here:

  * CFC2 of the clip, MAC or status register fewer than four instructions behind one that writes it;
  * an instruction that takes Q behind a VDIV, VSQRT or VRSQRT without a VWAITQ between them, or CFC2 of Q the same way;
  * a VCLIP, division or flag read in the delay slot of a branch (what follows it is somewhere else; to be looked at by hand).

Instructions are counted, not cycles: two may go in one cycle, stalls make it more. Data that looks like instructions shows up too, so
only runs of code count: a place with an unknown instruction within eight words is left out. Exit code 1 when a place is found.
"""
import struct
import sys

Q_USERS = {0x1C, 0x20, 0x21, 0x24, 0x25}  # the same numbers in both tables: MULq ADDq MADDq SUBq MSUBq, and to ACC
DIVISIONS = {0x38: 7, 0x39: 7, 0x3A: 13}
NO_FLAGS = set(range(0x10, 0x18)) | {0x1D, 0x2F, 0x30, 0x31} | set(range(0x34, 0x44))  # ITOF FTOI ABS NOP MOVE MR32 LQI .. RXOR
# primary opcodes, SPECIAL functions and REGIMM codes the R5900 does not have
NOT_PRIMARY = {0x13, 0x1D, 0x30, 0x32, 0x34, 0x35, 0x38, 0x3A, 0x3B, 0x3C, 0x3D}


def kind(w):
    """What an instruction does to the pipelines: a set of words."""
    op, sub = w >> 26, w >> 21 & 31
    if op in NOT_PRIMARY:
        return {'unknown'}
    if op in (1, 2, 3, 4, 5, 6, 7, 20, 21, 22, 23) or (op == 0 and w & 63 in (8, 9)) or (op in (16, 17, 18) and sub == 8):
        return {'branch'}
    if op != 0x12:
        return set()
    if sub == 2:
        return {{16: 'read status', 17: 'read mac', 18: 'read clip', 22: 'read q'}.get(w >> 11 & 31, 'cfc2')}
    if sub in (1, 5, 6):
        return set()
    if sub < 16:
        return {'unknown'}
    f = w & 63
    if f < 0x3C:
        if f >= 0x30 or 0x10 <= f <= 0x17 or f in (0x1D, 0x1F, 0x2B, 0x2F):  # the integer ones, MAX and MINI
            return set()
        return {'flags', 'use q'} if f in Q_USERS else {'flags'}
    s = (w >> 6 & 31) << 2 | (w & 3)
    if s == 0x1F:
        return {'clip'}
    if s in DIVISIONS:
        return {'divide'}
    if s == 0x3B:
        return {'wait q'}
    if s in NO_FLAGS:
        return set()
    return {'flags', 'use q'} if s in Q_USERS else {'flags'}


def check(words, base):
    kinds = [kind(w) for w in words]
    found = []
    for i, k in enumerate(kinds):
        if not k or 'unknown' in k or any('unknown' in x for x in kinds[max(0, i - 8):i + 9]):
            continue
        at = base + i * 4
        for read, writers in (('read clip', {'clip'}), ('read mac', {'flags'}), ('read status', {'flags', 'divide'})):
            if read in k:
                for d in range(1, 4):
                    if i >= d and kinds[i - d] & writers:
                        found.append((at, f'{read}, {d} behind the instruction that writes it'))
                        break
        if k & {'use q', 'read q'}:
            for d in range(1, 14):
                if i < d or 'wait q' in kinds[i - d]:
                    break
                if 'divide' in kinds[i - d]:
                    found.append((at, f'Q taken {d} behind a division, without VWAITQ'))
                    break
        if i and 'branch' in kinds[i - 1] and k & {'clip', 'divide', 'read clip', 'read mac', 'read status', 'read q'}:
            found.append((at, 'in a delay slot: ' + ', '.join(sorted(k))))
    return found


def segments(elf):
    if elf[:4] != b'\x7fELF':
        raise SystemExit('not an ELF file')
    table, = struct.unpack_from('<I', elf, 28)
    count, = struct.unpack_from('<H', elf, 44)
    for n in range(count):
        kind_, offset, address, _, size = struct.unpack_from('<5I', elf, table + 32 * n)
        if kind_ == 1 and size >= 4:
            yield address, struct.unpack_from(f'<{size // 4}I', elf, offset)


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    found = []
    for address, words in segments(open(sys.argv[1], 'rb').read()):
        found += check(words, address)
    for at, what in found:
        print(f'0x{at:08X}  {what}')
    print(f'{len(found)} places')
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main())
