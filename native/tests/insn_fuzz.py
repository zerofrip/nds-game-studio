#!/usr/bin/env python3
"""Instruction fuzz of the ARM -> C translator: random single ARM and Thumb instructions, each in a small function
that loads r0-r12 and the flags from memory, runs the instruction and stores r0-r12 and the flags on the stack. The
function runs under Unicorn (ARM946) and as lifted C (lift_diff.c); registers, flags and memory are compared.
No rom needed.

    python3 native/tests/insn_fuzz.py --out <dir> [-n 20000] [--seed 1] [--only-thumb | --only-arm] [-j 8]

Needs capstone, unicorn (pip install unicorn) and cc (Linux). All the translator's game keys are on (arm_stack and
the fixes). Instructions that branch, write pc, sp or lr, read lr, call the system or a coprocessor, or that Unicorn's
ARM946 refuses (ARMv6 and later) are left out; so is a call that faults or makes an unaligned access under Unicorn.
"""
import argparse
import random
import re
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
sys.path.insert(0, str(HERE.parent / "tools"))
import arm2c  # noqa: E402
import lift_diff as ld  # noqa: E402

# templates (bytes in ARM_T / THUMB_T, assembled by clang from the code below): the instruction under test
# replaces the nop at ARM_SLOT / THUMB_SLOT
#   ARM:   ldr r1, [r0, #64]; msr cpsr_f, r1; ldm r0, {r0-r12}; <insn>; stmdb sp, {r0-r12}; mrs r0, cpsr;
#          and r0, r0, #0xF8000000; str r0, [sp, #-56]; bx lr
#   Thumb: ldr r1, [r0, #64]; ldr r2, [r0, #68]; cmp r1, r2 (flags); r8-r12 then r7-r0 from [r0]; <insn>;
#          push {r0-r7}; push {r8-r12} (by r0-r4); r0 = NZCV (n 8, z 4, c 2, v 1) by bpl/bne/bcc/bvc; push {r0};
#          add sp, #56; bx lr
ARM_T = bytes.fromhex("401090e501f028e1ff1f90e80000a0e1ff1f0de900000fe13e0300e238000de51eff2fe1")
THUMB_T = bytes.fromhex("016c426c9142016a8846416a8946816a8a46c16a8b46016b8c46c769866945690469c368826841680068c046ffb44046494652465b4664461fb40a4802d50a498846404402d109498846404402d308498846404402d707498846404401b40eb0704700000000000008000000040000000200000001000000")
ARM_SLOT, THUMB_SLOT = 0x0C, 0x2A
CODE, STRIDE_A, STRIDE_T = 0x02000000, 0x40, 0x80
SBLK = 0x02800000                   # per test: r0-r12, then [64] [68] (flags in), 96 bytes
SCRATCH, SCRATCH_SIZE = 0x0C000000, 0x40000
STACK, STACK_SIZE = 0x0B000000, 0x10000
SP = STACK + 0x8000
RET = ld.RET

SKIP_MN = re.compile(r"^(b|bl|blx|bx|bxj|svc|swi|bkpt|udf|cdp|cdp2|mcr|mcr2|mcrr|mrc|mrc2|mrrc|ldc|ldc2|stc|stc2|msr|mrs|"
                     r"cps|setend|srs|rfe|cbz|cbnz|it)(?:eq|ne|hs|cs|lo|cc|mi|pl|vs|vc|hi|ls|ge|lt|gt|le|al)?(?:\.w|\.n)?$")


