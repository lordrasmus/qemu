#!/usr/bin/env python3
"""Differential test: every NDS32 opcode row, QEMU against the Andes simulator.

Each case runs the same statically linked ELF twice from an identical machine
state: once under qemu-nds32 through its gdbstub, once under the simulator
built into the Andes gdb.  At a breakpoint just past the instruction both runs
are asked for all 32 general registers, the whole scratch area and the eight
double FPU registers, and the two answers must be equal.

The Andes toolchain is not part of QEMU, so the test reports that it was
skipped when the toolchain is not installed.  Set NDS32_TOOLPREFIX to the
toolchain prefix (default nds32le-linux, looked up on PATH) and QEMU to the
qemu-nds32 to measure.

  NDS32_TOOLPREFIX=/opt/andes/bin/nds32le-linux \\
  QEMU=build/qemu-nds32 tests/nds32_sim_diff.py
"""
import importlib.util
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

TOOL = os.environ.get("NDS32_TOOLPREFIX", "nds32le-linux")
QEMU = os.environ.get("QEMU", "build/qemu-nds32")
JOBS = int(os.environ.get("JOBS", "12"))
GDB_TIMEOUT_SEC = 25
SCRATCH_BYTES = 2048
SP_OFFSET = 1024
FPU_DUMP_OFFSET = 1536
FPU_DUMP_WORDS = 16

# $r1 to $r7 carry operands worth telling apart; $r0, $r8, $fp and $gp address
# the scratch area, $sp sits inside it and $lp points just past the slot.  $r9
# is the destination the opcode table favours, and starts at zero as it does
# under the kernel.
OPERANDS = {9: 0, 1: 0x12345678, 2: 0x7fffffff, 3: 0xfffffffe, 4: 0x0000ffff,
            5: 0x80000000, 6: 3, 7: 5}

# The simulator writes $lp before it reads the target register, so its jral5
# $lp lands on the return address rather than where $lp pointed.  The register
# is both operand and result there, which the ISA leaves open; every other row
# the simulator implements has to agree.
EXPECTED_DIFFER = {"jral5_239"}

spec = importlib.util.spec_from_file_location(
    "nds32_cases", pathlib.Path(__file__).with_name("nds32_sigill_zero.py"))
cases_mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cases_mod)


def prologue():
    out = ["\tla\t$r0, scratch"]
    for n in range(1, 28):
        if n in OPERANDS:
            out.append(f"\tli\t$r{n}, {OPERANDS[n]:#x}")
        elif n == 8:
            out.append("\tla\t$r8, scratch+128")
        else:
            out.append(f"\tli\t$r{n}, {(n * 0x01010101):#x}")
    return out + ["\tla\t$fp, scratch", "\tla\t$gp, scratch",
                  f"\tla\t$sp, scratch+{SP_OFFSET}", "\tla\t$lp, done",
                  "\tswi\t$lp, [$sp+#12]"]


def source(words):
    """One case: the prologue, the instruction, padding, then the FPU spill.

    The spill runs after the breakpoint at done, so the register it needs as a
    base is free to be the instruction's own destination.
    """
    slot = ["\t.byte\t" + ", ".join(f"{(int(w, 16) >> s) & 0xff:#04x}"
                                    for s in (24, 16, 8, 0)) for w in words]
    return "\n".join([
        "\t.text", "\t.globl _start", "_start:", *prologue(),
        "\t.align 2", "slot:", *slot, *["\tnop"] * 8, "done:",
        f"\tla\t$r9, scratch+{FPU_DUMP_OFFSET}",
        *[f"\tfsdi\t$fd{i}, [$r9+#{8 * i}]" for i in range(8)],
        "fpdone:", "\tnop", "\tnop",
        "\t.data", "\t.align 4", "scratch:",
        f"\t.fill\t{SCRATCH_BYTES}, 1, 0x5a", ""])


def dump_words(tag, offset, count):
    return (f'printf "{tag}"\nset $i = 0\nwhile $i < {count}\n'
            f'  printf " %08x", *(unsigned int *)((char *)&scratch + {offset}'
            ' + $i * 4)\n  set $i = $i + 1\nend\nprintf "\\n"\n')


