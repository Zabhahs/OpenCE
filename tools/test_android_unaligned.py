"""The 32-bit ARM host's emulation of misaligned loads and stores, against
the ARM Architecture Reference Manual (ARMv7-A and ARMv7-R, A32 encodings).

port/android/host/host_memory.c does in its SIGBUS handler the guest's
loads and stores that the processor refuses at an address that is not a
multiple of 4 (LDRD, STRD, LDM, STM, VLDR, VSTR, VLDM, VSTM), and must leave
to the processor every other instruction (LDR, STR, LDRH, STRH, LDRSH and
LDRSB do any address) and every encoding it does not know. Its decoder
(unaligned_do and the lookup of the VFP registers in the signal frame) is
taken from the source and compiled for the runner, 32-bit, against a signal
frame laid out as the kernel's (port/android/tests/unaligned_test.c).

Each instruction of the table is encoded here from its fields, and what it
loads, stores and writes back is worked out here from the manual's
pseudocode for it, not from the decoder. A wrong expectation, and decoders
with a fault put in, must fail.
"""
import os
from pathlib import Path
import shutil
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[1]
HOST_MEMORY = ROOT / "port/android/host/host_memory.c"
MEMORY_SIZE = 2048
MASK = 0xFFFFFFFF
AL = 0xE
PC, SP, LR = 15, 13, 14


def between(text, start, end):
    first = text.index(start)
    return text[first:text.index(end, first)]


def decoder_source(text):
    return (between(text, "#define VFP_FRAME_MAGIC", "/* copies 32 bytes")
            + between(text, "static struct vfp_frame *vfp_frame_of(", "static int in_unaligned_probe("))


def build(directory, name, source):
    compiler = shutil.which(os.environ.get("CC", "clang"))
    if not compiler:
        pytest.skip("clang required")
    work = directory / name
    work.mkdir()
    (work / "unaligned.inc").write_text(source)
    # (32-bit, as the host on the device: an address is a register's value)
    target = (["--target=i686-pc-windows-msvc", "-fuse-ld=lld", "-D_CRT_SECURE_NO_WARNINGS"]
              if os.name == "nt" else ["-m32"])
    executable = work / ("test.exe" if os.name == "nt" else "test")
    result = subprocess.run(
        [compiler, *target, "-std=gnu89", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-O2",
         "-I", str(work), str(ROOT / "port/android/tests/unaligned_test.c"), "-o", str(executable)],
        capture_output=True, text=True)
    assert result.returncode == 0, result.stdout + result.stderr
    return executable


# ---------- the machine, as the manual describes it

class Machine:
    def __init__(self, base):
        self.base = base
        self.r = [(0x0A000000 + 0x01010101 * index) & MASK for index in range(15)]
        # (d0 to d31, low word first: s0 to s31 are d0 to d15's halves)
        self.s = [(0x40000000 + 0x00010203 * index) & MASK for index in range(64)]
        self.mem = bytearray((index * 37 + 11) & 0xFF for index in range(MEMORY_SIZE))
        self.pc = base + 0x700
        self.vfp = True

    def copy(self):
        other = Machine(self.base)
        other.r, other.s, other.mem = list(self.r), list(self.s), bytearray(self.mem)
        other.pc, other.vfp = self.pc, self.vfp
        return other

    def reg(self, number):
        # (the pc reads as the instruction's address and 8)
        return (self.pc + 8) & MASK if number == PC else self.r[number]

    def offset(self, address):
        offset = (address - self.base) & MASK
        assert offset + 4 <= MEMORY_SIZE, f"{address:#x} is outside the test's memory"
        return offset

    def load(self, address):
        offset = self.offset(address)
        return int.from_bytes(self.mem[offset:offset + 4], "little")

    def store(self, address, value):
        offset = self.offset(address)
        self.mem[offset:offset + 4] = (value & MASK).to_bytes(4, "little")


class Instruction:
    """An encoding and its effect: run changes a machine as the manual says
    and gives back the first address the instruction uses"""

    def __init__(self, word, kind, run):
        self.word, self.kind, self.run = word, kind, run