def usable(ins):
    from capstone.arm import ARM_REG_PC, ARM_REG_SP, ARM_REG_LR, ARM_REG_R0
    base = ins.mnemonic.split(".")[0]
    if SKIP_MN.match(base) or (base.startswith(("b", "cb")) and not base.startswith("bic")):
        return False
    # it (Thumb-2: Unicorn runs it, the ARM946 does not have it); ^ (user registers, exception return); lr in a
    # shift register, which regs_access does not list
    if base.startswith("it") or "^" in ins.op_str or "lr" in ins.op_str:
        return False
    # ARMv6T2 user-mode halfword accesses and hvc (not on the ARM946; Unicorn runs them); pc as a base with writeback
    # (unpredictable)
    if re.match(r"^(ldrht|strht|ldrsht|ldrsbt|hvc|hint|sev|wfe|wfi|yield|nop)", base) or (re.search(r"\[pc\](, |!)", ins.op_str + " ") and "]," in ins.op_str):
        return False
    try:
        read, written = ins.regs_access()
    except Exception:
        return False
    if {ARM_REG_PC, ARM_REG_SP, ARM_REG_LR} & set(written) or ARM_REG_LR in read:
        return False
    # long multiply with RdLo == RdHi: unpredictable
    regs = [o.reg for o in ins.operands if o.type == 1]
    if re.match(r"^(s|u)(mull|mlal)", base) and len(regs) == 4 and regs[0] == regs[1]:
        return False
    # pc in a register-shifted operand, a multiply, swp, or as a load/store index register: unpredictable
    has_pc = re.search(r"\bpc\b", ins.op_str) is not None
    if has_pc and any(o.type == 1 and o.shift.type >= 6 for o in ins.operands):  # ARM_SFT_*_REG
        return False
    if has_pc and re.match(r"^(lsl|lsr|asr|ror)", base) and len(regs) == 3:  # mov rd, rm, lsl rs
        return False
    if has_pc and re.match(r"^(mul|mla|smull|umull|smlal|umlal|smul|smla|swp)", base):
        return False
    if any(o.type == 3 and o.mem.index == ARM_REG_PC for o in ins.operands):
        return False
    mem_at = next((k for k, o in enumerate(ins.operands) if o.type == 3), None)
    if mem_at is not None and any(o.type == 1 and o.reg == ARM_REG_PC for o in ins.operands[mem_at + 1:]):
        return False  # post-indexed by pc
    if has_pc and re.match(r"^q(d?)(add|sub)", base):
        return False
    if re.match(r"^(ldm|stm)", base) and regs and regs[0] == ARM_REG_PC:
        return False  # pc as the base of ldm/stm
    # ldm/stm with writeback and the base in the list (stm: unless it is the lowest register): unpredictable
    if re.match(r"^(ldm|stm)", base) and ins.writeback and regs:
        listed = regs[1:]
        num = {ARM_REG_R0 + k: k for k in range(13)}  # capstone ids are not in register order (sp < r0)
        num.update({ARM_REG_SP: 13, ARM_REG_LR: 14, ARM_REG_PC: 15})
        if regs[0] in listed and (base.startswith("ldm") or regs[0] != min(listed, key=num.get)):
            return False
    # writeback to a base register that the instruction also loads: unpredictable
    mem = [o for o in ins.operands if o.type == 3]
    if mem and (ins.writeback or len(ins.operands) > 2 + (base.startswith(("ldrd", "strd")))) and \
            mem[0].mem.base in [o.reg for o in ins.operands if o.type == 1] and base.startswith("ldr"):
        return False
    return True


def gen(rng, n, thumb):
    from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB if thumb else CS_MODE_ARM)
    md.detail = True
    out = []
    while len(out) < n:
        if thumb:
            w = rng.getrandbits(16)
            if w >= 0xE000:
                continue
            raw = struct.pack("<H", w)
        else:
            w = rng.getrandbits(32)
            if rng.random() < 0.7:
                w = (w & 0x0FFFFFFF) | 0xE0000000  # mostly unconditional
            raw = struct.pack("<I", w)
        ins = next(md.disasm(raw, 0x1000), None)
        if ins is None or ins.size != len(raw) or not usable(ins):
            continue
        out.append((raw, "%s %s" % (ins.mnemonic, ins.op_str)))
    return out


