#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Assemble and decode the NDS32 privileged/system opcode corpus, then report
# which families have a translation in target/nds32/translate.c.  This script
# only needs the Andes binutils (assembler + objdump); it does not need QEMU
# to be built and it does not execute any instruction.  "Implemented" here
# means "decoded and translated by QEMU", not "executed under a kernel".
#
# Usage:
#   NDS32_AS=/path/to/nds32le-linux-as \
#   NDS32_OBJDUMP=/path/to/nds32le-linux-objdump \
#   python3 tests/nds32_kernel_opcodes.py
#
# Optional:
#   NDS32_BINUTILS_ASM_C=/path/to/binutils/opcodes/nds32-asm.c
#       Enables an independent enumeration of the assembler opcode table.
#   STRICT=1  Exit non-zero if any corpus encoding is not implemented.

import os
import re
import subprocess
import sys
import tempfile

# (family, label, assembly).  Every line assembles with -march=v3 -mall-ext.
CORPUS = [
    # MISC 0x02 / 0x03 -- system register access
    ("mfsr/mtsr", "mfsr psw", "mfsr $r1,$psw"),
    ("mfsr/mtsr", "mfsr ivb", "mfsr $r1,$ivb"),
    ("mfsr/mtsr", "mfsr mmu_ctl", "mfsr $r1,$mmu_ctl"),
    ("mfsr/mtsr", "mfsr raw", "mfsr $r1,#0x80"),
    ("mfsr/mtsr", "mtsr psw", "mtsr $r1,$psw"),
    ("mfsr/mtsr", "mtsr ivb", "mtsr $r1,$ivb"),
    ("mfsr/mtsr", "mtsr tlb_misc", "mtsr $r1,$tlb_misc"),
    ("mfsr/mtsr", "mtsr raw", "mtsr $r1,#0x80"),
    # MISC 0x03 special forms
    ("setend/setgie", "setend.l", "setend.l"),
    ("setend/setgie", "setend.b", "setend.b"),
    ("setend/setgie", "setgie.d", "setgie.d"),
    ("setend/setgie", "setgie.e", "setgie.e"),
    # MISC 0x04, 0x05..0x0d
    ("iret", "iret", "iret"),
    ("trap", "trap 5", "trap #5"),
    ("trap", "trap 0", "trap #0"),
    ("teqz/tnez", "teqz", "teqz $r1,#5"),
    ("teqz/tnez", "tnez", "tnez $r1,#5"),
    ("barriers", "dsb", "dsb"),
    ("barriers", "isb", "isb"),
    ("barriers", "msync all", "msync all"),
    ("barriers", "msync store", "msync store"),
    ("barriers", "msync default", "msync"),
    ("barriers", "isync", "isync $r1"),
    ("break/syscall", "break 7", "break #7"),
    ("break/syscall", "break 0", "break #0"),
    ("break/syscall", "syscall 9", "syscall #9"),
    ("break/syscall", "syscall 0", "syscall #0"),
    ("standby", "no_wake_grant", "standby no_wake_grant"),
    ("standby", "wake_grant", "standby wake_grant"),
    ("standby", "wait_done", "standby wait_done"),
    # MISC 0x01 -- all CCTL operand forms and every named subtype
    ("cctl", "l1d_ix_inval", "cctl $r2,l1d_ix_inval"),
    ("cctl", "l1d_ix_wb", "cctl $r2,l1d_ix_wb"),
    ("cctl", "l1d_ix_wbinval", "cctl $r2,l1d_ix_wbinval"),
    ("cctl", "l1d_va_inval", "cctl $r2,l1d_va_inval,1level"),
    ("cctl", "l1d_va_wb", "cctl $r2,l1d_va_wb,1level"),
    ("cctl", "l1d_va_wbinval", "cctl $r2,l1d_va_wbinval,alevel"),
    ("cctl", "l1d_va_fillck", "cctl $r2,l1d_va_fillck"),
    ("cctl", "l1d_va_ulck", "cctl $r2,l1d_va_ulck"),
    ("cctl", "l1i_ix_inval", "cctl $r2,l1i_ix_inval"),
    ("cctl", "l1i_va_inval", "cctl $r2,l1i_va_inval,1level"),
    ("cctl", "l1i_va_fillck", "cctl $r2,l1i_va_fillck"),
    ("cctl", "l1i_va_ulck", "cctl $r2,l1i_va_ulck"),
    ("cctl", "l1d_ix_rtag", "cctl $r3,$r2,l1d_ix_rtag"),
    ("cctl", "l1d_ix_rwd", "cctl $r3,$r2,l1d_ix_rwd"),
    ("cctl", "l1i_ix_rtag", "cctl $r3,$r2,l1i_ix_rtag"),
    ("cctl", "l1i_ix_rwd", "cctl $r3,$r2,l1i_ix_rwd"),
    ("cctl", "l1d_ix_wtag", "cctl $r3,$r2,l1d_ix_wtag"),
    ("cctl", "l1d_ix_wwd", "cctl $r3,$r2,l1d_ix_wwd"),
    ("cctl", "l1i_ix_wtag", "cctl $r3,$r2,l1i_ix_wtag"),
    ("cctl", "l1i_ix_wwd", "cctl $r3,$r2,l1i_ix_wwd"),
    ("cctl", "l1d_invalall", "cctl l1d_invalall"),
    ("cctl", "l1d_wball 1level", "cctl l1d_wball,1level"),
    ("cctl", "l1d_wball alevel", "cctl l1d_wball,alevel"),
    ("cctl", "raw stx", "cctl $r3,$r2,9,1level"),
    # MISC 0x0e -- all named TLBOP operations
    ("tlbop", "targetread", "tlbop $r2,targetread"),
    ("tlbop", "targetwrite", "tlbop $r2,targetwrite"),
    ("tlbop", "rwrite", "tlbop $r2,rwrite"),
    ("tlbop", "rwritelock", "tlbop $r2,rwritelock"),
    ("tlbop", "unlock", "tlbop $r2,unlock"),
    ("tlbop", "invalidate", "tlbop $r2,invalidate"),
    ("tlbop", "probe", "tlbop $r3,$r2,probe"),
    ("tlbop", "flua", "tlbop flua"),
    # JREG privileged DT/IT forms
    ("jreg dtit", "jr.itoff", "jr.itoff $r2"),
    ("jreg dtit", "jral.iton", "jral.iton $r3,$r2"),
    ("jreg dtit", "ret.itoff", "ret.itoff $r2"),
]

