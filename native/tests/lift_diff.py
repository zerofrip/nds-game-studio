#!/usr/bin/env python3
"""Differential test of the ARM -> C translator on a real game: each function of the main module runs on random
arguments under Unicorn (the original ARM code, ARM946-like) and as lifted C (lift_diff.c), from the same memory; the
returned r0/r1, the flags of the functions that return flags, and every changed byte of memory are compared.

    python3 native/tests/lift_diff.py --recipe native/games/IREO.json.gz --rom <rom> --out <dir> [-j 8] [--cases 6]
        [--only 0x0208d294,...] [--seed 1]

Needs capstone and unicorn (pip install unicorn), cc (Linux). The game keys of patches.json are applied as in
native_build.py. Everything it writes (lifted C, memory images, report) comes from the rom: keep --out out of the
repository. Calls that leave the main module, use a system call, cp15 or an unmapped address are skipped, on both sides.
"""
import argparse
import os
import random
import re
import struct
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "tools"))
import arm2c  # noqa: E402
import recipe  # noqa: E402

LIFT_FLAGS = ["-std=gnu89", "-O1", "-w", "-fwrapv", "-fno-strict-aliasing", "-ffp-contract=off",
              "-fno-stack-protector", "-fno-omit-frame-pointer"]
SCRATCH, SCRATCH_SIZE = 0x0C000000, 0x100000   # random bytes, pointer arguments point here
STACK, STACK_SIZE = 0x0B000000, 0x100000      # ARM stack (not compared: the lifted code keeps r4-r11 in C locals)
RET = 0x0BF00000                              # lr: the end of the call
IO, IO_SIZE = 0x04000000, 0x10000


def game_patches(code):
    import json
    p = json.loads((HERE.parent / "games" / "patches.json").read_text())
    return p.get(code, {})


def make_lifter(game, patches, funcs):
    symbols = {a: "f_%08x" % a for a in funcs}
    code_ptr = {frm for frm, (kind, to) in game.relocs.items() if kind == "load" and (to & ~1) in symbols}
    lf = arm2c.Lifter(game.memory, symbols, None, code_ptr)
    lf.hook_all = False
    lf.sizes = {a: funcs[a][1] for a in funcs}
    lf.shared_ranges = [(int(lo, 16), int(hi, 16)) for lo, hi in patches.get("shared_regs", [])]
    lf.arm_stack = bool(patches.get("arm_stack"))
    if "eh_end_catch" in patches:
        lf.eh_end_catch = int(patches["eh_end_catch"], 16)
        lf.arm_stack = False
    for key in ("armcc_thumb", "mwcc_thumb_switch", "entry_first", "msr_apsr", "sub_modes"):
        setattr(lf, key, bool(patches.get(key)))
    return lf


def lift_all(lf, funcs):
    for _ in range(4):
        before = len(lf.flag_funcs) + len(lf.gosub_funcs)
        lf.unhandled = []
        done, bodies = set(), {}
        queue = [(a, "f_%08x" % a, funcs[a][2]) for a in funcs]
        while queue:
            addr, name, thumb = queue.pop()
            if addr in done:
                continue
            done.add(addr)
            bodies[addr] = (name, thumb, lf.lift(name, addr, thumb))
            for sa, sn in list(lf.new_subs.items()):
                if sa not in done:
                    queue.append((sa, sn, lf.sub_is_thumb(sa, thumb)))
        if len(lf.flag_funcs) + len(lf.gosub_funcs) == before:
            break
    return bodies


def runtime_names():
    """Names the runtime defines (nitro-pc/*.c, not static): in a real build they replace the game's function."""
    names = set()
    for src in (HERE.parent / "nitro-pc").glob("*.c"):
        for m in re.finditer(r"^(?!static)[A-Za-z_][\w \t\*]*?\b(\w+)\s*\([^;]*?\)\s*\{", src.read_text(errors="replace"), re.M):
            names.add(m.group(1))
    return names


BAD = re.compile(r"nds_swi|nds_cp15|nds_cpsr_changed|nds_unhandled|nds_eh_|extern (?:void|int) ")