def reg_value(rng):
    if rng.random() < 0.45:
        return SCRATCH + 0x8000 + (rng.randrange(0, SCRATCH_SIZE - 0x10000) & ~3)
    return ld.arg(rng)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", required=True)
    ap.add_argument("-n", type=int, default=20000, help="instructions per instruction set")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--only-arm", action="store_true")
    ap.add_argument("--only-thumb", action="store_true")
    ap.add_argument("-j", type=int, default=8)
    ap.add_argument("--off", action="append", default=[],
                    help="leave a translator key off (repeatable), to measure what it fixes")
    ap.add_argument("--oracle", choices=("unicorn", "interp"), default="unicorn",
                    help="reference: Unicorn, or the ARMv5TE interpreter of arm-recomp-core (tests misaligned "
                         "word accesses, which Unicorn runs as a later ARM)")
    ap.add_argument("--oracle-core", help="arm-recomp-core checkout, for --oracle interp")
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    rng = random.Random(a.seed)
    tests = []  # (addr, thumb, text)
    code = bytearray()
    sets = [False, True]
    if a.only_arm:
        sets = [False]
    if a.only_thumb:
        sets = [True]
    for thumb in sets:
        for raw, text in gen(rng, a.n, thumb):
            t = bytearray(THUMB_T if thumb else ARM_T)
            slot = THUMB_SLOT if thumb else ARM_SLOT
            t[slot:slot + len(raw)] = raw
            stride = STRIDE_T if thumb else STRIDE_A
            addr = CODE + len(code)
            code += t + bytes(stride - len(t))
            tests.append((addr, thumb, text))
    code += bytes(-len(code) % 64)

    def memory(addr, n):
        if CODE <= addr < CODE + len(code):
            return bytes(code[addr - CODE:addr - CODE + n])
        return None
    symbols = {t[0]: "t_%08x" % t[0] for t in tests}
    lf = arm2c.Lifter(memory, symbols, None, set())
    lf.hook_all = False
    lf.sizes = {t[0]: STRIDE_T if t[1] else STRIDE_A for t in tests}
    lf.arm_stack = True
    for key in ("entry_first", "msr_apsr", "sub_modes", "jump_shift", "insn_exact", "bx_local"):
        setattr(lf, key, key not in a.off)
    bodies = {}
    for addr, thumb, _ in tests:
        bodies[symbols[addr]] = lf.lift(symbols[addr], addr, thumb)
    unhandled = {}
    for addr, thumb, text in tests:
        if "nds_unhandled" in bodies[symbols[addr]]:
            unhandled[addr] = text
    print("%d instructions, %d not translated (nds_unhandled)" % (len(tests), len(unhandled)), flush=True)
    srcs = ld.write_c(out, lf, bodies, max(1, a.j), "", sorted(symbols.items()))
    runner = ld.build(out, srcs, a.j)
    sblk = bytearray(96 * len(tests))
    for i in range(len(tests)):
        vals = [reg_value(rng) for _ in range(13)] + [0, 0, 0]
        vals[13] = rng.getrandbits(4) << 28 if not tests[i][1] else ld.arg(rng)  # ARM: NZCV word; Thumb: cmp a
        vals[14] = ld.arg(rng)                                                    # Thumb: cmp b
        vals = vals[:13] + [0, 0, 0] + [vals[13], vals[14]] + [0] * 6
        struct.pack_into("<24I", sblk, 96 * i, *vals)
    scratch = bytearray(rng.randbytes(SCRATCH_SIZE))
    regs = [[CODE, code, False], [SBLK, sblk, False], [SCRATCH, scratch, True], [STACK, bytearray(STACK_SIZE), True]]
    cases = [(addr | int(thumb), SBLK + 96 * i, 0, 0, 0, SP) for i, (addr, thumb, _) in enumerate(tests)]
    print("emulating", flush=True)
    if a.oracle == "interp":
        if not a.oracle_core:
            ap.error("--oracle interp needs --oracle-core")
        emu = interp_emulate(regs, cases, out, Path(a.oracle_core))
    else:
        emu = emulate(regs, cases)
    keep = [i for i, e in enumerate(emu) if e is not None]
    ld.write_inputs(out, regs, [cases[i] for i in keep])
    print("running %d lifted calls (%d skipped by the reference)" % (len(keep), len(cases) - len(keep)), flush=True)
    subprocess.run([str(runner), str(out / "regions.bin"), str(out / "cases.bin"), str(out / "results.bin")], check=True)
    got = ld.read_results(out / "results.bin", len(keep))
    fails = {}
    for i, g in zip(keep, got):
        addr, thumb, text = tests[i]
        if addr in unhandled:  # listed below as not translated
            continue
        if a.oracle == "interp" and re.match(r"^(str|stm|push)", text) and re.search(r"\bpc\b", text):
            continue  # the stored pc is implementation defined (the interpreter stores pc + 12)
        st, r0, r1, nzcv, mem = g
        e = emu[i]
        if st:
            why = "status %d at %08x" % (st, nzcv)
        elif mem == e:
            continue
        else:
            why = describe(mem, e, thumb)
        base = text.split()[0]
        fails.setdefault(base, []).append("%s%s: %s" % ("T " if thumb else "A ", text, why))
    lines = []
    for base in sorted(fails, key=lambda b: -len(fails[b])):
        lines.append("%s: %d" % (base, len(fails[base])))
        lines += ["    " + x for x in fails[base][:4]]
    nfail = sum(map(len, fails.values()))
    summary = "instructions %d, compared %d, differing %d in %d mnemonics; not translated %d" % (
        len(tests), len(keep), nfail, len(fails), len(unhandled))
    lines.append("not translated (mnemonic: count, example):")
    groups = {}
    for t in unhandled.values():
        groups.setdefault(t.split()[0], []).append(t)
    lines += ["    %s: %d, %s" % (m, len(v), v[0]) for m, v in sorted(groups.items(), key=lambda kv: -len(kv[1]))]
    (out / "report.txt").write_text(summary + "\n" + "\n".join(lines) + "\n")
    print(summary)
    print("report:", out / "report.txt")


def frame(mem):
    """The 14 words the template stored below sp (sp - 56 .. sp - 4), from the changed 64-byte chunks."""
    chunk = mem.get(SP - 64)
    if chunk is None:
        return None
    return struct.unpack_from("<14I", chunk, 8)