GDB_DUMP = (
    'printf "PC %08x %08x\\n", $pc, (unsigned int)&done\n'
    'printf "REGS"\n'
    + "".join(f'printf " %08x", $r{n}\n' for n in range(32))
    + 'printf "\\n"\n'
    + dump_words("MEM", 0, SCRATCH_BYTES // 4)
    + "continue\n"
    + dump_words("FPMEM", FPU_DUMP_OFFSET, FPU_DUMP_WORDS))


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def parse(out):
    pc = regs = mem = None
    fpmem = []
    for line in out.splitlines():
        if line.startswith("PC "):
            pc = tuple(line.split()[1:3])
        elif line.startswith("REGS"):
            regs = line.split()[1:]
        elif line.startswith("MEM"):
            mem = line.split()[1:]
        elif line.startswith("FPMEM"):
            fpmem = line.split()[1:]
    return pc, regs, (mem + fpmem if mem is not None else None)


def run_gdb(script, elf, tmp, name):
    path = pathlib.Path(tmp) / name
    path.write_text(script)
    try:
        done = subprocess.run([TOOL + "-gdb", "-q", "-batch", "-x", str(path),
                               str(elf)], capture_output=True, text=True,
                              timeout=GDB_TIMEOUT_SEC)
    except subprocess.TimeoutExpired:
        return None, None, None
    return parse(done.stdout)


def run_sim(elf, tmp):
    return run_gdb("set confirm off\nset height 0\n"
                   "target sim --memory-size 16m\nload\n"
                   "break done\nbreak fpdone\nrun\n" + GDB_DUMP,
                   elf, tmp, "sim.gdb")


def run_qemu(elf, tmp):
    port = free_port()
    qemu = subprocess.Popen([QEMU, "-g", str(port), str(elf)],
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        return run_gdb("set confirm off\nset height 0\n"
                       f"target remote :{port}\n"
                       "break done\nbreak fpdone\ncontinue\n"
                       + GDB_DUMP + "kill\n", elf, tmp, "qemu.gdb")
    finally:
        qemu.kill()
        qemu.wait()


def compare(name, words):
    with tempfile.TemporaryDirectory() as tmp:
        asm = pathlib.Path(tmp) / "case.S"
        elf = pathlib.Path(tmp) / "case.elf"
        asm.write_text(source(words))
        build = subprocess.run(
            [TOOL + "-gcc", "-nostdlib", "-static", "-Wa,-mfpu-sp-ext",
             "-Wa,-mfpu-dp-ext", "-Wa,-mfpu-fma", "-Wa,-mdx-regs",
             "-Wa,-mmac", "-o", str(elf), str(asm)],
            capture_output=True, text=True)
        if build.returncode:
            return name, "build", build.stderr.strip().splitlines()[-1:]
        spc, sregs, smem = run_sim(elf, tmp)
        qpc, qregs, qmem = run_qemu(elf, tmp)
    if sregs is None or smem is None:
        return name, "sim-fault", []
    if qregs is None or qmem is None:
        return name, "qemu-fault", []
    if spc[0] != spc[1]:
        return name, "sim-unsupported", [f"simulator stopped at {spc[0]}"]
    if qpc[0] != qpc[1]:
        return name, "qemu-stray", [f"qemu stopped at {qpc[0]}"]
    off = len(smem) - FPU_DUMP_WORDS
    diff = [f"$r{i}: sim={a} qemu={b}"
            for i, (a, b) in enumerate(zip(sregs, qregs)) if a != b]
    diff += [(f"fpu+{4 * (i - off):#x}" if i >= off else f"mem+{4 * i:#x}")
             + f": sim={a} qemu={b}"
             for i, (a, b) in enumerate(zip(smem, qmem)) if a != b]
    return name, ("match" if not diff else "differ"), diff


def one(case):
    name, mnem, word, code = case
    words = word if isinstance(word, list) else [
        word if len(word) == 8 else f"{int(word, 16):04x}8400"]
    return (*compare(name, words), mnem, code)


def main():
    for tool in (TOOL + "-gcc", TOOL + "-gdb"):
        if shutil.which(tool) is None:
            print(f"skipped: {tool} not found; set NDS32_TOOLPREFIX")
            return 0
    if not os.access(QEMU, os.X_OK):
        print(f"skipped: {QEMU} is not executable; set QEMU")
        return 0

    cases = [(n, m, w, 'U') for n, m, w, s in cases_mod.CASES
             if w is not None and m not in cases_mod.PRIVILEGED]
    cases += [(n, m, w, 'F') for n, m, w, s in cases_mod.FPU_CASES]
    cases += [(n, m, w, 'C') for n, m, w, s in cases_mod.COP_CASES]

    # Positive control: a nop has to stop at done on both sides and agree.
    control = compare("nop", [f"{cases_mod.NOP:08x}"])
    assert control[1] == "match", f"positive control failed: {control}"

    with ThreadPoolExecutor(max_workers=JOBS) as pool:
        results = list(pool.map(one, cases))

    counts = {}
    for _, verdict, _, _, _ in results:
        counts[verdict] = counts.get(verdict, 0) + 1
    print(f"cases: {len(results)}")
    for verdict in sorted(counts):
        print(f"  {verdict:<16} {counts[verdict]}")
    for name, verdict, detail, mnem, code in results:
        if verdict != "match":
            print(f"{verdict:<16} {code} {name} ({mnem}): {detail[:4]}")
    assert not counts.get("qemu-fault") and not counts.get("qemu-stray"), \
        "qemu did not reach the breakpoint in every case"
    differ = {name for name, verdict, _, _, _ in results if verdict == "differ"}
    assert differ == EXPECTED_DIFFER, \
        f"differences the simulator did not have before: {differ ^ EXPECTED_DIFFER}"
    return 0


if __name__ == "__main__":
    sys.exit(main())
