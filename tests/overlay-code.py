"""Verify an overlay-image --dump-plan fixture with unicorn==2.1.4; never run DWM code."""
from pathlib import Path
import argparse
import itertools
import json
import random
import struct
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_CODE
from unicorn.x86_const import *

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("plan", type=Path)
parser.add_argument("--dll", type=Path, default=Path("C:/Windows/System32/dwmcore.dll"))
args = parser.parse_args()
profile = json.loads(args.plan.read_text())
disk = args.dll.read_bytes()
FUNCTION = profile["functionRva"]
assert FUNCTION, "This test covers the relocatable function layout"
BASE, STACK, OBJECTS = 0x180000000, 0x2000000, 0x4000000
pe = struct.unpack_from("<I", disk, 0x3C)[0]
sections = []
for i in range(struct.unpack_from("<H", disk, pe + 6)[0]):
    p = pe + 24 + struct.unpack_from("<H", disk, pe + 20)[0] + i * 40
    size, rva, rawsize, raw = struct.unpack_from("<IIII", disk, p + 8)
    sections.append((size, rva, rawsize, raw))
image = bytearray(profile["imageSize"])
for size, rva, rawsize, raw in sections:
    image[rva:rva + rawsize] = disk[raw:raw + rawsize]
def relative(rva, operand, length):
    return rva + length + struct.unpack_from("<i", image, rva + operand)[0]

GUARD = relative(FUNCTION + 0x496, 1, 5)
HARDWARE = relative(FUNCTION + 0x4B3, 1, 5)
EXIT = relative(FUNCTION + 0x479, 2, 6)
modified = bytearray(image)
for edit in profile["edits"]:
    rva = edit["rva"]
    before, after = bytes.fromhex(edit["before"]), bytes.fromhex(edit["after"])
    assert image[rva:rva + len(before)] == before
    modified[rva:rva + len(after)] = after

def machine(patched):
    uc = Uc(UC_ARCH_X86, UC_MODE_64)
    uc.mem_map(BASE, len(image))
    uc.mem_write(BASE, bytes(modified if patched else image))
    uc.mem_map(STACK, 0x10000)
    uc.mem_map(OBJECTS, 0x10000)
    uc.reg_write(UC_X86_REG_RSP, STACK + 0x8000)
    uc.reg_write(UC_X86_REG_RBP, STACK + 0x8000)
    return uc

gprs = [UC_X86_REG_RAX, UC_X86_REG_RBX, UC_X86_REG_RCX, UC_X86_REG_RDX,
        UC_X86_REG_RSI, UC_X86_REG_RDI, UC_X86_REG_R8, UC_X86_REG_R9,
        UC_X86_REG_R10, UC_X86_REG_R11, UC_X86_REG_R12, UC_X86_REG_R13,
        UC_X86_REG_R14, UC_X86_REG_R15]
nonvolatile = [UC_X86_REG_RBX, UC_X86_REG_RSI, UC_X86_REG_RDI, UC_X86_REG_RBP,
               UC_X86_REG_R12, UC_X86_REG_R13, UC_X86_REG_R14, UC_X86_REG_R15]
xmms = list(range(UC_X86_REG_XMM0, UC_X86_REG_XMM0 + 16))
rand = random.Random(0x40579ECF)

def geometry_case(values, mxcsr):
    initial = rand.randbytes(0x10000)
    registers = {r: rand.getrandbits(128 if r in xmms else 64) for r in gprs + xmms}
    result = []
    for patched in (False, True):
        uc = machine(patched)
        uc.mem_write(STACK, initial)
        for r, v in registers.items():
            uc.reg_write(r, v)
        uc.reg_write(UC_X86_REG_MXCSR, mxcsr)
        uc.reg_write(UC_X86_REG_RBX, OBJECTS + 0x300)
        uc.mem_write(STACK + 0x8000 - 0x78, struct.pack("<Q", OBJECTS + 0x100))
        uc.mem_write(STACK + 0x8000 - 0x70, struct.pack("<Q", OBJECTS + 0x200))
        for i in range(3):
            uc.mem_write(OBJECTS + 0x100 * (i + 1), values[i * 16:i * 16 + 16])
        uc.emu_start(BASE + FUNCTION + 0x162, BASE + FUNCTION + 0x33C, count=1000)
        assert uc.reg_read(UC_X86_REG_RIP) == BASE + FUNCTION + 0x33C
        result.append(([uc.reg_read(r) for r in gprs + xmms + [UC_X86_REG_RFLAGS, UC_X86_REG_MXCSR]],
                       bytes(uc.mem_read(STACK, 0x10000))))
    assert result[0] == result[1], "Compacted geometry changed registers, FP status or stack"

boundaries = [0, 0x80000000, 0x3F000000, 0x3FC00000, 0xBF000000, 0xBFC00000,
              0x4B000000, 0xCB000000, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F800000,
              0xFF800000, 0x7FC12345, 1, 0x80000001]