def dual(load, rt, rn, offset=0, mode="offset", rm=None, subtract=False, cond=AL):
    """LDRD and STRD (immediate, literal, register), encoding A1"""
    p = 0 if mode == "post" else 1
    w = 1 if mode == "pre" else 0
    op2 = 0xD if load else 0xF
    if rm is None:
        u = 0 if offset < 0 else 1
        imm = abs(offset)
        assert imm < 256
        word = ((cond << 28) | (p << 24) | (u << 23) | (1 << 22) | (w << 21) | (rn << 16) | (rt << 12)
                | ((imm >> 4) << 8) | (op2 << 4) | (imm & 15))
    else:
        u = 0 if subtract else 1
        word = (cond << 28) | (p << 24) | (u << 23) | (w << 21) | (rn << 16) | (rt << 12) | (op2 << 4) | rm

    def run(m):
        # (LDRD (literal): Align(PC, 4))
        base = m.reg(rn) & ~3 if rn == PC else m.reg(rn)
        amount = m.reg(rm) if rm is not None else abs(offset)
        offset_address = (base + amount if u else base - amount) & MASK
        address = offset_address if p else base
        if load:
            m.r[rt] = m.load(address)
            m.r[rt + 1] = m.load(address + 4)
        else:
            m.store(address, m.reg(rt))
            m.store(address + 4, m.reg(rt + 1))
        if (not p or w) and rn != PC:
            m.r[rn] = offset_address
        return address
    return Instruction(word, "LDRD" if load else "STRD", run)


def multiple(load, rn, registers, mode="ia", writeback=False, user=False):
    """LDM and STM (IA, IB, DA, DB), encoding A1; user: the ^ forms"""
    p = 1 if mode in ("ib", "db") else 0
    u = 1 if mode in ("ia", "ib") else 0
    word = ((AL << 28) | (0b100 << 25) | (p << 24) | (u << 23) | (int(user) << 22) | (int(writeback) << 21)
            | (int(load) << 20) | (rn << 16) | sum(1 << register for register in registers))

    def run(m):
        count = len(registers)
        base = m.reg(rn)
        start = {"ia": base, "ib": base + 4, "da": base - 4 * count + 4, "db": base - 4 * count}[mode] & MASK
        address = start
        values = [m.reg(register) for register in sorted(registers)]
        for register, value in zip(sorted(registers), values):
            if load:
                if register != PC:
                    m.r[register] = m.load(address)
            else:
                m.store(address, value)
            address += 4
        if writeback and rn != PC:
            m.r[rn] = (base + 4 * count if u else base - 4 * count) & MASK
        return start
    return Instruction(word, "LDM" if load else "STM", run)


def vfp_fields(double, register):
    # (a double is D:Vd, a single Vd:D)
    return (register >> 4, register & 15) if double else (register & 1, register >> 1)