# Families translated by target/nds32/translate.c.  Every corpus entry
# belongs to one of these; entries outside them would be printed as missing.
IMPLEMENTED = {
    "mfsr/mtsr", "setend/setgie", "iret", "trap", "teqz/tnez",
    "barriers", "break/syscall", "standby", "cctl", "tlbop", "jreg dtit",
}

# Privileged/system opcodes present in binutils but deliberately not
# translated by this CPU model, with the concrete reason.
OUT_OF_SCOPE = [
    ("mfcp/mtcp (coprocessor)", "No coprocessor is modelled; OP6 COP raises ETYPE_COPROC."),
    ("MISC SPECL (0x0f)", "No binutils mnemonic and no documented semantics."),
    ("FPU control registers", "No FP register file in this CPU model."),
]


def assemble(as_path, objdump_path):
    source = ".text\n.globl start\nstart:\n" + "".join(
        "    %s\n" % asm for _, _, asm in CORPUS)
    with tempfile.TemporaryDirectory(prefix="nds32-kernel-opcodes-") as tmp:
        src = os.path.join(tmp, "corpus.s")
        obj = os.path.join(tmp, "corpus.o")
        with open(src, "w") as out:
            out.write(source)
        cmd = [as_path, "-march=v3", "-mall-ext", "-mno-all-relax",
               "-o", obj, src]
        result = subprocess.run(cmd, text=True, capture_output=True)
        if result.returncode:
            print("assembler failed (%s):" % " ".join(cmd), file=sys.stderr)
            print(result.stderr, file=sys.stderr)
            return None
        if result.stderr.strip():
            print("assembler warnings:\n" + result.stderr.rstrip())
        result = subprocess.run([objdump_path, "-d", obj], text=True,
                                capture_output=True)
        if result.returncode:
            print("objdump failed:", result.stderr, file=sys.stderr)
            return None
        return result.stdout


