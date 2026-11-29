#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Self-contained NDS32 user-mode ISA regression test.  A minimal static ELF
# is assembled in memory (no external toolchain), the instruction under test
# is patched into its code, and QEMU is expected to write the architectural
# result to stdout.  Run with QEMU=/path/to/qemu-nds32, or pass the runner as
# the first argument.

import os
import struct
import subprocess
import sys
import tempfile

BASE = 0x8000
CODE = 0x74
BUF = 0x200
IMAGE_SIZE = 0x328
SHDR_OFF = 0x300

SYSCALL = 0x6400000B  # syscall #0: number comes from r15


def movi(rt, imm):
    return (0x22 << 25) | (rt << 20) | (imm & 0xFFFFF)


def sethi(rt, imm):
    return (0x23 << 25) | (rt << 20) | (imm & 0xFFFFF)


def ori(rt, ra, imm):
    return (0x2C << 25) | (rt << 20) | (ra << 15) | (imm & 0x7FFF)


def swi(rt, ra, off):
    return (0x0A << 25) | (rt << 20) | (ra << 15) | ((off >> 2) & 0x7FFF)


def li(rt, value):
    return [sethi(rt, (value >> 12) & 0xFFFFF), ori(rt, rt, value & 0xFFF)]


def alu2(group, sub, rt=9, ra=1, rb=2):
    return ((0x21 << 25) | (rt << 20) | (ra << 15) | (rb << 10) |
            (group << 6) | sub)


def simd(sub, rt=9, ra=1, rb=2):
    return (0x38 << 25) | (rt << 20) | (ra << 15) | (rb << 10) | sub


def make_elf(insn, a, b):
    code = li(1, a) + li(2, b) + [insn] + li(8, BASE + BUF)
    code += [swi(9, 8, 0), movi(15, 64), movi(0, 1)]
    code += li(1, BASE + BUF) + [movi(2, 4), SYSCALL]
    code += [movi(15, 94), movi(0, 0), SYSCALL]

    image = bytearray(IMAGE_SIZE)
    image[:52] = struct.pack(
        '<16sHHIIIIIHHHHHH',
        b'\x7fELF\x01\x01\x01\x00' + b'\0' * 8,
        2, 167, 1, BASE + CODE, 52, SHDR_OFF, 0x30000042,
        52, 32, 2, 40, 1, 0)
    image[52:84] = struct.pack('<IIIIIIII', 1, 0, BASE, BASE,
                               SHDR_OFF, SHDR_OFF + 0x1000, 7, 0x1000)
    image[84:116] = struct.pack('<IIIIIIII', 0x6474E551, 0, 0, 0, 0, 0,
                                6, 0x10)
    for i, word in enumerate(code):
        image[CODE + 4 * i:CODE + 4 * i + 4] = struct.pack('>I', word)
    return bytes(image)


# (name, encoding, operand a, operand b, expected r9)
CASES = [
    ('pbsad', simd(0), 0x12345678, 0x7FFFFFFF, 0x00000268),
    ('pbsada', simd(1), 0x12345678, 0x7FFFFFFF, 0x00000268),
    ('kaddw', alu2(0, 0x18), 0x7FFFFFFF, 1, 0x7FFFFFFF),
    ('ksubw', alu2(0, 0x19), 0x80000000, 0xFFFFFFFF, 0x80000001),
    ('kaddh', alu2(1, 0x18), 0x7FFFFFFF, 1, 0xFFFF8000),
    ('ksubh', alu2(1, 0x19), 0x80000000, 0xFFFFFFFF, 0xFFFF8000),
    ('kadd16', alu2(2, 0x00), 0x7FFF0000, 0x00010000, 0x7FFF0000),
    ('ksub16', alu2(2, 0x01), 0x00010001, 0x00020002, 0xFFFFFFFF),
    ('kadd8', alu2(2, 0x04), 0x7FFF0000, 0x00010000, 0x7F000000),
    ('ksub8', alu2(2, 0x05), 0x12340000, 0x00005678, 0x1234AA88),
]


def main():
    qemu = sys.argv[1] if len(sys.argv) > 1 else os.environ.get('QEMU')
    if not qemu:
        print('usage: nds32_isa_probe.py QEMU_BINARY', file=sys.stderr)
        return 2
    failed = 0
    for name, insn, a, b, want in CASES:
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, 'probe.elf')
            with open(path, 'wb') as out:
                out.write(make_elf(insn, a, b))
            os.chmod(path, 0o755)
            run = subprocess.run([qemu, path], capture_output=True, timeout=10)
            got = struct.unpack('<I', run.stdout)[0] if len(run.stdout) == 4 else None
            ok = run.returncode == 0 and got == want
            print(f'{name}: rc={run.returncode} r9={got:#010x} '
                  f'expected={want:#010x} {"OK" if ok else "FAIL"}')
            failed += not ok
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
