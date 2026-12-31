#!/usr/bin/env python3
"""platform.cpu_floor_plain: the CPU floor's check objects hold no instruction beyond plain x86-64 (manual 04, "CPU floor").

usage: cpu_floor_plain.py --compiler <C compiler> <object>...
Disassembles each object with llvm-objdump (beside the compiler or on PATH), objdump or dumpbin and fails on any VEX or
EVEX encoded instruction (AVX, AVX2, FMA, F16C, BMI1, BMI2), on the 0F 38 and 0F 3A opcode maps (SSSE3, SSE4, MOVBE, CRC32) and on
LZCNT, TZCNT and POPCNT. A self-test runs first."""
import pathlib, re, shutil, subprocess, sys

LINE = re.compile(r"^\s*[0-9a-fA-F]+:\s+((?:[0-9a-fA-F]{2} )+)\s*([a-zA-Z][\w.]*)?")
PREFIXES = {0x66, 0x67, 0xF0, 0xF2, 0xF3, 0x2E, 0x36, 0x3E, 0x26, 0x64, 0x65}
MNEMONICS = {"lzcnt", "tzcnt", "movbe", "popcnt"}


def beyond_plain(code, mnemonic):
    i, seen = 0, set()
    while i < len(code) and (code[i] in PREFIXES or 0x40 <= code[i] <= 0x4F):
        seen.add(code[i])
        i += 1
    op = code[i:i + 3] + [0, 0, 0]
    if op[0] in (0xC4, 0xC5, 0x62) or mnemonic in MNEMONICS:
        return True
    if op[0] == 0x0F and 0xF3 in seen and op[1] in (0xB8, 0xBC, 0xBD):
        return True
    return op[0] == 0x0F and op[1] in (0x38, 0x3A)


def findings(listing):
    out = []
    for line in listing.splitlines():
        m = LINE.match(line)
        if m and beyond_plain([int(b, 16) for b in m.group(1).split()], (m.group(2) or "").lower()):
            out.append(line.strip())
    return out


def disassemble(compiler, obj):
    if not pathlib.Path(obj).is_file():
        sys.exit(f"cpu_floor_plain: {obj} is not built (build jage_cpu_floor_probe, which builds both check objects)")
    here = pathlib.Path(compiler).parent
    tools = [here / "llvm-objdump", here / "llvm-objdump.exe", shutil.which("llvm-objdump"), shutil.which("objdump")]
    for tool in tools:
        if tool and pathlib.Path(tool).is_file():
            r = subprocess.run([str(tool), "-d", obj], capture_output=True, text=True)
            if r.returncode == 0 and any(LINE.match(line) for line in r.stdout.splitlines()):
                return r.stdout
    tool = shutil.which("dumpbin")
    if tool:
        r = subprocess.run([tool, "/nologo", "/disasm", obj], capture_output=True, text=True)
        if r.returncode == 0:
            return r.stdout
    sys.exit(f"cpu_floor_plain: no disassembler (llvm-objdump, objdump, dumpbin) read {obj}")


def self_test():
    bad = ["  10:\tc5 fd 6f 07          \tvmovdqa (%rdi), %ymm0", "  14:\tc4 e2 79 f7 c0       \tshlxl %eax, %eax, %eax",
           "  1a:\tf3 48 0f bd c0       \tlzcntq %rax, %rax", "  0000000000000020: 62 F1 7C 48 10 07  vmovups zmm0,zmmword ptr [rdi]",
           "  25:\t66 0f 38 f0 07       \tmovbe (%rdi), %ax", "  2a:\tf3 0f b8 c0          \tpopcnt %eax, %eax",
           "  2e:\tf3 0f bc c0          \ttzcnt %eax, %eax", "  32:\t0f 38 f1 07          \tmovbe %eax, (%rdi)",
           "  36:\tf2 0f 38 f1 c1       \tcrc32l %ecx,%eax", "  3b:\t66 0f 38 00 c1       \tpshufb %xmm1,%xmm0"]
    good = ["   0:\t55                   \tpush   %rbp", "   1:\t48 89 e5             \tmov    %rsp,%rbp", "   4:\t0f a2                \tcpuid",
            "   6:\t0f 01 d0             \txgetbv", "  0000000000000008: 48 8B 05 00 00 00 00  mov         rax,qword ptr [jage_x]", "   f:\t0f bc c0             \tbsf %eax,%eax"]
    ok = all(len(findings(b)) == 1 for b in bad) and not findings("\n".join(good))
    print("cpu_floor_plain self-test " + ("passed" if ok else "FAILED"))
    return ok


def main():
    args = sys.argv[1:]
    if len(args) < 3 or args[0] != "--compiler":
        sys.exit(__doc__)
    if not self_test():
        return 1
    bad = 0
    for obj in args[2:]:
        found = findings(disassemble(args[1], obj))
        print(f"{obj}: {'plain x86-64' if not found else str(len(found)) + ' instructions beyond plain x86-64'}")
        for f in found:
            print(f"  {f}")
        bad += len(found)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