def write_new(path, text):
    """Unchanged sources keep their date: build() compiles only what changed."""
    if not path.exists() or path.read_text() != text:
        path.write_text(text)


def write_c(out, lf, bodies, parts):
    head = arm2c.PRELUDE
    if lf.arm_stack:
        head += arm2c.ARM_STACK_PRELUDE
    if lf.shared_ranges:
        head += arm2c.xr_shared_macro(lf.shared_ranges) + arm2c.XR_PRELUDE
    if lf.eh_end_catch is not None:
        head = "#define NDS_EH 1\n" + head
    if not lf.arm_stack and lf.eh_end_catch is None:
        sys.exit("lift_diff: games without arm_stack are not supported yet")
    protos = "\n".join("extern u64 %s();" % n for n, _, _ in bodies.values()) + "\n"
    items = [b for _, _, b in sorted(bodies.values())]
    size = sum(map(len, items)) // parts + 1
    chunks, cur, n = [], [], 0
    for b in items:
        cur.append(b)
        n += len(b)
        if n >= size and len(chunks) < parts - 1:
            chunks.append(cur)
            cur, n = [], 0
    chunks.append(cur)
    paths = []
    for k, ch in enumerate(chunks):
        h = head.replace("static u32 F_N, F_Z, F_C, F_V;", "u32 F_N, F_Z, F_C, F_V;" if k == 0 else "extern u32 F_N, F_Z, F_C, F_V;", 1)
        if k:
            h = h.replace("u32 nds_xr[14], nds_xr_in;", "extern u32 nds_xr[14], nds_xr_in;", 1)
        p = out / ("lifted_%d.c" % k)
        write_new(p, h + protos + "\n".join(ch) + "\n")
        paths.append(p)
    rows = sorted((a, n) for a, (n, _, _) in bodies.items())
    t = ["typedef unsigned int u32; typedef unsigned long long u64;",
         "extern u32 F_N, F_Z, F_C, F_V;",
         "void ld_flags(u32 *o) { o[0] = F_N; o[1] = F_Z; o[2] = F_C; o[3] = F_V; F_N = F_Z = F_C = F_V = 0; }"]
    t += ["u64 %s();" % n for _, n in rows]
    t.append("const struct { u32 arm; void *x86; } nds_fn_table[] = {")
    t += ["  {0x%08xu, (void *)%s}," % (a, n) for a, n in rows]
    t.append("}; const unsigned nds_fn_count = %d;" % len(rows))
    write_new(out / "table.c", "\n".join(t) + "\n")
    return paths + [out / "table.c"]


def build(out, srcs, jobs):
    cc = os.environ.get("CC", "cc")
    def one(src):
        obj = src.with_suffix(".o")
        if obj.exists() and obj.stat().st_mtime > src.stat().st_mtime:
            return obj, ""
        p = subprocess.run([cc] + LIFT_FLAGS + ["-c", str(src), "-o", str(obj)], capture_output=True, text=True)
        return obj, p.stderr if p.returncode else ""
    with ThreadPoolExecutor(jobs) as e:
        res = list(e.map(one, srcs))
    errs = [e for _, e in res if e]
    if errs:
        sys.exit(errs[0][:3000])
    runner = out / "lift_diff_run"
    p = subprocess.run([cc, "-O1", "-std=gnu11", "-w", str(HERE / "lift_diff.c")] + [str(o) for o, _ in res] +
                       ["-o", str(runner), "-lpthread"], capture_output=True, text=True)
    if p.returncode:
        sys.exit(p.stderr[:3000])
    return runner