geometry_count = 0
for rounding in range(4):
    for v in boundaries:
        geometry_case(struct.pack("<12I", *([v] * 12)), 0x1F80 | (rounding << 13))
        geometry_count += 1
    for _ in range(64):
        geometry_case(rand.randbytes(48), 0x1F80 | (rounding << 13))
        geometry_count += 1
print(f"Geometry equivalence passed: {geometry_count} cases; all GPR/XMM/FP flags and stack identical.")

def policy_case(patched, sizes_match, color, boost, hardware, protected, disabled):
    uc = machine(patched)
    rbp, rsp = STACK + 0x8000, STACK + 0x8000
    for r in nonvolatile:
        if r not in (UC_X86_REG_RSI, UC_X86_REG_RBP, UC_X86_REG_R12):
            uc.reg_write(r, rand.getrandbits(64))
    uc.reg_write(UC_X86_REG_R12, OBJECTS + 0x1000)
    uc.reg_write(UC_X86_REG_RSI, OBJECTS + 0x1008)
    uc.reg_write(UC_X86_REG_RAX, OBJECTS + 0x6000)
    uc.mem_write(OBJECTS + 0x1000, struct.pack("<QQ", OBJECTS + 0x2000, OBJECTS + 0x3000))
    uc.mem_write(OBJECTS + 0x2000 + 0x38, struct.pack("<Q", OBJECTS + 0x5000))
    uc.mem_write(OBJECTS + 0x2000 + 0x28, struct.pack("<Q", OBJECTS + 0x5100))
    uc.mem_write(OBJECTS + 0x3000 + 0x38, struct.pack("<Q", OBJECTS + 0x5200))
    dimensions = struct.pack("<II", 1920, 1080)
    uc.mem_write(rbp + 0x10, dimensions)
    uc.mem_write(OBJECTS + 0x6000, dimensions if sizes_match else struct.pack("<II", 1920, 720))
    uc.mem_write(rbp + 0x1AC, struct.pack("<I", color))
    uc.mem_write(rbp + 0x20, struct.pack("<I", boost))
    before = [uc.reg_read(r) for r in nonvolatile]
    calls, outcome = [], []

    def return_from_mock(value):
        current = uc.reg_read(UC_X86_REG_RSP)
        ret = struct.unpack("<Q", uc.mem_read(current, 8))[0]
        uc.reg_write(UC_X86_REG_RAX, value)
        for r in (UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_R8, UC_X86_REG_R9,
                  UC_X86_REG_R10, UC_X86_REG_R11):
            uc.reg_write(r, 0x1234567887654321)
        uc.reg_write(UC_X86_REG_RSP, current + 8)
        uc.reg_write(UC_X86_REG_RIP, ret)

    def hook(machine, address, size, context):
        if address in (BASE + FUNCTION + 0x4C0, BASE + EXIT):
            outcome.append(address == BASE + FUNCTION + 0x4C0)
            uc.emu_stop()
        elif address == BASE + GUARD:
            function, this = uc.reg_read(UC_X86_REG_RAX), uc.reg_read(UC_X86_REG_RCX)
            if function == OBJECTS + 0x5000:
                assert this == OBJECTS + 0x1000
                calls.append("hardware")
                return_from_mock(0xFEDCBA0000000000 | hardware)
            elif function == OBJECTS + 0x5100:
                assert this == OBJECTS + 0x1000
                calls.append("device")
                return_from_mock(OBJECTS + 0x4000)
            elif function == OBJECTS + 0x5200:
                assert this == OBJECTS + 0x1008
                calls.append("protected")
                return_from_mock(0xFEDCBA0000000000 | protected)
            else:
                raise AssertionError(hex(function))
        elif address == BASE + HARDWARE:
            assert uc.reg_read(UC_X86_REG_RCX) == OBJECTS + 0x4010
            calls.append("disabled")
            return_from_mock(0xFEDCBA0000000000 | disabled)

    uc.hook_add(UC_HOOK_CODE, hook)
    uc.emu_start(BASE + FUNCTION + 0x474, BASE + profile["imageSize"], count=200)
    assert len(outcome) == 1
    assert uc.reg_read(UC_X86_REG_RSP) == rsp
    assert [uc.reg_read(r) for r in nonvolatile] == before
    return outcome[0], calls

policy_count = 0
for match, color, boost, hw, prot, disabled in itertools.product(
        (False, True), (0, 1, 2, 3, 12, 13, 0xFFFFFFFF),
        (0, 0x80000000, 0x3F800000, 0x40200000, 0xBF800000),
        (False, True), (False, True), (False, True)):
    native = policy_case(False, match, color, boost, hw, prot, disabled)
    patched = policy_case(True, match, color, boost, hw, prot, disabled)
    eligible = color == 0 and 0 < boost < 0x80000000
    expected = match and not (hw and disabled) and not (not hw and eligible and not prot)
    assert patched[0] == expected
    if not match or hw or not eligible:
        assert native == patched, "Native non-target/protected hardware path changed"
    else:
        assert patched[1] == ["hardware", "protected"]
    policy_count += 1
print(f"Overlay policy passed: {policy_count} cases; protected/native branches, ABI and stack preserved.")
