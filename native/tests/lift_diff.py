#!/usr/bin/env python3
"""Differential test of the ARM -> C translator on a real game: each function runs on random arguments under Unicorn
(the original ARM code, ARM946-like) and as lifted C (lift_diff.c), from the same memory; the returned r0/r1, the
flags of the functions that return flags, and every changed byte of memory are compared.

    python3 native/tests/lift_diff.py --recipe native/games/IREO.json.gz --rom <rom> --out <dir> [-j 8] [--cases 6]
        [--overlays all|12,186] [--no-main] [--only 0x0208d294,...] [--keys jump_shift=0] [--seed 1]
        [--state game.noo]

With --state (a NooDS save state of the game) the calls run on the memory the game had (main RAM, ITCM, DTCM, shared
WRAM, palettes, OAM), half of the pointer arguments are real pointers found in that RAM, and a function whose calls
all fault runs again with mostly real pointers: about half as many functions again are reached as on random memory.
The report lists why calls were skipped (faults by the top byte of the address).

Needs capstone and unicorn (pip install unicorn), cc (Linux), and a game with "arm_stack". The game keys of
patches.json are applied and the code is lifted as native_build.py does it ("overlays": "multi": lift_multi, ovsel_);
an overlay's functions run with that overlay alone in memory. Everything it writes (lifted C, memory images, report)
comes from the rom: keep --out out of the repository. A call is skipped, on both sides, when under Unicorn it leaves
the loaded code, makes a system call, enters a function the runtime replaces or one that uses cp15, faults, or makes
an unaligned access (Unicorn does them as ARMv6). Known differences that are not translator errors: an mrs reading
the caller's flags (r1_flags, not counted), a return address stored in memory (lr_stored, not counted: lr is
MAGIC_LR in the lifted code), reads out of a table's range that see the stack, mode changes (msr cpsr_c
to another mode: banked sp).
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


def make_lifter(game, patches, symbols, sizes):
    code_ptr = {frm for frm, (kind, to) in game.relocs.items() if kind == "load" and (to & ~1) in symbols}
    lf = arm2c.Lifter(game.memory, symbols, None, code_ptr)
    lf.hook_all = False
    lf.sizes = sizes
    lf.shared_ranges = [(int(lo, 16), int(hi, 16)) for lo, hi in patches.get("shared_regs", [])]
    lf.arm_stack = bool(patches.get("arm_stack"))
    if "eh_end_catch" in patches:
        lf.eh_end_catch = int(patches["eh_end_catch"], 16)
        lf.arm_stack = False
    for key in ("armcc_thumb", "mwcc_thumb_switch", "entry_first", "msr_apsr", "sub_modes", "jump_shift", "insn_exact", "bx_local", "switch_more_bounds"):
        setattr(lf, key, bool(patches.get(key)))
    return lf


def lift_single(lf, funcs, names):
    """As native_build.py without "overlays": "multi"."""
    for _ in range(4):
        before = len(lf.flag_funcs) + len(lf.gosub_funcs)
        lf.unhandled = []
        done, bodies = set(), []
        queue = [(a, names[a], funcs[a][2]) for a in funcs]
        while queue:
            addr, name, thumb = queue.pop()
            if addr in done:
                continue
            done.add(addr)
            bodies.append(lf.lift(name, addr, thumb))
            for sa, sn in list(lf.new_subs.items()):
                if sa not in done:
                    queue.append((sa, sn, lf.sub_is_thumb(sa, thumb)))
        if len(lf.flag_funcs) + len(lf.gosub_funcs) == before:
            break
    return bodies


BODY = re.compile(r"^u64 (\w+)\(u32 r0", re.M)


def runtime_names():
    """Names the runtime defines (nitro-pc/*.c, not static): in a real build they replace the game's function."""
    names = set()
    for src in (HERE.parent / "nitro-pc").glob("*.c"):
        for m in re.finditer(r"^(?!static)[A-Za-z_][\w \t\*]*?\b(\w+)\s*\([^;]*?\)\s*\{", src.read_text(errors="replace"), re.M):
            names.add(m.group(1))
        names.update(re.findall(r"\bFUNC\((\w+)\)", src.read_text(errors="replace")))  # assembly entries (context.c)
    return names


# what the runtime does in its own way: a call that reaches such a function is skipped (emulate: forbidden).
# nds_unhandled is not here: an instruction the translator left out, on a path the ARM code took, is a finding.
BAD = re.compile(r"nds_swi|nds_cp15|nds_eh_|extern (?:void|int) ")


def write_new(path, text):
    """Unchanged sources keep their date: build() compiles only what changed."""
    if not path.exists() or path.read_text() != text:
        path.write_text(text)


def write_c(out, lf, bodies, parts, tail, table):
    head = arm2c.PRELUDE
    if lf.arm_stack:
        head += arm2c.ARM_STACK_PRELUDE
    if lf.shared_ranges:
        head += arm2c.xr_shared_macro(lf.shared_ranges) + arm2c.XR_PRELUDE
    if lf.eh_end_catch is not None:
        head = "#define NDS_EH 1\n" + head
    if not lf.arm_stack and lf.eh_end_catch is None:
        sys.exit("lift_diff: games without arm_stack are not supported yet")
    names = sorted(bodies)
    called = set(re.findall(r"CALL[FX]\((\w+)\)", "\n".join(bodies.values()))) - {"nds_call_target"}
    protos = "\n".join("extern u64 %s();" % n for n in sorted(called | set(names)) if not n.startswith("nds_")) + "\n"
    items = [bodies[n] for n in names]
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
        write_new(p, h + protos + "\n".join(ch) + "\n" + (tail if k == len(chunks) - 1 else ""))
        paths.append(p)
    t = ["typedef unsigned int u32; typedef unsigned long long u64;",
         "extern u32 F_N, F_Z, F_C, F_V;",
         "void ld_flags(u32 *o) { o[0] = F_N; o[1] = F_Z; o[2] = F_C; o[3] = F_V; F_N = F_Z = F_C = F_V = 0; }"]
    t += ["u64 %s();" % n for _, n in table]
    t.append("const struct { u32 arm; void *x86; } nds_fn_table[] = {")
    t += ["  {0x%08xu, (void *)%s}," % (a, n) for a, n in table]
    t.append("}; const unsigned nds_fn_count = %d;" % len(table))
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


def regions_of(game, rng, state=None):
    """Main RAM: the module's image, then random words (a quarter of them pointers into the scratch area); with a
    save state, the memory the state saved instead."""
    regs = []
    if state:
        regs = state_regions(game, state)
    for base, raw in sorted(game.image.values()) if not state else []:
        regs.append([base, bytearray(raw) + bytes(-len(raw) % 64), True])  # whole 64-byte chunks (lift_diff.c)

    def noise(n):
        b = bytearray(rng.randbytes(n))
        for i in range(0, n, 16):
            struct.pack_into("<I", b, i, SCRATCH + rng.randrange(0, SCRATCH_SIZE // 2, 4))
        return b
    main = [r for r in regs if 0x02000000 <= r[0] < 0x02400000]
    if main and not state:
        end = (max(r[0] + len(r[1]) for r in main) + 0xFFF) & ~0xFFF
        if end < 0x02400000:
            regs.append([end, noise(0x02400000 - end), True])
    regs.append([SCRATCH, noise(SCRATCH_SIZE), True])
    regs.append([IO, bytearray(IO_SIZE), True])
    regs.append([STACK, bytearray(STACK_SIZE), False])
    return regs


# VRAM banks in a NooDS state: offset from the palette, size
VRAM_BANKS = [(0x800, 0x20000), (0x20800, 0x20000), (0x40800, 0x20000), (0x60800, 0x20000), (0x80800, 0x10000),
              (0x90800, 0x4000), (0x94800, 0x4000), (0x98800, 0x8000), (0xA0800, 0x4000)]


def vram_address(bank, cnt):
    """Where VRAMCNT_<bank> maps the bank for the ARM9 (GBATEK "DS Memory Control - VRAM"), or None (disabled, or
    texture/palette memory that the CPU does not see)."""
    if not cnt & 0x80:
        return None
    mst, ofs = cnt & 7, (cnt >> 3) & 3
    lcdc = [0x06800000, 0x06820000, 0x06840000, 0x06860000, 0x06880000, 0x06890000, 0x06894000, 0x06898000, 0x068A0000]
    if mst == 0:
        return lcdc[bank]
    if bank <= 3:  # A-D
        if mst == 1:
            return 0x06000000 + ofs * 0x20000
        if mst == 2 and bank <= 1:
            return 0x06400000 + (ofs & 1) * 0x20000
        if mst == 4 and bank == 2:
            return 0x06200000
        if mst == 4 and bank == 3:
            return 0x06600000
        return None
    if bank == 4:  # E
        return {1: 0x06000000, 2: 0x06400000}.get(mst)
    if bank in (5, 6):  # F, G
        at = (ofs & 1) * 0x4000 + (ofs >> 1) * 0x10000
        return {1: 0x06000000 + at, 2: 0x06400000 + at}.get(mst)
    if bank == 7:  # H
        return 0x06200000 if mst == 1 else None
    return {1: 0x06208000, 2: 0x06600000}.get(mst)  # I


def state_regions(game, path):
    """Memory of a NooDS save state (.noo) of this game: main RAM, ITCM, DTCM and shared WRAM, as the game had them.
    The state is a list of component states; its main RAM is found by the start of the main module, and the ARM9
    memories follow it (Memory::saveState: ram 4 MB, wram 32 KB, instrTcm 32 KB, dataTcm 16 KB, wram7, wifiRam,
    palette 2 KB, vramA-I, oam 2 KB, gbaBiosAddr, dmaFill, vramCnt, wramCnt). VRAM banks and shared WRAM are mapped as
    VRAMCNT and WRAMCNT give them to the ARM9."""
    data = Path(path).read_bytes()
    base, raw = min((v for v in game.image.values() if 0x02000000 <= v[0] < 0x02400000), key=lambda v: v[0])
    at = data.find(bytes(raw[:256]))
    if at < 0:
        sys.exit("%s: the main module is not in this state's RAM" % path)
    at -= base - 0x02000000
    ram = bytearray(data[at:at + 0x400000])
    wram = bytearray(data[at + 0x400000:at + 0x408000])
    itcm = bytearray(data[at + 0x408000:at + 0x410000])
    dtcm = bytearray(data[at + 0x410000:at + 0x414000])
    pal = at + 0x426000  # after wram7 (64 KB) and wifiRam (8 KB); then vramA-I (0xA4000 bytes), then oam
    palette, oam = bytearray(data[pal:pal + 0x800]), bytearray(data[pal + 0xA4800:pal + 0xA5000])
    vramcnt, wramcnt = data[pal + 0xA5014:pal + 0xA501D], data[pal + 0xA501D] & 3  # after gbaBiosAddr, dmaFill[4]
    # shared WRAM as WRAMCNT gives it to the ARM9: all, the second half, the first half, or none
    wram = [wram, wram[0x4000:], wram[:0x4000], None][wramcnt]
    itcm_at = next((b for b, _ in game.image.values() if 0x01000000 <= b < 0x02000000), 0x01FF8000) & ~0x7FFF
    dtcm_at = next((b for b, _ in game.image.values() if 0x02400000 < b < 0x03000000 and b & 0x3FFF == 0), 0x027E0000)
    regs = [[itcm_at, itcm, True], [0x02000000, ram, True], [0x027FF000, bytearray(ram[0x3FF000:]), True],
            [dtcm_at, dtcm, True], [0x05000000, palette, True], [0x07000000, oam, True]]
    if wram is not None:
        regs.append([0x03000000, bytearray(wram), True])
    for bank, (off, size) in enumerate(VRAM_BANKS):  # the banks the ARM9 sees; one bank per address range
        at = vram_address(bank, vramcnt[bank])
        if at is not None and not any(b < at + size and at < b + len(r) for b, r, _ in regs):
            regs.append([at, bytearray(data[pal + off:pal + off + size]), True])
    taken = [(b, b + len(r)) for b, r, _ in regs]
    for b, r in sorted(game.image.values()):  # what else the module loads (VRAM...), where the state has nothing
        if not any(lo < b + len(r) and b < hi for lo, hi in taken):
            regs.append([b, bytearray(r) + bytes(-len(r) % 64), True])
    REAL_PTRS[:] = sorted({v for (v,) in struct.iter_unpack("<I", bytes(ram)) if 0x02000000 <= v < 0x02400000 and not v & 3})
    return regs


def with_overlay(regs, base, raw):
    """The regions with one overlay loaded: its image written over the random bytes of main RAM."""
    out = []
    for b, data, cmp in regs:
        lo, hi = max(b, base), min(b + len(data), base + len(raw))
        if lo < hi:
            data = bytearray(data)
            data[lo - b:hi - b] = raw[lo - base:hi - base]
        out.append([b, data, cmp])
    return out


REAL_PTRS = []  # --state: words of the saved main RAM that point into it (real object pointers)


def arg(rng):
    k = rng.randrange(8)
    if k >= 6 and REAL_PTRS and rng.random() < 0.5:
        return rng.choice(REAL_PTRS)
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


def emulate(regs, cases, code_ranges, limit, forbidden=frozenset(), reasons=None, faulted=None, entry_only=frozenset()):
    """reasons: a dict counting why calls were skipped (the reason without its address); faulted: a set that gets
    the index of each call skipped for a memory fault; entry_only: functions (of other loaded overlays) entered only
    at their start or at a return address: a jump into one (a stale pointer of another overlay) has no function in the
    lifted code."""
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
    from unicorn import UC_PROT_EXEC
    uc.mem_map(RET, 0x1000, UC_PROT_EXEC)  # the end of the call only: a pointer into it faults, as in the lifted code
    starts = sorted(code_ranges)
    import bisect
    state = {}
    # stack bytes written during the call: a read below the first sp of a byte not written since its frame was made
    # gets what an earlier frame left there, which differs in the lifted code (it keeps registers in C locals, lr is
    # MAGIC_LR): such calls are skipped. A frame is freed when sp rises (seen at the start of each block).
    init = bytearray(STACK_SIZE)
    # a call that wrote over code: Unicorn keeps the blocks it translated from it after the memory is written back,
    # so the next call would run them; the translation cache is flushed before it
    dirty = set()
    # the functions a call wrote over: a call that then runs one is skipped (the lifted code runs the function as it
    # was); and the stack words a push stored lr in: a load that is not a pop and reads one gets the return address,
    # a real address under Unicorn and MAGIC_LR in the lifted code (a table on the stack read past its end, a struct
    # read past its size): skipped too
    written, lr_slots = set(), set()
    from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB
    dis = {False: Cs(CS_ARCH_ARM, CS_MODE_ARM), True: Cs(CS_ARCH_ARM, CS_MODE_THUMB)}
    pops = {}

    def is_pop(u, pc):
        thumb = bool(u.reg_read(A.UC_ARM_REG_CPSR) & 0x20)
        if (pc, thumb) not in pops:
            ins = next(dis[thumb].disasm(bytes(u.mem_read(pc, 4)), pc), None)
            pops[pc, thumb] = ins is not None and (ins.mnemonic.startswith(("ldm", "pop")) or "[sp]," in ins.op_str)
        return pops[pc, thumb]
    sp_now = [0, 0]  # current sp, first sp
    cur, rets = [None], set()  # function of the last block, return addresses seen in lr

    def on_block(u, addr, size, _):
        sp = u.reg_read(A.UC_ARM_REG_SP)
        if sp > sp_now[0] and STACK <= sp_now[0] < STACK + STACK_SIZE:
            lo, hi = sp_now[0] - STACK, min(sp, sp_now[1]) - STACK
            if lo < hi:
                init[lo:hi] = bytes(hi - lo)
                lr_slots.difference_update([w for w in lr_slots if lo <= w - STACK < hi])
        sp_now[0] = sp
        if addr == RET:
            return
        if addr in forbidden:
            state["skip"] = "runtime function %08x" % addr
            u.emu_stop()
            return
        i = bisect.bisect_right(starts, addr) - 1
        if i < 0 or addr >= code_ranges[starts[i]]:
            state["skip"] = "leaves the module at %08x" % addr
            u.emu_stop()
        elif written and starts[i] in written:
            state["skip"] = "runs code it wrote over at %08x" % addr
            u.emu_stop()
        elif entry_only:
            f = starts[i]
            rets.add(u.reg_read(A.UC_ARM_REG_LR) & ~1)
            if f in entry_only and addr != f and cur[0] != f and addr not in rets:
                state["skip"] = "jumps into a loaded overlay at %08x" % addr
                u.emu_stop()
            cur[0] = f

    def on_intr(u, intno, _):
        state["skip"] = "system call"
        u.emu_stop()
    # Unicorn makes unaligned loads and stores as ARMv6 does; the ARM946E-S rotates ldr and aligns ldrh/str
    # (as the lifted code does): such calls are skipped
    def on_mem(u, access, addr, size, value, _):
        if addr & (size - 1) and "skip" not in state:
            state["skip"] = "unaligned access at %08x" % addr
            u.emu_stop()
        if access == UC_MEM_WRITE:
            i = bisect.bisect_right(starts, addr + size - 1) - 1
            if i >= 0 and addr < code_ranges[starts[i]]:
                dirty.add("code_written")
                written.add(starts[i])
        if STACK <= addr < sp_now[1]:
            o = addr - STACK
            if access == UC_MEM_WRITE:
                init[o:o + size] = b"\x01" * size
                if size == 4 and value & 0xFFFFFFFF == u.reg_read(A.UC_ARM_REG_LR):
                    lr_slots.add(addr)
                else:
                    lr_slots.discard(addr & ~3)
            elif "skip" in state:
                pass
            elif init.find(0, o, o + size) >= 0:
                state["skip"] = "reads uninitialised stack at %08x" % addr
                u.emu_stop()
            elif addr & ~3 in lr_slots and not is_pop(u, u.reg_read(A.UC_ARM_REG_PC)):
                state["skip"] = "reads a saved return address at %08x" % addr
                u.emu_stop()
    def on_unmapped(u, access, addr, size, value, _):
        state["fault_at"] = addr
        return False
    from unicorn import UC_HOOK_MEM_UNMAPPED, UC_HOOK_MEM_PROT, UC_MEM_WRITE
    uc.hook_add(UC_HOOK_MEM_UNMAPPED | UC_HOOK_MEM_PROT, on_unmapped)
    uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, on_mem)
    uc.hook_add(UC_HOOK_BLOCK, on_block)
    uc.hook_add(UC_HOOK_INTR, on_intr)
    results = []
    for addr, r0, r1, r2, r3, sp in cases:
        for base, raw, _ in regs:
            uc.mem_write(base, bytes(raw))
        if dirty:
            uc.ctl_flush_tb()
            dirty.clear()
        # cpsr first: a mode change banks sp (Unicorn starts in another mode than system)
        uc.reg_write(A.UC_ARM_REG_CPSR, 0x1F | (0x20 if addr & 1 else 0))
        for r in (A.UC_ARM_REG_R4, A.UC_ARM_REG_R5, A.UC_ARM_REG_R6, A.UC_ARM_REG_R7, A.UC_ARM_REG_R8,
                  A.UC_ARM_REG_R9, A.UC_ARM_REG_R10, A.UC_ARM_REG_R11, A.UC_ARM_REG_R12):
            uc.reg_write(r, 0)
        for r, v in ((A.UC_ARM_REG_R0, r0), (A.UC_ARM_REG_R1, r1), (A.UC_ARM_REG_R2, r2), (A.UC_ARM_REG_R3, r3),
                     (A.UC_ARM_REG_SP, sp), (A.UC_ARM_REG_LR, RET)):
            uc.reg_write(r, v)
        state.clear()
        init[:] = bytes(STACK_SIZE)
        written.clear()
        lr_slots.clear()
        cur[0] = None
        rets.clear()
        sp_now[:] = [sp, sp]
        try:
            uc.emu_start(addr, RET, count=limit)
        except UcError as e:
            state["skip"] = "fault: %s" % e
            if "fault_at" in state:  # the region of the address, by its top 8 bits (a fault, for the report)
                state["skip"] = "fault in %02xxxxxxx" % (state["fault_at"] >> 24)
        if not state and (uc.reg_read(A.UC_ARM_REG_PC) & ~1) != RET:
            state["skip"] = "over %d instructions" % limit
        if state:
            if reasons is not None:
                why = re.sub(r" (at )?[0-9a-f]{8}$| \(.*$|: .*$", "", state["skip"]) if "fault_at" not in state \
                    else state["skip"]
                if why == "over %d instructions" % limit:
                    why = "over the instruction limit"
                reasons[why] = reasons.get(why, 0) + 1
            if faulted is not None and state["skip"].startswith("fault"):
                faulted.add(len(results))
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
    ap.add_argument("--overlays", default="", help="overlays to test (multi games), comma separated or all; none by default")
    ap.add_argument("--no-main", action="store_true", help="skip the main module's functions")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--keys", default="", help="game keys to set or clear for this run: entry_first=0,msr_apsr=1")
    ap.add_argument("--limit", type=int, default=200000, help="instructions per call under Unicorn")
    ap.add_argument("--state", help="NooDS save state (.noo) of the game: run on its memory, with real pointers as "
                                    "arguments, instead of random memory")
    ap.add_argument("--args", help="with --only: one call per function with these four arguments (hex, comma "
                                   "separated), to replay a call of a report")
    a = ap.parse_args()
    if a.args and (not a.only or len(a.args.split(",")) != 4):
        ap.error("--args needs --only and four values")
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    import native_build as nb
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
    multi = patches.get("overlays") == "multi"
    if not patches.get("overlays"):
        game.overlays = []
    if multi:
        game.functions = {f: game.functions[f] for f in game.main_addrs}
    for at, size in patches.get("entries", {}).items():
        at, size = int(at, 16), int(size, 16)
        for f, (name, fsize, thumb) in list(game.functions.items()):
            if f < at < f + fsize:
                game.functions[f] = (name, at - f, thumb)
        game.functions[at] = ("func_%08x" % at, size, False)
    for at, size in patches.get("merge", {}).items():
        at, size = int(at, 16), int(size, 16)
        for f in [f for f in game.functions if at < f < at + size]:
            del game.functions[f]
        name, _, thumb = game.functions[at]
        game.functions[at] = (name, size, thumb)
    funcs = game.functions
    names = {f: "f_%08x" % f for f in funcs}  # no clash with the C library
    lf = make_lifter(game, patches, dict(names), {f: funcs[f][1] for f in funcs})
    print("lifting %d functions%s" % (len(funcs), " and the overlays" if multi else ""), flush=True)
    tail, units = "", {None: {f: names[f] for f in funcs}}
    table = sorted(names.items())
    if multi:
        plan = nb.overlay_plan(game)
        bodies_list, _ = nb.lift_multi(lf, game, names, sorted(funcs), plan)
        tail = nb.ovsel_code(game, plan, set(patches.get("overlay_fallback", [])))
        ov_name = plan[2]
        for num, ovf in game.ov_functions.items():
            if num in game.overlay_images:
                units[num] = {f: ov_name[(num, f)] for f in ovf}
        table = sorted(list(names.items()) + list(plan[3].items()))
    else:
        bodies_list = lift_single(lf, funcs, names)
    bodies = {}
    for b in bodies_list:
        m = BODY.search(b)
        bodies[m.group(1)] = b
    srcs = write_c(out, lf, bodies, max(1, a.j), tail, [(x, n) for x, n in table if n in bodies or n.startswith("ovsel_")])
    print("compiling", flush=True)
    runner = build(out, srcs, a.j)
    # the runtime's own functions and the ones that call it in their own code: not run, and a call that reaches one
    # is skipped under Unicorn; their callers run (names called but not lifted: the runtime too)
    callees = {n: set(re.findall(r"CALL[FX]\((\w+)\)|/\* &(\w+) \*/", b)) for n, b in bodies.items()}
    callees = {n: {x for t in c for x in t if x} for n, c in callees.items()}
    rt = runtime_names()
    bad = {n for n, b in bodies.items() if BAD.search(b)}
    bad |= {names[f] for f in funcs if funcs[f][0] in rt}
    bad |= {n for n, c in callees.items() if any(x not in bodies and not x.startswith("ovsel_") for x in c)}
    print("left out (the runtime's own functions, or calling the runtime): %d of %d" % (len(bad), len(bodies)), flush=True)
    only = {int(x, 16) for x in a.only.split(",") if x.strip()}
    ovs = sorted(n for n in units if n is not None) if a.overlays == "all" else [int(x) for x in a.overlays.split(",") if x.strip()]
    order = ([] if a.no_main else [None]) + ovs
    rng = random.Random(a.seed)
    base_regs = regions_of(game, rng, a.state)
    flag_names = set(lf.flag_funcs)
    main_ranges = {f: f + max(s, 2) for f, (_, s, _) in funcs.items()}
    # with a state: the overlays the game had loaded (each function's code is in the state's RAM as in the overlay);
    # a call into one of them runs it instead of being skipped (the lifted code picks the overlay by its code too)
    resident = []
    if a.state:
        ram = next(r for b, r, _ in base_regs if b == 0x02000000)
        for num in sorted(n for n in units if n is not None):
            base, raw = game.overlay_images[num]
            ovf = game.ov_functions[num]
            if ovf and all(0x02000000 <= f and f + s <= 0x02400000
                           and ram[f - 0x02000000:f + s - 0x02000000] == raw[f - base:f - base + s]
                           for f, (_, s, _) in ovf.items()):
                resident.append(num)
        print("overlays loaded in the state: %s" % (", ".join("%03d" % n for n in resident) or "none"), flush=True)
    by_func, kinds, total, skipped, reasons = {}, {}, 0, 0, {}
    for unit in order:
        fn = units[unit]
        targets = sorted(f for f in fn if (f in only if only else fn[f] not in bad))
        if not targets:
            continue
        ranges = dict(main_ranges)
        if unit is None:
            regs, info = base_regs, funcs
            lo = hi = 0
        else:
            base, raw = game.overlay_images[unit]
            regs = with_overlay(base_regs, base, raw)
            info = game.ov_functions[unit]
            lo, hi = base, base + len(raw)
        others = []
        for num in resident:  # the loaded overlays that the tested one does not cover
            b, r = game.overlay_images[num]
            if num != unit and (b + len(r) <= lo or hi <= b):
                others.append(num)
                ranges.update({f: f + max(s, 2) for f, (_, s, _) in game.ov_functions[num].items()})
        if unit is not None:
            ranges.update({f: f + max(s, 2) for f, (_, s, _) in info.items()})
        cases = []
        replay = [int(x, 16) for x in a.args.split(",")] if a.args else None
        for f in targets:
            if replay:
                cases.append((f | int(info[f][2]), *replay, STACK + STACK_SIZE - 0x1000))
                continue
            for _ in range(a.cases):
                cases.append((f | int(info[f][2]), arg(rng), arg(rng), arg(rng), arg(rng), STACK + STACK_SIZE - 0x1000))
        forbidden = {f for f, n in units[None].items() if n in bad}
        if unit is not None:
            forbidden |= {f for f, n in fn.items() if n in bad}
        for num in others:
            forbidden |= {f for f, n in units[num].items() if n in bad}
        faulted = set()
        entry_only = {f for num in others for f in game.ov_functions[num]}
        emu = emulate(regs, cases, ranges, a.limit, forbidden, reasons, faulted, entry_only)
        if REAL_PTRS and not replay:
            # with a state: a call that faulted, and the calls of a function none of whose calls ran, are made again
            # with mostly real pointers as arguments (the faults come from integers and null used as pointers);
            # retries count as calls
            ptr = lambda: rng.choice(REAL_PTRS) if rng.random() < 0.75 else arg(rng)
            ran = {c[0] for c, e in zip(cases, emu) if e is not None}
            retry = [(c[0], ptr(), ptr(), ptr(), ptr(), c[5]) for i, c in enumerate(cases)
                     if c[0] not in ran or i in faulted]
            if retry:
                cases = cases + retry
                emu = emu + emulate(regs, retry, ranges, a.limit, forbidden, reasons, None, entry_only)
        keep = [i for i, e in enumerate(emu) if e is not None]
        total += len(keep)
        skipped += len(cases) - len(keep)
        if not keep:
            continue
        write_inputs(out, regs, [cases[i] for i in keep])
        subprocess.run([str(runner), str(out / "regions.bin"), str(out / "cases.bin"), str(out / "results.bin")], check=True)
        got = read_results(out / "results.bin", len(keep))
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
                if fn[f] in flag_names and nzcv != e[2]:
                    bad_items.append(("flags", "%x want %x" % (nzcv, e[2])))
                if mem != e[3]:
                    diff = sorted(set(mem) ^ set(e[3]) | {k for k in set(mem) & set(e[3]) if mem[k] != e[3][k]})
                    k0 = diff[0]
                    got, want = mem.get(k0), e[3].get(k0)
                    where = ""
                    if got is not None and want is not None:  # the first differing word of that chunk
                        o = next(i for i in range(0, 64, 4) if got[i:i + 4] != want[i:i + 4])
                        where = ", %08x: %s want %s" % (k0 + o, got[o:o + 4][::-1].hex(), want[o:o + 4][::-1].hex())
                    elif got is None:
                        where = ", only Unicorn wrote it"
                    else:
                        where = ", only the lifted code wrote it"
                    # a stored return address: lr is a real address under Unicorn, MAGIC_LR in the lifted code
                    lr_only = all(k in mem and k in e[3] and all(
                        mem[k][i:i + 4] == e[3][k][i:i + 4] or mem[k][i:i + 4] == b"\xfe\xff\xff\xff"
                        for i in range(0, 64, 4)) for k in diff)
                    bad_items.append(("lr_stored" if lr_only else "memory",
                                      "%d chunks, first %08x%s" % (len(diff), k0, where)))
            rec = by_func.setdefault((unit, f), [0, 0, [], fn[f], info[f][2]])
            rec[0] += 1
            if any(k not in ("r1_flags", "lr_stored") for k, _ in bad_items):
                rec[1] += 1
                for k, _ in bad_items:
                    kinds[k] = kinds.get(k, 0) + 1
                if len(rec[2]) < 3:
                    rec[2].append(("args %08x %08x %08x %08x" % c[1:5], bad_items))
        print("  %s: %d functions, %d calls" % ("main" if unit is None else "ov%03d" % unit, len(targets), len(keep)), flush=True)
    lines = []
    failing = sorted((k for k, r in by_func.items() if r[1]), key=lambda k: (-1 if k[0] is None else k[0], k[1]))
    for k in failing:
        n, bad_n, ex, name, thumb = by_func[k]
        lines.append("%s %08x %s%s: %d/%d calls differ" % ("main " if k[0] is None else "ov%03d" % k[0], k[1], name, " (thumb)" if thumb else "", bad_n, n))
        for args, items in ex:
            lines.append("    %s: %s" % (args, "; ".join("%s %s" % it for it in items)))
    summary = "functions run %d, differing %d; calls compared %d (skipped under Unicorn %d); by kind: %s" % (
        len(by_func), len(failing), total, skipped, kinds)
    summary += "\nskipped: " + ", ".join("%s %d" % kv for kv in sorted(reasons.items(), key=lambda kv: -kv[1]))
    (out / "report.txt").write_text(summary + "\n" + "\n".join(lines) + "\n")
    print(summary)
    print("report:", out / "report.txt")


if __name__ == "__main__":
    main()
