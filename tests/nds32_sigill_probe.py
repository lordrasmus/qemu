#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Self-contained user-mode ISA regression corpus.  The instruction words and
# expected results are regenerated from tables below; a minimal static ELF is
# built in memory and QEMU must execute each word without an illegal-instruction
# trap and produce the measured result.  No assembler or sysroot is needed.
#
# Usage: QEMU=/path/to/qemu-nds32 python3 tests/nds32_sigill_probe.py
#        python3 tests/nds32_sigill_probe.py /path/to/qemu-nds32

import os
import struct
import subprocess
import sys
import tempfile

BASE = 0x8000
CODE = 0x74
BUF = 0x200
SHDR_OFF = 0x300
IMAGE_SIZE = 0x328
SYSCALL = 0x6400000B

# r1..r7 hold the standard corpus operands; r8 points at a scratch buffer.
OPERANDS = (
    (1, 0x12345678), (2, 0x7FFFFFFF), (3, 0xFFFFFFFE), (4, 0x0000FFFF),
    (5, 0x80000000), (6, 3), (7, 5),
)

# family, instruction word, expected r9
CASES = [
    ('pbsad', 0x70908800, 0x00000268),
    ('pbsada', 0x70908801, 0x00000268),
    ('bset', 0x42908C08, 0x12345678),
    ('ffb', 0x4290880E, 0x00000000),
    ('ffbi', 0x429081CE, 0x00000000),
    ('ffmism', 0x4290880F, 0xFFFFFFFC),
    ('flmism', 0x4290884F, 0xFFFFFFFF),
    ('ffzmism', 0x42908817, 0xFFFFFFFC),
    ('kaddw', 0x42908818, 0x7FFFFFFF),
    ('ksubw', 0x42908819, 0x92345679),
    ('kaddh', 0x42908858, 0xFFFF8000),
    ('ksubh', 0x42908859, 0xFFFF8000),
    ('kdmbb', 0x42908814, 0xFFFF5310),
    ('kdmbt', 0x42908854, 0x56775310),
    ('kdmtb', 0x42908894, 0xFFFFDB98),
    ('kdmtt', 0x429088D4, 0x1233DB98),
    ('khmbb', 0x42908914, 0xFFFFFFFF),
    ('khmbt', 0x42908954, 0x00005677),
    ('khmtb', 0x42908994, 0xFFFFFFFF),
    ('khmtt', 0x429089D4, 0x00001233),
    ('khm16', 0x42908B14, 0x1233FFFF),
    ('khmx16', 0x42908B54, 0x5677FFFF),
    ('kadd16', 0x42908880, 0x7FFF5677),
    ('ksub16', 0x42908881, 0x92355679),
    ('kcras16', 0x42908882, 0x1233D679),
    ('kcrsa16', 0x42908883, 0x12357FFF),
    ('kadd8', 0x42908884, 0x7F335577),
    ('ksub8', 0x42908885, 0x93355779),
    ('ukadd16', 0x42908888, 0x9233FFFF),
    ('uksub16', 0x42908889, 0x00000000),
    ('ukcras16', 0x4290888A, 0xFFFF0000),
    ('ukcrsa16', 0x4290888B, 0x0000D677),
    ('ukadd8', 0x4290888C, 0x91FFFFFF),
    ('uksub8', 0x4290888D, 0x00000000),
    ('sunpkd810', 0x4290808F, 0x00560078),
    ('sunpkd820', 0x4290848F, 0x00340078),
    ('sunpkd830', 0x4290888F, 0x00120078),
    ('sunpkd831', 0x42908C8F, 0x00120056),
    ('zunpkd810', 0x4290908F, 0x00560078),
    ('zunpkd820', 0x4290948F, 0x00340078),
    ('zunpkd830', 0x4290988F, 0x00120078),
    ('zunpkd831', 0x42909C8F, 0x00120056),
    ('kabs16', 0x4290A08F, 0x12345678),
    ('kabs8', 0x4290B08F, 0x12345678),
    ('insb', 0x4290C48F, 0x00007800),
    ('smbb', 0x42908890, 0xFFFFA988),
    ('smbt', 0x42908891, 0x2B3BA988),
    ('smtt', 0x42908892, 0x0919EDCC),
    ('kmabb', 0x42908895, 0xFFFFA988),
    ('kmabt', 0x42908896, 0x2B3BA988),
    ('kmatt', 0x42908897, 0x0919EDCC),
    ('smalda', 0x42908848, 0x09199754),
    ('sclip16', 0x42908CD1, 0x00070007),
    ('uclip16', 0x42908CD9, 0x00070007),
    ('kslli16', 0x42908CED, 0x7FFF7FFF),
    ('kslli', 0x42908CEE, 0x7FFFFFFF),
]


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


def make_elf(insn):
    code = []
    for reg, value in OPERANDS:
        code += li(reg, value)
    code.append(insn)
    code += li(8, BASE + BUF)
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


def regenerate_corpus():
    """Rebuild the corpus from the tables and check that every word is valid."""
    corpus = []
    for family, word, want in CASES:
        op6 = word >> 25
        if op6 not in (0x21, 0x38):
            raise ValueError(f'{family}: unexpected OP6 {op6:#x}')
        corpus.append((family, word, want))
    return corpus


def main():
    qemu = sys.argv[1] if len(sys.argv) > 1 else os.environ.get('QEMU')
    if not qemu or not os.path.isfile(qemu):
        print('usage: nds32_sigill_probe.py QEMU_BINARY', file=sys.stderr)
        return 2
    corpus = regenerate_corpus()
    stats = {}
    failed = 0
    for family, word, want in corpus:
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, 'probe.elf')
            with open(path, 'wb') as out:
                out.write(make_elf(word))
            os.chmod(path, 0o755)
            run = subprocess.run([qemu, path], capture_output=True, timeout=10)
            got = struct.unpack('<I', run.stdout)[0] if len(run.stdout) == 4 else None
            if run.returncode == -4:
                reason = 'SIGILL (illegal instruction)'
                ok = False
            elif run.returncode != 0:
                reason = f'rc={run.returncode}'
                ok = False
            elif got != want:
                reason = f'result {got:#010x}, expected {want:#010x}'
                ok = False
            else:
                reason = f'rc=0 result={got:#010x}'
                ok = True
            counts = stats.setdefault(family, [0, 0, 0])
            counts[0] += ok
            counts[1] += run.returncode == -4
            counts[2] += not ok
            failed += not ok
            print(f'{family}: {reason}')

    print('family totals: ' + ', '.join(
        f'{name}={v[0]}pass/{v[1]}sigill' for name, v in stats.items()))
    print(f'{len(corpus) - failed}/{len(corpus)} cases executed with the '
          f'expected result')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