def regions_of(game, rng):
    regs = []
    for base, raw in sorted(game.image.values()):
        regs.append([base, bytearray(raw) + bytes(-len(raw) % 64), True])  # whole 64-byte chunks (lift_diff.c)
    # main RAM after the loaded image: random words, a quarter of them pointers into the scratch area
    def noise(n):
        b = bytearray(rng.randbytes(n))
        for i in range(0, n, 16):
            struct.pack_into("<I", b, i, SCRATCH + rng.randrange(0, SCRATCH_SIZE // 2, 4))
        return b
    main = [r for r in regs if 0x02000000 <= r[0] < 0x02400000]
    if main:
        end = max(r[0] + len(r[1]) for r in main)
        end = (end + 0xFFF) & ~0xFFF
        if end < 0x02400000:
            regs.append([end, noise(0x02400000 - end), True])
    regs.append([SCRATCH, noise(SCRATCH_SIZE), True])
    regs.append([IO, bytearray(IO_SIZE), True])
    regs.append([STACK, bytearray(STACK_SIZE), False])
    return regs


def arg(rng):
    k = rng.randrange(8)
    if k == 0:
        return rng.choice((0, 1, 2, 0xFFFFFFFF))
    if k == 1:
        return rng.randrange(256)
    if k == 2:
        return rng.getrandbits(32)
    if k == 3:
        return -rng.randrange(1, 4096) & 0xFFFFFFFF
    if k == 4:
        return struct.unpack("<I", struct.pack("<f", rng.uniform(-1000, 1000)))[0]
    if k == 5:
        return rng.randrange(0x10000) << 12  # fx32
    return SCRATCH + rng.randrange(0, SCRATCH_SIZE // 2, 4)


def emulate(regs, cases, code_ranges, limit):
    from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_BLOCK, UC_HOOK_INTR, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
    from unicorn import arm_const as A
    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    try:
        uc.ctl_set_cpu_model(A.UC_CPU_ARM_946)
    except Exception:
        uc.ctl_set_cpu_model(A.UC_CPU_ARM_926)
    spans = sorted((base & ~0xFFF, (base + len(raw) + 0xFFF) & ~0xFFF) for base, raw, _ in regs)
    merged = []
    for lo, hi in spans:
        if merged and lo <= merged[-1][1]:
            merged[-1][1] = max(merged[-1][1], hi)
        else:
            merged.append([lo, hi])
    for lo, hi in merged:
        uc.mem_map(lo, hi - lo)
    uc.mem_map(RET, 0x1000)
    starts = sorted(code_ranges)
    import bisect
    state = {}

    def on_block(u, addr, size, _):
        if addr == RET:
            return
        i = bisect.bisect_right(starts, addr) - 1
        if i < 0 or addr >= code_ranges[starts[i]]:
            state["skip"] = "leaves the module at %08x" % addr
            u.emu_stop()

    def on_intr(u, intno, _):
        state["skip"] = "system call"
        u.emu_stop()
    # Unicorn makes unaligned loads and stores as ARMv6 does; the ARM946E-S rotates ldr and aligns ldrh/str
    # (as the lifted code does): such calls are skipped
    def on_mem(u, access, addr, size, value, _):
        if addr & (size - 1) and "skip" not in state:
            state["skip"] = "unaligned access at %08x" % addr
            u.emu_stop()
    uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, on_mem)
    uc.hook_add(UC_HOOK_BLOCK, on_block)
    uc.hook_add(UC_HOOK_INTR, on_intr)
    results = []
    for addr, r0, r1, r2, r3, sp in cases:
        for base, raw, _ in regs:
            uc.mem_write(base, bytes(raw))
        for r in (A.UC_ARM_REG_R4, A.UC_ARM_REG_R5, A.UC_ARM_REG_R6, A.UC_ARM_REG_R7, A.UC_ARM_REG_R8,
                  A.UC_ARM_REG_R9, A.UC_ARM_REG_R10, A.UC_ARM_REG_R11, A.UC_ARM_REG_R12):
            uc.reg_write(r, 0)
        for r, v in ((A.UC_ARM_REG_R0, r0), (A.UC_ARM_REG_R1, r1), (A.UC_ARM_REG_R2, r2), (A.UC_ARM_REG_R3, r3),
                     (A.UC_ARM_REG_SP, sp), (A.UC_ARM_REG_LR, RET)):
            uc.reg_write(r, v)
        uc.reg_write(A.UC_ARM_REG_CPSR, 0x1F | (0x20 if addr & 1 else 0))
        state.clear()
        try:
            uc.emu_start(addr, RET, count=limit)
        except UcError as e:
            state["skip"] = "fault: %s" % e
        if not state and (uc.reg_read(A.UC_ARM_REG_PC) & ~1) != RET:
            state["skip"] = "over %d instructions" % limit
        if state:
            results.append(None)
            continue
        cpsr = uc.reg_read(A.UC_ARM_REG_CPSR)
        mem = {}
        for base, raw, cmp in regs:
            if not cmp:
                continue
            now = uc.mem_read(base, len(raw))
            if now == raw:
                continue
            for o in range(0, len(raw), 64):
                if now[o:o + 64] != raw[o:o + 64]:
                    mem[base + o] = bytes(now[o:o + 64])
        results.append((uc.reg_read(A.UC_ARM_REG_R0), uc.reg_read(A.UC_ARM_REG_R1), cpsr >> 28, mem))
    return results


def write_inputs(out, regs, cases):
    with open(out / "regions.bin", "wb") as f:
        f.write(struct.pack("<I", len(regs)))
        for base, raw, cmp in regs:
            f.write(struct.pack("<III", base, len(raw), int(cmp)))
            f.write(raw)
    with open(out / "cases.bin", "wb") as f:
        for c in cases:
            f.write(struct.pack("<6I", *c))


def read_results(path, n):
    d = path.read_bytes()
    p, res = 0, []
    for _ in range(n):
        st, r0, r1, nzcv, k = struct.unpack_from("<5I", d, p)
        p += 20
        mem = {}
        for _ in range(k):
            a, = struct.unpack_from("<I", d, p)
            mem[a] = d[p + 4:p + 68]
            p += 68
        res.append((st, r0, r1, nzcv, mem))
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--recipe", required=True)
    ap.add_argument("--rom", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("-j", type=int, default=8)
    ap.add_argument("--cases", type=int, default=6, help="calls per function")
    ap.add_argument("--only", default="", help="function addresses, comma separated")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--keys", default="", help="game keys to set or clear for this run: entry_first=0,msr_apsr=1")
    ap.add_argument("--limit", type=int, default=200000, help="instructions per call under Unicorn")
    a = ap.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    game = recipe.RecipeGame(a.recipe, a.rom)
    patches = dict(game_patches(game.code))
    for kv in filter(None, a.keys.split(",")):
        k, v = kv.split("=")
        patches[k] = v not in ("0", "false")
    if "stack_args" in patches:
        arm2c.set_stack_args(int(patches["stack_args"]))
    for addr, name in patches.get("names", {}).items():
        addr = int(addr, 16)
        if addr in game.functions:
            game.functions[addr] = (name, *game.functions[addr][1:])
    game.overlays = []
    funcs = {f: game.functions[f] for f in game.main_addrs}
    for at, size in patches.get("entries", {}).items():
        at, size = int(at, 16), int(size, 16)
        for f, (name, fsize, thumb) in list(funcs.items()):
            if f < at < f + fsize:
                funcs[f] = (name, at - f, thumb)
        funcs[at] = ("func_%08x" % at, size, False)
    for at, size in patches.get("merge", {}).items():
        at, size = int(at, 16), int(size, 16)
        for f in [f for f in funcs if at < f < at + size]:
            del funcs[f]
        name, _, thumb = funcs[at]
        funcs[at] = (name, size, thumb)
    lf = make_lifter(game, patches, funcs)
    print("lifting %d functions" % len(funcs), flush=True)
    bodies = lift_all(lf, funcs)
    srcs = write_c(out, lf, bodies, max(1, a.j))
    print("compiling", flush=True)
    runner = build(out, srcs, a.j)
    # functions whose own code calls the runtime: their calls are skipped (Unicorn runs them, the runtime would not)
    # callees: direct calls and code pointers (tail calls through a register)
    direct = {a_: set(int(x, 16) for x in re.findall(r"CALL[FX]\(f_([0-9a-f]{8})\)|/\* &f_([0-9a-f]{8}) \*/", b) for x in x if x)
              for a_, (_, _, b) in bodies.items()}
    bad = {a_ for a_, (_, _, b) in bodies.items() if BAD.search(b)}
    changed = True
    while changed:
        changed = False
        for f, callees in direct.items():
            if f not in bad and callees & bad:
                bad.add(f)
                changed = True
    # the runtime's own functions replace the game's: neither they nor their callers run as lifted code
    rt = runtime_names()
    replaced = {f for f in funcs if funcs[f][0] in rt}
    bad |= replaced
    changed = True
    while changed:
        changed = False
        for f, callees in direct.items():
            if f not in bad and callees & bad:
                bad.add(f)
                changed = True
    print("replaced by the runtime: %d functions" % len(replaced), flush=True)
    only = {int(x, 16) for x in a.only.split(",") if x.strip()}
    targets = sorted(f for f in funcs if (f in only if only else f not in bad))
    rng = random.Random(a.seed)
    regs = regions_of(game, rng)
    cases = []
    for f in targets:
        for _ in range(a.cases):
            cases.append((f | int(funcs[f][2]), arg(rng), arg(rng), arg(rng), arg(rng), STACK + STACK_SIZE - 0x1000))
    code_ranges = {f: f + max(s, 2) for f, (_, s, _) in funcs.items()}
    print("emulating %d calls of %d functions (%d skipped: runtime calls)" % (len(cases), len(targets), len(funcs) - len(targets)), flush=True)
    emu = emulate(regs, cases, code_ranges, a.limit)
    keep = [i for i, e in enumerate(emu) if e is not None]
    write_inputs(out, regs, [cases[i] for i in keep])
    print("running %d lifted calls" % len(keep), flush=True)
    subprocess.run([str(runner), str(out / "regions.bin"), str(out / "cases.bin"), str(out / "results.bin")], check=True)
    got = read_results(out / "results.bin", len(keep))
    flag_names = set(lf.flag_funcs)
    by_func, kinds = {}, {}
    for i, g in zip(keep, got):
        c, e = cases[i], emu[i]
        st, r0, r1, nzcv, mem = g
        f = c[0] & ~1
        bad_items = []
        if st:
            bad_items.append(("status", {1: "memory fault at %08x", 2: "runtime call / no function at %08x", 3: "timeout%.0s"}[st] % nzcv))
        else:
            if r0 != e[0]:
                bad_items.append(("r0", "%08x want %08x" % (r0, e[0])))
            if r1 != e[1]:
                # only N Z C V: an mrs read the caller's flags, which the lifted code does not keep across calls
                bad_items.append(("r1_flags" if not (r1 ^ e[1]) & 0x0FFFFFFF else "r1", "%08x want %08x" % (r1, e[1])))
            if "f_%08x" % f in flag_names and nzcv != e[2]:
                bad_items.append(("flags", "%x want %x" % (nzcv, e[2])))
            if mem != e[3]:
                diff = sorted(set(mem) ^ set(e[3]) | {k for k in set(mem) & set(e[3]) if mem[k] != e[3][k]})
                bad_items.append(("memory", "%d chunks, first %08x" % (len(diff), diff[0])))
        rec = by_func.setdefault(f, [0, 0, []])
        rec[0] += 1
        if any(k != "r1_flags" for k, _ in bad_items):
            rec[1] += 1
            for k, _ in bad_items:
                kinds[k] = kinds.get(k, 0) + 1
            if len(rec[2]) < 3:
                rec[2].append(("args %08x %08x %08x %08x" % c[1:5], bad_items))
    lines = []
    failing = sorted(f for f, r in by_func.items() if r[1])
    for f in failing:
        n, k, ex = by_func[f]
        lines.append("%08x %s%s: %d/%d calls differ" % (f, funcs[f][0], " (thumb)" if funcs[f][2] else "", k, n))
        for args, items in ex:
            lines.append("    %s: %s" % (args, "; ".join("%s %s" % it for it in items)))
    summary = "functions run %d, differing %d; calls compared %d (skipped under Unicorn %d); by kind: %s" % (
        len(by_func), len(failing), len(keep), len(cases) - len(keep), kinds)
    (out / "report.txt").write_text(summary + "\n" + "\n".join(lines) + "\n")
    print(summary)
    print("report:", out / "report.txt")


if __name__ == "__main__":
    main()