def describe(mem, e, thumb):
    a, b = frame(mem), frame(e)
    parts = []
    if a and b:
        names = (["flags"] + ["r%d" % k for k in range(8, 13)] + ["r%d" % k for k in range(8)]) if thumb else \
                (["cpsr"] + ["r%d" % k for k in range(13)])
        for n, x, y in zip(names, a, b):
            if x != y:
                parts.append("%s %08x want %08x" % (n, x, y))
    other = sorted(k for k in set(mem) | set(e) if k != SP - 64 and mem.get(k) != e.get(k))
    if other:
        parts.append("memory %d chunks, first %08x" % (len(other), other[0]))
    return "; ".join(parts) or "same registers"


def interp_emulate(regs, cases, out, core):
    """emulate() with arm-recomp-core's interpreter (insn_oracle.cpp), built once per output folder."""
    exe = out / "insn_oracle"
    src = HERE / "insn_oracle.cpp"
    if not exe.exists() or exe.stat().st_mtime < src.stat().st_mtime:
        common = core / "common"
        subprocess.run(["g++", "-std=c++20", "-O2", "-I", str(common), "-I", str(core / "include"), str(src)]
                       + [str(common / f) for f in ("arm_decode.cpp", "thumb_decode.cpp", "arm_ir.cpp",
                                                    "interpreter.cpp")] + ["-o", str(exe)], check=True)
    blob = bytearray(struct.pack("<II", RET, len(regs)))
    for base, raw, cmp in regs:
        blob += struct.pack("<III", base, len(raw), int(cmp)) + bytes(raw)
    blob += struct.pack("<I", len(cases))
    for addr, r0, _r1, _r2, _r3, sp in cases:
        blob += struct.pack("<IIII", addr, r0, sp, STRIDE_T)
    (out / "oracle_in.bin").write_bytes(blob)
    subprocess.run([str(exe), str(out / "oracle_in.bin"), str(out / "oracle_out.bin")], check=True)
    data = (out / "oracle_out.bin").read_bytes()
    res, at = [], 0
    for _ in cases:
        st, n = struct.unpack_from("<BI", data, at)
        at += 5
        mem = {}
        for _ in range(n):
            addr, = struct.unpack_from("<I", data, at)
            mem[addr] = data[at + 4:at + 68]
            at += 68
        res.append(None if st else mem)
    return res


def emulate(regs, cases):
    from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE, UC_HOOK_INTR
    from unicorn import arm_const as A
    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    uc.ctl_set_cpu_model(A.UC_CPU_ARM_946)
    for base, raw, _ in regs:
        uc.mem_map(base, (len(raw) + 0xFFF) & ~0xFFF)
        uc.mem_write(base, bytes(raw))
    uc.mem_map(RET, 0x1000)
    state = {}

    def on_mem(u, access, addr, size, value, _):
        if addr & (size - 1) and "skip" not in state:
            state["skip"] = 1
            u.emu_stop()

    def on_intr(u, intno, _):
        state["skip"] = 1
        u.emu_stop()
    uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, on_mem)
    uc.hook_add(UC_HOOK_INTR, on_intr)
    res = []
    for addr, r0, r1, r2, r3, sp in cases:
        for base, raw, cmp in regs:
            if cmp:
                uc.mem_write(base, bytes(raw))
            elif base <= r0 < base + len(raw):  # this test's input block and code: an earlier store may have hit them
                uc.mem_write(r0, bytes(raw[r0 - base:r0 - base + 96]))
            elif base <= (addr & ~1) < base + len(raw):
                at = (addr & ~1) - base
                uc.mem_write(addr & ~1, bytes(raw[at:at + STRIDE_T]))
        for r, v in ((A.UC_ARM_REG_R0, r0), (A.UC_ARM_REG_SP, sp), (A.UC_ARM_REG_LR, RET)):
            uc.reg_write(r, v)
        uc.reg_write(A.UC_ARM_REG_CPSR, 0x1F | (0x20 if addr & 1 else 0))
        state.clear()
        try:
            uc.emu_start(addr, RET, count=200)
        except UcError:
            state["skip"] = 1
        if not state and (uc.reg_read(A.UC_ARM_REG_PC) & ~1) != RET:
            state["skip"] = 1
        if state:
            res.append(None)
            continue
        mem = {}
        for base, raw, cmp in regs:
            if not cmp:
                continue
            now = uc.mem_read(base, len(raw))
            if now != raw:
                for o in range(0, len(raw), 64):
                    if now[o:o + 64] != raw[o:o + 64]:
                        mem[base + o] = bytes(now[o:o + 64])
        res.append(mem)
    return res


if __name__ == "__main__":
    main()
