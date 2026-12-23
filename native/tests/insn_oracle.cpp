// insn_oracle.cpp - second reference for insn_fuzz.py: runs each test template through the ARMv5TE
// reference interpreter of arm-recomp-core (https://github.com/mstan/arm-recomp-core, MIT; not copied
// here: insn_fuzz.py --oracle-core DIR compiles this file against a checkout).
//
// Unicorn runs misaligned accesses as a later ARM, so insn_fuzz.py skips them there; this interpreter
// rotates a misaligned LDR/SWP and aligns STR/LDM/STM as the ARM9 does. Misaligned halfword accesses
// and LDRD/STRD off an 8-byte boundary stay skipped: ARMv5 leaves them unpredictable.
//
// in:  u32 ret, u32 nregions, then per region u32 base, u32 size, u32 compared, bytes;
//      u32 ncases, then per case u32 entry (bit 0 = Thumb), u32 r0, u32 sp, u32 code_len
// out: per case u8 status (0 ran, 1 skipped), u32 nchunks, then per chunk u32 addr + 64 bytes
//      (the changed 64-byte chunks of the compared regions)
#include <cstdio>
#include <cstring>
#include <vector>

#include "arm_decode.h"
#include "interpreter.h"
#include "thumb_decode.h"

using namespace armv4t;

static uint32_t RET;  // lr: the end of the call (first word of the input)

struct Region {
    uint32_t base, size, cmp;
    std::vector<uint8_t> init, mem;
};

struct FlatBus : Bus {
    std::vector<Region>* regions;
    bool bad = false;      // unmapped or unpredictable access: skip the case
    IrOp op = IrOp::Undefined;  // instruction being run
    uint8_t* at(uint32_t addr, uint32_t n) {
        for (auto& r : *regions)
            if (addr >= r.base && addr - r.base + n <= r.size)
                return r.mem.data() + (addr - r.base);
        bad = true;
        return nullptr;
    }
    uint32_t rd(uint32_t a, int n) {
        uint8_t* p = at(a, n);
        uint32_t v = 0;
        if (p) memcpy(&v, p, n);
        return v;
    }
    void wr(uint32_t a, uint32_t v, int n) {
        uint8_t* p = at(a, n);
        if (p) memcpy(p, &v, n);
    }
    uint8_t read8(uint32_t a) override { return rd(a, 1); }
    uint16_t read16(uint32_t a) override { return rd(a, 2); }
    uint32_t read32(uint32_t a) override { return rd(a, 4); }
    void write8(uint32_t a, uint8_t v) override { wr(a, v, 1); }
    void write16(uint32_t a, uint16_t v) override { wr(a, v, 2); }
    void write32(uint32_t a, uint32_t v) override { wr(a, v, 4); }
    // The interpreter reports each access with its effective address before aligning it.
    uint32_t access_cycles(uint32_t a, uint8_t w, bool) const override {
        auto* self = const_cast<FlatBus*>(this);
        if (w == 2 && (a & 1)) self->bad = true;
        if ((op == IrOp::LDRD || op == IrOp::STRD) && (a & 7)) self->bad = true;
        return 1;
    }
};

static bool rd32(FILE* f, uint32_t* v) { return fread(v, 4, 1, f) == 1; }

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: insn_oracle in.bin out.bin\n");
        return 2;
    }
    FILE* in = fopen(argv[1], "rb");
    FILE* out = fopen(argv[2], "wb");
    if (!in || !out) return 2;
    std::vector<Region> regions;
    uint32_t n;
    rd32(in, &RET);
    rd32(in, &n);
    for (uint32_t k = 0; k < n; k++) {
        Region r;
        rd32(in, &r.base); rd32(in, &r.size); rd32(in, &r.cmp);
        r.init.resize(r.size);
        if (fread(r.init.data(), 1, r.size, in) != r.size) return 2;
        r.mem = r.init;
        regions.push_back(r);
    }
    regions.push_back({RET, 0x1000, 0, std::vector<uint8_t>(0x1000), std::vector<uint8_t>(0x1000)});
    FlatBus bus;
    bus.regions = &regions;
    uint32_t ncases;
    rd32(in, &ncases);
    for (uint32_t c = 0; c < ncases; c++) {
        uint32_t entry, r0, sp, code_len;
        rd32(in, &entry); rd32(in, &r0); rd32(in, &sp); rd32(in, &code_len);
        uint32_t pc0 = entry & ~1u;
        for (auto& r : regions) {
            if (r.cmp) {
                r.mem = r.init;
            } else {  // this case's input block and code: an earlier store may have hit them
                for (uint32_t a : {r0, pc0}) {
                    uint32_t len = a == r0 ? 96 : code_len;
                    if (a >= r.base && a - r.base + len <= r.size)
                        memcpy(r.mem.data() + (a - r.base), r.init.data() + (a - r.base), len);
                }
            }
        }
        CPUState cpu;
        memset(&cpu, 0, sizeof cpu);
        cpu.R[0] = r0;
        cpu.R[13] = sp;
        cpu.R[14] = RET;
        cpu.R[15] = pc0;
        cpu.cpsr.mode = 0x1F;
        cpu.cpsr.t = cpu.thumb = entry & 1;
        bus.bad = false;
        bool done = false;
        for (int step = 0; step < 200 && !bus.bad; step++) {
            uint32_t pc = cpu.R[15];
            if ((pc & ~1u) == RET) { done = true; break; }
            Instr i = cpu.thumb ? ThumbDecoder::decode(bus.read16(pc), pc)
                                : ArmDecoder::decode(bus.read32(pc), pc);
            if (bus.bad) break;
            bus.op = i.op;
            auto res = Interpreter::step(cpu, bus, i);
            if (res != Interpreter::Result::Normal && res != Interpreter::Result::Branched) {
                bus.bad = true;
                break;
            }
        }
        if (!done || bus.bad) {
            uint8_t st = 1;
            uint32_t z = 0;
            fwrite(&st, 1, 1, out); fwrite(&z, 4, 1, out);
            continue;
        }
        std::vector<uint32_t> chunks;
        for (auto& r : regions)
            if (r.cmp)
                for (uint32_t o = 0; o < r.size; o += 64)
                    if (memcmp(r.mem.data() + o, r.init.data() + o, 64)) chunks.push_back(r.base + o);
        uint8_t st = 0;
        uint32_t nc = chunks.size();
        fwrite(&st, 1, 1, out); fwrite(&nc, 4, 1, out);
        for (uint32_t a : chunks) {
            fwrite(&a, 4, 1, out);
            fwrite(bus.at(a, 64), 1, 64, out);
        }
    }
    return 0;
}