def vfp_transfer(load, double, register, rn, offset, cond=AL):
    """VLDR and VSTR, encodings A1 (double) and A2 (single)"""
    assert offset % 4 == 0 and abs(offset) < 1024
    u = 0 if offset < 0 else 1
    d, vd = vfp_fields(double, register)
    word = ((cond << 28) | (0b1101 << 24) | (u << 23) | (d << 22) | (int(load) << 20) | (rn << 16) | (vd << 12)
            | ((0xB if double else 0xA) << 8) | (abs(offset) // 4))

    def run(m):
        base = m.reg(rn) & ~3 if rn == PC else m.reg(rn)
        address = (base + abs(offset) if u else base - abs(offset)) & MASK
        halves = [2 * register, 2 * register + 1] if double else [register]
        for index, half in enumerate(halves):
            if load:
                m.s[half] = m.load(address + 4 * index)
            else:
                m.store(address + 4 * index, m.s[half])
        return address
    return Instruction(word, "VLDR" if load else "VSTR", run)


def vfp_multiple(load, double, first, count, rn, mode="ia", writeback=False, imm8=None):
    """VLDM and VSTM, encodings A1 (doubles) and A2 (singles); imm8 for
    encodings that are not of a list"""
    p = 0 if mode == "ia" else 1
    u = 0 if mode == "db" else 1
    d, vd = vfp_fields(double, first)
    if imm8 is None:
        imm8 = 2 * count if double else count
    word = ((AL << 28) | (0b110 << 25) | (p << 24) | (u << 23) | (d << 22) | (int(writeback) << 21)
            | (int(load) << 20) | (rn << 16) | (vd << 12) | ((0xB if double else 0xA) << 8) | imm8)

    def run(m):
        base = m.reg(rn)
        address = base if u else (base - 4 * imm8) & MASK
        start = address
        if writeback and rn != PC:
            m.r[rn] = (base + 4 * imm8 if u else base - 4 * imm8) & MASK
        halves = ([half for register in range(first, first + count) for half in (2 * register, 2 * register + 1)]
                  if double else list(range(first, first + count)))
        for half in halves:
            if half < 64:
                if load:
                    m.s[half] = m.load(address)
                else:
                    m.store(address, m.s[half])
            address += 4
        return start
    return Instruction(word, "VLDM" if load else "VSTM", run)


def word_transfer(load, rt, rn, offset=0, mode="offset", rm=None, shift=0, subtract=False):
    """LDR and STR (immediate, register with LSL), encoding A1: done by the processor"""
    p = 0 if mode == "post" else 1
    w = 1 if mode == "pre" else 0
    if rm is None:
        u = 0 if offset < 0 else 1
        word = ((AL << 28) | (0b010 << 25) | (p << 24) | (u << 23) | (w << 21) | (int(load) << 20) | (rn << 16)
                | (rt << 12) | abs(offset))
    else:
        u = 0 if subtract else 1
        word = ((AL << 28) | (0b011 << 25) | (p << 24) | (u << 23) | (w << 21) | (int(load) << 20) | (rn << 16)
                | (rt << 12) | (shift << 7) | rm)

    def run(m):
        amount = (m.reg(rm) << shift) & MASK if rm is not None else abs(offset)
        return (m.reg(rn) + amount if u else m.reg(rn) - amount) & MASK if p else m.reg(rn)
    return Instruction(word, "-", run)


def halfword(name, rt, rn, offset=0, mode="offset", rm=None):
    """LDRH, STRH, LDRSH, LDRSB (immediate, register), encoding A1: done by the processor"""
    op2 = {"ldrh": 0xB, "strh": 0xB, "ldrsh": 0xF, "ldrsb": 0xD}[name]
    load = name != "strh"
    p = 0 if mode == "post" else 1
    w = 1 if mode == "pre" else 0
    if rm is None:
        u = 0 if offset < 0 else 1
        imm = abs(offset)
        word = ((AL << 28) | (p << 24) | (u << 23) | (1 << 22) | (w << 21) | (int(load) << 20) | (rn << 16)
                | (rt << 12) | ((imm >> 4) << 8) | (op2 << 4) | (imm & 15))
    else:
        u = 1
        word = ((AL << 28) | (p << 24) | (u << 23) | (w << 21) | (int(load) << 20) | (rn << 16) | (rt << 12)
                | (op2 << 4) | rm)

    def run(m):
        amount = m.reg(rm) if rm is not None else abs(offset)
        return (m.reg(rn) + amount if u else m.reg(rn) - amount) & MASK if p else m.reg(rn)
    return Instruction(word, "-", run)


def raw(word, address_of):
    return Instruction(word, "-", address_of)


def with_bits(instruction, set_bits=0, cond=None):
    word = instruction.word | set_bits
    if cond is not None:
        word = (word & 0x0FFFFFFF) | (cond << 28)
    return Instruction(word, instruction.kind, instruction.run)


# ---------- the table

class Case:
    def __init__(self, name, instruction, done, registers=None, pc=None, fault=None, vfp=True):
        self.name, self.instruction, self.done = name, instruction, done
        self.registers = registers or {}
        self.pc, self.fault, self.vfp = pc, fault, vfp

    def prepare(self, base):
        """the machine before, the fault address the kernel reports, and the
        machine after (the same one if the instruction is to be refused)"""
        before = Machine(base)
        for register, offset in self.registers.items():
            before.r[register] = (base + offset) & MASK if isinstance(offset, int) else offset[1]
        if self.pc is not None:
            before.pc = base + self.pc
        before.vfp = self.vfp
        after = before.copy()
        address = self.instruction.run(after)
        fault = address if self.fault is None else base + self.fault
        if self.done:
            after.pc = before.pc + 4
        else:
            after = before.copy()
        return before, fault, after


def value(number):
    """a register's value that is not an address in the test's memory"""
    return ("value", number)


DONE = [
    # LDRD, STRD
    Case("ldrd-offset", dual(True, 4, 1), True, {1: 0x02}),
    Case("ldrd-negative-offset", dual(True, 4, 1, -6), True, {1: 0x20}),
    Case("ldrd-pre-index-writeback", dual(True, 2, 1, 8, "pre"), True, {1: 0x12}),
    Case("ldrd-post-index", dual(True, 2, 1, -12, "post"), True, {1: 0x31}),
    Case("ldrd-register", dual(True, 6, 1, rm=2), True, {1: 0x10, 2: value(6)}),
    Case("ldrd-register-negative-writeback", dual(True, 6, 1, mode="pre", rm=2, subtract=True), True,
         {1: 0x40, 2: value(0x0E)}),
    Case("ldrd-register-post-index", dual(True, 8, 3, mode="post", rm=0), True, {3: 0x51, 0: value(0x20)}),
    Case("ldrd-literal", dual(True, 0, PC, 0x0A), True, pc=0x40),
    Case("ldrd-literal-negative", dual(True, 10, PC, -0xFF), True, pc=0x400),
    Case("ldrd-sp-base", dual(True, 4, SP, 2), True, {SP: 0x80}),
    Case("ldrd-into-r12-sp", dual(True, 12, 1), True, {1: 0x6A}),
    Case("strd-offset", dual(False, 4, 1, 3), True, {1: 0x100}),
    Case("strd-pre-index-negative-writeback", dual(False, 2, 1, -4, "pre"), True, {1: 0x116}),
    Case("strd-register-post-index", dual(False, 2, 1, mode="post", rm=4), True, {1: 0x121, 4: value(0x30)}),
    Case("strd-sp-pre-index", dual(False, 6, SP, -8, "pre"), True, {SP: 0x18E}),
    Case("strd-pc-base", dual(False, 0, PC, 0x12), True, pc=0x200),
    # LDM, STM
    Case("ldmia", multiple(True, 1, [4, 5, 6]), True, {1: 0x02}),
    Case("ldmia-writeback", multiple(True, 1, [2, 3, 12], writeback=True), True, {1: 0x2E}),
    Case("ldmib-writeback", multiple(True, 1, [4, 5, 6, 7], "ib", True), True, {1: 0x41}),
    Case("ldmda", multiple(True, 1, [4, 5], "da"), True, {1: 0x63}),
    Case("ldmdb-writeback", multiple(True, 1, [4, 5, 6], "db", True), True, {1: 0x8A}),
    Case("ldm-base-in-list", multiple(True, 1, [0, 1, 2]), True, {1: 0x9E}),
    Case("ldm-sp-base", multiple(True, SP, [0, 1, 2, 3]), True, {SP: 0xC2}),
    Case("pop-without-pc", multiple(True, SP, [4, 5, 6, 7, 8, 9, 10, 11, LR], writeback=True), True, {SP: 0xD6}),
    Case("stmia-writeback", multiple(False, 0, [2, 3, 12], writeback=True), True, {0: 0x101}),
    Case("stmib", multiple(False, 1, list(range(4, 12)), "ib"), True, {1: 0x142}),
    Case("stmda-writeback", multiple(False, 2, [0, 1], "da", True), True, {2: 0x187}),
    Case("stmdb", multiple(False, 3, [5, 6, 7], "db"), True, {3: 0x1A5}),
    Case("push", multiple(False, SP, [4, 5, 6, 7, 8, LR], "db", True), True, {SP: 0x1FE}),
    Case("stm-base-in-list", multiple(False, 1, [0, 1, 2]), True, {1: 0x212}),
    # VLDR, VSTR
    Case("vldr-single", vfp_transfer(True, False, 0, 9, 0), True, {9: 0x02}),
    Case("vstr-single", vfp_transfer(False, False, 0, 0, 0), True, {0: 0x06}),
    Case("vldr-single-odd-negative", vfp_transfer(True, False, 5, 1, -8), True, {1: 0x2A}),
    Case("vldr-s31-largest-offset", vfp_transfer(True, False, 31, 2, 0x3FC), True, {2: 0x10A}),
    Case("vstr-s31", vfp_transfer(False, False, 31, 1, 4), True, {1: 0x13E}),
    Case("vldr-d16", vfp_transfer(True, True, 16, 0, 0), True, {0: 0x152}),
    Case("vldr-double-largest-negative", vfp_transfer(True, True, 3, 4, -0x3FC), True, {4: 0x7FE}),
    Case("vstr-d31", vfp_transfer(False, True, 31, 5, 8), True, {5: 0x166}),
    Case("vldr-sp-base", vfp_transfer(True, True, 8, SP, 4), True, {SP: 0x17A}),
    # VLDM, VSTM
    Case("vldmia-singles", vfp_multiple(True, False, 4, 4, 1), True, {1: 0x1C2}),
    Case("vldmia-doubles-writeback", vfp_multiple(True, True, 8, 3, 1, writeback=True), True, {1: 0x1E6}),
    Case("vldmdb-doubles-writeback", vfp_multiple(True, True, 16, 2, 2, "db", True), True, {2: 0x236}),
    Case("vstmia-singles-writeback", vfp_multiple(False, False, 0, 3, 0, writeback=True), True, {0: 0x249}),
    Case("vpush", vfp_multiple(False, True, 8, 8, SP, "db", True), True, {SP: 0x2C2}),
    Case("vldmia-d30-d31", vfp_multiple(True, True, 30, 2, 3), True, {3: 0x2E2}),
    Case("vldmia-singles-odd-first", vfp_multiple(True, False, 3, 5, 6), True, {6: 0x30E}),
    Case("vstmia-s31", vfp_multiple(False, False, 31, 1, 1), True, {1: 0x33A}),
]

REFUSED = [
    # what the processor does at any address
    Case("ldr", word_transfer(True, 0, 1), False, {1: 0x01}),
    Case("str-pre-index-negative", word_transfer(False, 2, 1, -3, "pre"), False, {1: 0x45}),
    Case("ldr-register-lsl", word_transfer(True, 0, 1, rm=2, shift=2), False, {1: 0x21, 2: value(3)}),
    Case("str-register-lsl-negative", word_transfer(False, 3, 1, rm=2, shift=1, subtract=True), False,
         {1: 0x81, 2: value(8)}),
    Case("ldrh", halfword("ldrh", 0, 1, 2), False, {1: 0x01}),
    Case("strh-pre-index", halfword("strh", 0, 1, -2, "pre"), False, {1: 0x43}),
    Case("ldrsh", halfword("ldrsh", 0, 1), False, {1: 0x03}),
    Case("ldrsb", halfword("ldrsb", 0, 1), False, {1: 0x03}),
    Case("ldrsh-register", halfword("ldrsh", 0, 1, rm=2), False, {1: 0x11, 2: value(2)}),
    # LDRD, STRD the manual leaves undefined or unpredictable, or not misaligned
    Case("ldrd-odd-first-register", dual(True, 3, 1), False, {1: 0x02}),
    Case("ldrd-lr-pc", dual(True, LR, 1), False, {1: 0x02}),
    Case("ldrd-writeback-into-base", dual(True, 2, 2, 4, "pre"), False, {2: 0x02}),
    Case("ldrd-post-index-w-set", with_bits(dual(True, 4, 1, 4, "post"), 1 << 21), False, {1: 0x02}),
    Case("strd-pc-base-writeback", dual(False, 4, PC, 2, "pre"), False, pc=0x40),
    Case("ldrd-register-nonzero-sbz", with_bits(dual(True, 4, 1, rm=2), 0x100), False, {1: 0x10, 2: value(6)}),
    Case("ldrd-aligned", dual(True, 4, 1), False, {1: 0x04}),
    Case("ldrd-fault-elsewhere", dual(True, 4, 1), False, {1: 0x02}, fault=0x40),
    Case("ldrd-unconditional-space", dual(True, 4, 1, cond=0xF), False, {1: 0x02}),
    # LDM, STM
    Case("ldm-with-pc", multiple(True, 1, [4, PC]), False, {1: 0x02}),
    Case("ldm-pc-base", multiple(True, PC, [4, 5]), False, pc=0x40),
    Case("ldm-writeback-base-in-list", multiple(True, 1, [1, 2], writeback=True), False, {1: 0x02}),
    Case("ldm-empty-list", raw(0xE8910000, lambda m: m.reg(1)), False, {1: 0x02}),
    Case("ldm-user-registers", multiple(True, 1, [4, 5], user=True), False, {1: 0x02}),
    Case("ldm-aligned", multiple(True, 1, [4, 5]), False, {1: 0x08}),
    # VLDR, VSTR, VLDM, VSTM
    Case("vldr-pc-base-aligned", vfp_transfer(True, False, 2, PC, -12), False, pc=0x40),
    Case("vldr-without-vfp-record", vfp_transfer(True, False, 0, 9, 0), False, {9: 0x02}, vfp=False),
    Case("vldr-fault-past-it", vfp_transfer(True, False, 0, 9, 0), False, {9: 0x02}, fault=0x06),
    Case("vldr-unconditional-space", vfp_transfer(True, False, 4, 1, 0, cond=0xF), False, {1: 0x02}),
    Case("fldmx", vfp_multiple(True, True, 0, 2, 1, imm8=5), False, {1: 0x02}),
    Case("vldm-increment-before", vfp_multiple(True, False, 0, 2, 1, "ib", True), False, {1: 0x02}),
    Case("vldm-past-d31", vfp_multiple(True, True, 31, 2, 1), False, {1: 0x02}),
    Case("vldm-past-s31", vfp_multiple(True, False, 30, 4, 1), False, {1: 0x02}),
    Case("vldm-17-doubles", vfp_multiple(True, True, 0, 17, 1), False, {1: 0x02}),
    Case("vldm-pc-base", vfp_multiple(True, False, 0, 2, PC), False, pc=0x40),
    Case("vldm-no-registers", vfp_multiple(True, False, 0, 0, 1), False, {1: 0x02}),
    # VMOV d0, r2, r3 and VLD1.8 {d0}, [r1]: in the same spaces, not loads the handler does
    Case("vmov-core-to-double", raw(0xEC432B10, lambda m: m.reg(1)), False, {1: 0x02}),
    Case("vld1", raw(0xF421070F, lambda m: m.reg(1)), False, {1: 0x02}),
]


# ---------- running them

def state(machine):
    return {"r": list(machine.r), "pc": machine.pc, "cpsr": 0x10, "s": list(machine.s), "mem": bytes(machine.mem)}


def run_case(executable, case):
    process = subprocess.Popen([str(executable)], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True)
    try:
        line = process.stdout.readline().split()
        assert len(line) == 2 and line[0] == "base", f"{case.name}: the test program did not start"
        base = int(line[1], 16)
        before, fault, after = case.prepare(base)
        given = (f"word {case.instruction.word:#010x} pc {before.pc:#x} fault {fault:#x} vfp {int(before.vfp)}\n"
                 f"r {' '.join(hex(v) for v in before.r)}\ns {' '.join(hex(v) for v in before.s)}\n"
                 f"mem {before.mem.hex()}\n")
        out, err = process.communicate(given, timeout=15)
    finally:
        if process.poll() is None:
            process.kill()
    assert process.returncode == 0, f"{case.name}: exit {process.returncode}: {err}"
    words = out.split()
    result = {"ret": int(words[words.index("ret") + 1]), "kind": words[words.index("kind") + 1]}
    at = words.index("r") + 1
    result["r"] = [int(v, 16) for v in words[at:at + 15]]
    result["pc"] = int(words[words.index("pc") + 1], 16)
    result["cpsr"] = int(words[words.index("cpsr") + 1], 16)
    at = words.index("s") + 1
    result["s"] = [int(v, 16) for v in words[at:at + 64]]
    result["mem"] = bytes.fromhex(words[words.index("mem") + 1])
    expected = state(after)
    expected["ret"] = int(case.done)
    expected["kind"] = case.instruction.kind if case.done else "-"
    return expected, result


def differences(expected, actual):
    found = []
    for key in ("ret", "kind", "pc", "cpsr"):
        if expected[key] != actual[key]:
            found.append(f"{key}: expected {expected[key]}, got {actual[key]}")
    for index, (want, got) in enumerate(zip(expected["r"], actual["r"])):
        if want != got:
            found.append(f"r{index}: expected {want:#010x}, got {got:#010x}")
    for index, (want, got) in enumerate(zip(expected["s"], actual["s"])):
        if want != got:
            found.append(f"VFP word {index} (d{index // 2}): expected {want:#010x}, got {got:#010x}")
    for index, (want, got) in enumerate(zip(expected["mem"], actual["mem"])):
        if want != got:
            found.append(f"memory +{index:#x}: expected {want:#04x}, got {got:#04x}")
    return found


@pytest.fixture(scope="module")
def decoder(tmp_path_factory):
    return build(tmp_path_factory.mktemp("android-unaligned"), "decoder", decoder_source(HOST_MEMORY.read_text()))


def test_table_names_are_unique():
    names = [case.name for case in DONE + REFUSED]
    assert len(names) == len(set(names))


@pytest.mark.parametrize("case", DONE + REFUSED, ids=lambda case: case.name)
def test_instruction(decoder, case):
    expected, actual = run_case(decoder, case)
    assert not differences(expected, actual), "\n".join([case.name, *differences(expected, actual)])


def test_wrong_expectation_is_caught(decoder):
    """the comparison itself: a loaded value off by one bit, and a refused
    instruction expected to be done, must each be reported"""
    case = next(case for case in DONE if case.name == "ldrd-offset")
    expected, actual = run_case(decoder, case)
    assert not differences(expected, actual)
    expected["r"][5] ^= 1
    assert differences(expected, actual) == [f"r5: expected {expected['r'][5]:#010x}, got {actual['r'][5]:#010x}"]

    case = next(case for case in REFUSED if case.name == "ldrsh")
    wrong = Case("ldrsh-as-done", case.instruction, True, case.registers)
    expected, actual = run_case(decoder, wrong)
    assert any(line.startswith("ret:") for line in differences(expected, actual))


# decoders with one fault each, which the table must find
MUTATIONS = {
    "decrement-after-as-before": ("(pre ? base - size : base - size + 4)", "(pre ? base - size + 4 : base - size)"),
    "single-without-d-bit": ("(((instruction >> 12) & 15) << 1) | ((instruction >> 22) & 1)",
                             "(((instruction >> 12) & 15) << 1)"),
    "dual-without-load-bit": ("(instruction & 0x0e1000d0) == 0x000000d0", "(instruction & 0x0e0000d0) == 0x000000d0"),
    "post-index-at-moved": ("address = pre ? moved : base;", "address = moved;"),
}


@pytest.mark.parametrize("name", sorted(MUTATIONS))
def test_table_finds_a_fault(tmp_path, name):
    old, new = MUTATIONS[name]
    source = decoder_source(HOST_MEMORY.read_text())
    assert old in source, f"{name}: the decoder no longer has {old!r}; update the mutation"
    executable = build(tmp_path, name, source.replace(old, new))
    failed = []
    for case in DONE + REFUSED:
        try:
            expected, actual = run_case(executable, case)
        except AssertionError:
            failed.append(case.name)
            continue
        if differences(expected, actual):
            failed.append(case.name)
    assert failed, f"{name}: no case of the table fails with the fault put in"