LINE_RE = re.compile(r"^\s*[0-9a-f]+:\s+((?:[0-9a-f]{2}\s+)+)\s*(.*)$")


def decode(disassembly):
    words = []
    for line in disassembly.splitlines():
        match = LINE_RE.match(line)
        if not match:
            continue
        raw = bytes.fromhex(match.group(1).replace(" ", ""))
        words.append((int.from_bytes(raw, "big"), match.group(2).strip()))
    return words


def enumerate_binutils(path):
    """Count privileged opcode-table entries straight from binutils source."""
    if not path or not os.path.isfile(path):
        return None
    text = open(path, encoding="utf-8", errors="replace").read()
    counts = {}
    for family, pattern in [
        ("MISC", r'\{"[a-z0-9._]+",[^\n]*MISC \('),
        ("JREG dtit", r'\{"(?:jr|jral|ret)",[^\n]*%dtit'),
        ("cctl", r'\{"cctl",'),
        ("tlbop", r'\{"tlbop",'),
    ]:
        counts[family] = len(re.findall(pattern, text))
    return counts


def main():
    as_path = os.environ.get("NDS32_AS", "nds32le-linux-as")
    objdump_path = os.environ.get("NDS32_OBJDUMP", "nds32le-linux-objdump")

    disassembly = assemble(as_path, objdump_path)
    if disassembly is None:
        return 2
    words = decode(disassembly)
    if len(words) != len(CORPUS):
        print("expected %d encodings, decoded %d" % (len(CORPUS), len(words)),
              file=sys.stderr)
        return 2

    print("NDS32 privileged/system opcode corpus")
    print("assembler: %s" % as_path)
    print("objdump:   %s" % objdump_path)
    print()
    print("%-17s %6s %6s %6s %6s  %s" %
          ("family", "cases", "decoded", "impl", "missing", "status"))
    families = {}
    for (family, label, _), (encoding, text) in zip(CORPUS, words):
        row = families.setdefault(family, [0, 0, 0])
        row[0] += 1
        row[1] += 1
        if family in IMPLEMENTED:
            row[2] += 1
    for family in sorted(families):
        cases, decoded, impl = families[family]
        missing = decoded - impl
        print("%-17s %6d %6d %6d %6d  %s" %
              (family, cases, decoded, impl, missing,
               "OK" if not missing else "MISSING"))

    print()
    print("individual encodings")
    for (family, label, _), (encoding, text) in zip(CORPUS, words):
        print("  %-28s 0x%08x  %-4s  %s" %
              (label, encoding,
               "impl" if family in IMPLEMENTED else "MISS", text))

    counts = enumerate_binutils(os.environ.get("NDS32_BINUTILS_ASM_C"))
    if counts:
        print()
        print("binutils opcode table (independent enumeration)")
        for family in sorted(counts):
            print("  %-14s %d entries" % (family, counts[family]))
    else:
        print()
        print("binutils opcode table: SKIP (set NDS32_BINUTILS_ASM_C to "
              "opcodes/nds32-asm.c)")

    print()
    print("not translated (out of scope, not hidden)")
    for name, reason in OUT_OF_SCOPE:
        print("  %-26s %s" % (name, reason))

    total = len(CORPUS)
    done = sum(1 for family, _, _ in CORPUS if family in IMPLEMENTED)
    print()
    print("summary: %d/%d corpus encodings implemented, %d missing" %
          (done, total, total - done))
    print("This is a decode/translation inventory only.  It is not evidence "
          "that any instruction executed under a kernel.")
    if os.environ.get("STRICT") == "1" and done != total:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
